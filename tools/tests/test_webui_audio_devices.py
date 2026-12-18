"""What the settings page knows about sound devices, run under node instead of read.

`frontend/webui/assets/js/audio_devices.js` decides which connected device a setting means and what a picker offers. The
recorder decides the same in C++, so both answer the cases of `tests/audio_device_selector_cases.inc`: a page that named
one device while another is recorded would be worse than no name at all.
"""

from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SCRIPTS = os.path.join(ROOT, "frontend", "webui", "assets", "js")
CASES = os.path.join(ROOT, "tests", "audio_device_selector_cases.inc")
NODE = shutil.which("node")

PRELUDE = r"""
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
function load(ce, names) {
    const sandbox = { console: console, setImmediate: setImmediate };
    sandbox.window = sandbox;
    sandbox.ce = ce;
    const context = vm.createContext(sandbox);
    names.forEach(function (name) { vm.runInContext(fs.readFileSync(path.join(SCRIPTS, name), 'utf8'), context); });
    return sandbox.ce;
}
function answer(value) { process.stdout.write(JSON.stringify(value)); }
function endpoint(number, name, kind, flags) {
    const id = '{0.0.' + (kind === 'capture' ? 1 : 0) + '.00000000}.{0000000' + number +
        '-aaaa-bbbb-cccc-000000000000}';
    return Object.assign({ id: id, name: name, kind: kind, isDefault: false }, flags || {});
}
const DESK = [
    endpoint(1, 'Speakers (Card)', 'render', { isDefault: true }),
    endpoint(2, 'TV (HDMI)', 'render'),
    endpoint(3, 'TV (HDMI)', 'render'),
    endpoint(4, 'Headset (BT)', 'render', { isCommunications: true }),
    endpoint(5, 'Microphone (2- USB Mic)', 'capture', { isDefault: true })
];
"""

SHARED = r"""
const rules = load({}, ['audio_devices.js']).audioDevices;
answer(CASE_LIST.map(function (item) {
    const list = item.names.map(function (name, at) { return endpoint(at, name, 'render'); });
    return list.indexOf(rules.find(item.wanted, 'render', list));
}));
"""

PICKER = r"""
const rules = load({}, ['audio_devices.js']).audioDevices;
const pick = function (text, kind) {
    const list = rules.choices(text, kind || 'render', DESK);
    return { list: list, chosen: list.filter(function (item) { return item.value === text; })
        .map(function (item) { return item.label; }) };
};
answer({
    ids: DESK.map(function (item) { return item.id; }),
    outputs: pick('').list,
    inputs: pick('', 'capture').list,
    chosen: ['', 'Communications', 'speakers (card)', DESK[2].id, DESK[0].id, 'TV (HDMI)', 'Old Headset',
        '{0.0.0.00000000}.{deadbeef-aaaa-bbbb-cccc-000000000000}'].map(function (text) { return pick(text).chosen; }),
    renumbered: pick('Microphone (USB Mic)', 'capture').chosen,
    values: DESK.map(function (item) { return rules.valueFor(item, DESK); }),
    problems: ['', 'communications', 'TV (HDMI)', 'Old Headset'].map(function (text) {
        return rules.problem(text, 'render', DESK) !== '';
    }),
    otherKind: rules.missing('Speakers (Card)', 'capture', DESK),
    defaults: [rules.find('', 'render', DESK).name, rules.find('communications', 'render', DESK).name],
    kinds: ['SystemAudio.device', 'SystemAudio.3.device', 'microphone.2.DEVICE', 'Microphone.track',
        'FaceCamera.device'].map(rules.kindOfKey)
});
"""

INVENTORY = r"""
let listed = { monitors: [], audio: DESK.slice(0, 1), cameras: [], encoders: [] };
const ce = load({ api: { send: async function () { return { ok: true, data: JSON.parse(JSON.stringify(listed)) }; } } },
    ['audio_devices.js', 'devices.js']);
(async function () {
    let told = 0;
    const before = ce.devices.pickerOptions('SystemAudio.device', '');
    await ce.devices.load();
    const release = ce.devices.onChange(function () { told += 1; });
    await ce.devices.load();
    const same = told;
    const missing = ce.devices.problem('SystemAudio.2.device', 'TV (HDMI)') !== '';
    listed.audio = DESK;
    await ce.devices.load();
    const grown = told;
    const there = ce.devices.problem('SystemAudio.2.device', 'TV (HDMI)');
    release();
    listed.audio = [];
    await ce.devices.load();
    answer({
        before: before, same: same, missing: missing, grown: grown, there: there, released: told,
        unread: [ce.devices.pickerOptions('SystemAudio.device', ''), ce.devices.problem('SystemAudio.device', 'x')]
    });
}());
"""


