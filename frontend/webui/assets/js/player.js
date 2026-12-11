// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Library's video transport: how one file is played, and what the page says when this browser cannot play it.
//
// Two paths, and the choice between them is a fact the browser reports rather than a guess (webui_media_api.h and
// webui_library_api.h):
//
//   - native     `GET api/v1/library/media?path=` serves one bounded byte range of an MP4 or a MOV, so the browser's own
//                demuxer and decoder play the file with seeking, a poster frame and no work in the agent. It is the
//                better path wherever it exists, which is why the container is tried first.
//   - MSE        `GET api/v1/library/segment?path=&start=&end=&index=&count=` hands over one fragmented-MP4 piece the
//                agent re-muxed. It is the path for a Matroska recording (the runtime's default container, which no
//                browser demuxes) and for an MP4 whose codec the browser cannot decode on its own. The player appends
//                the init segment once and then walks the file in short pieces, keeping a bounded buffer ahead of the
//                playhead, so a two-hour recording is watched in the pieces it needs rather than held in memory. The
//                SourceBuffer is opened for the codecs the init segment's own sample entries name (fragmentTypeOf), so
//                an HEVC or AV1 picture and its AAC, Opus or FLAC sound reach a buffer that accepts them; every piece
//                carries the recording's own times, so a seek is a new walk from the target and nothing else.
//
// A file neither path can play is answered with a sentence, not with a dead <video>: `decide()` says `none`, and the
// page offers "Show in folder", which is the one way this build hands a file to the person's own player (reveal in
// Explorer). `MediaSource.isTypeSupported` is the question behind that answer, and it is tested rather than assumed.
//
// The decision itself is a pure function of three facts - what the container is, what `canPlayType` says about it and
// what `isTypeSupported` says about the fragment types - so it is exercised under node by tools/tests/test_webui_assets.py
// without a browser.

