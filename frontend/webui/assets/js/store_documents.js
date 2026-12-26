// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The three documents the settings editor reads, turned into the indexes js/store.js looks values up in: the layout
// (where a key appears and under which widget), the runtime's schema (what a key means) and the stored snapshot (what
// the file holds and what it resolves to). Every function here is pure - it takes a parsed document and answers new
// maps - so the store owns all state and this file owns only the shape of the wire (frontend/webui/webui_settings_api.h).
//
// Keys are compared folded to lower case, because the settings file's lookup is case-insensitive; the spelling the
// schema uses is kept beside the folded name so a request always carries the server's own spelling.

(function (ce) {
    'use strict';

    // The numbered source sections the loader expands ([SystemAudio.3], [Microphone.1], the legacy [Audio.2] and the
    // compatibility [AppAudio.7]). The schema describes each family once, as "SystemAudio.*", so a member's key is
    // looked up through its family's entry; the list is the loader's own (common/config/config_schema.cpp).
    const NUMBERED_FAMILIES = ['systemaudio', 'microphone', 'audio', 'appaudio'];

    function folded(key) {
        return typeof key === 'string' ? key.toLowerCase() : '';
    }

    // "SystemAudio.3.track" -> "systemaudio.*.track", or '' for an address that names no numbered member.
    function familyAddress(address) {
        const name = folded(address);
        const first = name.indexOf('.');
        if (first <= 0) return '';
        const second = name.indexOf('.', first + 1);
        if (second < 0) return '';
        const family = name.slice(0, first);
        const member = name.slice(first + 1, second);
        if (NUMBERED_FAMILIES.indexOf(family) < 0 || !/^[0-9]+$/.test(member)) return '';
        return family + '.*' + name.slice(second);
    }

    // What a setting costs while it is in use ({off: [values], text}), or null for a row without such a note.
    function loadNoteOf(raw) {
        return raw && typeof raw.text === 'string' && Array.isArray(raw.off) ? raw : null;
    }

    // The server validates the same document before it is packed, so this is a safety net rather than the rule: a
    // malformed entry is dropped instead of taking the page down with it. Answers the layout and the index of every
    // row a page places (a card that is not itself a row - the backup card - names a setting with the row's words).
    function parseLayout(document, widgets) {
        if (!document || !Array.isArray(document.pages)) return null;
        const pages = [];
        const placed = new Map();
        const sets = document.value_sets && typeof document.value_sets === 'object' ? document.value_sets : {};
        // A row writes its words out or names one of the document's shared sets.
        const wordsOf = function (labels) {
            const words = typeof labels === 'string' ? sets[labels] : labels;
            return words && typeof words === 'object' ? words : {};
        };
        document.pages.forEach(function (rawPage) {
            if (!rawPage || typeof rawPage.id !== 'string' || !Array.isArray(rawPage.tabs)) return;
            const tabs = [];
            rawPage.tabs.forEach(function (rawTab) {
                if (!rawTab || typeof rawTab.id !== 'string' || !Array.isArray(rawTab.cards)) return;
                const cards = [];
                rawTab.cards.forEach(function (rawCard) {
                    if (!rawCard || typeof rawCard.id !== 'string') return;
                    const rows = [];
                    (Array.isArray(rawCard.rows) ? rawCard.rows : []).forEach(function (rawRow) {
                        if (!rawRow || typeof rawRow.key !== 'string' || typeof rawRow.label !== 'string') return;
                        if (widgets.indexOf(rawRow.widget) < 0) return;
                        const row = {
                            key: rawRow.key,
                            expert: rawRow.tier === 'expert',
                            widget: rawRow.widget,
                            label: rawRow.label,
                            help: typeof rawRow.help === 'string' ? rawRow.help : '',
                            unit: typeof rawRow.unit === 'string' ? rawRow.unit : '',
                            min: typeof rawRow.min === 'string' ? rawRow.min : '',
                            max: typeof rawRow.max === 'string' ? rawRow.max : '',
                            step: typeof rawRow.step === 'string' ? rawRow.step : '',
                            // How the stored text is spelled (js/value_formats.js), and what "Custom" starts from.
                            format: typeof rawRow.format === 'string' ? rawRow.format : '',
                            start: typeof rawRow.start === 'string' ? rawRow.start : '',
                            depends_on: rawRow.depends_on && typeof rawRow.depends_on.key === 'string'
                                ? rawRow.depends_on : null,
                            load_note: loadNoteOf(rawRow.load_note),
                            // The words each encoder family has (js/encoder_rows.js), null for a row that is the same
                            // for all of them.
                            encoder_values: rawRow.encoder_values && typeof rawRow.encoder_values === 'object'
                                ? rawRow.encoder_values : null,
                            value_labels: wordsOf(rawRow.value_labels),
                            // The on/off key a number row also stands for: 0 is off (js/row_binding.js).
                            switch_key: typeof rawRow.switch_key === 'string' ? rawRow.switch_key : ''
                        };
                        rows.push(row);
                        placed.set(folded(row.key), row);
                        if (row.switch_key !== '') {
                            placed.set(folded(row.switch_key), {
                                key: row.switch_key, expert: row.expert, widget: 'toggle',
                                label: row.label + ' (on or off)', help: row.help, unit: '',
                                value_labels: { 'true': 'On', 'false': 'Off' }, switch_key: ''
                            });
                        }
                    });
                    cards.push({
                        id: rawCard.id,
                        title: typeof rawCard.title === 'string' ? rawCard.title : '',
                        source: typeof rawCard.source === 'string' ? rawCard.source : '',
                        rows: rows
                    });
                });
                tabs.push({
                    id: rawTab.id,
                    label: typeof rawTab.label === 'string' ? rawTab.label : rawTab.id,
                    cards: cards
                });
            });
            pages.push({
                id: rawPage.id,
                label: typeof rawPage.label === 'string' ? rawPage.label : rawPage.id,
                icon: typeof rawPage.icon === 'string' ? rawPage.icon : 'settings',
                tabs: tabs
            });
        });
        const hidden = [];
        (Array.isArray(document.hidden) ? document.hidden : []).forEach(function (entry) {
            if (entry && typeof entry.key === 'string') {
                hidden.push({ key: entry.key, reason: typeof entry.reason === 'string' ? entry.reason : '' });
            }
        });
        return { layout: { pages: pages, hidden: hidden }, rows: placed };
    }

    // The schema as two maps over the folded "Section.key": the entry itself and the spelling the server uses.
    function indexSchema(document) {
        const entries = new Map();
        const spelling = new Map();
        const list = document && Array.isArray(document.schema) ? document.schema : [];
        list.forEach(function (item) {
            if (!item || typeof item.section !== 'string' || typeof item.key !== 'string') return;
            const key = item.section === '' ? item.key : item.section + '.' + item.key;
            entries.set(folded(key), {
                key: key,
                type: typeof item.type === 'string' ? item.type : 'string',
                default: typeof item.default === 'string' ? item.default : '',
                // What a new config.ini holds where that is not the meaning of a missing key; null otherwise.
                initial: typeof item.initial === 'string' ? item.initial : null,
                min: typeof item.min === 'string' ? item.min : '',
                max: typeof item.max === 'string' ? item.max : '',
                values: Array.isArray(item.values) ? item.values : [],
                flags: Array.isArray(item.flags) ? item.flags : [],
                depends_on: item.depends_on && typeof item.depends_on.key === 'string' ? item.depends_on : null
            });
            spelling.set(folded(key), key);
        });
        return { entries: entries, spelling: spelling };
    }

    // Whether two stored texts mean the same to the loader: "on" and "true", "1.0" and "1", "#FFFFFF" and "ffffff".
    function sameValue(entry, left, right) {
        const texts = [left, right].map(function (text) { return folded(String(text)).trim(); });
        if (texts[0] === texts[1]) return true;
        const type = entry ? entry.type : '';
        if (type === 'bool') {
            const words = texts.map(function (text) {
                if (['true', '1', 'yes', 'on'].indexOf(text) >= 0) return true;
                return ['false', '0', 'no', 'off'].indexOf(text) >= 0 ? false : null;
            });
            return words[0] !== null && words[0] === words[1];
        }
        if (type === 'int' || type === 'float_text') {
            const numbers = texts.map(Number);
            return texts.indexOf('') < 0 && Number.isFinite(numbers[0]) && numbers[0] === numbers[1];
        }
        return /^#?[0-9a-f]{6}$/.test(texts[0]) && texts[0].replace('#', '') === texts[1].replace('#', '');
    }

    // The snapshot as indexes: `stored` maps "<scope>\0<folded key>" to the text the file holds for that scope (the
    // global scope's name is `globalScope`, a profile's is its folded name), and `effective` maps a folded scope name
    // to its map of folded keys and readings ({value, origin}), and `audio` is the resolved audio routing. `revision` is
    // null when the document carries none.
    function indexSnapshot(document, globalScope) {
        const answer = { snapshot: null, stored: new Map(), effective: new Map(), revision: null, audio: [] };
        if (!document || typeof document !== 'object') return answer;
        answer.snapshot = document;
        const values = document.values && typeof document.values === 'object' ? document.values : {};
        Object.keys(values).forEach(function (key) {
            if (typeof values[key] === 'string') answer.stored.set(globalScope + '\u0000' + folded(key), values[key]);
        });
        const profiles = Array.isArray(document.profiles) ? document.profiles : [];
        profiles.forEach(function (profile) {
            if (!profile || typeof profile.name !== 'string') return;
            // A setting of the profile itself ("audio_track") overrides nothing, so the document carries it only among the
            // file's values, as "Profile.<name>.audio_track" or in the legacy section's spelling.
            const sections = ['profile.', 'app.'].map(function (family) { return family + folded(profile.name) + '.'; });
            Object.keys(values).forEach(function (key) {
                const name = folded(key);
                const section = sections.filter(function (prefix) { return name.indexOf(prefix) === 0; })[0];
                if (section === undefined || typeof values[key] !== 'string') return;
                const own = name.slice(section.length);
                if (own.indexOf('.') < 0) answer.stored.set(folded(profile.name) + '\u0000' + own, values[key]);
            });
            Object.keys(profile.overrides || {}).forEach(function (key) {
                if (typeof profile.overrides[key] === 'string') {
                    answer.stored.set(folded(profile.name) + '\u0000' + folded(key), profile.overrides[key]);
                }
            });
        });
        const effective = document.effective && typeof document.effective === 'object' ? document.effective : {};
        Object.keys(effective).forEach(function (name) {
            const rows = new Map();
            const scopeRows = effective[name];
            if (scopeRows && typeof scopeRows === 'object') {
                Object.keys(scopeRows).forEach(function (key) {
                    const reading = scopeRows[key];
                    if (reading && typeof reading.value === 'string') {
                        rows.set(folded(key), {
                            value: reading.value,
                            origin: typeof reading.origin === 'string' ? reading.origin : 'default'
                        });
                    }
                });
            }
            answer.effective.set(folded(name), rows);
        });
        if (typeof document.revision === 'number') answer.revision = document.revision;
        // The audio routing the loader resolved (webui_settings_api.h, "audio"): kept as plain records, an entry of
        // the wrong shape dropped, so the Audio page reads only what it can draw.
        (Array.isArray(document.audio) ? document.audio : []).forEach(function (route) {
            if (!route || typeof route.section !== 'string' || typeof route.kind !== 'string') return;
            answer.audio.push({
                kind: route.kind,
                state: typeof route.state === 'string' ? route.state : 'recorded',
                section: route.section,
                process: typeof route.process === 'string' ? route.process : '',
                tracks: (Array.isArray(route.tracks) ? route.tracks : []).filter(function (track) {
                    return typeof track === 'number' && track >= 1 && track <= 255;
                })
            });
        });
        return answer;
    }

    ce.storeDocuments = {
        folded: folded,
        familyAddress: familyAddress,
        parseLayout: parseLayout,
        indexSchema: indexSchema,
        indexSnapshot: indexSnapshot,
        sameValue: sameValue
    };
}(window.ce = window.ce || {}));
