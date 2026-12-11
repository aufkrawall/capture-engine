// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Which encoder's own settings apply: the rows of [NVENC], [AMF], [QuickSync] and [MediaFoundation] each reach one
// vendor's encoder, and a page that shows all four asks a person to find out which card is theirs.
//
// A named encoder answers it ("hevc_nvenc" is NVIDIA's). An automatic one picks the best encoder of the GPU that
// encodes, vendor encoders before the Windows ones, so every vendor this machine has an encoder of stays - a laptop
// with two GPUs may use either - and the Windows card is left for a machine with no vendor encoder at all. A machine
// whose encoders could not be listed shows everything: an unknown is never a reason to hide a setting.
//
// Pure rules over the settings key, the encoder setting's text and the device list, so tools/tests runs them in Node.

(function (ce) {
    'use strict';

    const ENCODER_KEY = 'Video.encoder';
    const FAMILY_OF_SECTION = Object.freeze({ nvenc: 'nvenc', amf: 'amf', quicksync: 'qsv', mediafoundation: 'mf' });
    const VENDOR_FAMILIES = ['nvenc', 'amf', 'qsv'];

    function fold(text) {
        return typeof text === 'string' ? text.trim().toLowerCase() : '';
    }

    // "NVENC.preset" -> "nvenc"; '' for a key that belongs to no one encoder.
    function familyOfKey(key) {
        const name = fold(key);
        const section = name.slice(0, Math.max(0, name.indexOf('.')));
        return Object.prototype.hasOwnProperty.call(FAMILY_OF_SECTION, section) ? FAMILY_OF_SECTION[section] : '';
    }

    // "hevc_nvenc" -> "nvenc"; '' for an automatic choice, whichever codec it is limited to.
    function familyOfEncoder(encoder) {
        const match = /_(nvenc|amf|qsv|mf)$/.exec(fold(encoder));
        return match ? match[1] : '';
    }

    function detected(encoders) {
        const found = [];
        (Array.isArray(encoders) ? encoders : []).forEach(function (item) {
            const family = item && item.available !== false ? familyOfEncoder(item.id) : '';
            if (family !== '' && found.indexOf(family) < 0) found.push(family);
        });
        return found;
    }

    function applies(key, encoder, encoders) {
        const family = familyOfKey(key);
        if (family === '') return true;
        const named = familyOfEncoder(encoder);
        if (named !== '') return named === family;
        const found = detected(encoders);
        if (found.length === 0) return true;
        const vendors = found.filter(function (item) { return VENDOR_FAMILIES.indexOf(item) >= 0; });
        return family === 'mf' ? vendors.length === 0 : vendors.indexOf(family) >= 0;
    }

    // The codec an automatic encoder picks, as the media engine ranks them (mediaengine/video/encoder_auto_select.cpp):
    // AV1, then HEVC, then H.264, with the vendor's encoder before Windows' own. '' when the list does not settle it: no
    // list, or two graphics cards that would pick differently, where the game's card decides.
    const CODECS = [['av1', 'AV1'], ['hevc', 'HEVC'], ['h264', 'H.264']];
    function automaticCodec(encoders) {
        const found = detected(encoders);
        const vendors = found.filter(function (item) { return VENDOR_FAMILIES.indexOf(item) >= 0; });
        const picks = (vendors.length !== 0 ? vendors : found).map(function (family) {
            const codec = CODECS.filter(function (entry) {
                return encoders.some(function (item) {
                    return item && item.available !== false && fold(item.id) === entry[0] + '_' + family;
                });
            })[0];
            return codec ? codec[1] : '';
        });
        return picks.length !== 0 && picks.every(function (codec) { return codec === picks[0]; }) ? picks[0] : '';
    }

    ce.encoderRows = {
        ENCODER_KEY: ENCODER_KEY,
        automaticCodec: automaticCodec,
        applies: applies
    };
}(window.ce = window.ce || {}));
