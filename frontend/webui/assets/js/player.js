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
//                playhead, so a two-hour recording is watched in the pieces it needs rather than held in memory.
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
    // callbacks: `onState` for a sentence the page can show beside the picture and `onTransport` for "native" or "mse".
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
        let pieceMs = PIECE_MS;
        let initDone = false;
        let busy = false;
        let failed = false;

        function report(text) {
            if (typeof settings.onState === 'function') settings.onState(text);
        }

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

        function bufferedAhead() {
            if (!buffer || buffer.buffered.length === 0) return 0;
            return buffer.buffered.end(buffer.buffered.length - 1) - video.currentTime * 1000;
        }

        function trim() {
            if (!buffer || buffer.buffered.length === 0 || video.currentTime * 1000 < KEEP_BEHIND_MS) return;
            const start = buffer.buffered.start(0);
            const cut = video.currentTime * 1000 - KEEP_BEHIND_MS;
            if (cut > start && !buffer.updating) {
                try {
                    buffer.remove(start, cut);
                } catch (error) {
                    // A removal the implementation refuses only costs memory, never the picture.
                }
            }
        }

        function stop(text) {
            if (stopped) return;
            stopped = true;
            failed = true;
            report(text);
        }

        async function fetchSegment(startMs, endMs, index) {
            const url = settings.segmentUrl(startMs, endMs, index);
            let response;
            try {
                response = await fetch(url, { credentials: 'same-origin', cache: 'no-store' });
            } catch (error) {
                throw new Error('CaptureEngine is not answering.');
            }
            if (!response.ok) {
                let sentence = '';
                try {
                    const payload = await response.json();
                    if (payload && typeof payload.message === 'string') sentence = payload.message;
                } catch (error) {
                    sentence = '';
                }
                const refusal = new Error(sentence === '' ? 'The recording could not be read in pieces.' : sentence);
                refusal.status = response.status;
                throw refusal;
            }
            return response.arrayBuffer();
        }

        function append(bytes) {
            return new Promise(function (resolve, reject) {
                const onUpdate = function () {
                    buffer.removeEventListener('updateend', onUpdate);
                    buffer.removeEventListener('error', onError);
                    resolve();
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
                    reject(new Error('This browser could not decode the recording.'));
                }
            });
        }

        async function pump() {
            if (stopped || busy || failed || !buffer) return;
            const duration = mediaDuration();
            if (duration <= 0 || nextMs >= duration) return;
            if (bufferedAhead() >= AHEAD_MS) return;
            busy = true;
            try {
                if (!initDone) {
                    const head = Math.min(duration, Math.max(nextMs + pieceMs, nextMs + 1));
                    await append(await fetchSegment(nextMs, head, 0));
                    initDone = true;
                }
                while (!stopped && nextMs < duration && bufferedAhead() < AHEAD_MS) {
                    const end = Math.min(duration, nextMs + pieceMs);
                    try {
                        await append(await fetchSegment(nextMs, end, 1));
                    } catch (error) {
                        // The agent refuses a piece over its own segment bound with the number in its sentence, and the
                        // answer it names is a finer split: halve the piece and ask for the same position again.
                        if (error.status === 422 || error.status === 502) {
                            if (pieceMs <= MIN_PIECE_MS) throw error;
                            pieceMs = Math.max(MIN_PIECE_MS, Math.floor(pieceMs / 2));
                            continue;
                        }
                        throw error;
                    }
                    nextMs = end;
                    trim();
                }
                // The first pieces are in: from here the person's own play press starts the picture, because a page
                // that pressed it would be autoplaying a recording nobody asked to hear.
            } catch (error) {
                stop(error && typeof error.message === 'string' ? error.message
                                                                : 'The recording could not be played in pieces.');
            } finally {
                busy = false;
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
                if (stopped)
                    return;
                try {
                    buffer = source.addSourceBuffer(choice.fragment);
                } catch (error) {
                    stop('This browser cannot decode the codecs this recording holds.');
                    return;
                }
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

        video.addEventListener('timeupdate', pump);
        video.addEventListener('progress', pump);
        video.addEventListener('seeking', function () {
            if (transport !== 'mse' || stopped) return;
            // A seek into a part this buffer does not hold restarts the append at the new position: the segments carry
            // their own timestamps, and re-appending a range the buffer already holds is what a SourceBuffer refuses.
            const target = Math.max(0, video.currentTime * 1000);
            if (target >= nextMs - AHEAD_MS || target <= nextMs - KEEP_BEHIND_MS) {
                nextMs = target;
                initDone = false;
                pump();
            }
        });

        return {
            decision: choice,
            transport: function () {
                return transport;
            },
            // The duration the probe reported for this file, which is what lets the segment walk begin.
            setDuration: function (ms) {
                const value = Number(ms);
                if (!Number.isFinite(value) || value <= 0) return;
                probedMs = value;
                pump();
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
        create: create
    };
}(window.ce = window.ce || {}));
