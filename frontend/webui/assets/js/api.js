// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// HTTP client and event transport for the loopback web UI.
//
// Every request is relative to the page's directory, which is /s/<session-prefix>/ on the server, so the
// client never needs to know the prefix or the port: `api/v1/status` is what the browser resolves. Mutating
// requests echo the session's CSRF token in X-CE-CSRF; nothing here ever throws, because a refused request is
// an answer the shell renders as a banner, not an exception the page has to survive.
//
// Events arrive over one of three transports, picked once per page: a SharedWorker port that shares a single
// EventSource with every tab, a BroadcastChannel served by another tab's worker, or a plain EventSource for
// this tab (browsers without SharedWorker, or a page opened from the filesystem where the worker cannot load).
// The chain is: worker port -> channel -> own stream. Two bounded timers sit in it, both guarding failures the
// page cannot observe any other way: the port never answers (worker script not served) and the channel never
// answers (no tab hosts a worker).

(function (ce) {
    'use strict';

    const EVENT_NAMES = ['status', 'toast', 'settings', 'agent', 'recording', 'replay', 'screenshot', 'hotkey', 'command'];
    const CONNECTION_STATES = ['connecting', 'live', 'reconnecting', 'closed'];
    const WORKER_PATH = 'js/sse_worker.js';
    const WORKER_NAME = 'ce-webui-events';
    const CHANNEL_NAME = 'ce-webui-events';
    const HANDSHAKE_MS = 1200;
    const CHANNEL_GRACE_MS = 1200;
    const CLOSED_READY_STATE = 2;  // EventSource.CLOSED; CONNECTING is 0 and means the browser is retrying
    const SESSION_PATH = 'api/v1/session';
    // Answers that mean this page's session no longer exists on the port it was served from.
    const SESSION_GONE_STATUSES = [403, 404, 410];

    const listeners = new Map();

    let csrfToken = '';
    let sessionPromise = null;
    let connection = 'connecting';
    let transport = null;
    let started = false;
    let handshakeTimer = 0;
    let graceTimer = 0;
    let eventsUrl = '';
    let fallbackTaken = false;
    let probing = false;

    // Event bus ---------------------------------------------------------------------------------------------

    function on(name, handler) {
        if (typeof handler !== 'function') return function off() {};
        if (!listeners.has(name)) listeners.set(name, new Set());
        const bucket = listeners.get(name);
        bucket.add(handler);
        return function off() {
            bucket.delete(handler);
        };
    }

    function emit(name, payload) {
        const bucket = listeners.get(name);
        if (!bucket) return;
        bucket.forEach(function (handler) {
            try {
                handler(payload);
            } catch (error) {
                // One page listener must never break the transport that feeds the others.
            }
        });
    }

    function setConnection(next, force) {
        if (CONNECTION_STATES.indexOf(next) < 0) return;
        if (!force && connection === next) return;
        connection = next;
        emit('connection', next);
    }

    // HTTP --------------------------------------------------------------------------------------------------

    function parseJson(text) {
        if (typeof text !== 'string' || text === '') return null;
        try {
            return JSON.parse(text);
        } catch (error) {
            return null;
        }
    }

    function readJson(response) {
        return response.text().then(parseJson, function () {
            return null;
        });
    }

    function refusalMessage(status) {
        if (status === 403 || status === 401) {
            return 'Capture Engine did not accept this request. Open the page again from the tray icon.';
        }
        if (status === 410) return 'This page was closed. Click the tray icon to open it again.';
        return 'Capture Engine did not answer this request. Try again in a moment.';
    }

    // Windows now and then refuses one connection to the server and takes the next (js/load_guard.js), so a read that never
    // got an answer is asked once more. Anything that changes something is not: the first one may have arrived.
    function fetchAgain(path, init) {
        return fetch(path, init).catch(function (error) {
            if (init.method && init.method !== 'GET') throw error;
            return fetch(path, init);
        });
    }

    async function request(method, path, body) {
        const init = {
            method: method,
            credentials: 'same-origin',
            cache: 'no-store',
            headers: {}
        };
        if (body !== undefined) {
            try {
                init.body = JSON.stringify(body);
            } catch (error) {
                return { ok: false, status: 0, code: 'bad_request', message: refusalMessage(0) };
            }
            init.headers['Content-Type'] = 'application/json';
        }
        if (method !== 'GET' && csrfToken !== '') init.headers['X-CE-CSRF'] = csrfToken;

        let response;
        try {
            response = await fetchAgain(path, init);
        } catch (error) {
            return {
                ok: false,
                status: 0,
                code: 'offline',
                message: 'Capture Engine is not answering. It may have been closed.'
            };
        }
        const payload = await readJson(response);
        if (!response.ok) {
            const code = payload && typeof payload.error === 'string' ? payload.error : 'status_' + response.status;
            const message = payload && typeof payload.message === 'string'
                ? payload.message
                : refusalMessage(response.status);
            // The refusal keeps its document: a 422 carries the diagnostics and a 409 the revision that moved, and
            // neither can be rebuilt from the sentence.
            return { ok: false, status: response.status, code: code, message: message, data: payload };
        }
        return { ok: true, status: response.status, data: payload };
    }

    // A binary answer, kept apart from `request` because a JSON read of an image would throw the picture away. The
    // head is handed over untouched, so the caller reads what its own contract put there (the overlay preview names
    // its canvas in X-CE-Width and X-CE-Height), and the body arrives as bytes. A refused answer is the same JSON
    // document every route sends, so the shell can still show the sentence.
    async function bytes(path) {
        let response;
        try {
            response = await fetchAgain(path, { credentials: 'same-origin', cache: 'no-store' });
        } catch (error) {
            return {
                ok: false,
                status: 0,
                code: 'offline',
                message: 'Capture Engine is not answering. It may have been closed.'
            };
        }
        if (!response.ok) {
            const payload = await readJson(response);
            const code = payload && typeof payload.error === 'string' ? payload.error : 'status_' + response.status;
            const message = payload && typeof payload.message === 'string'
                ? payload.message
                : refusalMessage(response.status);
            return { ok: false, status: response.status, code: code, message: message };
        }
        let buffer = null;
        try {
            buffer = await response.arrayBuffer();
        } catch (error) {
            return { ok: false, status: response.status, code: 'read_failed', message: refusalMessage(response.status) };
        }
        return { ok: true, status: response.status, headers: response.headers, buffer: buffer };
    }

    // A text answer, for a document the page reads rather than draws: a benchmark report is served as plain text
    // (webui_benchmarks_api.h), and a report of a few megabytes is a string here, not a JSON document.
    async function text(path) {
        let response;
        try {
            response = await fetchAgain(path, { credentials: 'same-origin', cache: 'no-store' });
        } catch (error) {
            return {
                ok: false,
                status: 0,
                code: 'offline',
                message: 'Capture Engine is not answering. It may have been closed.'
            };
        }
        if (!response.ok) {
            const payload = await readJson(response);
            const code = payload && typeof payload.error === 'string' ? payload.error : 'status_' + response.status;
            const message = payload && typeof payload.message === 'string'
                ? payload.message
                : refusalMessage(response.status);
            return { ok: false, status: response.status, code: code, message: message };
        }
        let body = '';
        try {
            body = await response.text();
        } catch (error) {
            return { ok: false, status: response.status, code: 'read_failed', message: refusalMessage(response.status) };
        }
        return { ok: true, status: response.status, body: body };
    }

    // Routes -------------------------------------------------------------------------------------------------

    async function session() {
        const result = await request('GET', 'api/v1/session');
        if (result.ok && result.data && typeof result.data.csrf === 'string') csrfToken = result.data.csrf;
        return result;
    }

    function ensureSession() {
        if (csrfToken !== '') return Promise.resolve(true);
        if (sessionPromise) return sessionPromise;
        sessionPromise = session().then(function (result) {
            sessionPromise = null;
            return result.ok;
        });
        return sessionPromise;
    }

    function status() {
        return request('GET', 'api/v1/status');
    }

    function prefs() {
        return request('GET', 'api/v1/prefs');
    }

    async function putPrefs(patch) {
        await ensureSession();
        return request('PUT', 'api/v1/prefs', patch || {});
    }

    async function command(name, body) {
        await ensureSession();
        return request('POST', 'api/v1/commands/' + name, body || {});
    }

    // Any other route the page owns, named by the caller (the settings editor names the paths of
    // frontend/webui/webui_settings_api.h). CSRF and the error document stay in one place, as above.
    async function send(method, path, body) {
        if (method !== 'GET') await ensureSession();
        return request(method, path, body);
    }

    // Event transport ---------------------------------------------------------------------------------------

    // A failing stream has two causes the browser cannot tell apart: a blip its own retry heals, or a server that
    // is gone. EventSource retries a refused connection forever, so the page would say "Reconnecting" and keep
    // knocking on a port another program may own by now. CaptureEngine never serves a session again on the port
    // it closed, so a request refused twice, or an answer that does not know this session, is final.
    function checkSession() {
        if (probing || !started) return;
        probing = true;
        fetchAgain(SESSION_PATH, { credentials: 'same-origin', cache: 'no-store' }).then(function (response) {
            probing = false;
            if (SESSION_GONE_STATUSES.indexOf(response.status) >= 0) sessionGone();
        }, function () {
            probing = false;
            sessionGone();
        });
    }

    function sessionGone() {
        if (transport && transport.kind === 'worker') {
            try {
                // The shared stream belongs to every tab of this session, and they are all gone with it.
                transport.port.postMessage({ t: 'stop' });
            } catch (error) {
                // The worker is gone too; nothing to stop.
            }
        }
        closeTransport();
        fallbackTaken = true;
        setConnection('closed');
    }

    function handleMessage(raw) {
        const message = raw && typeof raw === 'object' ? raw : null;
        if (!message) return;
        if (message.t === 'state') {
            if (message.state === 'closed' && transport && transport.kind !== 'source' && !fallbackTaken) {
                // The shared producer is not streaming - no worker EventSource, or a session the server
                // dropped - so this tab opens its own stream once before reporting the page as closed.
                fallbackTaken = true;
                closeTransport();
                startEventSource();
                return;
            }
            setConnection(message.state);
            if (message.state === 'reconnecting') checkSession();
            return;
        }
        if (message.t === 'event' && typeof message.name === 'string') emit(message.name, message.data);
    }

    function closeTransport() {
        window.clearTimeout(handshakeTimer);
        window.clearTimeout(graceTimer);
        handshakeTimer = 0;
        graceTimer = 0;
        const current = transport;
        transport = null;
        if (!current) return;
        if (current.kind === 'source') current.source.close();
        if (current.kind === 'channel') current.channel.close();
        if (current.kind === 'worker') {
            try {
                // A closed port tells the worker nothing, so it would keep posting into it for the tab's lifetime.
                current.port.postMessage({ t: 'close' });
            } catch (error) {
                // The worker is already gone.
            }
            current.port.close();
        }
    }

    function startEventSource() {
        if (typeof EventSource !== 'function') {
            setConnection('closed');
            return;
        }
        let source;
        try {
            source = new EventSource(eventsUrl);
        } catch (error) {
            setConnection('closed');
            return;
        }
        transport = { kind: 'source', source: source };
        source.addEventListener('open', function () {
            setConnection('live');
        });
        source.addEventListener('error', function () {
            if (source.readyState === CLOSED_READY_STATE) {
                setConnection('closed');
                return;
            }
            setConnection('reconnecting');
            checkSession();
        });
        EVENT_NAMES.forEach(function (name) {
            source.addEventListener(name, function (event) {
                const payload = parseJson(event.data);
                if (payload === null) return;
                if (connection !== 'live') setConnection('live');
                emit(name, payload);
            });
        });
    }

    function startChannel() {
        if (typeof BroadcastChannel !== 'function') {
            startEventSource();
            return;
        }
        let channel;
        try {
            channel = new BroadcastChannel(CHANNEL_NAME);
        } catch (error) {
            startEventSource();
            return;
        }
        transport = { kind: 'channel', channel: channel };
        channel.onmessage = function (event) {
            window.clearTimeout(graceTimer);
            graceTimer = 0;
            handleMessage(event.data);
        };
        channel.postMessage({ t: 'hello' });
        graceTimer = window.setTimeout(function () {
            if (transport && transport.kind === 'channel') {
                closeTransport();
                startEventSource();
            }
        }, CHANNEL_GRACE_MS);
    }

    function onPortMessage(event) {
        window.clearTimeout(handshakeTimer);
        handshakeTimer = 0;
        handleMessage(event.data);
    }

    function startTransport() {
        if (eventsUrl === '') eventsUrl = new URL('events', document.baseURI).href;
        fallbackTaken = false;
        if (typeof SharedWorker === 'function') {
            try {
                const worker = new SharedWorker(WORKER_PATH, { name: WORKER_NAME });
                const port = worker.port;
                port.addEventListener('message', onPortMessage);
                if (typeof port.start === 'function') port.start();
                transport = { kind: 'worker', worker: worker, port: port };
                port.postMessage({ t: 'start', path: eventsUrl });
                handshakeTimer = window.setTimeout(function () {
                    if (!transport || transport.kind !== 'worker') return;
                    closeTransport();
                    startChannel();
                }, HANDSHAKE_MS);
                return;
            } catch (error) {
                // No worker on this origin - a page opened from the filesystem, or a blocked scheme.
                transport = null;
            }
        }
        startChannel();
    }

    // Public surface ----------------------------------------------------------------------------------------

    function connect() {
        if (started) return;
        started = true;
        ensureSession();
        startTransport();
    }

    function reconnect() {
        closeTransport();
        started = true;
        csrfToken = '';
        sessionPromise = null;
        setConnection('connecting', true);
        ensureSession();
        startTransport();
    }

    ce.api = {
        on: on,
        connect: connect,
        reconnect: reconnect,
        connection: function () {
            return connection;
        },
        session: session,
        status: status,
        prefs: prefs,
        putPrefs: putPrefs,
        command: command,
        send: send,
        bytes: bytes,
        text: text
    };
}(window.ce = window.ce || {}));
