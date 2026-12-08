"""Asset lint for the web UI (llm-wiki/webui.md, invariant 6 and section 12).

The browser assets are the one part of the web UI that no C++ test can inspect, so the rules that make them
safe are enforced here, on the files themselves, on every gate:

* no ``innerHTML``/``outerHTML``/``insertAdjacentHTML``/``document.write``, no ``eval``/``new Function``, no
  ``javascript:`` URL and no inline event handler - DOM text goes through ``textContent``;
* no reference to a network origin, no CDN, no external font or image;
* the shell has no inline ``<script>`` or ``<style>``, because the page is served with a CSP that forbids them;
* every stylesheet and script the shell references exists, and every asset is referenced (no orphans);
* every asset stays under the 800-line ceiling the C++ tree uses;
* the committed bundle matches the assets, so the executable cannot ship a page that no longer matches its
  sources (``tools/build/pack_webui_assets.py --check``).

The three behaviour harnesses at the end run the plain browser modules the rules are about - the backup documents, the
benchmark report format and the Library page's player - under node over the documents and the capabilities they are
meant to read, including the fixtures in ``tests/fixtures/benchmarks``. The player's harness injects the two capability
questions, so what one browser, one without Media Source and one without the codecs answer are all pinned.
"""

from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
ASSETS = os.path.join(ROOT, "frontend", "webui", "assets")

FORBIDDEN = {
    "innerHTML": "DOM text must go through textContent",
    "outerHTML": "DOM text must go through textContent",
    "insertAdjacentHTML": "DOM text must go through textContent",
    "document.write": "no document.write",
    "eval(": "no eval",
    "new Function": "no new Function",
    "javascript:": "no javascript: URL",
}
INLINE_HANDLER = re.compile(r"<[^>]*\son[a-z]+\s*=", re.IGNORECASE)
# An attribute set through the DOM API must be named by a literal: `setAttribute('on' + 'click', ...)` is the same
# inline handler spelled to slip past a text scan, so a computed name is refused outright.
COMPUTED_ATTRIBUTE = re.compile(r"setAttribute\s*\(\s*[^'\"\s)]", re.IGNORECASE)
EXTERNAL_URL = re.compile(r"""(?:src|href)\s*=\s*["']?(?:https?:)?//""", re.IGNORECASE)
CSS_EXTERNAL = re.compile(r"url\(\s*['\"]?(?:https?:)?//", re.IGNORECASE)
SCRIPT_TAG = re.compile(r"<script\b([^>]*)>", re.IGNORECASE)
STYLE_TAG = re.compile(r"<style\b", re.IGNORECASE)
REFERENCE = re.compile(r"""(?:src|href)\s*=\s*["']([^"']+)["']""", re.IGNORECASE)
# A script may name another asset in a string (js/api.js hands the worker path to `new SharedWorker`).
QUOTED_ASSET = re.compile(r"""['"]([A-Za-z0-9._/-]+\.(?:js|css|svg|png|ico))['"]""")
HTML_COMMENT = re.compile(r"<!--.*?-->", re.DOTALL)
MAX_LINES = 800


def asset_files() -> list[str]:
    collected: list[str] = []
    for current, _dirs, files in os.walk(ASSETS):
        for name in sorted(files):
            collected.append(os.path.join(current, name))
    return sorted(collected)


def parse_bundle(blob: bytes) -> dict:
    """Name -> (content type, bytes), mirroring frontend/webui/webui_asset_bundle.cpp."""
    import struct

    assert blob[:6] == b"CEWA1\n", "the bundle magic is wrong"
    offset = 6
    (count,) = struct.unpack_from("<I", blob, offset)
    offset += 4
    entries: dict = {}
    for _ in range(count):
        fields = []
        for _field in range(4):
            (length,) = struct.unpack_from("<I", blob, offset)
            offset += 4
            fields.append(blob[offset : offset + length])
            offset += length
        name, kind, _etag, data = fields
        entries[name.decode("utf-8")] = (kind.decode("utf-8"), data)
    return entries


def read(path: str) -> str:
    with open(path, encoding="utf-8") as handle:
        return handle.read()


def relative(path: str) -> str:
    return os.path.relpath(path, ASSETS).replace("\\", "/")


NODE = shutil.which("node")

