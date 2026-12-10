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

    // The server validates the same document before it is packed, so this is a safety net rather than the rule: a
    // malformed entry is dropped instead of taking the page down with it. Answers the layout and the index of every
    // row a page places (a card that is not itself a row - the backup card - names a setting with the row's words).
    function parseLayout(document, widgets) {
        if (!document || !Array.isArray(document.pages)) return null;
        const pages = [];
        const placed = new Map();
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
                            value_labels: rawRow.value_labels && typeof rawRow.value_labels === 'object'
                                ? rawRow.value_labels
                                : {}
                        };
                        rows.push(row);
                        placed.set(folded(row.key), row);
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
        indexSnapshot: indexSnapshot
    };
}(window.ce = window.ce || {}));
