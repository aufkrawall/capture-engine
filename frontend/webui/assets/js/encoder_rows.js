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
// A row of [Video] that every encoder shares may still have words some of them refuse, and a refused word fails the
// recording. The layout states them as `encoder_limits`: Quick Sync has ICQ and NVENC does not, WMF has no 10-bit mode,
// AMF has none with some rate controls, and WMF does not read the general rate control at all. The list leaves out what
// the encoders in use cannot do.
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

    // The encoders that may be used with this encoder setting, as one list for each vendor whose graphics card may
    // encode: an automatic choice takes any of the list, but the game decides on which card. Empty when the device list
    // that settles it never arrived.
    function encodersInUse(encoder, encoders) {
        const setting = fold(encoder);
        if (familyOfEncoder(setting) !== '') return [[setting]];
        const codec = isCodecAuto(setting) ? setting.slice(0, setting.indexOf('_') + 1) : '';
        const lists = function (families) {
            return families.map(function (family) {
                return CODECS.map(function (entry) { return entry[0] + '_' + family; }).filter(function (id) {
                    return id.startsWith(codec) && hasEncoder(encoders, id);
                });
            }).filter(function (list) { return list.length !== 0; });
        };
        const found = lists(activeFamilies(encoders));
        return found.length !== 0 ? found : lists(['mf']);
    }

    // A limit names an encoder by its family, its codec or both.
    function names(limit, id) {
        return limit.encoders.some(function (name) {
            return id === name || id.startsWith(name + '_') || id.endsWith('_' + name);
        });
    }

    function limitsOf(row) {
        return row && Array.isArray(row.encoder_limits) ? row.encoder_limits : [];
    }

    // Whether the encoder in use reads the setting at all. `row` is the layout's, where the page has one.
    function applies(key, encoder, encoders, row) {
        const family = familyOfKey(key);
        if (family !== '') {
            const named = familyOfEncoder(encoder);
            const used = named !== '' ? [named] : activeFamilies(encoders);
            return used.length === 0 || used.indexOf(family) >= 0;
        }
        const unread = limitsOf(row).filter(function (limit) { return !limit.values && !limit.advised; });
        const lists = encodersInUse(encoder, encoders);
        return unread.length === 0 || lists.length === 0 || !lists.every(function (list) {
            return list.every(function (id) {
                return unread.some(function (limit) { return names(limit, id); });
            });
        });
    }

    // The limits one word of the row meets, one for each vendor of which no encoder in use can do it. `field` is where
    // the limit lists the word: "values" for one the encoder refuses, "advised" for one it refuses for some sources.
    // `holds` answers whether the condition a limit waits for is met (js/row_binding.js).
    function met(row, field, word, used, holds) {
        const found = [];
        encodersInUse(used.setting, used.listed).forEach(function (list) {
            const limits = list.map(function (id) {
                return limitsOf(row).filter(function (limit) {
                    return (limit[field] || []).indexOf(word) >= 0 && names(limit, id) && holds(limit.while);
                })[0];
            });
            if (limits.every(Boolean)) found.push({ limit: limits[0], family: familyOfEncoder(list[0]) });
        });
        return found;
    }

    // The word of the row a stored text stands for, '' for a text of its own.
    function wordOf(row, text) {
        return Object.keys(row.value_labels || {}).filter(function (word) { return fold(word) === fold(text); })[0] || '';
    }

    // The words of the row that the encoder in use cannot do. `used` is { setting, listed }: the encoder setting and
    // the encoders of this machine.
    function withheldWords(row, used, holds) {
        return limitsOf(row).length === 0 ? [] : Object.keys(row.value_labels || {}).filter(function (word) {
            return met(row, 'values', word, used, holds).length !== 0;
        });
    }

    // What becomes of a stored word the list leaves out, '' while the encoder has it. The engine refuses such a word
    // (video_encoder_codec.cpp), and an automatic choice passes over the encoder instead (encoder_auto_probe.cpp).
    function withheldNote(row, text, used, holds) {
        const word = wordOf(row, text);
        const found = met(row, 'values', word, used, holds);
        if (found.length === 0) return '';
        if (found[0].limit.text) return found[0].limit.text;
        const families = found.map(function (item) { return FAMILY_LABELS[item.family]; }).join(' and ');
        return families + ' cannot use ' + word + (familyOfEncoder(used.setting) !== ''
            ? ', so recordings will not start. Choose another one.'
            : ', so Automatic will not pick it. Choose another one.');
    }

    // What to know about a word that stays in the list although the encoder cannot do what it may turn into: automatic
    // bit depth becomes 10-bit on an HDR display. '' when there is nothing to say.
    function advice(row, text, used, holds) {
        const found = met(row, 'advised', wordOf(row, text), used, holds);
        return found.length === 0 ? '' : found[0].limit.text;
    }

    // The codec an automatic encoder picks, as the media engine ranks them (mediaengine/video/encoder_auto_select.cpp):
    // AV1, then HEVC, then H.264, with the vendor's encoder before Windows' own. '' when the list does not settle it: no
    // list, or two graphics cards that would pick differently, where the game's card decides.
    const CODECS = [['av1', 'AV1'], ['hevc', 'HEVC'], ['h264', 'H.264']];
    const FAMILY_LABELS = Object.freeze({ nvenc: 'NVENC', amf: 'AMF', qsv: 'QuickSync', mf: 'WMF' });

    function activeFamilies(encoders) {
        const found = detected(encoders);
        const vendors = found.filter(function (item) { return VENDOR_FAMILIES.indexOf(item) >= 0; });
        return vendors.length !== 0 ? vendors : found;
    }

    function hasEncoder(encoders, id) {
        return Array.isArray(encoders) && encoders.some(function (item) {
            return item && item.available !== false && fold(item.id) === id;
        });
    }

    function bestCodecForFamily(encoders, family) {
        const codec = CODECS.filter(function (entry) {
            return hasEncoder(encoders, entry[0] + '_' + family);
        })[0];
        return codec ? codec[1] : '';
    }

    function automaticCodec(encoders) {
        const picks = activeFamilies(encoders).map(function (family) {
            return bestCodecForFamily(encoders, family);
        });
        return picks.length !== 0 && picks.every(function (codec) { return codec === picks[0]; }) ? picks[0] : '';
    }

    // Names the actual encoder (and codec) an automatic choice resolves to on this machine:
    //   - "auto": "AV1 NVENC" on a single-family machine; "AV1, NVENC / AMF" when multiple families share the top
    //     codec; "NVENC / QuickSync" when multiple families pick different codecs; "" when no encoder list arrived.
    //   - "av1_auto" / "hevc_auto" / "h264_auto": "NVENC" (or "NVENC / AMF"), falling back to "WMF" if no vendor
    //     family exposes that codec, matching mediaengine/video/encoder_auto_select.cpp.
    function automaticSummary(encoders, encoder) {
        const id = fold(encoder || 'auto');
        const families = activeFamilies(encoders);
        if (families.length === 0) return '';
        if (id === 'auto') {
            const picks = families.map(function (family) { return bestCodecForFamily(encoders, family); });
            if (picks.some(function (codec) { return codec === ''; })) return '';
            const names = families.map(function (family) { return FAMILY_LABELS[family] || family; });
            if (families.length === 1) return picks[0] + ' ' + names[0];
            const sameCodec = picks.every(function (codec) { return codec === picks[0]; });
            return sameCodec ? picks[0] + ', ' + names.join(' / ') : names.join(' / ');
        }
        const match = /^(av1|hevc|h264)_auto$/.exec(id);
        if (!match) return '';
        const prefix = match[1];
        const matching = families.filter(function (family) { return hasEncoder(encoders, prefix + '_' + family); });
        if (matching.length !== 0) {
            return matching.map(function (family) { return FAMILY_LABELS[family] || family; }).join(' / ');
        }
        return hasEncoder(encoders, prefix + '_mf') ? FAMILY_LABELS.mf : '';
    }

    function isCodecAuto(id) {
        return /^(av1|hevc|h264)_auto$/.test(fold(id));
    }

    function formatLabel(id, baseLabel, encoders) {
        const text = typeof baseLabel === 'string' && baseLabel !== '' ? baseLabel : String(id || '');
        const key = fold(id);
        if (key === 'auto') {
            const summary = automaticSummary(encoders, 'auto');
            return summary === '' ? text : text + ' (' + summary + ')';
        }
        if (isCodecAuto(key)) {
            const summary = automaticSummary(encoders, key);
            if (summary === '') return text;
            return /\(Auto\)$/.test(text) ? text.replace(/\(Auto\)$/, '(Auto: ' + summary + ')') : text + ' (' + summary + ')';
        }
        const list = Array.isArray(encoders) ? encoders : [];
        for (let i = 0; i < list.length; i += 1) {
            if (list[i] && fold(list[i].id) === key && list[i].available === false) return text + ' (not detected)';
        }
        return text;
    }

    // Builds the Encoder dropdown groups: Automatic at top, omitting redundant *_auto aliases (which still work when
    // set in config.ini), and separating detected encoders from unavailable ones when device inventory is present.
    function selectGroups(values, labels, encoders) {
        const words = labels && typeof labels === 'object' ? labels : {};
        const list = Array.isArray(encoders) ? encoders : [];
        const hasInventory = list.length > 0;
        const availability = {};
        list.forEach(function (item) {
            if (item && typeof item.id === 'string') availability[fold(item.id)] = item.available !== false;
        });
        const top = [];
        const detectedItems = [];
        const unavailableItems = [];
        (Array.isArray(values) ? values : []).forEach(function (raw) {
            const key = fold(raw);
            if (isCodecAuto(key)) return;
            const base = words[raw] || raw;
            if (key === 'auto') {
                top.push({ value: raw, label: formatLabel(raw, base, list) });
            } else if (hasInventory && availability[key] === false) {
                unavailableItems.push({ value: raw, label: base });
            } else {
                detectedItems.push({ value: raw, label: base });
            }
        });
        if (!hasInventory) return [{ label: '', items: top.concat(detectedItems) }];
        const groups = [];
        if (top.length !== 0) groups.push({ label: '', items: top });
        if (detectedItems.length !== 0) groups.push({ label: 'Detected on this PC', items: detectedItems });
        if (unavailableItems.length !== 0) groups.push({ label: 'Not detected on this PC', items: unavailableItems });
        return groups;
    }

    ce.encoderRows = {
        ENCODER_KEY: ENCODER_KEY,
        automaticCodec: automaticCodec,
        automaticSummary: automaticSummary,
        formatLabel: formatLabel,
        selectGroups: selectGroups,
        advice: advice,
        applies: applies,
        withheldNote: withheldNote,
        withheldWords: withheldWords
    };
}(window.ce = window.ce || {}));
