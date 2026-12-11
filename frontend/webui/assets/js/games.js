// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Games page: the game profiles the settings hold, the installed games the desktop-user agent's scan found, and the
// Add game flow that turns one into the other.
//
// The wire is frontend/webui/webui_games_api.h's: `GET api/v1/games` answers the cached scan and the settings' profiles in
// one document, `POST api/v1/games/rescan` is the one request that walks, `POST api/v1/games/choose` opens the agent's
// folder picker and ranks the folder it answers, and `POST api/v1/games/add` writes one profile through the settings
// editor's own apply. Nothing here invents a field: an absent value renders as an em dash, and every state the document
// can be in has its own sentence - nothing looked for yet, nothing found, a pass that stopped at a budget, an agent that
// is not running.
//
// Every string reaches the DOM through textContent (js/dom.js), so a store's display name, a game path or a server
// sentence can never become markup. A profile is edited where the profile's settings live: the Edit action switches the
// settings editor's scope and opens the Recording page, so no second editor appears here (the plan's Games row: no
// settings on this page, the scope switcher edits the overrides).
//
// The launch action is the existing route: `POST api/v1/commands/target/launch` with the profile's own `launch` text, and
// that route decides whether the runtime or the desktop-user agent starts the program (webui_launch.h). The add is the
// settings editor's write path, so an add over a settings file that moved arrives as the same 409 the editor asks about.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const fmt = ce.format;

    const ROUTES = {
        list: 'api/v1/games',
        rescan: 'api/v1/games/rescan',
        choose: 'api/v1/games/choose',
        add: 'api/v1/games/add',
        remove: 'api/v1/games/remove'
    };

    // The launcher names the wire sends, in the words a store or a person uses.
    const LAUNCHER_LABELS = Object.freeze({
        steam: 'Steam',
        epic: 'Epic Games',
        ubisoft: 'Ubisoft Connect',
        ea: 'EA app',
        gog: 'GOG',
        xbox: 'Xbox',
        battlenet: 'Battle.net'
    });

    // The runtime's own decision about a profile's injection (the snapshot's `injection`), in words that say what it
    // means for a game with anti-cheat software: `safe` loads nothing into the game.
    const INJECTION_LABELS = Object.freeze({
        safe: 'No injection (anti-cheat safe)',
        injected: 'Injected: Capture Engine loads into the game'
    });

    const SAFETY_LABELS = Object.freeze({
        safe: 'Anti-cheat detected (no injection)',
        none: 'No anti-cheat marker found'
    });

    // The page the Edit action opens: the profile's own overrides are the recording settings a game needs most, and the
    // scope switcher there is what edits them.
    const EDIT_PAGE = 'recording';

    function toast(message, kind) {
        if (ce.shell && typeof ce.shell.toast === 'function') ce.shell.toast(message, kind || 'info');
    }

    function banner(message) {
        if (ce.shell && typeof ce.shell.banner === 'function') ce.shell.banner(message);
    }

    function labelOf(map, value, fallback) {
        if (typeof value !== 'string' || value === '') return fallback || fmt.DASH;
        return Object.prototype.hasOwnProperty.call(map, value) ? map[value] : fmt.DASH;
    }

    function pick(payload, name) {
        const source = payload && typeof payload === 'object' ? payload : {};
        return typeof source[name] === 'string' ? source[name] : '';
    }

    function list(payload, name) {
        const source = payload && typeof payload === 'object' ? payload : {};
        return Array.isArray(source[name]) ? source[name] : [];
    }

    // The posture of one game: a badge with the scan's suggestion and, behind it, the sentence the scan worded for the
    // marker it met. A game the walk met no marker in says exactly that, which is not a claim that it is unprotected.
    function posture(game) {
        const safe = pick(game, 'safety') === 'safe';
        const badge = dom.el('span', { class: safe ? 'badge badge--safe' : 'badge' }, [
            ce.icons.create(safe ? 'check' : 'question'),
            dom.el('span', { text: labelOf(SAFETY_LABELS, pick(game, 'safety'), 'No suggestion') })
        ]);
        const sentence = dom.el('p', { class: 'games__sentence' });
        const marker = pick(game, 'marker');
        const words = pick(game, 'sentence');
        if (words !== '') {
            sentence.textContent = words;
        } else if (!safe) {
            sentence.textContent = 'The scan found no anti-cheat marker in this game\'s folder.';
        }
        dom.show(sentence, sentence.textContent !== '');
        return { badge: badge, marker: marker, sentence: sentence };
    }

    // One row of a list: the words on the left, the actions on the right. `meta` is built by the caller. A row may
    // lead with a mark (a profile's monogram).
    function row(parts) {
        const words = dom.el('div', { class: 'games__words' }, parts.words);
        return dom.el('li', { class: parts.className || 'games__row' }, [
            parts.mark ? dom.el('div', { class: 'games__lead' }, [parts.mark, words]) : words,
            dom.el('div', { class: 'games__actions' }, parts.actions)
        ]);
    }

    // A game's monogram: up to two initials on a colour picked from its name, so a grid of profiles is told apart at a
    // glance without a picture the page does not have.
    function monogram(name) {
        const initials = String(name || '?').split(/[\s_.-]+/).filter(function (part) {
            return part !== '';
        }).slice(0, 2).map(function (part) {
            return part.charAt(0).toUpperCase();
        }).join('') || '?';
        const text = String(name || '');
        let hash = 0;
        for (let index = 0; index < text.length; index += 1) hash = (hash * 31 + text.charCodeAt(index)) % 360;
        const mark = dom.el('span', { class: 'games__avatar', attrs: { 'aria-hidden': 'true' }, text: initials });
        mark.style.setProperty('--hue', String(hash));
        return mark;
    }

    function meta(text) {
        return dom.el('p', { class: 'games__meta', text: text });
    }

    // The profile list ---------------------------------------------------------------------------------------

    function profileRow(profile, onLaunch, onEdit, onRemove) {
        const name = pick(profile, 'name');
        const selectors = list(profile, 'selectors').filter(function (item) {
            return typeof item === 'string' && item !== '';
        });
        const launch = pick(profile, 'launch');
        const overrides = profile && typeof profile.overrides === 'number' ? profile.overrides : 0;

        const words = [
            dom.el('span', { class: 'games__name', text: name }),
            dom.el('div', { class: 'games__badges' }, [
                dom.el('span', {
                    class: pick(profile, 'injection') === 'injected' ? 'badge badge--info' : 'badge badge--safe'
                }, [
                    ce.icons.create(pick(profile, 'injection') === 'injected' ? 'overlay' : 'shield'),
                    dom.el('span', { text: labelOf(INJECTION_LABELS, pick(profile, 'injection')) })
                ]),
                dom.el('span', {
                    class: 'games__count',
                    text: overrides === 1 ? '1 setting overridden' : overrides + ' settings overridden'
                })
            ]),
            meta(selectors.length === 0 ? 'No match rule: this profile matches nothing yet.' : 'Matches: ' +
                selectors.join(', ')),
            meta(launch === '' ? 'No program or link to start.' : 'Starts: ' + launch)
        ];

        const launchButton = dom.el('button', {
            class: 'button',
            attrs: { type: 'button', title: launch === '' ? 'This profile names no program' : 'Start ' + launch },
            text: 'Launch'
        });
        launchButton.disabled = launch === '';
        launchButton.addEventListener('click', function () {
            onLaunch(profile, launchButton);
        });
        const editButton = dom.el('button', {
            class: 'button button--quiet',
            attrs: { type: 'button', title: 'Edit this profile\'s settings' },
            text: 'Edit'
        });
        editButton.addEventListener('click', function () {
            onEdit(profile);
        });
        const removeButton = dom.el('button', {
            class: 'button button--quiet',
            attrs: { type: 'button', title: 'Remove this profile' },
            text: 'Remove'
        });
        let armed = false;
        let disarmTimer = 0;
        removeButton.addEventListener('click', function () {
            if (!armed) {
                armed = true;
                removeButton.textContent = 'Confirm remove';
                disarmTimer = window.setTimeout(function () {
                    armed = false;
                    removeButton.textContent = 'Remove';
                }, 5000);
                return;
            }
            window.clearTimeout(disarmTimer);
            armed = false;
            removeButton.textContent = 'Remove';
            onRemove(profile, removeButton);
        });
        return row({
            className: 'games__row games__row--tile',
            mark: monogram(name),
            words: words,
            actions: [launchButton, editButton, removeButton]
        });
    }

    function buildProfiles(onLaunch, onEdit, onRemove) {
        const listNode = dom.el('ul', { class: 'games__list games__list--tiles' });
        const empty = dom.el('p', { class: 'empty' });
        const head = dom.el('header', { class: 'card__head' }, [
            dom.el('h2', { class: 'card__title', text: 'Game profiles' })
        ]);
        return {
            root: dom.el('article', { class: 'card' }, [
                head,
                dom.el('div', { class: 'card__body' }, [empty, listNode])
            ]),
            list: listNode,
            empty: empty,
            onLaunch: onLaunch,
            onEdit: onEdit,
            onRemove: onRemove
        };
    }

    function renderProfiles(card, listing) {
        dom.clear(card.list);
        const profiles = list(listing, 'profiles');
        const available = listing && listing.profilesAvailable === true;
        dom.show(card.list, available && profiles.length > 0);
        dom.show(card.empty, !available || profiles.length === 0);
        if (!available) {
            card.empty.textContent = 'Capture Engine could not read the settings, so game profiles cannot be listed.';
            return;
        }
        if (profiles.length === 0) {
            card.empty.textContent = 'No game profiles yet. Add a game below and Capture Engine makes one.';
            return;
        }
        profiles.forEach(function (profile) {
            card.list.appendChild(profileRow(profile, card.onLaunch, card.onEdit, card.onRemove));
        });
    }

    // The installed games ------------------------------------------------------------------------------------

    function gameRow(game, onUse) {
        const name = pick(game, 'name');
        const launcher = labelOf(LAUNCHER_LABELS, pick(game, 'launcher'), fmt.DASH);
        const executable = pick(game, 'executable');
        const selector = pick(game, 'selector');
        const owner = pick(game, 'profile');
        const marks = posture(game);

        const words = [
            dom.el('span', { class: 'games__name', text: name }),
            dom.el('div', { class: 'games__badges' }, [
                dom.el('span', { class: 'games__count', text: launcher }),
                marks.badge
            ]),
            meta(executable === '' ? 'No program found.' : executable),
            meta(selector === '' ? 'No match rule.' : 'Matches: ' + selector),
            marks.sentence
        ];

        const action = dom.el('button', {
            class: owner === '' ? 'button button--primary' : 'button button--quiet',
            attrs: { type: 'button' },
            text: owner === '' ? 'Use' : 'Added: ' + owner
        });
        if (owner !== '') {
            // A game a profile already names is set up: the row says which profile, and there is nothing to add.
            action.disabled = true;
        } else {
            action.addEventListener('click', function () {
                onUse(game);
            });
        }
        return row({ words: words, actions: [action] });
    }

    function buildInstalled(onUse, onRescan) {
        const listNode = dom.el('ul', { class: 'games__list' });
        const sentence = dom.el('p', { class: 'card__hint' });
        const rescanButton = dom.el('button', {
            class: 'button',
            attrs: { type: 'button', title: 'Look for installed games again' },
            text: 'Find installed games'
        });
        rescanButton.addEventListener('click', function () {
            onRescan(rescanButton);
        });
        const head = dom.el('header', { class: 'card__head' }, [
            dom.el('h2', { class: 'card__title', text: 'Find a game' }),
            dom.el('div', { class: 'card__actions' }, [rescanButton])
        ]);
        return {
            root: dom.el('article', { class: 'card' }, [
                head,
                dom.el('div', { class: 'card__body' }, [sentence, listNode])
            ]),
            list: listNode,
            sentence: sentence,
            rescan: rescanButton,
            onUse: onUse
        };
    }

    function renderInstalled(card, listing) {
        dom.clear(card.list);
        const games = list(listing, 'games');
        const state = pick(listing, 'state');
        const words = pick(listing, 'sentence');
        dom.set(card.sentence, words);
        dom.show(card.sentence, words !== '');
        games.forEach(function (game) {
            card.list.appendChild(gameRow(game, card.onUse));
        });
        dom.show(card.list, games.length > 0);
        if (state === 'no_agent') {
            // Without the agent the page still adds a game by its program path, which is the form below; say so instead
            // of leaving an empty list that reads like a machine with no games.
            card.sentence.textContent = words + ' Add a game by its program path below.';
        }
    }

    // The Add game form --------------------------------------------------------------------------------------

    function buildAdd(onChoose, onAdd) {
        const program = dom.el('input', {
            class: 'input',
            attrs: {
                type: 'text',
                id: 'game-program',
                placeholder: 'C:\\Games\\Game\\game.exe',
                autocomplete: 'off',
                spellcheck: 'false'
            }
        });
        const name = dom.el('input', {
            class: 'input',
            attrs: { type: 'text', id: 'game-name', placeholder: 'The game\'s name', autocomplete: 'off', spellcheck: 'false' }
        });
        const chooseButton = dom.el('button', {
            class: 'button',
            attrs: { type: 'button', title: 'Choose the game\'s folder' },
            text: 'Choose a folder'
        });
        const addButton = dom.el('button', {
            class: 'button button--primary',
            attrs: { type: 'submit' },
            text: 'Add game'
        });
        addButton.disabled = true;
        // The preview's own lines: the folder the person chose and the posture the ranking reported, each with the row
        // classes the list uses so the card reads as one page.
        const folder = dom.el('p', { class: 'games__meta games__folder' });
        const postureLine = dom.el('p', { class: 'games__sentence games__posture' });
        const hint = dom.el('p', { class: 'field__hint' });

        const form = dom.el('form', { class: 'field' }, [
            dom.el('label', { class: 'field__label', attrs: { for: 'game-program' }, text: 'Program' }),
            dom.el('div', { class: 'field__row' }, [program, chooseButton]),
            dom.el('label', { class: 'field__label', attrs: { for: 'game-name' }, text: 'Profile name' }),
            name,
            folder,
            postureLine,
            dom.el('div', { class: 'card__actions' }, [addButton]),
            hint
        ]);
        const head = dom.el('header', { class: 'card__head' }, [
            dom.el('h2', { class: 'card__title', text: 'Add a game' })
        ]);
        const card = {
            root: dom.el('article', { class: 'card' }, [
                head,
                dom.el('div', { class: 'card__body' }, [
                    dom.el('p', {
                        class: 'card__hint',
                        text: 'Choose the game\'s folder and Capture Engine picks its program, or type the program yourself. ' +
                            'The profile it writes captures without loading anything into the game when the folder ' +
                            'carries an anti-cheat file.'
                    }),
                    form
                ])
            ]),
            program: program,
            name: name,
            choose: chooseButton,
            submit: addButton,
            folder: folder,
            posture: postureLine,
            hint: hint,
            // What the preview was told, so the commit sends the suggestion the ranking made rather than a guess.
            safety: 'none'
        };
        program.addEventListener('input', function () {
            card.submit.disabled = program.value.trim() === '';
            // The suggestion belongs to the executable the preview was taken of, so editing the program drops it: a
            // `safe` the scan met no marker for is not this game's, and keeping it would write a profile that never
            // loads CaptureEngine. The sentence said the same about the same executable, so it goes with it.
            card.safety = 'none';
            card.posture.textContent = '';
            hint.textContent = '';
        });
        name.addEventListener('input', function () {
            hint.textContent = '';
        });
        chooseButton.addEventListener('click', function () {
            onChoose(card);
        });
        form.addEventListener('submit', function (event) {
            event.preventDefault();
            onAdd(card);
        });
        return card;
    }

    // Fills the form from one answer: a chose preview (a folder the agent ranked) or one row of the installed list.
    function fillFrom(card, preview) {
        card.program.value = pick(preview, 'executable');
        card.name.value = pick(preview, 'name');
        card.safety = pick(preview, 'safety') === 'safe' ? 'safe' : 'none';
        card.submit.disabled = card.program.value === '';
        card.folder.textContent = '';
        card.posture.textContent = '';
        const words = pick(preview, 'sentence');
        if (words !== '' && card.safety === 'safe') {
            card.posture.textContent = words;
        }
        // A source that knows something the form cannot show says it here (a game known only by its name).
        card.hint.textContent = pick(preview, 'hint');
    }

    // Mount -------------------------------------------------------------------------------------------------

    function mount(host) {
        // The last listing the route answered; every render reads this and nothing else, so a control never shows a
        // state the document it came from does not carry.
        let listing = null;
        let busy = false;

        const add = buildAdd(function choose(card) {
            if (busy) return;
            busy = true;
            card.choose.disabled = true;
            card.hint.textContent = 'Choosing a folder\u2026';
            ce.api.send('POST', ROUTES.choose, {}).then(function (result) {
                busy = false;
                card.choose.disabled = false;
                card.hint.textContent = '';
                if (!result.ok) {
                    // One sentence, the server's own: the agent's refusal, or the reason it is not running.
                    card.hint.textContent = result.message;
                    return;
                }
                const answer = result.data || {};
                if (answer.cancelled === true) return;
                const folder = pick(answer, 'folder');
                if (answer.found !== true) {
                    card.folder.textContent = folder === '' ? '' : 'Folder: ' + folder;
                    card.hint.textContent = pick(answer, 'message') || 'No game program was found in that folder.';
                    return;
                }
                fillFrom(card, answer);
                card.folder.textContent = 'Folder: ' + folder;
            }, function () {
                busy = false;
                card.choose.disabled = false;
                card.hint.textContent = 'Capture Engine is not answering.';
            });
        }, function commit(card) {
            if (busy) return;
            const executable = card.program.value.trim();
            if (executable === '') return;
            busy = true;
            card.submit.disabled = true;
            card.hint.textContent = 'Adding the profile\u2026';
            // The base revision is the editor's: the add is an apply, so a settings file that moved under this page answers
            // the same 409 the editor asks about.
            const base = ce.store && typeof ce.store.revision === 'function' ? ce.store.revision() : 0;
            const body = {
                base_revision: base,
                name: card.name.value.trim(),
                executable: executable,
                safety: card.safety
            };
            ce.api.send('POST', ROUTES.add, body).then(function (result) {
                busy = false;
                card.submit.disabled = card.program.value.trim() === '';
                if (result.ok) {
                    const written = pick(result.data, 'name');
                    card.hint.textContent = '';
                    card.program.value = '';
                    card.name.value = '';
                    card.folder.textContent = '';
                    card.posture.textContent = '';
                    card.safety = 'none';
                    toast('Added the profile "' + (written === '' ? 'profile' : written) + '".');
                    // The settings moved, so the editor's base revision did too; a reload keeps a later apply from
                    // answering a conflict nobody caused. Drafts are the editor's, so a page holding unsaved work keeps it.
                    if (ce.store && typeof ce.store.anyDirty === 'function' && !ce.store.anyDirty() &&
                        typeof ce.store.reload === 'function') {
                        ce.store.reload();
                    }
                    load();
                    return;
                }
                card.hint.textContent = result.message;
                if (result.status === 409 && result.code === 'conflict') {
                    // The editor's own question, in this page's words: the settings moved, so the list is re-read and the
                    // person presses again.
                    banner('The settings changed while this page was open. The list was reloaded; add the game again.');
                    load();
                }
            }, function () {
                busy = false;
                card.submit.disabled = false;
                card.hint.textContent = 'Capture Engine is not answering.';
            });
        });

        const profiles = buildProfiles(function launch(profile, button) {
            const launchLine = pick(profile, 'launch');
            if (launchLine === '') return;
            button.disabled = true;
            ce.api.command('target/launch', { command: launchLine }).then(function (result) {
                button.disabled = false;
                if (!result.ok) {
                    toast(result.message, 'error');
                    return;
                }
                const started = result.data && typeof result.data.pid === 'number' ? result.data.pid : 0;
                toast(started > 0 ? 'Started ' + pick(profile, 'name') + ' (process ' + started + ').'
                                  : 'Started ' + pick(profile, 'name') + '.');
            }, function () {
                button.disabled = false;
                toast('Capture Engine is not answering.', 'error');
            });
        }, function edit(profile) {
            // The settings editor's own scope: no second editor on this page, and the row that changes a profile's
            // overrides is the row the scope switcher there shows.
            const name = pick(profile, 'name');
            if (ce.store && typeof ce.store.setScope === 'function') ce.store.setScope(name);
            if (ce.shell && typeof ce.shell.navigate === 'function') ce.shell.navigate(EDIT_PAGE);
        }, function remove(profile, button) {
            const name = pick(profile, 'name');
            if (name === '') return;
            button.disabled = true;
            const base = ce.store && typeof ce.store.revision === 'function' ? ce.store.revision() : 0;
            ce.api.send('POST', ROUTES.remove, { base_revision: base, name: name }).then(function (result) {
                button.disabled = false;
                if (!result.ok) {
                    toast(result.message || 'Could not remove that profile.', 'error');
                    if (result.status === 409 && ce.store && !ce.store.anyDirty()) ce.store.reload();
                    load();
                    return;
                }
                toast('Removed the profile "' + name + '".');
                if (ce.store && !ce.store.anyDirty()) ce.store.reload();
                load();
            }, function () {
                button.disabled = false;
                toast('Capture Engine is not answering.', 'error');
            });
        });

        // Every way of finding a game fills the one form: the program, the name and the posture the source suggested,
        // so the person still presses Add game and sees what will be written.
        function useFound(found) {
            fillFrom(add, found);
            add.name.focus && add.name.focus();
        }
        const installed = buildInstalled(function use(game) {
            useFound({
                executable: pick(game, 'executable'),
                name: pick(game, 'name'),
                safety: pick(game, 'safety'),
                sentence: pick(game, 'sentence')
            });
        }, function rescan(button) {
            if (busy) return;
            busy = true;
            button.disabled = true;
            installed.sentence.hidden = false;
            installed.sentence.textContent = 'Looking for installed games\u2026';
            ce.api.send('POST', ROUTES.rescan, {}).then(function (result) {
                busy = false;
                button.disabled = false;
                if (!result.ok) {
                    toast(result.message, 'error');
                    load();
                    return;
                }
                show(result.data || null);
            }, function () {
                busy = false;
                button.disabled = false;
                toast('Capture Engine is not answering.', 'error');
            });
        });

        // Recently detected and Running now (js/games_sources.js) share the installed card as tabs.
        const sources = ce.gamesSources ? ce.gamesSources.attach(installed, useFound) : null;

        const page = dom.el('div', { class: 'page' }, [
            profiles.root,
            installed.root,
            add.root,
            ce.quickLaunch.build()
        ]);
        dom.append(host, [page]);

        function show(next) {
            listing = next;
            renderProfiles(profiles, listing);
            renderInstalled(installed, listing);
            if (sources) sources.refresh();
        }

        function load() {
            ce.api.send('GET', ROUTES.list).then(function (result) {
                if (result.ok) {
                    show(result.data || null);
                    return;
                }
                // A refusal is the answer for the whole page: one sentence, and the profile list says it too.
                if (result.status >= 400) {
                    toast(result.message, 'error');
                    show({
                        state: 'failed',
                        sentence: result.message,
                        games: [],
                        profiles: [],
                        profilesAvailable: false,
                        total: 0
                    });
                }
            }, function () {
                toast('Capture Engine is not answering.', 'error');
            });
        }

        // The settings event means another writer saved: a profile may have appeared or gone, so the list is re-read. The
        // editor's own drafts stay its business and are not touched here.
        const offSettings = ce.api.on('settings', function () {
            load();
        });
        // Reconnecting after a dropped stream is a fresh look at the machine, which is cheaper than a stale list.
        const offConnection = ce.api.on('connection', function (state) {
            if (state === 'live') load();
        });

        show(null);
        load();

        return {
            destroy: function () {
                offSettings();
                offConnection();
                dom.clear(page);
            }
        };
    }

    ce.games = {
        mount: mount
    };
}(window.ce = window.ce || {}));
