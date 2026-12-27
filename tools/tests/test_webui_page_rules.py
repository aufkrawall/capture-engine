"""Small decisions the web UI's pages make on their own, run under node instead of read.

Each rule stands for something a person saw go wrong: a reset offered for a setting that already is at its default, an
estimate that changed every second, and a benchmark page that showed less of a run than its own report.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import unittest

try:
    from tools.tests.hang_limit import HANG_LIMIT_S
except ImportError:
    from hang_limit import HANG_LIMIT_S  # type: ignore[no-redef]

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
const ce = load({ dom: {}, format: { DASH: '-' } }, ['value_formats.js', 'home_summary.js']);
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
    warnings: [
        rules.audioWarnings({ state: 'live', audioWarnings: ['microphone_silent', 'output_missing', 'later'] }),
        rules.audioWarnings({ state: 'live', audioWarnings: [] }),
        rules.audioWarnings({ state: 'idle', audioWarnings: ['output_missing'] }),
        rules.audioWarnings({ state: 'live' })
    ].map(function (list) { return list.map(function (text) { return text.split(' ').slice(0, 4).join(' '); }); }),
    words: [30, 60, 3 * 3600, 47 * 3600, 3.4 * 86400, 400 * 86400].map(rules.timeLeft)
});
"""

# Scaling quality and sharpness change nothing while scaling is off or the recording keeps its native size.
# The gates are the shipped layout's; the schema's own are stated here as common/config/config_schema_capture.cpp does.
SCALING = r"""
const layout = JSON.parse(fs.readFileSync(path.join(SCRIPTS, '..', 'layout', 'settings_layout.json'), 'utf8'));
const wanted = { key: 'VideoScaling.enabled', values: ['true'] };
const schema = {
    'VideoScaling.enabled': { type: 'bool', default: 'false' },
    'VideoScaling.output_resolution': { type: 'string', default: 'native', depends_on: wanted },
    'VideoScaling.quality': { type: 'enum', default: 'normal', depends_on: wanted },
    'VideoScaling.sharpness': { type: 'int', default: '100', depends_on: wanted },
    'Video.rate_control': { type: 'enum', default: 'VBR' },
    'NVENC.qp': { type: 'int', default: '20', depends_on: { key: 'Video.rate_control', values: ['CQ', 'CQP'] } }
};
const ce = load({}, ['store_documents.js']);
const placed = ce.storeDocuments.parseLayout(layout, ['toggle', 'select', 'segmented', 'number']).rows;
let values = {};
ce.store = {
    scope: function () { return 'global'; },
    entry: function (key) { return schema[key] || null; },
    rowFor: function (key) { return placed.get(key.toLowerCase()) || null; },
    value: function (key) { return values[key] === undefined ? schema[key].default : values[key]; }
};
vm.runInContext(fs.readFileSync(path.join(SCRIPTS, 'row_binding.js'), 'utf8'),
    vm.createContext({ window: { ce: ce } }));
function waits(enabled, size) {
    values = { 'VideoScaling.enabled': enabled, 'VideoScaling.output_resolution': size };
    return ['output_resolution', 'quality', 'sharpness'].map(function (key) {
        return ce.rowBinding.waitsFor('VideoScaling.' + key).replace('VideoScaling.', '');
    });
}
function quantizer(mode) {
    values = { 'Video.rate_control': mode };
    return ce.rowBinding.applies('NVENC.qp');
}
answer({
    off: waits('false', '1080p'), native: waits('true', 'native'), spelled: waits('true', ' Native '),
    blank: waits('true', ''), preset: waits('true', '1080p'), own: waits('on', '1600x900'),
    quantizer: [quantizer('cq'), quantizer('CQP'), quantizer('VBR'), quantizer('')]
});
"""

