// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The live half of a settings row: the widget from js/rows.js, and the state it shows.
//
// A row is built once from the layout and then kept in step with the store: the value the scope resolves, what it
// inherits from the global settings or the default, whether the change is unsaved, what the runtime refused on it, and
// whether it applies at all (the schema's depends_on). The cards the layout lists and the cards a page module builds
// show exactly those things, so the binding lives here instead of once in the settings view and again in every page
// module.
//
// One mount is one store subscription and one set of controls, released by `destroy`, so a tab that renders again does
// not leave a listener behind. `update()` may be called by hand after a change the store does not announce (a schema
// that arrived late, a card rebuilt for another reason).

(function (ce) {
    'use strict';

    const TRUE_WORDS = ['true', '1', 'yes', 'on'];

    function fold(text) {
        return typeof text === 'string' ? text.toLowerCase() : '';
    }

    function isTrue(text) {
        return TRUE_WORDS.indexOf(fold(String(text || '').trim())) >= 0;
    }

    // The encoder setting and the encoders of this machine, the two things js/encoder_rows.js decides with.
    function encoderInUse() {
        return {
            setting: ce.store.value(ce.encoderRows.ENCODER_KEY),
            listed: ce.devices && typeof ce.devices.encoders === 'function' ? ce.devices.encoders() : []
        };
    }

    // Whether the encoder in use reads the setting (js/encoder_rows.js).
    function encoderReads(key) {
        if (!ce.encoderRows) return true;
        const used = encoderInUse();
        return ce.encoderRows.applies(key, used.setting, used.listed, ce.store.rowFor(key));
    }

    // Whether a depends_on lets its row apply: the setting it names has one of `values`, or none of `except`. The texts
    // are compared the way the loader reads them, so a file's "1" or "on" is the "true" a switch waits for, and an empty
    // text is the default. A setting the encoder does not read decides nothing: Windows' encoders take the maximum
    // bitrate whatever [Video] rate_control says.
    function holds(gate) {
        if (!gate || !encoderReads(gate.key)) return true;
        const entry = ce.store.entry(gate.key);
        const stored = String(ce.store.value(gate.key) || '').trim();
        const value = stored === '' && entry ? entry.default : stored;
        const has = function (list) {
            return list.some(function (wanted) { return ce.storeDocuments.sameValue(entry, value, wanted); });
        };
        if (Array.isArray(gate.except) && has(gate.except)) return false;
        return !Array.isArray(gate.values) || gate.values.length === 0 || has(gate.values);
    }

    // The setting a row waits for, or '' while the row applies: the schema's depends_on and the layout's (for a key the
    // schema only knows under another section's name, or a second condition), and for one encoder's own settings the
    // encoder that is used (js/encoder_rows.js). In a game's profile the global capture method only counts while that
    // profile follows it; the card on top of the page (js/game_profile.js) holds the game's own.
    function waitsFor(key) {
        if (fold(key) === 'capture.capture_method' && ce.store.scope() !== 'global' &&
            ce.gameProfile.editedRoute(ce.store.scope()).capture !== 'inherit') return 'video_capture';
        const entry = ce.store.entry(key);
        const placed = ce.store.rowFor(key);
        if (!encoderReads(key)) return ce.encoderRows.ENCODER_KEY;
        if (entry && !holds(entry.depends_on)) return entry.depends_on.key;
        if (placed && !holds(placed.depends_on)) return placed.depends_on.key;
        return '';
    }

    // A row that only applies while another setting has one of a few values is hidden until it has one, instead of
    // offering a setting that would do nothing.
    function applies(key) {
        return waitsFor(key) === '';
    }

    // What the setting costs the graphics card, or '' while its value switches it off (the layout's load_note)
    // or is not known.
    function loadNote(row, entry, value) {
        if (!row.load_note) return '';
        const text = value === null || value === undefined ? '' : String(value).trim();
        const used = text === '' && entry ? entry.default : text;
        const off = used === '' || row.load_note.off.some(function (word) {
            return ce.storeDocuments.sameValue(entry, used, word);
        });
        return off ? '' : row.load_note.text;
    }

    // A source records from a device that may not be there. One that is switched off records nothing either way.
    function deviceProblem(key, value) {
        if (!ce.devices || typeof ce.devices.problem !== 'function' || !/\.device$/i.test(key)) return '';
        const enabled = fold(String(ce.store.value(key.replace(/device$/i, 'enabled')) || '').trim());
        return enabled !== '' && !isTrue(enabled) ? '' : ce.devices.problem(key, value);
    }

    // What one row shows: the value, where it comes from, whether it is unsaved, and every sentence about it. The
    // row's own check runs first, because a value the control can see is wrong is reported before the runtime's.
    function stateOf(row) {
        const entry = ce.store.entry(row.key);
        const value = ce.store.value(row.key);
        const messages = ce.store.diagnosticsFor(row.key).slice();
        const where = ce.store.origin(row.key);
        const local = ce.valueFormats.check(row, value, entry, where === 'draft');
        if (local !== '') messages.unshift(local);
        // The value the row's condition has now decides which of its words it offers: a codec without a mode keeps
        // that word out of the list, and a settings file that already states it gets the sentence that says what the
        // encoder writes instead, rather than a silent reduction. The condition is read off the row the layout places,
        // because a page module may build its control from fewer words than the document carries.
        const placed = ce.store.rowFor(row.key) || row;
        const gate = placed.depends_on && typeof placed.depends_on.key === 'string' ? placed.depends_on.key : '';
        const gateValue = gate === '' ? '' : ce.store.value(gate);
        let omit = ce.valueFormats.omittedWords(placed, gateValue);
        const note = omit.length === 0 ? '' : ce.valueFormats.omitNote(placed, value, gateValue);
        if (note !== '') messages.push(note);
        // The same for a word the encoder in use does not have.
        let advice = '';
        if (ce.encoderRows) {
            const used = encoderInUse();
            const stored = String(value || '').trim() === '' && entry ? entry.default : value;
            omit = omit.concat(ce.encoderRows.withheldWords(placed, used, holds));
            advice = ce.encoderRows.advice(placed, stored, used, holds);
            const refused = ce.encoderRows.withheldNote(placed, stored, used, holds);
            if (refused !== '') messages.push(refused);
        }
        const absent = deviceProblem(row.key, value);
        if (absent !== '') messages.push(absent);
        return {
            value: value,
            inherited: ce.store.inherited(row.key),
            inheritedFrom: ce.store.inheritedFrom(row.key),
            overridden: ce.store.overridden(row.key),
            dirty: where === 'draft' || where === 'removed',
            edited: where === 'draft',
            canReset: ce.store.canReset(row.key),
            showConfigKey: isTrue(ce.store.value('UI.show_config_keys')),
            omit: omit,
            loadNote: loadNote(placed, entry, value) || advice,
            diagnostics: messages
        };
    }

    // A number that also stands for an on/off key (the layout's switch_key) reads 0 while that key is off, so one field
    // says both. Everything about the row is then about both keys.
    function switchedStateOf(row) {
        const state = stateOf(row);
        const gate = stateOf(Object.assign(fallbackRow(row.switch_key), { widget: 'toggle' }));
        const off = !isTrue(gate.value);
        if (off) {
            state.value = '0';
            state.diagnostics = ce.store.diagnosticsFor(row.key).slice();
        }
        state.inherited = state.inherited && gate.inherited;
        if (gate.inheritedFrom === 'global') state.inheritedFrom = 'global';
        state.overridden = state.overridden || gate.overridden;
        state.dirty = state.dirty || gate.dirty;
        // While it is off, the number behind it changes nothing, so only a profile's own copy of it is worth a reset.
        state.canReset = gate.canReset || (state.canReset && (!off || ce.store.scope() !== 'global'));
        state.diagnostics = state.diagnostics.concat(gate.diagnostics);
        return state;
    }

    function writeSwitched(row, text) {
        const off = String(text).trim() !== '' && Number(text) === 0;
        ce.store.set(row.switch_key, off ? 'false' : 'true');
        if (!off) ce.store.set(row.key, text);
    }

    function fallbackRow(key) {
        return { key: key, widget: 'text', label: key, help: '', unit: '', value_labels: {}, expert: false };
    }

    function mount(rows) {
        const controls = new Map();
        const definitions = new Map();
        const nodes = [];

        (rows || []).forEach(function (row) {
            const control = ce.rows.create(row, {
                entry: ce.store.entry(row.key),
                onChange: function (text) {
                    if (row.switch_key) writeSwitched(row, text);
                    else ce.store.set(row.key, text);
                },
                onReset: function () {
                    ce.store.restore(row.key);
                    if (row.switch_key) ce.store.restore(row.switch_key);
                }
            });
            controls.set(row.key, control);
            definitions.set(row.key, row);
            nodes.push(control.node);
        });

        function update() {
            controls.forEach(function (control, key) {
                const row = definitions.get(key) || fallbackRow(key);
                control.update(row.switch_key ? switchedStateOf(row) : stateOf(row));
                control.node.hidden = !applies(key);
            });
        }

        // The kinds the row can show: a new value, a new scope, a reload, an apply, and what the runtime answered.
        const release = ce.store.subscribe(function (kind) {
            if (kind === 'edit' || kind === 'diagnostics' || kind === 'conflict' || kind === 'scope' ||
                kind === 'reload' || kind === 'apply' || kind === 'import') {
                update();
            }
        });

        const releaseDevices = ce.devices && typeof ce.devices.onChange === 'function' ? ce.devices.onChange(update) : null;

        update();

        return {
            nodes: nodes,
            nodeFor: function (key) {
                const control = controls.get(key);
                return control ? control.node : null;
            },
            focus: function (key) {
                const control = controls.get(key);
                if (!control) return;
                const section = control.node.closest('details');
                if (section) section.open = true;
                control.node.scrollIntoView({ block: 'center' });
                control.focus();
                ce.dom.pointOut(control.node);
            },
            update: update,
            destroy: function () {
                release();
                if (releaseDevices) releaseDevices();
                controls.forEach(function (control) {
                    control.destroy();
                });
                controls.clear();
                definitions.clear();
            }
        };
    }

    ce.rowBinding = {
        applies: applies,
        waitsFor: waitsFor,
        stateOf: stateOf,
        mount: mount
    };
}(window.ce = window.ce || {}));
