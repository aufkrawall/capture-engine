"""Small decisions the web UI's pages make on their own, run under node instead of read.

Each rule stands for something a person saw go wrong: a reset offered for a setting that already is at its default, an
estimate that changed every second, a "not recording" warning nobody could find the switch of, and a benchmark page that
showed less of a run than its own report.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SCRIPTS = os.path.join(ROOT, "frontend", "webui", "assets", "js")
FIXTURES = os.path.join(ROOT, "tests", "fixtures", "benchmarks")
NODE = shutil.which("node")

PRELUDE = r"""
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
function load(ce, names) {
    const sandbox = { console: console, setTimeout: setTimeout, clearTimeout: clearTimeout };
    sandbox.window = sandbox;
    sandbox.ce = ce;
    const context = vm.createContext(sandbox);
    names.forEach(function (name) { vm.runInContext(fs.readFileSync(path.join(SCRIPTS, name), 'utf8'), context); });
    return sandbox.ce;
}
function answer(value) { process.stdout.write(JSON.stringify(value)); }
"""

RESET = r"""
const schema = [
    { section: 'Overlay', key: 'enabled', type: 'bool', default: 'false', initial: 'true' },
    { section: 'Overlay', key: 'size', type: 'int', default: '3' },
    { section: 'Overlay', key: 'color', type: 'string', default: 'auto' }
];
// The answers of the three reads the store starts with. Every key is in the file, as a new config.ini has it.
const stored = { 'Overlay.enabled': 'TRUE', 'Overlay.size': '4', 'Overlay.color': 'auto' };
const effective = {};
Object.keys(stored).forEach(function (key) { effective[key] = { value: stored[key], origin: 'global' }; });
const answers = {
    'layout/settings_layout.json': { version: 1, pages: [] },
    'api/v1/settings/schema': { schema: schema },
    'api/v1/settings/snapshot': { revision: 1, values: stored, effective: { global: effective }, profiles: [] }
};
const ce = load({
    api: {
        on: function () { return function () {}; },
        send: async function (method, route) {
            const data = answers[route];
            return data ? { ok: true, status: 200, data: data } : { ok: false, status: 404, data: {} };
        }
    }
}, ['store_documents.js', 'store_import.js', 'store.js']);
(async function () {
    await ce.store.load();
    const before = schema.map(function (entry) { return ce.store.canReset('Overlay.' + entry.key); });
    ce.store.set('Overlay.enabled', 'false');
    const edited = ce.store.canReset('Overlay.enabled');
    ce.store.restore('Overlay.enabled');
    ce.store.restore('Overlay.size');
    answer({
        before: before, edited: edited,
        enabled: ce.store.value('Overlay.enabled'), size: ce.store.value('Overlay.size'),
        after: ce.store.canReset('Overlay.size'), changes: ce.store.dirtyCount()
    });
}());
"""

ESTIMATE = r"""
const ce = load({ dom: {}, format: { DASH: '-' } }, ['home_summary.js']);
const rules = ce.homeSummary;
const room = { seconds: null, basis: '' };
// A recording whose average wanders by a few percent from one reading to the next.
const shown = [100000, 103000, 97000, 106000, 140000, 139000].map(function (next) {
    return rules.steadyTime(room, next, 'measured');
});
answer({
    shown: shown,
    start: rules.expectedKbps({ mode: 'video', elapsedMs: 3000, bytes: 99 }, 50000),
    later: rules.expectedKbps({ mode: 'video', elapsedMs: 20000, bytes: 50000000 }, 50000),
    replay: rules.expectedKbps({ mode: 'replay_buffer', elapsedMs: 20000, bytes: 50000000 }, 50000),
    words: [30, 60, 3 * 3600, 47 * 3600, 3.4 * 86400, 400 * 86400].map(rules.timeLeft)
});
"""

WARNING = r"""
const ce = load({ dom: {} }, ['record_warning.js']);
const rules = ce.recordWarning;
const next = function (on, enabled, mode) {
    const values = rules.cornerValues(on, enabled, mode);
    const state = [values[rules.KEYS.corner] || enabled, values[rules.KEYS.mode] || mode];
    return { state: state, on: rules.cornerOn(state[0], state[1]) };
};
answer({
    shipped: rules.cornerOn('true', '2'),
    off: ['1', '2'].map(function (mode) { return next(false, 'true', mode); }),
    on: ['0', '3'].map(function (mode) { return next(true, 'true', mode); }),
    closed: next(true, 'false', '0'),
    hidden: rules.cornerOn('false', '2')
});
"""

REPORT = r"""
const ce = load({}, ['benchmarks_report.js']);
const rules = ce.benchmarksReport;
const run = rules.parse(fs.readFileSync(path.join(FIXTURES, 'current.html'), 'utf8'));
const metric = function (key) { return rules.metrics.filter(function (item) { return item.key === key; })[0]; };
answer({
    hardware: run.hardware,
    measured: rules.metrics.filter(function (item) {
        return rules.metricSeries(run, item, 'pres').values.length !== 0;
    }).map(function (item) { return item.key; }),
    power: rules.summaryOf(rules.metricSeries(run, metric('gpuPower'), 'pres').values),
    modes: ['pres', 'disp'].map(function (mode) { return rules.metricSeries(run, metric('fps'), mode).values[0]; }),
    unmeasured: rules.metricSeries({ data: { gpuFan: [0, 0] } }, metric('gpuFan'), 'pres').values,
    nothing: rules.summaryOf([null]),
    length: rules.lengthOf(run)
});
"""

# A run recorded from a game's first frame: that frame has no time (older reports wrote it as 0 ms and a million frames
# per second, and 0 as the maximum), and the loading that follows holds one long stall.
UNTIMED = r"""
const ce = load({}, ['benchmarks_report.js']);
const rules = ce.benchmarksReport;
const ms = [0, 500].concat(new Array(20).fill(10));
const run = { data: { times: ms.map(function (value, at) { return at; }), presMs: ms,
    presFps: ms.map(function (value) { return value === 0 ? 999999.9 : 1000 / value; }),
    stats: { pres: { avg: 30, max: 0, min: 2 } } } };
