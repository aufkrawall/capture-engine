// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Quick launch, the last card of the Games page: starts a program or a launcher command once, without a profile.
//
// The launch is the profile list's own route, `POST api/v1/commands/target/launch`; the route decides who starts the
// program (webui_launch.h), and a refusal is shown as its own sentence under the field.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    function build() {
        const input = dom.el('input', {
            class: 'input',
            attrs: {
                type: 'text',
                id: 'launch-command',
                placeholder: 'Path or command line',
                autocomplete: 'off',
                spellcheck: 'false'
            }
        });
        const button = dom.el('button', {
            class: 'button',
            attrs: { type: 'submit' },
            text: 'Launch'
        });
        const hint = dom.el('p', { class: 'field__hint' });
        const form = dom.el('form', { class: 'field' }, [
            dom.el('label', { class: 'field__label', attrs: { for: 'launch-command' }, text: 'Program or launcher' }),
            dom.el('div', { class: 'field__row' }, [input, button]),
            hint
        ]);
        let launching = false;

        function paint() {
            button.disabled = launching || input.value.trim() === '';
        }

        function settle(message) {
            launching = false;
            if (message === '') {
                input.value = '';
                hint.removeAttribute('data-tone');
            } else {
                hint.setAttribute('data-tone', 'error');
            }
            hint.textContent = message;
            paint();
        }

        input.addEventListener('input', paint);
        form.addEventListener('submit', function (event) {
            event.preventDefault();
            const commandLine = input.value.trim();
            if (commandLine === '' || launching) return;
            launching = true;
            hint.textContent = '';
            paint();
            ce.api.command('target/launch', { command: commandLine }).then(function (result) {
                settle(result.ok ? '' : result.message);
            }, function () {
                settle('Capture Engine is not answering.');
            });
        });
        paint();

        return dom.el('article', { class: 'card quick-launch' }, [
            dom.el('header', { class: 'card__head' }, [dom.el('h2', { class: 'card__title', text: 'Quick launch' })]),
            dom.el('div', { class: 'card__body' }, [
                dom.el('p', { class: 'card__hint', text: 'Starts something once, without adding it to your games.' }),
                form
            ])
        ]);
    }

    ce.quickLaunch = { build: build };
}(window.ce = window.ce || {}));
