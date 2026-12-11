// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Add game dialog: the game's program, the name of its profile, and the one thing nobody but the person can decide -
// whether Capture Engine may load into this game.
//
// Every way to a game ends here: a row of the Find games lists arrives with its program and name filled in, and "Add a
// program" opens it empty, with Browse for the program file itself (`POST api/v1/games/choose`, the desktop-user
// agent's file dialog). Neither injection choice is preselected and Add stays disabled until one is made, so a game is
// never injected into because somebody pressed Enter. The rules and the words of the choice are js/game_profile.js's.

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

    function labelled(id, label, node) {
        return dom.el('div', { class: 'field' }, [
            dom.el('label', { class: 'field__label', attrs: { for: id }, text: label }), node
        ]);
    }

    // `found` is what the caller knows about the game: `{ executable, name, launch, hint }`, all optional. `add(body)`
    // sends the profile and resolves `{ ok, message }`; the dialog stays open with the message when it was refused.
    function open(found, add) {
        const known = found || {};
        let launch = known.launch || '';
        let suggested = '';
        let route = null;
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
        const hint = dom.el('p', { class: 'field__hint' });
        const method = dom.el('select', { class: 'select', attrs: { id: 'game-capture' } });
        const methodHelp = dom.el('p', { class: 'field__hint' });
        const methodField = labelled('game-capture', 'Capture method', method);
        methodField.appendChild(methodHelp);
        methodField.hidden = true;
        const risk = ce.gameProfile.warning();
        const refusal = dom.el('p', { class: 'field__hint', attrs: { role: 'alert', 'data-tone': 'error' } });
        const cancel = dom.el('button', { class: 'button', attrs: { type: 'button' }, text: 'Cancel' });
        const submit = dom.el('button', {
            class: 'button button--primary', attrs: { type: 'submit' }, text: 'Add game'
        });

        const choices = CHOICES.map(function (choice) {
            const input = dom.el('input', {
                class: 'choice__input', attrs: { type: 'radio', name: 'game-injection', value: choice.id }
            });
            input.addEventListener('change', function () {
                route = ce.gameProfile.withInjection(route || { injection: false, capture: 'inject' }, choice.injection);
                paint();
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

        const form = dom.el('form', { class: 'sheet__form' }, [
            dom.el('h2', { class: 'sheet__title', text: 'Add a game' }),
            dom.el('div', { class: 'field' }, [
                dom.el('label', { class: 'field__label', attrs: { for: 'game-program' }, text: 'Program' }),
                dom.el('div', { class: 'field__row' }, [program, browse]),
                suggestion,
                hint
            ]),
            labelled('game-name', 'Name', name),
            dom.el('fieldset', { class: 'choices' }, [
                dom.el('legend', { class: 'field__label', text: 'How may Capture Engine record this game?' }),
                dom.el('div', { class: 'choices__cards' }, choices)
            ]),
            risk,
            methodField,
            refusal,
            dom.el('footer', { class: 'sheet__actions' }, [cancel, submit])
        ]);
        const dialog = dom.el('dialog', { class: 'sheet', attrs: { 'aria-label': 'Add a game' } }, [form]);

        function paint() {
            submit.disabled = busy || route === null || program.value.trim() === '';
            submit.setAttribute('title', route === null ? 'Choose with or without injection first' : '');
            browse.disabled = busy;
            risk.hidden = route !== null && !route.injection;
            methodField.hidden = route === null;
            if (route === null) return;
            ce.gameProfile.fillMethods(method, route);
            methodHelp.textContent = ce.gameProfile.method(route.capture).help;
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
        method.addEventListener('change', function () {
            route = { injection: route.injection, capture: method.value };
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
            const body = {
                name: name.value.trim(), executable: program.value.trim(), injection: route.injection,
                capture: route.capture
            };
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
        else choices[0].querySelector('input').focus();
    }

    ce.gameAdd = { open: open };
}(window.ce = window.ce || {}));