LEVELS = r"""
const ce = load({ cards: { register: function () {} } },
    ['audio_devices.js', 'audio_routing_model.js', 'audio_levels.js']);
const routing = function (device, track, extra) {
    return ce.audioRoutingModel.build({
        routes: [{ kind: 'system', state: 'recorded', section: 'SystemAudio', process: '', tracks: [1] },
            { kind: 'system', state: 'recorded', section: 'SystemAudio.1', process: '', tracks: track },
            { kind: 'microphone', state: 'disabled', section: 'Microphone', process: '', tracks: [2] }],
        scope: 'global', profiles: [], endpoints: DESK,
        read: function (scope, key) {
            return { value: key === 'SystemAudio.1.device' ? device : '', origin: 'global' };
        }
    });
};
const level = function (number, value, flags) {
    return Object.assign({ id: DESK[number].id, level: value, default: false, communications: false }, flags || {});
};
const heard = new Map();
const at = function (now, levels, model) {
    return ce.audioLevels.lines(DESK, levels, model || routing('TV (HDMI)', [3, 1]), heard, now);
};
const playing = [level(0, 40, { default: true }), level(1, 0), level(3, 30, { communications: true }), level(4, null)];
const quiet = playing.map(function (item) {
    return Object.assign({}, item, { level: item.level === null ? null : 0 });
});
answer({
    lines: at(1000, playing).map(function (item) {
        return [item.name, item.output, item.roles, item.level, item.recorded, item.missed];
    }),
    pause: at(8000, quiet)[2].missed,
    over: at(9001, quiet)[2].missed,
    added: at(1000, playing, routing(DESK[3].id, [4])).map(function (item) { return [item.recorded, item.missed]; }),
    edits: ce.audioRoutingModel.additionFor(routing('TV (HDMI)', [3]), 'SystemAudio', true, DESK[3].id),
    taken: ce.audioRoutingModel.additionFor(routing('TV (HDMI)', [3]), 'SystemAudio', true, DESK[0].id)
});
"""

HOTPLUG = r"""
let reads = 0;
let listed = DESK.slice(0, 2);
const ce = load({ api: { send: async function () {
    reads += 1;
    return { ok: true, data: { monitors: [], audio: JSON.parse(JSON.stringify(listed)), cameras: [], encoders: [] } };
} } }, ['audio_devices.js', 'devices.js']);
const seen = function (list, def, calls) {
    return list.map(function (item) {
        return { id: item.id, default: item.id === DESK[def].id, communications: item.id === DESK[calls].id };
    });
};
(async function () {
    await ce.devices.load();
    let told = 0;
    ce.devices.onChange(function () { told += 1; });
    ce.devices.sawAudio(seen(listed, 0, 1));
    const roles = [reads, told, ce.audioDevices.find('communications', 'render', ce.devices.audio()).name];
    ce.devices.sawAudio(seen(listed, 0, 1));
    const again = told;
    ce.devices.sawAudio(seen(listed, 1, 1));
    const moved = [told, ce.audioDevices.find('', 'render', ce.devices.audio()).name];
    listed = DESK;
    ce.devices.sawAudio(seen(DESK, 1, 1));
    ce.devices.sawAudio(seen(DESK, 1, 1));
    const settle = function () { return new Promise(function (done) { setImmediate(done); }); };
    await settle();
    const plugged = [reads, ce.devices.audio().length];
    // A device the list leaves out: asked for once, and again only when something else changes.
    const ghost = { id: 'ghost', default: false, communications: false };
    for (let poll = 0; poll < 5; poll += 1) {
        ce.devices.sawAudio(seen(DESK, 1, 1).concat([ghost]));
        await settle();
    }
    const ghostly = reads;
    listed = DESK.slice(0, 4);
    ce.devices.sawAudio(seen(listed, 1, 1));
    await settle();
    ce.devices.sawAudio(seen(listed, 1, 1));
    listed = DESK;
    ce.devices.sawAudio(seen(DESK, 1, 1));
    await settle();
    answer({ roles: roles, again: again, moved: moved, plugged: plugged, ghostly: ghostly, last: reads,
        count: ce.devices.audio().length });
}());
"""


def shared_cases() -> list[dict]:
    with open(CASES, encoding="utf-8") as handle:
        rows = re.findall(r'^CE_DEVICE_CASE\("([^"]*)", "([^"]*)", (-?\d+)\)$', handle.read(), re.M)
    return [{"names": names.split("|"), "wanted": wanted, "index": int(index)} for names, wanted, index in rows]


