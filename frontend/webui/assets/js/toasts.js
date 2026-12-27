// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The short lines that appear at the bottom right: what was done, what was saved, and what failed.
//
// A line that says something worked leaves on its own. A failure stays until it is closed: it is what a person has to
// read, and often has to pass on.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    const TOAST_MS = 4000;
    const TOAST_ACTION_MS = 7000;
    const MAX_ERROR_TOASTS = 3;

    // `kind` is 'error' or anything else; `actions` (`[{ label, onClick }]`) are the buttons of a line that is no error.
    function show(message, kind, actions) {
        const host = document.getElementById('toasts');
        if (typeof message !== 'string' || message === '' || !host) return;
        const list = Array.isArray(actions) ? actions.filter(function (item) {
            return item && typeof item.label === 'string' && typeof item.onClick === 'function';
        }) : [];
        let node;
        if (kind === 'error') {
            const shown = Array.from(host.querySelectorAll('.toast--error'));
            // The same failure again replaces its earlier line, and a page that keeps failing keeps the newest ones.
            const same = shown.filter(function (item) { return item.textContent === message; });
            const kept = shown.filter(function (item) { return same.indexOf(item) < 0; });
            same.concat(kept.slice(0, Math.max(0, kept.length - MAX_ERROR_TOASTS + 1)))
                .forEach(function (item) { item.remove(); });
            const close = dom.el('button', {
                class: 'toast__close',
                attrs: { type: 'button', title: 'Close', 'aria-label': 'Close' }
            }, [ce.icons.create('close')]);
            close.addEventListener('click', function () { node.remove(); });
            node = dom.el('div', { class: 'toast toast--error' }, [
                dom.el('span', { class: 'toast__text', text: message }), close
            ]);
        } else if (list.length === 0) {
            node = dom.el('div', { class: 'toast', text: message });
        } else {
            const buttons = list.map(function (action) {
                const button = dom.el('button', {
                    class: 'button button--quiet toast__action',
                    attrs: { type: 'button' },
                    text: action.label
                });
                button.addEventListener('click', function () {
                    action.onClick();
                    node.remove();
                });
                return button;
            });
            node = dom.el('div', { class: 'toast toast--actions' }, [
                dom.el('span', { class: 'toast__text', text: message }),
                dom.el('div', { class: 'toast__actions' }, buttons)
            ]);
        }
        host.appendChild(node);
        if (kind === 'error') return;
        window.setTimeout(function () {
            node.remove();
        }, list.length === 0 ? TOAST_MS : TOAST_ACTION_MS);
    }

    ce.toasts = { show: show };
}(window.ce = window.ce || {}));
