// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Home page's summary of what a recording will be: the video recipe, where it is saved and for how long the space
// lasts, the replay buffer and the hotkeys - each one line that links to the settings tab it comes from.
//
// Every value is the settings editor's own reading (ce.store.value, so an unsaved draft already shows) worded through
// the layout's `value_labels`, the same words the settings rows show. The free space is the status payload's
// `output.freeBytes`; the time it lasts uses the measured bitrate while a recording runs and the configured one
// otherwise, and a bitrate this page cannot read (a quality-driven mode, an unknown unit) gives no estimate rather than
// a guessed one.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const fmt = ce.format;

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

    function timeLeft(freeBytes, kbps) {
        if (!Number.isFinite(freeBytes) || freeBytes <= 0) return fmt.DASH;
        if (!Number.isFinite(kbps) || kbps <= 0) return fmt.DASH;
        const seconds = Math.floor((freeBytes * 8) / (kbps * 1000));
        if (!Number.isFinite(seconds) || seconds < 0) return fmt.DASH;
        if (seconds < 60) return '< 1 min';
        const totalMinutes = Math.floor(seconds / 60);
        if (totalMinutes < 60) return totalMinutes + ' min';
        const totalHours = Math.floor(totalMinutes / 60);
        const minutes = totalMinutes % 60;
        if (totalHours < 24) return minutes > 0 ? totalHours + 'h ' + minutes + 'm' : totalHours + 'h';
        const days = Math.floor(totalHours / 24);
        const hours = totalHours % 24;
        if (days > 99) return '> 99d';
        return hours > 0 ? days + 'd ' + hours + 'h' : days + 'd';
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
            output: item('hdd', '#recording/capture'),
            replay: item('replay', '#recording/replay'),
            keys: item('keyboard', '#settings/hotkeys')
        };
        const root = dom.el('div', { class: 'recipe', attrs: { 'aria-label': 'What a recording will be' } }, [
            lines.video.root, lines.output.root, lines.replay.root, lines.keys.root
        ]);
        return { root: root, lines: lines };
    }

    function render(summary, status) {
        const lines = summary.lines;
        const depth = setting('Video.bit_depth');
        const fps = setting('Video.fps');
        const bitrate = setting('Video.bitrate');
        lines.video.set('Video', join([
            worded('Video.encoder', setting('Video.encoder')),
            fps !== '' ? fps + ' fps' : '',
            bitrate !== '' && bitrate !== '0' ? bitrateText(bitrate) : '',
            depth !== '' && depth !== 'auto' ? worded('Video.bit_depth', depth) : '',
            worded('Output.container', setting('Output.container'))
        ]));

        const recording = status && status.recording ? status.recording : {};
        const output = status && status.output ? status.output : {};
        const measured = Number.isFinite(recording.bitrateKbps) && recording.bitrateKbps > 0
            ? recording.bitrateKbps : null;
        const left = timeLeft(output.freeBytes, measured !== null ? measured : bitrateKbps(bitrate));
        const folder = setting('Output.output_dir');
        const room = join([
            fmt.bytes(output.freeBytes) !== fmt.DASH ? fmt.bytes(output.freeBytes) + ' free' : '',
            left !== fmt.DASH ? 'about ' + left + ' of video' : ''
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
            ['Overlay', 'Hotkeys.toggle_overlay']
        ].map(function (entry) {
            const text = hotkeyText(entry[1]);
            return text !== '' ? entry[0] + ' ' + text : '';
        });
        lines.keys.set('Hotkeys', join(keys));
    }

    ce.homeSummary = {
        build: build,
        render: render,
        timeLeft: timeLeft
    };
}(window.ce = window.ce || {}));
