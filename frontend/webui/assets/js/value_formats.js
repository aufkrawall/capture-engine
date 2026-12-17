// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// How a stored settings text reads in a field, what a person may type there, and what is wrong with it.
//
// The settings file keeps one text per key, and some of those texts carry a unit ("125Mbps") or a word instead of a
// number ("auto"). A person should have to know neither: a number field shows the number with its unit beside it and
// takes the unit along when somebody types it anyway, a word is picked from a list, and whatever the runtime would not
// understand gets a sentence under the row instead of a silent fallback. This module is the only place that knows those
// spellings; js/rows.js draws the fields and js/pending_changes.js refuses to apply what `check` rejects.
//
// A layout row names its spelling with `format` (the list of frontend/webui/webui_layout.cpp): nothing is a plain
// number or free text, depending on the widget. The rules here follow the runtime's own parsers, which the comments
// name. No DOM in here, so tools/tests/test_webui_value_formats.py runs it under node.

(function (ce) {
    'use strict';

    const SENTINEL_WORDS = ['default', 'auto', 'off'];
    const NUMBER = /^-?(?:[0-9]+\.?[0-9]*|\.[0-9]+)$/;
    // Other spellings the loaders accept for a word of a row. They are read, never offered.
    const ALIASES = {
        auto: ['on', 'true'],
        off: ['false', 'disabled', 'no'],
        max_refresh: ['max', 'max_refresh_rate', 'auto']
    };
    const MBPS = 1000000;
    // Below this a bitrate is a missing unit, not a wish: the file's bare "125" means 125 bits per second.
    const LOWEST_BITRATE = 100000;

    function normalizeDecimal(text) {
        return String(text == null ? '' : text).replace(/,/g, '.');
    }

    function trimmed(text) {
        return String(text == null ? '' : text).trim();
    }

    function folded(text) {
        return trimmed(text).toLowerCase();
    }

    function isSentinelValue(text) {
        return SENTINEL_WORDS.indexOf(folded(text)) >= 0;
    }

    function decimalsOf(text) {
        const dot = String(text).indexOf('.');
        return dot < 0 ? 0 : String(text).length - dot - 1;
    }

    function formatDecimal(value, places) {
        const fixed = value.toFixed(places);
        const short = places > 0 ? fixed.replace(/\.?0+$/, '') : fixed;
        return short === '-0' ? '0' : short;
    }

    // Numbers -------------------------------------------------------------------------------------------------

    function resolveStep(row, entry) {
        if (row && typeof row.step === 'string' && row.step !== '') return row.step;
        if (entry && entry.type === 'float_text') {
            const min = Number.parseFloat(entry.min);
            const max = Number.parseFloat(entry.max);
            if (Number.isFinite(min) && Number.isFinite(max) && max - min <= 2) return '0.1';
        }
        return '1';
    }

    // The number field's bounds and arrow step, from the layout row and schema.
    function bounds(row, entry) {
        const limits = { min: null, max: null, step: resolveStep(row, entry) };
        const rawMin = row && typeof row.min === 'string' && row.min !== '' ? row.min : (entry ? entry.min : null);
        const rawMax = row && typeof row.max === 'string' && row.max !== '' ? row.max : (entry ? entry.max : null);
        const min = Number.parseFloat(rawMin);
        const max = Number.parseFloat(rawMax);
        if (Number.isFinite(min)) limits.min = min;
        if (Number.isFinite(max)) limits.max = max;
        return limits;
    }

    // Advances a numeric text value by `delta` steps, clamping to bounds and rounding out binary-float drift.
    function stepValue(currentText, delta, limits) {
        const step = Number.parseFloat(limits.step);
        const stride = Number.isFinite(step) && step > 0 ? step : 1;
        const normalized = normalizeDecimal(trimmed(currentText));
        const parsed = normalized === '' ? NaN : Number(normalized);
        const base = Number.isFinite(parsed) ? parsed : 0;
        let next = base + delta * stride;
        if (limits.min !== null && next < limits.min) next = limits.min;
        if (limits.max !== null && next > limits.max) next = limits.max;
        const places = Math.min(6, Math.max(decimalsOf(limits.step), Number.isFinite(parsed) ? decimalsOf(normalized) : 0));
        return formatDecimal(next, places);
    }

    function withinLimits(value, limits) {
        if (limits.min !== null && value < limits.min) return 'Enter at least ' + limits.min + '.';
        if (limits.max !== null && value > limits.max) return 'Enter at most ' + limits.max + '.';
        return '';
    }

    function isNumericEntry(entry) {
        return Boolean(entry) && (entry.type === 'int' || entry.type === 'float_text');
    }

    // True where the row's value is typed as a number, whatever words stand beside it.
    function isNumber(row) {
        if (!row) return false;
        if (row.widget === 'number' || row.widget === 'slider') return true;
        return row.widget === 'choice' && (!row.format || row.format === 'integer' || row.format === 'bitrate');
    }

    function checkNumber(row, text, entry) {
        const raw = trimmed(text);
        if (!NUMBER.test(raw)) return 'Enter a number.';
        const whole = (entry && entry.type === 'int') || row.format === 'integer';
        if (whole && !/^-?[0-9]+$/.test(raw)) return 'Enter a whole number.';
        // Where the schema bounds the number, its bounds are the rule and the row's are only what the control offers.
        const offered = row.widget === 'choice' || !isNumericEntry(entry) ? row : null;
        return withinLimits(Number(raw), bounds(offered, entry));
    }

    // Bitrates ------------------------------------------------------------------------------------------------

    // Bits per second of a stored bitrate, or null for a text the encoder refuses. The rule is ParseBitrateString's
    // (mediaengine/video/video_encoder_options_bitrate.cpp): a whole number with Mbps, kbps, bps or nothing behind it.
    function bitrateBps(text) {
        const match = /^([0-9]+)\s*(mbps|kbps|bps)?$/i.exec(trimmed(text));
        if (!match) return null;
        const unit = (match[2] || 'bps').toLowerCase();
        const value = Number(match[1]) * (unit === 'mbps' ? MBPS : unit === 'kbps' ? 1000 : 1);
        return Number.isSafeInteger(value) ? value : null;
    }

    // What somebody typed into a field that counts megabits: a number means Mbps, and any usual unit is understood.
    // null for anything else.
    function typedBps(text) {
        const match = /^([0-9]+\.?[0-9]*|\.[0-9]+)\s*(?:([kmg]?)(?:b|bit|bits)?(?:ps|\/s)?)$/i.exec(
            normalizeDecimal(trimmed(text)));
        if (!match) return null;
        const bare = NUMBER.test(normalizeDecimal(trimmed(text)));
        const scale = bare ? MBPS : { '': 1, k: 1000, m: MBPS, g: 1000 * MBPS }[match[2].toLowerCase()];
        const value = Math.round(Number(match[1]) * scale);
        return Number.isSafeInteger(value) ? value : null;
    }

    function storedBitrate(bps) {
        if (bps === 0) return '0';
        if (bps % MBPS === 0) return bps / MBPS + 'Mbps';
        return bps % 1000 === 0 ? bps / 1000 + 'kbps' : bps + 'bps';
    }

    function checkBitrate(row, text) {
        const raw = trimmed(text);
        const bps = bitrateBps(raw);
        if (bps === null) return 'Enter a number of ' + (row.unit || 'Mbps') + '.';
        if (bps > 0 && bps < LOWEST_BITRATE && /^[0-9]+$/.test(raw)) {
            return 'The settings file means ' + raw + ' bits per second. Type ' + raw + ' here if you want ' + raw +
                ' ' + (row.unit || 'Mbps') + '.';
        }
        return withinLimits(bps / MBPS, bounds(row, null));
    }

    // Texts ---------------------------------------------------------------------------------------------------

    // Normalizes a 6-digit hex color (optional leading '#') to '#RRGGBB', or '' for 'auto' / incomplete text.
    function hexColor(text) {
        const raw = trimmed(text);
        const hex = raw.charAt(0) === '#' ? raw.slice(1) : raw;
        return /^[0-9a-fA-F]{6}$/.test(hex) ? '#' + hex : '';
    }

    function utf8Length(text) {
        return unescape(encodeURIComponent(text)).length;
    }

    // The sentence for one text of a format, '' when the runtime takes it.
    const TEXT_CHECKS = {
        // ParseColor and FaceCamera's ParseRgbColor.
        color: function (raw) {
            return hexColor(raw) !== '' ? '' : 'Enter six hex digits, like #FFFFFF.';
        },
        // IsSafeHardwareSensorIdentifier (common/config/config_load_overlay.cpp).
        sensor: function (raw) {
            return /^\/[A-Za-z0-9/_.-]{1,254}$/.test(raw) ? ''
                : 'Enter a sensor identifier, like /gpu-nvidia/0/temperature/0.';
        },
        // face_camera::TryParseResolution.
        resolution: function (raw) {
            const match = /^([0-9]+)x([0-9]+)$/i.exec(raw);
            const width = match ? Number(match[1]) : 0;
            const height = match ? Number(match[2]) : 0;
            return width >= 160 && width <= 7680 && height >= 120 && height <= 4320 ? ''
                : 'Enter a size like 1280x720, from 160x120 to 7680x4320.';
        },
        // ParseOverlayFontName: the name has to fit its 64 bytes.
        font: function (raw) {
            if (raw === '') return 'Enter the name of an installed font.';
            return utf8Length(raw) < 64 ? '' : 'This font name is too long.';
        },
        // ParseCustomOptions (mediaengine/video/video_encoder_options_bitrate.cpp).
        options: function (raw) {
            const broken = raw.split(':').some(function (part) {
                return part.trim() !== '' && !/^[^=]*[^=\s][^=]*=/.test(part);
            });
            return broken ? 'Write every option as name=value, with a colon between two options.' : '';
        },
        // live_stream::IsValidLiveStreamTarget and BuildLiveStreamTarget (common/config/live_stream_config.cpp).
        stream_server: function (raw) {
            return raw === '' || /^rtmps?:\/\/[\x21-\x2e\x30-\x7e][\x21-\x7e]*$/i.test(raw) ? ''
                : 'Enter an address that starts with rtmp:// or rtmps:// and has no spaces.';
        },
        stream_address: function (raw) {
            return raw === '' || /^rtmps?:\/\/[\x21-\x2e\x30-\x7e]+\/[\x21-\x7e]+$/i.test(raw) ? ''
                : 'Enter an address that starts with rtmp:// or rtmps:// and goes on after the server name.';
        },
        stream_key: function (raw) {
            return /^[\x21-\x7e]*$/.test(raw) ? '' : 'A stream key has no spaces or special characters.';
        }
    };

    // Words ---------------------------------------------------------------------------------------------------

    // The stored values a row has words for, in the order the layout lists them: what stands for no number first, then
    // the numbers. A script object hands out the keys that look like an index first, so "Automatic" would come last.
    function wordsOf(row) {
        const values = Object.keys((row && row.value_labels) || {});
        const isIndex = function (value) { return /^(?:0|[1-9][0-9]*)$/.test(value); };
        return values.filter(function (value) { return !isIndex(value); }).concat(values.filter(isIndex));
    }

    function sameText(left, right) {
        if (folded(left) === folded(right)) return true;
        return NUMBER.test(trimmed(left)) && NUMBER.test(trimmed(right)) && Number(left) === Number(right);
    }

    // The offered value a stored text stands for, or null. Only the spelling may differ ("K" and "k").
    function match(values, text) {
        if (values.indexOf(text) >= 0) return text;
        const found = values.filter(function (value) { return sameText(value, text); });
        return found.length === 0 ? null : found[0];
    }

    // The word of a row (a `value_labels` value) a text stands for, or null when the text is a value of its own. A text
    // that is not being edited is read the way the loader reads it: nothing at all is the default, and the loaders'
    // other spellings count. An edit is taken literally, so a cleared field stays a field.
    function wordFor(row, text, entry, edited) {
        const words = wordsOf(row);
        const found = match(words, trimmed(text));
        if (found !== null || edited || words.length === 0) return found;
        const raw = folded(text);
        if (raw === '') return entry ? match(words, entry.default) : words[0];
        const alias = words.filter(function (word) { return (ALIASES[word] || []).indexOf(raw) >= 0; });
        if (alias.length !== 0) return alias[0];
        const min = Number.parseFloat(row.min);
        return words.indexOf('off') >= 0 && Number.isFinite(min) && min > 0 && NUMBER.test(raw) && Number(raw) === 0
            ? 'off' : null;
    }

    // The words a row withholds while the setting its `depends_on` names has one value, and the sentence for each:
    // what the runtime does with the word instead. The layout states them; a row without them has no entry.
    function withheldFor(row, gateValue) {
        const stated = row && row.depends_on && row.depends_on.omit;
        if (!stated || typeof stated !== 'object') return null;
        const name = Object.keys(stated).filter(function (value) { return folded(value) === folded(gateValue); })[0];
        const words = name === undefined ? null : stated[name];
        return words && typeof words === 'object' ? words : null;
    }

    // The words the row does not offer for the value its condition has now. A codec without a mode must not offer
    // it: FFmpeg's ALAC encoder rewrites 32 bits per sample to 24 in silence (libavcodec/alacenc.c), so the dropdown
    // shows what the encoder writes instead of a promise it would break.
    function omittedWords(row, gateValue) {
        const words = withheldFor(row, gateValue);
        return words === null ? [] : Object.keys(words);
    }

    // What the runtime does with a word the row withholds, as the sentence under the row: a file that already says
    // "32" keeps its value and gets told what becomes of it. Empty when the row offers the value.
    function omitNote(row, text, gateValue) {
        const words = withheldFor(row, gateValue);
        if (words === null) return '';
        const word = match(Object.keys(words), trimmed(text));
        return word === null ? '' : String(words[word] || '');
    }

    // Fields --------------------------------------------------------------------------------------------------

    // What a number field shows for a stored text.
    function toField(row, text) {
        if (row && row.format === 'bitrate') {
            const bps = bitrateBps(text);
            return bps === null ? trimmed(text) : formatDecimal(bps / MBPS, 6);
        }
        return normalizeDecimal(text);
    }

    // What a number field stores for a typed text. Typing the field's own unit behind the number is fine, and a text
    // that is no number is stored as typed, so `check` can say what is wrong with it.
    function toStored(row, typed) {
        const raw = normalizeDecimal(trimmed(typed));
        if (row && row.format === 'bitrate') {
            const bps = typedBps(raw);
            return bps === null ? raw : storedBitrate(bps);
        }
        const unit = row && row.unit ? folded(row.unit) : '';
        if (unit === '' || !raw.toLowerCase().endsWith(unit)) return raw;
        const bare = raw.slice(0, raw.length - unit.length).trim();
        return NUMBER.test(bare) ? bare : raw;
    }

    // The sentence a row shows under its control, '' when the value can be applied. `edited` is true for a value a
    // person changed on this page: an empty text the file already holds only means the default.
    function check(row, text, entry, edited) {
        if (!row) return '';
        const raw = trimmed(text);
        if (raw === '' && edited !== true) return '';
        if (wordFor(row, raw, entry, edited) !== null) return '';
        if (row.format === 'listed') return 'Capture Engine does not know this value. Pick one from the list.';
        if (row.format === 'bitrate') return raw === '' ? '' : checkBitrate(row, raw);
        if (TEXT_CHECKS[row.format]) return TEXT_CHECKS[row.format](raw);
        if (isNumber(row) || row.format === 'integer' || isNumericEntry(entry)) return checkNumber(row, raw, entry);
        return '';
    }

    // A stored text as a sentence writes it: the row's own word, or the number with its unit.
    function describe(row, text) {
        const raw = trimmed(text);
        const word = wordFor(row, raw, null, true);
        if (word !== null) return row.value_labels[word];
        if (raw === '') return row && row.format === 'bitrate' ? 'automatic' : 'empty';
        const shown = isNumber(row) ? toField(row, raw) : raw;
        return isNumber(row) && row.unit && NUMBER.test(shown) ? shown + ' ' + row.unit : shown;
    }

    ce.valueFormats = {
        bitrateBps: bitrateBps,
        bounds: bounds,
        check: check,
        describe: describe,
        hexColor: hexColor,
        isNumber: isNumber,
        isSentinelValue: isSentinelValue,
        match: match,
        normalizeDecimal: normalizeDecimal,
        omitNote: omitNote,
        omittedWords: omittedWords,
        resolveStep: resolveStep,
        stepValue: stepValue,
        toField: toField,
        toStored: toStored,
        wordFor: wordFor,
        wordsOf: wordsOf
    };
}(window.ce = window.ce || {}));