class AudioDevicesTest(unittest.TestCase):
    def run_rules(self, body: str, constants: str = "") -> dict:
        if NODE is None:
            self.skipTest("node is not on PATH, so the browser modules cannot be run here")
        script = "const SCRIPTS = " + json.dumps(SCRIPTS) + ";\n" + constants + PRELUDE + body
        result = subprocess.run([NODE, "-e", script], capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(result.stdout)

    def test_the_page_and_the_recorder_mean_the_same_device(self) -> None:
        cases = shared_cases()
        self.assertGreater(len(cases), 8, "the shared cases were read")
        seen = self.run_rules(SHARED, "const CASE_LIST = " + json.dumps(cases) + ";\n")
        self.assertEqual(seen, [case["index"] for case in cases])

    def test_a_picker_offers_every_device_once_and_shows_the_stored_one(self) -> None:
        seen = self.run_rules(PICKER)
        ids = seen["ids"]
        self.assertEqual(seen["outputs"], [
            {"value": "", "label": "Default output device"},
            {"value": "communications", "label": "Default communications device"},
            {"value": "Speakers (Card)", "label": "Speakers (Card) (Default)"},
            {"value": ids[1], "label": "TV (HDMI) (1 of 2)"},
            {"value": ids[2], "label": "TV (HDMI) (2 of 2)"},
            {"value": "Headset (BT)", "label": "Headset (BT)"},
        ])
        self.assertEqual([item["label"] for item in seen["inputs"]],
                         ["Default input device", "Default communications device", "Microphone (2- USB Mic) (Default)"])
        self.assertEqual(seen["chosen"], [
            ["Default output device"], ["Default communications device"], ["Speakers (Card) (Default)"],
            ["TV (HDMI) (2 of 2)"], ["Speakers (Card) (Default)"], ["TV (HDMI) (1 of 2)"],
            ["Old Headset (not connected)"], ["Saved device (not connected)"],
        ], "the stored text is what its own entry carries, so showing it edits nothing")
        self.assertEqual(seen["renumbered"], ["Microphone (2- USB Mic) (Default)"], "the same device on another port")
        self.assertEqual(seen["values"],
                         ["Speakers (Card)", ids[1], ids[2], "Headset (BT)", "Microphone (2- USB Mic)"],
                         "a name two devices share cannot say which one is meant")
        self.assertEqual(seen["problems"], [False, False, False, True], "a followed default is never missing")
        self.assertTrue(seen["otherKind"], "an output is no microphone")
        self.assertEqual(seen["defaults"], ["Speakers (Card)", "Headset (BT)"])
        self.assertEqual(seen["kinds"], ["render", "render", "capture", "", ""])

    def test_a_device_that_comes_or_goes_is_announced_once(self) -> None:
        seen = self.run_rules(INVENTORY)
        self.assertIsNone(seen["before"], "a text field until the devices are known")
        self.assertEqual(seen["same"], 0, "the same list again is no news")
        self.assertTrue(seen["missing"])
        self.assertEqual(seen["grown"], 1)
        self.assertEqual(seen["there"], "", "the device is back")
        self.assertEqual(seen["released"], 1, "a released listener hears nothing")
        self.assertEqual(seen["unread"], [None, ""], "a list that could not be read accuses no device")

    def test_every_connected_device_says_what_is_recorded_of_it(self) -> None:
        seen = self.run_rules(LEVELS)
        self.assertEqual(seen["lines"], [
            ["Speakers (Card)", True, ["Default"], 40, "Track 1", False],
            ["TV (HDMI) (1 of 2)", True, [], 0, "Tracks 1 and 3", False],
            ["Headset (BT)", True, ["Calls"], 30, "Not recorded", True],
            ["Microphone (2- USB Mic)", False, [], None, "Not recorded", False],
        ], "an output that plays unheard is pointed out, a microphone nobody opened has no level")
        self.assertTrue(seen["pause"], "a pause in the music does not take the hint away")
        self.assertFalse(seen["over"], "an output that went quiet does")
        self.assertEqual(seen["added"][2], ["Track 4", False])
        self.assertEqual(seen["edits"], [
            {"key": "SystemAudio.2.enabled", "value": "true"}, {"key": "SystemAudio.2.track", "value": "4"},
            {"key": "SystemAudio.2.device", "value": "Headset (BT)"},
        ], "the very device the hint was about")
        self.assertEqual(seen["taken"], [], "a device that is recorded already is not added again")

    def test_the_levels_keep_the_device_list_current(self) -> None:
        seen = self.run_rules(HOTPLUG)
        self.assertEqual(seen["roles"], [1, 1, "TV (HDMI)"], "who takes the calls is known without another read")
        self.assertEqual(seen["again"], 1, "the same answer is no news")
        self.assertEqual(seen["moved"], [2, "TV (HDMI)"], "a new Windows default")
        self.assertEqual(seen["plugged"], [2, 5], "a headset that was plugged in is read once")
        self.assertEqual(seen["ghostly"], 3, "a device the list never names is not asked for with every level")
        self.assertEqual((seen["last"], seen["count"]), (5, 5), "unplugged and plugged in again is news each time")


if __name__ == "__main__":
    unittest.main()