# The rules the export and import modules enforce, run rather than read. They are plain browser scripts, so the harness
# builds the page environment they expect (window, a stump of the API, the schema and the snapshot the runtime would
# answer with), loads them under node and asserts what comes out: a profile's secret never reaches a document, a profile
# is written into its own section, an INI value survives the reader the runtime imports with, a profile scope shows the
# value it inherits, and discarding a preview takes back exactly what the import wrote. readValue mirrors ParseLine and
# LookupIniValueWide in common/config/config_ini_reader.cpp. Skipped when node is not on PATH.
BACKUP_HARNESS = r"""
const fs = require('node:fs');
const vm = require('node:vm');
const path = require('node:path');

const SCHEMA = {
    revision: 5,
    schema: [
        { section: 'Video', key: 'fps', type: 'int', default: '30', flags: ['profile'] },
        { section: 'Video', key: 'encoder', type: 'enum', default: 'h264', values: ['h264', 'av1'],
          flags: ['profile'] },
        { section: 'Video', key: 'crf', type: 'int', default: '18', flags: ['profile'] },
        { section: 'Streaming', key: 'stream_key', type: 'string', default: '', flags: ['profile', 'secret'] },
        { section: 'Profile.*', key: 'process', type: 'string', default: '', flags: ['global_only'] }
    ]
};

const SNAPSHOT = {
    revision: 5,
    values: {
        'Video.fps': '120',
        'Profile.hots.process': 'game.exe',
        'Profile.hots.Video.encoder': 'av1',
        'Profile.hots.Streaming.stream_key': 'sk-live-1234'
    },
    profiles: [{ name: 'hots', selectors: ['game.exe'], launch: '', injection: 'safe',
                 overrides: { 'Video.encoder': 'av1', 'Streaming.stream_key': 'sk-live-1234' } }],
    effective: {
        global: {
            'Video.fps': { value: '120', origin: 'global' },
            'Video.encoder': { value: 'h264', origin: 'default' },
            'Video.crf': { value: '18', origin: 'default' },
            'Streaming.stream_key': { value: '', origin: 'default' }
        },
        hots: {
            'Video.fps': { value: '30', origin: 'default' },
            'Video.encoder': { value: 'av1', origin: 'profile' },
            'Video.crf': { value: '18', origin: 'default' },
            'Streaming.stream_key': { value: 'sk-live-1234', origin: 'profile' }
        }
    }
};

function fail(message) {
    throw new Error(message);
}

function equal(actual, expected, what) {
    if (JSON.stringify(actual) !== JSON.stringify(expected)) {
        fail(what + ': expected ' + JSON.stringify(expected) + ', got ' + JSON.stringify(actual));
    }
}

function ok(value, what) {
    if (!value) fail(what + ': expected a truthy value, got ' + String(value));
}

function page(options) {
    const settings = options || {};
    const answers = {
        layout: { ok: true, data: { pages: [] } },
        schema: settings.schemaFails ? { ok: false, status: 503, message: 'unavailable' } : { ok: true, data: SCHEMA },
        snapshot: { ok: true, data: SNAPSHOT },
        paths: { ok: true, data: { ini: 'C:/captureengine/config.ini' } },
        preview: { ok: true, data: { revision: 5, values: {}, diagnostics: [] } },
        apply: { ok: true, data: { revision: 6 } },
        draft: { ok: true, status: 200, data: { ok: true } }
    };
    const requests = [];
    // Timers are recorded rather than run, so a row decides when the debounced live preview fires.
    const timers = [];
    function answerOf(route) {
        if (route === 'layout/settings_layout.json') return answers.layout;
        if (route === 'api/v1/settings/schema') return answers.schema;
        if (route === 'api/v1/settings/snapshot') return answers.snapshot;
        if (route === 'api/v1/settings/paths') return answers.paths;
        if (route === 'api/v1/settings/import_preview') return answers.preview;
        if (route === 'api/v1/settings/apply') return answers.apply;
        if (route === 'api/v1/settings/draft') return answers.draft;
        return { ok: true, data: {} };
    }
    const sandbox = {
        document: {},
        navigator: {},
        console: console,
        URL: URL,
        window: null,
        setTimeout: function (callback) { timers.push(callback); return timers.length; },
        clearTimeout: function () {}
    };
    sandbox.window = sandbox;
    const context = vm.createContext(sandbox);
    vm.runInContext(fs.readFileSync(path.join(ASSETS, 'js/store.js'), 'utf8'), context, { filename: 'store.js' });
    context.ce.api = {
        send: function (method, route, body) {
            if (route === 'api/v1/settings/apply') requests.push(body);
            return Promise.resolve(answerOf(route));
        }
    };
    vm.runInContext(fs.readFileSync(path.join(ASSETS, 'js/backup_documents.js'), 'utf8'), context,
                    { filename: 'backup_documents.js' });
    // Runs the timers recorded so far and lets the answers they asked for settle.
    async function flush() {
        timers.splice(0).forEach(function (callback) { callback(); });
        for (let turn = 0; turn < 4; turn += 1) await Promise.resolve();
    }
    return { store: context.ce.store, docs: context.ce.backupDocuments, answers: answers, requests: requests,
             flush: flush };
}

// The blank trim and the quote strip of the reader the import route uses, for one value.
const TAB = String.fromCharCode(9);

function trimBlanks(text) {
    let begin = 0;
    let end = text.length;
    while (begin < end && (text[begin] === ' ' || text[begin] === TAB)) begin += 1;
    while (end > begin && (text[end - 1] === ' ' || text[end - 1] === TAB)) end -= 1;
    return text.slice(begin, end);
}

function readValue(text) {
    const trimmed = trimBlanks(text);
    const outer = trimmed.charAt(0);
    if (trimmed.length >= 2 && (outer === '"' || outer === "'") && trimmed.charAt(trimmed.length - 1) === outer) {
        return trimmed.slice(1, -1);
    }
    return trimmed;
}

function iniLine(text, key) {
    const found = text.split(String.fromCharCode(10)).filter(function (line) {
        return line.indexOf(key + '=') === 0;
    });
    return found.length === 1 ? found[0].slice(key.length + 1) : null;
}

const ASSETS = EMPTY;
const NL = String.fromCharCode(10);
const BACKSLASH = String.fromCharCode(92);

async function main() {
    const one = page({});
    await one.store.load();
    equal(one.store.schemaLoaded(), true, 'the schema arrives');
    equal(one.docs.isSecret('Streaming.stream_key'), true, 'a global secret key is secret');
    equal(one.docs.isSecret('Profile.hots.Streaming.stream_key'), true, 'a profile override of a secret key is secret');
    equal(one.docs.isSecret('Profile.hots.process'), false, 'a key of the profile itself is not secret');
    equal(one.docs.isSecret('Video.fps'), false, 'an ordinary key is not secret');

    const quietJson = one.docs.build('json', false, new Date());
    ok(quietJson.text.indexOf('sk-live-1234') < 0, 'JSON without secrets holds no secret value');
    ok(quietJson.text.indexOf('stream_key') < 0, 'JSON without secrets names no secret key');
    const quietIni = one.docs.build('ini', false, new Date());
    ok(quietIni.text.indexOf('sk-live-1234') < 0, 'INI without secrets holds no secret value');

    const loudIni = one.docs.build('ini', true, new Date());
    ok(loudIni.text.indexOf('sk-live-1234') >= 0, 'INI with secrets holds the value');
    ok(loudIni.text.indexOf('[Profile.hots]') >= 0, 'a profile is written into its own section');
    equal(iniLine(loudIni.text, 'fps'), '120', 'a global key stays in its own section');
    equal(iniLine(loudIni.text, 'Video.encoder'), 'av1', 'an override keeps its qualified address');
    equal(iniLine(loudIni.text, 'process'), 'game.exe', 'a key of the profile itself keeps its bare address');

    equal(one.docs.profileSections('[Profile.hots]' + NL + 'Video.encoder=av1'), ['hots'],
          'a profile section names it');
    equal(one.docs.profileSections('[profile.hots]' + NL + 'Video.encoder=av1'), ['hots'],
          'the header is read without case');
    equal(one.docs.profileSections('[Profile]' + NL + 'hots.Video.encoder=av1'), ['hots'],
          'the old header names it in its keys');
    equal(one.docs.profileSections('[Video]' + NL + 'fps=120'), [], 'a global section is not a profile');
    equal(one.docs.profileSections(loudIni.text), ['hots'], 'the guard refuses what this page writes');
    const converted = one.docs.documentText(JSON.stringify({ values: { 'Profile.hots.Video.encoder': 'av1' } }));
    equal(one.docs.profileSections(converted.text), ['hots'],
          'a JSON document with a profile is caught after conversion');

    const values = ['plain', ' padded ', '"D:' + BACKSLASH + 'captures"', "'quoted'", '"', 'a"b', '  "both"  ', '',
                    'tail ' + TAB];
    values.forEach(function (value) {
        const written = one.docs.documentText(JSON.stringify({ values: { 'Video.encoder': value } }));
        const line = iniLine(written.text, 'encoder');
        ok(line !== null, 'the value is written as one line: ' + JSON.stringify(value));
        equal(readValue(line), value, 'the reader returns the value it was given: ' + JSON.stringify(value));
    });

    const scoped = page({});
    await scoped.store.load();
    scoped.store.setScope('hots');
    equal(scoped.store.value('Video.fps'), '120', 'a profile reads the global value it does not name');
    equal(scoped.store.origin('Video.fps'), 'global', 'and says where that value comes from');
    equal(scoped.store.inheritedFrom('Video.fps'), 'global', 'which is the wording the row shows');
    equal(scoped.store.value('Video.encoder'), 'av1', 'an override of its own wins');
    equal(scoped.store.origin('Video.encoder'), 'profile', 'and belongs to the profile');
    equal(scoped.store.value('Video.crf'), '18', 'a key neither scope holds shows the default');
    equal(scoped.store.origin('Video.crf'), 'default', 'and says so');
    scoped.store.setScope('global');
    equal(scoped.store.value('Video.fps'), '120', 'the global scope still reads its own value');
    equal(scoped.store.inherited('Video.fps'), false, 'nothing is inherited in the global scope');

    const blind = page({ schemaFails: true });
    await blind.store.load();
    equal(blind.store.schemaLoaded(), false, 'a schema that did not arrive is not loaded');
    equal(blind.docs.isSecret('Video.fps'), true, 'no value is called non-secret without the schema');
    equal(blind.docs.secretKeys().length, 4, 'every stored key counts as secret until the schema arrives');
    ok(blind.store.loadMessage() !== '', 'the page says why it cannot classify');
    const blindDocument = blind.docs.build('json', false, new Date());
    equal(blindDocument.count, 0, 'a document written without the schema holds nothing');
    ok(blindDocument.text.indexOf('120') < 0, 'and carries no stored value');

    const flow = page({});
    await flow.store.load();
    flow.store.set('Video.encoder', 'h264');
    flow.answers.preview = { ok: true, data: { revision: 5, values: { 'Video.fps': '60' }, diagnostics: [] } };
    flow.answers.apply = { ok: false, status: 422, data: { diagnostics: [
        { severity: 'error', key: 'Video.fps', message: 'The value is out of range.' },
        { severity: 'warning', key: '', message: 'The recording will restart.' },
        { severity: 'warning', key: 'Video.fps', message: 'Frames are capped.' }
    ] } };
    equal((await flow.store.previewImport('[Video]' + NL + 'fps=60')).ok, true, 'the document is previewed');
    const refused = await flow.store.applyImport();
    equal(refused.refused, true, 'the commit is refused');
    equal(refused.count, 1, 'one setting was refused');
    equal(refused.warnings, 2, 'the warnings are counted apart from it');
    equal(flow.store.dirtyCount(), 2, 'the refused value stays in the draft');
    flow.store.discardImport();
    equal(flow.store.dirtyCount(), 1, 'the discard takes back the imported entry only');
    equal(flow.store.value('Video.encoder'), 'h264', 'the edit made before the import survives it');
    equal(flow.store.diff()[0].key, 'Video.encoder', 'and is the only unsaved entry left');

    // The live preview: a draft the route refuses (422) puts its diagnostics on the rows as they are typed, and an
    // accepted one clears them. Revert: only an `ok` answer was indexed, so a refusal never reached a row.
    const live = page({});
    await live.store.load();
    live.answers.draft = { ok: false, status: 422, data: { diagnostics: [
        { severity: 'error', key: 'Video.fps', message: 'The value is out of range.' }
    ] } };
    live.store.set('Video.fps', '9999');
    await live.flush();
    equal(live.store.diagnosticsFor('Video.fps'), ['The value is out of range.'], 'a refused draft names its row');
    live.answers.draft = { ok: true, status: 200, data: { ok: true } };
    live.store.set('Video.fps', '60');
    await live.flush();
    equal(live.store.diagnosticsFor('Video.fps'), [], 'an accepted draft clears what the refusal said');

    const clash = page({});
    await clash.store.load();
    clash.answers.preview = { ok: true, data: { revision: 5, values: { 'Video.fps': '60' }, diagnostics: [] } };
    clash.answers.apply = { ok: false, status: 409, data: { revision: 9 } };
    await clash.store.previewImport('[Video]' + NL + 'fps=60');
    equal((await clash.store.applyImport()).conflict, true, 'a 409 is the question the apply bar asks');
    equal(clash.store.conflict().revision, 9, 'the revision the runtime reported is kept');
    clash.answers.apply = { ok: true, data: { revision: 10 } };
    equal((await clash.store.applyImport()).ok, true, 'the next press applies');
    equal(clash.requests[clash.requests.length - 1].base_revision, 9,
          'over the revision the runtime reported rather than the stale one');

    console.log('all checks passed');
}

main().then(null, function (error) {
    console.log('check failed: ' + (error && error.message ? error.message : String(error)));
    process.exitCode = 1;
});
"""


