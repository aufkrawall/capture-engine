// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// SharedWorker entry point for the server-sent event stream.
//
// One browser profile owns one EventSource per page origin: the first page constructs this worker, and every
// page then reads the same events from its own port instead of holding a stream of its own. The worker also
// republishes every message on a BroadcastChannel, which is the documented fallback for a page whose port
// handshake failed - api.js walks port, then channel, then a plain EventSource of its own, so exactly one of
// the three is ever active for a page.
//
// Protocol: plain structured-clone objects in both directions, never strings.
//   page -> worker  { t: 'start', path: '<absolute events URL>' }  first message of a page
//                   { t: 'close' }                                 this page stops listening
//                   { t: 'stop' }                                  a page found the session's server gone: close
//                                                                  the stream for every page instead of retrying
//                   { t: 'hello' }                                 channel only: asks for the current state
//   worker -> page  { t: 'state', state: 'connecting'|'live'|'reconnecting'|'closed' }
//                   { t: 'event', name: '<event name>', data: <payload> }
// Every outgoing message also carries `seq` (a per-worker counter) and `path` (the stream it belongs to).
//
// The file is inert when a page loads it as a classic script: the scope guard below makes the module a no-op
// outside a SharedWorker, so a stray <script> tag cannot open a second stream.

(function () {
    'use strict';

    const EVENT_NAMES = ['status', 'toast', 'settings', 'agent', 'recording', 'replay', 'screenshot', 'hotkey', 'command'];
    const CHANNEL_NAME = 'ce-webui-events';
    const STATES = ['connecting', 'live', 'reconnecting', 'closed'];
    const CLOSED_READY_STATE = 2;  // EventSource.CLOSED; CONNECTING is 0 and means the browser is retrying

    if (typeof SharedWorkerGlobalScope === 'undefined') return;
    if (!(self instanceof SharedWorkerGlobalScope)) return;

    const ports = new Set();
    let channel = null;
    let source = null;
    let state = 'connecting';
    let streamPath = '';
    let sequence = 0;

    function openChannel() {
        if (typeof BroadcastChannel !== 'function') return null;
        try {
            return new BroadcastChannel(CHANNEL_NAME);
        } catch (error) {
            return null;
        }
    }

    function envelope(payload) {
        sequence += 1;
        return {
            t: payload.t,
            state: payload.state,
            name: payload.name,
            data: payload.data,
            seq: sequence,
            path: streamPath
        };
    }

    function publish(payload) {
        const message = envelope(payload);
        ports.forEach(function (port) {
            try {
                port.postMessage(message);
            } catch (error) {
                ports.delete(port);
            }
        });
        if (!channel) return;
        try {
            channel.postMessage(message);
        } catch (error) {
            // No listener on the channel; the ports above already received the message.
        }
    }

    function publishState() {
        publish({ t: 'state', state: state });
    }

    function setState(next) {
        if (STATES.indexOf(next) < 0 || state === next) return;
        state = next;
        publishState();
    }

    function parse(text) {
        if (typeof text !== 'string' || text === '') return null;
        try {
            return JSON.parse(text);
        } catch (error) {
            return null;
        }
    }

    function startSource(path) {
        if (source) return;
        if (typeof path === 'string' && path !== '') streamPath = path;
        if (streamPath === '') return;
        if (typeof EventSource !== 'function') {
            // A worker without EventSource cannot be the producer; the pages fall back to their own stream.
            setState('closed');
            return;
        }
        let stream;
        try {
            stream = new EventSource(streamPath);
        } catch (error) {
            setState('closed');
            return;
        }
        source = stream;
        stream.addEventListener('open', function () {
            setState('live');
        });
        stream.addEventListener('error', function () {
            setState(stream.readyState === CLOSED_READY_STATE ? 'closed' : 'reconnecting');
        });
        EVENT_NAMES.forEach(function (name) {
            stream.addEventListener(name, function (event) {
                const data = parse(event.data);
                if (data === null) return;
                if (state !== 'live') setState('live');
                publish({ t: 'event', name: name, data: data });
            });
        });
    }

    function onChannelMessage(event) {
        const message = event && event.data ? event.data : {};
        if (message.t !== 'hello' || !channel) return;
        publishState();
    }

    channel = openChannel();
    if (channel) channel.onmessage = onChannelMessage;

    self.onconnect = function (event) {
        const port = event && event.ports ? event.ports[0] : null;
        if (!port) return;
        ports.add(port);
        port.onmessage = function (messageEvent) {
            const message = messageEvent && messageEvent.data ? messageEvent.data : {};
            if (message.t === 'start') {
                startSource(message.path);
                publishState();
            } else if (message.t === 'close') {
                ports.delete(port);
            } else if (message.t === 'stop') {
                if (source) {
                    source.close();
                    source = null;
                }
                setState('closed');
            }
        };
        if (typeof port.start === 'function') port.start();
    };
}());
