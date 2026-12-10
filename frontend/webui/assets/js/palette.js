// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The command palette behind Ctrl+K (the web UI plan, section 9.3): one search field over the pages, the game profiles,
// the actions the shell can perform, and every settings row - the row's own words and its help text, so a person who
// remembers a sentence finds the setting.
//
// The palette owns no items of its own. A module registers a source (`ce.palette.register(name, provider)`), the
// provider answers the items it currently offers, and the palette asks every source when it opens. That keeps the
// settings page able to add three hundred rows and every other page free of them, and it means a row can only be
// offered while the page that shows it is mounted.
//
// A dialog element carries the focus trap and Escape; nothing here invents either. A press outside the box and the X
// beside the field close it too, because a search that only Escape ends reads as a mode the page is stuck in.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const MAX_RESULTS = 40;

    const sources = new Map();
    let dialog = null;
    let input = null;
    let list = null;
    let status = null;
    let state = null;

    function register(name, provider) {
        if (typeof name !== 'string' || typeof provider !== 'function') return function off() {};
        sources.set(name, provider);
        return function off() {
            if (sources.get(name) === provider) sources.delete(name);
        };
    }

    // Every item every mounted source offers, in registration order.
    function collect() {
        const items = [];
        sources.forEach(function (provider) {
            let offered = [];
            try {
                offered = provider() || [];
            } catch (error) {
                offered = [];
            }
            offered.forEach(function (item) {
                if (item && typeof item.label === 'string' && typeof item.run === 'function') items.push(item);
            });
        });
        return items;
    }

    // Prefix match beats a match in the middle of the label, which beats an INI key, hint, or help text match: the
    // item a person means is usually the one whose own words they typed.
    function score(item, query) {
        const label = item.label.toLowerCase();
        const key = (item.key || '').toLowerCase();
        const hint = (item.hint || '').toLowerCase();
        const keywords = (item.keywords || '').toLowerCase();
        if (query === '') return 1;
        if (label.startsWith(query)) return 5;
        const inLabel = label.indexOf(query);
        if (inLabel >= 0) return 4 - Math.min(1.5, inLabel / 40);
        if (key !== '' && key.indexOf(query) >= 0) return 2.5;
        if (hint.indexOf(query) >= 0) return 1.5;
        if (keywords !== '' && keywords.indexOf(query) >= 0) return 1;
        return 0;
    }

    // The best results first, kept together by group: the group of the best match leads, so every heading appears once
    // and the first row is still the best match of all. Nothing typed yet is no ranking: the sources' own order stands -
    // pages, games, actions - with the settings after them.
    function matches(query) {
        const folded = query.trim().toLowerCase();
        const ranked = collect().map(function (item) {
            return { item: item, rank: score(item, folded) };
        }).filter(function (entry) {
            return entry.rank > 0;
        }).sort(function (left, right) {
            if (folded === '') return 0;
            if (left.rank !== right.rank) return right.rank - left.rank;
            return left.item.label < right.item.label ? -1 : (left.item.label > right.item.label ? 1 : 0);
        }).slice(0, MAX_RESULTS);
        const groups = new Map();
        ranked.forEach(function (entry) {
            const group = entry.item.group || '';
            if (!groups.has(group)) groups.set(group, []);
            groups.get(group).push(entry.item);
        });
        return Array.prototype.concat.apply([], Array.from(groups.values()));
    }

    function paint() {
        dom.clear(list);
        const results = matches(input.value);
        state.results = results;
        if (results.length === 0) {
            state.active = 0;
            input.removeAttribute('aria-activedescendant');
            list.appendChild(dom.el('li', { class: 'palette__empty', text: 'Nothing matches that.' }));
            status.textContent = 'No result';
            return;
        }
        state.active = Math.min(state.active, results.length - 1);
        let group = '';
        results.forEach(function (item, index) {
            const itemGroup = item.group || '';
            if (itemGroup !== group) {
                group = itemGroup;
                list.appendChild(dom.el('li', { class: 'palette__group', attrs: { role: 'presentation' },
                    text: group }));
            }
            const option = dom.el('li', {
                class: 'palette__item',
                attrs: {
                    role: 'option',
                    'aria-selected': index === state.active ? 'true' : 'false',
                    id: 'palette-option-' + index
                }
            }, [
                ce.icons.create(item.icon || 'settings'),
                dom.el('span', { class: 'palette__label', text: item.label }),
                item.hint ? dom.el('span', { class: 'palette__hint', text: item.hint }) : null
            ]);
            option.addEventListener('click', function () {
                choose(index);
            });
            list.appendChild(option);
        });
        const active = list.querySelector('[aria-selected="true"]');
        if (active) input.setAttribute('aria-activedescendant', active.id);
        status.textContent = results.length + (results.length === 1 ? ' result' : ' results');
    }

    function choose(index) {
        const item = state.results[index];
        if (!item) return;
        close();
        item.run();
    }

    function move(step) {
        if (state.results.length === 0) return;
        state.active = (state.active + step + state.results.length) % state.results.length;
        paint();
    }

    function open() {
        if (!dialog) return;
        if (typeof dialog.showModal === 'function') dialog.showModal();
        else dialog.setAttribute('open', '');
        input.value = '';
        state.active = 0;
        paint();
        input.focus();
    }

    function close() {
        if (!dialog) return;
        if (typeof dialog.close === 'function') dialog.close();
        else dialog.removeAttribute('open');
    }

    // True for a pointer event outside the box: the backdrop belongs to the dialog element, so the target alone cannot
    // tell a press beside the box from one on its edge.
    function outside(event) {
        const box = dialog.getBoundingClientRect();
        return event.clientX < box.left || event.clientX > box.right || event.clientY < box.top ||
            event.clientY > box.bottom;
    }

    function isOpen() {
        return Boolean(dialog) && (dialog.open === true || dialog.hasAttribute('open'));
    }

    function create() {
        if (dialog) return api;
        input = dom.el('input', {
            class: 'input palette__input',
            attrs: {
                type: 'text',
                placeholder: 'Search settings, games, pages and actions',
                'aria-label': 'Search settings, games, pages and actions',
                'aria-controls': 'palette-list',
                autocomplete: 'off',
                spellcheck: 'false',
                role: 'combobox',
                'aria-expanded': 'true'
            }
        });
        list = dom.el('ul', {
            class: 'palette__list',
            attrs: { role: 'listbox', id: 'palette-list', 'aria-label': 'Results' }
        });
        status = dom.el('p', { class: 'palette__status', attrs: { role: 'status' } });
        const dismiss = dom.el('button', {
            class: 'palette__close',
            attrs: { type: 'button', 'aria-label': 'Close the search', title: 'Close (Esc)' }
        }, [ce.icons.create('close')]);
        dismiss.addEventListener('click', close);
        dialog = dom.el('dialog', { class: 'palette', attrs: { 'aria-label': 'Command palette' } },
            [dom.el('div', { class: 'palette__head' }, [ce.icons.create('search'), input, dismiss]), list, status]);
        document.body.appendChild(dialog);
        state = { results: [], active: 0 };

        // The press decides, not the release: a selection dragged out of the field ends outside the box and is no wish
        // to leave.
        let pressedOutside = false;
        dialog.addEventListener('pointerdown', function (event) {
            pressedOutside = outside(event);
        });
        dialog.addEventListener('click', function (event) {
            if (pressedOutside && outside(event)) close();
            pressedOutside = false;
        });

        input.addEventListener('input', function () {
            state.active = 0;
            paint();
        });
        input.addEventListener('keydown', function (event) {
            if (event.key === 'ArrowDown') {
                event.preventDefault();
                move(1);
            } else if (event.key === 'ArrowUp') {
                event.preventDefault();
                move(-1);
            } else if (event.key === 'Enter') {
                event.preventDefault();
                choose(state.active);
            }
        });
        dialog.addEventListener('close', function () {
            input.removeAttribute('aria-activedescendant');
        });
        return api;
    }

    const api = {
        register: register,
        create: create,
        open: open,
        close: close,
        isOpen: isOpen,
        toggle: function toggle() {
            if (isOpen()) close();
            else open();
        }
    };

    ce.palette = api;
}(window.ce = window.ce || {}));
