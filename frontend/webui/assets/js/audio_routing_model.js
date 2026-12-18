// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Audio page's routing as data: which source is recorded on which track, what a change would write, and what a person
// should be warned about. js/audio_cards.js and js/track_picker.js draw it; this file owns the rules and touches no DOM,
// so tools/tests/test_webui_assets.py runs it in Node.
//
// The routing itself is the runtime's (the snapshot's `audio` list, common/config/config_audio_routes.h): every source
// section the settings name, whether a recording opens it, and its tracks after the loader's own defaults. Nothing here
// re-derives a default. The page's own drafts are layered over it - a track list or a switch edited and not applied yet,
// a numbered source or a game's own audio added but not written - because that is what the person is looking at.
//
// What may be edited: the device sources in either scope - in a profile's an edit is that game's own override, like every
// other row - and a game's own audio (its profile's `audio_enabled` and `audio_track` keys) from Global or from its own
// profile. A row names the scope its keys belong to. The compatibility [AppAudio.N] sources are Global's alone.
//
// The warning is the settings template's own: a game recorded on a track through its own audio and through system audio
// is heard twice and can sound hollow (captureengine/config.ini.template, profile section). Two sources of one device on
// one track are no such case - the recorder puts a device on a track once - so those only get a note.

(function (ce) {
    'use strict';

    const GLOBAL_SCOPE = 'global';
    const MAX_TRACK = 255;
    // The numbered members a family may have (kMaxAudioSections in common/config/config.h).
    const MAX_MEMBERS = 8;
    const TRUE_WORDS = ['true', '1', 'yes', 'on'];
    const PROFILE_PREFIX = 'profile.';
    // The device families a page can add a member to, with the kind of Windows device each records (js/audio_devices.js).
    const FAMILIES = {
        SystemAudio: { kind: 'system', endpoints: 'render', word: 'output device' },
        Microphone: { kind: 'microphone', endpoints: 'capture', word: 'microphone' }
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
        if (profile !== '') return profile;
        const legacy = /^appaudio\.([0-9]+)$/i.exec(section);
        return legacy ? 'Application audio ' + legacy[1] : 'Application audio';
    }

    // What the review list and the palette call a key of this page that is no row of the layout: a game's own audio and a
    // numbered device. '' for every other key.
    function wordsFor(key) {
        const name = folded(key);
        if (name === 'audio_enabled') return 'Record the game\'s own audio';
        if (name === 'audio_track') return 'Tracks of the game\'s own audio';
        const dot = String(key).lastIndexOf('.');
        if (memberOf(String(key).slice(0, dot)) === null) return '';
        const label = labelOf('', String(key).slice(0, dot));
        const setting = name.slice(dot + 1);
        if (setting === 'enabled') return 'Record ' + label.toLowerCase();
        if (setting === 'track') return label + ' tracks';
        return setting === 'device' ? label : '';
    }

    // The keys one source is edited through and the scope they belong to, or null when the page cannot edit it in `scope`.
    function keysOf(kind, section, scope) {
        const profile = profileOf(section);
        if (profile !== '') {
            if (scope !== GLOBAL_SCOPE && folded(scope) !== folded(profile)) return null;
            return { scope: profile, enabled: 'audio_enabled', track: 'audio_track', device: '' };
        }
        if (kind === 'application' && scope !== GLOBAL_SCOPE) return null;
        return {
            scope: scope,
            enabled: section + '.enabled',
            track: section + '.track',
            device: kind === 'application' ? '' : section + '.device'
        };
    }

    // The switch and the tracks of one source as the scope of `keys` sees them: `base` is the runtime's answer, and what
    // the scope itself says - a game's own override, or an edit that is not applied yet - comes over it.
    function factsOf(base, keys, read) {
        const facts = {
            state: base.state, on: base.on, enabled: base.enabled, tracks: base.tracks, pending: false, gone: false
        };
        const own = function (reading) { return reading.origin === 'draft' || reading.origin === 'profile'; };
        const enabled = read(keys.scope, keys.enabled);
        if (enabled.origin === 'removed') {
            facts.pending = true;
            facts.gone = true;
        } else if (own(enabled)) {
            facts.on = isTrue(enabled.value);
            facts.pending = enabled.origin === 'draft';
            // An explicit switch is what keeps the main output next to a numbered one: the loader reads it then. A source
            // with no program to follow stays one: its switch is on and nothing is recorded.
            if (!facts.on) facts.state = 'disabled';
            else if (base.state !== 'no_target') facts.state = 'recorded';
            facts.enabled = facts.state === 'recorded';
        }
        const tracks = read(keys.scope, keys.track);
        if (tracks.origin === 'removed') facts.pending = true;
        if (!own(tracks)) return facts;
        const parsed = parseTracks(tracks.value);
        if (parsed.length !== 0) facts.tracks = parsed;
        if (tracks.origin === 'draft') facts.pending = true;
        return facts;
    }

    // One source: the runtime's route, with the scope's own switch and tracks over it. `read(scope, key)` answers
    // { value, origin } for a key of that scope (js/store.js's at).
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
            // The switch as it stands, and whether a recording opens the source: an entry without a program is on and
            // records nothing.
            on: route.state === 'recorded' || route.state === 'no_target',
            enabled: route.state === 'recorded',
            tracks: (route.tracks || []).slice().sort(function (left, right) { return left - right; }),
            keys: keys,
            editable: keys !== null,
            pending: false
        };
        if (!keys) return row;
        if (keys.device !== '') row.device = String(read(keys.scope, keys.device).value || '');
        const facts = factsOf(row, keys, read);
        row.state = facts.state;
        row.on = facts.on;
        row.enabled = facts.enabled;
        row.tracks = facts.tracks;
        row.pending = facts.pending;
        if (!facts.gone) return row;
        // A game's audio without its switch is off; a numbered device taken away is gone (build() drops it), while a game
        // that takes back its own setting for one records what the global settings say again.
        row.removed = row.member !== null && scope === GLOBAL_SCOPE;
        if (row.profile !== '') {
            row.on = false;
            row.enabled = false;
            row.state = 'disabled';
        }
        return row;
    }

    // A source the draft adds and the file does not hold yet: a numbered device in Global, the profile's own game audio
    // in its scope. Its every fact is the draft's.
    function draftRowOf(section, kind, scope, read) {
        const keys = keysOf(kind, section, scope);
        if (!keys) return null;
        const enabled = isTrue(read(keys.scope, keys.enabled).value);
        return {
            section: section,
            kind: kind,
            label: labelOf(kind, section),
            process: '',
            device: keys.device !== '' ? String(read(keys.scope, keys.device).value || '') : '',
            profile: profileOf(section),
            member: memberOf(section),
            state: enabled ? 'new' : 'disabled',
            on: enabled,
            enabled: enabled,
            tracks: parseTracks(read(keys.scope, keys.track).value),
            keys: keys,
            editable: true,
            pending: true
        };
    }

    function sameSection(left, right) {
        return folded(left) === folded(right);
    }

    // The whole routing. `input`: routes (the snapshot's `audio`), scope, profiles ([{ name, process }], the games the
    // settings hold), read(scope, key), drafted (the global scope's drafted keys), endpoints (the connected devices, empty
    // while they are unknown). Answers the rows - each with the connected device it records - the game rows alone
    // (one per profile, whether or not it records anything yet), the tracks in use, the next free one, every unused one a
    // source can be put on, and what ends up on each track with its warning.
    function build(input) {
        const scope = input && typeof input.scope === 'string' ? input.scope : GLOBAL_SCOPE;
        const read = input && typeof input.read === 'function' ? input.read : function () {
            return { value: '', origin: 'default' };
        };
        const routes = input && Array.isArray(input.routes) ? input.routes : [];
        const rows = [];
        routes.forEach(function (route) {
            if (!route || typeof route.section !== 'string' || typeof route.kind !== 'string') return;
            const row = rowOf(route, scope, read);
            if (row.removed !== true) rows.push(row);
        });
        (scope === GLOBAL_SCOPE && input && Array.isArray(input.drafted) ? input.drafted : []).forEach(function (key) {
            const member = /^((systemaudio|microphone)\.[0-9]+)\.enabled$/i.exec(String(key));
            if (!member) return;
            const parsed = memberOf(member[1]);
            const section = parsed.family + '.' + parsed.member;
            if (rows.some(function (row) { return sameSection(row.section, section); })) return;
            rows.push(draftRowOf(section, FAMILIES[parsed.family].kind, scope, read));
        });
        // The loader reports a game's audio only once its profile names it, so a game without is a row of its own here: off,
        // and on no track until it is switched on.
        (input && Array.isArray(input.profiles) ? input.profiles : []).forEach(function (profile) {
            const section = 'Profile.' + profile.name;
            const known = rows.filter(function (row) { return sameSection(row.section, section); })[0];
            const row = known || draftRowOf(section, 'application', scope, read);
            if (!row) return;
            if (row.process === '') row.process = profile.process || '';
            if (!known) rows.push(row);
        });
        const endpoints = input && Array.isArray(input.endpoints) ? input.endpoints : [];
        rows.forEach(function (row) {
            const kind = endpointKindOf(row);
            row.endpoint = kind === '' ? null : ce.audioDevices.find(row.device, kind, endpoints);
            row.deviceName = row.endpoint ? ce.audioDevices.labelOf(row.endpoint, endpoints) : '';
        });

        const columns = [];
        rows.forEach(function (row) {
            row.tracks.forEach(function (track) {
                if (columns.indexOf(track) < 0) columns.push(track);
            });
        });
        columns.sort(function (left, right) { return left - right; });
        // The track a new one gets: one past the highest in use, or the first gap once 255 is taken.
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
        // The unused tracks a source can be put on: the new one, and the numbers left free below. Moving the last source off
        // track 1 must not take track 1 away from the others. With N tracks in use only 1..N is searched: that always
        // holds a gap when there is one, and a numbered device on track 21 does not bring twenty buttons with it.
        const free = next === 0 ? [] : [next];
        for (let track = columns.length; track >= 1; track -= 1) {
            if (columns.indexOf(track) < 0 && free.indexOf(track) < 0) free.unshift(track);
        }

        // Whether `game` is heard through an output device on `track` as well. A game may route its devices its own way, so
        // the answer is its profile's, whichever scope is on screen.
        function heardOn(source, game, track) {
            const facts = scope === GLOBAL_SCOPE && game.profile !== ''
                ? factsOf(source, keysOf(source.kind, source.section, game.profile), read) : source;
            return facts.enabled && facts.tracks.indexOf(track) >= 0;
        }

        // In a profile's scope the recording is that game's, so the other games' own audio is not part of it.
        const recorded = rows.filter(function (row) {
            return row.enabled && (scope === GLOBAL_SCOPE || row.profile === '' || folded(row.profile) === folded(scope));
        });
        const outputs = rows.filter(function (row) { return row.kind === 'system'; });
        const tracks = [];
        columns.forEach(function (track) {
            const on = recorded.filter(function (row) { return row.tracks.indexOf(track) >= 0; });
            if (on.length === 0) return;
            const twice = on.filter(function (row) {
                return row.kind === 'application' && outputs.some(function (source) {
                    return heardOn(source, row, track);
                });
            });
            // One group of sources for every device that more than one of them means.
            const same = [];
            on.forEach(function (row) {
                if (!row.endpoint || same.some(function (group) { return group.indexOf(row) >= 0; })) return;
                const group = on.filter(function (other) { return other.endpoint === row.endpoint; });
                if (group.length > 1) same.push(group);
            });
            tracks.push({
                track: track,
                sources: on.map(function (row) { return { label: nameOf(row), kind: row.kind }; }),
                note: same.map(function (group) {
                    return listOf(group) + ' are the same device right now. This track records it once.';
                }).join(' '),
                warning: twice.length === 0 ? ''
                    : listOf(twice) + ' would be heard twice here: the output device on this track already contains ' +
                        (twice.length === 1 ? 'it' : 'them') + ', and the two can sound hollow together. Use different ' +
                        'tracks.'
            });
        });
        return {
            rows: rows,
            games: rows.filter(function (row) { return row.kind === 'application'; }),
            columns: columns,
            next: next,
            free: free,
            tracks: tracks,
            endpoints: endpoints
        };
    }

    // The kind of Windows device a source records, '' for a program's own audio.
    function endpointKindOf(row) {
        return row.kind === 'system' ? 'render' : row.kind === 'microphone' ? 'capture' : '';
    }

    // What a person calls a source: a further device by its own name once that is known.
    function nameOf(row) {
        return row.member && row.deviceName !== '' ? row.deviceName : row.label;
    }

    // What a recording hears, in the words of one line: "system audio", "microphone", a further device by its name or
    // how many there are, and the games' own audio. Empty when no source is known yet.
    function summary(model) {
        const on = model.rows.filter(function (row) { return row.enabled; });
        if (model.rows.length === 0) return [];
        if (on.length === 0) return ['no sound'];
        const further = on.filter(function (row) { return row.member; });
        const has = function (kind) {
            return on.some(function (row) { return row.kind === kind && !row.member; });
        };
        const words = [];
        if (has('system')) words.push('system audio');
        if (has('microphone')) words.push('microphone');
        if (further.length === 1) words.push(further[0].deviceName || further[0].label.toLowerCase());
        else if (further.length > 1) words.push(further.length + ' more devices');
        if (has('application')) words.push('game audio');
        return words;
    }

    function listOf(rows) {
        const names = rows.map(nameOf);
        return names.length < 3 ? names.join(' and ')
            : names.slice(0, -1).join(', ') + ' and ' + names[names.length - 1];
    }

    // What switching a game's own audio on writes. A game without a track gets the one the other games use, unless system
    // audio is on it too, and otherwise a track of its own: only one game is played at a time, and a track beside system
    // audio is the point of recording it.
    function gameSwitch(model, row, on) {
        const edits = [{ key: row.keys.enabled, value: on ? 'true' : 'false' }];
        if (!on || row.tracks.length !== 0) return edits;
        const shared = model.games.filter(function (other) {
            return other !== row && other.enabled && other.tracks.length !== 0 && !other.tracks.some(function (track) {
                return model.rows.some(function (source) {
                    return source.kind === 'system' && source.enabled && source.tracks.indexOf(track) >= 0;
                });
            });
        })[0];
        edits.push({ key: row.keys.track, value: shared ? shared.tracks.join(',') : String(model.next || 1) });
        return edits;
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

    // The first connected device of `family` no source records yet - or the one with the id `wanted` - or null.
    function unrecorded(model, family, wanted) {
        return model.endpoints.filter(function (item) {
            if (wanted && item.id !== wanted) return false;
            return item.kind === FAMILIES[family].endpoints && !model.rows.some(function (row) {
                return row.enabled && row.endpoint === item;
            });
        })[0] || null;
    }

    // Why no further device of `family` can be added, '' when one can. Without a device list nothing is known against it.
    function additionProblem(model, family) {
        const word = FAMILIES[family].word;
        if (nextMember(model, family) === 0) return 'There is no room for another ' + word + '.';
        if (model.endpoints.length === 0 || unrecorded(model, family)) return '';
        return 'Every connected ' + word + ' is recorded already.';
    }

    // The settings a new member writes: its switch, a track of its own, and the device - the first connected one nobody
    // records yet, because a second source on the default device would only record the same sound again.
    // `mainWritten` says whether the settings file holds the main output's own switch: the loader records that output
    // beside numbered ones only when it does, so the first extra output writes the state it has now instead of silently
    // replacing it. `wanted` is the id of one device to add instead of the first.
    function additionFor(model, family, mainWritten, wanted) {
        const device = unrecorded(model, family, wanted);
        if (additionProblem(model, family) !== '' || (wanted && !device)) return [];
        const section = family + '.' + nextMember(model, family);
        const edits = [];
        const extra = model.rows.some(function (row) { return row.member && row.member.family === family; });
        if (family === 'SystemAudio' && !extra && !mainWritten) {
            const main = model.rows.filter(function (row) { return row.section === family; })[0];
            edits.push({ key: family + '.enabled', value: main && main.enabled ? 'true' : 'false' });
        }
        edits.push({ key: section + '.enabled', value: 'true' }, { key: section + '.track', value: String(model.next || 1) });
        if (device) edits.push({ key: section + '.device', value: ce.audioDevices.valueFor(device, model.endpoints) });
        return edits;
    }

    // The track list a press leaves, or null when it would leave a source on no track at all (a source
    // is switched off with its switch, not by emptying its tracks, which the loader would read as its default).
    function toggledTracks(list, track) {
        const tracks = list.slice();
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
        wordsFor: wordsFor,
        build: build,
        gameSwitch: gameSwitch,
        summary: summary,
        additionProblem: additionProblem,
        additionFor: additionFor,
        toggledTracks: toggledTracks,
        memberKeys: memberKeys
    };
}(window.ce = window.ce || {}));
