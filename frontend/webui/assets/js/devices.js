// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Live hardware device inventory from GET api/v1/devices (monitors, audio endpoints, cameras, encoders).
// Used by js/rows.js to turn device text/select rows into friendly device pickers without changing the settings schema.
// js/audio_devices.js owns what an audio source's device text means. A list that changed - a headset was plugged in - is
// announced to whoever asked with onChange, so a row on screen shows it without being built again.

(function (ce) {
    'use strict';

    let inventory = { monitors: [], audio: [], cameras: [], encoders: [] };
    let loaded = false;
    const listeners = [];

    function safeArray(list) {
        return Array.isArray(list) ? list : [];
    }

    function announce() {
        listeners.slice().forEach(function (listener) { listener(); });
    }

    function load() {
        if (!ce.api || typeof ce.api.send !== 'function') return Promise.resolve(false);
        return ce.api.send('GET', 'api/v1/devices').then(function (result) {
            if (result && result.ok && result.data && typeof result.data === 'object') {
                const before = JSON.stringify(inventory);
                inventory = {
                    monitors: safeArray(result.data.monitors),
                    audio: safeArray(result.data.audio),
                    cameras: safeArray(result.data.cameras),
                    encoders: safeArray(result.data.encoders)
                };
                loaded = true;
                if (JSON.stringify(inventory) !== before) announce();
                return true;
            }
            return false;
        }, function () {
            return false;
        });
    }

    // What the Audio page's levels say about the connected devices: an unknown or a missing one means the list is old, and
    // the two Windows defaults are taken over at once.
    // One set of devices asks for one read: the levels arrive several times a second, and a list that cannot be read, or
    // that leaves a device out, must not be read just as often - it asks Windows for the cameras too. A read that failed is
    // tried again a little later.
    const RETRY_MS = 3000;
    let readFor = null;
    let retryAt = 0;
    function sawAudio(endpoints) {
        const known = new Map();
        inventory.audio.forEach(function (item) { known.set(item.id, item); });
        if (endpoints.length !== known.size || endpoints.some(function (item) { return !known.has(item.id); })) {
            const seen = endpoints.map(function (item) { return item.id; }).sort().join('|');
            if (readFor === seen && (retryAt === 0 || Date.now() < retryAt)) return;
            readFor = seen;
            retryAt = 0;
            load().then(function (read) {
                if (!read && readFor === seen) retryAt = Date.now() + RETRY_MS;
            });
            return;
        }
        readFor = null;
        retryAt = 0;
        let changed = false;
        endpoints.forEach(function (item) {
            const entry = known.get(item.id);
            if (entry.isDefault === item.default && entry.isCommunications === item.communications) return;
            entry.isDefault = item.default;
            entry.isCommunications = item.communications;
            changed = true;
        });
        if (changed) announce();
    }

    // Extra select options appended to static select rows (Capture.monitor).
    function extraSelectOptions(key) {
        if (key !== 'Capture.monitor') return [];
        const options = [];
        inventory.monitors.forEach(function (mon) {
            if (!mon || typeof mon.id !== 'string' || mon.id === '') return;
            const name = typeof mon.name === 'string' && mon.name !== '' ? mon.name : mon.id;
            const dims = mon.width > 0 && mon.height > 0 ? ' (' + mon.width + 'x' + mon.height +
                (mon.primary ? ', Primary' : '') + ')' : (mon.primary ? ' (Primary)' : '');
            options.push({ value: 'id:' + mon.id, label: name + dims });
        });
        return options;
    }

    // Full picker options for device text rows while they hold `text` (null when no devices were enumerated, so the row
    // stays text).
    function pickerOptions(key, text) {
        if (key === 'FaceCamera.device') {
            if (inventory.cameras.length === 0) return null;
            const list = [{ value: 'default', label: 'Automatic' }];
            inventory.cameras.forEach(function (cam) {
                if (!cam || typeof cam.name !== 'string' || cam.name === '') return;
                list.push({ value: cam.name, label: cam.name + (cam.isDefault ? ' (Default)' : '') });
            });
            return list;
        }
        const kind = ce.audioDevices.kindOfKey(key);
        // No endpoint of either kind is also what a list that could not be read looks like.
        if (kind === '' || inventory.audio.length === 0) return null;
        return ce.audioDevices.choices(text, kind, inventory.audio);
    }

    // What is wrong with the device a key names: the sentence for its row, '' for nothing.
    function problem(key, text) {
        const kind = ce.audioDevices.kindOfKey(key);
        return kind === '' || inventory.audio.length === 0 ? '' : ce.audioDevices.problem(text, kind, inventory.audio);
    }

    // Annotates unavailable encoders on Video.encoder, and names the codec and encoder an automatic choice resolves to
    // on this machine. It names the recording's encoder; a live stream is always H.264.
    function encoderLabel(id, baseLabel) {
        if (!loaded || typeof id !== 'string') return baseLabel;
        if (ce.encoderRows && typeof ce.encoderRows.formatLabel === 'function') {
            return ce.encoderRows.formatLabel(id, baseLabel, inventory.encoders);
        }
        return baseLabel;
    }

    function selectGroups(key, values, labels) {
        if (key !== 'Video.encoder' || !ce.encoderRows || typeof ce.encoderRows.selectGroups !== 'function') return null;
        return ce.encoderRows.selectGroups(values, labels, loaded ? inventory.encoders : []);
    }

    ce.devices = {
        load: load,
        // The encoder list as the runtime answered it, empty until it did.
        encoders: function () {
            return inventory.encoders;
        },
        audio: function () {
            return inventory.audio;
        },
        sawAudio: sawAudio,
        // Calls `listener` after every read that brought other devices; the answer releases it.
        onChange: function (listener) {
            listeners.push(listener);
            return function () {
                const at = listeners.indexOf(listener);
                if (at >= 0) listeners.splice(at, 1);
            };
        },
        extraSelectOptions: extraSelectOptions,
        pickerOptions: pickerOptions,
        problem: problem,
        encoderLabel: encoderLabel,
        selectGroups: selectGroups
    };
}(window.ce = window.ce || {}));
