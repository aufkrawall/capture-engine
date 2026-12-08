// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Audio page's routing matrix as data: which source is recorded on which track, what a change would write, and what
// a person should be warned about. js/audio_routing.js draws it; this file owns the rules and touches no DOM, so
// tools/tests/test_webui_assets.py runs it in Node.
//
// The routing itself is the runtime's (the snapshot's `audio` list, common/config/config_audio_routes.h): every source
// section the settings name, whether a recording opens it, and its tracks after the loader's own defaults. Nothing here
// re-derives a default. The page's own draft is layered over it - a track list or a switch edited and not applied yet,
// and a numbered source added but not written - because that is what the person is looking at.
//
// What may be edited follows the apply contract, which carries one scope: in Global every device source and every
// [AppAudio.N] section, in a profile's scope only that profile's own game audio (its `audio_enabled` and `audio_track`
// keys). Everything else is shown for context, so a warning about a shared track can name both halves.
//
// The warning is the settings template's own: a game recorded on a track through its own audio and through system
// audio is heard twice and can sound hollow (captureengine/config.ini.template, profile section).

(function (ce) {
    'use strict';

    const GLOBAL_SCOPE = 'global';
    const MAX_TRACK = 255;
    // The numbered members a family may have (kMaxAudioSections in common/config/config.h).
    const MAX_MEMBERS = 8;
    const TRUE_WORDS = ['true', '1', 'yes', 'on'];
    const PROFILE_PREFIX = 'profile.';
    // The device families a page can add a member to, with the track the loader gives member N by default (N+10 for an
    // output, N+20 for a microphone): a member the page adds writes that track, so the file says what it records.
    const FAMILIES = {
        SystemAudio: { kind: 'system', trackBase: 10 },
        Microphone: { kind: 'microphone', trackBase: 20 }
    };

    function folded(text) {
        return typeof text === 'string' ? text.toLowerCase() : '';
    }

    function isTrue(text) {
        return TRUE_WORDS.indexOf(folded(String(text === undefined || text === null ? '' : text).trim())) >= 0;
    }

    // A track list as the loader reads it: integers 1..255, comma-separated, duplicates and anything else dropped.
    function parseTracks(text) {
        const tracks = [];
        String(text === undefined || text === null ? '' : text).split(',').forEach(function (part) {
            const item = part.trim();
            if (!/^[0-9]+$/.test(item)) return;
            const number = Number(item);
            if (number >= 1 && number <= MAX_TRACK && tracks.indexOf(number) < 0) tracks.push(number);
        });
        return tracks.sort(function (left, right) { return left - right; });
    }

    // "SystemAudio.3" -> { family: 'SystemAudio', member: 3 }, or null for a section that is no numbered device member.
    function memberOf(section) {
        const match = /^(systemaudio|microphone)\.([0-9]+)$/i.exec(String(section || ''));
        if (!match) return null;
        const family = folded(match[1]) === 'systemaudio' ? 'SystemAudio' : 'Microphone';
        return { family: family, member: Number(match[2]) };
    }

    function profileOf(section) {
        const text = String(section || '');
        return folded(text).indexOf(PROFILE_PREFIX) === 0 ? text.slice(PROFILE_PREFIX.length) : '';
    }

    function labelOf(kind, section) {
        const member = memberOf(section);
        if (member) return (member.family === 'SystemAudio' ? 'Output device ' : 'Microphone ') + member.member;
        if (kind === 'system') return 'System audio';
        if (kind === 'microphone') return 'Microphone';
        const profile = profileOf(section);
        if (profile !== '') return profile + ' (game audio)';
        const legacy = /^appaudio\.([0-9]+)$/i.exec(section);
        return legacy ? 'Application audio ' + legacy[1] : 'Application audio';
    }

    // The keys one source is edited through in `scope`, or null when the scope cannot edit it.
    function keysOf(kind, section, scope) {
        const profile = profileOf(section);
        if (profile !== '') {
            if (scope === GLOBAL_SCOPE || folded(scope) !== folded(profile)) return null;
            return { enabled: 'audio_enabled', track: 'audio_track', device: '' };
        }
        if (scope !== GLOBAL_SCOPE) return null;
        return {
            enabled: section + '.enabled',
            track: section + '.track',
            device: kind === 'application' ? '' : section + '.device'
        };
    }

    // One row of the matrix: the runtime's route, with the draft's switch and tracks over it. `read(key)` answers
    // { value, origin } for a key of the scope on screen (js/store.js's value and origin).
    function rowOf(route, scope, read) {
        const keys = keysOf(route.kind, route.section, scope);
        const row = {
            section: route.section,
            kind: route.kind,
            label: labelOf(route.kind, route.section),
            process: route.process || '',
            device: '',
            profile: profileOf(route.section),
            member: memberOf(route.section),
            state: route.state,
            enabled: route.state === 'recorded',
            tracks: (route.tracks || []).slice().sort(function (left, right) { return left - right; }),
            keys: keys,
            editable: keys !== null,
            pending: false
        };
        if (!keys) return row;
        if (keys.device !== '') row.device = String(read(keys.device).value || '');
        const enabled = read(keys.enabled);
        if (enabled.origin === 'draft') {
            row.enabled = isTrue(enabled.value);
            row.pending = true;
            // An explicit switch is what keeps the main output next to a numbered one: the loader reads it then.
            if (row.state === 'superseded' && row.enabled) row.state = 'recorded';
            if (!row.enabled) row.state = 'disabled';
            else if (row.state === 'disabled') row.state = 'recorded';
        }
        const tracks = read(keys.track);
        if (tracks.origin === 'draft') {
            const parsed = parseTracks(tracks.value);
            if (parsed.length !== 0) {
                row.tracks = parsed;
                row.pending = true;
            }
        }
        return row;
    }

    // A source the draft adds and the file does not hold yet: a numbered device in Global, the profile's own game audio
    // in its scope. Its every fact is the draft's.
    function draftRowOf(section, kind, scope, read) {
        const keys = keysOf(kind, section, scope);
        if (!keys) return null;
        const enabled = isTrue(read(keys.enabled).value);
        return {
            section: section,
            kind: kind,
            label: labelOf(kind, section),
            process: '',
            device: keys.device !== '' ? String(read(keys.device).value || '') : '',
            profile: profileOf(section),
            member: memberOf(section),
            state: enabled ? 'new' : 'disabled',
            enabled: enabled,
            tracks: parseTracks(read(keys.track).value),
            keys: keys,
            editable: true,
            pending: true
        };
    }

    function sameSection(left, right) {
        return folded(left) === folded(right);
    }

    // The whole matrix. `input`: routes (the snapshot's `audio`), scope, read(key), drafted (the keys the scope's draft
    // holds). Answers the rows, the track columns, the next free track for the "new track" column, the tracks two or
    // more sources mix on, and the warnings.
    function build(input) {
        const scope = input && typeof input.scope === 'string' ? input.scope : GLOBAL_SCOPE;
        const read = input && typeof input.read === 'function' ? input.read : function () {
            return { value: '', origin: 'default' };
        };
        const routes = input && Array.isArray(input.routes) ? input.routes : [];
        const rows = [];
        routes.forEach(function (route) {
            if (!route || typeof route.section !== 'string' || typeof route.kind !== 'string') return;
            rows.push(rowOf(route, scope, read));
        });
        (input && Array.isArray(input.drafted) ? input.drafted : []).forEach(function (key) {
            const name = String(key);
            let section = '';
            let kind = '';
            const member = /^((systemaudio|microphone)\.[0-9]+)\.enabled$/i.exec(name);
            if (member && scope === GLOBAL_SCOPE) {
                const parsed = memberOf(member[1]);
                section = parsed.family + '.' + parsed.member;
                kind = FAMILIES[parsed.family].kind;
            } else if (folded(name) === 'audio_enabled' && scope !== GLOBAL_SCOPE) {
                section = 'Profile.' + scope;
                kind = 'application';
            }
            if (section === '' || rows.some(function (row) { return sameSection(row.section, section); })) return;
            const row = draftRowOf(section, kind, scope, read);
            if (row) rows.push(row);
        });

        const columns = [];
        rows.forEach(function (row) {
            row.tracks.forEach(function (track) {
                if (columns.indexOf(track) < 0) columns.push(track);
            });
        });
        columns.sort(function (left, right) { return left - right; });
        // The column a new track gets: one past the highest in use, or the first gap once 255 is taken.
        const highest = columns.length ? columns[columns.length - 1] : 0;
        let next = highest < MAX_TRACK ? highest + 1 : 0;
        if (next === 0) {
            for (let track = 1; track <= MAX_TRACK; track += 1) {
                if (columns.indexOf(track) < 0) {
                    next = track;
                    break;
                }
            }
        }

        const mixes = [];
        const warnings = [];
        columns.forEach(function (track) {
            const on = rows.filter(function (row) {
                return row.enabled && row.tracks.indexOf(track) >= 0;
            });
            if (on.length >= 2) {
                mixes.push({ track: track, labels: on.map(function (row) { return row.label; }) });
            }
            const system = on.filter(function (row) { return row.kind === 'system'; });
            const apps = on.filter(function (row) { return row.kind === 'application'; });
            if (system.length !== 0 && apps.length !== 0) {
                warnings.push({
                    track: track,
                    text: 'Track ' + track + ' records ' + apps.map(function (row) { return row.label; }).join(' and ') +
                        ' and also ' + system.map(function (row) { return row.label; }).join(' and ') +
                        ', which already contains that game. It is heard twice and can sound hollow: move one of ' +
                        'them to another track.'
                });
            }
        });
        return { rows: rows, columns: columns, next: next, mixes: mixes, warnings: warnings };
    }

    // The member a new device of `family` gets: the lowest number no row of the matrix uses, or 0 when all are taken.
    function nextMember(model, family) {
        for (let member = 1; member <= MAX_MEMBERS; member += 1) {
            const taken = model.rows.some(function (row) {
                return row.member && row.member.family === family && row.member.member === member;
            });
            if (!taken) return member;
        }
        return 0;
    }

    // The settings a new member writes: its switch, and the track the loader would have given it, spelled out.
    function additionFor(family, member) {
        const spec = FAMILIES[family];
        if (!spec || member < 1 || member > MAX_MEMBERS) return [];
        const section = family + '.' + member;
        return [
            { key: section + '.enabled', value: 'true' },
            { key: section + '.track', value: String(member + spec.trackBase) }
        ];
    }

    // The track list a cell's click leaves, or null when the click would leave a source on no track at all (a source
    // is switched off with its switch, not by emptying its tracks, which the loader would read as its default).
    function toggledTracks(row, track) {
        const tracks = row.tracks.slice();
        const at = tracks.indexOf(track);
        if (at >= 0) {
            if (tracks.length === 1) return null;
            tracks.splice(at, 1);
        } else {
            tracks.push(track);
        }
        return tracks.sort(function (left, right) { return left - right; }).join(',');
    }

    // The stored and drafted keys that make up one numbered member, so removing it leaves no line of its section behind.
    // A numbered output may still be spelled the legacy way ([Audio.N]); those lines belong to it too.
    function memberKeys(row, keys) {
        if (!row.member) return [];
        const prefixes = [folded(row.member.family + '.' + row.member.member + '.')];
        if (row.member.family === 'SystemAudio') prefixes.push(folded('Audio.' + row.member.member + '.'));
        return (keys || []).filter(function (key) {
            const name = folded(key);
            return prefixes.some(function (prefix) { return name.indexOf(prefix) === 0; });
        });
    }

    ce.audioRoutingModel = {
        parseTracks: parseTracks,
        build: build,
        nextMember: nextMember,
        additionFor: additionFor,
        toggledTracks: toggledTracks,
        memberKeys: memberKeys
    };
}(window.ce = window.ce || {}));
