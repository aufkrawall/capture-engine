"""The Overlay page's Sensor read times card (frontend/webui/assets/js/sensor_times.js), run under node.

The card paints what the diagnostics route answers. Once a table of readings is up, an answer without readings -
sensors switched off, the helper restarted, the route unavailable - must clear and hide the table rather than leave
obsolete measurements standing next to the waiting message, and a late answer after Stop must not repaint.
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
NODE = shutil.which("node")

HARNESS = r"""
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

// The least DOM the card and dom.js use: elements with children, attributes, listeners and text.
function makeNode(tag) {
    const node = {
        tagName: tag, children: [], attributes: {}, listeners: {},
        className: '', textContent: '', hidden: false, parentNode: null
    };
    node.appendChild = function (child) { child.parentNode = node; node.children.push(child); return child; };
    node.removeChild = function (child) {
        const at = node.children.indexOf(child);
        if (at >= 0) node.children.splice(at, 1);
        child.parentNode = null;
        return child;
    };
    Object.defineProperty(node, 'firstChild', {
        get: function () { return node.children.length ? node.children[0] : null; }
    });
    node.setAttribute = function (name, value) { node.attributes[name] = String(value); };
    node.addEventListener = function (type, handler) {
        (node.listeners[type] = node.listeners[type] || []).push(handler);
    };
    node.dispatch = function (type) {
        (node.listeners[type] || []).forEach(function (handler) { handler({}); });
    };
    return node;
}

const document = {
    hidden: false,
    createElement: function (tag) { return makeNode(tag); },
    createTextNode: function (text) { return { nodeType: 3, textContent: String(text), parentNode: null }; }
};

const timers = [];
const sandbox = { console: console, document: document };
sandbox.window = sandbox;
sandbox.setTimeout = function (fn) { timers.push({ fn: fn, cleared: false }); return timers.length; };
sandbox.clearTimeout = function (id) { if (timers[id - 1]) timers[id - 1].cleared = true; };

let registered = null;
let pending = null;
let lastRequest = null;
sandbox.ce = {
    store: { labelFor: function (key) { return key; } },
    cards: { register: function (name, card) { registered = card; } },
    api: {
        send: function (method, route) {
            lastRequest = { method: method, route: route };
            return { then: function (cb) { pending = cb; } };
        }
    }
};

const context = vm.createContext(sandbox);
['dom.js', 'sensor_times.js'].forEach(function (name) {
    vm.runInContext(fs.readFileSync(path.join(SCRIPTS, name), 'utf8'), context, { filename: name });
});

function findAll(node, tag, out) {
    out = out || [];
    if (node.tagName === tag) out.push(node);
    node.children.forEach(function (child) { if (child.tagName) findAll(child, tag, out); });
    return out;
}

const card = registered.build();
const button = findAll(card.node, 'button')[0];
const table = findAll(card.node, 'table')[0];
const body = findAll(card.node, 'tbody')[0];
const note = findAll(card.node, 'p').filter(function (p) { return p.attributes.role === 'status'; })[0];

function rows() {
    return body.children.map(function (tr) {
        return tr.children.map(function (cell) { return cell.textContent; }).join('|');
    });
}

function state() {
    return { hidden: table.hidden, rows: rows(), note: note.textContent, noteHidden: note.hidden };
}

function respond(result) {
    const cb = pending;
    pending = null;
    if (!cb) throw new Error('no request in flight');
    cb(result);
}

function nextPoll() {
    while (timers.length) {
        const timer = timers.shift();
        if (!timer.cleared) { timer.fn(); return; }
    }
    throw new Error('no poll scheduled');
}

const libraryRead = { name: 'library_cpu', source: 'library', values: ['cpu_temperature', 'cpu_package_power'],
    last_us: 12000, typical_us: 12400, highest_us: 31000, samples: 60 };
const fanRead = { name: 'gpu_fan', source: 'nvapi', values: [],
    last_us: 300, typical_us: 310, highest_us: 900, samples: 60 };

const seen = {};
button.dispatch('click');
seen.request = lastRequest;
respond({ ok: true, data: { available: true, reads: [fanRead, libraryRead] } });
seen.populated = state();

nextPoll();
respond({ ok: true, data: { available: true, reads: [] } });
seen.emptied = state();

nextPoll();
respond({ ok: true, data: { available: false } });
seen.unavailable = state();

nextPoll();
respond({ ok: false, message: 'helper gone' });
seen.failed = state();

nextPoll();
respond({ ok: true, data: { available: true, reads: [fanRead] } });
seen.repainted = state();

// An answer that arrives after Stop must not repaint.
nextPoll();
button.dispatch('click');
respond({ ok: true, data: { available: true, reads: [libraryRead] } });
seen.afterStop = state();

process.stdout.write(JSON.stringify(seen));
"""

# What the card paints for the two readings the harness answers with, slowest first. The store fake answers a
# setting key with the key itself, so the names are the keys the page would look up.
LIBRARY_ROW = ("HardwareSensors.cpu_temperature, HardwareSensors.cpu_package_power"
               "|LibreHardwareMonitor|12.4 ms|31.0 ms")
FAN_ROW = "HardwareSensors.gpu_fan|NVIDIA driver (NVAPI)|0.31 ms|0.90 ms"
WAITING_NOTE = "Waiting for the first reading. Sensors that are off are not read."
UNAVAILABLE_NOTE = ("The sensors are not being read. This starts when the overlay shows CPU, GPU, RAM or "
                    "VRAM values.")


class SensorTimesCardTest(unittest.TestCase):
    def test_the_table_follows_what_the_answers_carry(self) -> None:
        if NODE is None:
            self.skipTest("node is not on PATH, so the browser modules cannot be run here")
        script = "const SCRIPTS = " + json.dumps(SCRIPTS) + ";\n" + HARNESS
        result = subprocess.run([NODE, "-e", script], capture_output=True, text=True, timeout=HANG_LIMIT_S)
        self.assertEqual(result.returncode, 0, result.stderr)
        seen = json.loads(result.stdout)
        self.assertEqual(seen["request"], {"method": "GET", "route": "api/v1/diagnostics/sensor_times"})
        self.assertEqual(
            seen["populated"],
            {"hidden": False, "rows": [LIBRARY_ROW, FAN_ROW], "note": "", "noteHidden": True},
            "the answer's readings are painted, slowest first",
        )
        self.assertEqual(
            seen["emptied"],
            {"hidden": True, "rows": [], "note": WAITING_NOTE, "noteHidden": False},
            "an answer without readings clears and hides the table",
        )
        self.assertEqual(
            seen["unavailable"],
            {"hidden": True, "rows": [], "note": UNAVAILABLE_NOTE, "noteHidden": False},
            "an unavailable helper leaves no obsolete table behind",
        )
        self.assertEqual(
            seen["failed"],
            {"hidden": True, "rows": [], "note": "helper gone", "noteHidden": False},
            "a failed answer clears the table too",
        )
        self.assertEqual(
            seen["repainted"],
            {"hidden": False, "rows": [FAN_ROW], "note": "", "noteHidden": True},
            "readings that return are painted again",
        )
        self.assertEqual(seen["afterStop"], seen["repainted"], "an answer arriving after Stop does not repaint")


if __name__ == "__main__":
    unittest.main()
