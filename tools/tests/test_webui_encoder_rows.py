"""Which encoder cards the Recording page shows (`frontend/webui/assets/js/encoder_rows.js`), run under node.

The rule decides what a person may edit, so it is executed rather than read: a named encoder leaves its own vendor's
rows, an automatic one leaves every vendor this machine has an encoder of, the Windows rows stay for a machine without
one, and a list that never arrived hides nothing.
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
MODULE = os.path.join(ROOT, "frontend", "webui", "assets", "js", "encoder_rows.js")
NODE = shutil.which("node")

HARNESS = r"""
const fs = require('node:fs');
const vm = require('node:vm');
const sandbox = {};
sandbox.window = sandbox;
vm.runInContext(fs.readFileSync(MODULE, 'utf8'), vm.createContext(sandbox));
const rules = sandbox.ce.encoderRows;
const rows = ['NVENC.preset', 'AMF.preset', 'QuickSync.preset', 'MediaFoundation.quality', 'Video.fps'];
const shown = function (encoder, list) {
    return rows.filter(function (key) { return rules.applies(key, encoder, list); }).map(function (key) {
        return key.slice(0, key.indexOf('.'));
    });
};
const nvidia = [{ id: 'av1_nvenc', available: true }, { id: 'hevc_amf', available: false },
                { id: 'h264_qsv', available: false }, { id: 'h264_mf', available: true }];
const dualAv1 = [{ id: 'av1_nvenc', available: true }, { id: 'av1_amf', available: true },
                 { id: 'h264_mf', available: true }];
const laptop = nvidia.concat([{ id: 'hevc_qsv', available: true }]);
const windowsOnly = [{ id: 'h264_mf', available: true }, { id: 'h264_nvenc', available: false }];
const rtx30WithAv1Mf = [{ id: 'hevc_nvenc', available: true }, { id: 'h264_nvenc', available: true },
                        { id: 'av1_mf', available: true }];
const allValues = ['auto', 'av1_auto', 'hevc_auto', 'h264_auto', 'av1_nvenc', 'hevc_amf', 'h264_qsv', 'h264_mf'];
const labels = {
    auto: 'Automatic', av1_auto: 'AV1 (Auto)', hevc_auto: 'HEVC (Auto)', h264_auto: 'H.264 (Auto)',
    av1_nvenc: 'AV1 (NVENC)', hevc_amf: 'HEVC (AMF)', h264_qsv: 'H.264 (QuickSync)', h264_mf: 'H.264 (WMF)'
};
process.stdout.write(JSON.stringify({
    named: shown('hevc_amf', nvidia),
    upper: shown(' AV1_NVENC ', []),
    windows: shown('h264_mf', nvidia),
    automatic: shown('auto', nvidia),
    codecOnly: shown('hevc_auto', nvidia),
    laptop: shown('auto', laptop),
    windowsOnly: shown('auto', windowsOnly),
    unknown: shown('auto', []),
    broken: shown('auto', null),
    codecs: [nvidia, laptop, windowsOnly, [], null,
             [{ id: 'av1_nvenc', available: true }, { id: 'hevc_qsv', available: true }]].map(rules.automaticCodec),
    summaries: [
        rules.automaticSummary(nvidia, 'auto'),
        rules.automaticSummary(dualAv1, 'auto'),
        rules.automaticSummary(laptop, 'auto'),
        rules.automaticSummary(windowsOnly, 'auto'),
        rules.automaticSummary([], 'auto'),
        rules.automaticSummary(null, 'auto'),
        rules.automaticSummary(nvidia, 'av1_auto'),
        rules.automaticSummary(dualAv1, 'av1_auto'),
        rules.automaticSummary(rtx30WithAv1Mf, 'av1_auto'),
        rules.automaticSummary(rtx30WithAv1Mf, 'hevc_auto')
    ],
    formatted: [
        rules.formatLabel('auto', 'Automatic', nvidia),
        rules.formatLabel('hevc_auto', 'HEVC (Auto)', rtx30WithAv1Mf),
        rules.formatLabel('hevc_amf', 'HEVC (AMF)', nvidia)
    ],
    groupsWithInventory: rules.selectGroups(allValues, labels, nvidia),
    groupsWithoutInventory: rules.selectGroups(allValues, labels, [])
}));
"""


class EncoderRowsTest(unittest.TestCase):
    def test_each_machine_sees_the_settings_its_encoder_reads(self) -> None:
        if NODE is None:
            self.skipTest("node is not on PATH, so the browser modules cannot be run here")
        script = "const MODULE = " + json.dumps(MODULE) + ";\n" + HARNESS
        result = subprocess.run([NODE, "-e", script], capture_output=True, text=True, timeout=HANG_LIMIT_S)
        self.assertEqual(result.returncode, 0, result.stderr)
        shown = json.loads(result.stdout)
        everything = ["NVENC", "AMF", "QuickSync", "MediaFoundation", "Video"]
        self.assertEqual(shown["named"], ["AMF", "Video"], "a named encoder wins over what the machine has")
        self.assertEqual(shown["upper"], ["NVENC", "Video"], "the settings file's spelling does not matter")
        self.assertEqual(shown["windows"], ["MediaFoundation", "Video"])
        self.assertEqual(shown["automatic"], ["NVENC", "Video"], "automatic never picks Windows over a vendor encoder")
        self.assertEqual(shown["codecOnly"], ["NVENC", "Video"], "a codec without a vendor is automatic too")
        self.assertEqual(shown["laptop"], ["NVENC", "QuickSync", "Video"], "either GPU may encode")
        self.assertEqual(shown["windowsOnly"], ["MediaFoundation", "Video"])
        self.assertEqual(shown["unknown"], everything, "an unknown machine hides nothing")
        self.assertEqual(shown["broken"], everything)
        self.assertEqual(shown["codecs"], ["AV1", "", "H.264", "", "", ""],
                         "automatic names its codec only where every graphics card would pick the same one")
        self.assertEqual(
            shown["summaries"],
            ["AV1 NVENC", "AV1, NVENC / AMF", "NVENC / QuickSync", "H.264 WMF", "", "",
             "NVENC", "NVENC / AMF", "WMF", "NVENC"],
            "automatic summary names the resolved encoder family alongside the codec")
        self.assertEqual(shown["formatted"],
                         ["Automatic (AV1 NVENC)", "HEVC (Auto: NVENC)", "HEVC (AMF) (not detected)"])
        self.assertEqual(
            shown["groupsWithInventory"],
            [
                {"label": "", "items": [{"value": "auto", "label": "Automatic (AV1 NVENC)"}]},
                {"label": "Detected on this PC", "items": [
                    {"value": "av1_nvenc", "label": "AV1 (NVENC)"},
                    {"value": "h264_mf", "label": "H.264 (WMF)"}
                ]},
                {"label": "Not detected on this PC", "items": [
                    {"value": "hevc_amf", "label": "HEVC (AMF)"},
                    {"value": "h264_qsv", "label": "H.264 (QuickSync)"}
                ]}
            ],
            "dropdown omits *_auto and separates detected encoders from undetected ones")
        self.assertEqual(
            [item["value"] for item in shown["groupsWithoutInventory"][0]["items"]],
            ["auto", "av1_nvenc", "hevc_amf", "h264_qsv", "h264_mf"],
            "without device inventory the list stays flat while still omitting *_auto")


if __name__ == "__main__":
    unittest.main()
