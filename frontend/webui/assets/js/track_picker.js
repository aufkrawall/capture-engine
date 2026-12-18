// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The track buttons of an audio source: one per track any source uses, pressed where this one is recorded, and one for
// each unused track it can start: the next new one and the numbers left free below. System audio, the
// microphone, every extra device and every game carry the same control, so "put the game on its own track" is one press
// wherever it is done.
//
// A source records to at least one track: it is switched off with its switch, not by emptying its tracks, which the
// loader would read as its default. So the last pressed button does not let go, and says why.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const LAST = 'A source records to at least one track. Switch the source off instead.';

    // The routing as the page shows it right now, drafts included (js/audio_routing_model.js).
    function routing() {
        const store = ce.store;
        return ce.audioRoutingModel.build({
            routes: store.audioRoutes(),
            scope: store.scope(),
            profiles: store.scopes().filter(function (item) { return item.name !== 'global'; }).map(function (item) {
                return { name: item.name, process: item.selectors[0] || '' };
            }),
            read: function (scope, key) {
                const settings = store.at(scope);
                return { value: settings.value(key), origin: settings.origin(key) };
            },
            endpoints: ce.devices.audio(),
            drafted: store.at('global').diff().filter(function (line) { return line.kind === 'set'; })
                .map(function (line) { return line.key; })
        });
    }

    // `onChange(text)` gets the new list as the settings file spells it, "1,3". `name` is what a screen reader calls it.
    function build(name, onChange) {
        const node = dom.el('div', { class: 'tracks', attrs: { role: 'group' } });
        if (name) node.setAttribute('aria-label', name);
        let tracks = [];

        function button(track, isNew, disabled) {
            const pressed = tracks.indexOf(track) >= 0;
            const last = pressed && tracks.length === 1;
            const item = dom.el('button', {
                class: isNew ? 'tracks__option tracks__option--new' : 'tracks__option',
                attrs: {
                    type: 'button', 'aria-pressed': pressed ? 'true' : 'false', 'data-track': String(track),
                    title: last ? LAST : isNew ? 'Start a new track' : ''
                },
                text: isNew ? '+ Track ' + track : 'Track ' + track
            });
            item.disabled = disabled;
            if (last) item.setAttribute('aria-disabled', 'true');
            item.addEventListener('click', function () {
                const next = ce.audioRoutingModel.toggledTracks(tracks, track);
                if (next !== null) onChange(next);
            });
            return item;
        }

        return {
            node: node,
            // `list` is the source's own tracks; `offered` the routing() they belong to.
            set: function (list, offered, disabled) {
                // A repaint replaces the buttons, so the one that had the focus gets it back by its track.
                const focused = node.contains(document.activeElement)
                    ? document.activeElement.getAttribute('data-track') : null;
                tracks = list.slice();
                const used = offered.columns.concat(tracks.filter(function (track) {
                    return offered.columns.indexOf(track) < 0;
                }));
                const unused = offered.free.filter(function (track) { return used.indexOf(track) < 0; });
                dom.clear(node);
                used.concat(unused).sort(function (left, right) { return left - right; }).forEach(function (track) {
                    node.appendChild(button(track, unused.indexOf(track) >= 0, disabled));
                });
                if (focused === null) return;
                const again = node.querySelector('[data-track="' + focused + '"]');
                if (again) again.focus();
            },
            focus: function () {
                const first = node.querySelector('[aria-pressed="true"]') || node.firstChild;
                if (first) first.focus();
            }
        };
    }

    ce.trackPicker = { build: build, routing: routing };
}(window.ce = window.ce || {}));
