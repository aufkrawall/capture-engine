// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// How one game is captured: whether Capture Engine loads into it, and where its video comes from.
//
// The two facts belong together - the in-game hook needs injection - and they are shown in three places: the games
// list, the Add game dialog and the card on top of a profile's settings pages. Their words, their rules and the warning
// live here once, so no place can say something else. A route is `{ injection: true|false, capture: <method id> }`, the
// same two facts webui_games_api.h's add and capture routes take.
//
// Every game gets the same warning. Which anti-cheat software a game uses, and whether it has an online mode, cannot be
// read from its files, so nothing here ever calls a game safe to inject into.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    const INJECT = 'inject';
    // What a game without injection records with. Windows capture replaces the hardware mouse pointer on screen.
    const WITHOUT_INJECTION = 'dxgi_dup';

    const METHODS = [
        { id: INJECT, label: 'In-game hook', help: 'Records the game\'s own frames, whatever covers its window.' },
        { id: 'dxgi_dup', label: 'Desktop Duplication (DXGI)',
          help: 'Records the whole monitor the game is on, without touching the game.' },
        { id: 'wgc', label: 'Windows Graphics Capture (WGC)',
          help: 'Records the game\'s window, without touching the game. Windows may draw a slower mouse pointer ' +
              'while it records.' },
        { id: 'none', label: 'No video', help: 'Records no video of this game.' },
        // Offered only where a profile already says it: what it means changes with a setting on another page.
        { id: 'inherit', label: 'Global capture method', help: 'Follows the capture method of the global settings.',
          onlyCurrent: true }
    ];

    const WARNING = 'Injection loads Capture Engine into the game. Anti-cheat software in online games can detect that ' +
        'and ban your account, and Capture Engine cannot tell which games are affected.';

    function method(id) {
        return METHODS.filter(function (item) { return item.id === id; })[0] || METHODS[3];
    }

    // The route after the injection switch was pressed. The in-game hook is what injection is for, and what cannot work
    // without it; a method that follows the global settings could end up there too.
    function withInjection(route, on) {
        if (on) return { injection: true, capture: INJECT };
        const kept = route.capture !== INJECT && route.capture !== 'inherit';
        return { injection: false, capture: kept ? route.capture : WITHOUT_INJECTION };
    }

    // The route of a listed profile (the games listing and the settings snapshot spell both facts the same way).
    function routeOf(profile) {
        const source = profile || {};
        return { injection: source.injection === 'injected', capture: method(source.capture).id };
    }

    // The route of a profile as the settings editor holds it: the stored one with this page's unsaved changes on top.
    function editedRoute(name) {
        const saved = routeOf(ce.store.scopes().filter(function (scope) { return scope.name === name; })[0]);
        const edits = ce.store.at(name);
        const injection = edits.origin('dll_injection') === 'draft' ? edits.value('dll_injection') : '';
        return {
            injection: injection === '' ? saved.injection : injection === 'always',
            capture: edits.origin('video_capture') === 'draft' ? method(edits.value('video_capture')).id : saved.capture
        };
    }

    function editRoute(name, route) {
        const edits = ce.store.at(name);
        edits.set('video_capture', route.capture);
        edits.set('dll_injection', route.injection ? 'always' : 'never');
    }

    // True for a setting only the DLL inside the game reads, in a profile whose game it is not loaded into.
    function blocked(key) {
        const scope = ce.store.scope();
        if (scope === 'global') return false;
        return ce.store.flags(key).indexOf('needs_injection') >= 0 && !editedRoute(scope).injection;
    }

    // How the apply bar and the search name the two settings, which no layout row shows.
    const ROWS = [
        { key: 'video_capture', label: 'Capture method of this game', widget: 'select',
          value_labels: METHODS.reduce(function (labels, item) {
              labels[item.id] = item.label;
              return labels;
          }, {}) },
        { key: 'dll_injection', label: 'Injection', widget: 'select',
          value_labels: { always: 'On', never: 'Off', when_needed: 'When needed' } }
    ];

    // Nodes --------------------------------------------------------------------------------------------------

    // A game's monogram: up to two initials on a colour picked from its name, so a list is told apart at a glance
    // without a picture the page does not have.
    function monogram(name) {
        const text = String(name || '');
        const initials = text.split(/[\s_.-]+/).filter(function (part) {
            return part !== '';
        }).slice(0, 2).map(function (part) {
            return part.charAt(0).toUpperCase();
        }).join('') || '?';
        let hash = 0;
        for (let index = 0; index < text.length; index += 1) hash = (hash * 31 + text.charCodeAt(index)) % 360;
        const mark = dom.el('span', { class: 'games__avatar', attrs: { 'aria-hidden': 'true' }, text: initials });
        mark.style.setProperty('--hue', String(hash));
        return mark;
    }

    function warning() {
        return dom.el('p', { class: 'inject-warning', attrs: { role: 'note' } }, [
            ce.icons.create('alert'),
            dom.el('span', { text: WARNING })
        ]);
    }

    function fillMethods(select, route) {
        dom.clear(select);
        METHODS.forEach(function (item) {
            if (item.onlyCurrent && route.capture !== item.id) return;
            const impossible = item.id === INJECT && !route.injection;
            const option = dom.el('option', {
                attrs: { value: item.id }, text: impossible ? item.label + ' (needs injection)' : item.label
            });
            option.disabled = impossible;
            select.appendChild(option);
        });
        select.value = route.capture;
        select.setAttribute('title', method(route.capture).help);
    }

    // Asks before Capture Engine starts loading into a game. Resolves true for "Turn on".
    function confirmInjection(name) {
        return new Promise(function (resolve) {
            let answer = false;
            const cancel = dom.el('button', { class: 'button', attrs: { type: 'button' }, text: 'Cancel' });
            const accept = dom.el('button', {
                class: 'button button--primary', attrs: { type: 'button' }, text: 'Turn injection on'
            });
            const dialog = dom.el('dialog', { class: 'sheet sheet--small', attrs: { 'aria-label': 'Turn injection on' } }, [
                dom.el('h2', { class: 'sheet__title', text: 'Turn injection on for ' + name + '?' }),
                dom.el('p', {
                    class: 'sheet__text',
                    text: 'It gives you the overlay, the frame rate limiter and the graphics settings in this game.'
                }),
                warning(),
                dom.el('footer', { class: 'sheet__actions' }, [cancel, accept])
            ]);
            cancel.addEventListener('click', function () { dialog.close(); });
            accept.addEventListener('click', function () {
                answer = true;
                dialog.close();
            });
            dialog.addEventListener('close', function () {
                dialog.remove();
                resolve(answer);
            });
            document.body.appendChild(dialog);
            dialog.showModal();
            cancel.focus();
        });
    }

    // The injection switch and the capture method of one game. `onChange(route)` gets the next route after a press;
    // `set(route)` shows one, and `busy(true)` locks both while a change is being saved.
    function controls(name, onChange) {
        let shown = { injection: false, capture: WITHOUT_INJECTION };
        let locked = false;
        const emblem = dom.el('span', { class: 'capture__emblem' });
        const toggle = dom.el('input', {
            class: 'switch__input', attrs: { type: 'checkbox', 'aria-label': 'Injection for ' + name }
        });
        const word = dom.el('span', { class: 'switch__word' });
        const field = dom.el('label', { class: 'switch capture__switch' }, [
            toggle, dom.el('span', { class: 'switch__track', attrs: { 'aria-hidden': 'true' } }), emblem, word
        ]);
        const select = dom.el('select', {
            class: 'select capture__method', attrs: { 'aria-label': 'Capture method for ' + name }
        });

        function paint() {
            toggle.checked = shown.injection;
            toggle.disabled = locked;
            select.disabled = locked;
            word.textContent = shown.injection ? 'On' : 'Off';
            field.classList.toggle('capture__switch--on', shown.injection);
            field.setAttribute('title', shown.injection ? WARNING
                : 'Capture Engine stays outside this game.');
            dom.clear(emblem);
            emblem.appendChild(ce.icons.create(shown.injection ? 'alert' : 'shield'));
            fillMethods(select, shown);
        }

        toggle.addEventListener('change', function () {
            const on = toggle.checked;
            // The switch keeps showing what is true until the question is answered.
            toggle.checked = shown.injection;
            if (!on) {
                onChange(withInjection(shown, false));
                return;
            }
            confirmInjection(name).then(function (yes) {
                if (yes) onChange(withInjection(shown, true));
                toggle.focus();
            });
        });
        select.addEventListener('change', function () {
            onChange({ injection: shown.injection, capture: select.value });
        });
        paint();

        return {
            injection: field,
            capture: select,
            focus: function () { toggle.focus(); },
            set: function (route) {
                shown = route;
                paint();
            },
            busy: function (on) {
                locked = on;
                paint();
            }
        };
    }

    // The card on top of a profile's settings pages. It edits the settings editor's draft, so the apply bar saves it
    // with everything else on the page.
    function card(name) {
        const parts = controls(name, function (route) {
            editRoute(name, route);
        });
        const help = dom.el('p', { class: 'this-game__help' });
        const origin = dom.el('span', { class: 'setting__origin', text: 'Not applied yet' });
        const note = dom.el('p', { class: 'this-game__off', hidden: true }, [
            ce.icons.create('info'), dom.el('span', { text: 'The settings that need injection are grayed out.' })
        ]);
        const risk = warning();
        const node = dom.el('section', { class: 'card this-game', attrs: { 'aria-label': 'How ' + name + ' is captured' } }, [
            dom.el('div', { class: 'this-game__head' }, [
                monogram(name),
                dom.el('div', { class: 'this-game__words' }, [
                    dom.el('h2', { class: 'this-game__name' }, [name, origin]),
                    dom.el('p', {
                        class: 'this-game__hint',
                        text: 'These pages now change this game only. What you leave alone comes from the global settings.'
                    })
                ])
            ]),
            dom.el('div', { class: 'this-game__controls' }, [
                dom.el('div', { class: 'this-game__control' }, [
                    dom.el('span', { class: 'this-game__label', text: 'Injection' }), parts.injection
                ]),
                dom.el('div', { class: 'this-game__control' }, [
                    dom.el('span', { class: 'this-game__label', text: 'Capture method' }), parts.capture
                ]),
                help
            ]),
            risk,
            note
        ]);
        return {
            node: node,
            focus: parts.focus,
            // `grayed` is whether the tab on screen has a setting the missing injection takes away.
            update: function (grayed) {
                const route = editedRoute(name);
                const edits = ce.store.at(name);
                const dirty = edits.origin('video_capture') === 'draft' || edits.origin('dll_injection') === 'draft';
                parts.set(route);
                help.textContent = method(route.capture).help;
                origin.hidden = !dirty;
                node.classList.toggle('card--dirty', dirty);
                risk.hidden = !route.injection;
                note.hidden = !grayed;
            }
        };
    }

    ce.gameProfile = {
        METHODS: METHODS,
        WARNING: WARNING,
        ROWS: ROWS,
        method: method,
        withInjection: withInjection,
        routeOf: routeOf,
        editedRoute: editedRoute,
        blocked: blocked,
        monogram: monogram,
        warning: warning,
        fillMethods: fillMethods,
        controls: controls,
        card: card
    };
}(window.ce = window.ce || {}));
