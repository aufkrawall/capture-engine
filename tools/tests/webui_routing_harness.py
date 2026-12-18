"""Node harness for the Audio page's routing model (`frontend/webui/assets/js/audio_routing_model.js`).

Split out of `tools/tests/test_webui_assets.py` so that file stays under its line target while
`AudioRoutingBehaviourTest` executes every check under node.
"""

from __future__ import annotations

# What the Audio page shows and writes, run rather than read: the model is a plain browser script with no DOM, so this
# harness loads it under node and drives it with the runtime's resolved routing plus a scripted draft per scope. It pins
# the rules a person relies on: the draft's tracks and switches over the runtime's answer, a superseded main output that
# an explicit switch brings back, every game as a line of its own whose edits go to its profile, the track a game gets
# when it is switched on, the heard-twice warning the settings template documents (judged by the game's own routing),
# the track and the device a new source writes, the words Home has for all of it, the refusal to leave a source on no
# track, and which keys a removed device takes with
# it - its legacy [Audio.N] spelling included, and never a device whose number merely starts the same way.
ROUTING_HARNESS = r"""
const fs = require('node:fs');
const vm = require('node:vm');
const path = require('node:path');

const ASSETS = EMPTY;

function fail(message) {
    throw new Error(message);
}

function equal(actual, expected, what) {
    if (JSON.stringify(actual) !== JSON.stringify(expected)) {
        fail(what + ': expected ' + JSON.stringify(expected) + ', got ' + JSON.stringify(actual));
    }
}

function load() {
    const sandbox = { console: console, window: null };
    sandbox.window = sandbox;
    const context = vm.createContext(sandbox);
    ['audio_devices.js', 'audio_routing_model.js'].forEach(function (name) {
        vm.runInContext(fs.readFileSync(path.join(ASSETS, 'js', name), 'utf8'), context, { filename: name });
    });
    return context.ce.audioRoutingModel;
}

const SPEAKERS = { id: 'a', name: 'Speakers', kind: 'render', isDefault: true };
const TELEVISION = { id: 'b', name: 'TV', kind: 'render', isDefault: false };
const HEADSET = { id: 'c', name: 'Headset', kind: 'render', isDefault: false };
const MICROPHONE = { id: 'd', name: 'USB Mic', kind: 'capture', isDefault: true };

// `values` holds one map per scope; a key a scope does not hold is the default.
function reader(values) {
    return function (scope, key) {
        const own = values[scope] || {};
        return Object.prototype.hasOwnProperty.call(own, key) ? own[key] : { value: '', origin: 'default' };
    };
}

function draft(value) {
    return { value: value, origin: 'draft' };
}

function labels(sources) {
    return sources.map(function (source) { return source.label; });
}

const ROUTES = [
    { kind: 'system', state: 'superseded', section: 'SystemAudio', process: '', tracks: [1] },
    { kind: 'system', state: 'recorded', section: 'SystemAudio.2', process: '', tracks: [12] },
    { kind: 'microphone', state: 'recorded', section: 'Microphone', process: '', tracks: [2] },
    { kind: 'application', state: 'recorded', section: 'Profile.Game', process: 'Game.exe', tracks: [3] }
];
const PROFILES = [{ name: 'Game', process: 'Game.exe' }, { name: 'Other', process: 'Other.exe' }];

function build(scope, values, drafted, endpoints) {
    return load.model.build({
        routes: ROUTES, scope: scope, profiles: PROFILES, read: reader(values || {}), drafted: drafted || [],
        endpoints: endpoints || []
    });
}

// What a new install resolves to: system audio on track 1, the microphone switched off.
function fresh(values, endpoints, drafted) {
    return load.model.build({
        routes: [
            { kind: 'system', state: 'recorded', section: 'SystemAudio', process: '', tracks: [1] },
            { kind: 'microphone', state: 'disabled', section: 'Microphone', process: '', tracks: [2] }
        ],
        scope: 'global', profiles: [], read: reader({ global: values }), drafted: drafted || [], endpoints: endpoints
    });
}

function main() {
    const model = load.model = load();

    equal(model.parseTracks(' 3, 1,x,3,0,256,12 '), [1, 3, 12], 'a track list is read the way the loader reads it');

    // The runtime's answer alone, in Global: the sources in the file's order, and a line for the game that records
    // nothing.
    const plain = build('global');
    equal(labels(plain.rows), ['System audio', 'Output device 2', 'Microphone', 'Game', 'Other'], 'every source');
    equal(labels(plain.games), ['Game', 'Other'], 'one line per game, whether or not it records anything');
    equal(plain.columns, [1, 2, 3, 12], 'the tracks in use');
    equal(plain.next, 13, 'the track a new one gets');
    equal(plain.free, [4, 13], 'the lowest gap and the new one, not every number up to a device on track 12');
    equal(plain.rows[0].enabled, false, 'a superseded main output is not recorded');
    equal(plain.games[0].keys, { scope: 'Game', enabled: 'audio_enabled', track: 'audio_track', device: '' },
          'a game is edited through its own profile, from Global too');
    equal([plain.games[1].on, plain.games[1].process], [false, 'Other.exe'], 'a game without its own audio is off');
    equal(plain.tracks.map(function (item) { return [item.track, labels(item.sources), item.warning]; }),
          [[2, ['Microphone'], ''], [3, ['Game'], ''], [12, ['Output device 2'], '']], 'what ends up on each track');

    // Switching a game on gives it the track the other games use, because only one is played at a time; a game that
    // would share system audio's track gets a track of its own instead.
    equal(model.gameSwitch(plain, plain.games[1], true),
          [{ key: 'audio_enabled', value: 'true' }, { key: 'audio_track', value: '3' }], 'the games\' shared track');
    equal(model.gameSwitch(plain, plain.games[0], false), [{ key: 'audio_enabled', value: 'false' }],
          'switching off keeps the tracks for the next time');
    const mixed = build('global', { global: { 'SystemAudio.2.track': draft('3') } });
    equal(model.gameSwitch(mixed, mixed.games[1], true)[1].value, '4', 'never the track system audio is on');

    // The draft over it: the main output's switch written down, the numbered output moved onto the game's track, a
    // second microphone added and not applied, and the other game switched on in its profile's draft.
    const drafted = build('global', {
        global: {
            'SystemAudio.enabled': draft('true'),
            'SystemAudio.2.track': draft('3,12'),
            'Microphone.1.enabled': draft('true'),
            'Microphone.1.track': draft('21')
        },
        Other: { 'audio_enabled': draft('true'), 'audio_track': draft('5') }
    }, ['SystemAudio.enabled', 'SystemAudio.2.track', 'Microphone.1.enabled', 'Microphone.1.track']);
    equal(drafted.rows[0].state, 'recorded', 'an explicit switch keeps the main output beside a numbered one');
    equal(drafted.rows[1].tracks, [3, 12], 'the draft\'s tracks win over the runtime\'s');
    equal([drafted.rows[4].label, drafted.rows[4].state], ['Microphone 1', 'new'], 'an added device is there at once');
    equal([drafted.games[1].enabled, drafted.games[1].pending, drafted.games[1].tracks], [true, true, [5]],
          'a game\'s draft is its profile\'s');
    equal(drafted.columns, [1, 2, 3, 5, 12, 21], 'their tracks are offered');
    const shared = drafted.tracks.filter(function (item) { return item.warning !== ''; });
    equal(shared.map(function (item) { return item.track; }), [3], 'a game beside system audio is warned about');
    equal(shared[0].warning.indexOf('Game would be heard twice'), 0, 'by name');

    // Moving everything off track 1 leaves it on offer, so a game can be put there alone with system audio and the
    // microphone mixed on track 2.
    const freed = function (system, microphone, game) {
        return model.build({
            routes: [
                { kind: 'system', state: 'recorded', section: 'SystemAudio', process: '', tracks: [1] },
                { kind: 'microphone', state: 'recorded', section: 'Microphone', process: '', tracks: [2] },
                { kind: 'application', state: 'recorded', section: 'Profile.Game', process: 'Game.exe', tracks: [3] }
            ],
            scope: 'global', profiles: PROFILES, drafted: ['SystemAudio.track', 'Microphone.track'],
            read: reader({
                global: { 'SystemAudio.track': draft(system), 'Microphone.track': draft(microphone) },
                Game: { 'audio_track': draft(game) }
            })
        });
    };
    equal(freed('2', '2', '3').free, [1, 4], 'a track nobody uses any more is still offered');
    equal(freed('2', '2', '2').free, [1, 3], 'with every source on one track too');
    equal(freed('3', '3', '3').free, [1, 4], 'a gap below is always reachable');
    equal(freed('1', '2', '3').free, [4], 'without a gap there is only the new track');
    equal(freed('1', '2', '255').free, [3], 'and only the gap once the last number is taken');
    equal(freed('2', '2', '1').tracks.map(function (item) { return [item.track, labels(item.sources), item.warning]; }),
          [[1, ['Game'], ''], [2, ['System audio', 'Microphone'], '']], 'the game alone on track 1');

    // A game whose profile routes the devices its own way is judged by that, not by the global settings.
    const elsewhere = build('global', {
        global: { 'SystemAudio.2.track': draft('3') },
        Game: { 'SystemAudio.2.track': { value: '7', origin: 'profile' } }
    });
    equal(elsewhere.tracks.filter(function (item) { return item.warning !== ''; }), [], 'no false alarm');

    // A device taken away is gone before it is applied, and a switch taken back from a game leaves it off.
    const removed = build('global', {
        global: { 'SystemAudio.2.enabled': { value: 'true', origin: 'removed' } },
        Game: { 'audio_enabled': { value: 'true', origin: 'removed' } }
    });
    equal(labels(removed.rows), ['System audio', 'Microphone', 'Game', 'Other'], 'a removed device');
    equal([removed.games[0].on, removed.games[0].pending], [false, true], 'a game without its switch is off');

    // An entry that names no program is switched on and records nothing.
    const blind = model.build({
        routes: [{ kind: 'application', state: 'no_target', section: 'AppAudio.1', process: '', tracks: [3] }],
        scope: 'global', profiles: [], read: reader({ global: { 'AppAudio.1.enabled': draft('true') } }), drafted: []
    });
    equal([blind.games[0].label, blind.games[0].on, blind.games[0].enabled, blind.tracks],
          ['Application audio 1', true, false, []], 'no target');

    // A profile's own scope: its game audio, and the devices as that game records them.
    const scoped = build('Game', { Game: { 'SystemAudio.2.track': { value: '3', origin: 'profile' } } });
    equal(scoped.games.filter(function (row) { return row.editable; }).map(function (row) { return row.label; }),
          ['Game'], 'one game is edited in its own scope');
    equal(scoped.rows[1].keys.scope, 'Game', 'a device edit there is the game\'s own override');
    equal([scoped.rows[1].tracks, scoped.rows[1].pending], [[3], false], 'a stored override is not an unsaved edit');
    equal(scoped.tracks.map(function (item) { return [item.track, item.warning !== '']; }), [[2, false], [3, true]],
          'and the overview is that game\'s recording');

    equal(model.additionFor(plain, 'SystemAudio', false),
          [{ key: 'SystemAudio.1.enabled', value: 'true' }, { key: 'SystemAudio.1.track', value: '13' }],
          'a new output gets a track of its own, and no device while none is known');

    // A new source starts on a device nobody records yet, and the first extra output keeps the main one recorded.
    const desk = [SPEAKERS, TELEVISION, HEADSET, MICROPHONE];
    const start = fresh({}, desk);
    equal(model.additionFor(start, 'SystemAudio', false), [
        { key: 'SystemAudio.enabled', value: 'true' }, { key: 'SystemAudio.1.enabled', value: 'true' },
        { key: 'SystemAudio.1.track', value: '3' }, { key: 'SystemAudio.1.device', value: 'TV' }
    ], 'the first output beside the default one');
    equal(model.additionFor(start, 'SystemAudio', true)[0].key, 'SystemAudio.1.enabled', 'a written switch is kept');
    equal(model.additionFor(start, 'Microphone', false).map(function (edit) { return edit.value; }),
          ['true', '3', 'USB Mic'], 'a microphone that is switched off leaves its device to a new source');
    const second = fresh({
        'SystemAudio.1.enabled': draft('true'), 'SystemAudio.1.track': draft('3'), 'SystemAudio.1.device': draft('TV')
    }, desk, ['SystemAudio.1.enabled']);
    equal(model.additionFor(second, 'SystemAudio', false), [
        { key: 'SystemAudio.2.enabled', value: 'true' }, { key: 'SystemAudio.2.track', value: '4' },
        { key: 'SystemAudio.2.device', value: 'Headset' }
    ], 'the next one is the next device');
    equal(labels(second.tracks[1].sources), ['TV'], 'a further device is called by its name');
    const all = fresh({
        'SystemAudio.1.enabled': draft('true'), 'SystemAudio.1.track': draft('1'),
        'SystemAudio.1.device': draft('speakers')
    }, [SPEAKERS, MICROPHONE], ['SystemAudio.1.enabled']);
    equal(model.additionProblem(all, 'SystemAudio'), 'Every connected output device is recorded already.', 'none left');
    equal(model.additionFor(all, 'SystemAudio', false), [], 'and nothing is written');
    equal(model.additionProblem(all, 'Microphone'), '', 'a microphone is left');
    equal([all.tracks[0].warning, all.tracks[0].note],
          ['', 'System audio and Speakers are the same device right now. This track records it once.'],
          'one device twice on a track is only said');
    const pairs = fresh({
        'SystemAudio.1.enabled': draft('true'), 'SystemAudio.1.track': draft('1'),
        'SystemAudio.1.device': draft('speakers'),
        'SystemAudio.2.enabled': draft('true'), 'SystemAudio.2.track': draft('1'), 'SystemAudio.2.device': draft('TV'),
        'SystemAudio.3.enabled': draft('true'), 'SystemAudio.3.track': draft('1'), 'SystemAudio.3.device': draft('tv')
    }, desk, ['SystemAudio.1.enabled', 'SystemAudio.2.enabled', 'SystemAudio.3.enabled']);
    equal(pairs.tracks[0].note.split(' This track records it once.').length - 1, 2, 'two devices, each named twice');
    equal(second.tracks[0].note, '', 'and nothing is said about different ones');
    equal(fresh({}, desk).tracks[0].note, '', 'nor about one source');
    const full = model.build({
        routes: [1, 2, 3, 4, 5, 6, 7, 8].map(function (number) {
            return { kind: 'system', state: 'recorded', section: 'SystemAudio.' + number, process: '',
                     tracks: [number] };
        }),
        scope: 'global', profiles: [], read: reader({}), drafted: []
    });
    equal(model.additionFor(full, 'SystemAudio', true), [], 'nine devices is past the loader\'s eight');

    // Home's one line: what is recorded, not which switches two of the sources have.
    equal(model.summary(plain), ['microphone', 'output device 2', 'game audio'], 'a replaced main output is left out');
    equal(model.summary(second), ['system audio', 'TV'], 'one further device by its name');
    equal(model.summary(drafted), ['system audio', 'microphone', '2 more devices', 'game audio'], 'several by number');
    equal(model.summary(fresh({ 'SystemAudio.enabled': draft('false') }, desk)), ['no sound'], 'nothing switched on');
    equal(model.summary(model.build({})), [], 'settings that could not be read say nothing');

    equal(model.toggledTracks([12], 1), '1,12', 'a press adds a track');
    equal(model.toggledTracks([12], 12), null, 'the last track is never taken away');
    equal(model.toggledTracks([3, 12], 12), '3', 'any other track is');

    equal(model.wordsFor('SystemAudio.2.track'), 'Output device 2 tracks', 'a numbered device reads as words');
    equal(model.wordsFor('audio_enabled'), 'Record the game\'s own audio', 'and so does a game\'s switch');
    equal(model.wordsFor('Video.fps'), '', 'no other key is this page\'s');

    equal(model.memberKeys(plain.rows[1], ['SystemAudio.2.track', 'audio.2.device', 'SystemAudio.20.track',
                                           'SystemAudio.track', 'Microphone.2.track']),
          ['SystemAudio.2.track', 'audio.2.device'], 'a removed device takes exactly its own lines');
    console.log('all checks passed');
}

main();
"""


