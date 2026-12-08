"""Node harness for the Audio page's routing matrix model (`frontend/webui/assets/js/audio_routing_model.js`).

Split out of `tools/tests/test_webui_assets.py` so that file stays under its line target while
`AudioRoutingBehaviourTest` executes every check under node.
"""

from __future__ import annotations

# What the routing matrix shows and writes, run rather than read: the model is a plain browser script with no DOM, so
# this harness loads it under node and drives it with the runtime's resolved routing plus a scripted draft. It pins the
# rules a person relies on: the draft's tracks and switches over the runtime's answer, a superseded main output that an
# explicit switch brings back, the same-track warning the settings template documents, the tracks a new member writes,
# the refusal to leave a source on no track, and which keys a removed member takes with it - its legacy [Audio.N]
# spelling included, and never a member whose number merely starts the same way.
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
    vm.runInContext(fs.readFileSync(path.join(ASSETS, 'js', 'audio_routing_model.js'), 'utf8'), context,
                    { filename: 'audio_routing_model.js' });
    return context.ce.audioRoutingModel;
}

function reader(values) {
    return function (key) {
        return Object.prototype.hasOwnProperty.call(values, key) ? values[key] : { value: '', origin: 'default' };
    };
}

const ROUTES = [
    { kind: 'system', state: 'superseded', section: 'SystemAudio', process: '', tracks: [1] },
    { kind: 'system', state: 'recorded', section: 'SystemAudio.2', process: '', tracks: [12] },
    { kind: 'microphone', state: 'recorded', section: 'Microphone', process: '', tracks: [2] },
    { kind: 'application', state: 'recorded', section: 'Profile.Game', process: 'Game.exe', tracks: [3] }
];

function main() {
    const model = load();

    equal(model.parseTracks(' 3, 1,x,3,0,256,12 '), [1, 3, 12], 'a track list is read the way the loader reads it');

    // The runtime's answer alone, in Global: four rows, three tracks, the next track one past the highest.
    const plain = model.build({ routes: ROUTES, scope: 'global', read: reader({}), drafted: [] });
    equal(plain.rows.map(function (row) { return row.label; }),
          ['System audio', 'Output device 2', 'Microphone', 'Game (game audio)'], 'the sources in the file\'s order');
    equal(plain.columns, [1, 2, 3, 12], 'one column per track in use');
    equal(plain.next, 13, 'the new-track column');
    equal(plain.rows.map(function (row) { return row.editable; }), [true, true, true, false],
          'a profile\'s game audio is edited in its own scope');
    equal(plain.rows[0].enabled, false, 'a superseded main output is not recorded');
    equal(plain.warnings, [], 'nothing shares a track yet');

    // The draft over it: the main output's switch written down, the numbered output moved onto the game's track, and a
    // second microphone added but not applied.
    const drafted = model.build({
        routes: ROUTES,
        scope: 'global',
        read: reader({
            'SystemAudio.enabled': { value: 'true', origin: 'draft' },
            'SystemAudio.2.track': { value: '3,12', origin: 'draft' },
            'Microphone.1.enabled': { value: 'true', origin: 'draft' },
            'Microphone.1.track': { value: '21', origin: 'draft' }
        }),
        drafted: ['SystemAudio.enabled', 'SystemAudio.2.track', 'Microphone.1.enabled', 'Microphone.1.track']
    });
    equal(drafted.rows[0].state, 'recorded', 'an explicit switch keeps the main output beside a numbered one');
    equal(drafted.rows[1].tracks, [3, 12], 'the draft\'s tracks win over the runtime\'s');
    equal(drafted.rows[4].label, 'Microphone 1', 'a drafted member is a row before it is applied');
    equal(drafted.rows[4].state, 'new', 'and says it is new');
    equal(drafted.columns, [1, 2, 3, 12, 21], 'its track is a column');
    equal(drafted.warnings.map(function (warning) { return warning.track; }), [3],
          'a game on a track that also records system audio is warned about');
    equal(drafted.mixes.map(function (mix) { return mix.track; }), [3], 'and that track is a mix');

    // The profile's own scope: only its game audio is editable, and its keys are the profile's own.
    const scoped = model.build({ routes: ROUTES, scope: 'game', read: reader({}), drafted: [] });
    equal(scoped.rows.map(function (row) { return row.editable; }), [false, false, false, true],
          'in a profile\'s scope only its game audio is editable');
    equal(scoped.rows[3].keys, { enabled: 'audio_enabled', track: 'audio_track', device: '' }, 'through its own keys');

    equal(model.nextMember(plain, 'SystemAudio'), 1, 'the lowest free output number');
    equal(model.nextMember(plain, 'Microphone'), 1, 'and microphone number');
    equal(model.additionFor('SystemAudio', 3),
          [{ key: 'SystemAudio.3.enabled', value: 'true' }, { key: 'SystemAudio.3.track', value: '13' }],
          'a new output writes the loader\'s default track for it');
    equal(model.additionFor('Microphone', 2)[1].value, '22', 'and a microphone its own');
    equal(model.additionFor('SystemAudio', 9), [], 'nine members is past the loader\'s eight');

    equal(model.toggledTracks(plain.rows[1], 1), '1,12', 'a tick adds a track');
    equal(model.toggledTracks(plain.rows[1], 12), null, 'the last track is never taken away');
    equal(model.toggledTracks(drafted.rows[1], 12), '3', 'any other track is');

    equal(model.memberKeys(plain.rows[1], ['SystemAudio.2.track', 'audio.2.device', 'SystemAudio.20.track',
                                           'SystemAudio.track', 'Microphone.2.track']),
          ['SystemAudio.2.track', 'audio.2.device'], 'a removed member takes exactly its own lines');
    console.log('all checks passed');
}

main();
"""


# The settings-file viewer's mask (js/diagnostics.js `maskSecrets`), run rather than read: a value the schema flags secret
# is masked in its own section and in a profile's override of it, comments and other values stay as they are, "Show
# secret values" shows the file as it stands, and without a schema every value is masked.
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
