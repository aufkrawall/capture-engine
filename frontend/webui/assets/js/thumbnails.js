// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The pictures of the Library's tiles and Home's recent captures: which are shown, and when each one is asked for.
//
// Building one means opening the recording and decoding a frame of it, which takes a moment on a slow disk or a network
// drive, and the desktop-user agent that does it answers one request at a time. So this module asks for one picture at
// a time, only for tiles on screen and in the order they are on screen, and for none while a file is open: whatever a
// person does next - opening a recording, seeking, a refresh - waits behind one picture at the most, not behind a page
// of them. A tile that scrolls away before its turn is not asked for.
//
// The `thumbnails` preference says which files get one: all, the ones on this PC's own drives ("local"), or none.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    const ROUTE = 'api/v1/library/thumbnail?path=';
    // The tile's picture box: one of the four widths the agent clamps to, and the box a 16:9 frame fits. A tile is 220
    // to 440 pixels wide, so this is what stays sharp on a display scaled to 150 or 200 %.
    const WIDTH = 640;
    const HEIGHT = 360;

    let mode = 'all';
    let held = false;
    let current = null;
    let waiting = [];
    let observer = null;

    function url(item) {
        // The file's own write time when the listing has it, so the agent's freshness check agrees with the file.
        const written = [item.modifiedMs, item.capturedMs].filter(Number.isFinite)[0];
        const version = written === undefined ? '0' : written + '&v=' + written;
        return ROUTE + encodeURIComponent(item.path) + '&width=' + WIDTH + '&height=' + HEIGHT + '&mtime=' + version;
    }

    function wanted(item) {
        if (!item || typeof item.path !== 'string' || item.path === '') return false;
        // A file Capture Engine is still writing has no picture yet: it is listed again under its final name.
        if (item.inProgress === true) return false;
        return mode === 'all' || (mode === 'local' && item.network !== true);
    }

    function leave(entry) {
        waiting = waiting.filter(function (other) { return other !== entry; });
        if (observer) observer.unobserve(entry.host);
    }

    // The tiles of a page that is gone are dropped here, so a page has nothing to clean up.
    function next() {
        if (current || held) return;
        waiting.filter(function (entry) { return !entry.host.isConnected && entry.seen; }).forEach(leave);
        const entry = waiting.filter(function (candidate) { return candidate.visible; }).sort(function (left, right) {
            return left.host.compareDocumentPosition(right.host) & Node.DOCUMENT_POSITION_FOLLOWING ? -1 : 1;
        })[0];
        if (!entry) return;
        leave(entry);
        current = entry;
        const picture = dom.el('img', { class: entry.className, attrs: { alt: '', decoding: 'async' } });
        function done(shown) {
            if (current === entry) current = null;
            // A file the agent could not picture keeps the tile's icon: a broken-image mark is not a fact about the file.
            if (shown) entry.host.insertBefore(picture, entry.before);
            next();
        }
        picture.addEventListener('load', function () { done(true); });
        picture.addEventListener('error', function () { done(false); });
        picture.src = url(entry.item);
    }

    function watch() {
        // The content column is what scrolls; a small margin asks for the next row before it is on screen.
        if (!observer) {
            observer = new IntersectionObserver(function (changes) {
                changes.forEach(function (change) {
                    waiting.forEach(function (entry) {
                        if (entry.host !== change.target) return;
                        entry.seen = true;
                        entry.visible = change.isIntersecting;
                    });
                });
                next();
            }, { root: document.getElementById('content'), rootMargin: '160px 0px' });
        }
        return observer;
    }

    ce.thumbnails = {
        // The address of one item's picture, or '' while the page shows none for it.
        address: function (item) {
            return wanted(item) ? url(item) : '';
        },
        setMode: function (value) {
            mode = value;
        },
        // Puts the item's picture into `host` when it is the tile's turn, before the child `before` (last without one).
        attach: function (host, item, className, before) {
            if (!wanted(item)) return;
            waiting.push({ host: host, item: item, className: className, before: before || null, seen: false,
                visible: false });
            watch().observe(host);
        },
        // While a file is open its player has the agent to itself.
        hold: function (on) {
            held = on;
            if (!on) next();
        }
    };
}(window.ce = window.ce || {}));