class BackupDocumentBehaviourTest(unittest.TestCase):
    def test_backup_modules_enforce_their_rules(self) -> None:
        if NODE is None:
            self.skipTest("node is not on PATH, so the browser modules cannot be run here")
        script = BACKUP_HARNESS.replace("const ASSETS = EMPTY;", "const ASSETS = " + json.dumps(ASSETS) + ";")
        result = subprocess.run([NODE, "-e", script], capture_output=True, text=True, timeout=180)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("all checks passed", result.stdout)


# The benchmark report the Benchmarks page reads, run rather than read: js/benchmarks_report.js is a plain browser
# script with no DOM in it, so this harness loads it under node and parses the three documents in
# tests/fixtures/benchmarks - one current report with the meta element, one written before that element existed, and one
# whose statistics are the bare `nan` and `inf` the old writer printed. The third is the case that breaks JSON.parse, so
# the extractor's whole reason to exist is pinned there.
BENCHMARK_HARNESS = r"""
const fs = require('node:fs');
const vm = require('node:vm');
const path = require('node:path');

const ASSETS = EMPTY;
const FIXTURES = EMPTY;

function fail(message) {
    throw new Error(message);
}

function equal(actual, expected, what) {
    if (JSON.stringify(actual) !== JSON.stringify(expected)) {
        fail(what + ': expected ' + JSON.stringify(expected) + ', got ' + JSON.stringify(actual));
    }
}

function ok(value, what) {
    if (!value) fail(what + ': expected a truthy value, got ' + String(value));
}

const FIXTURE_FILES = ['current.html', 'legacy.html', 'nan.html'];

function fixture(name) {
    return fs.readFileSync(path.join(FIXTURES, name), 'utf8');
}

function load() {
    const sandbox = { console: console, window: null };
    sandbox.window = sandbox;
    const context = vm.createContext(sandbox);
    vm.runInContext(fs.readFileSync(path.join(ASSETS, 'js', 'benchmarks_report.js'), 'utf8'), context,
                    { filename: 'benchmarks_report.js' });
    return context.ce.benchmarksReport;
}

function main() {
    const report = load();

    // One current report: the meta element, a null statistic, and the series behind the chart.
    const current = report.parse(fixture('current.html'));
    ok(current.ok, 'the current report parses');
    equal(current.legacy, false, 'the current report carries its meta element');
    equal(current.meta.graphicsApi, 'DX12', 'the API the run was recorded with');
    equal(current.meta.resolution.width, 2560, 'the resolution width');
    equal(current.meta.frameGeneration.factor, 3, 'the frame generation factor');
    equal(current.meta.profile, 'TestGame', 'the profile');
    equal(report.statsFor(current, 'pres').onePct, null, 'a statistic nobody measured is null, not zero');
    equal(report.statsFor(current, 'pres').avg, 60.875, 'the average');
    equal(report.seriesFor(current, 'pres').fps.length, 4, 'the four frames of the run');
    equal(report.metaFields(current).map(function (field) { return field.text; }),
          ['DX12', 'DLSS_FG x3', '2560x1440', '1.2.3', 'TestGame'], 'the header in the order a person reads it');

    // One report written before the meta element: the const DATA literal, with its bare keys.
    const legacy = report.parse(fixture('legacy.html'));
    ok(legacy.ok, 'the old report parses through its literal');
    equal(legacy.legacy, true, 'it carries no meta element');
    equal(report.statsFor(legacy, 'pres').avg, 72, 'the average of the literal');
    equal(report.seriesFor(legacy, 'disp').fps[2], 71.5, 'a series of the literal');
    equal(report.labelOf(legacy, 'OldRun_2026-11-20_18-30-00.html'), 'OldRun', 'the name without its stamp');
    equal(report.recordedOf('OldRun_2026-11-20_18-30-00.html'), '2026-11-20 18:30:00', 'the stamp as a time');

    // The report with a NaN statistic: the tokens JSON has no value for become null, in the statistics and in the
    // series, so neither the extractor nor a page ever meets a bare nan.
    const nanText = fixture('nan.html');
    ok(nanText.indexOf('nan') >= 0, 'the fixture really carries a bare nan');
    const nan = report.parse(nanText);
    ok(nan.ok, 'the report with a NaN statistic parses');
    equal(nan.legacy, true, 'it predates the meta element');
    const nanStats = report.statsFor(nan, 'pres');
    equal(nanStats.avg, null, 'nan is null');
    equal(nanStats.avgMs, null, 'inf is null');
    equal(nanStats.onePct, null, '-inf is null');
    equal(nanStats.zeroOnePct, null, '-nan is null');
    equal(nanStats.max, null, 'and so is a maximum that is infinity');
    equal(report.statsFor(nan, 'disp').avg, 59.5, 'the other mode is still read');
    equal(report.seriesFor(nan, 'pres').fps[1], null, 'a NaN frame is null, not zero');
    equal(report.literalToJson('{ a: 1, banana: 2, information: 3 }'), '{ "a": 1, "banana": 2, "information": 3 }',
          'only a whole nan or inf token becomes null');

    // What is not a report at all is said so, rather than read as an empty one.
    equal(report.parse('<html><body>nothing here</body></html>').ok, false, 'neither block is not a report');
    equal(report.parse('').ok, false, 'nothing is not a report');

    // The exports: the same runs as a CSV row each and as one JSON document.
    const runA = { name: 'a.html', label: 'A', recorded: '2026-12-01 10:00:00', report: current };
    const runB = { name: 'b.html', label: 'B', recorded: '2026-12-02 11:00:00', report: legacy };
    const csv = report.toCsv([runA, runB], 'pres');
    const rows = csv.split('\r\n');
    ok(csv.indexOf('\r\n') > 0, 'CSV rows end in CRLF');
    ok(rows[0].indexOf('Average (fps)') > 0, 'the header names the statistics it carries');
    equal(rows[1].split(',')[0], 'A', 'one row per run');
    ok(rows[1].indexOf('60.875') > 0, 'a measured statistic is the number the report holds');
    ok(rows[1].indexOf(',,') > 0, 'a statistic nobody measured is an empty cell, not a zero');
    ok(rows[2].indexOf('72') > 0, 'the old report exports its own average');
    const exported = JSON.parse(report.toJson([runA, runB], 'pres', '2026-12-03T00:00:00Z'));
    equal(exported.format, 'ce-benchmark-export/1', 'the export names its format');
    equal(exported.runs.length, 2, 'one entry per run');
    equal(exported.runs[1].legacy, true, 'the old report says so');
    equal(exported.runs[0].stats.onePct, null, 'a null statistic stays null in the export');
    equal(exported.runs[0].series.fps.length, 4, 'the series travel with the export');
    equal(report.deltaOf(60, 64).abs, 4, 'the change between two runs');
    equal(report.deltaOf(0, 60), null, 'no percentage of a zero baseline');

    console.log('all checks passed');
}

main();
"""