(function (ce) {
    'use strict';

    const CANDIDATE_TYPES = Object.freeze([
        'video/mp4; codecs="avc1.640033"',
        'video/mp4; codecs="avc1.4d0033"',
        'video/mp4; codecs="hvc1.1.6.L150.B0"',
        'video/mp4; codecs="hev1.1.6.L150.B0"',
        'video/mp4; codecs="av01.0.08M.08"'
    ]);

    // The demuxer names `probe_media` answers (webui_agent_protocol's reply) and the extension, both mapped to the MIME
    // type a browser's canPlayType asks about.
    const CONTAINER_MIME = Object.freeze({
        mp4: 'video/mp4',
        mov: 'video/quicktime',
        matroska: 'video/x-matroska',
        mkv: 'video/x-matroska',
        webm: 'video/webm',
        '.mp4': 'video/mp4',
        '.mov': 'video/quicktime',
        '.mkv': 'video/x-matroska'
    });

    // How much media one segment request carries, how far ahead of the playhead the player tries to stay and how much
    // already-played buffer it keeps for a small seek backwards. A request whose piece is over the agent's own segment
    // bound halves the piece and asks again, which is the answer media_segment.h names for that refusal.
    const PIECE_MS = 10000;
    const MIN_PIECE_MS = 1250;
    const AHEAD_MS = 30000;
    const KEEP_BEHIND_MS = 20000;
    // A piece is cut by what it weighs as well: a browser keeps about 150 MB of picture, and a 4K recording at 200 Mbit/s
    // fills that in six seconds. Below COMFORT_MS a piece is mostly the group of pictures it has to repeat.
    const PIECE_BYTES = 40 * 1024 * 1024;
    const COMFORT_MS = 2500;
    // Less than this ahead of the playhead and the picture stands still.
    const STALLED_MS = 250;

    const TOO_HEAVY = 'This recording\'s bitrate is too high for this browser.';

    function mimeOf(container, name) {
        const key = typeof container === 'string' && container !== '' ? container.toLowerCase() : '';
        if (Object.prototype.hasOwnProperty.call(CONTAINER_MIME, key)) return CONTAINER_MIME[key];
        const text = typeof name === 'string' ? name : '';
        const dot = text.lastIndexOf('.');
        if (dot < 0) return '';
        const extension = text.slice(dot).toLowerCase();
        return Object.prototype.hasOwnProperty.call(CONTAINER_MIME, extension) ? CONTAINER_MIME[extension] : '';
    }

    function ask(type, question) {
        if (typeof question !== 'function') return false;
        try {
            return question(type) !== '' && question(type) !== false;
        } catch (error) {
            // A type string an implementation refuses is an answer, not a failure of the page.
            return false;
        }
    }

    // The SourceBuffer type of one init segment, read from the init segment itself: the sample entry of every track in
    // its movie box, spelled as RFC 6381 codec strings. The agent copies the picture as it stands, so a recording may be
    // H.264, HEVC or AV1, and its sound AAC, Opus or FLAC; a SourceBuffer opened for another set of codecs refuses the
    // init segment, so the type is the file's own rather than a guess. Answers '' for bytes that hold no track this
    // reader can name, which the player words as a codec this browser cannot decode.
    function hex2(value) {
        return (value & 0xff).toString(16).padStart(2, '0');
    }

    function readBoxes(bytes, start, end) {
        const boxes = [];
        let at = start;
        while (at + 8 <= end) {
            let size = ((bytes[at] << 24) >>> 0) + (bytes[at + 1] << 16) + (bytes[at + 2] << 8) + bytes[at + 3];
            const type = String.fromCharCode(bytes[at + 4], bytes[at + 5], bytes[at + 6], bytes[at + 7]);
            let header = 8;
            if (size === 1) {
                if (at + 16 > end) break;
                // A 64-bit size: an init segment is far below 4 GiB, so the high word must be 0.
                if (bytes[at + 8] || bytes[at + 9] || bytes[at + 10] || bytes[at + 11]) break;
                size = ((bytes[at + 12] << 24) >>> 0) + (bytes[at + 13] << 16) + (bytes[at + 14] << 8) + bytes[at + 15];
                header = 16;
            } else if (size === 0) {
                size = end - at;
            }
            if (size < header || at + size > end) break;
            boxes.push({ type: type, start: at + header, end: at + size });
            at += size;
        }
        return boxes;
    }

    function childOf(bytes, box, type, skip) {
        const found = readBoxes(bytes, box.start + (skip || 0), box.end).filter(function (child) {
            return child.type === type;
        });
        return found.length > 0 ? found[0] : null;
    }

    function hevcCodec(type, c) {
        // ISO/IEC 14496-15 annex E: profile space, profile, the compatibility flags bit-reversed, tier and level, then
        // the constraint bytes with the trailing zero ones left off.
        const space = ['', 'A', 'B', 'C'][c[1] >> 6];
        let flags = ((c[2] << 24) >>> 0) + (c[3] << 16) + (c[4] << 8) + c[5];
        let reversed = 0;
        for (let bit = 0; bit < 32; bit += 1) {
            reversed = ((reversed << 1) | (flags & 1)) >>> 0;
            flags >>>= 1;
        }
        let text = type + '.' + space + (c[1] & 0x1f) + '.' + reversed.toString(16) + '.' + ((c[1] & 0x20) ? 'H' : 'L') +
            c[12];
        let last = 11;
        while (last >= 6 && c[last] === 0) last -= 1;
        for (let index = 6; index <= last; index += 1) text += '.' + hex2(c[index]);
        return text;
    }

    function aacCodec(bytes, esds) {
        // ES_Descriptor (3) > DecoderConfigDescriptor (4) > DecoderSpecificInfo (5): the object type and, for AAC, the
        // audio object type of the AudioSpecificConfig. Every descriptor length is a 7-bit varint of up to four bytes.
        let at = esds.start + 4;
        const end = esds.end;
        function descriptor(tag) {
            if (at >= end || bytes[at] !== tag) return -1;
            at += 1;
            let length = 0;
            for (let count = 0; count < 4 && at < end; count += 1) {
                const byte = bytes[at];
                at += 1;
                length = (length << 7) | (byte & 0x7f);
                if ((byte & 0x80) === 0) break;
            }
            return length;
        }
        if (descriptor(3) < 0) return 'mp4a.40.2';
        const flags = bytes[at + 2];
        at += 3;
        if (flags & 0x80) at += 2;
        if (flags & 0x40) at += 1 + bytes[at];
        if (flags & 0x20) at += 2;
        if (descriptor(4) < 0) return 'mp4a.40.2';
        const objectType = bytes[at];
        at += 13;
        if (objectType !== 0x40) return 'mp4a.' + hex2(objectType);
        if (descriptor(5) < 1) return 'mp4a.40.2';
        let audioObject = bytes[at] >> 3;
        if (audioObject === 31 && at + 1 < end) audioObject = 32 + (((bytes[at] & 7) << 3) | (bytes[at + 1] >> 5));
        return 'mp4a.40.' + audioObject;
    }

    function codecOf(bytes, entry) {
        // A visual sample entry's own fields are 78 bytes before its child boxes, an audio one's 28.
        switch (entry.type) {
            case 'avc1':
            case 'avc3': {
                const config = childOf(bytes, entry, 'avcC', 78);
                if (!config || config.end - config.start < 4) return '';
                const c = bytes.subarray(config.start, config.end);
                return entry.type + '.' + hex2(c[1]) + hex2(c[2]) + hex2(c[3]);
            }
            case 'hvc1':
            case 'hev1': {
                const config = childOf(bytes, entry, 'hvcC', 78);
                if (!config || config.end - config.start < 13) return '';
                return hevcCodec(entry.type, bytes.subarray(config.start, config.end));
            }
            case 'av01': {
                const config = childOf(bytes, entry, 'av1C', 78);
                if (!config || config.end - config.start < 3) return '';
                const c = bytes.subarray(config.start, config.end);
                const depth = (c[2] & 0x20) ? 12 : (c[2] & 0x40) ? 10 : 8;
                return 'av01.' + (c[1] >> 5) + '.' + String(c[1] & 0x1f).padStart(2, '0') + ((c[2] & 0x80) ? 'H' : 'M') +
                    '.' + String(depth).padStart(2, '0');
            }
            case 'mp4a': {
                const esds = childOf(bytes, entry, 'esds', 28);
                return esds ? aacCodec(bytes, esds) : 'mp4a.40.2';
            }
            case 'Opus':
                return 'opus';
            case 'fLaC':
                return 'flac';
            default:
                return '';
        }
    }

    function fragmentTypeOf(data) {
        let bytes;
        if (data instanceof Uint8Array) bytes = data;
        else if (data && typeof data.byteLength === 'number') bytes = new Uint8Array(data);
        else return '';
        const moov = readBoxes(bytes, 0, bytes.length).filter(function (box) { return box.type === 'moov'; })[0];
        if (!moov) return '';
        const video = [];
        const audio = [];
        let unnamed = false;
        readBoxes(bytes, moov.start, moov.end).forEach(function (trak) {
            if (trak.type !== 'trak') return;
            const mdia = childOf(bytes, trak, 'mdia');
            const hdlr = mdia && childOf(bytes, mdia, 'hdlr');
            const minf = mdia && childOf(bytes, mdia, 'minf');
            const stbl = minf && childOf(bytes, minf, 'stbl');
            const stsd = stbl && childOf(bytes, stbl, 'stsd');
            if (!hdlr || !stsd || hdlr.end - hdlr.start < 12) return;
            const handler = String.fromCharCode(bytes[hdlr.start + 8], bytes[hdlr.start + 9], bytes[hdlr.start + 10],
                                                bytes[hdlr.start + 11]);
            // The full box's version and flags, then the entry count: the first entry is the track's codec.
            const entry = readBoxes(bytes, stsd.start + 8, stsd.end)[0];
            if (handler !== 'vide' && handler !== 'soun') return;
            const codec = entry ? codecOf(bytes, entry) : '';
            // A picture or sound track this reader cannot name makes the whole type unknown: a buffer opened for the
            // tracks it could name would refuse the first fragment that carries the other one.
            if (codec === '') unnamed = true;
            else if (handler === 'vide') video.push(codec);
            else audio.push(codec);
        });
        if (unnamed || video.length + audio.length === 0) return '';
        return (video.length > 0 ? 'video' : 'audio') + '/mp4; codecs="' + video.concat(audio).join(',') + '"';
    }

    // The buffer arithmetic, kept pure so the node harness pins it: a TimeRanges-like object (length, start(i), end(i))
    // in seconds, which is what a SourceBuffer reports, against the playhead in seconds. Every answer is in milliseconds,
    // the unit the walk and the segment route count in.
    const RANGE_SLACK_S = 0.1;
    // Buffered ends land on the last frame boundary rather than the exact slice millisecond (up to a frame plus audio
    // overlap away from nextMs), so a seek inside an already-buffered range joins the running walk within this window.
    const SEEK_JOIN_MS = 500;

    // The buffered range the playhead is in, as [startMs, endMs], or null when the playhead is in a hole.
    function rangeAt(buffered, seconds) {
        if (!buffered || typeof buffered.length !== 'number') return null;
        for (let index = 0; index < buffered.length; index += 1) {
            const start = buffered.start(index);
            const end = buffered.end(index);
            if (seconds >= start - RANGE_SLACK_S && seconds < end) return [start * 1000, end * 1000];
        }
        return null;
    }

    // How far ahead of the playhead the buffer reaches without a hole: 0 when the playhead is in one.
    function bufferedAheadMs(buffered, seconds) {
        const range = rangeAt(buffered, seconds);
        return range === null ? 0 : Math.max(0, range[1] - seconds * 1000);
    }

    // The part of the buffer far enough behind the playhead to give back, in seconds - what SourceBuffer.remove takes -
    // or null when there is none.
    function trimWindow(buffered, seconds, keepBehindMs) {
        if (!buffered || buffered.length === 0) return null;
        const start = buffered.start(0);
        const cut = seconds - keepBehindMs / 1000;
        return cut > start ? [start, cut] : null;
    }

    // How long a piece may be so that it weighs about PIECE_BYTES, for media of `bytesPerMs`.
    function pieceFor(bytesPerMs) {
        if (!Number.isFinite(bytesPerMs) || bytesPerMs <= 0) return PIECE_MS;
        return Math.min(PIECE_MS, Math.max(COMFORT_MS, Math.round(PIECE_BYTES / bytesPerMs)));
    }

    // What a seek to `targetMs` means for a walk whose next piece begins at `nextMs`: a target inside a buffered range
    // continues from that range's end, a target in a hole restarts the walk there.
    function seekPlan(buffered, targetMs, nextMs) {
        const range = rangeAt(buffered, targetMs / 1000);
        if (range !== null) {
            return {
                restart: range[1] < nextMs - SEEK_JOIN_MS || range[1] > nextMs + SEEK_JOIN_MS,
                nextMs: Math.round(range[1])
            };
        }
        return { restart: true, nextMs: Math.round(Math.max(0, targetMs)) };
    }

    // What this browser can do with one file. `mode` is "native" (the media route plays it), "mse" (the segment route
    // does, with `fragment` as the SourceBuffer type) or "none" (neither: the page offers the file to the person's own
    // player and says why). `preferSegments` is the page asking for the fragmented path even when the container is
    // playable: only a segment carries a chosen audio track, so a lightbox whose switcher was used has to walk pieces.
    function decide(options) {
        const settings = options && typeof options === 'object' ? options : {};
        const container = typeof settings.container === 'string' ? settings.container : '';
        const name = typeof settings.name === 'string' ? settings.name : '';
        const mime = mimeOf(container, name);
        const nativeOk = mime !== '' ? ask(mime, settings.canPlayType) : false;
        let fragment = '';
        if (typeof settings.isTypeSupported === 'function') {
            for (let index = 0; index < CANDIDATE_TYPES.length; index += 1) {
                if (ask(CANDIDATE_TYPES[index], settings.isTypeSupported)) {
                    fragment = CANDIDATE_TYPES[index];
                    break;
                }
            }
        }
        if (fragment !== '' && (nativeOk === false || settings.preferSegments === true)) {
            return { mode: 'mse', mime: mime, fragment: fragment, native: false };
        }
        if (nativeOk) return { mode: 'native', mime: mime, fragment: fragment, native: true };
        if (fragment !== '') return { mode: 'mse', mime: mime, fragment: fragment, native: false };
        return { mode: 'none', mime: mime, fragment: '', native: false };
    }

    // The decision for a real <video> element, from what the browser reports right now.
    function capabilities(video) {
        const canPlayType = video && typeof video.canPlayType === 'function' ? video.canPlayType.bind(video) : null;
        const source = typeof window !== 'undefined' && typeof window.MediaSource === 'function' ? window.MediaSource
                                                                                               : null;
        const isTypeSupported = source && typeof source.isTypeSupported === 'function'
            ? source.isTypeSupported.bind(source)
            : null;
        return { canPlayType: canPlayType, isTypeSupported: isTypeSupported };
    }

    function fragmentSupported() {
        const caps = capabilities(null);
        return decide({ container: '', name: '', canPlayType: null, isTypeSupported: caps.isTypeSupported }).mode;
    }

    // One player for one <video>. `options` carries the two addresses (mediaUrl and a segmentUrl(start, end, index) the
    // page builds from the route's parameters), the duration the probe reported, the position the walk starts at when
    // the page re-opens it (`startMs`, which is how an audio track is changed without losing the playhead) and two
    // callbacks: `onFailed` once, with the reason the file cannot be played here, and `onTransport` for "native" or "mse".
    function create(video, options) {
        const settings = options && typeof options === 'object' ? options : {};
        const choice = decide({
            container: settings.container,
            name: settings.name,
            preferSegments: settings.preferSegments === true,
            canPlayType: video && typeof video.canPlayType === 'function' ? video.canPlayType.bind(video) : null,
            isTypeSupported: capabilities(null).isTypeSupported
        });
        let stopped = false;
        let source = null;
        let buffer = null;
        let objectUrl = '';
        const askedMs = Number(settings.startMs);
        let nextMs = Number.isFinite(askedMs) && askedMs > 0 ? askedMs : 0;
        // Where the playhead goes once the first piece is in: the position a re-opened walk (a track change) resumes
        // at. A <video> fed by Media Source starts at 0, so the walk alone would leave the picture there.
        let resumeMs = nextMs;
        // The weight of a millisecond as the last piece showed it; before one, the whole file's average.
        let weight = 0;
        // What a refused piece leaves as the longest one worth asking for; it grows again with every piece that came.
        let ceilingMs = PIECE_MS;
        // A piece the browser had no room for yet, kept until the playhead has moved on.
        let held = null;
        let initDone = false;
        let busy = false;
        let failed = false;
        // The walk's generation: a seek that moves the walk starts a new one, and a piece fetched for an older one is
        // dropped rather than appended or counted, so a slow fetch cannot move nextMs back over the seek.
        let walk = 0;

        // The probe is what knows a file's duration, and it answers after this player exists, so the duration is state
        // rather than a fixed option: the segments are asked for once it is known.
        let probedMs = 0;

        function mediaDuration() {
            if (probedMs > 0) return probedMs;
            const reported = Number(settings.durationMs);
            if (Number.isFinite(reported) && reported > 0) return reported;
            const duration = Number(video.duration);
            return Number.isFinite(duration) && duration > 0 ? duration * 1000 : 0;
        }

        // SourceBuffer ranges are in seconds and this walk counts milliseconds; the helpers above own the conversion.
        function bufferedAhead() {
            return buffer ? bufferedAheadMs(buffer.buffered, video.currentTime) : 0;
        }

        function pieceMs() {
            const average = Number(settings.sizeBytes) / mediaDuration();
            return Math.min(ceilingMs, pieceFor(weight > 0 ? weight : average));
        }

        function trim(keepBehindMs) {
            if (!buffer || buffer.updating) return Promise.resolve();
            const span = trimWindow(buffer.buffered, video.currentTime, keepBehindMs);
            if (span === null) return Promise.resolve();
            return new Promise(function (resolve) {
                const done = function () {
                    buffer.removeEventListener('updateend', done);
                    resolve();
                };
                try {
                    buffer.addEventListener('updateend', done);
                    buffer.remove(span[0], span[1]);
                } catch (error) {
                    // A removal the implementation refuses only costs memory, never the picture.
                    buffer.removeEventListener('updateend', done);
                    resolve();
                }
            });
        }

        // The last piece is in: the source says so, which is what lets the element reach "ended" instead of waiting
        // for media that does not exist. An append after a seek back re-opens the source on its own.
        function finish() {
            if (!source || source.readyState !== 'open' || !buffer || buffer.updating) return;
            try {
                source.endOfStream();
            } catch (error) {
                // A source that cannot end now ends with the next piece's walk.
            }
        }

        function resume() {
            if (resumeMs <= 0) return;
            const target = resumeMs / 1000;
            resumeMs = 0;
            try {
                video.currentTime = target;
            } catch (error) {
                // An element without metadata yet takes the position with the next piece.
            }
        }

        function stop(text) {
            if (stopped) return;
            stopped = true;
            failed = true;
            if (typeof settings.onFailed === 'function') settings.onFailed(text);
        }

        // A browser that has the container and the sound but not the picture's codec plays a black frame without an
        // error: a file that holds a picture and shows none is one it cannot play.
        let holdsPicture = false;
        function checkPicture() {
            if (!holdsPicture || video.readyState < 2 || video.videoWidth !== 0) return;
            stop('This browser cannot decode the picture of this recording.');
        }

        async function fetchSegment(startMs, endMs, index) {
            const url = settings.segmentUrl(startMs, endMs, index);
            let response;
            try {
                response = await fetch(url, { credentials: 'same-origin', cache: 'no-store' });
            } catch (error) {
                throw new Error('Capture Engine is not answering.');
            }
            if (!response.ok) {
                let sentence = '';
                let code = '';
                try {
                    const payload = await response.json();
                    if (payload && typeof payload.message === 'string') sentence = payload.message;
                    if (payload && typeof payload.error === 'string') code = payload.error;
                } catch (error) {
                    sentence = '';
                }
                const refusal = new Error(sentence === '' ? 'Could not load the next video segment.' : sentence);
                refusal.status = response.status;
                refusal.code = code;
                throw refusal;
            }
            return response.arrayBuffer();
        }

        // Resolves to false when the browser has no room for the piece, which is a reason to wait and not a failure.
        function append(bytes) {
            return new Promise(function (resolve, reject) {
                const onUpdate = function () {
                    buffer.removeEventListener('updateend', onUpdate);
                    buffer.removeEventListener('error', onError);
                    resolve(true);
                };
                const onError = function () {
                    buffer.removeEventListener('updateend', onUpdate);
                    buffer.removeEventListener('error', onError);
                    reject(new Error('This browser could not decode the recording.'));
                };
                buffer.addEventListener('updateend', onUpdate);
                buffer.addEventListener('error', onError);
                try {
                    buffer.appendBuffer(bytes);
                } catch (error) {
                    buffer.removeEventListener('updateend', onUpdate);
                    buffer.removeEventListener('error', onError);
                    if (error && error.name === 'QuotaExceededError') resolve(false);
                    else reject(new Error('This browser could not decode the recording.'));
                }
            });
        }

        // The init segment names the codecs the SourceBuffer is opened for, so it is fetched before the buffer exists.
        async function openBuffer(duration) {
            const head = Math.min(duration, nextMs + pieceMs());
            const init = await fetchSegment(nextMs, head, 0);
            const type = fragmentTypeOf(init);
            const supported = type !== '' && window.MediaSource && typeof window.MediaSource.isTypeSupported === 'function'
                ? window.MediaSource.isTypeSupported(type) : false;
            if (!supported) throw new Error('This browser cannot decode the codecs this recording holds.');
            if (stopped || !source || source.readyState !== 'open') return false;
            buffer = source.addSourceBuffer(type);
            // The pieces say nothing about what follows them, so the recording's length is this player's to name: without
            // it the element knows only what is buffered, and its seek bar ends there.
            source.duration = duration / 1000;
            await append(init);
            return true;
        }

        async function pump() {
            if (stopped || busy || failed || !source) return;
            // The buffer is opened inside `sourceopen`'s turn or after it, never before: the source has to be attached.
            if (!initDone && source.readyState !== 'open') return;
            const duration = mediaDuration();
            if (duration <= 0) return;
            if (nextMs >= duration) {
                finish();
                return;
            }
            if (initDone && bufferedAhead() >= AHEAD_MS) return;
            busy = true;
            const generation = walk;
            try {
                if (!initDone) {
                    if (!(await openBuffer(duration))) return;
                    initDone = true;
                }
                while (!stopped && generation === walk && nextMs < duration && bufferedAhead() < AHEAD_MS) {
                    const asked = pieceMs();
                    let piece = held !== null && held.walk === walk ? held : null;
                    held = null;
                    if (piece === null) {
                        const end = Math.min(duration, nextMs + asked);
                        try {
                            piece = { walk: walk, end: end, bytes: await fetchSegment(nextMs, end, 1) };
                        } catch (error) {
                            // Only a piece refused for exceeding the agent's byte cap benefits from a finer split: halve
                            // it and ask for the same position again. Every other refusal or failure stops at once.
                            if (error.status !== 422 || error.code !== 'segment_too_large') throw error;
                            if (asked <= MIN_PIECE_MS) throw new Error(TOO_HEAVY);
                            ceilingMs = Math.max(MIN_PIECE_MS, Math.floor(asked / 2));
                            continue;
                        }
                        weight = piece.bytes.byteLength / (end - nextMs);
                    }
                    if (stopped || generation !== walk) break;
                    if (!(await append(piece.bytes))) {
                        if (stopped || generation !== walk) break;
                        // No room. The browser gives back what already played on its own, and it alone knows where the
                        // group of pictures on screen begins: a removal that ends inside it would take the picture
                        // away. So the piece waits for the playhead, which asks again with every step (timeupdate);
                        // with nothing left to play, waiting would be for ever.
                        if (bufferedAhead() > STALLED_MS) {
                            held = piece;
                            break;
                        }
                        if (asked <= MIN_PIECE_MS) throw new Error(TOO_HEAVY);
                        ceilingMs = Math.max(MIN_PIECE_MS, Math.floor(asked / 2));
                        continue;
                    }
                    if (generation !== walk) break;
                    ceilingMs = Math.min(PIECE_MS, ceilingMs * 2);
                    nextMs = piece.end;
                    resume();
                    await trim(KEEP_BEHIND_MS);
                }
                if (!stopped && generation === walk && nextMs >= duration) finish();
                // The first pieces are in: from here the person's own play press starts the picture, because a page
                // that pressed it would be autoplaying a recording nobody asked to hear.
            } catch (error) {
                stop(error && typeof error.message === 'string' ? error.message
                                                                : 'Could not stream this recording in the browser.');
            } finally {
                busy = false;
                // A seek during this walk moved it: the new one starts as soon as this one let go.
                if (!stopped && generation !== walk) pump();
            }
        }

        function startMse() {
            if (typeof window === 'undefined' || typeof window.MediaSource !== 'function') {
                stop('This browser cannot play that container.');
                return;
            }
            source = new window.MediaSource();
            objectUrl = URL.createObjectURL(source);
            video.src = objectUrl;
            source.addEventListener('sourceopen', function () {
                if (stopped || initDone || busy)
                    return;
                pump();
            });
        }

        function startNative() {
            video.src = settings.mediaUrl;
            // The container is one the browser claims, so a failure here is the codec inside it: the segments are the
            // second answer, and only when this browser has a fragment type it accepts.
            video.addEventListener('error', function () {
                if (stopped || fellBack || transport !== 'native') return;
                fellBack = true;
                if (choice.fragment === '') {
                    stop('This browser cannot decode the codecs this recording holds.');
                    return;
                }
                transport = 'mse';
                if (typeof settings.onTransport === 'function') settings.onTransport(transport);
                startMse();
            });
        }

        let transport = choice.mode === 'mse' ? 'mse' : 'native';
        let fellBack = false;
        if (choice.mode === 'native') {
            startNative();
        } else if (choice.mode === 'mse') {
            startMse();
        } else {
            stop('This browser cannot play that container.');
        }

        video.addEventListener('loadeddata', checkPicture);
        // A fragment the decoder refuses after it was accepted ends here; a native file falls back first (startNative).
        video.addEventListener('error', function () {
            if (transport === 'mse' && video.error) stop('This browser could not decode this recording.');
        });
        video.addEventListener('timeupdate', pump);
        video.addEventListener('progress', pump);
        video.addEventListener('waiting', pump);
        video.addEventListener('seeking', function () {
            if (transport !== 'mse' || stopped || !initDone || !buffer) return;
            // A seek inside a buffered range continues the walk from that range's end; one into a hole restarts it at
            // the target. Either way a walk in flight is superseded rather than waited for, and the segments carry the
            // recording's own times, so the init segment the buffer already holds stays valid.
            const plan = seekPlan(buffer.buffered, Math.max(0, video.currentTime * 1000), nextMs);
            if (!plan.restart) return;
            walk += 1;
            nextMs = plan.nextMs;
            ceilingMs = PIECE_MS;
            // What the last piece weighed says nothing about the place the seek went to.
            weight = 0;
            held = null;
            pump();
        });

        return {
            decision: choice,
            transport: function () {
                return transport;
            },
            // What the probe reported for this file: its duration, which is what lets the segment walk begin, and whether
            // it holds a picture. A file without a duration has no first piece, so the walk could only wait for ever.
            setFacts: function (ms, picture) {
                holdsPicture = picture === true;
                const value = Number(ms);
                if (Number.isFinite(value) && value > 0) {
                    probedMs = value;
                    pump();
                } else if (transport === 'mse' && mediaDuration() <= 0) {
                    stop('This recording does not say how long it is, so it cannot be played in pieces.');
                }
                checkPicture();
            },
            // The probe failed: a walk that still waits for its answer ends with the reason instead of loading for ever.
            giveUp: function (text) {
                if (transport === 'mse' && !initDone && mediaDuration() <= 0) stop(text);
            },
            start: function () {
                const started = video.play();
                if (started && typeof started.catch === 'function') started.catch(function () {});
            },
            destroy: function () {
                stopped = true;
                if (objectUrl !== '') {
                    try {
                        URL.revokeObjectURL(objectUrl);
                    } catch (error) {
                        // A revoked or unknown URL only costs a garbage collection.
                    }
                    objectUrl = '';
                }
                if (buffer) {
                    try {
                        buffer = null;
                        if (source && source.readyState === 'open') source.endOfStream();
                    } catch (error) {
                        // A source that already ended is the state this teardown wants.
                    }
                }
                source = null;
                video.removeAttribute('src');
                try {
                    video.load();
                } catch (error) {
                    // An element that is already detached has nothing to unload.
                }
            }
        };
    }

    ce.player = {
        decide: decide,
        mimeOf: mimeOf,
        candidateTypes: CANDIDATE_TYPES,
        // Whether any fragmented type is supported at all, for a page that wants to say what this browser can do before a
        // file is opened: "mse" or "none" (there is no file to ask about yet, so the container question waits).
        fragmentsSupported: fragmentSupported,
        fragmentTypeOf: fragmentTypeOf,
        bufferedAheadMs: bufferedAheadMs,
        trimWindow: trimWindow,
        seekPlan: seekPlan,
        create: create
    };
}(window.ce = window.ce || {}));
