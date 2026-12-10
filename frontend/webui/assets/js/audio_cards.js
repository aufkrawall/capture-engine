// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Audio page's cards beside the two main sources, which are ordinary rows of the layout:
//
//   audio_apps     one line per game: its own sound, recorded apart from everything else, and the tracks it goes to
//   audio_tracks   what ends up on each track, with a warning where a game would be heard twice
//   audio_devices  further output devices and microphones ([SystemAudio.N], [Microphone.N]), which are families rather
//                  than rows a layout can name
//
// js/audio_routing_model.js owns the rules and js/track_picker.js the buttons; this file draws them and turns a press into
// an edit of the settings editor's draft (js/store.js), so everything here is applied, reviewed and discarded with the
// same bar every other row uses. A game's audio is stored in its profile, so its edits go into that profile's draft even
// while the global settings are on screen.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const model = ce.audioRoutingModel;
    const GLOBAL_SCOPE = 'global';

    // One store subscription per card, released with it.
    function live(node, paint, release) {
        const off = ce.store.subscribe(function (kind) {
            if (kind === 'edit' || kind === 'scope' || kind === 'reload' || kind === 'apply' || kind === 'import' ||
                kind === 'load') {
                paint();
            }
        });
        paint();
        return {
            node: node,
            destroy: function () {
                off();
                if (release) release();
            }
        };
    }

    function button(text, onClick, quiet) {
        const node = dom.el('button', {
            class: quiet ? 'button button--quiet' : 'button', attrs: { type: 'button' }, text: text
        });
        node.addEventListener('click', onClick);
        return node;
    }

    // Games -------------------------------------------------------------------------------------------------------

    function buildApps() {
        const list = dom.el('ul', { class: 'app-audio' });
        const empty = dom.el('p', {
            class: 'empty',
            text: 'No games yet. Add one to record its sound on a track of its own.'
        });
        const actions = dom.el('div', { class: 'card__actions' }, [
            button('Add a game', function () { ce.shell.navigate('games'); })
        ]);
        const node = dom.el('div', { class: 'app-audio__card' }, [
            dom.el('p', {
                class: 'card__hint',
                text: 'Records the sound of one game alone, without music, voice chat or other programs. On a track of its ' +
                    'own you can change its volume later, when you edit the recording. System audio contains every ' +
                    'game already, so keep the two on different tracks. A game is recorded while it runs.'
            }),
            list,
            empty,
            actions
        ]);
        // One line per game, kept while it stays in the list: a repaint must not take the focus out of a switch.
        const lines = new Map();

        function line(row) {
            const section = row.section;
            const now = function () {
                return ce.trackPicker.routing().games.filter(function (game) { return game.section === section; })[0];
            };
            const settings = ce.store.at(row.keys.scope);
            const toggle = dom.el('input', {
                class: 'switch__input', attrs: { type: 'checkbox', 'aria-label': 'Record ' + row.label }
            });
            const word = dom.el('span', { class: 'switch__word' });
            toggle.addEventListener('change', function () {
                model.gameSwitch(ce.trackPicker.routing(), now(), toggle.checked).forEach(function (edit) {
                    settings.set(edit.key, edit.value);
                });
            });
            const picker = ce.trackPicker.build('Tracks of ' + row.label, function (text) {
                settings.set(row.keys.track, text);
            });
            const detail = dom.el('p', { class: 'setting__help' });
            const origin = dom.el('span', { class: 'setting__origin', text: 'Not applied yet' });
            const node = dom.el('li', { class: 'app-audio__row', attrs: { 'data-section': section } }, [
                dom.el('div', { class: 'setting__words' }, [
                    dom.el('div', { class: 'setting__title' }, [
                        dom.el('span', { class: 'setting__label', text: row.label }), origin
                    ]),
                    detail
                ]),
                picker.node,
                dom.el('label', { class: 'switch' }, [
                    toggle, dom.el('span', { class: 'switch__track', attrs: { 'aria-hidden': 'true' } }), word
                ])
            ]);
            return {
                node: node,
                update: function (game, routing) {
                    toggle.checked = game.on;
                    word.textContent = game.on ? 'On' : 'Off';
                    origin.hidden = !game.pending;
                    node.classList.toggle('setting--dirty', game.pending);
                    detail.textContent = game.state === 'no_target'
                        ? 'Not recorded: this entry names no program to follow.' : game.process;
                    picker.node.hidden = !game.on;
                    picker.set(game.tracks, routing, false);
                }
            };
        }

        return live(node, function () {
            const routing = ce.trackPicker.routing();
            const games = routing.games.filter(function (game) { return game.editable; });
            lines.forEach(function (known, section) {
                if (games.some(function (game) { return game.section === section; })) return;
                known.node.remove();
                lines.delete(section);
            });
            games.forEach(function (game) {
                if (!lines.has(game.section)) {
                    lines.set(game.section, line(game));
                    list.appendChild(lines.get(game.section).node);
                }
                lines.get(game.section).update(game, routing);
            });
            list.hidden = games.length === 0;
            empty.hidden = games.length !== 0;
            actions.hidden = ce.store.scope() !== GLOBAL_SCOPE;
        });
    }

    // The tracks of the finished file -------------------------------------------------------------------------------

    function buildTracks() {
        const list = dom.el('ol', { class: 'audio-tracks' });
        const empty = dom.el('p', { class: 'empty', text: 'No sound is recorded: every source is off.' });
        const node = dom.el('div', { class: 'audio-tracks__card' }, [
            dom.el('p', {
                class: 'card__hint',
                text: 'The sound tracks of a recording. Sources on one track are mixed and cannot be separated later; a ' +
                    'source on several tracks is recorded on each. Most players play only the first track.'
            }),
            list,
            empty
        ]);
        return live(node, function () {
            const tracks = ce.trackPicker.routing().tracks;
            dom.clear(list);
            tracks.forEach(function (track) {
                const sources = track.sources.map(function (source) {
                    return dom.el('span', { class: 'audio-tracks__source audio-tracks__source--' + source.kind }, [
                        ce.icons.create(source.kind === 'application' ? 'games' :
                            source.kind === 'microphone' ? 'microphone' : 'audio'),
                        dom.el('span', { text: source.label })
                    ]);
                });
                list.appendChild(dom.el('li', { class: 'audio-tracks__row', attrs: { 'data-track': String(track.track) } }, [
                    dom.el('span', { class: 'audio-tracks__name', text: 'Track ' + track.track }),
                    dom.el('div', { class: 'audio-tracks__sources' }, sources),
                    track.warning === '' ? null : dom.el('p', { class: 'audio-tracks__warning', attrs: { role: 'status' } }, [
                        ce.icons.create('alert'), dom.el('span', { text: track.warning })
                    ])
                ]));
            });
            list.hidden = tracks.length === 0;
            empty.hidden = tracks.length !== 0;
        });
    }

    // Further devices -----------------------------------------------------------------------------------------------

    function buildDevices() {
        const settings = ce.store.at(GLOBAL_SCOPE);
        const note = dom.el('p', { class: 'audio-devices__note', attrs: { role: 'status' } });
        const keep = button('Record it too', function () { settings.set('SystemAudio.enabled', 'true'); });
        const superseded = dom.el('div', { class: 'audio-devices__superseded' }, [note, keep]);
        const members = dom.el('div', { class: 'audio-devices' });
        const hint = dom.el('p', { class: 'card__hint' });
        const addOutput = button('Add output device', function () { addMember('SystemAudio'); });
        const addMicrophone = button('Add microphone', function () { addMember('Microphone'); });
        const actions = dom.el('div', { class: 'card__actions' }, [addOutput, addMicrophone]);
        // Every device is the same for all games unless a game's profile says otherwise, so a profile edits the ones there
        // are and the global settings own which there are.
        const node = dom.el('div', { class: 'audio-devices__card' }, [hint, superseded, members, actions]);
        let signature = null;
        let binding = null;

        function addMember(family) {
            const routing = ce.trackPicker.routing();
            const member = model.nextMember(routing, family);
            if (member === 0) return;
            const hasOutputMember = routing.rows.some(function (row) {
                return row.member && row.member.family === 'SystemAudio';
            });
            // The loader records the main output beside numbered ones only when its switch is written down, so the first
            // extra output writes the switch the main source has now instead of silently replacing it.
            if (family === 'SystemAudio' && !hasOutputMember && ce.store.globalStored('SystemAudio.enabled') === null) {
                const main = routing.rows.filter(function (row) { return row.section === 'SystemAudio'; })[0];
                settings.set('SystemAudio.enabled', main && main.enabled ? 'true' : 'false');
            }
            model.additionFor(family, member).forEach(function (item) { settings.set(item.key, item.value); });
        }

        function removeMember(row) {
            const drafted = settings.diff().map(function (line) { return line.key; });
            model.memberKeys(row, ce.store.storedKeys().concat(drafted)).forEach(function (key) { settings.reset(key); });
        }

        // Each device's own rows: its switch, its tracks and its device. Rebuilt only when the set of devices changes, so
        // typing a device name keeps its focus.
        function paintMembers(rows, global) {
            const next = [global].concat(rows.map(function (row) { return row.section; })).join('|');
            if (next === signature) return;
            signature = next;
            if (binding) binding.destroy();
            binding = null;
            dom.clear(members);
            if (rows.length === 0) return;
            const definitions = [];
            rows.forEach(function (row) {
                const isMicrophone = row.member.family === 'Microphone';
                const add = function (key, widget, label, help) {
                    definitions.push({ key: row.section + '.' + key, widget: widget, label: label, help: help, unit: '',
                        value_labels: {}, expert: false });
                };
                add('enabled', 'toggle', 'Record ' + row.label.toLowerCase(), '');
                add('track', 'tracks', 'Tracks', '');
                add('device', 'text', isMicrophone ? 'Input device' : 'Output device',
                    'A device name as Windows lists it. Empty records the default device.');
            });
            binding = ce.rowBinding.mount(definitions);
            rows.forEach(function (row, index) {
                const remove = global ? button('Remove', function () { removeMember(row); }, true) : null;
                if (remove) remove.setAttribute('aria-label', 'Remove ' + row.label);
                members.appendChild(dom.el('section', { class: 'audio-devices__member' }, [
                    dom.el('header', { class: 'audio-devices__head' }, [
                        dom.el('h3', { class: 'audio-devices__title', text: row.label }), remove
                    ])
                ].concat(binding.nodes.slice(index * 3, index * 3 + 3))));
            });
        }

        return live(node, function () {
            const routing = ce.trackPicker.routing();
            const global = ce.store.scope() === GLOBAL_SCOPE;
            const main = routing.rows.filter(function (row) { return row.section === 'SystemAudio'; })[0];
            const extra = routing.rows.filter(function (row) { return row.member; });
            paintMembers(extra, global);
            superseded.hidden = !main || main.state !== 'superseded' || !global;
            note.textContent = 'System audio is not recorded: an output device below replaces it.';
            hint.textContent = global
                ? 'Records more output devices or microphones beside the two above, each on its own tracks.'
                : (extra.length === 0 ? 'There are no further devices.' : 'A change here applies to this game only.') +
                    ' Choose the global settings above to add or remove one.';
            actions.hidden = !global;
            addOutput.disabled = model.nextMember(routing, 'SystemAudio') === 0;
            addMicrophone.disabled = model.nextMember(routing, 'Microphone') === 0;
        }, function () {
            if (binding) binding.destroy();
        });
    }

    ce.cards.register('audio_apps', { build: buildApps });
    ce.cards.register('audio_tracks', { build: buildTracks });
    ce.cards.register('audio_devices', { build: buildDevices });
}(window.ce = window.ce || {}));