class BenchmarkReportBehaviourTest(unittest.TestCase):
    def test_the_report_extractor_reads_every_report_shape(self) -> None:
        if NODE is None:
            self.skipTest("node is not on PATH, so the browser modules cannot be run here")
        script = BENCHMARK_HARNESS.replace("const ASSETS = EMPTY;", "const ASSETS = " + json.dumps(ASSETS) + ";")
        script = script.replace("const FIXTURES = EMPTY;",
                                "const FIXTURES = " + json.dumps(os.path.join(ROOT, "tests", "fixtures", "benchmarks"))
                                + ";")
        result = subprocess.run([NODE, "-e", script], capture_output=True, text=True, timeout=180)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("all checks passed", result.stdout)


# What the Library page's player decides, run rather than read: js/player.js is a plain browser script whose decision
# is a pure function of three facts - the container, what `canPlayType` says and what `MediaSource.isTypeSupported`
# says - so the page's three answers (native, fragmented pieces, or "this browser cannot play it") are pinned here
# without a browser. The two capability questions are injected, which is what lets one harness ask what Chrome, what a
# browser without Media Source and what a browser without the codecs answer.
PLAYER_HARNESS = r"""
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

function ok(value, what) {
    if (!value) fail(what + ': expected a truthy value, got ' + String(value));
}

const sandbox = { console: console, URL: URL, setTimeout: function () { return 0; } };
sandbox.window = sandbox;
const context = vm.createContext(sandbox);
vm.runInContext(fs.readFileSync(path.join(ASSETS, 'js/player.js'), 'utf8'), context, { filename: 'player.js' });
const player = context.ce.player;

function caps(options) {
    const settings = options || {};
    return {
        container: settings.container,
        name: settings.name,
        preferSegments: settings.preferSegments === true,
        canPlayType: settings.native === undefined ? null : function () { return settings.native; },
        isTypeSupported: settings.mse === undefined ? null : function () { return settings.mse; }
    };
}

// A browser that plays the container: the native path wins, because it seeks and needs no work in the agent.
equal(player.decide(caps({ container: 'mp4', native: 'probably', mse: true })).mode, 'native', 'a playable container');
equal(player.decide(caps({ container: 'mov', native: 'maybe', mse: true })).mode, 'native', 'a MOV the browser claims');
// A container it cannot demux - Matroska is the runtime's default - with fragmented support: the pieces path.
const fragmented = player.decide(caps({ container: 'matroska', native: '', mse: true }));
equal(fragmented.mode, 'mse', 'a container the browser cannot demux');
ok(fragmented.fragment.indexOf('video/mp4; codecs=') === 0, 'the fragment type a SourceBuffer is opened with');
equal(player.decide(caps({ container: 'matroska', name: 'clip.mkv', native: '', mse: true })).mode, 'mse',
      'the extension names the container when the probe did not');
// Neither: the page offers the file to the person's own player instead of a dead <video>.
const dead = player.decide(caps({ container: 'matroska', native: '', mse: false }));
equal(dead.mode, 'none', 'a container this browser cannot play at all');
equal(dead.fragment, '', 'no fragment type for a browser without one');
equal(player.decide(caps({ container: 'mp4', native: '', mse: false })).mode, 'none', 'an MP4 without its codec');
// A page that needs a chosen audio track asks for the fragmented path, and gets it even where the container is
// playable: only a segment carries the track the lightbox's switcher names.
equal(player.decide(caps({ container: 'mp4', native: 'probably', mse: true, preferSegments: true })).mode, 'mse',
      'a playable container the page asks to walk in pieces');
equal(player.decide(caps({ container: 'matroska', native: '', mse: true, preferSegments: true })).mode, 'mse',
      'a container the browser cannot demux, asked for by a switcher');
// A browser without a fragment type cannot honour the request, and the container is then the whole answer.
equal(player.decide(caps({ container: 'mp4', native: 'probably', mse: false, preferSegments: true })).mode, 'native',
      'no fragment type, so the container still plays as it stands');
equal(player.decide(caps({ container: 'mp4', native: '', mse: false, preferSegments: true })).mode, 'none',
      'no fragment type and no container support');
// A browser without Media Source at all: the container question is the whole answer, and a throw is an answer too.
equal(player.decide(caps({ container: 'mp4', native: 'probably' })).mode, 'native',
      'no Media Source and a playable file');
equal(player.decide({ container: 'mp4', canPlayType: null, isTypeSupported: null }).mode, 'none',
      'no capability at all');
equal(player.decide({}).mode, 'none', 'no options at all');
equal(player.decide({
    container: 'mp4',
    canPlayType: function () { throw new Error('refused'); },
    isTypeSupported: function () { throw new Error('refused'); }
}).mode, 'none', 'a capability question that throws is a no');
// The container word and the extension both reach the MIME type a browser's canPlayType asks about.
equal(player.mimeOf('matroska', ''), 'video/x-matroska', 'the demuxer name');
equal(player.mimeOf('', 'clip.MKV'), 'video/x-matroska', 'the extension, without case');
equal(player.mimeOf('', 'clip.mov'), 'video/quicktime', 'a MOV');
equal(player.mimeOf('mp4', 'clip.mkv'), 'video/mp4', 'the demuxer name wins over the extension');
equal(player.mimeOf('', 'clip.txt'), '', 'a file that is no video');
ok(player.candidateTypes.length >= 3, 'the codecs this build can write are all tested');
player.candidateTypes.forEach(function (type) {
    ok(type.indexOf('video/mp4; codecs=') === 0, 'every candidate is a fragmented-MP4 codec string: ' + type);
});

// The SourceBuffer type comes from the init segment itself. These builders write the few boxes the reader walks, with
// the sample entries' own fixed fields zeroed: a visual entry's are 78 bytes, an audio entry's 28.
function u32(value) { return [(value >>> 24) & 255, (value >>> 16) & 255, (value >>> 8) & 255, value & 255]; }
function box(type, payload) {
    const body = [].concat.apply([], payload || []);
    return u32(body.length + 8).concat(Array.from(type).map(function (c) { return c.charCodeAt(0); }), body);
}
function zeros(count) { return new Array(count).fill(0); }
function track(handler, entry) {
    const hdlr = box('hdlr', [zeros(8), Array.from(handler).map(function (c) { return c.charCodeAt(0); }), zeros(12)]);
    const stsd = box('stsd', [zeros(4), u32(1), entry]);
    return box('trak', [box('mdia', [hdlr, box('minf', [box('stbl', [stsd])])])]);
}
function init(tracks) {
    return Uint8Array.from(box('ftyp', [Array.from('isom').map(function (c) { return c.charCodeAt(0); })])
        .concat(box('moov', tracks)));
}
const avc = box('avc1', [zeros(78), box('avcC', [[1, 0x64, 0x00, 0x33, 0xff]])]);
// esds: ES_Descriptor > DecoderConfigDescriptor (object type 0x40, AAC) > DecoderSpecificInfo 0x11 0x90 (AAC-LC).
const esds = box('esds', [zeros(4), [3, 25, 0, 1, 0, 4, 17, 0x40, 0x15], zeros(11), [5, 2, 0x11, 0x90], [6, 1, 2]]);
const aac = box('mp4a', [zeros(28), esds]);
equal(player.fragmentTypeOf(init([track('vide', avc), track('soun', aac)])),
      'video/mp4; codecs="avc1.640033,mp4a.40.2"', 'an H.264 picture with AAC sound');
// HEVC Main, level 5.1: compatibility flags 0x60000000 reverse to 6, and constraint byte 0x90 is the one written.
const hvcc = [1, 0x01, 0x60, 0, 0, 0, 0x90, 0, 0, 0, 0, 0, 153].concat(zeros(10));
equal(player.fragmentTypeOf(init([track('vide', box('hvc1', [zeros(78), box('hvcC', [hvcc])])),
                                  track('soun', box('Opus', [zeros(28)]))])),
      'video/mp4; codecs="hvc1.1.6.L153.90,opus"', 'an HEVC picture with Opus sound');
// AV1 main profile, level 8 (4.0), main tier, 10 bit.
equal(player.fragmentTypeOf(init([track('vide', box('av01', [zeros(78), box('av1C', [[0x81, 0x08, 0x40, 0]])])),
                                  track('soun', box('fLaC', [zeros(28)]))])),
      'video/mp4; codecs="av01.0.08M.10,flac"', 'an AV1 picture with FLAC sound');
equal(player.fragmentTypeOf(init([track('soun', aac)])), 'audio/mp4; codecs="mp4a.40.2"', 'a recording with no picture');
equal(player.fragmentTypeOf(init([track('vide', box('mp4v', [zeros(78)]))])), '', 'a codec this reader cannot name');
equal(player.fragmentTypeOf(init([track('vide', avc), track('soun', box('.mp3', [zeros(28)]))])), '',
      'a sound track it cannot name is not left out of the type: the buffer would refuse its fragments');
equal(player.fragmentTypeOf(init([track('vide', avc), track('soun', aac), track('text', box('tx3g', [zeros(8)]))])),
      'video/mp4; codecs="avc1.640033,mp4a.40.2"', 'a track that is neither picture nor sound is not the buffer\'s');
equal(player.fragmentTypeOf(new Uint8Array([0, 0, 0, 9, 109, 111])), '', 'bytes that are no init segment');

// The buffer arithmetic: a SourceBuffer reports seconds, the walk counts milliseconds.
function ranges(list) {
    return { length: list.length, start: function (i) { return list[i][0]; }, end: function (i) { return list[i][1]; } };
}
equal(player.bufferedAheadMs(ranges([[0, 40]]), 21), 19000, 'ahead of the playhead, in milliseconds');
equal(player.bufferedAheadMs(ranges([[0, 10], [20, 40]]), 15), 0, 'a playhead in a hole has nothing ahead');
equal(player.bufferedAheadMs(ranges([[0, 10], [20, 40]]), 25), 15000, 'only the range the playhead is in counts');
equal(player.trimWindow(ranges([[0, 40]]), 21, 20000), [0, 1], 'what is given back is in seconds');
equal(player.trimWindow(ranges([[0, 40]]), 15, 20000), null, 'nothing behind the kept window');
equal(player.seekPlan(ranges([[0, 30]]), 12000, 30000), { restart: false, nextMs: 30000 }, 'a seek inside the walk');
equal(player.seekPlan(ranges([[0, 30]]), 95000, 30000), { restart: true, nextMs: 95000 }, 'a seek into a hole');
equal(player.seekPlan(ranges([[0, 30], [90, 100]]), 95000, 30000), { restart: true, nextMs: 100000 },
      'a seek into a range the walk left continues from its end');

console.log('all checks passed');
"""