# What a setting costs the GPU stands under its row while the setting is on, whichever spelling the file uses.
LOAD_NOTES = r"""
const layout = JSON.parse(fs.readFileSync(path.join(SCRIPTS, '..', 'layout', 'settings_layout.json'), 'utf8'));
const schema = {
    'Video.b_frames': { type: 'int', default: '0' },
    'Video.rate_control': { type: 'enum', default: 'VBR' },
    'Video.max_bitrate': { type: 'string', default: '150Mbps' },
    'NVENC.lookahead': { type: 'string', default: 'off' },
    'NVENC.multipass': { type: 'string', default: 'disabled' },
    'NVENC.temporal_aq': { type: 'bool', default: 'false' },
    'NVENC.spatial_aq': { type: 'bool', default: 'false' },
    'AMF.temporal_aq': { type: 'bool', default: 'false' }
};
const ce = load({}, ['store_documents.js', 'value_formats.js']);
const widgets = ['toggle', 'select', 'segmented', 'number', 'choice'];
const placed = ce.storeDocuments.parseLayout(layout, widgets).rows;
let values = {};
const none = function () { return false; };
ce.store = {
    scope: function () { return 'global'; },
    entry: function (key) { return schema[key] || null; },
    rowFor: function (key) { return placed.get(key.toLowerCase()) || null; },
    value: function (key) {
        return values[key] === undefined ? (schema[key] || { default: '' }).default : values[key];
    },
    origin: function () { return 'global'; }, diagnosticsFor: function () { return []; },
    inherited: none, overridden: none, canReset: none, inheritedFrom: function () { return ''; }
};
vm.runInContext(fs.readFileSync(path.join(SCRIPTS, 'row_binding.js'), 'utf8'),
    vm.createContext({ window: { ce: ce } }));
function noted(key, texts) {
    return texts.map(function (text) {
        values = {};
        values[key] = text;
        return ce.rowBinding.stateOf(placed.get(key.toLowerCase())).loadNote !== '';
    });
}
function maximum(mode) {
    values = { 'Video.rate_control': mode };
    return ce.rowBinding.applies('Video.max_bitrate');
}
function notedWithDefault(key, fallback, value) {
    const previous = schema[key];
    schema[key] = { type: previous.type, default: fallback };
    try {
        values = {};
        values[key] = value;
        return ce.rowBinding.stateOf(placed.get(key.toLowerCase())).loadNote !== '';
    } finally {
        schema[key] = previous;
    }
}
answer({
    frames: noted('Video.b_frames', ['0', '', ' 0 ', '2']),
    lookahead: noted('NVENC.lookahead', ['off', 'Off', '', 'auto', '20']),
    multipass: noted('NVENC.multipass', ['disabled', 'auto', 'qres']),
    temporal: noted('AMF.temporal_aq', ['false', 'no', '', 'true', 'on']),
    own: noted('NVENC.temporal_aq', ['false', 'true']),
    spatial: noted('NVENC.spatial_aq', ['false', 'true']),
    primitives: [notedWithDefault('Video.b_frames', '2', 0), notedWithDefault('AMF.temporal_aq', 'true', false)],
    unknown: noted('AMF.lookahead', ['']),
    plain: noted('Video.max_bitrate', ['200Mbps']),
    maximum: ['VBR', '', 'CQ', 'QVBR', 'cbr', 'CQP', 'constqp'].map(maximum)
});
"""

