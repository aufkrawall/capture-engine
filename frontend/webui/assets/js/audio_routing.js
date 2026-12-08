// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Audio page's routing matrix (the web UI plan, sections 9.5 and 10: "Routing matrix with same-track warning"): one
// row per audio source, one column per track, a tick where the source is recorded. js/audio_routing_model.js owns the
// rules; this file draws them and turns a click into an edit of the settings editor's draft (js/store.js), so the
// matrix is applied, reviewed and discarded with the same bar every other row uses.
//
// The card is a view source (js/card_sources.js): the layout names the two main sources' track rows, and the command
// palette's jump to either lands on that source's first cell. The numbered devices ([SystemAudio.N], [Microphone.N]) are
// families rather than rows a layout can name, so their switch and device are ordinary rows this card builds through
// js/row_binding.js - the schema describes them once per family, and js/store_documents.js finds that entry.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const model = ce.audioRoutingModel;
    const GLOBAL_SCOPE = 'global';

    const STATE_WORDS = {
        recorded: 'Recorded',
        disabled: 'Off',
        superseded: 'Not recorded: an extra output device replaces it',
        no_target: 'Not recorded: no program to follow',
        new: 'Added, not applied yet'
    };

    function read(key) {
        return { value: ce.store.value(key), origin: ce.store.origin(key) };
    }

    function current() {
        return model.build({
            routes: ce.store.audioRoutes(),
            scope: ce.store.scope(),
            read: read,
            drafted: ce.store.dirtyKeys()
        });
    }

    // The words under a source's name: its device or program, and its state.
    function detailOf(row) {
        if (row.kind === 'application') return row.process !== '' ? row.process : 'No program named';
        if (row.device !== '') return row.device;
        return row.kind === 'microphone' ? 'Default input device' : 'Default output device';
    }

    function build(rows) {
        // The layout rows this card stands for: the palette's jump to one lands on its source's first cell.
        const layoutRows = new Map();
        (rows || []).forEach(function (row) {
            layoutRows.set(String(row.key).toLowerCase(), row);
        });

        const hint = dom.el('p', { class: 'card__hint' });
        const table = dom.el('table', { class: 'routing__table' });
        const warnings = dom.el('ul', { class: 'routing__warnings', attrs: { role: 'status' } });
        const mixes = dom.el('p', { class: 'routing__mixes' });
        const members = dom.el('div', { class: 'routing__members' });
        const addOutput = dom.el('button', { class: 'button', attrs: { type: 'button' }, text: 'Add output device' });
        const addMicrophone = dom.el('button', { class: 'button', attrs: { type: 'button' }, text: 'Add microphone' });
        const addGameAudio = dom.el('button', {
            class: 'button',
            attrs: { type: 'button' },
            text: 'Record this game\'s own audio'
        });
        const actions = dom.el('div', { class: 'card__actions routing__actions' }, [addOutput, addMicrophone, addGameAudio]);
        const node = dom.el('div', { class: 'routing' }, [
            hint,
            dom.el('div', { class: 'routing__scroll' }, [table]),
            warnings,
            mixes,
            members,
            actions
        ]);

        let state = current();
        let memberSignature = '';
        let memberBinding = null;

        function edit(key, value) {
            ce.store.set(key, value);
        }

        function addMember(family) {
            const member = model.nextMember(state, family);
            if (member === 0) return;
            const hasOutputMember = state.rows.some(function (row) {
                return row.member && row.member.family === 'SystemAudio';
            });
            // The loader records the main output beside numbered ones only when its switch is written down, so the first
            // extra output writes the switch the main source has now instead of silently replacing it.
            if (family === 'SystemAudio' && !hasOutputMember && ce.store.globalStored('SystemAudio.enabled') === null) {
                const main = state.rows.filter(function (row) { return row.section === 'SystemAudio'; })[0];
                edit('SystemAudio.enabled', main && main.enabled ? 'true' : 'false');
            }
            model.additionFor(family, member).forEach(function (item) {
                edit(item.key, item.value);
            });
        }

        function removeMember(row) {
            const keys = ce.store.storedKeys().concat(ce.store.dirtyKeys());
            model.memberKeys(row, keys).forEach(function (key) {
                ce.store.reset(key);
            });
        }

        addOutput.addEventListener('click', function () { addMember('SystemAudio'); });
        addMicrophone.addEventListener('click', function () { addMember('Microphone'); });
        addGameAudio.addEventListener('click', function () {
            edit('audio_enabled', 'true');
            edit('audio_track', String(state.next || 1));
        });

        function cell(row, track, isNew) {
            const checked = !isNew && row.tracks.indexOf(track) >= 0;
            const input = dom.el('input', {
                class: 'routing__check',
                attrs: {
                    type: 'checkbox',
                    'data-section': row.section,
                    'data-track': String(track),
                    'aria-label': row.label + (isNew ? ' on a new track ' : ' on track ') + track
                }
            });
            input.checked = checked;
            const last = checked && row.tracks.length === 1;
            input.disabled = !row.editable || last;
            if (last) input.title = 'A source records to at least one track. Switch the source off instead.';
            else if (!row.editable) input.title = 'Edited in ' + (row.profile !== '' ? 'that game\'s profile' : 'Global');
            input.addEventListener('change', function () {
                const next = model.toggledTracks(row, track);
                if (next === null) {
                    input.checked = true;
                    return;
                }
                edit(row.keys.track, next);
            });
            return dom.el('td', { class: isNew ? 'routing__cell routing__cell--new' : 'routing__cell' }, [input]);
        }

        function sourceHeader(row) {
            const words = [
                dom.el('span', { class: 'routing__name', text: row.label }),
                dom.el('span', { class: 'routing__detail', text: detailOf(row) }),
                dom.el('span', {
                    class: 'routing__state routing__state--' + row.state,
                    text: (STATE_WORDS[row.state] || row.state) + (row.pending && row.state !== 'new' ? ' - not applied yet' : '')
                })
            ];
            if (row.state === 'superseded' && row.editable) {
                const keep = dom.el('button', {
                    class: 'button button--quiet routing__keep',
                    attrs: { type: 'button' },
                    text: 'Keep recording it'
                });
                keep.addEventListener('click', function () { edit('SystemAudio.enabled', 'true'); });
                words.push(keep);
            }
            if (!row.editable && row.profile !== '' && ce.store.scope() === GLOBAL_SCOPE) {
                const open = dom.el('button', {
                    class: 'button button--quiet routing__keep',
                    attrs: { type: 'button' },
                    text: 'Edit in its profile'
                });
                open.addEventListener('click', function () { ce.store.setScope(row.profile); });
                words.push(open);
            }
            return dom.el('th', { class: 'routing__source', attrs: { scope: 'row' } }, words);
        }

        // The cell of one source and track, found by its attributes rather than by a selector built from them: a
        // profile's name is free text and may hold a quotation mark.
        function findCell(section, track) {
            const cells = table.querySelectorAll('input.routing__check');
            for (let index = 0; index < cells.length; index += 1) {
                const candidate = cells[index];
                if (candidate.getAttribute('data-section') !== section) continue;
                if (track === null || candidate.getAttribute('data-track') === track) return candidate;
            }
            return null;
        }

        function paintTable() {
            // A repaint replaces the cells, so the one that had the focus gets it back by its section and track.
            const focused = document.activeElement && table.contains(document.activeElement)
                ? { section: document.activeElement.getAttribute('data-section'),
                    track: document.activeElement.getAttribute('data-track') }
                : null;
            dom.clear(table);
            const head = dom.el('tr', {}, [dom.el('th', { attrs: { scope: 'col' }, text: 'Source' })]);
            state.columns.forEach(function (track) {
                head.appendChild(dom.el('th', { class: 'routing__track', attrs: { scope: 'col' }, text: 'Track ' + track }));
            });
            const anyEditable = state.rows.some(function (row) { return row.editable; });
            if (state.next !== 0 && anyEditable) {
                head.appendChild(dom.el('th', {
                    class: 'routing__track routing__track--new',
                    attrs: { scope: 'col', title: 'Tick a source here to start track ' + state.next },
                    text: 'New track ' + state.next
                }));
            }
            const body = dom.el('tbody');
            state.rows.forEach(function (row) {
                const line = dom.el('tr', { class: row.enabled ? 'routing__row' : 'routing__row routing__row--off' },
                    [sourceHeader(row)]);
                state.columns.forEach(function (track) {
                    line.appendChild(cell(row, track, false));
                });
                if (state.next !== 0 && anyEditable) line.appendChild(cell(row, state.next, true));
                body.appendChild(line);
            });
            table.appendChild(dom.el('thead', {}, [head]));
            table.appendChild(body);
            if (focused) {
                const again = findCell(focused.section, focused.track);
                if (again) again.focus();
            }
        }

        function paintNotes() {
            dom.clear(warnings);
            state.warnings.forEach(function (warning) {
                warnings.appendChild(dom.el('li', { class: 'routing__warning' }, [
                    ce.icons.create('question'),
                    dom.el('span', { text: warning.text })
                ]));
            });
            warnings.hidden = state.warnings.length === 0;
            mixes.textContent = state.mixes.map(function (mix) {
                return 'Track ' + mix.track + ' mixes ' + mix.labels.join(', ') + '.';
            }).join(' ');
            mixes.hidden = state.mixes.length === 0;
            const scope = ce.store.scope();
            hint.textContent = scope === GLOBAL_SCOPE
                ? 'Tick the tracks each source is recorded on. Sources on the same track are mixed into it; a source ' +
                  'on several tracks is recorded on each. Changes are applied with the bar at the bottom.'
                : 'Devices are recorded for every game alike, so they are changed in Global. Here you choose the ' +
                  'tracks this game\'s own audio is recorded on.';
        }

        // The numbered devices' own rows: their switch and their device. Rebuilt only when the set of devices changes,
        // so typing a device name keeps its focus while the matrix repaints around it.
        function paintMembers() {
            const editable = state.rows.filter(function (row) { return row.member && row.editable; });
            const signature = editable.map(function (row) { return row.section; }).join('|');
            if (signature === memberSignature) return;
            memberSignature = signature;
            if (memberBinding) memberBinding.destroy();
            memberBinding = null;
            dom.clear(members);
            if (editable.length === 0) return;
            const definitions = [];
            editable.forEach(function (row) {
                const isMicrophone = row.member.family === 'Microphone';
                definitions.push({
                    key: row.section + '.enabled', widget: 'toggle', label: 'Record ' + row.label.toLowerCase(),
                    help: '', unit: '', value_labels: {}, expert: false
                });
                definitions.push({
                    key: row.section + '.device', widget: 'text', label: isMicrophone ? 'Input device' : 'Output device',
                    help: 'Empty records the Windows default device, which the main source may already record.',
                    unit: '', value_labels: {}, expert: false
                });
            });
            memberBinding = ce.rowBinding.mount(definitions);
            editable.forEach(function (row, index) {
                const remove = dom.el('button', {
                    class: 'button button--quiet',
                    attrs: { type: 'button', 'aria-label': 'Remove ' + row.label },
                    text: 'Remove'
                });
                remove.addEventListener('click', function () { removeMember(row); });
                members.appendChild(dom.el('section', { class: 'routing__member' }, [
                    dom.el('header', { class: 'routing__member-head' }, [
                        dom.el('h3', { class: 'routing__member-title', text: row.label }),
                        remove
                    ]),
                    memberBinding.nodes[index * 2],
                    memberBinding.nodes[index * 2 + 1]
                ]));
            });
        }

        function paintActions() {
            const global = ce.store.scope() === GLOBAL_SCOPE;
            addOutput.hidden = !global;
            addMicrophone.hidden = !global;
            addOutput.disabled = model.nextMember(state, 'SystemAudio') === 0;
            addMicrophone.disabled = model.nextMember(state, 'Microphone') === 0;
            const scope = ce.store.scope();
            const ownRow = state.rows.some(function (row) {
                return row.profile !== '' && row.profile.toLowerCase() === String(scope).toLowerCase();
            });
            addGameAudio.hidden = global || ownRow;
        }

        function paint() {
            state = current();
            paintTable();
            paintNotes();
            paintMembers();
            paintActions();
        }

        const release = ce.store.subscribe(function (kind) {
            if (kind === 'edit' || kind === 'scope' || kind === 'reload' || kind === 'apply' || kind === 'import' ||
                kind === 'load') {
                paint();
            }
        });
        paint();

        return {
            node: node,
            destroy: function () {
                release();
                if (memberBinding) memberBinding.destroy();
            },
            focus: function (key) {
                const row = layoutRows.get(String(key).toLowerCase());
                if (!row) return;
                const section = String(row.key).replace(/\.track$/i, '');
                const first = findCell(section, null);
                node.scrollIntoView({ block: 'center' });
                if (first) first.focus();
            }
        };
    }

    ce.cards.register('audio_routing', { build: build });
}(window.ce = window.ce || {}));
