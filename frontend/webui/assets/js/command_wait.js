// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Waiting for the runtime's answer to a command a route admitted (the `command` event, frontend/webui/webui_events.h).
//
// A route that admits a command answers with its request id before the engine has run it: a settings apply answers
// {"revision":..,"request":N} and config.ini is written afterwards on the engine thread. Only the `command` event says
// whether that worked, so a caller that must not report success early waits here for its own request. A completion can
// arrive before the route's answer has been read, so finished requests are kept (a bounded few) for a late wait.
//
// `wait` never hangs a caller for good: when the stream is down no event can come, so after `limitMs` it resolves null
// and the caller decides from what it can read itself (the store compares the settings revision).

(function (ce) {
    'use strict';

    const KEEP = 32;
    const finished = new Map();
    const waiting = new Map();

    function finish(payload) {
        if (!payload || typeof payload.request !== 'number' || payload.request <= 0) return;
        const answer = {
            ok: payload.ok === true,
            canceled: payload.canceled === true,
            message: typeof payload.message === 'string' ? payload.message : ''
        };
        const resolve = waiting.get(payload.request);
        if (resolve) {
            waiting.delete(payload.request);
            resolve(answer);
            return;
        }
        finished.set(payload.request, answer);
        if (finished.size > KEEP) finished.delete(finished.keys().next().value);
    }

    // Resolves { ok, canceled, message } once the request finished, or null after `limitMs` without an answer.
    function wait(request, limitMs) {
        if (typeof request !== 'number' || request <= 0) return Promise.resolve({ ok: true, canceled: false, message: '' });
        if (finished.has(request)) {
            const answer = finished.get(request);
            finished.delete(request);
            return Promise.resolve(answer);
        }
        return new Promise(function (resolve) {
            const timer = setTimeout(function () {
                if (waiting.get(request) !== settle) return;
                waiting.delete(request);
                resolve(null);
            }, limitMs);
            function settle(answer) {
                clearTimeout(timer);
                resolve(answer);
            }
            waiting.set(request, settle);
        });
    }

    ce.commands = { finish: finish, wait: wait };
}(window.ce = window.ce || {}));
