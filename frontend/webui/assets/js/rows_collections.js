// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The two collection widgets of a settings row (js/rows.js holds the rest): a list is chips, one per entry of a
// comma-separated value, and a matrix is a grid of numbers, three to a row. Both follow the widget contract js/rows.js
// documents - each answers { node, id, set(text, state), focus() } and reports every change through
// `options.onChange(text)` - so js/rows.js can hand a row to either without knowing which it is.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    let nextId = 0;

    function uniqueId(prefix) {
        nextId += 1;
        return prefix + '-collection-' + nextId;
    }

    function listItems(text) {
        if (typeof text !== 'string' || text === '') return [];
        return text.split(',').map(function (item) {
            return item.trim();
        }).filter(function (item) {
            return item !== '';
        });
    }

    function matrixItems(text) {
        if (typeof text !== 'string' || text === '') return [];
        return text.split(/[\s,]+/).filter(function (item) {
            return item !== '';
        });
    }

    // A list is chips, one per entry: a comma-separated list in the file, a removable chip on the page.
    function buildList(row, options) {
        const id = uniqueId('setting');
        const chips = dom.el('div', { class: 'chips' });
        const empty = dom.el('p', { class: 'chips__empty', text: 'Nothing listed yet.' });
        const input = dom.el('input', {
            class: 'input chips__input',
            attrs: { type: 'text', id: id, spellcheck: 'false', placeholder: 'Add an entry' }
        });
        const node = dom.el('div', { class: 'list' }, [chips, empty, input]);
        let items = [];
        let disabled = false;

        function publish() {
            options.onChange(items.join(','));
        }

        function paint() {
            dom.clear(chips);
            items.forEach(function (item, index) {
                const remove = dom.el('button', {
                    class: 'chip__remove',
                    attrs: { type: 'button', 'aria-label': 'Remove ' + item, title: 'Remove' }
                }, [ce.icons.create('close')]);
                remove.addEventListener('click', function () {
                    items.splice(index, 1);
                    publish();
                });
                chips.appendChild(dom.el('span', { class: 'chip', attrs: { title: item } },
                    [dom.el('span', { class: 'chip__text', text: item }), remove]));
            });
            chips.hidden = items.length === 0;
            empty.hidden = items.length !== 0;
            input.disabled = disabled;
        }

        function commitInput() {
            const value = input.value.trim();
            input.value = '';
            if (value === '') return;
            value.split(',').forEach(function (part) {
                const item = part.trim();
                if (item !== '' && items.indexOf(item) < 0) items.push(item);
            });
            publish();
        }

        input.addEventListener('keydown', function (event) {
            if (event.key === 'Enter' || event.key === ',') {
                event.preventDefault();
                commitInput();
            } else if (event.key === 'Backspace' && input.value === '' && items.length !== 0) {
                items.pop();
                publish();
            }
        });
        input.addEventListener('blur', commitInput);

        return {
            node: node,
            id: id,
            set: function (text, state) {
                disabled = state.disabled === true;
                const next = listItems(String(text));
                if (next.join(',') !== items.join(',')) items = next;
                paint();
            },
            focus: function () {
                input.focus();
            }
        };
    }

    // A matrix is a grid of numbers, three to a row, which is the shape of a per-axis or per-channel value.
    function buildMatrix(row, options) {
        const grid = dom.el('div', { class: 'matrix', attrs: { role: 'group' } });
        const add = dom.el('button', {
            class: 'button button--quiet matrix__add',
            attrs: { type: 'button' },
            text: 'Add row'
        });
        const node = dom.el('div', { class: 'matrix__frame' }, [grid, add]);
        let cells = [{ value: '' }, { value: '' }, { value: '' }];
        let disabled = false;

        function publish() {
            const parts = cells.map(function (cell) {
                return cell.value;
            }).filter(function (value) {
                return value !== '';
            });
            options.onChange(parts.join(','));
        }

        function paint() {
            dom.clear(grid);
            const rows = Math.max(1, Math.ceil(cells.length / 3));
            for (let index = 0; index < rows; index += 1) {
                const line = dom.el('div', { class: 'matrix__row' });
                for (let column = 0; column < 3; column += 1) {
                    const position = index * 3 + column;
                    const cell = cells[position];
                    if (!cell) continue;
                    const input = dom.el('input', {
                        class: 'input matrix__cell',
                        attrs: {
                            type: 'text',
                            inputmode: 'decimal',
                            spellcheck: 'false',
                            autocomplete: 'off',
                            disabled: disabled,
                            'aria-label': row.label + ', value ' + (position + 1)
                        }
                    });
                    input.value = String(cell.value || '').replace(/,/g, '.');
                    input.addEventListener('input', function () {
                        const normalized = input.value.replace(/,/g, '.');
                        if (normalized !== input.value) {
                            const start = input.selectionStart;
                            const end = input.selectionEnd;
                            input.value = normalized;
                            if (start !== null && end !== null) input.setSelectionRange(start, end);
                        }
                        cells[position].value = normalized;
                        publish();
                    });
                    line.appendChild(input);
                }
                const remove = dom.el('button', {
                    class: 'button button--quiet matrix__remove',
                    attrs: { type: 'button', title: 'Remove this row', 'aria-label': 'Remove this row' },
                    text: 'Remove'
                });
                remove.addEventListener('click', function () {
                    cells.splice(index * 3, 3);
                    if (cells.length === 0) cells = [{ value: '' }, { value: '' }, { value: '' }];
                    paint();
                    publish();
                });
                remove.disabled = disabled || rows === 1;
                line.appendChild(remove);
                grid.appendChild(line);
            }
            add.disabled = disabled || cells.length >= 27;
        }

        add.addEventListener('click', function () {
            for (let index = 0; index < 3; index += 1) cells.push({ value: '' });
            paint();
        });

        return {
            node: node,
            id: '',
            set: function (text, state) {
                disabled = state.disabled === true;
                const next = matrixItems(String(text));
                const current = cells.map(function (cell) {
                    return cell.value;
                }).filter(function (value) {
                    return value !== '';
                });
                if (next.join(',') !== current.join(',')) {
                    cells = (next.length === 0 ? ['', '', ''] : next).map(function (value) {
                        return { value: value };
                    });
                    while (cells.length % 3 !== 0) cells.push({ value: '' });
                }
                paint();
            },
            focus: function () {
                const first = grid.querySelector('input');
                if (first) first.focus();
            }
        };
    }

    ce.rowCollections = {
        list: buildList,
        matrix: buildMatrix,
        listItems: listItems
    };
}(window.ce = window.ce || {}));