const metric = function (key) { return rules.metrics.filter(function (item) { return item.key === key; })[0]; };
const reach = function (key) { return rules.chartReach([rules.metricSeries(run, metric(key), 'pres')], metric(key)); };
answer({
    first: [rules.seriesFor(run, 'pres').ms[0], rules.seriesFor(run, 'pres').fps[0]],
    max: rules.statsFor(run, 'pres').max,
    ms: reach('ms'),
    fps: reach('fps'),
    sensor: rules.chartReach([{ values: [1, 1, 90] }], metric('gpuPower')),
    empty: rules.chartReach([{ values: [null] }], metric('ms'))
});
"""


class PageRulesTest(unittest.TestCase):
    def run_rules(self, body: str) -> dict:
        if NODE is None:
            self.skipTest("node is not on PATH, so the browser modules cannot be run here")
        constants = "const SCRIPTS = " + json.dumps(SCRIPTS) + ";\nconst FIXTURES = " + json.dumps(FIXTURES) + ";\n"
        result = subprocess.run([NODE, "-e", constants + PRELUDE + body], capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(result.stdout)

    def test_a_reset_is_offered_only_where_it_changes_something(self) -> None:
        seen = self.run_rules(RESET)
        self.assertEqual(seen["before"], [False, True, False], "a stored value that is the default needs no reset")
        self.assertTrue(seen["edited"])
        self.assertEqual(seen["enabled"].lower(), "true", "back to what a new settings file holds")
        self.assertEqual(seen["size"], "3", "a key the template does not differ on goes back to the schema's default")
        self.assertFalse(seen["after"], "nothing is left to reset")

    def test_one_untimed_frame_and_one_stall_leave_a_readable_chart(self) -> None:
        seen = self.run_rules(UNTIMED)
        self.assertEqual(seen["first"], [None, None], "an untimed frame is a gap")
        self.assertEqual(seen["max"], 100, "the fastest frame that was timed")
        self.assertEqual(seen["ms"], {"typical": 40, "highest": 500})
        self.assertEqual(seen["fps"], {"typical": 100, "highest": 100})
        self.assertEqual(seen["sensor"], {"typical": 90, "highest": 90}, "a sensor is always shown whole")
        self.assertEqual(seen["empty"], {"typical": 0, "highest": 0})

    def test_the_room_for_video_does_not_jump(self) -> None:
        seen = self.run_rules(ESTIMATE)
        self.assertEqual(seen["shown"], [100000, 100000, 100000, 100000, 140000, 140000])
        self.assertEqual(seen["start"], {"kbps": 50000, "basis": "configured"}, "too little was written to average")
        self.assertEqual(seen["later"], {"kbps": 20000, "basis": "measured"})
        self.assertEqual(seen["replay"]["basis"], "configured", "the buffer's size says nothing about a rate")
        self.assertEqual(seen["words"], ["less than a minute", "1 minute", "3 hours", "47 hours", "3 days",
                                         "more than 99 days"])

    def test_the_warning_switch_changes_only_the_warning(self) -> None:
        seen = self.run_rules(WARNING)
        self.assertTrue(seen["shipped"], "a new settings file warns, and the switch has to show that")
        self.assertEqual(seen["off"], [{"state": ["true", "0"], "on": False}, {"state": ["true", "3"], "on": False}])
        self.assertEqual(seen["on"], [{"state": ["true", "1"], "on": True}, {"state": ["true", "2"], "on": True}])
        self.assertEqual(seen["closed"], {"state": ["true", "2"], "on": True},
                         "a closed window comes back as a warning")
        self.assertFalse(seen["hidden"], "a window that is off warns of nothing")

    def test_a_run_shows_what_its_report_holds(self) -> None:
        seen = self.run_rules(REPORT)
        self.assertEqual([item["text"] for item in seen["hardware"]], ["Test CPU", "Test GPU"])
        self.assertEqual(len(seen["measured"]), 16, seen["measured"])
        self.assertEqual(seen["power"], {"avg": 181.5, "max": 183, "min": 180})
        self.assertEqual(seen["modes"], [60, 59.5], "the frame columns follow the mode")
        self.assertEqual(seen["unmeasured"], [], "a sensor that reads only zero was never measured")
        self.assertIsNone(seen["nothing"])
        self.assertEqual(seen["length"]["frames"], 4)


if __name__ == "__main__":
    unittest.main()
