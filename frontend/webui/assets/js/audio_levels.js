// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Audio page's first card: every sound device that is connected, how loud it is right now, and what is recorded of
// it. It answers before a recording what otherwise only the finished file does - that the voice chat plays on a headset
// nobody records, or that the microphone is muted.
//
// The levels come from GET api/v1/audio/levels while the card is on screen. That answer also names every connected
// device, so a headset that is plugged in or a new Windows default reaches js/devices.js, and with it every device row,
// without a reload. A microphone has a level only while somebody records it; its Test button does that for a few seconds
// (POST api/v1/audio/listen).

(function (ce) {
    'use strict';

    const POLL_MS = 250;
    const RETRY_MS = 3000;
    // How long an output counts as playing after its last sound: music pauses, and a hint must not blink with it.
    const PLAYING_MS = 8000;

    function trackWords(tracks) {
        if (tracks.length < 2) return tracks.length === 0 ? '' : 'Track ' + tracks[0];
        return 'Tracks ' + tracks.slice(0, -1).join(', ') + ' and ' + tracks[tracks.length - 1];
    }

    // The lines of the card. `endpoints` is the device list, `levels` the latest answer, `routing` what is recorded
    // (js/audio_routing_model.js), `heard` a Map of when each output last played, kept by the caller, `now` the time.
    function lines(endpoints, levels, routing, heard, now) {
        const full = ce.audioRoutingModel.additionProblem(routing, 'SystemAudio');
        const byId = new Map();
        levels.forEach(function (entry) { byId.set(entry.id, entry); });
        return endpoints.filter(function (item) { return byId.has(item.id); }).map(function (item) {
            const entry = byId.get(item.id);
            const output = item.kind === 'render';
            const level = typeof entry.level === 'number' ? entry.level : null;
            if (output && level > 0) heard.set(item.id, now);
            const sources = routing.rows.filter(function (row) {
                return row.enabled && row.endpoint && row.endpoint.id === item.id;
            });
            const tracks = [];
            sources.forEach(function (row) {
                row.tracks.forEach(function (track) { if (tracks.indexOf(track) < 0) tracks.push(track); });
            });
            tracks.sort(function (left, right) { return left - right; });
            const roles = [];
            if (entry.default) roles.push('Default');
            if (entry.communications && !entry.default) roles.push('Calls');
            return {
                id: item.id,
                output: output,
                name: ce.audioDevices.labelOf(item, endpoints),
                roles: roles,
                level: level,
                recorded: tracks.length === 0 ? 'Not recorded' : trackWords(tracks),
                missed: output && tracks.length === 0 && heard.has(item.id) && now - heard.get(item.id) < PLAYING_MS,
                full: output ? full : ''  // why no further output can be recorded; '' when one can
            };
        });
    }

    function build() {
        const dom = ce.dom;
        const list = dom.el('ul', { class: 'audio-levels' });
        const empty = dom.el('p', { class: 'empty', text: 'Windows lists no sound device.' });
        const problem = dom.el('p', { class: 'settings__notice', attrs: { role: 'status' }, hidden: true });
        const hint = dom.el('p', {
            class: 'card__hint',
            text: 'Test opens a microphone for a few seconds to show its level; nothing is recorded. A Bluetooth headset ' +
                'switches to call quality for that time.'
        });
        const node = dom.el('div', { class: 'audio-levels__card' }, [list, empty, problem, hint]);
        const heard = new Map();
        const shown = new Map();  // one line per device, kept while it is connected: a repaint must not lose the focus
        let levels = null;
        let testing = '';
        let testOver = null;  // the timer that takes a finished test off its button
        let timer = null;
        let over = false;

        function say(text) {
            problem.textContent = text;
            problem.hidden = text === '';
        }

        function closeMicrophone() {
            ce.api.send('POST', 'api/v1/audio/listen', { device: '' });
        }

        function test(id) {
            const start = testing !== id;
            ce.api.send('POST', 'api/v1/audio/listen', { device: start ? id : '' }).then(function (result) {
                const ok = result && result.ok;
                if (over) {
                    if (ok && start) closeMicrophone();  // the page was left while it was being opened
                    return;
                }
                window.clearTimeout(testOver);
                testing = ok && start ? id : '';
                say(ok ? '' : (result && result.message) || 'The microphone could not be opened.');
                if (testing !== '') {
                    testOver = window.setTimeout(function () {
                        testing = '';
                        paint();
                    }, (Number(result.data && result.data.seconds) || 0) * 1000);
                }
                paint();
            });
        }

        // Records an output that plays unheard, on a track of its own (js/audio_routing_model.js).
        function record(id) {
            const settings = ce.store.at('global');
            const written = ce.store.globalStored('SystemAudio.enabled') !== null;
            ce.audioRoutingModel.additionFor(ce.trackPicker.routing(), 'SystemAudio', written, id).forEach(function (edit) {
                settings.set(edit.key, edit.value);
            });
        }

        function deviceLine(item) {
            const name = dom.el('span', { class: 'audio-levels__name', text: item.name });
            const roles = dom.el('span', { class: 'audio-levels__roles' });
            const fill = dom.el('div', { class: 'meter__fill' });
            const meter = dom.el('div', {
                class: 'meter audio-levels__meter',
                attrs: { role: 'meter', 'aria-valuemin': '0', 'aria-valuemax': '100', 'aria-label': 'Level of ' + item.name }
            }, [fill]);
            const recorded = dom.el('span', { class: 'audio-levels__recorded' });
            const button = dom.el('button', { class: 'button button--quiet', attrs: { type: 'button' } });
            button.addEventListener('click', function () { (item.output ? record : test)(item.id); });
            const missed = dom.el('span');
            const warning = dom.el('p', { class: 'audio-levels__warning', attrs: { role: 'status' }, hidden: true }, [
                ce.icons.create('alert'), missed
            ]);
            const row = dom.el('li', { class: 'audio-levels__row', attrs: { 'data-device': item.id } }, [
                ce.icons.create(item.output ? 'audio' : 'microphone'),
                dom.el('div', { class: 'audio-levels__words' }, [name, roles]),
                meter, recorded, button, warning
            ]);
            return {
                node: row,
                set: function (next) {
                    dom.set(name, next.name);
                    roles.textContent = next.roles.join(' · ');
                    const level = next.level === null ? 0 : next.level;
                    fill.style.setProperty('--fill', level + '%');
                    meter.setAttribute('aria-valuenow', String(level));
                    meter.classList.toggle('audio-levels__meter--off', next.level === null);
                    dom.set(recorded, next.recorded);
                    warning.hidden = !next.missed;
                    dom.set(missed, 'Sound is playing here, but this device is not recorded.' +
                        (next.full === '' ? '' : ' ' + next.full));
                    button.hidden = item.output && (!next.missed || next.full !== '' || ce.store.scope() !== 'global');
                    dom.set(button, item.output ? 'Record it' : testing === item.id ? 'Stop' : 'Test');
                    button.setAttribute('aria-label', button.textContent + ': ' + next.name);
                }
            };
        }

        function paint() {
            const items = levels === null ? [] : lines(ce.devices.audio(), levels, ce.trackPicker.routing(), heard, Date.now());
            shown.forEach(function (line, id) {
                if (items.some(function (item) { return item.id === id; })) return;
                line.node.remove();
                shown.delete(id);
            });
            items.forEach(function (item) {
                if (!shown.has(item.id)) {
                    shown.set(item.id, deviceLine(item));
                    list.appendChild(shown.get(item.id).node);
                }
                shown.get(item.id).set(item);
            });
            empty.hidden = levels === null || items.length !== 0;
            hint.hidden = !items.some(function (item) { return !item.output; });
        }

        function poll() {
            if (over) return;
            if (document.hidden) {
                timer = window.setTimeout(poll, POLL_MS);
                return;
            }
            ce.api.send('GET', 'api/v1/audio/levels').then(function (result) {
                if (over) return;
                const ok = result && result.ok && result.data && Array.isArray(result.data.endpoints);
                if (ok) {
                    levels = result.data.endpoints;
                    ce.devices.sawAudio(levels);
                    paint();
                }
                timer = window.setTimeout(poll, ok ? POLL_MS : RETRY_MS);
            });
        }

        const release = ce.store.subscribe(paint);
        const releaseDevices = ce.devices.onChange(paint);
        paint();
        poll();
        return {
            node: node,
            destroy: function () {
                over = true;
                window.clearTimeout(timer);
                window.clearTimeout(testOver);
                release();
                releaseDevices();
                // Leaving the page ends a test at once instead of leaving the microphone open.
                if (testing !== '') closeMicrophone();
            }
        };
    }

    ce.cards.register('audio_levels', { build: build });
    ce.audioLevels = { lines: lines };
}(window.ce = window.ce || {}));
