// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// DOM construction and text formatting for the loopback web UI.
//
// Invariant 6 (the web UI plan, section 12): markup never reaches the DOM as markup. Every node is built
// with createElement/createElementNS and every string is written through textContent, so a process name, a
// game path or a server message cannot become an element. This file is the only place the rest of the shell
// creates nodes, which keeps that rule reviewable in one screen instead of scattered over five files.
//
// Missing values render as an em dash, never as "undefined" or "null": format.text and every formatter here
// answer DASH for an absent, empty or non-finite input.

(function (ce) {
    'use strict';

    const DASH = '\u2014';
// An attribute name that starts with "on" is an inline event handler.
const ON_ATTRIBUTE = /^on/i;

    // Builds one element. `options` accepts `class`, `text`, `attrs` (attribute name to value, where `true`
    // and `''` both mean an empty attribute), `hidden`, and `on` (event name to handler).
    function el(tag, options, children) {
        const node = document.createElement(tag);
        const spec = options || {};
        if (spec.class) node.className = spec.class;
        if (spec.text !== undefined) node.textContent = String(spec.text);
        if (spec.hidden) node.hidden = true;
        if (spec.attrs) {
            Object.keys(spec.attrs).forEach(function (name) {
                // The one place an attribute name is not written out literally, so the one place it is checked:
                // an on* name would be an inline handler, whatever the value.
                if (ON_ATTRIBUTE.test(name)) return;
                const value = spec.attrs[name];
                if (value === false || value === null || value === undefined) return;
                node.setAttribute(name, value === true ? '' : String(value));
            });
        }
        if (spec.on) {
            Object.keys(spec.on).forEach(function (type) {
                node.addEventListener(type, spec.on[type]);
            });
        }
        return append(node, children);
    }

    // Appends a node, a string (as a text node), or a nested list of either.
    function append(parent, child) {
        if (child === null || child === undefined || child === false) return parent;
        if (Array.isArray(child)) {
            child.forEach(function (item) {
                append(parent, item);
            });
            return parent;
        }
        if (typeof child === 'string') {
            parent.appendChild(document.createTextNode(child));
            return parent;
        }
        parent.appendChild(child);
        return parent;
    }

    function clear(node) {
        while (node && node.firstChild) node.removeChild(node.firstChild);
        return node;
    }

    // Writes a value as text, with the em dash for anything absent. The single funnel for server strings.
    function set(node, value) {
        if (node) node.textContent = formatText(value);
        return node;
    }

    function show(node, visible) {
        if (node) node.hidden = !visible;
        return node;
    }

    // Marks one element for a moment, so a jump from the search shows where it landed. The mark is a class the stylesheet
    // draws; a timer takes it off, because a person who asked for less motion gets a still outline that fires no
    // animation event.
    const POINT_OUT_MS = 2600;
    const pointed = new Map();
    function pointOut(node) {
        if (!node) return;
        if (pointed.has(node)) {
            window.clearTimeout(pointed.get(node));
            node.classList.remove('pointed-out');
            // Reading the layout is what lets the same animation start again.
            node.getBoundingClientRect();
        }
        node.classList.add('pointed-out');
        pointed.set(node, window.setTimeout(function () {
            pointed.delete(node);
            node.classList.remove('pointed-out');
        }, POINT_OUT_MS));
    }

    function formatText(value) {
        if (value === null || value === undefined) return DASH;
        if (typeof value === 'string') return value === '' ? DASH : value;
        if (typeof value === 'number') return Number.isFinite(value) ? String(value) : DASH;
        if (typeof value === 'boolean') return value ? 'Yes' : 'No';
        return DASH;
    }

    // mm:ss. Minutes are not capped, so an hour-long recording reads 61:20 rather than wrapping to 01:20.
    function duration(ms) {
        if (!Number.isFinite(ms) || ms < 0) return DASH;
        const totalSeconds = Math.floor(ms / 1000);
        const minutes = Math.floor(totalSeconds / 60);
        const seconds = totalSeconds % 60;
        return String(minutes).padStart(2, '0') + ':' + String(seconds).padStart(2, '0');
    }

    // Decimal units, matching what Explorer shows for a captured file: 1 kB is 1000 bytes.
    function bytes(value) {
        if (!Number.isFinite(value) || value < 0) return DASH;
        if (value < 1000) return Math.round(value) + ' B';
        const units = ['kB', 'MB', 'GB', 'TB'];
        let size = value / 1000;
        let index = 0;
        while (size >= 1000 && index < units.length - 1) {
            size /= 1000;
            index += 1;
        }
        return trimZero(size) + ' ' + units[index];
    }

    function bitrate(kbps) {
        if (!Number.isFinite(kbps) || kbps < 0) return DASH;
        if (kbps >= 1000) return trimZero(kbps / 1000) + ' Mbps';
        return Math.round(kbps) + ' kbps';
    }

    function fps(value) {
        if (!Number.isFinite(value) || value < 0) return DASH;
        return Math.round(value) + ' fps';
    }

    function count(value) {
        if (!Number.isFinite(value) || value < 0) return DASH;
        return String(Math.round(value));
    }

    // Dropped and repeated frames share one readout, so one absent side must not hide the other.
    function framePair(dropped, repeated) {
        const left = count(dropped);
        const right = count(repeated);
        if (left === DASH && right === DASH) return DASH;
        return left + ' / ' + right;
    }

    // A permille value from the status payload as a rounded percentage; 1000 is full.
    function percent(permille) {
        if (!Number.isFinite(permille) || permille < 0) return DASH;
        return Math.round(Math.min(1000, permille) / 10) + '%';
    }

    // The same permille value clamped to 0..1, for the `--fill` width of the replay meter.
    function ratio(permille) {
        if (!Number.isFinite(permille) || permille <= 0) return 0;
        return Math.min(1000, permille) / 1000;
    }

    function trimZero(value) {
        return value.toFixed(1).replace(/\.0$/, '');
    }

    ce.dom = {
        el: el,
        append: append,
        clear: clear,
        set: set,
        show: show,
        pointOut: pointOut
    };

    ce.format = {
        DASH: DASH,
        text: formatText,
        duration: duration,
        bytes: bytes,
        bitrate: bitrate,
        fps: fps,
        framePair: framePair,
        percent: percent,
        ratio: ratio
    };
}(window.ce = window.ce || {}));
