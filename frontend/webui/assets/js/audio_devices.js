// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// What the `device` text of an audio source means among the devices that are connected, and which texts a picker offers.
// The rules are the recorder's own (common/config/audio_device_selector.h): nothing follows the Windows default device,
// "communications" follows the one Windows uses for calls, an endpoint id names one device for good, and anything else is
// the name Windows shows for it. tests/fixtures/audio_device_selectors.json holds the cases both sides are tested with.
//
// No DOM here. An endpoint is { id, name, kind: 'render' | 'capture', isDefault, isCommunications }.

(function (ce) {
    'use strict';

    const COMMUNICATIONS = 'communications';

    function fold(text) {
        return String(text).replace(/[A-Z]/g, function (letter) { return letter.toLowerCase(); });
    }

    // The Windows default a text follows ('default' or 'communications'), or '' when it names one device.
    function follows(text) {
        const value = text === undefined || text === null ? '' : String(text);
        if (value === '') return 'default';
        return fold(value) === COMMUNICATIONS ? COMMUNICATIONS : '';
    }

    function isId(text) {
        return /^\{0\.0\.[0-9]\.[0-9a-f]{8}\}\.\{[0-9a-f-]+\}$/i.test(text);
    }

    // "Microphone (2- USB Mic)" -> "Microphone (USB Mic)": Windows numbers a device it meets again on another port.
    function withoutPort(name) {
        return name.replace(/^([^(]*\()[0-9]+- /, '$1');
    }

    function ofKind(kind, endpoints) {
        return (endpoints || []).filter(function (item) {
            return item && item.kind === kind && typeof item.id === 'string' && item.id !== '' &&
                typeof item.name === 'string' && item.name !== '';
        });
    }

    // The device a text means right now, or null when it is not connected.
    function find(text, kind, endpoints) {
        const list = ofKind(kind, endpoints);
        const role = follows(text);
        if (role !== '') {
            return list.filter(function (item) {
                return role === COMMUNICATIONS ? item.isCommunications === true : item.isDefault === true;
            })[0] || null;
        }
        const wanted = fold(text);
        const same = list.filter(function (item) { return fold(item.id) === wanted; })
            .concat(list.filter(function (item) { return fold(item.name) === wanted; }));
        if (same.length !== 0) return same[0];
        // Several devices that differ only in the number say nothing about which one was meant.
        const bare = fold(withoutPort(String(text)));
        const renumbered = list.filter(function (item) { return fold(withoutPort(item.name)) === bare; });
        return renumbered.length === 1 ? renumbered[0] : null;
    }

    // Whether a text names a device that is not connected. A followed default is never missing: Windows picks another one.
    function missing(text, kind, endpoints) {
        return follows(text) === '' && find(text, kind, endpoints) === null;
    }

    // What a setting stores for a device: its name, which reads well in the settings file and survives another USB port,
    // or its id when another device of the same kind has the same name.
    function valueFor(endpoint, endpoints) {
        const twins = ofKind(endpoint.kind, endpoints).filter(function (item) {
            return fold(item.name) === fold(endpoint.name);
        });
        return twins.length > 1 ? endpoint.id : endpoint.name;
    }

    // Two devices of one name are told apart by their place among them.
    function labelOf(endpoint, endpoints) {
        const twins = ofKind(endpoint.kind, endpoints).filter(function (item) {
            return fold(item.name) === fold(endpoint.name);
        });
        if (twins.length < 2) return endpoint.name;
        return endpoint.name + ' (' + (twins.indexOf(endpoint) + 1) + ' of ' + twins.length + ')';
    }

    // The entries of a device picker as { value, label }. `text` is the stored value: the entry it means carries it
    // unchanged, so showing a setting is never an edit, and one that means nothing connected is listed as what it is.
    function choices(text, kind, endpoints) {
        const what = kind === 'capture' ? 'input' : 'output';
        const current = text === undefined || text === null ? '' : String(text);
        const found = follows(current) === '' ? find(current, kind, endpoints) : null;
        const list = [
            { value: '', label: 'Default ' + what + ' device' },
            { value: follows(current) === COMMUNICATIONS ? current : COMMUNICATIONS,
                label: 'Default communications device' }
        ];
        ofKind(kind, endpoints).forEach(function (item) {
            list.push({
                value: item === found ? current : valueFor(item, endpoints),
                label: labelOf(item, endpoints) + (item.isDefault ? ' (Default)' : '')
            });
        });
        if (follows(current) === '' && found === null) {
            list.push({ value: current, label: (isId(current) ? 'Saved device' : current) + ' (not connected)' });
        }
        return list;
    }

    // The sentence under a source whose device is not there, '' otherwise.
    function problem(text, kind, endpoints) {
        if (!missing(text, kind, endpoints)) return '';
        return 'This device is not connected. It is recorded from the moment it is connected again.';
    }

    // The kind of device a settings key picks, '' for a key that picks none. A numbered source picks from the same
    // devices as its family's main one.
    function kindOfKey(key) {
        const match = /^(SystemAudio|Microphone)(\.[0-9]+)?\.device$/i.exec(String(key));
        if (!match) return '';
        return fold(match[1]) === 'microphone' ? 'capture' : 'render';
    }

    ce.audioDevices = {
        choices: choices,
        find: find,
        follows: follows,
        kindOfKey: kindOfKey,
        labelOf: labelOf,
        missing: missing,
        problem: problem,
        valueFor: valueFor
    };
}(window.ce = window.ce || {}));