# The Library page's audio switcher, run rather than read: js/library.js exposes `audioChoices`, a pure function of the
# probe's answer, and this harness pins what it offers - the mix first, one entry per track, and the value the segment
# route takes for each. The DOM wiring around it is the browser step's (tools/tests/webui_library_steps.py); this is the
# list a person reads.
LIBRARY_HARNESS = r"""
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

function ok(value, what) {
    if (!value) fail(what + ': expected a truthy value, got ' + String(value));
}

const sandbox = { console: console, URL: URL, setTimeout: function () { return 0; } };
sandbox.window = sandbox;
// The page module reads these two at load time and nothing else: no DOM, no network, no clock.
sandbox.ce = { dom: {}, format: {} };
const context = vm.createContext(sandbox);
vm.runInContext(fs.readFileSync(path.join(ASSETS, 'js/library.js'), 'utf8'), context, { filename: 'library.js' });
const library = sandbox.ce.library;

// One track: the mix, the track itself and the audio the file already holds, and the track's facts are the ones the probe
// reported.
const single = library.audioChoices([{ index: 0, codec: 'aac', channels: 2, sampleRate: 48000, language: 'und' }]);
equal(single.length, 3, 'one track means the mix, the track and the file own audio');
equal(single[0].value, -2, 'the mix is the first entry, and -2 is what the route takes for it');
equal(single[0].label, 'The mixed track', 'the mix is named in words a person reads');
equal(single[1].value, 0, 'a track is named by its ordinal');
equal(single[1].label, 'Track 1 (aac, 2 channels, 48000 Hz)', 'a track names its own facts');
equal(single[1].detail, 'aac, 2 channels, 48000 Hz', 'the facts of the track, for the row that names a lone one');
equal(single[2].value, -1, 'the file own audio is its own choice, and -1 is what the route takes for it');
equal(single[2].label, "The file's own audio", 'the entry the walk starts on is named too');

// Three tracks, one of them mono with a language tag: the entries keep the file's own order, and the ordinal is the
// value the segment route takes - not the position in this list.
const many = library.audioChoices([
    { index: 0, codec: 'aac', channels: 2, sampleRate: 48000, language: 'und' },
    { index: 1, codec: 'flac', channels: 1, sampleRate: 44100, language: 'eng' },
    { index: 2, codec: 'pcm_s16le', channels: 2, sampleRate: 48000, language: '' }
]);
equal(many.length, 5, 'a mix, one entry per track and the file own audio');
equal(many.map(function (entry) { return entry.value; }), [-2, 0, 1, 2, -1], 'the ordinals the probe reported');
equal(many[2].label, 'Track 2 (flac, 1 channel, 44100 Hz, eng)', 'a mono track and a language tag');
ok(many[3].label.indexOf('pcm_s16le') > 0, 'the codec the file holds is what the entry says: ' + many[3].label);
ok(many[3].label.indexOf('und') < 0, 'an unknown language is not a word a person needs: ' + many[3].label);

// Nothing reported: the switcher's model is the mix alone, which is how the page knows not to draw one - there is no
// file audio to name either, because a file without a track has none.
equal(library.audioChoices([]), [{ value: -2, label: 'The mixed track', detail: '' }], 'a file with no track');
equal(library.audioChoices(null).length, 1, 'an answer that carried no list at all');

// The switcher is drawn only where there is a choice: one track's three entries are one sound.
equal(library.offersTrackChoice(single), false, 'a file with one track names it instead of offering a switch');
equal(library.offersTrackChoice(many), true, 'more than one track is a choice');
equal(library.offersTrackChoice(library.audioChoices([])), false, 'a file with no track');

console.log('all checks passed');
"""