# The rate controls the page offers follow the encoder, and so do the rows that wait for one. The lists are the shipped
# layout's, which tests/test_webui_encoder_limits.cpp holds against the media engine.
ENCODER_WORDS = r"""
const layout = JSON.parse(fs.readFileSync(path.join(SCRIPTS, '..', 'layout', 'settings_layout.json'), 'utf8'));
const ce = load({}, ['store_documents.js', 'value_formats.js', 'encoder_rows.js']);
const placed = ce.storeDocuments.parseLayout(layout, ['toggle', 'select', 'segmented', 'number', 'choice']).rows;
const row = placed.get('video.rate_control');
const defaults = { 'Video.rate_control': 'VBR', 'Video.bit_depth': 'auto', 'Video.color_space': 'auto' };
let values = {};
let listed = [];
const none = function () { return false; };
ce.devices = { encoders: function () { return listed; } };
ce.store = {
    scope: function () { return 'global'; },
    entry: function (key) { return defaults[key] ? { type: 'enum', default: defaults[key] } : null; },
    rowFor: function (key) { return placed.get(key.toLowerCase()) || null; },
    value: function (key) { return values[key] || ''; },
    origin: function () { return 'global'; }, diagnosticsFor: function () { return []; },
    inherited: none, overridden: none, canReset: none, inheritedFrom: function () { return ''; }
};
vm.runInContext(fs.readFileSync(path.join(SCRIPTS, 'row_binding.js'), 'utf8'),
    vm.createContext({ window: { ce: ce } }));
function machine(ids) { return ids.map(function (id) { return { id: id, available: true }; }); }
function look(encoder, ids, mode) {
    values = { 'Video.encoder': encoder, 'Video.rate_control': mode || 'VBR' };
    listed = machine(ids);
    const state = ce.rowBinding.stateOf(row);
    return {
        offered: Object.keys(row.value_labels)
            .filter(function (word) { return state.omit.indexOf(word) < 0; }).join(' '),
        note: state.diagnostics.join(' '),
        shown: ce.rowBinding.applies('Video.rate_control'),
        maximum: ce.rowBinding.applies('Video.max_bitrate')
    };
}
// What the bit depth and color space rows offer, what they refuse of the stored value and what they advise.
function format(encoder, ids, mode, depth, color) {
    values = { 'Video.encoder': encoder, 'Video.rate_control': mode,
        'Video.bit_depth': depth, 'Video.color_space': color };
    listed = machine(ids);
    return ['video.bit_depth', 'video.color_space'].map(function (key) {
        const placedRow = placed.get(key);
        const state = ce.rowBinding.stateOf(placedRow);
        return [Object.keys(placedRow.value_labels)
            .filter(function (word) { return state.omit.indexOf(word) < 0; }).sort().join(' '),
            state.diagnostics.length !== 0, state.loadNote !== ''];
    });
}
answer({
    formats: {
        nvenc: format('hevc_nvenc', [], 'CQ', '10', 'bt2020'), h264: format('h264_nvenc', [], 'VBR', '10', 'bt2020'),
        quickSync: format('h264_qsv', [], 'VBR', '10', 'bt709'), windows: format('av1_mf', [], 'VBR', '', ''),
        safe: format('hevc_mf', [], 'VBR', '8', 'bt709'),
        amd: format('hevc_amf', [], 'VBR', 'auto', 'auto'), amdQuality: format('hevc_amf', [], 'cq', '10', 'auto'),
        automatic: format('auto', ['h264_nvenc', 'hevc_nvenc', 'h264_mf'], 'VBR', 'auto', 'auto'),
        onlyH264: format('auto', ['h264_amf', 'hevc_mf'], 'VBR', 'auto', 'auto'),
        codec: format('h264_auto', ['h264_amf', 'hevc_amf'], 'VBR', 'auto', 'auto'),
        noList: format('auto', [], 'CQ', 'auto', 'auto')
    },
    nvenc: look('hevc_nvenc', []), amf: look('av1_amf', ['av1_nvenc']), qsv: look('h264_qsv', []),
    windows: look('h264_mf', ['av1_nvenc'], 'CBR'), constant: look('hevc_nvenc', [], 'CBR'),
    automatic: look('auto', ['av1_nvenc', 'h264_mf']), laptop: look('auto', ['av1_nvenc', 'hevc_qsv'], 'icq'),
    windowsOnly: look('auto', ['h264_mf'], 'ICQ'), unknown: look('auto', [], 'ICQ'),
    stored: look('hevc_nvenc', [], 'ICQ'), alias: look('hevc_nvenc', [], 'constqp')
});
"""

