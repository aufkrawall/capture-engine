// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The pictures of the Library's tiles and Home's recent captures: which are shown, and when each one is asked for. And
// the larger one an opened recording shows until it is played, which only a recording that is opened gets.
//
// Building one means opening the recording and decoding a frame of it, which takes a moment on a slow disk or a network
// drive, and the desktop-user agent that does it answers one request at a time. So this module asks for one picture at
// a time, only for tiles on screen and in the order they are on screen, and for none while a file is open: whatever a
// person does next - opening a recording, seeking, a refresh - waits behind one picture at the most, not behind a page
// of them. A tile that scrolls away before its turn is not asked for.
//
// A tile may be attached as often as the page draws: one that waits, has its picture or was refused one is left alone.
//
// The `thumbnails` preference says which files get one: all, the ones on this PC's own drives ("local"), or none.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    const ROUTE = 'api/v1/library/thumbnail?path=';
    // The tile's picture box: one of the widths the agent clamps to, and the box a 16:9 frame fits. A tile is 220 to
    // 440 pixels wide, so this is what stays sharp on a display scaled to 200 %.
    const WIDTH = 960;
    // The widths the agent has for an opened recording: the first that covers the screen, because a press makes the
    // player fill it. The agent never enlarges, so a smaller recording costs its own size only.
    const PREVIEW_WIDTHS = [1920, 2560, 3840];

    let mode = 'all';
    let held = false;
    let current = null;
    const waiting = new Map();  // host -> its entry
    const shown = new WeakSet();
    const refused = new WeakMap();  // host -> the round it was refused in
    let round = 0;
    let observer = null;

    function previewWidth() {
        const pixels = Math.max(window.screen.width, window.screen.height) * (window.devicePixelRatio || 1);
        return PREVIEW_WIDTHS.find(function (width) { return width >= Math.floor(pixels); }) ||
            PREVIEW_WIDTHS[PREVIEW_WIDTHS.length - 1];
    }

    function url(item, width) {
        // The file's own write time when the listing has it, so the agent's freshness check agrees with the file.
        const written = [item.modifiedMs, item.capturedMs].filter(Number.isFinite)[0];
        const version = written === undefined ? '0' : written + '&v=' + written;
        return ROUTE + encodeURIComponent(item.path) + '&width=' + width + '&height=' + width * 9 / 16 +
            '&mtime=' + version;
    }

    function wanted(item) {
        if (!item || typeof item.path !== 'string' || item.path === '') return false;
        // A file Capture Engine is still writing has no picture yet: it is listed again under its final name.
        if (item.inProgress === true) return false;
        return mode === 'all' || (mode === 'local' && item.network !== true);
    }

    function leave(entry) {
        waiting.delete(entry.host);
        if (observer) observer.unobserve(entry.host);
    }

    // The agent remembers a file without a picture for ten minutes; a tile refused before Refresh asks it to look again.
    function request(entry) {
        return url(entry.item, WIDTH) + (refused.has(entry.host) ? '&retry=1' : '');
    }

    // The tiles of a page that is gone are dropped here, so a page has nothing to clean up.
    function next() {
        if (current || held) return;
        waiting.forEach(function (gone) {
            if (!gone.host.isConnected && gone.seen) leave(gone);
        });
        const entry = Array.from(waiting.values()).filter(function (candidate) {
            return candidate.visible;
        }).sort(function (left, right) {
            return left.host.compareDocumentPosition(right.host) & Node.DOCUMENT_POSITION_FOLLOWING ? -1 : 1;
        })[0];
        if (!entry) return;
        leave(entry);
        current = entry;
        const asked = round;
        const picture = dom.el('img', { class: entry.className, attrs: { alt: '', decoding: 'async' } });
        function done(loaded) {
            if (current === entry) current = null;
            if (loaded) shown.add(entry.host);
            else refused.set(entry.host, asked);
            // A file the agent could not picture keeps the tile's icon: a broken-image mark is not a fact about the file.
            if (loaded) entry.host.insertBefore(picture, entry.before);
            // Refresh was pressed while this answer was on its way, and attached the tile in vain: it asks again now.
            else if (asked !== round) ce.thumbnails.attach(entry.host, entry.item, entry.className, entry.before);
            next();
        }
        picture.addEventListener('load', function () { done(true); });
        picture.addEventListener('error', function () { done(false); });
        picture.src = request(entry);
    }

    function watch() {
        // The content column is what scrolls; a small margin asks for the next row before it is on screen.
        if (!observer) {
            observer = new IntersectionObserver(function (changes) {
                changes.forEach(function (change) {
                    const entry = waiting.get(change.target);
                    if (!entry) return;
                    entry.seen = true;
                    entry.visible = change.isIntersecting;
                });
                next();
            }, { root: document.getElementById('content'), rootMargin: '160px 0px' });
        }
        return observer;
    }

    ce.thumbnails = {
        // The address of one item's picture, or '' while the page shows none for it.
        address: function (item) {
            return wanted(item) ? url(item, WIDTH) : '';
        },
        // Builds the item's picture for the whole screen and hands `ready` its address once the browser has it. Answers
        // what gives it up. Without one nothing is called: the tile's picture is on screen and stays.
        sharpen: function (item, ready) {
            if (!wanted(item)) return function () {};
            const address = url(item, previewWidth());
            const picture = dom.el('img', { attrs: { alt: '' } });
            let live = true;
            picture.addEventListener('load', function () {
                if (live) ready(address);
            });
            picture.src = address;
            return function () {
                live = false;
                picture.removeAttribute('src');
            };
        },
        setMode: function (value) {
            mode = value;
        },
        // Puts the item's picture into `host` when it is the tile's turn, before the child `before` (last without one).
        attach: function (host, item, className, before) {
            if (!wanted(item) || shown.has(host) || refused.get(host) === round || waiting.has(host)) return;
            if (current && current.host === host) return;
            waiting.set(host, { host: host, item: item, className: className, before: before || null, seen: false,
                visible: false });
            watch().observe(host);
        },
        // Tiles that were refused a picture may ask again the next time they are attached: somebody pressed Refresh, or
        // the connection that refused them is a new one.
        retry: function () {
            round += 1;
        },
        // While a file is open its player has the agent to itself.
        hold: function (on) {
            held = on;
            if (!on) next();
        }
    };
}(window.ce = window.ce || {}));