class LibraryPlayerBehaviourTest(unittest.TestCase):
    def test_the_player_decides_what_this_browser_can_play(self) -> None:
        if NODE is None:
            self.skipTest("node is not on PATH, so the browser modules cannot be run here")
        script = PLAYER_HARNESS.replace("const ASSETS = EMPTY;", "const ASSETS = " + json.dumps(ASSETS) + ";")
        result = subprocess.run([NODE, "-e", script], capture_output=True, text=True, timeout=180)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("all checks passed", result.stdout)

    def test_the_switcher_offers_the_mix_and_one_entry_per_track(self) -> None:
        if NODE is None:
            self.skipTest("node is not on PATH, so the browser modules cannot be run here")
        script = LIBRARY_HARNESS.replace("const ASSETS = EMPTY;", "const ASSETS = " + json.dumps(ASSETS) + ";")
        result = subprocess.run([NODE, "-e", script], capture_output=True, text=True, timeout=180)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("all checks passed", result.stdout)


class WebUiAssetTest(unittest.TestCase):
    def setUp(self) -> None:
        self.files = asset_files()

    def test_assets_exist(self) -> None:
        self.assertTrue(os.path.isdir(ASSETS), f"{ASSETS} is missing")
        self.assertTrue(self.files, "the web UI has no assets")
        self.assertIn("index.html", [relative(path) for path in self.files])

    def test_no_forbidden_dom_apis(self) -> None:
        for path in self.files:
            if not path.endswith((".js", ".html")):
                continue
            text = read(path)
            for token, reason in FORBIDDEN.items():
                self.assertNotIn(token, text, f"{relative(path)}: {reason} ({token})")

    def test_no_inline_event_handlers(self) -> None:
        for path in self.files:
            if not path.endswith(".html"):
                continue
            self.assertIsNone(INLINE_HANDLER.search(read(path)), f"{relative(path)}: inline event handler")

    def test_attributes_are_set_from_literals(self) -> None:
        for path in self.files:
            if not path.endswith(".js"):
                continue
            text = read(path)
            if COMPUTED_ATTRIBUTE.search(text):
                # A computed name is allowed only where the file refuses an on* name at run time.
                self.assertIn("ON_ATTRIBUTE", text,
                              f"{relative(path)}: setAttribute with a computed name needs an on* name guard")

    def test_every_reference_resolves_inside_the_bundle(self) -> None:
        # The bundle only carries content-hashed names, so a reference the packer missed (a script naming the
        # worker in a string, say) would 404 in the browser while every other test stayed green.
        sys.path.insert(0, os.path.join(ROOT, "tools", "build"))
        try:
            import pack_webui_assets
        finally:
            sys.path.pop(0)
        blob, _manifest = pack_webui_assets.build_bundle(ROOT)
        entries = parse_bundle(blob)
        names = set(entries)
        for name, (_kind, data) in entries.items():
            if not name.endswith((".js", ".html")):
                continue
            text = data.decode("utf-8", errors="replace")
            for reference in QUOTED_ASSET.findall(text) + REFERENCE.findall(text):
                if reference.startswith(("#", "data:", "blob:", "/")) or "://" in reference:
                    continue  # a fragment or an inline resource, not a bundle entry
                self.assertIn(reference, names, f"{name} references {reference}, which the bundle does not carry")

    def test_no_external_origins(self) -> None:
        for path in self.files:
            if not path.endswith((".js", ".html", ".css")):
                continue
            text = read(path)
            self.assertIsNone(EXTERNAL_URL.search(text), f"{relative(path)}: external URL")
            self.assertIsNone(CSS_EXTERNAL.search(text), f"{relative(path)}: external url() in CSS")

    def test_shell_has_no_inline_script_or_style(self) -> None:
        # Comments explain the rule and must not trip it, so they are stripped before scanning.
        index = HTML_COMMENT.sub("", read(os.path.join(ASSETS, "index.html")))
        self.assertIsNone(STYLE_TAG.search(index), "index.html: inline <style> violates the CSP")
        for attributes in SCRIPT_TAG.findall(index):
            self.assertIn("src=", attributes, "index.html: inline <script> violates the CSP")

    def test_every_reference_exists(self) -> None:
        index = read(os.path.join(ASSETS, "index.html"))
        for reference in REFERENCE.findall(index):
            if reference.startswith(("#", "data:", "blob:")):
                continue
            target = os.path.normpath(os.path.join(ASSETS, reference))
            self.assertTrue(os.path.isfile(target), f"index.html references {reference}, which does not exist")

    def test_no_orphan_assets(self) -> None:
        referenced = set()
        for path in self.files:
            if not path.endswith((".html", ".css", ".js")):
                continue
            text = read(path)
            for reference in REFERENCE.findall(text) + QUOTED_ASSET.findall(text):
                referenced.add(os.path.basename(reference))
                referenced.add(reference.replace("\\", "/"))
        for path in self.files:
            name = relative(path)
            if name == "index.html" or name.endswith("README.md"):
                continue
            self.assertTrue(name in referenced or os.path.basename(name) in referenced,
                            f"{name} is not referenced by the shell")

    def test_assets_stay_under_the_line_ceiling(self) -> None:
        for path in self.files:
            if not path.endswith((".js", ".css", ".html")):
                continue
            lines = read(path).count("\n") + 1
            self.assertLessEqual(lines, MAX_LINES, f"{relative(path)} has {lines} lines (ceiling {MAX_LINES})")

    def test_committed_bundle_is_current(self) -> None:
        sys.path.insert(0, os.path.join(ROOT, "tools", "build"))
        try:
            import pack_webui_assets
        finally:
            sys.path.pop(0)
        blob, _manifest = pack_webui_assets.build_bundle(ROOT)
        committed = pack_webui_assets.read_committed(ROOT)
        self.assertEqual(len(committed), len(blob),
                         "the committed bundle is stale; run python tools/build/pack_webui_assets.py --write")
        self.assertEqual(committed, blob, "the committed bundle is stale; run tools/build/pack_webui_assets.py --write")


if __name__ == "__main__":
    unittest.main()