ROWS_INPUT = r"""
const rows = load({}, ['value_formats.js']).valueFormats;
const fine = { min: 0, max: 1, step: '0.1' };
const cent = { min: 0, max: 10, step: '0.01' };
const whole = { min: -1, max: 6, step: '1' };
answer({
    normalized: [rows.normalizeDecimal('0,5'), rows.normalizeDecimal('1,25'), rows.normalizeDecimal('0.75')],
    resolved: [
        rows.resolveStep({ step: '0.1' }, { type: 'float_text', min: '0', max: '32' }),
        rows.resolveStep({}, { type: 'float_text', min: '0', max: '1' }),
        rows.resolveStep({}, { type: 'float_text', min: '-1', max: '6' }),
        rows.resolveStep({}, { type: 'int', min: '0', max: '1' })
    ],
    stepped: [
        rows.stepValue('0.1', 2, fine),
        rows.stepValue('0.25', 1, fine),
        rows.stepValue('0,95', 1, fine),
        rows.stepValue('0.05', -1, fine),
        rows.stepValue('', 1, fine),
        rows.stepValue('-0.1', 1, { min: -1, max: 1, step: '0.1' }),
        rows.stepValue('0', -1, whole),
        rows.stepValue('0.05', 1, cent),
        rows.stepValue('default', 1, cent),
        rows.stepValue('default', -1, { min: -16, max: 15.99, step: '0.1' })
    ],
    validated: [
        rows.check({ widget: 'number' }, '0.25', { type: 'float_text', min: '0', max: '1' }),
        rows.check({ widget: 'number' }, '   ', { type: 'float_text', min: '0', max: '1' }, true),
        rows.check({ widget: 'number' }, '1.2', { type: 'float_text', min: '0', max: '1' })
    ],
    sentinels: ['default', ' DEFAULT ', 'auto', 'Off', '0.5', 'custom', ''].map(rows.isSentinelValue),
    colors: ['ff00aa', '#12AB34', ' 00ff00 ', 'auto', '123', 'zzzzzz', ''].map(rows.hexColor)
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
        result = subprocess.run([NODE, "-e", constants + PRELUDE + body], capture_output=True, text=True,
                                timeout=HANG_LIMIT_S)
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(result.stdout)

    def test_a_reset_is_offered_only_where_it_changes_something(self) -> None:
        seen = self.run_rules(RESET)
        self.assertEqual(seen["before"], [False, True, False], "a stored value that is the default needs no reset")
        self.assertTrue(seen["edited"])
        self.assertEqual(seen["enabled"].lower(), "true", "back to what a new settings file holds")
        self.assertEqual(seen["size"], "3", "a key the template does not differ on goes back to the schema's default")
        self.assertFalse(seen["after"], "nothing is left to reset")

    def test_an_option_says_what_it_costs_only_while_it_is_on(self) -> None:
        seen = self.run_rules(LOAD_NOTES)
        self.assertEqual(seen["frames"], [False, False, False, True])
        self.assertEqual(seen["lookahead"], [False, False, False, True, True])
        self.assertEqual(seen["multipass"], [False, False, True], "automatic is a single pass")
        self.assertEqual(seen["temporal"], [False, False, False, True, True])
        self.assertEqual(seen["spatial"], [False, False], "CE computes it; it costs no frames")
        self.assertEqual(seen["own"], [False, False], "the same for NVENC's temporal part")
        self.assertEqual(seen["primitives"], [False, False], "0 and false must not fall back to a non-off default")
        self.assertEqual(seen["plain"], [False])
        self.assertEqual(seen["unknown"], [False], "a value nobody knows is no reason to warn")
        self.assertEqual(seen["maximum"], [True, True, True, True, False, False, False], "what ignores it hides it")

    def test_scaling_rows_that_change_nothing_are_not_offered(self) -> None:
        seen = self.run_rules(SCALING)
        self.assertEqual(seen["off"], ["enabled"] * 3, "nothing is scaled, so nothing about it can be set")
        for size in ("native", "spelled", "blank"):
            self.assertEqual(seen[size], ["", "output_resolution", "output_resolution"], size)
        self.assertEqual(seen["preset"], ["", "", ""])
        self.assertEqual(seen["own"], ["", "", ""], "the file's own spelling of on, and a size of its own")
        self.assertEqual(seen["quantizer"], [True, True, False, False], "a list of values shows its row as before")

    def test_the_rate_controls_follow_the_encoder(self) -> None:
        seen = self.run_rules(ENCODER_WORDS)
        seen.pop("formats")
        common = "VBR CBR CQ CQP"
        offered = {name: look["offered"] for name, look in seen.items()}
        self.assertEqual(offered["nvenc"], common)
        self.assertEqual(offered["amf"], common + " QVBR HQVBR HQCBR VBR_LATENCY", "the named encoder decides")
        self.assertEqual(offered["qsv"], common + " QVBR ICQ")
        self.assertEqual(offered["automatic"], common, "Windows' encoder is not picked beside NVIDIA's")
        self.assertEqual(offered["laptop"], common, "either GPU may encode, so only what both have is offered")
        self.assertEqual(offered["unknown"], common + " QVBR HQVBR HQCBR VBR_LATENCY ICQ", "an unknown hides nothing")
        self.assertEqual([name for name, look in seen.items() if not look["shown"]], ["windows", "windowsOnly"],
                         "WMF has a rate control row of its own")
        self.assertTrue(seen["windows"]["maximum"], "WMF takes the maximum whatever the unread setting says")
        self.assertFalse(seen["constant"]["maximum"])
        self.assertEqual({name: look["note"] for name, look in seen.items() if look["note"] != ""}, {
            "stored": "NVENC cannot use ICQ, so recordings will not start. Choose another one.",
            "laptop": "NVENC cannot use ICQ, so Automatic will not pick it. Choose another one."
        }, "a stored mode the encoder lacks is explained; another spelling of one it has is fine")

    def test_bit_depth_and_hdr_follow_the_encoder(self) -> None:
        depths, colors = "10 8 auto", "auto bt2020 bt709"
        no_ten, no_hdr = "8 auto", "auto bt709"
        # Each row: what is offered, whether the stored value is refused, whether something is advised about it.
        self.assertEqual(self.run_rules(ENCODER_WORDS)["formats"], {
            "nvenc": [[depths, False, False], [colors, False, False]],
            "h264": [[depths, False, False], [no_hdr, True, False]],
            "quickSync": [[no_ten, True, False], [no_hdr, False, False]],
            "windows": [[no_ten, False, False], [no_hdr, False, True]],
            "safe": [[no_ten, False, False], [no_hdr, False, False]],
            "amd": [[depths, False, False], [colors, False, False]],
            "amdQuality": [[no_ten, True, False], [no_hdr, False, True]],
            "automatic": [[depths, False, False], [colors, False, False]],
            "onlyH264": [[no_ten, False, False], [no_hdr, False, True]],
            "codec": [[no_ten, False, False], [no_hdr, False, True]],
            "noList": [[depths, False, False], [colors, False, False]]
        })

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
        self.assertEqual(seen["warnings"], [["A recorded audio output", "The microphone has not"], [], [], []],
                         "only what is known to be wrong, and only while it records")
        self.assertEqual(seen["words"], ["less than a minute", "1 minute", "3 hours", "47 hours", "3 days",
                                         "more than 99 days"])

    def test_number_stepper_uses_dot_decimals_and_sentinels_are_detected(self) -> None:
        seen = self.run_rules(ROWS_INPUT)
        self.assertEqual(seen["normalized"], ["0.5", "1.25", "0.75"])
        self.assertEqual(seen["resolved"], ["0.1", "0.1", "1", "1"])
        self.assertEqual(seen["stepped"], ["0.3", "0.35", "1", "0", "0.1", "0", "-1", "0.06", "0.01", "-0.1"])
        self.assertEqual(seen["validated"], ["", "Enter a number.", "Enter at most 1."])
        self.assertEqual(seen["sentinels"], [True, True, True, True, False, False, False])
        self.assertEqual(seen["colors"], ["#ff00aa", "#12AB34", "#00ff00", "", "", "", ""])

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
