// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Home page's summary of what a recording will be: the video recipe, where it is saved and for how long the space
// lasts, the replay buffer and the hotkeys - each one line that links to the settings tab it comes from.
//
// Every value is the settings editor's own reading (ce.store.value, so an unsaved draft already shows) worded through
// the layout's `value_labels`, the same words the settings rows show. The free space is the status payload's
// `output.freeBytes`; the time it lasts uses the average bitrate of the running recording once there is enough of it and
// the configured one otherwise, and a bitrate this page cannot read (a quality-driven mode, an unknown unit) gives no estimate rather than
// a guessed one.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const fmt = ce.format;

    const TRUE_WORDS = ['true', '1', 'yes', 'on'];
    const UNIT_KBPS = Object.freeze({ k: 1, m: 1000, g: 1000000 });

    function setting(key) {
        if (!ce.store || typeof ce.store.value !== 'function') return '';
        const value = ce.store.value(key);
        return value === null || value === undefined ? '' : String(value).trim();
    }

    // The words the settings row shows for a value, or the value itself.
    function worded(key, value) {
        const row = ce.store && typeof ce.store.rowFor === 'function' ? ce.store.rowFor(key) : null;
        const labels = row && row.value_labels && typeof row.value_labels === 'object' ? row.value_labels : null;
        if (labels && Object.prototype.hasOwnProperty.call(labels, value)) return labels[value];
        return value;
    }

    // "75Mbps" -> 75000; "8000kbps" -> 8000. A bare number or another unit is not read: the page would have to guess.
    function bitrateKbps(text) {
        const match = /^([0-9]+(?:\.[0-9]+)?)\s*([kmg])(?:bps|b\/s)$/i.exec(text);
        if (!match) return null;
        const value = Number(match[1]) * UNIT_KBPS[match[2].toLowerCase()];
        return Number.isFinite(value) && value > 0 ? value : null;
    }

    function bitrateText(text) {
        const match = /^([0-9]+(?:\.[0-9]+)?)\s*([kmg])(?:bps|b\/s)$/i.exec(text);
        if (!match) return text;
        return match[1] + ' ' + match[2].toUpperCase().replace('K', 'k') + 'bps';
    }

    // An estimate in the one unit a person plans with: minutes, then hours, then days.
    function timeLeft(seconds) {
        if (!Number.isFinite(seconds) || seconds < 0) return fmt.DASH;
        const count = function (value, word) { return value + ' ' + word + (value === 1 ? '' : 's'); };
        if (seconds < 60) return 'less than a minute';
        const minutes = Math.round(seconds / 60);
        if (minutes < 120) return count(minutes, 'minute');
        const hours = Math.round(minutes / 60);
        if (hours < 48) return count(hours, 'hour');
        const days = Math.round(hours / 24);
        return days > 99 ? 'more than 99 days' : count(days, 'day');
    }

    function seconds(text) {
        const value = Number(text);
        if (!Number.isFinite(value) || value <= 0) return '';
        if (value < 120) return Math.round(value) + ' s';
        return Math.round(value / 60) + ' min';
    }

    function join(parts) {
        return parts.filter(function (part) {
            return typeof part === 'string' && part !== '';
        }).join(' · ');
    }

    function hotkeyText(key) {
        return ce.chrome && typeof ce.chrome.hotkeyText === 'function' ? ce.chrome.hotkeyText(key) : '';
    }

    // One line ---------------------------------------------------------------------------------------------------

    function item(icon, href) {
        const key = dom.el('span', { class: 'recipe__key' });
        const value = dom.el('span', { class: 'recipe__value' });
        const root = dom.el('a', { class: 'recipe__item', attrs: { href: href } }, [
            dom.el('span', { class: 'recipe__icon' }, [ce.icons.create(icon)]),
            dom.el('span', { class: 'recipe__words' }, [key, value]),
            ce.icons.create('chevron')
        ]);
        return {
            root: root,
            set: function (keyText, valueText) {
                key.textContent = keyText;
                dom.set(value, valueText);
            }
        };
    }

    function build() {
        const lines = {
            video: item('film', '#recording/capture'),
            audio: item('audio', '#audio/sources'),
            output: item('hdd', '#recording/capture'),
            replay: item('replay', '#recording/replay'),
            keys: item('keyboard', '#settings/hotkeys')
        };
        const root = dom.el('div', { class: 'recipe', attrs: { 'aria-label': 'What a recording will be' } }, [
            lines.video.root, lines.audio.root, lines.output.root, lines.replay.root, lines.keys.root
        ]);
        // `room` is the estimate on screen, kept between two readings (steadyTime).
        return { root: root, lines: lines, room: { seconds: null, basis: '' } };
    }

    // How long the space lasts, in seconds, or null when a reading is missing.
    function secondsLeft(freeBytes, kbps) {
        if (!Number.isFinite(freeBytes) || freeBytes <= 0 || !Number.isFinite(kbps) || kbps <= 0) return null;
        return Math.floor((freeBytes * 8) / (kbps * 1000));
    }

    // The bitrate the estimate uses. A video's bitrate follows the picture, so the rate of the last second makes the
    // estimate jump; the average of the file so far settles, and until there is enough of it the configured one counts.
    const ENOUGH_MS = 10000;
    function expectedKbps(recording, configured) {
        // Neither the buffer nor a stream says how fast a recording fills the disk.
        const file = recording.mode !== 'replay_buffer' && recording.mode !== 'stream';
        const average = file && recording.elapsedMs >= ENOUGH_MS && recording.bytes > 0
            ? (recording.bytes * 8) / recording.elapsedMs : 0;
        return average > 0 ? { kbps: average, basis: 'measured' } : { kbps: configured, basis: 'configured' };
    }

    // Keeps the shown estimate until a new one is far enough from it to be news: it is an "about", and one that changes
    // with every reading cannot be read.
    const NEWS = 0.1;
    function steadyTime(room, next, basis) {
        if (next === null || room.seconds === null || room.basis !== basis ||
            Math.abs(next - room.seconds) > room.seconds * NEWS) {
            room.seconds = next;
            room.basis = basis;
        }
        return room.seconds;
    }

    // "AAC 320 kbps · system audio + microphone".
    function audioText() {
        const codec = setting('Audio.codec');
        const lossy = codec === 'aac' || codec === 'opus';
        const rate = setting('Audio.bitrate');
        const sources = [['SystemAudio.enabled', 'system audio'], ['Microphone.enabled', 'microphone']].filter(function (one) {
            return TRUE_WORDS.indexOf(setting(one[0]).toLowerCase()) >= 0;
        }).map(function (one) { return one[1]; });
        return join([
            worded('Audio.codec', codec) + (lossy && rate !== '' ? ' ' + rate + ' kbps' : ''),
            sources.join(' + ')
        ]);
    }

    function render(summary, status) {
        const lines = summary.lines;
        const depth = setting('Video.bit_depth');
        const fps = setting('Video.fps');
        const bitrate = setting('Video.bitrate');
        const encoder = setting('Video.encoder');
        const named = worded('Video.encoder', encoder);
        lines.video.set('Video', join([
            ce.devices && typeof ce.devices.encoderLabel === 'function' ? ce.devices.encoderLabel(encoder, named) : named,
            fps !== '' ? fps + ' fps' : '',
            bitrate !== '' && bitrate !== '0' ? bitrateText(bitrate) : '',
            depth !== '' && depth !== 'auto' ? worded('Video.bit_depth', depth) : '',
            worded('Output.container', setting('Output.container'))
        ]));

        const recording = status && status.recording ? status.recording : {};
        const output = status && status.output ? status.output : {};
        const expected = expectedKbps(recording, bitrateKbps(bitrate));
        const time = steadyTime(summary.room, secondsLeft(output.freeBytes, expected.kbps), expected.basis);
        const left = time === null ? fmt.DASH : timeLeft(time);
        // Settings that could not be read leave a word rather than a dash, as the folder's line does.
        lines.audio.set('Audio', audioText() || 'Default sources');
        const folder = setting('Output.output_dir');
        const room = join([
            fmt.bytes(output.freeBytes) !== fmt.DASH ? fmt.bytes(output.freeBytes) + ' free' : '',
            left !== fmt.DASH ? (/^[0-9]/.test(left) ? 'about ' : '') + left + ' of video' : ''
        ]);
        // Free space nobody measured leaves the folder itself as the line's value instead of a dash.
        if (room !== '') lines.output.set(folder !== '' ? 'Saving to ' + folder : 'Recordings folder', room);
        else lines.output.set('Recordings folder', folder !== '' ? folder : 'Default folder');

        const length = seconds(setting('ReplayBuffer.duration_seconds'));
        const always = setting('ReplayBuffer.auto_start') === 'true';
        const toggle = hotkeyText('Hotkeys.toggle_replay');
        lines.replay.set('Replay buffer', always
            ? join(['Always running', length !== '' ? 'keeps the last ' + length : ''])
            : join(['Off', toggle !== '' ? toggle + ' turns it on' : 'turn it on in its settings']));

        const keys = [
            ['Record', 'Hotkeys.start_stop'],
            ['Screenshot', 'Hotkeys.screenshot'],
            ['Save replay', 'Hotkeys.save_replay'],
            ['Overlay', 'Hotkeys.toggle_overlay'],
            ['Stream', 'Hotkeys.stream']
        ].map(function (entry) {
            const text = hotkeyText(entry[1]);
            return text !== '' ? entry[0] + ' ' + text : '';
        });
        lines.keys.set('Hotkeys', join(keys));
    }

    ce.homeSummary = {
        build: build,
        render: render,
        timeLeft: timeLeft,
        expectedKbps: expectedKbps,
        steadyTime: steadyTime
    };
}(window.ce = window.ce || {}));
