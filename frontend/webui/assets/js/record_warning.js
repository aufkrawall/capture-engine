// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The "not recording" warning of the Games page: whether Capture Engine reminds you while one of your games runs and
// nothing is being recorded. Every listed game gets it, so the switch stands on the page that lists them.
//
// Two windows can show it. The corner of the screen needs no injection ([DesktopOverlay]), and the in-game overlay
// reaches the games that are injected ([Overlay]), where the corner window stays away. The same settings have rows on
// the Overlay page; what one of the corner window's modes means is written down here once.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    const SCOPE = 'global';
    const KEYS = {
        corner: 'DesktopOverlay.enabled', mode: 'DesktopOverlay.mode', overlay: 'Overlay.warn_not_recording'
    };
    // The corner window's modes as the warning on and off; the recording dot is the same in both modes of a pair.
    const MODES = [{ on: '1', off: '0' }, { on: '2', off: '3' }];
    const WARNING_ONLY = '2';

    function cornerOn(enabled, mode) {
        return enabled === 'true' && MODES.some(function (pair) { return pair.on === mode; });
    }

    // What the corner window's switch writes. Off leaves the window itself on, because it also reports a saved clip and an
    // overloaded encoder; on brings back only the warning where the window was off altogether.
    function cornerValues(on, enabled, mode) {
        const values = {};
        if (on && enabled !== 'true') {
            values[KEYS.corner] = 'true';
            values[KEYS.mode] = WARNING_ONLY;
            return values;
        }
        const pair = MODES.filter(function (item) { return item.on === mode || item.off === mode; })[0] || MODES[1];
        values[KEYS.mode] = on ? pair.on : pair.off;
        return values;
    }

    // `save(values)` writes the global settings and resolves to whether they were saved.
    function build(save) {
        function read(key) {
            return ce.store.at(SCOPE).value(key);
        }

        function option(label, help, isOn, valuesFor) {
            const input = dom.el('input', { class: 'switch__input', attrs: { type: 'checkbox' } });
            const node = dom.el('label', { class: 'switch record-warning__option', attrs: { title: help } }, [
                input,
                dom.el('span', { class: 'switch__track', attrs: { 'aria-hidden': 'true' } }),
                dom.el('span', { text: label })
            ]);
            function paint() { input.checked = isOn(); }
            input.addEventListener('change', function () {
                input.disabled = true;
                save(valuesFor(input.checked)).then(function () {
                    input.disabled = false;
                    // What was saved, or - when it was refused - what still holds.
                    paint();
                });
            });
            return { node: node, paint: paint };
        }

        const corner = option('In a screen corner',
            'For every game in this list that records video. The in-game overlay takes its place in an injected game.',
            function () { return cornerOn(read(KEYS.corner), read(KEYS.mode)); },
            function (on) { return cornerValues(on, read(KEYS.corner), read(KEYS.mode)); });
        const overlay = option('In the in-game overlay', 'For the games that have injection on.',
            function () { return read(KEYS.overlay) === 'true'; },
            function (on) {
                const values = {};
                values[KEYS.overlay] = on ? 'true' : 'false';
                return values;
            });
        const summary = dom.el('p', { class: 'record-warning__help' });
        const node = dom.el('section', { class: 'record-warning', attrs: { 'aria-label': 'Not recording warning' } }, [
            dom.el('div', { class: 'record-warning__words' }, [
                dom.el('h3', { class: 'record-warning__title', text: 'Warn when a game is not being recorded' }), summary
            ]),
            dom.el('div', { class: 'record-warning__options' }, [corner.node, overlay.node])
        ]);

        function paint() {
            corner.paint();
            overlay.paint();
            const on = cornerOn(read(KEYS.corner), read(KEYS.mode)) || read(KEYS.overlay) === 'true';
            summary.textContent = on
                ? 'On: NOT RECORDING blinks while one of these games is in front and nothing is being recorded.'
                : 'Off: no game in this list shows a warning.';
        }

        paint();
        return { node: node, paint: paint };
    }

    ce.recordWarning = { build: build, cornerOn: cornerOn, cornerValues: cornerValues, KEYS: KEYS };
}(window.ce = window.ce || {}));
