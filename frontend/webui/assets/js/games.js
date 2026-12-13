// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Games page: the games that are set up ("My games", one line per profile of the settings file) and the games that
// could be ("Find games", js/games_sources.js), one press apart.
//
// The wire is frontend/webui/webui_games_api.h's: `GET api/v1/games` answers the cached scan and the profiles in one
// document, and every write - an add of one game or several, capture, remove - goes through the settings editor's own apply on the server. A
// game's line shows the two facts that decide what happens to it, injection and capture method, and changes them in
// place; everything else a profile says is edited on the settings pages, which Settings opens in that game's scope.
//
// Every string reaches the DOM through textContent (js/dom.js), so a store's display name, a game path or a server
// sentence can never become markup.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    const ROUTES = {
        list: 'api/v1/games', add: 'api/v1/games/add', addMany: 'api/v1/games/add_many', capture: 'api/v1/games/capture',
        edit: 'api/v1/games/edit', remove: 'api/v1/games/remove'
    };
    const VIEWS = [{ id: 'mine', label: 'My games' }, { id: 'find', label: 'Find games' }];
    const SORTS = [
        { id: 'name', label: 'Name' }, { id: 'added', label: 'Recently added' },
        { id: 'injection', label: 'Injection' }, { id: 'capture', label: 'Capture method' }
    ];
    // The page Settings opens: the recording settings are what a game needs most.
    const SETTINGS_PAGE = 'recording';
    const REMOVE_ARMED_MS = 5000;
    const SAVE_MS = 15000;
    const UNCONFIRMED = 'Capture Engine did not confirm that it saved this.';

    function toast(message, kind) {
        if (ce.shell && typeof ce.shell.toast === 'function') ce.shell.toast(message, kind || 'info');
    }

    function pick(source, name) {
        return source && typeof source[name] === 'string' ? source[name] : '';
    }

    function list(source, name) {
        return source && Array.isArray(source[name]) ? source[name] : [];
    }

    // One write through the settings editor's path. A settings file that moved meanwhile refuses it once: the two facts
    // this page writes are absolute, so the write is simply made again over the settings as they are now.
    async function write(route, body, again) {
        const result = await ce.api.send('POST', route, Object.assign({ base_revision: ce.store.revision() }, body));
        if (result.status === 409 && result.code === 'conflict' && !again) {
            await ce.store.refresh();
            return write(route, body, true);
        }
        if (!result.ok) return { ok: false, message: result.message };
        // The route answers once the change is admitted; only the command's own answer says that it was saved.
        const saved = await ce.commands.wait(result.data && result.data.request, SAVE_MS);
        await ce.store.refresh();
        if (!saved || !saved.ok) return { ok: false, message: (saved && saved.message) || UNCONFIRMED };
        return { ok: true, name: pick(result.data, 'name'), data: result.data || {} };
    }

    // My games -----------------------------------------------------------------------------------------------

    function line(name, act) {
        let profile = null;
        const detail = dom.el('span', { class: 'games__meta' });
        const controls = ce.gameProfile.controls(name, function (route) {
            controls.set(route);
            controls.busy(true);
            act.capture(name, route).then(function () {
                controls.busy(false);
                // What was saved, or - when it was refused - what still holds.
                controls.set(ce.gameProfile.routeOf(profile));
            });
        });
        const launch = dom.el('button', { class: 'button button--small', attrs: { type: 'button' }, text: 'Launch' });
        launch.addEventListener('click', function () {
            launch.disabled = true;
            act.launch(profile).then(function () { launch.disabled = pick(profile, 'launch') === ''; });
        });
        const editProfile = dom.el('button', {
            class: 'button button--small',
            attrs: { type: 'button', title: 'Edit this profile\'s name, program path, or start command' }, text: 'Edit'
        });
        editProfile.addEventListener('click', function () { act.editProfile(profile); });
        const settings = dom.el('button', {
            class: 'button button--small',
            attrs: { type: 'button', title: 'Change this game\'s own settings' }, text: 'Settings'
        });
        settings.addEventListener('click', function () { act.settings(name); });
        const remove = dom.el('button', {
            class: 'button button--quiet button--small',
            attrs: { type: 'button', title: 'Remove this game from Capture Engine' }, text: 'Remove'
        });
        let timer = 0;
        remove.addEventListener('click', function () {
            if (timer === 0) {
                remove.textContent = 'Confirm';
                timer = window.setTimeout(disarm, REMOVE_ARMED_MS);
                return;
            }
            disarm();
            remove.disabled = true;
            act.remove(name).then(function () { remove.disabled = false; });
        });
        function disarm() {
            window.clearTimeout(timer);
            timer = 0;
            remove.textContent = 'Remove';
        }

        const node = dom.el('li', { class: 'games__row games__row--mine', attrs: { 'data-game': name } }, [
            ce.gameProfile.monogram(name),
            dom.el('div', { class: 'games__words' }, [dom.el('span', { class: 'games__name', text: name }), detail]),
            dom.el('div', { class: 'games__injection' }, [controls.injection]),
            dom.el('div', { class: 'games__capture' }, [controls.capture]),
            dom.el('div', { class: 'games__actions' }, [launch, editProfile, settings, remove])
        ]);
        return {
            node: node,
            update: function (next) {
                profile = next;
                const selectors = list(next, 'selectors').filter(function (item) {
                    return typeof item === 'string' && item !== '';
                });
                const own = typeof next.overrides === 'number' ? next.overrides : 0;
                const start = pick(next, 'launch');
                detail.textContent = (selectors.length === 0 ? 'No program yet' : selectors.join(', ')) +
                    (own === 0 ? '' : ' · ' + own + (own === 1 ? ' own setting' : ' own settings'));
                detail.setAttribute('title', selectors.join(', '));
                launch.disabled = start === '';
                launch.setAttribute('title', start === '' ? 'This game has no program to start' : 'Start ' + start);
                controls.set(ce.gameProfile.routeOf(next));
            }
        };
    }

    function ordered(profiles, sort) {
        const byName = function (left, right) { return pick(left, 'name').localeCompare(pick(right, 'name')); };
        const place = function (profile) {
            return ce.gameProfile.METHODS.indexOf(ce.gameProfile.method(pick(profile, 'capture')));
        };
        const rules = {
            name: byName,
            injection: function (left, right) {
                return pick(left, 'injection').localeCompare(pick(right, 'injection')) || byName(left, right);
            },
            capture: function (left, right) { return place(left) - place(right) || byName(left, right); }
        };
        // A new profile is written behind the others, so the file's order backwards is newest first.
        if (sort === 'added') return profiles.slice().reverse();
        return profiles.slice().sort(rules[sort] || byName);
    }

    function buildMine(act, saved, onSort) {
        const filter = dom.el('input', {
            class: 'input games__filter', attrs: { type: 'search', placeholder: 'Filter', 'aria-label': 'Filter your games' }
        });
        const sort = dom.el('select', { class: 'select', attrs: { 'aria-label': 'Sort your games by' } },
            SORTS.map(function (item) {
                return dom.el('option', { attrs: { value: item.id }, text: 'Sort: ' + item.label });
            }));
        sort.value = saved;
        const heads = dom.el('div', { class: 'games__row games__row--mine games__heads', attrs: { 'aria-hidden': 'true' } }, [
            dom.el('span'), dom.el('span', { text: 'Game' }), dom.el('span', { class: 'games__injection', text: 'Injection' }),
            dom.el('span', { class: 'games__capture', text: 'Capture method' }), dom.el('span')
        ]);
        const listNode = dom.el('ul', { class: 'games__list' });
        const note = dom.el('p', { class: 'empty' });
        // One line per game, kept while it stays: a repaint must not take the focus out of a switch.
        const lines = new Map();
        let profiles = [];
        let order = '';

        function arrange() {
            const words = filter.value.trim().toLowerCase();
            const shown = ordered(profiles, sort.value).filter(function (profile) {
                const text = pick(profile, 'name') + ' ' + list(profile, 'selectors').join(' ');
                return words === '' || text.toLowerCase().indexOf(words) >= 0;
            });
            dom.clear(listNode);
            shown.forEach(function (profile) { listNode.appendChild(lines.get(pick(profile, 'name')).node); });
            heads.hidden = shown.length === 0;
            if (profiles.length !== 0) note.textContent = 'No game matches the filter.';
            note.hidden = shown.length !== 0;
        }

        filter.addEventListener('input', arrange);
        sort.addEventListener('change', function () {
            onSort(sort.value);
            arrange();
        });

        return {
            root: dom.el('div', { class: 'games__view' }, [
                dom.el('div', { class: 'games__toolbar' }, [filter, sort]), ce.gameProfile.warning(), heads, listNode, note
            ]),
            show: function (listing) {
                profiles = list(listing, 'profiles').filter(function (profile) { return pick(profile, 'name') !== ''; });
                const names = profiles.map(function (profile) { return pick(profile, 'name'); });
                lines.forEach(function (known, name) {
                    if (names.indexOf(name) < 0) lines.delete(name);
                });
                profiles.forEach(function (profile) {
                    const name = pick(profile, 'name');
                    if (!lines.has(name)) lines.set(name, line(name, act));
                    lines.get(name).update(profile);
                });
                note.textContent = listing && listing.profilesAvailable === true
                    ? 'No games yet. Open "Find games", or add a program yourself.'
                    : 'Capture Engine could not read the settings, so your games cannot be listed.';
                // The order is made again when a game came or went, not when one changed: a line must not jump away from
                // the switch that was just pressed on it.
                const next = names.join('\n');
                if (next !== order || profiles.length === 0) arrange();
                order = next;
            }
        };
    }

    // Mount -------------------------------------------------------------------------------------------------

    function mount(host) {
        let listing = null;
        let view = ce.shell.pref('gamesView');

        async function load() {
            const result = await ce.api.send('GET', ROUTES.list);
            if (!result.ok) toast(result.message, 'error');
            show(result.ok ? result.data || {} : { state: 'failed', sentence: result.message });
        }

        async function save(route, body, done) {
            const result = await write(route, body);
            await load();
            if (result.ok && done) toast(done(result));
            return result;
        }

        const act = {
            capture: async function (name, route) {
                const result = await save(ROUTES.capture,
                    { name: name, injection: route.injection, capture: route.capture });
                if (!result.ok) toast(result.message, 'error');
            },
            launch: async function (profile) {
                const result = await ce.api.command('target/launch', { command: pick(profile, 'launch') });
                toast(result.ok ? 'Started ' + pick(profile, 'name') + '.' : result.message, result.ok ? 'info' : 'error');
            },
            editProfile: function (profile) {
                ce.gameAdd.openEdit(profile, async function (body) {
                    const result = await save(ROUTES.edit, body, function (answer) {
                        return 'Updated ' + (answer.name || body.new_name) + '.';
                    });
                    if (result.ok && result.name && body.name !== result.name && ce.store.scope() === body.name) {
                        ce.store.setScope(result.name);
                    }
                    return result;
                });
            },
            settings: function (name) {
                ce.store.setScope(name);
                ce.shell.navigate(SETTINGS_PAGE);
            },
            remove: async function (name) {
                const result = await save(ROUTES.remove, { name: name }, function () { return 'Removed ' + name + '.'; });
                if (!result.ok) toast(result.message, 'error');
            }
        };

        const mine = buildMine(act, ce.shell.pref('gamesSort'), function (id) { ce.shell.setPref('gamesSort', id); });
        const find = ce.gamesSources.build({
            sort: ce.shell.pref('findSort'),
            onSort: function (id) { ce.shell.setPref('findSort', id); },
            onListing: show,
            onAdd: add,
            onAddMany: addMany
        });

        // A game added while it runs is attached to at once, but what it set up before Capture Engine joined stays
        // out of reach until it restarts: a Vulkan game's Capture Engine layer, an HDR colour space. Only an
        // injected game is attached to at all, so only its add asks for the restart.
        const RESTART_HINT = ' It is already running: restart it once so Capture Engine sees it from the start ' +
            '(Vulkan games and HDR screenshots need that).';

        function add(found) {
            ce.gameAdd.open(found, async function (body) {
                const result = await save(ROUTES.add, body, function (answer) {
                    const late = body.injection === true && answer.data && answer.data.running === true;
                    return 'Added ' + answer.name + '.' + (late ? RESTART_HINT : '');
                });
                if (result.ok) find.added([{ executable: body.executable, name: result.name }]);
                return result;
            });
        }

        function addMany(founds) {
            ce.gameAdd.openMany(founds, async function (body) {
                const result = await save(ROUTES.addMany, body, function (answer) {
                    const added = list(answer.data, 'added');
                    const count = added.length;
                    const skipped = typeof answer.data.skipped === 'number' ? answer.data.skipped : 0;
                    const running = body.injection !== true ? []
                        : added.filter(function (game) { return game && game.running === true; });
                    return 'Added ' + count + (count === 1 ? ' game' : ' games') + '.' +
                        (skipped === 0 ? '' : ' ' + skipped + ' already set up.') +
                        (running.length === 0 ? ''
                            : running.length === 1 ? ' ' + running[0].name + ' is already running: restart it once so ' +
                                'Capture Engine sees it from the start (Vulkan games and HDR screenshots need that).'
                            : ' ' + running.length + ' of them are already running: restart them once so Capture Engine ' +
                                'sees them from the start (Vulkan games and HDR screenshots need that).');
                });
                if (result.ok) find.added(list(result.data, 'added'));
                return result;
            });
        }

        const strip = dom.el('div', { class: 'segmented games__views', attrs: { role: 'tablist', 'aria-label': 'Games' } });
        const buttons = VIEWS.map(function (item) {
            const button = dom.el('button', {
                class: 'segmented__option', attrs: { type: 'button', role: 'tab', 'data-view': item.id }, text: item.label
            });
            button.addEventListener('click', function () {
                ce.shell.setPref('gamesView', item.id);
                select(item.id);
            });
            strip.appendChild(button);
            return button;
        });
        const addButton = dom.el('button', {
            class: 'button button--primary', attrs: { type: 'button', title: 'Choose a game\'s program file yourself' }
        }, [ce.icons.create('plus'), dom.el('span', { text: 'Add a program' })]);
        addButton.addEventListener('click', function () { add(null); });

        const quick = ce.quickLaunch.build();
        const page = dom.el('div', { class: 'page' }, [
            dom.el('article', { class: 'card games' }, [
                dom.el('header', { class: 'games__head' }, [strip, addButton]),
                dom.el('div', { class: 'card__body' }, [mine.root, find.root])
            ]),
            quick
        ]);
        dom.append(host, [page]);

        function select(id) {
            view = id;
            VIEWS.forEach(function (item, index) {
                buttons[index].setAttribute('aria-selected', item.id === id ? 'true' : 'false');
                buttons[index].setAttribute('aria-checked', item.id === id ? 'true' : 'false');
            });
            mine.root.hidden = id !== 'mine';
            find.root.hidden = id !== 'find';
            quick.hidden = id !== 'mine';
            if (id === 'find' && listing && listing.state === 'never_scanned') find.scanOnce();
        }

        function show(next) {
            const first = listing === null;
            listing = next;
            const count = list(listing, 'profiles').length;
            buttons[0].textContent = VIEWS[0].label + (count === 0 ? '' : ' (' + count + ')');
            mine.show(listing);
            find.show(listing);
            // A page without a game of its own starts where games are found.
            if (first) select(count === 0 && listing.profilesAvailable === true ? 'find' : view);
        }

        // Another writer saved, or the stream came back after a break: either way the list is read again.
        const offSettings = ce.api.on('settings', load);
        const offConnection = ce.api.on('connection', function (state) {
            if (state === 'live') load();
        });
        select(view);
        load();

        return {
            destroy: function () {
                offSettings();
                offConnection();
                dom.clear(page);
            }
        };
    }

    ce.games = { mount: mount };
}(window.ce = window.ce || {}));
