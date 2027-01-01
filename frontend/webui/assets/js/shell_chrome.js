// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The shell's live chrome: the state chip under the brand, the Record button and the search box in the top bar.
//
// All three answer the same question on every page - "is Capture Engine ready, and is it recording?" - so they read
// the same document the Home page reads: GET api/v1/status for the first paint and after a reconnect, then the 4 Hz
// `status` event (webui_events.h). Nothing is invented: a page that has no status yet says "Connecting", and a field
// the payload does not carry is left out of the chip rather than guessed.
//
// The Record button sends the same commands the Home page sends (recording/start with mode video, recording/stop),
// and names the hotkey the settings hold for it, so the page teaches the in-game key while it offers the click. The
// other actions - streaming, screenshot, replay buffer, audio only, benchmark, overlay - are the menu beside it
// (js/record_menu.js).
// js/boot.js mounts this once the shell exists; it owns no page state and survives every page change.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const fmt = ce.format;

    // Config default for [Hotkeys] start_stop (common/config/config_load_misc.cpp): an empty value falls back to it.
    const START_STOP_KEY = 'Hotkeys.start_stop';
    const START_STOP_FALLBACK = 'F9';

    const MODE_DETAIL = Object.freeze({
        video: 'REC',
        replay_buffer: 'Replay buffer',
        audio: 'Audio only',
        stream: 'Streaming'
    });

    const MODIFIER_NAMES = Object.freeze({
        ctrl: 'Ctrl',
        control: 'Ctrl',
        shift: 'Shift',
        alt: 'Alt',
        win: 'Win'
    });

    const els = {};
    let status = null;
    let connection = 'connecting';
    let busy = false;

    function running(recording) {
        return recording.state === 'live' || recording.state === 'starting';
    }

    // "ctrl+shift+F9" -> ["Ctrl", "Shift", "F9"]: the stored chord, spelled the way a keyboard prints it.
    function keyNames(combo) {
        if (typeof combo !== 'string' || combo.trim() === '') return [];
        return combo.split('+').map(function (part) {
            const name = part.trim();
            const lower = name.toLowerCase();
            if (Object.prototype.hasOwnProperty.call(MODIFIER_NAMES, lower)) return MODIFIER_NAMES[lower];
            // F9, F12, ESC, TAB: short names read best as printed on the cap; longer ones as a word.
            if (name.length <= 3) return name.toUpperCase();
            return name.charAt(0).toUpperCase() + name.slice(1).toLowerCase();
        }).filter(function (name) {
            return name !== '';
        });
    }

    function keys(combo) {
        const names = keyNames(combo);
        if (names.length === 0) return null;
        return dom.el('span', { class: 'kbd', attrs: { 'aria-hidden': 'true' } }, names.map(function (name) {
            return dom.el('span', { class: 'kbd__key', text: name });
        }));
    }

    // The chord a hotkey row holds, with the runtime's own fallback for the one key that always has one.
    function hotkey(key) {
        const value = ce.store && typeof ce.store.value === 'function' ? ce.store.value(key) : '';
        const text = typeof value === 'string' ? value.trim() : '';
        if (text === '' && key === START_STOP_KEY) return START_STOP_FALLBACK;
        return text;
    }

    function hotkeyText(key) {
        return keyNames(hotkey(key)).join(' + ');
    }

    // State chip -------------------------------------------------------------------------------------------------

    function chipState() {
        if (connection === 'closed') return { tone: 'dot--red', text: 'Closed', detail: '' };
        if (!status) return { tone: 'dot--amber', text: 'Connecting', detail: '' };
        const recording = status.recording || {};
        const finalizing = Number.isFinite(status.finalizing) ? status.finalizing : 0;
        if (status.state === 'failed') return { tone: 'dot--red', text: 'Engine stopped', detail: 'See Home' };
        if (status.state === 'starting') return { tone: 'dot--amber', text: 'Starting', detail: '' };
        if (recording.state === 'live') {
            return {
                tone: 'dot--live',
                live: true,
                text: fmt.duration(recording.elapsedMs),
                detail: MODE_DETAIL[recording.mode] || 'REC'
            };
        }
        if (recording.state === 'starting') return { tone: 'dot--live', live: true, text: 'Starting', detail: '' };
        if (recording.state === 'stopping') return { tone: 'dot--amber', text: 'Stopping', detail: '' };
        if (finalizing > 0) return { tone: 'dot--amber', text: 'Finishing file', detail: '' };
        if (status.repair === 'running') return { tone: 'dot--amber', text: 'Repairing', detail: 'Recording' };
        const target = status.target && typeof status.target.process === 'string' ? status.target.process : '';
        return { tone: 'dot--green', text: 'Ready', detail: target !== '' ? target : 'No game' };
    }

    function renderChip() {
        if (!els.chip) return;
        const state = chipState();
        els.chip.className = state.live ? 'state-chip state-chip--live' : 'state-chip';
        els.chipDot.className = 'dot ' + state.tone;
        els.chipText.textContent = state.text;
        els.chipDetail.textContent = state.detail;
        els.chip.setAttribute('title', state.detail ? state.text + ' - ' + state.detail : state.text);
    }

    function buildChip(host) {
        els.chipDot = dom.el('span', { class: 'dot dot--amber', attrs: { 'aria-hidden': 'true' } });
        els.chipText = dom.el('span', { class: 'state-chip__text', text: 'Connecting' });
        els.chipDetail = dom.el('span', { class: 'state-chip__detail' });
        els.chip = dom.el('div', { class: 'state-chip', attrs: { role: 'status' } },
            [els.chipDot, els.chipText, els.chipDetail]);
        host.appendChild(els.chip);
    }

    // The version under the brand; in the narrow sidebar, which has no room for words, it is the icon's tooltip.
    function showVersion() {
        ce.api.session().then(function (result) {
            const version = result.ok && result.data ? result.data.appVersion : '';
            const line = document.getElementById('app-version');
            const brand = document.getElementById('sidebar-brand');
            if (!line || !brand || typeof version !== 'string' || version === '') return;
            line.textContent = 'Version ' + version;
            line.hidden = false;
            brand.setAttribute('title', 'Capture Engine ' + version);
        });
    }

    // Top bar actions --------------------------------------------------------------------------------------------

    function renderRecord() {
        if (!els.record) return;
        const recording = status && status.recording ? status.recording : {};
        const finalizing = status && Number.isFinite(status.finalizing) ? status.finalizing : 0;
        const live = running(recording);
        dom.clear(els.record);
        els.record.appendChild(ce.icons.create(live ? 'stop' : 'record'));
        els.record.appendChild(dom.el('span', { text: live ? 'Stop' : 'Record' }));
        const chord = live ? null : keys(hotkey(START_STOP_KEY));
        if (chord) els.record.appendChild(chord);
        const hint = hotkeyText(START_STOP_KEY);
        const stop = recording.mode === 'stream' ? 'Stop streaming' : 'Stop recording';
        const label = live ? stop : 'Start recording' + (hint ? ' (in game: ' + hint + ')' : '');
        els.record.setAttribute('title', label);
        els.record.setAttribute('aria-label', label);
        els.record.disabled = busy || !status || connection !== 'live' || finalizing > 0 ||
            recording.state === 'stopping' || status.state !== 'ready';
        els.saveReplay.hidden = !(live && recording.mode === 'replay_buffer');
        els.saveReplay.disabled = busy || finalizing > 0;
        els.menu.render(status, connection);
    }

    function run(name, body) {
        busy = true;
        renderRecord();
        ce.api.command(name, body).then(function (result) {
            busy = false;
            if (!result.ok && ce.shell) ce.shell.toast(result.message, 'error');
            renderRecord();
        });
    }

    function buildActions(host) {
        const search = dom.el('button', {
            class: 'searchbox',
            attrs: { type: 'button', 'aria-label': 'Search settings, games and pages', title: 'Search settings, games and pages' }
        }, [
            ce.icons.create('search'),
            dom.el('span', { text: 'Search' }),
            keys('Ctrl+K')
        ]);
        search.addEventListener('click', function () {
            if (ce.palette) ce.palette.open();
        });
        els.saveReplay = dom.el('button', {
            class: 'button',
            attrs: { type: 'button' },
            hidden: true
        }, [ce.icons.create('replay'), dom.el('span', { text: 'Save replay' })]);
        els.saveReplay.addEventListener('click', function () {
            run('replay/save', {});
        });
        els.record = dom.el('button', { class: 'button button--record', attrs: { type: 'button' } });
        els.record.addEventListener('click', function () {
            const recording = status && status.recording ? status.recording : {};
            run(running(recording) ? 'recording/stop' : 'recording/start',
                running(recording) ? {} : { mode: 'video' });
        });
        els.menu = ce.recordMenu.build(run);
        ce.palette.register('record', els.menu.items);
        host.appendChild(search);
        host.appendChild(els.saveReplay);
        host.appendChild(dom.el('div', { class: 'record' }, [els.record, els.menu.toggle, els.menu.menu]));
    }

    // Lifecycle --------------------------------------------------------------------------------------------------

    function render() {
        renderChip();
        renderRecord();
    }

    function load() {
        ce.api.status().then(function (result) {
            if (result.ok) {
                status = result.data || null;
                render();
            }
        });
    }

    function mount() {
        const statusHost = document.getElementById('sidebar-status');
        const actionHost = document.getElementById('shell-actions');
        if (statusHost) buildChip(statusHost);
        if (actionHost) buildActions(actionHost);
        ce.api.on('status', function (payload) {
            status = payload && typeof payload === 'object' ? payload : null;
            render();
        });
        ce.api.on('recording', load);
        ce.api.on('connection', function (state) {
            connection = state;
            if (state === 'live') load();
            render();
        });
        // A changed hotkey row changes the key the button names.
        if (ce.store && typeof ce.store.subscribe === 'function') ce.store.subscribe(renderRecord);
        connection = ce.api.connection();
        render();
        load();
        showVersion();
    }

    ce.chrome = {
        mount: mount,
        keys: keys,
        // The keys of a hotkey row as key caps, or null while the row holds none.
        hotkeyKeys: function (key) {
            return keys(hotkey(key));
        },
        hotkeyText: hotkeyText,
        status: function () {
            return status;
        }
    };
}(window.ce = window.ce || {}));
