// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Live replay buffer footprint estimator card for the Recording -> Replay buffer tab.
//
// Reads the current draft values from ce.store (clip length, storage medium, memory/disk caps, video bitrate/rate
// control, and audio codec/bitrate) and renders an honest estimate of the memory or disk space the ring buffer will
// occupy, flagging when the estimate exceeds an explicit cap.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const fmt = ce.format;

    const STORE_KINDS = ['edit', 'scope', 'reload', 'apply', 'import'];
    const QUALITY_MODES = ['CQ', 'CQP', 'ICQ'];
    const OVERHEAD_FACTOR = 1.05;

    function readValue(key) {
        if (!ce.store || typeof ce.store.value !== 'function') return '';
        const raw = ce.store.value(key);
        return raw === null || raw === undefined ? '' : String(raw).trim();
    }

    function readBool(key, fallback) {
        const text = readValue(key).toLowerCase();
        if (text === 'true' || text === '1' || text === 'yes' || text === 'on') return true;
        if (text === 'false' || text === '0' || text === 'no' || text === 'off') return false;
        return fallback;
    }

    // Parses video bitrate strings like "125Mbps", "50M", "20000kbps", "50000k", or raw bits/second.
    function parseBitrateBps(raw) {
        if (typeof raw !== 'string') return null;
        const text = raw.trim().toLowerCase().replace(/\s+/g, '');
        if (text === '') return null;
        const match = /^([0-9]+(?:\.[0-9]+)?)(mbps|mb\/s|m|kbps|kb\/s|k|bps|b\/s)?$/.exec(text);
        if (!match) return null;
        const value = Number(match[1]);
        if (!Number.isFinite(value) || value <= 0) return null;
        const unit = match[2] || '';
        if (unit === 'mbps' || unit === 'mb/s' || unit === 'm') return value * 1000000;
        if (unit === 'kbps' || unit === 'kb/s' || unit === 'k') return value * 1000;
        return value;
    }

    function parseCapMb(raw) {
        const text = (raw || '').trim().toLowerCase();
        if (text === '' || text === 'auto') return { kind: 'auto', mb: 0 };
        const parsed = Number(text);
        if (!Number.isFinite(parsed) || parsed < 0) return { kind: 'auto', mb: 0 };
        if (parsed === 0) return { kind: 'unlimited', mb: 0 };
        return { kind: 'fixed', mb: parsed };
    }

    function estimateAudioBps() {
        let streams = 0;
        if (readBool('SystemAudio.enabled', true)) streams += 1;
        if (readBool('Microphone.enabled', false)) streams += 1;
        if (streams === 0) return { bps: 0, lossless: false };
        const codec = readValue('Audio.codec').toLowerCase();
        if (codec === 'pcm') return { bps: 2304000 * streams, lossless: true };
        if (codec === 'flac' || codec === 'alac') return { bps: 1200000 * streams, lossless: true };
        const kbps = Number(readValue('Audio.bitrate'));
        const rate = Number.isFinite(kbps) && kbps > 0 ? kbps * 1000 : 320000;
        return { bps: rate * streams, lossless: false };
    }

    function stat(label) {
        const value = dom.el('span', { class: 'stat__value', text: fmt.DASH });
        return {
            root: dom.el('div', { class: 'stat' }, [
                dom.el('span', { class: 'stat__label', text: label }),
                value
            ]),
            set: function (next) {
                dom.set(value, next);
            }
        };
    }

    function mount() {
        const footprint = stat('Estimated footprint');
        const medium = stat('Storage');
        const limit = stat('Configured limit');
        const note = dom.el('p', { class: 'card__hint' });
        const warning = dom.el('p', { class: 'replay-estimate__warn', hidden: true });

        const node = dom.el('div', { class: 'replay-estimate' }, [
            dom.el('div', { class: 'stats' }, [footprint.root, medium.root, limit.root]),
            warning,
            note
        ]);

        function update() {
            const duration = Number(readValue('ReplayBuffer.duration_seconds'));
            const storage = readValue('ReplayBuffer.storage').toLowerCase() === 'disk' ? 'disk' : 'ram';
            const storageWord = storage === 'disk' ? 'Disk' : 'Memory';
            const cap = parseCapMb(readValue(storage === 'disk' ? 'ReplayBuffer.max_disk_mb' : 'ReplayBuffer.max_memory_mb'));
            const rateControl = readValue('Video.rate_control').toUpperCase();
            const qualityDriven = QUALITY_MODES.indexOf(rateControl) >= 0;
            const bitrateBps = parseBitrateBps(readValue('Video.bitrate'));
            const maxBitrateBps = parseBitrateBps(readValue('Video.max_bitrate'));
            const videoBps = qualityDriven ? (maxBitrateBps || bitrateBps) : bitrateBps;
            const audio = estimateAudioBps();

            medium.set(storageWord);
            if (cap.kind === 'auto') {
                limit.set('Automatic');
            } else if (cap.kind === 'unlimited') {
                limit.set('No limit');
            } else {
                limit.set(fmt.bytes(cap.mb * 1000000));
            }

            if (!Number.isFinite(duration) || duration <= 0 || videoBps === null) {
                footprint.set(fmt.DASH);
                dom.show(warning, false);
                note.textContent = 'Set a clip length and video bitrate to estimate the replay buffer footprint.';
                return;
            }

            const totalBps = videoBps + audio.bps;
            const bytes = ((totalBps / 8) * duration) * OVERHEAD_FACTOR;
            const prefix = qualityDriven ? (maxBitrateBps ? 'Up to ~' : '~') : '~';
            footprint.set(prefix + fmt.bytes(bytes));

            const capBytes = cap.mb * 1000000;
            const overCap = cap.kind === 'fixed' && bytes > capBytes;
            dom.show(warning, overCap);
            if (overCap) {
                warning.textContent = 'This estimate exceeds your ' + fmt.bytes(capBytes) + ' ' +
                    storageWord.toLowerCase() + ' limit. Capture Engine will drop older seconds once the limit is reached.';
            }

            const videoLabel = fmt.bitrate(videoBps / 1000);
            if (qualityDriven) {
                note.textContent = 'Quality-based rate control (' + rateControl +
                    ') varies with scene detail; this uses ' + videoLabel +
                    (maxBitrateBps ? ' maximum bitrate' : ' target bitrate') + ' over ' + Math.round(duration) +
                    ' seconds plus audio and container overhead.';
            } else {
                note.textContent = 'Estimated from ' + videoLabel + ' video over ' + Math.round(duration) +
                    ' seconds plus audio' + (audio.lossless ? ' (approximate for lossless audio)' : '') +
                    ' and 5% container overhead.';
            }
        }

        const offStore = ce.store && typeof ce.store.subscribe === 'function'
            ? ce.store.subscribe(function (kind) {
                if (STORE_KINDS.indexOf(kind) >= 0) update();
            })
            : function () {};

        update();

        return {
            node: node,
            destroy: function () {
                offStore();
            }
        };
    }

    ce.cards.register('replay_estimator', { pane: false, build: mount });
}(window.ce = window.ce || {}));
