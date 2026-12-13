// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Live hardware device inventory from GET api/v1/devices (monitors, audio endpoints, cameras, encoders).
// Used by js/rows.js to turn device text/select rows into friendly device pickers without changing the settings schema.

(function (ce) {
    'use strict';

    let inventory = { monitors: [], audio: [], cameras: [], encoders: [] };
    let loaded = false;

    function safeArray(list) {
        return Array.isArray(list) ? list : [];
    }

    function load() {
        if (!ce.api || typeof ce.api.send !== 'function') return Promise.resolve(false);
        return ce.api.send('GET', 'api/v1/devices').then(function (result) {
            if (result && result.ok && result.data && typeof result.data === 'object') {
                inventory = {
                    monitors: safeArray(result.data.monitors),
                    audio: safeArray(result.data.audio),
                    cameras: safeArray(result.data.cameras),
                    encoders: safeArray(result.data.encoders)
                };
                loaded = true;
                return true;
            }
            return false;
        }, function () {
            return false;
        });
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

    // Full picker options for device text rows (returns null when no devices were enumerated so the row stays text).
    function pickerOptions(rawKey) {
        // A numbered source ("SystemAudio.2.device", "Microphone.1.device") picks from the same endpoints as its
        // family's main source.
        const key = typeof rawKey === 'string'
            ? rawKey.replace(/^(SystemAudio|Microphone)\.[0-9]+\.device$/i, function (whole, family) {
                return (family.toLowerCase() === 'microphone' ? 'Microphone' : 'SystemAudio') + '.device';
            })
            : rawKey;
        if (key === 'FaceCamera.device') {
            if (inventory.cameras.length === 0) return null;
            const list = [{ value: 'default', label: 'Automatic' }];
            inventory.cameras.forEach(function (cam) {
                if (!cam || typeof cam.name !== 'string' || cam.name === '') return;
                list.push({ value: cam.name, label: cam.name + (cam.isDefault ? ' (Default)' : '') });
            });
            return list;
        }
        if (key === 'SystemAudio.device' || key === 'Microphone.device') {
            const wantKind = key === 'Microphone.device' ? 'capture' : 'render';
            const matches = inventory.audio.filter(function (ep) {
                return ep && ep.kind === wantKind && typeof ep.name === 'string' && ep.name !== '';
            });
            if (matches.length === 0) return null;
            const list = [{
                value: '',
                label: wantKind === 'capture' ? 'Default input device' : 'Default output device'
            }];
            matches.forEach(function (ep) {
                list.push({ value: ep.name, label: ep.name + (ep.isDefault ? ' (Default)' : '') });
            });
            return list;
        }
        return null;
    }

    // Annotates unavailable encoders on Video.encoder without hiding options, and names the codec and encoder an
    // automatic choice resolves to on this machine. It names the recording's encoder; a live stream is always H.264.
    function encoderLabel(id, baseLabel) {
        if (!loaded || typeof id !== 'string') return baseLabel;
        if (id === 'auto' || /^(av1|hevc|h264)_auto$/.test(id)) {
            const resolved = typeof ce.encoderRows.automaticSummary === 'function'
                ? ce.encoderRows.automaticSummary(inventory.encoders, id)
                : (id === 'auto' ? ce.encoderRows.automaticCodec(inventory.encoders) : '');
            return resolved === '' ? baseLabel : baseLabel + ' (' + resolved + ')';
        }
        for (let i = 0; i < inventory.encoders.length; i += 1) {
            const enc = inventory.encoders[i];
            if (enc && enc.id === id) {
                return enc.available === false ? baseLabel + ' (not detected)' : baseLabel;
            }
        }
        return baseLabel;
    }

    ce.devices = {
        load: load,
        // The encoder list as the runtime answered it, empty until it did.
        encoders: function () {
            return inventory.encoders;
        },
        extraSelectOptions: extraSelectOptions,
        pickerOptions: pickerOptions,
        encoderLabel: encoderLabel
    };
}(window.ce = window.ce || {}));
