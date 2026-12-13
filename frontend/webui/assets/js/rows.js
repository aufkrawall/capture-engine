// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The widgets of a settings row (the web UI plan, section 9.5): segmented control, toggle, select, number with a
// unit, text, path, hotkey, list, matrix, ladder and tracks.
//
// One row is words plus one control, and the control only ever reports the settings text the runtime stores, so a
// widget can be swapped by changing the layout and nothing here has to know what the key means. `ce.rows.create`
// builds the row and returns `update(state)`; the view calls it whenever the draft, the scope or the diagnostics
// change, and `state.value` is what the control shows.
//
// The widget names below are the vocabulary of the layout document and of `LayoutWidget` in
// frontend/webui/webui_layout.h. tests/test_webui_settings_layout.cpp requires every name to appear here.
//
// Wording rules the widgets enforce rather than describe: a number always shows its unit, an enum always shows its
// friendly text (never the stored spelling), and a hotkey reads the way a keyboard spells it.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    const WIDGETS = ['segmented', 'toggle', 'select', 'number', 'text', 'path', 'hotkey', 'list', 'matrix', 'ladder',
        'tracks'];

    const TRUE_WORDS = ['true', '1', 'yes', 'on'];
    const SENTINEL_WORDS = ['default', 'auto', 'off'];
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

    function normalizeDecimal(text) {
        return String(text == null ? '' : text).replace(/,/g, '.');
    }

    function decimalsOf(text) {
        const dot = String(text).indexOf('.');
        return dot < 0 ? 0 : String(text).length - dot - 1;
    }

    function formatDecimal(value, places) {
        const fixed = value.toFixed(places);
        const trimmed = places > 0 ? fixed.replace(/\.?0+$/, '') : fixed;
        return trimmed === '-0' ? '0' : trimmed;
    }

    function resolveStep(row, entry) {
        if (row && typeof row.step === 'string' && row.step !== '') return row.step;
        if (entry && entry.type === 'float_text') {
            const min = Number.parseFloat(entry.min);
            const max = Number.parseFloat(entry.max);
            if (Number.isFinite(min) && Number.isFinite(max) && max - min <= 2) return '0.1';
        }
        return '1';
    }

    // The number field's bounds and arrow step, from the layout row and schema.
    function bounds(row, entry) {
        const limits = { min: null, max: null, step: resolveStep(row, entry) };
        const rawMin = row && typeof row.min === 'string' && row.min !== '' ? row.min : (entry ? entry.min : null);
        const rawMax = row && typeof row.max === 'string' && row.max !== '' ? row.max : (entry ? entry.max : null);
        const min = Number.parseFloat(rawMin);
        const max = Number.parseFloat(rawMax);
        if (Number.isFinite(min)) limits.min = min;
        if (Number.isFinite(max)) limits.max = max;
        return limits;
    }

    // Advances a numeric text value by `delta` steps, clamping to bounds and rounding out binary-float drift.
    function stepValue(currentText, delta, limits) {
        const step = Number.parseFloat(limits.step);
        const stride = Number.isFinite(step) && step > 0 ? step : 1;
        const normalized = normalizeDecimal(String(currentText == null ? '' : currentText).trim());
        const parsed = normalized === '' ? NaN : Number(normalized);
        const base = Number.isFinite(parsed) ? parsed : 0;
        let next = base + delta * stride;
        if (limits.min !== null && next < limits.min) next = limits.min;
        if (limits.max !== null && next > limits.max) next = limits.max;
        const places = Math.min(6, Math.max(decimalsOf(limits.step), Number.isFinite(parsed) ? decimalsOf(normalized) : 0));
        return formatDecimal(next, places);
    }

    function isSentinelValue(text) {
        return SENTINEL_WORDS.indexOf(String(text == null ? '' : text).trim().toLowerCase()) >= 0;
    }

    // Clicking into a field holding a sentinel word ("default", "auto", "off") highlights the whole word so typing
    // replaces it directly; a second click inside the already-focused field places the caret normally.
    function attachSentinelSelect(input) {
        let selectOnMouseUp = false;
        input.addEventListener('focus', function () {
            if (!isSentinelValue(input.value)) return;
            input.select();
            selectOnMouseUp = true;
        });
        input.addEventListener('mouseup', function (event) {
            if (!selectOnMouseUp) return;
            selectOnMouseUp = false;
            if (!isSentinelValue(input.value)) return;
            event.preventDefault();
            input.select();
        });
        input.addEventListener('keydown', function () { selectOnMouseUp = false; });
        input.addEventListener('input', function () { selectOnMouseUp = false; });
        input.addEventListener('blur', function () { selectOnMouseUp = false; });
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

    // Uses a text input with decimal inputmode and explicit stepper buttons rather than native <input type="number">:
    // browsers localize native number inputs to commas on non-English locales and step by 1 under step="any". This
    // control always displays and stores dot-decimals, accepts comma input by normalizing it to a dot, and steps by the
    // row's own increment (0.1 for fine decimal settings, 1 otherwise).
    function buildNumber(row, options) {
        const id = uniqueId('setting');
        const limits = bounds(row, options.entry);
        const input = dom.el('input', {
            class: 'input number__input',
            attrs: { type: 'text', id: id, inputmode: 'decimal', spellcheck: 'false', autocomplete: 'off' }
        });
        const up = dom.el('button', {
            class: 'number__step number__step--up',
            attrs: { type: 'button', tabindex: '-1', 'aria-label': 'Increase ' + row.label }
        }, [ce.icons.create('chevronUp')]);
        const down = dom.el('button', {
            class: 'number__step number__step--down',
            attrs: { type: 'button', tabindex: '-1', 'aria-label': 'Decrease ' + row.label }
        }, [ce.icons.create('chevronDown')]);
        const steps = dom.el('div', { class: 'number__steps' }, [up, down]);
        const control = dom.el('div', { class: 'number__control' }, [input, steps]);
        const node = dom.el('div', { class: 'number' }, [
            control,
            row.unit ? dom.el('span', { class: 'number__unit', text: row.unit }) : null
        ]);

        function applyStep(delta) {
            if (input.disabled) return;
            const next = stepValue(input.value, delta, limits);
            input.value = next;
            options.onChange(next);
        }

        input.addEventListener('input', function () {
            const normalized = normalizeDecimal(input.value);
            if (normalized !== input.value) {
                const start = input.selectionStart;
                const end = input.selectionEnd;
                input.value = normalized;
                if (start !== null && end !== null) input.setSelectionRange(start, end);
            }
            options.onChange(normalized);
        });
        input.addEventListener('keydown', function (event) {
            if (event.key === 'ArrowUp') {
                event.preventDefault();
                applyStep(1);
            } else if (event.key === 'ArrowDown') {
                event.preventDefault();
                applyStep(-1);
            }
        });
        [up, down].forEach(function (button, index) {
            button.addEventListener('mousedown', function (event) { event.preventDefault(); });
            button.addEventListener('click', function () { applyStep(index === 0 ? 1 : -1); });
        });
        attachSentinelSelect(input);
        return {
            node: node,
            id: id,
            set: function (text, state) {
                if (document.activeElement !== input) input.value = normalizeDecimal(text);
                const disabled = state.disabled === true;
                input.disabled = disabled;
                up.disabled = disabled;
                down.disabled = disabled;
            },
            focus: function () {
                input.focus();
            }
        };
    }

    function isColorRow(row) {
        const key = row && typeof row.key === 'string' ? row.key.toLowerCase() : '';
        return /_color($|_)/.test(key);
    }

    // Normalizes a 6-digit hex color (optional leading '#') to '#RRGGBB', or '' for 'auto' / incomplete text.
    function hexColor(text) {
        const raw = String(text == null ? '' : text).trim();
        const hex = raw.charAt(0) === '#' ? raw.slice(1) : raw;
        return /^[0-9a-fA-F]{6}$/.test(hex) ? '#' + hex : '';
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
            attachSentinelSelect(input);
            if (!isColorRow(row)) {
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
            const swatch = dom.el('span', { class: 'color-field__swatch', attrs: { 'aria-hidden': 'true' } });
            function paintSwatch(value) {
                const hex = hexColor(value);
                swatch.classList.toggle('color-field__swatch--set', hex !== '');
                swatch.style.setProperty('--swatch', hex || 'transparent');
            }
            input.addEventListener('input', function () { paintSwatch(input.value); });
            const colorNode = dom.el('div', { class: 'color-field' }, [swatch, input]);
            return {
                node: colorNode,
                id: id,
                set: function (text, state) {
                    if (document.activeElement !== input) input.value = String(text);
                    paintSwatch(input.value);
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

    // A hotkey field: the button beside it records the combination through the runtime's own capture (js/hotkey_capture.js,
    // frontend/webui/webui_hotkey_api.h). The browser never records it: a keydown cannot see a Win combination or
    // PrintScreen, the browser keeps some keys for itself, and its names are not the ones the settings file parses, which
    // is why this widget only shows the stored text and asks the runtime for a new one.
    function buildHotkey(row, options) {
        return ce.hotkeyCapture.createControl(row, { onChange: options.onChange });
    }

    // The list and the matrix are js/rows_collections.js's; the row hands them over unchanged.
    function buildList(row, options) {
        return ce.rowCollections.list(row, options);
    }

    function buildMatrix(row, options) {
        return ce.rowCollections.matrix(row, options);
    }

    // The tracks of one audio source as the buttons every source on the Audio page has (js/track_picker.js). A source whose
    // list is not written down shows the tracks the runtime gives it.
    function buildTracks(row, options) {
        const picker = ce.trackPicker.build('', options.onChange);
        const section = row.key.slice(0, row.key.lastIndexOf('.'));
        return {
            node: picker.node,
            id: '',
            set: function (text, state) {
                const routing = ce.trackPicker.routing();
                const listed = ce.audioRoutingModel.parseTracks(text);
                const source = routing.rows.filter(function (item) { return item.section === section; })[0];
                picker.set(listed.length !== 0 || !source ? listed : source.tracks, routing, state.disabled === true);
            },
            focus: picker.focus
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
        ladder: buildLadder,
        tracks: buildTracks
    };

    // Checks what a person typed against the bounds the runtime describes. An empty answer means the value can be
    // applied; otherwise the sentence is what the row shows under the control.
    function validate(widget, text, entry) {
        if (!entry) return '';
        if (entry.type !== 'int' && entry.type !== 'float_text') return '';
        const trimmed = String(text == null ? '' : text).trim();
        const value = Number(trimmed);
        if (trimmed === '' || !Number.isFinite(value)) return 'Enter a number.';
        const limits = bounds(null, entry);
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
        // Where the value comes from, beside the label: a profile's inherited value, its own override, or a change
        // that is not applied yet. A row that is simply at its value says nothing.
        const origin = dom.el('span', { class: 'setting__origin', hidden: true });
        const title = dom.el('div', { class: 'setting__title' }, [label]);
        if (row.expert) title.appendChild(dom.el('span', { class: 'setting__tag', text: 'Advanced' }));
        title.appendChild(origin);
        // The reset sits with the control it resets, as an icon, and only while there is something to reset.
        const reset = dom.el('button', {
            class: 'button button--quiet button--icon setting__reset',
            attrs: { type: 'button', 'aria-label': 'Reset ' + row.label, title: 'Reset' }
        }, [ce.icons.create('reset')]);
        reset.addEventListener('click', function () {
            if (typeof spec.onReset === 'function') spec.onReset();
        });
        const note = dom.el('p', { class: 'setting__note', attrs: { role: 'alert' }, hidden: true });
        const node = dom.el('div', {
            class: row.expert ? 'setting setting--expert' : 'setting',
            attrs: { 'data-key': row.key }
        }, [
            dom.el('div', { class: 'setting__head' }, [
                dom.el('div', { class: 'setting__words' }, [title, keyChip, help]),
                dom.el('div', { class: 'setting__control' }, [control.node, reset])
            ]),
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
            origin.textContent = words.join(' · ');
            origin.hidden = words.length === 0;
            reset.hidden = current.canReset !== true;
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
        describeHotkey: describeHotkey,
        normalizeDecimal: normalizeDecimal,
        resolveStep: resolveStep,
        stepValue: stepValue,
        isSentinelValue: isSentinelValue,
        hexColor: hexColor
    };
}(window.ce = window.ce || {}));
