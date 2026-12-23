// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// What one record of the Library's listing says (frontend/webui/webui_library_api.h), read defensively: a member of
// another type reads as absent. The page (js/library.js) and its grid (js/library_grid.js) word a file through these,
// so a tile and the lightbox it opens cannot name one file two ways. No DOM.

(function (ce) {
    'use strict';

    const fmt = ce.format;
    const KIND_WORDS = Object.freeze({ recordings: 'Recording', replays: 'Replay', screenshots: 'Screenshot' });

    function pick(value, name) {
        const source = value && typeof value === 'object' ? value : {};
        return typeof source[name] === 'string' ? source[name] : '';
    }

    function list(value, name) {
        const source = value && typeof value === 'object' ? value : {};
        return Array.isArray(source[name]) ? source[name] : [];
    }

    function number(value, name) {
        const source = value && typeof value === 'object' ? value : {};
        return typeof source[name] === 'number' && Number.isFinite(source[name]) ? source[name] : null;
    }

    function pairOf(item) {
        const pair = item && typeof item.pair === 'object' && item.pair !== null ? item.pair : null;
        return pair !== null && pick(pair, 'path') !== '' ? pair : null;
    }

    // The capture time the listing read out of the file's own name, in the person's own clock. A name without a seed has
    // no time, and an em dash says so rather than a guess.
    function stamp(ms) {
        if (!Number.isFinite(ms)) return fmt.DASH;
        const when = new Date(ms);
        if (!Number.isFinite(when.getTime())) return fmt.DASH;
        const pad = function (value) {
            return String(value).padStart(2, '0');
        };
        return String(when.getFullYear()) + '-' + pad(when.getMonth() + 1) + '-' + pad(when.getDate()) + ' ' +
            pad(when.getHours()) + ':' + pad(when.getMinutes());
    }

    // The name the runtime wrote is `<prefix>_<seed>.<ext>`, so the prefix is what a person calls the recording. A name
    // without a seed is shown whole, because the page cannot tell which part of it means anything.
    function titleOf(item) {
        const name = pick(item, 'name');
        if (name === '') return fmt.DASH;
        const cut = name.search(/_[0-9]{8}T[0-9]{9}Z_p[0-9]+_s[0-9]+/);
        return cut <= 0 ? name : name.slice(0, cut);
    }

    function kindWord(item) {
        const kind = pick(item, 'kind');
        return Object.prototype.hasOwnProperty.call(KIND_WORDS, kind) ? KIND_WORDS[kind] : 'File';
    }

    function isPicture(item) {
        return pick(item, 'kind') === 'screenshots';
    }

    ce.libraryItem = {
        pick: pick,
        list: list,
        number: number,
        pairOf: pairOf,
        stamp: stamp,
        titleOf: titleOf,
        kindWord: kindWord,
        isPicture: isPicture
    };
}(window.ce = window.ce || {}));
