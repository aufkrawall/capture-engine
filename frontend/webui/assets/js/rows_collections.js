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

    // A folder or DLL path the runtime reads itself. Rows that accept either a DLL file or a folder offer both
    // pickers because Windows' file dialog cannot select both in one modal; folder-only rows show a single Browse.
    function buildPath(row, options) {
        const id = uniqueId('setting');
        const key = row && typeof row.key === 'string' ? row.key : '';
        const isDll = key.slice(-9) === '_dll_path';
        const acceptsBoth = isDll && key !== 'DLSS.streamline_dll_path';
        const placeholder = isDll
            ? (key.indexOf('ThirdParty.') === 0 ? 'None (not loaded)' : 'None (game default)')
            : (key === 'Logging.crash_dump_dir' ? 'Default subfolder' : 'Default folder');
        const input = dom.el('input', {
            class: 'input path__input',
            attrs: { type: 'text', id: id, spellcheck: 'false', placeholder: placeholder }
        });
        let picking = false;
        let rowDisabled = false;
        const buttons = [];
        function pick(kind) {
            if (picking || !ce.store || typeof ce.store.pickFolder !== 'function') return;
            picking = true;
            buttons.forEach(function (btn) { btn.disabled = true; });
            ce.store.pickFolder(input.value.trim(), kind).then(function (result) {
                picking = false;
                buttons.forEach(function (btn) { btn.disabled = rowDisabled; });
                if (!result || !result.ok) {
                    if (ce.shell && typeof ce.shell.toast === 'function') {
                        ce.shell.toast((result && result.message) || 'Could not open the file picker.', 'error');
                    }
                    return;
                }
                if (result.data && !result.data.cancelled && typeof result.data.path === 'string' &&
                    result.data.path !== '') {
                    input.value = result.data.path;
                    options.onChange(result.data.path);
                }
            });
        }
        function addButton(label, extraClass, title, kind) {
            const btn = dom.el('button', {
                class: 'button button--quiet path__browse' + (extraClass ? ' ' + extraClass : ''),
                attrs: { type: 'button', title: title, 'aria-label': title + ' for ' + row.label },
                text: label
            });
            btn.addEventListener('click', function () { pick(kind); });
            buttons.push(btn);
        }
        if (acceptsBoth) {
            addButton('DLL', 'path__browse--file', 'Choose a DLL file', 'dll');
            addButton('Folder', 'path__browse--folder', 'Choose a folder', 'folder');
        } else {
            addButton('Browse', '', 'Choose a folder', 'folder');
        }
        const node = dom.el('div', { class: 'path' }, [ce.icons.create('folder'), input].concat(buttons));
        input.addEventListener('input', function () { options.onChange(input.value); });
        return {
            node: node,
            id: id,
            set: function (text, state) {
                rowDisabled = state.disabled === true;
                if (document.activeElement !== input) input.value = String(text);
                input.disabled = rowDisabled;
                buttons.forEach(function (btn) { btn.disabled = rowDisabled || picking; });
            },
            focus: function () { input.focus(); }
        };
    }

    ce.rowCollections = {
        list: buildList,
        matrix: buildMatrix,
        path: buildPath,
        listItems: listItems
    };
}(window.ce = window.ce || {}));
