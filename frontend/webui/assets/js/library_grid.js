// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Library's grid: the filter row, the day sections and the tiles, drawn from one listing.
//
// A listing is read again after every recording and screenshot, and it can hold thousands of files, so two rules keep
// the page still and quick:
//   - A tile stays the node it is for as long as its record says the same. A new listing puts in what is new and takes
//     out what is gone; every other tile keeps its picture, its place and the keyboard's focus.
//   - Tiles are built for the part of the list a person has reached. An element below the last one is watched, and coming
//     near it builds the next lot. The count and the filters always speak for the whole list.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const fmt = ce.format;
    const facts = ce.libraryItem;
    const pick = facts.pick;

    const FILTERS = Object.freeze([
        { id: 'all', label: 'All' },
        { id: 'recordings', label: 'Recordings' },
        { id: 'replays', label: 'Replays' },
        { id: 'screenshots', label: 'Screenshots' }
    ]);
    // How many tiles are built at a time, and how far ahead of the last one the next lot is. A lot is more than a large
    // window shows, so one look at the page needs one.
    const LOT = 120;
    const AHEAD = '1200px 0px';

    // Makes `nodes` the children of `parent`, in this order, moving only what is out of place.
    function arrange(parent, nodes) {
        const wanted = new Set(nodes);
        Array.from(parent.children).forEach(function (child) {
            if (!wanted.has(child)) child.remove();
        });
        let at = parent.firstElementChild;
        nodes.forEach(function (node) {
            if (node === at) at = at.nextElementSibling;
            else parent.insertBefore(node, at);
        });
    }

    function buildFrame() {
        const filters = dom.el('div', {
            class: 'library__filters',
            attrs: { role: 'radiogroup', 'aria-label': 'Which media' }
        });
        const buttons = FILTERS.map(function (filter) {
            const button = dom.el('button', {
                class: 'library__filter',
                attrs: { type: 'button', role: 'radio', 'aria-checked': filter.id === 'all' ? 'true' : 'false' },
                text: filter.label
            });
            filters.appendChild(button);
            return { filter: filter, button: button };
        });
        const count = dom.el('p', { class: 'library__count' });
        const problem = dom.el('p', { class: 'settings__notice', attrs: { role: 'status' }, hidden: true });
        const days = dom.el('div', { class: 'library__days' });
        const more = dom.el('div', { class: 'library__more', attrs: { 'aria-hidden': 'true' }, hidden: true });
        const empty = dom.el('p', { class: 'empty' });
        const refresh = dom.el('button', {
            class: 'button button--quiet',
            attrs: { type: 'button', title: 'Read the folders again' },
            text: 'Refresh'
        });
        const head = dom.el('header', { class: 'card__head' }, [
            dom.el('h2', { class: 'card__title', text: 'Your media' }),
            dom.el('div', { class: 'card__actions' }, [refresh])
        ]);
        const root = dom.el('article', { class: 'card library' }, [
            head,
            dom.el('div', { class: 'card__body' }, [filters, count, problem, empty, days, more])
        ]);
        return { root: root, buttons: buttons, days: days, more: more, empty: empty, count: count, problem: problem,
            refresh: refresh };
    }

    // One tile: the agent's picture, the name the runtime wrote, and the facts the listing carries - when it was
    // captured and how large it is - with what it is as a badge. A time the name does not carry is left out rather than
    // shown as a dash, and the folder's name stays in the lightbox: on a tile it read as the game ("Fortnite" under a
    // recording of another game that was saved into a folder of that name).
    function buildTile(item, press) {
        const thumb = dom.el('span', { class: 'library__thumb' }, [
            ce.icons.create(facts.isPicture(item) ? 'library' : 'recording')
        ]);
        const words = [facts.stamp(ce.libraryDays.timeOf(item)), fmt.bytes(facts.number(item, 'size'))];
        const meta = dom.el('p', { class: 'library__meta' }, [
            dom.el('span', {
                text: words.filter(function (word) {
                    return word !== '' && word !== fmt.DASH;
                }).join(' · ')
            })
        ]);
        const node = dom.el('button', {
            class: 'library__tile',
            attrs: { type: 'button', title: pick(item, 'name') },
            on: { click: press }
        }, [
            thumb,
            dom.el('span', { class: 'library__name', text: facts.titleOf(item) }),
            meta,
            dom.el('span', { class: 'badge' }, [ce.icons.create('folder'),
                dom.el('span', { text: item.inProgress === true ? 'Being written' : facts.kindWord(item) })])
        ]);
        return { node: node, thumb: thumb };
    }

    // `options.open(item)` hears a press on a tile, `options.refresh()` a press on Refresh.
    function create(options) {
        const frame = buildFrame();
        let listing = null;
        let filter = 'all';
        let reach = LOT;
        const tiles = new Map();     // path -> the tile built for it and the record it was built from
        const sections = new Map();  // day key -> its section

        function tileOf(item) {
            const path = pick(item, 'path');
            const record = JSON.stringify(item);
            let tile = tiles.get(path);
            if (!tile || tile.record !== record) {
                tile = buildTile(item, function () { options.open(tiles.get(path).item); });
                tile.record = record;
                tiles.set(path, tile);
            }
            tile.item = item;
            // A tile that left the page before its turn gets its place in the queue back; one with a picture keeps it.
            ce.thumbnails.attach(tile.thumb, item, 'library__image');
            return tile.node;
        }

        function sectionOf(day, items) {
            let section = sections.get(day.key);
            if (!section) {
                const title = dom.el('h3', { class: 'library__day-title' });
                const grid = dom.el('div', { class: 'library__grid' });
                section = { title: title, grid: grid, node: dom.el('section',
                    { class: 'library__day', attrs: { 'data-day': day.key } }, [title, grid]) };
                sections.set(day.key, section);
            }
            // "Today" is "Yesterday" a day later.
            if (section.title.textContent !== day.label) section.title.textContent = day.label;
            arrange(section.grid, items.map(tileOf));
            return section.node;
        }

        // The files the filter shows as day groups: one section per calendar day, newest first, because the heading is
        // what a person scans for ("yesterday's clip"); a file without any time is listed last under its own heading.
        function days() {
            return ce.libraryDays.group(facts.list(listing, 'items').filter(function (item) {
                return filter === 'all' || pick(item, 'kind') === filter;
            }));
        }

        function draw() {
            const available = listing !== null && listing.available === true;
            const groups = available ? days() : [];
            const total = groups.reduce(function (sum, day) { return sum + day.items.length; }, 0);
            let left = reach;
            const drawn = [];
            groups.forEach(function (day) {
                if (left <= 0) return;
                drawn.push(sectionOf(day, day.items.slice(0, left)));
                left -= day.items.length;
            });
            arrange(frame.days, drawn);
            dom.show(frame.days, total > 0);
            dom.show(frame.more, total > reach);
            dom.show(frame.empty, total === 0);
            frame.problem.textContent = available ? pick(listing, 'problem') : '';
            dom.show(frame.problem, frame.problem.textContent !== '');
            if (!available) {
                frame.count.textContent = '';
                frame.empty.textContent = pick(listing, 'message') || 'Capture Engine does not know where your media is.';
                return;
            }
            frame.count.textContent = total + (total === 1 ? ' file' : ' files') +
                (listing.truncated === true ? ' - older files are not listed' : '');
            frame.empty.textContent = facts.list(listing, 'items').length === 0
                ? 'Your folders hold no recordings, replays or screenshots yet.'
                : 'No ' + filter + ' here. Choose All to see the rest.';
        }

        // The content column is what scrolls. An observer reports a change and not a state, so the element is watched
        // afresh after every lot: one that still is within reach is reported again.
        const watcher = new IntersectionObserver(function (changes) {
            if (!changes[changes.length - 1].isIntersecting) return;
            reach += LOT;
            draw();
            watcher.unobserve(frame.more);
            watcher.observe(frame.more);
        }, { root: document.getElementById('content'), rootMargin: AHEAD });
        watcher.observe(frame.more);

        frame.buttons.forEach(function (entry) {
            entry.button.addEventListener('click', function () {
                filter = entry.filter.id;
                reach = LOT;
                frame.buttons.forEach(function (other) {
                    other.button.setAttribute('aria-checked', other.button === entry.button ? 'true' : 'false');
                });
                draw();
            });
        });
        frame.refresh.addEventListener('click', function () { options.refresh(); });

        return {
            root: frame.root,
            // Draws a listing document, or null before there is one.
            show: function (document) {
                listing = document;
                const paths = new Set(facts.list(listing, 'items').map(function (item) { return pick(item, 'path'); }));
                tiles.forEach(function (tile, path) {
                    if (!paths.has(path)) tiles.delete(path);
                });
                draw();
            },
            busy: function (on) { frame.refresh.disabled = on; },
            // The files the filter shows, in the order of the grid, whether their tiles are built yet or not.
            shown: function () {
                return days().reduce(function (all, day) { return all.concat(day.items); }, []);
            },
            destroy: function () { watcher.disconnect(); }
        };
    }

    ce.libraryGrid = { create: create };
}(window.ce = window.ce || {}));