# The settings-file viewer's mask (js/diagnostics.js `maskSecrets`), run rather than read: a value the schema flags
# secret is masked in its own section and in a profile's override of it, comments and other values stay as they are,
# "Show secret values" shows the file as it stands, and without a schema every value is masked.
DIAGNOSTICS_HARNESS = r"""
const fs = require('node:fs');
const vm = require('node:vm');
const path = require('node:path');

const ASSETS = EMPTY;

function equal(actual, expected, what) {
    if (JSON.stringify(actual) !== JSON.stringify(expected)) {
        throw new Error(what + ': expected ' + JSON.stringify(expected) + ', got ' + JSON.stringify(actual));
    }
}

function load(schemaLoaded) {
    const sandbox = { console: console, window: null };
    sandbox.window = sandbox;
    const context = vm.createContext(sandbox);
    context.ce = {
        dom: {},
        cards: { register: function () {} },
        store: {
            schemaLoaded: function () { return schemaLoaded; },
            flags: function (address) {
                const name = address.toLowerCase();
                return name === 'streaming.stream_key' || name.endsWith('.streaming.stream_key') ? ['secret'] : [];
            }
        }
    };
    vm.runInContext(fs.readFileSync(path.join(ASSETS, 'js', 'diagnostics.js'), 'utf8'), context,
                    { filename: 'diagnostics.js' });
    return context.ce.diagnostics;
}

const FILE = '; stream_key=comment\r\n[Streaming]\r\nstream_key=live_abc\r\nserver=rtmp://x\r\n' +
             '[Profile.Game]\r\nStreaming.stream_key=other\r\nVideo.fps=60\r\n';
const known = load(true);
const masked = known.maskSecrets(FILE, false);
equal(masked.indexOf('live_abc'), -1, 'the secret is masked');
equal(masked.indexOf('other'), -1, 'and a profile override of it');
equal(masked.indexOf('server=rtmp://x') >= 0, true, 'an ordinary value is shown');
equal(masked.indexOf('; stream_key=comment') >= 0, true, 'a comment is left as written');
equal(masked.split('\n').length, FILE.split('\n').length, 'every line is kept');
equal(known.maskSecrets(FILE, true), FILE, 'Show secret values shows the file as it stands');
const blind = load(false).maskSecrets(FILE, false);
equal(blind.indexOf('rtmp://x'), -1, 'without a schema every value is masked');
console.log('all checks passed');
"""
