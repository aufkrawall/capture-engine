"""What a settings field shows, takes and refuses (`frontend/webui/assets/js/value_formats.js`), run under node.

The report behind it: nobody could tell whether "125" or "125Mbps", "16" or "16-bit" was right, and the runtime answers
a wrong guess with a silent default. Both spellings have to work or be refused with a sentence, never be misread.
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
ASSETS = os.path.join(ROOT, "frontend", "webui", "assets")
NODE = shutil.which("node")

HARNESS = r"""
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const sandbox = {};
sandbox.window = sandbox;
const context = vm.createContext(sandbox);
['value_formats.js', 'store_documents.js', 'pending_changes.js'].forEach(function (name) {
    vm.runInContext(fs.readFileSync(path.join(ASSETS, 'js', name), 'utf8'), context);
});
const ce = sandbox.ce;
const formats = ce.valueFormats;
const layout = JSON.parse(fs.readFileSync(path.join(ASSETS, 'layout', 'settings_layout.json'), 'utf8'));
const widgets = ['segmented', 'toggle', 'select', 'number', 'slider', 'choice', 'text', 'path', 'hotkey', 'list',
    'matrix', 'ladder', 'tracks'];
const rows = ce.storeDocuments.parseLayout(layout, widgets).rows;
const row = function (key) { return rows.get(key.toLowerCase()); };
// The answer to a person's edit; `stored` is the same text as the settings file already holds it.
const edited = function (key, text) { return formats.check(row(key), text, null, true); };
const stored = function (key, text) { return formats.check(row(key), text, null, false); };
"""


class ValueFormatsTest(unittest.TestCase):
    def run_rules(self, expression: str):
        if NODE is None:
            self.skipTest("node is not on PATH, so the browser modules cannot be run here")
        script = ("const ASSETS = " + json.dumps(ASSETS) + ";\n" + HARNESS +
                  "process.stdout.write(JSON.stringify(" + expression + "));")
        result = subprocess.run([NODE, "-e", script], capture_output=True, text=True, timeout=HANG_LIMIT_S)
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(result.stdout)

    def test_every_way_to_type_a_bitrate_means_the_same(self) -> None:
        seen = self.run_rules("""['125', '125Mbps', '125 mbps', '125M', '125000 kbps', '0,125 Gbit/s', '125000000bps',
            '12.5', '12,5 Mbps', '0.1234567', '', '0', 'fast', '-5', '12 parsecs'].map(function (typed) {
                return formats.toStored(row('Video.bitrate'), typed); })""")
        self.assertEqual(seen, ["125Mbps"] * 7 + ["12500kbps", "12500kbps", "123457bps", "", "0", "fast", "-5",
                                                  "12 parsecs"])

    def test_no_ceiling_is_a_maximum_bitrate_but_not_a_bitrate(self) -> None:
        seen = self.run_rules("""[edited('Video.max_bitrate', '0'), edited('Video.max_bitrate', '80Mbps'),
            edited('Video.bitrate', '0'), formats.toField(row('Video.max_bitrate'), '0')]""")
        self.assertEqual(seen, ["", "", "Enter at least 0.1.", "0"], "the encoder reads 0 as no ceiling of its own")

    def test_the_field_shows_the_number_alone(self) -> None:
        seen = self.run_rules("""['125Mbps', '8500kbps', '125000000', '1234567bps', '', '50M'].map(function (text) {
            return formats.toField(row('Video.bitrate'), text); })""")
        self.assertEqual(seen, ["125", "8.5", "125", "1.234567", "", "50M"])

    def test_a_bitrate_the_encoder_misreads_is_named(self) -> None:
        bare, short, good, empty, tiny, word = self.run_rules("""[stored('Video.bitrate', '125'),
            stored('Video.bitrate', '50M'), edited('Video.bitrate', '125Mbps'), edited('Video.bitrate', ''),
            edited('Video.bitrate', '50kbps'), edited('Video.bitrate', 'fast')]""")
        self.assertIn("125 bits per second", bare)
        self.assertEqual(short, "Enter a number of Mbps.")
        self.assertEqual((good, empty), ("", ""))
        self.assertEqual(tiny, "Enter at least 0.1.")
        self.assertEqual(word, "Enter a number of Mbps.")

    def test_a_number_takes_its_own_unit_along(self) -> None:
        seen = self.run_rules("""[['Audio.bitrate', '192 kbps'], ['Audio.bitrate', '192'], ['Video.fps', '60FPS'],
            ['Video.fps', 'fps'], ['Graphics.sharpen_amount', '0,5']].map(function (item) {
                return formats.toStored(row(item[0]), item[1]); })""")
        self.assertEqual(seen, ["192", "192", "60", "fps", "0.5"])

    def test_a_listed_value_is_one_of_the_list(self) -> None:
        seen = self.run_rules("""[stored('Audio.bit_depth', '16'), stored('Audio.bit_depth', ''),
            stored('Audio.bit_depth', 'DEFAULT'), stored('DLSS.dlss_sr_preset', 'k'),
            stored('Audio.sample_rate', '88200')]""")
        self.assertEqual(seen, [""] * 5)
        wrong = self.run_rules("""[stored('Audio.bit_depth', '16-bit'), stored('DLSS.dlss_sr_preset', 'K2'),
            stored('Audio.sample_rate', '48 kHz')]""")
        self.assertTrue(all(wrong), wrong)
        self.assertEqual(self.run_rules("formats.wordsOf(row('Audio.bit_depth'))"), ["default", "16", "24", "32"],
                         "Automatic stays first although a script object lists numbers first")

    def test_a_word_a_codec_has_no_mode_for_is_not_offered(self) -> None:
        # FFmpeg's ALAC encoder rewrites 32 bits per sample to 24 while opening (libavcodec/alacenc.c), so a list that
        # offers it promises something the file never holds. FLAC writes 32, and PCM's 32 is float.
        seen = self.run_rules("""['alac', 'ALAC', 'flac', 'pcm', 'aac', ''].map(function (codec) {
            return formats.omittedWords(row('Audio.bit_depth'), codec); })""")
        self.assertEqual(seen, [["32"], ["32"], [], [], [], []], "the codec is read the way the loader reads it")
        notes = self.run_rules("""[formats.omitNote(row('Audio.bit_depth'), '32', 'alac'),
            formats.omitNote(row('Audio.bit_depth'), '24', 'alac'),
            formats.omitNote(row('Audio.bit_depth'), '32', 'flac'),
            formats.omitNote(row('Audio.bit_depth'), '', 'alac')]""")
        self.assertIn("24-bit", notes[0], "a file that already says 32 is told what is written instead")
        self.assertEqual(notes[1:], ["", "", ""])
        # The withheld word is still one the row knows: a settings file that holds it is read, never flagged as a value
        # nobody understands - a codec-blind rule cannot refuse what another codec accepts.
        self.assertEqual(self.run_rules("""[stored('Audio.bit_depth', '32'), edited('Audio.bit_depth', '32')]"""),
                         ["", ""])

    def test_a_word_the_loader_accepts_is_no_mistake(self) -> None:
        seen = self.run_rules("""[['NVENC.lookahead', 'on'], ['NVENC.lookahead', 'disabled'], ['NVENC.lookahead', '0'],
            ['NVENC.lookahead', '20'], ['DLSS.dlss_fg_target_fps', 'max'], ['Graphics.cpu_prerender_limit', '-1.0'],
            ['DLSS.dlss_sharpening', '0'], ['ReplayBuffer.max_memory_mb', '']].map(function (item) {
                return formats.wordFor(row(item[0]), item[1], { default: 'auto' }, false); })""")
        self.assertEqual(seen, ["auto", "off", "off", None, "max_refresh", "-1", None, "auto"])
        # An edit is literal: a cleared field is no silent "Automatic".
        self.assertEqual(self.run_rules("edited('ReplayBuffer.max_memory_mb', '')"), "Enter a number.")

    def test_a_custom_value_is_checked(self) -> None:
        seen = self.run_rules("""[edited('NVENC.lookahead', '32'), edited('NVENC.lookahead', '1.5'),
            edited('Overlay.cpu_color', 'red'), edited('Overlay.cpu_color', '#12AB34'),
            edited('HardwareSensors.gpu_fan', 'fan 1'), edited('HardwareSensors.gpu_fan', '/gpu-nvidia/0/fan/1'),
            edited('FaceCamera.resolution', '100x100'), edited('FaceCamera.resolution', '1600x900'),
            edited('Overlay.font', ''), edited('Overlay.font', 'Segoe UI')]""")
        self.assertEqual(seen[0], "Enter at most 31.")
        self.assertEqual(seen[1], "Enter a whole number.")
        self.assertEqual([bool(text) for text in seen[2:]], [True, False] * 4)

    def test_addresses_and_encoder_options_follow_their_parsers(self) -> None:
        good = self.run_rules("""[edited('Streaming.server', 'rtmps://live.example.com/app'),
            edited('Streaming.server', ''), edited('Streaming.url', 'rtmp://host/app/key'),
            edited('Streaming.stream_key', 'aaa_aaa-aaa'), edited('Video.custom_options', 'a=1: b = 2:'),
            edited('Video.custom_options', '')]""")
        self.assertEqual(good, [""] * 6)
        bad = self.run_rules("""[edited('Streaming.server', 'https://live.example.com/app'),
            edited('Streaming.url', 'rtmp://host'), edited('Streaming.stream_key', 'a b'),
            edited('Video.custom_options', 'a=1:b'), edited('Video.custom_options', '=1')]""")
        self.assertTrue(all(bad), bad)
        self.assertNotIn("a b", bad[2], "a secret is never repeated")

    def test_the_review_reads_like_the_page(self) -> None:
        seen = self.run_rules("""[['Video.bitrate', '125Mbps'], ['Video.bitrate', ''], ['NVENC.lookahead', 'off'],
            ['NVENC.lookahead', '20'], ['Overlay.cpu_color', 'FF0000'], ['NVENC.lookahead', 'x']].map(function (item) {
                return formats.describe(row(item[0]), item[1]); })""")
        self.assertEqual(seen, ["125 Mbps", "automatic", "Off", "20 frames", "FF0000", "x"])

    def test_every_value_the_layout_offers_can_be_applied(self) -> None:
        refused = self.run_rules("""[].concat.apply([], Array.from(rows.values()).map(function (item) {
            return formats.wordsOf(item).concat(item.start ? [item.start] : []).filter(function (text) {
                return formats.check(item, text, null, true) !== '' ||
                    (text === item.start && formats.wordFor(item, text, null, true) !== null);
            }).map(function (text) { return item.key + '=' + text; });
        }))""")
        self.assertEqual(refused, [])

    def test_an_invalid_edit_is_not_sent(self) -> None:
        sent, problems = self.run_rules("""(function () {
            const requests = [];
            const draft = [{ key: 'Video.bitrate', kind: 'set', text: 'fast', was: '75Mbps' },
                           { key: 'Audio.bit_depth', kind: 'removed', text: null, was: '16-bit' }];
            ce.store = {
                dirtyScopes: function () { return ['global']; }, scope: function () { return 'global'; },
                at: function () { return { diff: function () { return draft; } }; },
                rowFor: row, entry: function () { return null; },
                labelFor: function (key) { return row(key).label; },
                apply: function (spec) { requests.push(spec); return { ok: true }; }
            };
            const problems = ce.pendingChanges.problems();
            ce.pendingChanges.apply();
            const refused = requests.length;
            draft[0].text = '125Mbps';
            ce.pendingChanges.apply();
            return [[refused, requests.length], problems];
        }())""")
        self.assertEqual(sent, [0, 1], "nothing leaves the page until the edit is corrected")
        self.assertEqual(problems, [{"scope": "global", "label": "Bitrate", "message": "Enter a number of Mbps."}])


if __name__ == "__main__":
    unittest.main()
