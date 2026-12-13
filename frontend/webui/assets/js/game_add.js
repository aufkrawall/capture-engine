// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Add game dialog: the game's program, the name of its profile, and the one thing nobody but the person can decide -
// whether Capture Engine may load into this game.
//
// Every way to a game ends here: a row of the Find games lists arrives with its program and name filled in, and "Add a
// program" opens it empty, with Browse for the program file itself (`POST api/v1/games/choose`, the desktop-user
// agent's file dialog). Several games chosen in those lists open `openMany`: the names, and the same one question for
// all of them. Neither injection choice is preselected and Add stays disabled until one is made, so a game is never
// injected into because somebody pressed Enter. The rules and the words of the choice are js/game_profile.js's.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const CHOOSE_ROUTE = 'api/v1/games/choose';

    const CHOICES = [
        { id: 'without', injection: false, icon: 'shield', title: 'Without injection',
          text: 'Capture Engine stays outside the game. Choose this for online games. No overlay, frame rate limiter or ' +
              'graphics settings.' },
        { id: 'with', injection: true, icon: 'alert', title: 'With injection',
          text: 'Capture Engine loads into the game. Adds the overlay, the frame rate limiter and the graphics settings.' }
    ];

    function fileName(path) {
        return String(path || '').split(/[\\/]/).pop() || '';
    }

    function isAbsolutePath(path) {
        const text = String(path || '').trim();
        return /^[A-Za-z]:[\\/]/.test(text) || /^\\\\/.test(text);
    }

    function labelled(id, label, node) {
        return dom.el('div', { class: 'field' }, [
            dom.el('label', { class: 'field__label', attrs: { for: id }, text: label }), node
        ]);
    }

    // The question both dialogs ask: with or without injection (nothing preselected), the warning, and the capture
    // method once a choice is made. `onChange()` runs after every change; `route()` is null until a choice is made.
    function routeChoice(question, onChange) {
        let route = null;
        const method = dom.el('select', { class: 'select', attrs: { id: 'game-capture' } });
        const methodHelp = dom.el('p', { class: 'field__hint' });
        const methodField = labelled('game-capture', 'Capture method', method);
        methodField.appendChild(methodHelp);
        methodField.hidden = true;
        const risk = ce.gameProfile.warning();
        const cards = CHOICES.map(function (choice) {
            const input = dom.el('input', {
                class: 'choice__input', attrs: { type: 'radio', name: 'game-injection', value: choice.id }
            });
            input.addEventListener('change', function () {
                route = ce.gameProfile.withInjection(route || { injection: false, capture: 'inject' }, choice.injection);
                paint();
                onChange();
            });
            return dom.el('label', { class: 'choice choice--' + choice.id }, [
                input,
                ce.icons.create(choice.icon),
                dom.el('span', { class: 'choice__words' }, [
                    dom.el('span', { class: 'choice__title', text: choice.title }),
                    dom.el('span', { class: 'choice__text', text: choice.text })
                ])
            ]);
        });
        method.addEventListener('change', function () {
            route = { injection: route.injection, capture: method.value };
            paint();
            onChange();
        });

        function paint() {
            risk.hidden = route !== null && !route.injection;
            methodField.hidden = route === null;
            if (route === null) return;
            ce.gameProfile.fillMethods(method, route);
            methodHelp.textContent = ce.gameProfile.method(route.capture).help;
        }

        return {
            nodes: [
                dom.el('fieldset', { class: 'choices' }, [
                    dom.el('legend', { class: 'field__label', text: question }),
                    dom.el('div', { class: 'choices__cards' }, cards)
                ]),
                risk,
                methodField
            ],
            route: function () { return route; },
            focus: function () { cards[0].querySelector('input').focus(); }
        };
    }

    // `found` is what the caller knows about the game: `{ executable, name, launch, hint }`, all optional. `add(body)`
    // sends the profile and resolves `{ ok, message }`; the dialog stays open with the message when it was refused.
    function open(found, add) {
        const known = found || {};
        let launch = known.launch || '';
        let suggested = '';
        let busy = false;

        const program = dom.el('input', {
            class: 'input', attrs: { type: 'text', id: 'game-program', placeholder: 'C:\\Games\\Game\\game.exe',
                autocomplete: 'off', spellcheck: 'false' }
        });
        const name = dom.el('input', {
            class: 'input', attrs: { type: 'text', id: 'game-name', placeholder: 'The game\'s name', autocomplete: 'off',
                spellcheck: 'false' }
        });
        const browse = dom.el('button', {
            class: 'button', attrs: { type: 'button', title: 'Choose the game\'s program file' }, text: 'Browse'
        });
        const useSuggested = dom.el('button', { class: 'button button--small', attrs: { type: 'button' } });
        const suggestedText = dom.el('span');
        const suggestion = dom.el('p', { class: 'sheet__suggestion', hidden: true }, [suggestedText, useSuggested]);
        const matchPathInput = dom.el('input', {
            class: 'sheet__check-input', attrs: { type: 'checkbox', id: 'game-match-path' }
        });
        const matchPathText = dom.el('span', { text: 'Match full path instead of file name only' });
        const matchPath = dom.el('label', { class: 'sheet__check', attrs: { for: 'game-match-path' }, hidden: true }, [
            matchPathInput, matchPathText
        ]);
        const hint = dom.el('p', { class: 'field__hint' });
        const choice = routeChoice('How may Capture Engine record this game?', paint);
        const refusal = dom.el('p', { class: 'field__hint', attrs: { role: 'alert', 'data-tone': 'error' } });
        const cancel = dom.el('button', { class: 'button', attrs: { type: 'button' }, text: 'Cancel' });
        const submit = dom.el('button', {
            class: 'button button--primary', attrs: { type: 'submit' }, text: 'Add game'
        });

        const form = dom.el('form', { class: 'sheet__form' }, [
            dom.el('h2', { class: 'sheet__title', text: 'Add a game' }),
            dom.el('div', { class: 'field' }, [
                dom.el('label', { class: 'field__label', attrs: { for: 'game-program' }, text: 'Program' }),
                dom.el('div', { class: 'field__row' }, [program, browse]),
                matchPath,
                suggestion,
                hint
            ]),
            labelled('game-name', 'Name', name)
        ].concat(choice.nodes, [
            refusal,
            dom.el('footer', { class: 'sheet__actions' }, [cancel, submit])
        ]));
        const dialog = dom.el('dialog', { class: 'sheet', attrs: { 'aria-label': 'Add a game' } }, [form]);

        function paint() {
            const route = choice.route();
            const value = program.value.trim();
            const absolute = isAbsolutePath(value);
            matchPath.hidden = !absolute;
            if (absolute) matchPathText.textContent = 'Match full path instead of only ' + fileName(value);
            else matchPathInput.checked = false;
            submit.disabled = busy || route === null || value === '';
            submit.setAttribute('title', route === null ? 'Choose with or without injection first' : '');
            browse.disabled = busy;
        }

        // `suggested` is another program of the same folder that looks more like the game than the chosen one.
        function suggest(path) {
            suggestion.hidden = path === '';
            if (path === '') return;
            suggestedText.textContent = fileName(program.value) + ' may only start the game. This folder also has ' +
                fileName(path) + '.';
            useSuggested.textContent = 'Use ' + fileName(path);
            suggested = path;
        }

        useSuggested.addEventListener('click', function () {
            program.value = suggested;
            launch = '';
            suggest('');
            paint();
        });

        browse.addEventListener('click', function () {
            busy = true;
            refusal.textContent = '';
            hint.textContent = 'Choose the program in the window that opened\u2026';
            paint();
            ce.api.send('POST', CHOOSE_ROUTE, {}).then(function (result) {
                busy = false;
                hint.textContent = '';
                const answer = result.data || {};
                if (!result.ok) refusal.textContent = result.message;
                else if (answer.cancelled !== true) {
                    program.value = answer.executable || '';
                    name.value = answer.name || '';
                    launch = '';
                    if (answer.profile) hint.textContent = '"' + answer.profile + '" is already set up for this program.';
                    suggest(answer.suggested || '');
                }
                paint();
            });
        });
        program.addEventListener('input', function () {
            // What the store said about starting the game was about the program it found.
            launch = '';
            hint.textContent = '';
            refusal.textContent = '';
            suggest('');
            paint();
        });
        cancel.addEventListener('click', function () { dialog.close(); });
        dialog.addEventListener('close', function () { dialog.remove(); });
        form.addEventListener('submit', function (event) {
            event.preventDefault();
            if (submit.disabled) return;
            busy = true;
            refusal.textContent = '';
            paint();
            const route = choice.route();
            const body = {
                name: name.value.trim(), executable: program.value.trim(), injection: route.injection,
                capture: route.capture
            };
            if (!matchPath.hidden && matchPathInput.checked) body.match_path = true;
            if (launch !== '') body.launch = launch;
            add(body).then(function (result) {
                busy = false;
                if (result.ok) {
                    dialog.close();
                    return;
                }
                refusal.textContent = result.message;
                paint();
            });
        });

        program.value = known.executable || '';
        name.value = known.name || '';
        hint.textContent = known.hint || '';
        paint();
        document.body.appendChild(dialog);
        dialog.showModal();
        if (program.value === '') browse.focus();
        else choice.focus();
    }

    // Several games at once: `founds` are the rows' `found` objects (js/games_sources.js), each added under the name it
    // came with. `add(body)` sends `{ games, injection, capture }` and resolves `{ ok, message }`; the dialog stays open
    // with the message when it was refused, and nothing of a refused request was written.
    function openMany(founds, add) {
        let busy = false;
        const count = founds.length;
        const what = count + (count === 1 ? ' game' : ' games');
        const names = dom.el('ul', { class: 'sheet__games' }, founds.map(function (found) {
            return dom.el('li', { attrs: { title: found.executable || '' }, text: found.name || found.executable });
        }));
        const choice = routeChoice('How may Capture Engine record these games?', paint);
        const refusal = dom.el('p', { class: 'field__hint', attrs: { role: 'alert', 'data-tone': 'error' } });
        const cancel = dom.el('button', { class: 'button', attrs: { type: 'button' }, text: 'Cancel' });
        const submit = dom.el('button', { class: 'button button--primary', attrs: { type: 'submit' }, text: 'Add ' + what });
        const form = dom.el('form', { class: 'sheet__form' }, [
            dom.el('h2', { class: 'sheet__title', text: 'Add ' + what }),
            dom.el('p', { class: 'sheet__text', text: 'Each game gets its own profile, named as listed. The answer below is ' +
                'the same for all of them; a game can be changed on its own line afterwards.' }),
            names
        ].concat(choice.nodes, [refusal, dom.el('footer', { class: 'sheet__actions' }, [cancel, submit])]));
        const dialog = dom.el('dialog', { class: 'sheet', attrs: { 'aria-label': 'Add ' + what } }, [form]);

        function paint() {
            submit.disabled = busy || choice.route() === null;
            submit.setAttribute('title', choice.route() === null ? 'Choose with or without injection first' : '');
        }

        cancel.addEventListener('click', function () { dialog.close(); });
        dialog.addEventListener('close', function () { dialog.remove(); });
        form.addEventListener('submit', function (event) {
            event.preventDefault();
            if (submit.disabled) return;
            busy = true;
            refusal.textContent = '';
            paint();
            const route = choice.route();
            const games = founds.map(function (found) {
                const game = { name: found.name || '', executable: found.executable || '' };
                if (found.launch) game.launch = found.launch;
                return game;
            });
            add({ games: games, injection: route.injection, capture: route.capture }).then(function (result) {
                busy = false;
                if (result.ok) {
                    dialog.close();
                    return;
                }
                refusal.textContent = result.message;
                paint();
            });
        });

        paint();
        document.body.appendChild(dialog);
        dialog.showModal();
        choice.focus();
    }

    // Edits an existing profile's name, process selector (file name, partial path, or absolute path) and optional
    // launch command. `save(body)` resolves `{ ok, message }`; the dialog stays open with the message when refused.
    function openEdit(profile, save) {
        const current = profile || {};
        const originalName = typeof current.name === 'string' ? current.name : '';
        const originalProcess = typeof current.process === 'string' && current.process !== ''
            ? current.process
            : (Array.isArray(current.selectors) && typeof current.selectors[0] === 'string' ? current.selectors[0] : '');
        const originalLaunch = typeof current.launch === 'string' ? current.launch : '';
        let busy = false;

        const nameInput = dom.el('input', {
            class: 'input', attrs: { type: 'text', id: 'game-edit-name', placeholder: 'The game\'s name',
                autocomplete: 'off', spellcheck: 'false' }
        });
        const processInput = dom.el('input', {
            class: 'input', attrs: { type: 'text', id: 'game-edit-process',
                placeholder: 'game.exe or C:\\Games\\Game\\game.exe', autocomplete: 'off', spellcheck: 'false' }
        });
        const browse = dom.el('button', {
            class: 'button', attrs: { type: 'button', title: 'Choose the game\'s program file' }, text: 'Browse'
        });
        const useNameOnly = dom.el('button', { class: 'button button--small', attrs: { type: 'button' } });
        const shortenText = dom.el('span', { text: 'Matching the exact path.' });
        const shortenRow = dom.el('p', { class: 'sheet__suggestion', hidden: true }, [shortenText, useNameOnly]);
        const processHint = dom.el('p', {
            class: 'field__hint',
            text: 'Use a file name (game.exe), a partial path (Folder\\game.exe), or a full path.'
        });
        const launchInput = dom.el('input', {
            class: 'input', attrs: { type: 'text', id: 'game-edit-launch',
                placeholder: 'Optional start command (leave empty to disable Launch)', autocomplete: 'off',
                spellcheck: 'false' }
        });
        const refusal = dom.el('p', { class: 'field__hint', attrs: { role: 'alert', 'data-tone': 'error' } });
        const cancel = dom.el('button', { class: 'button', attrs: { type: 'button' }, text: 'Cancel' });
        const submit = dom.el('button', {
            class: 'button button--primary', attrs: { type: 'submit' }, text: 'Save changes'
        });

        const form = dom.el('form', { class: 'sheet__form' }, [
            dom.el('h2', { class: 'sheet__title', text: 'Edit game profile' }),
            labelled('game-edit-name', 'Profile name', nameInput),
            dom.el('div', { class: 'field' }, [
                dom.el('label', { class: 'field__label', attrs: { for: 'game-edit-process' }, text: 'Program (.exe or path)' }),
                dom.el('div', { class: 'field__row' }, [processInput, browse]),
                shortenRow,
                processHint
            ]),
            labelled('game-edit-launch', 'Start command', launchInput),
            refusal,
            dom.el('footer', { class: 'sheet__actions' }, [cancel, submit])
        ]);
        const dialog = dom.el('dialog', { class: 'sheet', attrs: { 'aria-label': 'Edit game profile' } }, [form]);

        function paint() {
            const value = processInput.value.trim();
            const hasPath = value.indexOf('\\') >= 0 || value.indexOf('/') >= 0;
            const leaf = fileName(value);
            shortenRow.hidden = !hasPath || leaf === '';
            if (!shortenRow.hidden) useNameOnly.textContent = 'Use ' + leaf + ' only';
            submit.disabled = busy || nameInput.value.trim() === '' || value === '';
            browse.disabled = busy;
        }

        useNameOnly.addEventListener('click', function () {
            processInput.value = fileName(processInput.value.trim());
            refusal.textContent = '';
            paint();
        });
        browse.addEventListener('click', function () {
            busy = true;
            refusal.textContent = '';
            paint();
            ce.api.send('POST', CHOOSE_ROUTE, {}).then(function (result) {
                busy = false;
                const answer = result.data || {};
                if (!result.ok) refusal.textContent = result.message;
                else if (answer.cancelled !== true && answer.executable) {
                    processInput.value = answer.executable;
                    if (launchInput.value.trim() === '') launchInput.value = '"' + answer.executable + '"';
                }
                paint();
            });
        });
        [nameInput, processInput, launchInput].forEach(function (field) {
            field.addEventListener('input', function () {
                refusal.textContent = '';
                paint();
            });
        });
        cancel.addEventListener('click', function () { dialog.close(); });
        dialog.addEventListener('close', function () { dialog.remove(); });
        form.addEventListener('submit', function (event) {
            event.preventDefault();
            if (submit.disabled) return;
            busy = true;
            refusal.textContent = '';
            paint();
            save({
                name: originalName,
                new_name: nameInput.value.trim(),
                process: processInput.value.trim(),
                launch: launchInput.value.trim()
            }).then(function (result) {
                busy = false;
                if (result.ok) {
                    dialog.close();
                    return;
                }
                refusal.textContent = result.message;
                paint();
            });
        });

        nameInput.value = originalName;
        processInput.value = originalProcess;
        launchInput.value = originalLaunch;
        paint();
        document.body.appendChild(dialog);
        dialog.showModal();
        nameInput.focus();
    }

    ce.gameAdd = { open: open, openMany: openMany, openEdit: openEdit };
}(window.ce = window.ce || {}));
