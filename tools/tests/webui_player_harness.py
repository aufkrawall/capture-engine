"""Node harness for the Library page's MSE/native video player (`frontend/webui/assets/js/player.js`).

Split out of `tools/tests/test_webui_assets.py` so both stay comfortably under the 800-line ceiling while
`LibraryPlayerBehaviourTest` executes every check under node.
"""

from __future__ import annotations

# What the Library page's player decides, seeks and retries, run rather than read: js/player.js is a plain browser
# script whose capability decision, box parser, buffer arithmetic and MSE walk are driven here under node with
# injected browser doubles.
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
const initAvcAac = init([track('vide', avc), track('soun', aac)]);
equal(player.fragmentTypeOf(initAvcAac),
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
equal(player.fragmentTypeOf(init([track('soun', aac)])), 'audio/mp4; codecs="mp4a.40.2"',
      'a recording with no picture');
equal(player.fragmentTypeOf(init([track('vide', box('mp4v', [zeros(78)]))])), '', 'a codec this reader cannot name');
equal(player.fragmentTypeOf(init([track('vide', avc), track('soun', box('.mp3', [zeros(28)]))])), '',
      'a sound track it cannot name is not left out of the type: the buffer would refuse its fragments');
equal(player.fragmentTypeOf(init([track('vide', avc), track('soun', aac), track('text', box('tx3g', [zeros(8)]))])),
      'video/mp4; codecs="avc1.640033,mp4a.40.2"', 'a track that is neither picture nor sound is not the buffer\'s');
equal(player.fragmentTypeOf(new Uint8Array([0, 0, 0, 9, 109, 111])), '', 'bytes that are no init segment');

// The buffer arithmetic: a SourceBuffer reports seconds, the walk counts milliseconds.
function ranges(list) {
    return {
        length: list.length,
        start: function (i) { return list[i][0]; },
        end: function (i) { return list[i][1]; }
    };
}
equal(player.bufferedAheadMs(ranges([[0, 40]]), 21), 19000, 'ahead of the playhead, in milliseconds');
equal(player.bufferedAheadMs(ranges([[0, 10], [20, 40]]), 15), 0, 'a playhead in a hole has nothing ahead');
equal(player.bufferedAheadMs(ranges([[0, 10], [20, 40]]), 25), 15000, 'only the range the playhead is in counts');
equal(player.trimWindow(ranges([[0, 40]]), 21, 20000), [0, 1], 'what is given back is in seconds');
equal(player.trimWindow(ranges([[0, 40]]), 15, 20000), null, 'nothing behind the kept window');
equal(player.seekPlan(ranges([[0, 30]]), 12000, 30000), { restart: false, nextMs: 30000 }, 'a seek inside the walk');
// Frame-boundary ends sit a few dozen ms short of or past nextMs (33 ms at 30 fps, plus audio overlap): a seek inside
// that buffered range must keep the active walk instead of aborting and re-fetching the tail.
equal(player.seekPlan(ranges([[0, 29.967]]), 12000, 30000), { restart: false, nextMs: 29967 },
      'buffered end one 30 fps frame before nextMs stays on the walk');
equal(player.seekPlan(ranges([[0, 30.042]]), 12000, 30000), { restart: false, nextMs: 30042 },
      'buffered end slightly past nextMs stays on the walk');
equal(player.seekPlan(ranges([[0, 29.0]]), 12000, 30000), { restart: true, nextMs: 29000 },
      'buffered end far from nextMs restarts from that range end');
equal(player.seekPlan(ranges([[0, 30]]), 95000, 30000), { restart: true, nextMs: 95000 }, 'a seek into a hole');
equal(player.seekPlan(ranges([[0, 30], [90, 100]]), 95000, 30000), { restart: true, nextMs: 100000 },
      'a seek into a range the walk left continues from its end');

// MSE walk retry and seek-restart tests: run player.create over an in-memory MediaSource and fetch double.
async function runWalk(fetchHandler, options) {
    const settings = options || {};
    const calls = [];
    const states = [];
    const videoListeners = {};
    const video = {
        currentTime: 0,
        duration: NaN,
        src: '',
        canPlayType: function () { return ''; },
        addEventListener: function (name, fn) { (videoListeners[name] = videoListeners[name] || []).push(fn); },
        removeAttribute: function () { this.src = ''; },
        load: function () {},
        play: function () { return Promise.resolve(); },
        emit: function (name) { (videoListeners[name] || []).forEach(function (fn) { fn(); }); }
    };
    let activeBuffer = null;
    class FakeSourceBuffer {
        constructor() {
            this.updating = false;
            this.listeners = {};
            this.spans = [];
            this.buffered = {
                get length() { return activeBuffer.spans.length; },
                start: function (i) { return activeBuffer.spans[i][0]; },
                end: function (i) { return activeBuffer.spans[i][1]; }
            };
        }
        addEventListener(name, fn) { (this.listeners[name] = this.listeners[name] || []).push(fn); }
        removeEventListener(name, fn) {
            this.listeners[name] = (this.listeners[name] || []).filter(function (f) { return f !== fn; });
        }
        appendBuffer(bytes) {
            if (bytes && bytes._span && settings.room && !settings.room(video, activeBuffer)) {
                const full = new Error('full');
                full.name = 'QuotaExceededError';
                throw full;
            }
            if (bytes && bytes._span) {
                const span = bytes._span;
                const last = this.spans.length > 0 ? this.spans[this.spans.length - 1] : null;
                if (last && span[0] <= last[1] + 0.05) last[1] = Math.max(last[1], span[1]);
                else this.spans.push([span[0], span[1]]);
            }
            const fns = (this.listeners.updateend || []).slice();
            Promise.resolve().then(function () { fns.forEach(function (fn) { fn(); }); });
        }
        remove(from, to) {
            this.spans = this.spans.map(function (span) {
                return [span[0] < to ? Math.max(span[0], to) : span[0], span[1]];
            });
            const fns = (this.listeners.updateend || []).slice();
            Promise.resolve().then(function () { fns.forEach(function (fn) { fn(); }); });
        }
    }
    class FakeMediaSource {
        constructor() {
            this.readyState = 'open';
            this.listeners = {};
            Promise.resolve().then(() => {
                (this.listeners.sourceopen || []).forEach(function (fn) { fn(); });
            });
        }
        addEventListener(name, fn) { (this.listeners[name] = this.listeners[name] || []).push(fn); }
        addSourceBuffer() {
            activeBuffer = new FakeSourceBuffer();
            states.source = this;
            return activeBuffer;
        }
        endOfStream() { this.readyState = 'ended'; }
    }
    FakeMediaSource.isTypeSupported = function () { return true; };

    const walkSandbox = {
        console: console,
        URL: { createObjectURL: function () { return 'blob:fake'; }, revokeObjectURL: function () {} },
        MediaSource: FakeMediaSource,
        fetch: async function (url) {
            const parsed = JSON.parse(url);
            calls.push(parsed);
            return fetchHandler(parsed);
        },
        setTimeout: function () { return 0; }
    };
    walkSandbox.window = walkSandbox;
    const walkContext = vm.createContext(walkSandbox);
    vm.runInContext(fs.readFileSync(path.join(ASSETS, 'js/player.js'), 'utf8'), walkContext, { filename: 'player.js' });
    const instance = walkContext.ce.player.create(video, {
        container: 'matroska',
        name: 'clip.mkv',
        durationMs: settings.durationMs || 120000,
        sizeBytes: settings.sizeBytes,
        segmentUrl: function (start, end, index) { return JSON.stringify({ start: start, end: end, index: index }); },
        onFailed: function (text) { states.push(text); }
    });
    async function settle() {
        for (let turn = 0; turn < 30; turn += 1) await Promise.resolve();
    }
    await settle();
    return { instance: instance, video: video, calls: calls, states: states, settle: settle };
}

function okInit() {
    return { ok: true, status: 200, arrayBuffer: async function () { return initAvcAac.buffer; } };
}
function okPiece(startMs, endMs) {
    const payload = new Uint8Array([1, 2, 3]);
    payload._span = [startMs / 1000, endMs / 1000];
    return { ok: true, status: 200, arrayBuffer: async function () { return payload; } };
}
function errorReply(status, code, message) {
    return {
        ok: false,
        status: status,
        json: async function () { return { error: code, message: message }; }
    };
}

async function runAsyncChecks() {
    // 1. Only 422 segment_too_large halves pieceMs and retries, and a seek restart restores pieceMs to 10000.
    const split = await runWalk(function (req) {
        if (req.index === 0) return okInit();
        if (req.start === 0 && req.end - req.start > 5000) {
            return errorReply(422, 'segment_too_large', 'split into smaller pieces');
        }
        return okPiece(req.start, req.end);
    }, { durationMs: 120000 });
    const firstMedia = split.calls.filter(function (c) { return c.index === 1; });
    equal(firstMedia[0], { start: 0, end: 10000, index: 1 }, 'first attempt asks for 10 s');
    equal(firstMedia[1], { start: 0, end: 5000, index: 1 }, 'segment_too_large halves to 5 s and retries');
    equal(split.states.length, 0, 'successful split leaves no error state');
    equal(split.states.source.duration, 120, 'the element knows the whole length, so its seek bar reaches the end');

    // Seek into an unbuffered hole at 80 s: pieceMs must be restored to 10000 ms on walk restart.
    const beforeSeek = split.calls.length;
    split.video.currentTime = 80;
    split.video.emit('seeking');
    await split.settle();
    const afterSeek = split.calls.slice(beforeSeek);
    ok(afterSeek.length >= 1, 'seek into hole starts a new walk');
    equal(afterSeek[0], { start: 80000, end: 90000, index: 1 },
          'walk restart restores pieceMs to 10000 instead of staying stuck at 5000');
    split.instance.destroy();

    // 2. Non-size 422 (segment_refused) stops immediately on the first try without halving.
    const refused = await runWalk(function (req) {
        if (req.index === 0) return okInit();
        return errorReply(422, 'segment_refused', 'tracks are too far apart');
    }, { durationMs: 60000 });
    const refusedMedia = refused.calls.filter(function (c) { return c.index === 1; });
    equal(refusedMedia.length, 1, 'segment_refused is never retried with smaller pieces');
    equal(refused.states, ['tracks are too far apart'], 'the agent refusal sentence is surfaced');
    refused.instance.destroy();

    // A heavy recording: the pieces are cut by what they weigh, from the file's average before the first one is in. The
    // browser has room for 12 s here; the piece it has no room for is kept, and the walk goes on as the playhead moves,
    // without a failure and without asking for that piece twice.
    const heavy = await runWalk(function (req) {
        return req.index === 0 ? okInit() : okPiece(req.start, req.end);
    }, {
        durationMs: 60000,
        sizeBytes: 60 * 10 * 1024 * 1024,
        room: function (video, buffer) {
            const span = buffer.spans[0];
            // What a browser does on its own: what already played gives way.
            if (span !== undefined && span[1] - span[0] >= 12) span[0] = Math.max(span[0], video.currentTime);
            return span === undefined || span[1] - span[0] < 12;
        }
    });
    const media = function () { return heavy.calls.filter(function (c) { return c.index === 1; }); };
    equal(media()[0], { start: 0, end: 4000, index: 1 }, '40 MB of a 10 MB/s recording');
    equal(heavy.states, [], 'a full buffer is no failure');
    const asked = media().length;
    heavy.video.emit('timeupdate');
    await heavy.settle();
    equal(media().length, asked, 'the piece without room is kept rather than fetched again');
    heavy.video.currentTime = 9;
    heavy.video.emit('timeupdate');
    await heavy.settle();
    ok(media().length > asked, 'the walk goes on once the playhead moved');
    equal(new Set(media().map(function (c) { return c.start; })).size, media().length, 'no piece is asked for twice');
    heavy.instance.destroy();

    // A browser that never has room for even the smallest piece says what is wrong.
    const hopeless = await runWalk(function (req) {
        return req.index === 0 ? okInit() : okPiece(req.start, req.end);
    }, { durationMs: 60000, room: function () { return false; } });
    await hopeless.settle();
    await hopeless.settle();
    equal(hopeless.states, ['This recording\'s bitrate is too high for this browser.'], 'the bitrate is named');
    hopeless.instance.destroy();

    // 3. 502 segment_failed stops immediately on the first try without halving.
    const failed = await runWalk(function (req) {
        if (req.index === 0) return okInit();
        return errorReply(502, 'segment_failed', 'agent failed');
    }, { durationMs: 60000 });
    const failedMedia = failed.calls.filter(function (c) { return c.index === 1; });
    equal(failedMedia.length, 1, '502 segment_failed is never retried with smaller pieces');
    equal(failed.states, ['agent failed'], 'the 502 sentence is surfaced');
    failed.instance.destroy();

    console.log('all checks passed');
}

runAsyncChecks().then(null, function (error) {
    console.log('check failed: ' + (error && error.message ? error.message : String(error)));
    process.exitCode = 1;
});
"""


# Home -> Library direct open: clicking a recent capture or screenshot hands its path to js/library.js before changing
# the hash, and js/library.js opens that exact entry once the listing loads (one-shot, refusing in-progress files).
HOME_OPEN_HARNESS = r"""
const fs = require('node:fs');
const vm = require('node:vm');
const path = require('node:path');

const ASSETS = EMPTY;

function fail(message) { throw new Error(message); }
function equal(actual, expected, what) {
    if (JSON.stringify(actual) !== JSON.stringify(expected)) {
        fail(what + ': expected ' + JSON.stringify(expected) + ', got ' + JSON.stringify(actual));
    }
}

function makeNode(tag) {
    const listeners = {};
    const attrs = {};
    const node = {
        tagName: String(tag || 'div').toUpperCase(),
        className: '',
        textContent: '',
        hidden: false,
        disabled: false,
        open: false,
        value: '',
        dataset: {},
        children: [],
        style: { setProperty: function () {} },
        classList: { add: function () {}, remove: function () {}, contains: function () { return false; } },
        appendChild: function (child) { this.children.push(child); return child; },
        insertBefore: function (child) { this.children.push(child); return child; },
        remove: function () {},
        setAttribute: function (k, v) { attrs[k] = String(v); },
        getAttribute: function (k) { return Object.prototype.hasOwnProperty.call(attrs, k) ? attrs[k] : null; },
        querySelector: function () { return null; },
        querySelectorAll: function () { return []; },
        addEventListener: function (name, fn) { (listeners[name] = listeners[name] || []).push(fn); },
        emit: function (name) { (listeners[name] || []).forEach(function (fn) { fn({}); }); },
        showModal: function () { this.open = true; },
        close: function () { this.open = false; this.emit('close'); }
    };
    return node;
}

const dom = {
    el: function (tag, opts, children) {
        const node = makeNode(tag);
        const o = opts || {};
        if (o.class) node.className = o.class;
        if (o.text !== undefined) node.textContent = String(o.text);
        if (o.hidden) node.hidden = true;
        if (o.attrs) Object.keys(o.attrs).forEach(function (k) { node.setAttribute(k, o.attrs[k]); });
        if (o.on) Object.keys(o.on).forEach(function (k) { node.addEventListener(k, o.on[k]); });
        (children || []).forEach(function (c) { if (c) node.appendChild(c); });
        return node;
    },
    append: function (p, list) { (list || []).forEach(function (c) { if (c) p.appendChild(c); }); },
    clear: function (p) { p.children = []; },
    show: function (n, on) { n.hidden = !on; },
    set: function (n, t) { n.textContent = String(t); }
};

function findByClass(root, cls) {
    const out = [];
    (function walk(node) {
        if (!node) return;
        if (typeof node.className === 'string' && node.className.split(' ').indexOf(cls) >= 0) out.push(node);
        (node.children || []).forEach(walk);
    }(root));
    return out;
}

const items = [
    { kind: 'screenshots', name: 'shot_20261214T100000000Z_p1_s0.png', path: 'C:\\Shots\\shot.png',
      folder: 'Shots', size: 1234, capturedMs: 1797242400000 },
    { kind: 'recordings', name: 'capture_stage_20261214T100100000Z_p1_s1.mkv', path: 'C:\\Videos\\stage.mkv',
      folder: 'Videos', size: 0, capturedMs: 1797242460000, inProgress: true }
];
const film = { kind: 'recordings', name: 'film.mp4', path: 'C:\\Videos\\film.mp4', folder: 'Videos', size: 5,
    capturedMs: 1797242470000 };
const other = { kind: 'recordings', name: 'other.mp4', path: 'C:\\Videos\\other.mp4', folder: 'Videos', size: 5,
    capturedMs: 1797242480000 };
const sharpened = [];
const toasts = [];
const dialogRoot = makeNode('dialog');
const stage = makeNode('div');
const facts = makeNode('dl');
const footer = makeNode('div');
const saveCopy = makeNode('a');
const dialogObj = {
    root: dialogRoot, stage: stage, facts: facts, footer: footer, saveCopy: saveCopy,
    sentence: makeNode('p'), tracks: makeNode('div'), trackSelect: makeNode('select'),
    rename: makeNode('div'), input: makeNode('input'), recycleButton: makeNode('button'),
    renameButton: makeNode('button'), revealButton: makeNode('button'), title: makeNode('h3'),
    kind: makeNode('span'), openWords: function () {}
};

const sandbox = {
    console: console,
    encodeURIComponent: encodeURIComponent,
    location: { hash: '#home' },
    document: { hidden: false, addEventListener: function () {}, removeEventListener: function () {} },
    queueMicrotask: function (fn) { Promise.resolve().then(fn); },
    setTimeout: function () { return 0; },
    clearTimeout: function () {},
    ce: {
        dom: dom,
        format: {
            DASH: '-', duration: function () { return '0:01'; }, bytes: function (n) { return String(n) + ' B'; },
            bitrate: function () { return '-'; }, framePair: function () { return '-'; },
            percent: function () { return '-'; }, ratio: function () { return 0; },
            fps: function () { return '-'; }, text: function (s) { return s || '-'; }
        },
        icons: { create: function () { return makeNode('svg'); } },
        thumbnails: {
            attach: function () {}, retry: function () {}, hold: function () {}, address: function (item) { return 'tile:' + item.name; },
            sharpen: function (item, ready) {
                const entry = { name: item.name, ready: ready, dropped: false };
                sharpened.push(entry);
                return function () { entry.dropped = true; };
            }
        },
        player: {
            create: function () {
                return { decision: { mode: 'native' }, setFacts: function () {}, giveUp: function () {},
                         destroy: function () {} };
            },
            fragmentsSupported: function () { return 'none'; }
        },
        recordMenu: {
            build: function () {
                return { toggle: makeNode('button'), menu: makeNode('div'), render: function () {} };
            }
        },
        homeSummary: { build: function () { return { root: makeNode('div') }; }, render: function () {},
                       audioWarnings: function () { return []; } },
        shell: { toast: function (msg) { toasts.push(msg); }, banner: function () {} },
        libraryDays: {
            timeOf: function (i) { return i.capturedMs; },
            group: function (arr) { return [{ key: 'today', label: 'Today', items: arr }]; }
        },
        libraryGrid: {
            create: function () {
                return { root: makeNode('article'), show: function () {}, busy: function () {}, destroy: function () {},
                         shown: function () { return items; } };
            }
        },
        libraryViewer: { create: function () { return { root: makeNode('dialog'), open: function () {} }; } },
        library: {
            dialog: {
                build: function () { return dialogObj; },
                unplayable: function () { return makeNode('div'); }
            }
        },
        api: {
            connection: function () { return 'live'; },
            on: function () { return function () {}; },
            status: function () { return Promise.resolve({ ok: true, data: { state: 'running', recording: {} } }); },
            send: function (_m, url) {
                if (url.split('?')[0] === 'api/v1/library') {
                    return Promise.resolve({ ok: true, data: { available: true, items: items } });
                }
                if (url.split('?')[0] === 'api/v1/library/info') {
                    return Promise.resolve({ ok: true, data: { video: true, durationMs: 1000, audioTracks: [] } });
                }
                return Promise.resolve({ ok: true, data: {} });
            }
        }
    }
};
sandbox.window = sandbox;
const context = vm.createContext(sandbox);
vm.runInContext(fs.readFileSync(path.join(ASSETS, 'js/library_item.js'), 'utf8'), context,
    { filename: 'library_item.js' });
vm.runInContext(fs.readFileSync(path.join(ASSETS, 'js/library.js'), 'utf8'), context, { filename: 'library.js' });
vm.runInContext(fs.readFileSync(path.join(ASSETS, 'js/home.js'), 'utf8'), context, { filename: 'home.js' });

async function run() {
    const homeHost = makeNode('div');
    const home = sandbox.ce.home.mount(homeHost);
    await new Promise(function (r) { setImmediate(r); });
    const tiles = findByClass(homeHost, 'recent__tile');
    equal(tiles.length, 2, 'two recent tiles on Home');

    // Clicking an in-progress tile stays on Home and explains why.
    tiles[1].emit('click');
    equal(sandbox.location.hash, '#home', 'in-progress tile does not navigate away');
    equal(toasts.length, 1, 'in-progress tile shows a toast');

    // Clicking a finished screenshot navigates to #library and opens that exact file in the lightbox.
    tiles[0].emit('click');
    equal(sandbox.location.hash, '#library', 'finished tile navigates to Library');
    home.destroy();

    const libHost = makeNode('div');
    const lib = sandbox.ce.library.mount(libHost);
    await new Promise(function (r) { setImmediate(r); });
    equal(dialogRoot.open, true, 'Library opens the lightbox automatically');
    equal(dialogRoot.dataset.name, items[0].name, 'Library opens the clicked screenshot');
    dialogRoot.close();
    lib.destroy();

    // Mounting Library again without a Home click stays on the overview (one-shot).
    const lib2 = sandbox.ce.library.mount(makeNode('div'));
    await new Promise(function (r) { setImmediate(r); });
    equal(dialogRoot.open, false, 'pending open is consumed once');
    lib2.destroy();

    // An opened recording shows the tile's picture at once and the sharp one when it is there.
    const poster = function () { return findByClass(stage, 'library__video')[0].getAttribute('poster'); };
    const settle = function () { return new Promise(function (r) { setImmediate(r); }); };
    equal(sharpened.length, 0, 'a screenshot is its own picture');
    items.push(film, other);
    sandbox.ce.library.openPath(film.path);
    const lib3 = sandbox.ce.library.mount(makeNode('div'));
    await settle();
    equal(dialogRoot.dataset.name, 'film.mp4', 'the recording is open');
    equal(poster(), 'tile:film.mp4', 'the picture that is there already');
    equal(sharpened.map(function (one) { return one.name; }), ['film.mp4'], 'one sharp picture is asked for');
    sharpened[0].ready('sharp:film.mp4');
    equal(poster(), 'sharp:film.mp4', 'the sharp picture takes its place');
    dialogRoot.close();
    equal(sharpened[0].dropped, true, 'a closed recording gives its picture up');
    lib3.destroy();
    sandbox.ce.library.openPath(other.path);
    const lib4 = sandbox.ce.library.mount(makeNode('div'));
    await settle();
    equal(poster(), 'tile:other.mp4', 'the next recording never shows the picture of the last one');
    lib4.destroy();
    equal(sharpened[1].dropped, true, 'a page that is left asks for nothing any more');

    console.log('all checks passed');
}

run().then(null, function (error) {
    console.log('check failed: ' + (error && error.message ? error.message : String(error)));
    process.exitCode = 1;
});
"""
