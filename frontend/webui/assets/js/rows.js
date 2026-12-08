// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The widgets of a settings row (the web UI plan, section 9.5): segmented control, toggle, select, number with a
// unit, text, path, hotkey, list, matrix and ladder.
//
// One row is words plus one control, and the control only ever reports the settings text the runtime stores, so a
// widget can be swapped by changing the layout and nothing here has to know what the key means. `ce.rows.create`
// builds the row and returns `update(state)`; the view calls it whenever the draft, the scope or the diagnostics
// change, and `state.value` is what the control shows.
//
// The ten widget names below are the vocabulary of the layout document and of `LayoutWidget` in
// frontend/webui/webui_layout.h. tests/test_webui_settings_layout.cpp requires every name to appear here.
//
// Wording rules the widgets enforce rather than describe: a number always shows its unit, an enum always shows its
// friendly text (never the stored spelling), and a hotkey reads the way a keyboard spells it.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    const WIDGETS = ['segmented', 'toggle', 'select', 'number', 'text', 'path', 'hotkey', 'list', 'matrix', 'ladder'];

    const TRUE_WORDS = ['true', '1', 'yes', 'on'];
    // How a stored combination reads in the field.
    const DISPLAY_WORDS = {
        CTRL: 'Ctrl',
        CONTROL: 'Ctrl',
        ALT: 'Alt',
        SHIFT: 'Shift',
        WIN: 'Win',
        WINDOWS: 'Win',
        MINUS: '-',
        PLUS: '=',
        EQUALS: '=',
        SPACE: 'Space',
        PAGEUP: 'Page up',
        PGUP: 'Page up',
        PAGEDOWN: 'Page down',
        PGDN: 'Page down',
        INSERT: 'Insert',
        INS: 'Insert',
        DELETE: 'Delete',
        DEL: 'Delete',
        BACKSPACE: 'Backspace',
        BACK: 'Backspace',
        ENTER: 'Enter',
        RETURN: 'Enter',
        TAB: 'Tab',
        ESC: 'Esc',
        ESCAPE: 'Esc',
        UP: 'Up',
        DOWN: 'Down',
        LEFT: 'Left',
        RIGHT: 'Right',
        PRINTSCREEN: 'Print screen',
        PRTSC: 'Print screen',
        SCROLLLOCK: 'Scroll lock',
        PAUSE: 'Pause',
        BREAK: 'Pause'
    };

    let nextId = 0;

    function uniqueId(prefix) {
        nextId += 1;
        return prefix + '-' + nextId;
    }

    function isTrue(text) {
        return TRUE_WORDS.indexOf(String(text).toLowerCase()) >= 0;
    }

    // The stored value as the field shows it: modifiers first, then the key. Anything the table does not name keeps
    // its own spelling, so a value typed elsewhere still reads back as itself.
    function describeHotkey(text) {
        if (typeof text !== 'string' || text === '') return '';
        return text.split('+').map(function (part) {
            const upper = part.trim().toUpperCase();
            return DISPLAY_WORDS[upper] || part.trim();
        }).join(' + ');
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

    // The number field's bounds, when the runtime describes the key.
    function bounds(entry) {
        const limits = { min: null, max: null, step: '1' };
        if (!entry) return limits;
        const min = Number.parseFloat(entry.min);
        const max = Number.parseFloat(entry.max);
        if (Number.isFinite(min)) limits.min = min;
        if (Number.isFinite(max)) limits.max = max;
        if (entry.type === 'float_text') limits.step = 'any';
        return limits;
    }

    // Widgets. Each answers { node, id, set(text, state), focus() } and reports every change through
    // `options.onChange(text)`.

    function buildToggle(row, options) {
        const id = uniqueId('setting');
        const input = dom.el('input', { class: 'switch__input', attrs: { type: 'checkbox', id: id } });
        const word = dom.el('span', { class: 'switch__word' });
        const node = dom.el('label', { class: 'switch', attrs: { for: id } }, [
            input,
            dom.el('span', { class: 'switch__track', attrs: { 'aria-hidden': 'true' } }),
            word
        ]);
        input.addEventListener('change', function () {
            options.onChange(input.checked ? 'true' : 'false');
        });
        return {
            node: node,
            id: id,
            set: function (text, state) {
                input.checked = isTrue(text);
                input.disabled = state.disabled === true;
                word.textContent = input.checked ? 'On' : 'Off';
            },
            focus: function () {
                input.focus();
            }
        };
    }

    // The values a control offers: the layout's words first, in their document order, then anything the schema
    // accepts that the layout has not worded yet.
    function optionValues(row, entry) {
        const labels = row.value_labels || {};
        const values = Object.keys(labels);
        (entry && entry.values ? entry.values : []).forEach(function (value) {
            if (values.indexOf(value) < 0) values.push(value);
        });
        return values;
    }

    // The options of one row as a radio group: the group is one stop for Tab, the chosen option carries that stop and
    // the arrow keys, Home and End move between the options and select as they go. Both the segmented control and the
    // ladder are this group in a different container, so their keyboard behaviour cannot drift apart.
    function optionGroup(row, options, className) {
        const labels = row.value_labels || {};
        const buttons = optionValues(row, options.entry).map(function (value) {
            const button = dom.el('button', {
                class: className,
                attrs: { type: 'button', role: 'radio', 'aria-checked': 'false' },
                text: labels[value] || value
            });
            button.addEventListener('click', function () {
                options.onChange(value);
            });
            return { value: value, button: button };
        });

        function focusedIndex() {
            for (let index = 0; index < buttons.length; index += 1) {
                if (buttons[index].button === document.activeElement) return index;
            }
            return -1;
        }

        // The option that carries the group's Tab stop, the first one while the value is none of the options.
        function stopIndex() {
            for (let index = 0; index < buttons.length; index += 1) {
                if (buttons[index].button.tabIndex === 0) return index;
            }
            return 0;
        }

        // Moving the selection is what an arrow key does in a radiogroup; the next update repaints aria-checked from
        // the value this reports.
        function pick(index) {
            const item = buttons[index];
            if (!item || item.button.disabled) return;
            buttons.forEach(function (other, position) {
                other.button.tabIndex = position === index ? 0 : -1;
            });
            item.button.focus();
            options.onChange(item.value);
        }

        return {
            buttons: buttons,
            onKeydown: function (event) {
                if (buttons.length === 0) return;
                const current = focusedIndex();
                const from = current < 0 ? stopIndex() : current;
                const key = event.key;
                if (key === 'ArrowRight' || key === 'ArrowDown') {
                    event.preventDefault();
                    pick((from + 1) % buttons.length);
                } else if (key === 'ArrowLeft' || key === 'ArrowUp') {
                    event.preventDefault();
                    pick((from - 1 + buttons.length) % buttons.length);
                } else if (key === 'Home') {
                    event.preventDefault();
                    pick(0);
                } else if (key === 'End') {
                    event.preventDefault();
                    pick(buttons.length - 1);
                }
            },
            set: function (text, disabled) {
                const chosen = buttons.map(function (item) {
                    return String(item.value) === String(text);
                }).indexOf(true);
                const stop = chosen < 0 ? 0 : chosen;
                buttons.forEach(function (item, index) {
                    item.button.setAttribute('aria-checked', index === chosen ? 'true' : 'false');
                    item.button.tabIndex = index === stop ? 0 : -1;
                    item.button.disabled = disabled === true;
                });
            },
            focus: function () {
                const item = buttons[stopIndex()];
                if (item) item.button.focus();
            }
        };
    }

    function buildSegmented(row, options) {
        const group = dom.el('div', { class: 'segmented', attrs: { role: 'radiogroup' } });
        const radios = optionGroup(row, options, 'segmented__option');
        radios.buttons.forEach(function (item) {
            group.appendChild(item.button);
        });
        group.addEventListener('keydown', radios.onKeydown);
        return {
            node: group,
            id: '',
            set: function (text, state) {
                radios.set(text, state.disabled);
            },
            focus: radios.focus
        };
    }

    // A ladder is the same radio group as an ordered list, one rung per level the runtime accepts, lowest first: the
    // Unreal Engine 5 ray reconstruction preset is a strict ladder - each level keeps everything the level below it
    // sets - so the order is the point and a flat row of buttons would hide it. The list is numbered by the browser,
    // not by this file, and its values and words come from the schema and the layout like every other control.
    function buildLadder(row, options) {
        const list = dom.el('ol', { class: 'ladder', attrs: { role: 'radiogroup' } });
        const radios = optionGroup(row, options, 'ladder__rung');
        radios.buttons.forEach(function (item) {
            // The step is the list's, not the group's: a radiogroup owns its radios, so the <li> each rung sits in is
            // presentational and the rung is the child the role speaks about.
            list.appendChild(dom.el('li', { class: 'ladder__step', attrs: { role: 'presentation' } }, [item.button]));
        });
        list.addEventListener('keydown', radios.onKeydown);
        return {
            node: list,
            id: '',
            set: function (text, state) {
                radios.set(text, state.disabled);
            },
            focus: radios.focus
        };
    }

    function buildSelect(row, options) {
        const id = uniqueId('setting');
        const select = dom.el('select', { class: 'select', attrs: { id: id } });
        const labels = row.value_labels || {};
        const values = optionValues(row, options.entry);
        values.forEach(function (value) {
            let text = labels[value] || value;
            if (row.key === 'Video.encoder' && ce.devices && typeof ce.devices.encoderLabel === 'function') {
                text = ce.devices.encoderLabel(value, text);
            }
            select.appendChild(dom.el('option', { attrs: { value: value }, text: text }));
        });
        if (ce.devices && typeof ce.devices.extraSelectOptions === 'function') {
            ce.devices.extraSelectOptions(row.key).forEach(function (extra) {
                if (values.indexOf(extra.value) < 0) {
                    values.push(extra.value);
                    select.appendChild(dom.el('option', { attrs: { value: extra.value }, text: extra.label }));
                }
            });
        }
        select.addEventListener('change', function () {
            options.onChange(select.value);
        });
        return {
            node: select,
            id: id,
            set: function (text, state) {
                const value = String(text);
                if (value !== '' && values.indexOf(value) < 0) {
                    // A value the layout has no words for yet still has to survive a save: keep it selectable.
                    values.push(value);
                    select.appendChild(dom.el('option', { attrs: { value: value }, text: value }));
                }
                select.value = value;
                select.disabled = state.disabled === true;
            },
            focus: function () {
                select.focus();
            }
        };
    }

    function buildNumber(row, options) {
        const id = uniqueId('setting');
        const limits = bounds(options.entry);
        const attrs = { type: 'number', id: id, step: limits.step, inputmode: 'decimal' };
        if (limits.min !== null) attrs.min = String(limits.min);
        if (limits.max !== null) attrs.max = String(limits.max);
        const input = dom.el('input', { class: 'input number__input', attrs: attrs });
        const node = dom.el('div', { class: 'number' }, [
            input,
            row.unit ? dom.el('span', { class: 'number__unit', text: row.unit }) : null
        ]);
        input.addEventListener('input', function () {
            options.onChange(input.value);
        });
        return {
            node: node,
            id: id,
            set: function (text, state) {
                if (document.activeElement !== input) input.value = String(text);
                input.disabled = state.disabled === true;
            },
            focus: function () {
                input.focus();
            }
        };
    }

    function isSecretRow(row, entry) {
        if (entry && Array.isArray(entry.flags) && entry.flags.indexOf('secret') >= 0) return true;
        if (ce.store && typeof ce.store.flags === 'function') {
            const flags = ce.store.flags(row.key);
            if (Array.isArray(flags) && flags.indexOf('secret') >= 0) return true;
        }
        return false;
    }

    function buildText(row, options) {
        const id = uniqueId('setting');
        const picker = ce.devices && typeof ce.devices.pickerOptions === 'function'
            ? ce.devices.pickerOptions(row.key)
            : null;
        if (picker && picker.length > 0) {
            const select = dom.el('select', { class: 'select', attrs: { id: id } });
            const known = [];
            picker.forEach(function (item) {
                if (known.indexOf(item.value) < 0) {
                    known.push(item.value);
                    select.appendChild(dom.el('option', { attrs: { value: item.value }, text: item.label }));
                }
            });
            select.addEventListener('change', function () {
                options.onChange(select.value);
            });
            return {
                node: select,
                id: id,
                set: function (text, state) {
                    const value = String(text);
                    if (known.indexOf(value) < 0) {
                        known.push(value);
                        select.appendChild(dom.el('option', { attrs: { value: value }, text: value }));
                    }
                    select.value = value;
                    select.disabled = state.disabled === true;
                },
                focus: function () {
                    select.focus();
                }
            };
        }
        const secret = isSecretRow(row, options.entry);
        const attrs = { type: secret ? 'password' : 'text', id: id, spellcheck: 'false' };
        if (secret) attrs.autocomplete = 'off';
        const input = dom.el('input', { class: secret ? 'input secret__input' : 'input', attrs: attrs });
        input.addEventListener('input', function () {
            options.onChange(input.value);
        });
        if (!secret) {
            return {
                node: input,
                id: id,
                set: function (text, state) {
                    if (document.activeElement !== input) input.value = String(text);
                    input.disabled = state.disabled === true;
                },
                focus: function () {
                    input.focus();
                }
            };
        }
        const toggle = dom.el('button', {
            class: 'button button--quiet secret__toggle',
            attrs: { type: 'button', 'aria-pressed': 'false', 'aria-label': 'Show ' + row.label },
            text: 'Show'
        });
        toggle.addEventListener('click', function () {
            const reveal = input.type === 'password';
            input.type = reveal ? 'text' : 'password';
            toggle.textContent = reveal ? 'Hide' : 'Show';
            toggle.setAttribute('aria-pressed', reveal ? 'true' : 'false');
            toggle.setAttribute('aria-label', (reveal ? 'Hide ' : 'Show ') + row.label);
        });
        const node = dom.el('div', { class: 'secret' }, [input, toggle]);
        return {
            node: node,
            id: id,
            set: function (text, state) {
                if (document.activeElement !== input) input.value = String(text);
                input.disabled = state.disabled === true;
                toggle.disabled = state.disabled === true;
            },
            focus: function () {
                input.focus();
            }
        };
    }

    // A folder or file the runtime reads itself. Browse asks the desktop-user agent for a folder dialog, and Default
    // returns the setting to empty (the documented default).
    function buildPath(row, options) {
        const id = uniqueId('setting');
        const input = dom.el('input', {
            class: 'input path__input',
            attrs: { type: 'text', id: id, spellcheck: 'false', placeholder: 'Default folder' }
        });
        const browse = dom.el('button', {
            class: 'button button--quiet path__browse',
            attrs: { type: 'button', title: 'Choose a folder' },
            text: 'Browse'
        });
        const clear = dom.el('button', {
            class: 'button button--quiet path__clear',
            attrs: { type: 'button', title: 'Use the default folder' },
            text: 'Default'
        });
        const node = dom.el('div', { class: 'path' }, [ce.icons.create('folder'), input, browse, clear]);
        let picking = false;
        let rowDisabled = false;
        input.addEventListener('input', function () {
            options.onChange(input.value);
        });
        browse.addEventListener('click', function () {
            if (picking || !ce.api || typeof ce.api.send !== 'function') return;
            picking = true;
            browse.disabled = true;
            ce.api.send('POST', 'api/v1/settings/pick_folder', { start: input.value.trim() }).then(function (result) {
                picking = false;
                browse.disabled = rowDisabled;
                if (!result || !result.ok) {
                    if (ce.shell && typeof ce.shell.toast === 'function') {
                        ce.shell.toast((result && result.message) || 'Could not open the folder picker.', 'error');
                    }
                    return;
                }
                if (result.data && !result.data.cancelled && typeof result.data.path === 'string' &&
                    result.data.path !== '') {
                    input.value = result.data.path;
                    options.onChange(result.data.path);
                }
            });
        });
        clear.addEventListener('click', function () {
            options.onChange('');
        });
        return {
            node: node,
            id: id,
            set: function (text, state) {
                rowDisabled = state.disabled === true;
                if (document.activeElement !== input) input.value = String(text);
                input.disabled = rowDisabled;
                browse.disabled = rowDisabled || picking;
                clear.disabled = rowDisabled || String(text) === '';
            },
            focus: function () {
                input.focus();
            }
        };
    }

    // A hotkey field: the button beside it records the combination through the runtime's own capture (js/hotkey_capture.js,
    // frontend/webui/webui_hotkey_api.h). The browser never records it: a keydown cannot see a Win combination or
    // PrintScreen, the browser keeps some keys for itself, and its names are not the ones the settings file parses, which
    // is why this widget only shows the stored text and asks the runtime for a new one.
    function buildHotkey(row, options) {
        return ce.hotkeyCapture.createControl(row, { onChange: options.onChange });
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
                            type: 'number',
                            step: 'any',
                            disabled: disabled,
                            'aria-label': row.label + ', value ' + (position + 1)
                        }
                    });
                    input.value = cell.value;
                    input.addEventListener('input', function () {
                        cells[position].value = input.value;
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

    const BUILDERS = {
        segmented: buildSegmented,
        toggle: buildToggle,
        select: buildSelect,
        number: buildNumber,
        text: buildText,
        path: buildPath,
        hotkey: buildHotkey,
        list: buildList,
        matrix: buildMatrix,
        ladder: buildLadder
    };

    // Checks what a person typed against the bounds the runtime describes. An empty answer means the value can be
    // applied; otherwise the sentence is what the row shows under the control.
    function validate(widget, text, entry) {
        if (!entry) return '';
        if (entry.type !== 'int' && entry.type !== 'float_text') return '';
        const value = Number(text);
        if (text === '' || !Number.isFinite(value)) return 'Enter a number.';
        const limits = bounds(entry);
        if (limits.min !== null && value < limits.min) return 'Enter at least ' + limits.min + '.';
        if (limits.max !== null && value > limits.max) return 'Enter at most ' + limits.max + '.';
        return '';
    }

    // One settings row: the words on the left, the control on the right, the row's state underneath.
    function create(row, options) {
        const spec = options || {};
        const control = BUILDERS[row.widget](row, {
            entry: spec.entry,
            onChange: function (text) {
                if (typeof spec.onChange === 'function') spec.onChange(text);
            }
        });
        const labelId = uniqueId('label');
        const helpId = uniqueId('help');
        const label = dom.el(control.id ? 'label' : 'span', {
            class: 'setting__label',
            attrs: { title: row.key },
            text: row.label
        });
        if (control.id) label.setAttribute('for', control.id);
        else label.id = labelId;
        const keyChip = dom.el('code', { class: 'setting__key', text: row.key, hidden: true });
        const help = dom.el('p', { class: 'setting__help', attrs: { id: helpId }, text: row.help });
        const origin = dom.el('span', { class: 'setting__origin', hidden: true });
        const reset = dom.el('button', {
            class: 'button button--quiet setting__reset',
            attrs: { type: 'button' },
            text: 'Reset'
        });
        reset.addEventListener('click', function () {
            if (typeof spec.onReset === 'function') spec.onReset();
        });
        const note = dom.el('p', { class: 'setting__note', attrs: { role: 'alert' }, hidden: true });
        const meta = dom.el('div', { class: 'setting__meta', hidden: true }, [origin, reset]);
        const node = dom.el('div', { class: 'setting', attrs: { 'data-key': row.key } }, [
            dom.el('div', { class: 'setting__head' }, [
                dom.el('div', { class: 'setting__words' }, [label, keyChip, help]),
                dom.el('div', { class: 'setting__control' }, [control.node])
            ]),
            meta,
            note
        ]);
        control.node.setAttribute('aria-describedby', helpId);
        if (!control.id) control.node.setAttribute('aria-labelledby', labelId);

        function update(state) {
            const current = state || {};
            control.set(current.value === undefined ? '' : current.value, {
                disabled: current.disabled === true
            });
            keyChip.hidden = current.showConfigKey !== true;
            const words = [];
            if (current.inherited) {
                words.push(current.inheritedFrom === 'global' ? 'From the global value' : 'Using the default');
            }
            if (current.overridden) words.push('Changed here');
            if (current.dirty) words.push('Not applied yet');
            origin.textContent = words.join(' - ');
            origin.hidden = words.length === 0;
            reset.hidden = current.canReset !== true;
            meta.hidden = origin.hidden && reset.hidden;
            const messages = (current.diagnostics || []).slice();
            note.textContent = messages.join(' ');
            note.hidden = messages.length === 0;
            node.classList.toggle('setting--inherited', current.inherited === true);
            node.classList.toggle('setting--overridden', current.overridden === true);
            node.classList.toggle('setting--dirty', current.dirty === true);
        }

        return {
            node: node,
            update: update,
            focus: function () {
                control.focus();
            },
            // A widget that holds state of its own (a hotkey capture waiting for a combination) releases it here, so a
            // row that is rebuilt cannot leave a listener or a countdown behind.
            destroy: function () {
                if (typeof control.destroy === 'function') control.destroy();
            }
        };
    }

    ce.rows = {
        widgets: WIDGETS,
        create: create,
        // A fixed set of choices as the same radiogroup the segmented control uses, for a page that builds its own
        // switcher (the overlay preview's sample and backdrop). It takes the shape of a row: value_labels and an entry.
        choiceGroup: optionGroup,
        validate: validate,
        describeHotkey: describeHotkey
    };
}(window.ce = window.ce || {}));
