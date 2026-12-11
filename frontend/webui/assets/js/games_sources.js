// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Games page's "Find games" view: every game Capture Engine can see that a person may want to add.
//
// - Installed: what the desktop-user agent's scan found in the stores' own records. The view shows the cached scan, starts
//   the first one itself (`scanOnce`), and "Scan again" asks for a fresh one (`POST api/v1/games/rescan`).
// - Recently detected: the processes the runtime hooked recently (`GET api/v1/games/recent`). The runtime knows a
//   process by its name only, so the profile an add makes captures the game without a program to start.
// - Running now: the programs with a window open (`GET api/v1/games/running`), largest window first. It is read when
//   the list opens and when Refresh is pressed, never on a timer: what a person has open is looked at only when they ask.
//
// A row's Add hands the game to the one Add game dialog (js/game_add.js). Nothing here says whether a game has anti-cheat
// software: no scan can know that.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const ROUTES = {
        installed: 'api/v1/games/rescan', recent: 'api/v1/games/recent', running: 'api/v1/games/running'
    };
    const TABS = [
        { id: 'installed', label: 'Installed', action: 'Scan again' },
        { id: 'recent', label: 'Recently detected', action: '' },
        { id: 'running', label: 'Running now', action: 'Refresh' }
    ];
    const SORTS = [
        { id: 'name', label: 'Name' }, { id: 'store', label: 'Store' }, { id: 'new', label: 'Not added first' }
    ];
    const LAUNCHERS = Object.freeze({
        steam: 'Steam', epic: 'Epic Games', ubisoft: 'Ubisoft Connect', ea: 'EA app', gog: 'GOG', xbox: 'Xbox',
        battlenet: 'Battle.net'
    });
    const GRAPHICS_LABELS = Object.freeze({
        d3d8: 'Direct3D 8', d3d9: 'Direct3D 9', d3d10: 'Direct3D 10', d3d11: 'Direct3D 11', d3d12: 'Direct3D 12',
        vulkan: 'Vulkan', opengl: 'OpenGL', ddraw: 'DirectDraw'
    });

    function pick(source, name) {
        return source && typeof source[name] === 'string' ? source[name] : '';
    }

    function list(source, name) {
        return source && Array.isArray(source[name]) ? source[name] : [];
    }

    function wordFor(map, id) {
        return Object.prototype.hasOwnProperty.call(map, id) ? map[id] : id;
    }

    // The program's file name without its extension: the name a profile gets when nothing better is known.
    function stemOf(path) {
        const name = String(path || '').split(/[\\/]/).pop() || '';
        const dot = name.lastIndexOf('.');
        return dot > 0 ? name.slice(0, dot) : name;
    }

    // What each source's entry becomes: one shape for the row, the filter, the sort and the Add dialog.
    const READERS = {
        installed: function (game) {
            return { name: pick(game, 'name'), detail: pick(game, 'executable'), tag: wordFor(LAUNCHERS, pick(game, 'launcher')),
                profile: pick(game, 'profile'),
                found: { name: pick(game, 'name'), executable: pick(game, 'executable'), launch: pick(game, 'launch') } };
        },
        recent: function (target) {
            const process = pick(target, 'process');
            const api = pick(target, 'graphicsApi');
            return { name: process, detail: 'Used Capture Engine since it started',
                tag: api === 'none' ? '' : wordFor(GRAPHICS_LABELS, api), profile: pick(target, 'profile'),
                found: { name: stemOf(process), executable: process,
                    hint: 'Only the program\'s name is known, so Capture Engine records this game but cannot start it. ' +
                        'Press Browse to choose the program and start it from here too.' } };
        },
        running: function (entry) {
            const executable = pick(entry, 'executable');
            const title = pick(entry, 'title') || stemOf(executable);
            return { name: title, detail: executable, tag: '', profile: pick(entry, 'profile'),
                found: { name: title.slice(0, 64), executable: executable } };
        }
    };

    function row(item, onAdd) {
        const added = item.profile !== '';
        const action = dom.el('button', {
            class: added ? 'button button--quiet button--small' : 'button button--small',
            attrs: { type: 'button', title: added ? 'Set up as "' + item.profile + '"' : 'Add ' + item.name }
        }, [ce.icons.create(added ? 'check' : 'plus'), dom.el('span', { text: added ? 'Added' : 'Add' })]);
        action.disabled = added;
        action.addEventListener('click', function () { onAdd(item.found); });
        return dom.el('li', { class: 'games__row games__row--find' }, [
            ce.gameProfile.monogram(item.name),
            dom.el('div', { class: 'games__words' }, [
                dom.el('span', { class: 'games__name', text: item.name }),
                dom.el('span', { class: 'games__meta', attrs: { title: item.detail }, text: item.detail })
            ]),
            dom.el('span', { class: 'games__tag', text: item.tag }),
            dom.el('div', { class: 'games__actions' }, [action])
        ]);
    }

    function ordered(items, sort) {
        const byName = function (left, right) { return left.name.localeCompare(right.name); };
        const rules = {
            name: byName,
            store: function (left, right) { return left.tag.localeCompare(right.tag) || byName(left, right); },
            new: function (left, right) {
                return (left.profile === '' ? 0 : 1) - (right.profile === '' ? 0 : 1) || byName(left, right);
            }
        };
        return items.slice().sort(rules[sort] || byName);
    }

    // `spec`: onAdd(found), onListing(document) for what a rescan answered, sort and onSort(id).
    function build(spec) {
        const strip = dom.el('div', { class: 'segmented games__tabs', attrs: { role: 'tablist' } });
        const buttons = {};
        const filter = dom.el('input', {
            class: 'input games__filter', attrs: { type: 'search', placeholder: 'Filter', 'aria-label': 'Filter games' }
        });
        const sort = dom.el('select', { class: 'select', attrs: { 'aria-label': 'Sort games by' } },
            SORTS.map(function (item) {
                return dom.el('option', { attrs: { value: item.id }, text: 'Sort: ' + item.label });
            }));
        sort.value = spec.sort;
        const action = dom.el('button', { class: 'button', attrs: { type: 'button' } });
        const note = dom.el('p', { class: 'card__hint', attrs: { role: 'status' } });
        const listNode = dom.el('ul', { class: 'games__list' });
        const root = dom.el('div', { class: 'games__view' }, [
            dom.el('div', { class: 'games__toolbar' }, [strip, filter, sort, action]), note, listNode
        ]);
        // What each source answered last: its entries and the sentence beside them.
        const answers = {
            installed: { items: [], note: '', busy: false }, recent: { items: [], note: '', busy: false },
            running: { items: [], note: '', busy: false }
        };
        let active = 'installed';
        let scanned = false;

        function paint() {
            const answer = answers[active];
            const words = filter.value.trim().toLowerCase();
            const shown = (active === 'installed' ? ordered(answer.items, sort.value) : answer.items)
                .filter(function (item) {
                    return words === '' || (item.name + ' ' + item.detail + ' ' + item.tag).toLowerCase().indexOf(words) >= 0;
                });
            dom.clear(listNode);
            shown.forEach(function (item) { listNode.appendChild(row(item, spec.onAdd)); });
            listNode.hidden = shown.length === 0;
            const missed = shown.length === 0 && answer.items.length !== 0 ? 'No game matches the filter.' : '';
            note.textContent = missed || answer.note;
            note.hidden = note.textContent === '';
            sort.hidden = active !== 'installed';
            const label = TABS.filter(function (tab) { return tab.id === active; })[0].action;
            action.textContent = label;
            action.hidden = label === '';
            action.disabled = answer.busy;
        }

        function fill(source, entries, words) {
            answers[source].items = entries.map(READERS[source]);
            answers[source].note = words;
            paint();
        }

        function ask(source, method, words, done) {
            if (answers[source].busy) return;
            answers[source].busy = true;
            answers[source].note = words;
            paint();
            ce.api.send(method, ROUTES[source], method === 'POST' ? {} : undefined).then(function (result) {
                answers[source].busy = false;
                if (result.ok) done(result.data || {});
                else fill(source, [], result.message);
            });
        }

        function loadRecent() {
            ask('recent', 'GET', 'Reading the recently detected games…', function (data) {
                const targets = list(data, 'targets');
                fill('recent', targets, targets.length === 0
                    ? 'No game has used Capture Engine since it started.' : '');
            });
        }

        function loadRunning() {
            ask('running', 'GET', 'Looking at the open programs…', function (data) {
                const windows = list(data, 'windows');
                fill('running', windows, data.truncated === true
                    ? 'The ' + windows.length + ' largest of ' + data.total + ' program windows are listed.'
                    : pick(data, 'sentence'));
            });
        }

        function rescan() {
            scanned = true;
            ask('installed', 'POST', 'Looking for installed games…', spec.onListing);
        }

        function select(id) {
            active = id;
            TABS.forEach(function (tab) {
                buttons[tab.id].setAttribute('aria-selected', tab.id === id ? 'true' : 'false');
                buttons[tab.id].setAttribute('aria-checked', tab.id === id ? 'true' : 'false');
            });
            paint();
            if (id === 'recent') loadRecent();
            if (id === 'running') loadRunning();
        }

        TABS.forEach(function (tab) {
            buttons[tab.id] = dom.el('button', {
                class: 'segmented__option', attrs: { type: 'button', role: 'tab', 'data-tab': tab.id }, text: tab.label
            });
            buttons[tab.id].addEventListener('click', function () { select(tab.id); });
            strip.appendChild(buttons[tab.id]);
        });
        filter.addEventListener('input', paint);
        sort.addEventListener('change', function () {
            spec.onSort(sort.value);
            paint();
        });
        action.addEventListener('click', function () {
            if (active === 'installed') rescan();
            else loadRunning();
        });
        select('installed');

        return {
            root: root,
            // A new listing: the installed games, and which of the other lists' games still have their profile. The open
            // programs are not looked at again for it.
            show: function (listing) {
                const names = list(listing, 'profiles').map(function (profile) { return pick(profile, 'name'); });
                [answers.recent, answers.running].forEach(function (answer) {
                    answer.items.forEach(function (item) {
                        if (names.indexOf(item.profile) < 0) item.profile = '';
                    });
                });
                const words = pick(listing, 'sentence');
                fill('installed', list(listing, 'games'), pick(listing, 'state') === 'no_agent'
                    ? words + ' You can still add a game by its program.' : words);
            },
            // The game behind `executable` just became the profile `name`.
            added: function (executable, name) {
                [answers.recent, answers.running].forEach(function (answer) {
                    answer.items.forEach(function (item) {
                        if (item.found.executable === executable) item.profile = name;
                    });
                });
                paint();
            },
            // Looks for installed games when nobody has yet.
            scanOnce: function () {
                if (!scanned) rescan();
            }
        };
    }

    ce.gamesSources = { build: build };
}(window.ce = window.ce || {}));
