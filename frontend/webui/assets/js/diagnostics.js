// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Settings page's Backup and logs tab, its read-only half (the web UI plan, section 10: "raw config.ini (read-only),
// logs, 'Copy diagnostic summary' (redacted)"), as three card sources the layout names (js/card_sources.js):
//
// - settings_text: the settings file as it stands (`GET api/v1/diagnostics/config`), comments included. A value the
//   schema flags secret is masked until "Show secret values" is turned on, and every value is masked while the schema
//   is unknown, because nothing can then be told apart from a secret.
// - session_logs: a session folder, one of its text logs, and the end of that log (`.../logs`, `.../logs/files`,
//   `.../logs/tail`), read when asked and never on a timer.
// - redacted_summary: the redacted text the server builds (`.../summary`), shown before it is copied, so a person sees
//   exactly what a bug report would carry.
//
// Every text reaches the DOM through textContent (js/dom.js); a log line is data, never markup.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const ROUTES = {
        config: 'api/v1/diagnostics/config',
        logs: 'api/v1/diagnostics/logs',
        files: 'api/v1/diagnostics/logs/files',
        tail: 'api/v1/diagnostics/logs/tail',
        summary: 'api/v1/diagnostics/summary'
    };
    const MASK = '••••••';

    // The settings file with the secret values masked: one pass over its lines, the section each key sits in, and the
    // store's own flag lookup for "Section.key" (a profile's "Profile.<name>.Section.key" included).
    function maskSecrets(text, reveal) {
        if (reveal) return text;
        const known = ce.store && typeof ce.store.schemaLoaded === 'function' && ce.store.schemaLoaded();
        let section = '';
        return String(text).split('\n').map(function (line) {
            const trimmed = line.trim();
            if (trimmed.charAt(0) === '[') {
                const end = trimmed.indexOf(']');
                section = end > 0 ? trimmed.slice(1, end).trim() : '';
                return line;
            }
            if (trimmed === '' || trimmed.charAt(0) === ';' || trimmed.charAt(0) === '#') return line;
            const equals = line.indexOf('=');
            if (equals < 0) return line;
            const key = line.slice(0, equals).trim();
            const value = line.slice(equals + 1).replace(/\r$/, '');
            if (value.trim() === '') return line;
            const flags = known ? ce.store.flags(section === '' ? key : section + '.' + key) : ['secret'];
            if (!Array.isArray(flags) || flags.indexOf('secret') < 0) return line;
            return line.slice(0, equals + 1) + MASK + (line.endsWith('\r') ? '\r' : '');
        }).join('\n');
    }

    function textBox(label) {
        return dom.el('pre', {
            class: 'diagnostics__text',
            attrs: { tabindex: '0', 'aria-label': label }
        });
    }

    // The text routes answer text/plain, so the body is read as bytes and decoded here rather than as JSON; a refusal
    // is the routes' ordinary JSON document, whose sentence js/api.js has already read.
    function getText(route) {
        return ce.api.bytes(route).then(function (result) {
            if (!result.ok) return result;
            const text = new TextDecoder('utf-8').decode(result.buffer);
            const headers = result.headers;
            const cut = Boolean(headers) && typeof headers.get === 'function' && headers.get('X-CE-Cut') === '1';
            return { ok: true, status: result.status, text: text, cut: cut };
        });
    }

    function bodyOf(result) {
        return result && typeof result.text === 'string' ? result.text : '';
    }

    // ---- The settings file -----------------------------------------------------------------------------------------

    function buildSettingsText() {
        const box = textBox('The settings file');
        const note = dom.el('p', { class: 'card__hint' });
        const load = dom.el('button', { class: 'button', attrs: { type: 'button' }, text: 'Show the settings file' });
        const revealInput = dom.el('input', { attrs: { type: 'checkbox', id: 'diagnostics-reveal' } });
        const reveal = dom.el('label', { class: 'diagnostics__reveal', attrs: { for: 'diagnostics-reveal' } }, [
            revealInput, dom.el('span', { text: 'Show secret values' })
        ]);
        box.hidden = true;
        reveal.hidden = true;
        let raw = '';
        function paint() {
            box.textContent = maskSecrets(raw, revealInput.checked);
        }
        revealInput.addEventListener('change', paint);
        load.addEventListener('click', function () {
            load.disabled = true;
            note.textContent = 'Reading the settings file…';
            getText(ROUTES.config).then(function (result) {
                load.disabled = false;
                load.textContent = 'Read it again';
                if (!result.ok) {
                    note.textContent = result.message;
                    return;
                }
                raw = bodyOf(result);
                note.textContent = 'Read only: change a setting on its page, or open the file in your editor.';
                box.hidden = false;
                reveal.hidden = false;
                paint();
            });
        });
        return {
            node: dom.el('div', { class: 'diagnostics' }, [
                dom.el('div', { class: 'card__actions' }, [load, reveal]), note, box
            ])
        };
    }

    // ---- Session logs ----------------------------------------------------------------------------------------------

    function buildSessionLogs() {
        const sessions = dom.el('select', { class: 'select', attrs: { 'aria-label': 'Session' } });
        const files = dom.el('select', { class: 'select', attrs: { 'aria-label': 'Log file' } });
        const load = dom.el('button', { class: 'button', attrs: { type: 'button' }, text: 'Show session logs' });
        const show = dom.el('button', { class: 'button', attrs: { type: 'button' }, text: 'Show the end of the log' });
        const note = dom.el('p', { class: 'card__hint' });
        const box = textBox('The end of the log');
        sessions.hidden = true;
        files.hidden = true;
        show.hidden = true;
        box.hidden = true;

        function option(value, text) {
            return dom.el('option', { attrs: { value: value }, text: text });
        }

        function loadFiles() {
            dom.clear(files);
            show.disabled = true;
            const session = sessions.value;
            if (session === '') return;
            ce.api.send('GET', ROUTES.files + '?session=' + encodeURIComponent(session)).then(function (result) {
                const list = result.ok && result.data && Array.isArray(result.data.files) ? result.data.files : [];
                list.forEach(function (file) {
                    if (file && typeof file.name === 'string') {
                        files.appendChild(option(file.name, file.name + ' (' + ce.format.bytes(file.size) + ')'));
                    }
                });
                files.hidden = list.length === 0;
                show.hidden = list.length === 0;
                show.disabled = list.length === 0;
                note.textContent = !result.ok ? result.message
                    : (list.length === 0 ? 'This session wrote no text log.' : '');
            });
        }

        load.addEventListener('click', function () {
            load.disabled = true;
            note.textContent = 'Reading the session-log folder…';
            ce.api.send('GET', ROUTES.logs).then(function (result) {
                load.disabled = false;
                load.textContent = 'Read the list again';
                dom.clear(sessions);
                const data = result.ok && result.data ? result.data : {};
                if (!result.ok || data.available === false) {
                    note.textContent = result.ok ? (data.message || '') : result.message;
                    return;
                }
                const list = Array.isArray(data.sessions) ? data.sessions : [];
                list.forEach(function (session) {
                    if (session && typeof session.name === 'string') sessions.appendChild(option(session.name, session.name));
                });
                sessions.hidden = list.length === 0;
                note.textContent = list.length === 0 ? 'No session has written logs yet.' : '';
                loadFiles();
            });
        });
        sessions.addEventListener('change', loadFiles);
        show.addEventListener('click', function () {
            show.disabled = true;
            const query = '?session=' + encodeURIComponent(sessions.value) + '&file=' + encodeURIComponent(files.value);
            getText(ROUTES.tail + query).then(function (result) {
                show.disabled = false;
                if (!result.ok) {
                    note.textContent = result.message;
                    return;
                }
                box.textContent = bodyOf(result);
                box.hidden = false;
                note.textContent = result.cut ? 'The end of a longer log: the lines before it are in the file.' : '';
                box.scrollTop = box.scrollHeight;
            });
        });
        return {
            node: dom.el('div', { class: 'diagnostics' }, [
                dom.el('div', { class: 'card__actions diagnostics__pickers' }, [load, sessions, files, show]), note, box
            ])
        };
    }

    // ---- The diagnostic summary ------------------------------------------------------------------------------------

    function buildSummary() {
        const build = dom.el('button', { class: 'button', attrs: { type: 'button' }, text: 'Show the summary' });
        const copy = dom.el('button', {
            class: 'button button--primary',
            attrs: { type: 'button' },
            text: 'Copy diagnostic summary'
        });
        const note = dom.el('p', {
            class: 'card__hint',
            text: 'A short text for a bug report: versions, Windows, what Capture Engine is doing and your stored ' +
                'settings. Secret values, your user name, your computer\'s name and your profile folder are left out.'
        });
        const box = textBox('The diagnostic summary');
        box.hidden = true;
        let text = '';

        function fetchSummary() {
            return getText(ROUTES.summary).then(function (result) {
                if (!result.ok) {
                    note.textContent = result.message;
                    return false;
                }
                text = bodyOf(result);
                box.textContent = text;
                box.hidden = false;
                return true;
            });
        }

        build.addEventListener('click', function () {
            build.disabled = true;
            fetchSummary().then(function () { build.disabled = false; });
        });
        copy.addEventListener('click', function () {
            copy.disabled = true;
            fetchSummary().then(function (ok) {
                copy.disabled = false;
                if (!ok) return;
                const clipboard = navigator.clipboard;
                if (!clipboard || typeof clipboard.writeText !== 'function') {
                    note.textContent = 'This browser does not let the page copy. Select the text below and copy it.';
                    return;
                }
                clipboard.writeText(text).then(function () {
                    if (ce.shell && typeof ce.shell.toast === 'function') ce.shell.toast('Copied the diagnostic summary.');
                }, function () {
                    note.textContent = 'The browser refused to copy. Select the text below and copy it.';
                });
            });
        });
        return {
            node: dom.el('div', { class: 'diagnostics' }, [
                note, dom.el('div', { class: 'card__actions' }, [copy, build]), box
            ])
        };
    }

    ce.cards.register('settings_text', { build: buildSettingsText });
    ce.cards.register('session_logs', { build: buildSessionLogs });
    ce.cards.register('redacted_summary', { build: buildSummary });
    ce.diagnostics = { maskSecrets: maskSecrets };
}(window.ce = window.ce || {}));
