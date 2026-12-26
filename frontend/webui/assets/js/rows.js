// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The widgets of a settings row (the web UI plan, section 9.5): segmented control, toggle, select, number with a
// unit, words with a value beside them, text, path, hotkey, list, matrix, ladder and tracks.
//
// One row is words plus one control, and the control only ever reports the settings text the runtime stores, so a
// widget can be swapped by changing the layout and nothing here has to know what the key means. How a stored text reads
// in a field and what may be typed there is js/value_formats.js's. `ce.rows.create`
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
    const formats = ce.valueFormats;
    const normalizeDecimal = formats.normalizeDecimal;

    const WIDGETS = ['segmented', 'toggle', 'select', 'number', 'slider', 'choice', 'text', 'path', 'hotkey', 'list',
        'matrix', 'ladder', 'tracks'];

    const TRUE_WORDS = ['true', '1', 'yes', 'on'];
    // The choice widget's own option, which is no stored value.
    const CUSTOM_OPTION = '#custom';

    let nextId = 0;

    function uniqueId(prefix) {
        nextId += 1;
        return prefix + '-' + nextId;
    }

    function isTrue(text) {
        return TRUE_WORDS.indexOf(String(text).toLowerCase()) >= 0;
    }

    function describeHotkey(text) {
        return ce.hotkeyCapture && typeof ce.hotkeyCapture.describeHotkey === 'function'
            ? ce.hotkeyCapture.describeHotkey(text) : (typeof text === 'string' ? text : '');
    }

    // Clicking into a field holding a sentinel word ("default", "auto", "off") highlights the whole word so typing
    // replaces it directly; a second click inside the already-focused field places the caret normally.
    function attachSentinelSelect(input) {
        let selectOnMouseUp = false;
        input.addEventListener('focus', function () {
            if (!formats.isSentinelValue(input.value)) return;
            input.select();
            selectOnMouseUp = true;
        });
        input.addEventListener('mouseup', function (event) {
            if (!selectOnMouseUp) return;
            selectOnMouseUp = false;
            if (!formats.isSentinelValue(input.value)) return;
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
        const values = formats.wordsOf(row);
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
        function pick(index, step) {
            // A word the row withholds is not there to be chosen.
            let at = index;
            for (let left = buttons.length; step && left > 0 && buttons[at].button.hidden; left -= 1) {
                at = (at + step + buttons.length) % buttons.length;
            }
            const item = buttons[at];
            if (!item || item.button.disabled) return;
            buttons.forEach(function (other, position) {
                other.button.tabIndex = position === at ? 0 : -1;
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
                    pick((from + 1) % buttons.length, 1);
                } else if (key === 'ArrowLeft' || key === 'ArrowUp') {
                    event.preventDefault();
                    pick((from - 1 + buttons.length) % buttons.length, -1);
                } else if (key === 'Home') {
                    event.preventDefault();
                    pick(0, 1);
                } else if (key === 'End') {
                    event.preventDefault();
                    pick(buttons.length - 1, -1);
                }
            },
            // `omit` lists the words to leave out; the chosen one stays, as in a select.
            set: function (text, disabled, omit) {
                const chosen = buttons.map(function (item) {
                    return String(item.value) === String(text);
                }).indexOf(true);
                const stop = chosen < 0 ? 0 : chosen;
                buttons.forEach(function (item, index) {
                    item.button.hidden = index !== chosen && (omit || []).indexOf(item.value) >= 0;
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
                radios.set(text, state.disabled, state.omit);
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
                radios.set(text, state.disabled, state.omit);
            },
            focus: radios.focus
        };
    }

    function buildSelect(row, options) {
        const id = uniqueId('setting');
        const select = dom.el('select', { class: 'select', attrs: { id: id } });
        const labels = row.value_labels || {};
        const rawValues = optionValues(row, options.entry);
        const values = [];
        // Every option by its value, so a word the row withholds for another setting's value can leave the list
        // (js/value_formats.js `omittedWords`) without the dropdown being rebuilt around it.
        const elements = new Map();
        function addOption(target, value, text) {
            values.push(value);
            const option = dom.el('option', { attrs: { value: value }, text: text });
            elements.set(value, option);
            target.appendChild(option);
        }
        function labelFor(value) {
            const text = labels[value] || value;
            return row.key === 'Video.encoder' && ce.devices && typeof ce.devices.encoderLabel === 'function'
                ? ce.devices.encoderLabel(value, text) : text;
        }
        const groups = ce.devices && typeof ce.devices.selectGroups === 'function'
            ? ce.devices.selectGroups(row.key, rawValues, labels) : null;
        if (groups) {
            groups.forEach(function (group) {
                const target = group.label ? dom.el('optgroup', { attrs: { label: group.label } }) : select;
                group.items.forEach(function (item) {
                    addOption(target, item.value, item.label);
                });
                if (target !== select) select.appendChild(target);
            });
        } else {
            rawValues.forEach(function (value) {
                addOption(select, value, labelFor(value));
            });
        }
        if (ce.devices && typeof ce.devices.extraSelectOptions === 'function') {
            ce.devices.extraSelectOptions(row.key).forEach(function (extra) {
                if (values.indexOf(extra.value) < 0) addOption(select, extra.value, extra.label);
            });
        }
        select.addEventListener('change', function () { options.onChange(select.value); });
        return {
            node: select,
            id: id,
            set: function (text, state) {
                const word = row.format ? formats.wordFor(row, text, options.entry, state.edited) : null;
                const known = word === null ? formats.match(values, String(text)) : word;
                const value = known === null ? String(text) : known;
                if (value !== '' && known === null) addOption(select, value, labelFor(value));
                // The value the row's condition has now may withhold a word (ALAC has no 32-bit mode). A value the
                // settings file already holds stays: it is shown and selected, only the choice is gone.
                const withheld = Array.isArray(state.omit) ? state.omit : [];
                elements.forEach(function (option, candidate) {
                    option.hidden = withheld.indexOf(candidate) >= 0 && candidate !== value;
                });
                select.value = value;
                select.disabled = state.disabled === true;
            },
            focus: function () { select.focus(); }
        };
    }

    // The row's words as a list, with "Custom" at its end for a value of its own: the field beside the list is there
    // only while the value is none of the words, so nobody has to type "auto" or wonder whether a number may stand
    // where a word does. Choosing Custom starts from the last own value, else from the layout's `start`; without one the
    // field opens empty and the row says what belongs there.
    function buildChoice(row, options) {
        const id = uniqueId('setting');
        const words = formats.wordsOf(row);
        const select = dom.el('select', { class: 'select', attrs: { id: id } }, words.map(function (word) {
            return dom.el('option', { attrs: { value: word }, text: row.value_labels[word] });
        }).concat(dom.el('option', { attrs: { value: CUSTOM_OPTION }, text: 'Custom' })));
        const build = formats.isNumber(row) ? buildNumber : buildText;
        const field = build(row, { entry: options.entry, onChange: options.onChange });
        const own = dom.el('div', { class: 'own-value__field' }, [field.node]);
        const input = field.node.matches('input') ? field.node : field.node.querySelector('input');
        input.setAttribute('aria-label', row.label + ', custom value');
        let shown = { text: '', state: {} };
        let lastOwn = row.start || '';

        // A value being typed may pass through one of the words ("0" on the way to "0.5"), so the field stays until it
        // loses the focus.
        function paint() {
            const typing = own.contains(document.activeElement);
            const word = typing ? null : formats.wordFor(row, shown.text, options.entry, shown.state.edited);
            if (word === null) field.set(shown.text, shown.state);
            if (!typing && word === null && shown.text !== '') lastOwn = shown.text;
            select.value = word === null ? CUSTOM_OPTION : word;
            select.disabled = shown.state.disabled === true;
            own.hidden = word !== null;
        }

        select.addEventListener('change', function () {
            if (select.value !== CUSTOM_OPTION) {
                options.onChange(select.value);
                return;
            }
            options.onChange(lastOwn);
            // An empty start over an empty stored text is no edit, and read as the default it would close the field again.
            shown = { text: lastOwn, state: { disabled: false, edited: true } };
            paint();
            field.focus();
        });
        own.addEventListener('focusout', function () {
            // The focus is still on its way while this event runs, so the next element answers instead of the document.
            window.setTimeout(paint, 0);
        });
        return {
            node: dom.el('div', { class: 'own-value' }, [select, own]),
            id: id,
            set: function (text, state) {
                shown = { text: String(text), state: state };
                paint();
            },
            focus: function () { select.focus(); }
        };
    }

    // Uses a text input with decimal inputmode and explicit stepper buttons rather than native <input type="number">:
    // browsers localize native number inputs to commas on non-English locales and step by 1 under step="any". This
    // control always displays and stores dot-decimals, accepts comma input by normalizing it to a dot, and steps by the
    // row's own increment (0.1 for fine decimal settings, 1 otherwise). The unit beside the field is the one the number is
    // in; a unit typed or pasted behind the number is understood and tidied away when the field loses the focus.
    function buildNumber(row, options) {
        const id = uniqueId('setting');
        const limits = formats.bounds(row, options.entry);
        const attrs = { type: 'text', id: id, inputmode: 'decimal', spellcheck: 'false', autocomplete: 'off' };
        // An empty bitrate leaves it to the encoder; every other number needs one.
        if (row.format === 'bitrate') attrs.placeholder = 'Automatic';
        const input = dom.el('input', { class: 'input number__input', attrs: attrs });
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
            input.value = formats.stepValue(tidy(), delta, limits);
            options.onChange(formats.toStored(row, input.value));
        }

        // The field's text as the field itself would write it: "125000 kbps" in a field of Mbps is 125.
        function tidy() {
            return formats.toField(row, formats.toStored(row, input.value));
        }

        input.addEventListener('input', function () {
            const normalized = normalizeDecimal(input.value);
            if (normalized !== input.value) {
                const start = input.selectionStart;
                const end = input.selectionEnd;
                input.value = normalized;
                if (start !== null && end !== null) input.setSelectionRange(start, end);
            }
            options.onChange(formats.toStored(row, normalized));
        });
        input.addEventListener('blur', function () { input.value = tidy(); });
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
        return {
            node: node,
            id: id,
            set: function (text, state) {
                if (document.activeElement !== input) input.value = formats.toField(row, text);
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

    // A range slider paired with the numeric stepper box for bounded percentage/size settings: dragging moves smoothly
    // in the row's step increments while typing or stepping allows exact entry. A datalist tick marks the default value
    // (such as 100%) when it sits strictly inside the range.
    function buildSlider(row, options) {
        const limits = formats.bounds(row, options.entry);
        const min = limits.min !== null ? limits.min : 0;
        const max = limits.max !== null ? limits.max : 100;
        const rangeAttrs = {
            type: 'range',
            min: String(min),
            max: String(max),
            step: limits.step,
            'aria-label': row.label
        };
        let listNode = null;
        const defaultNum = options.entry ? Number(options.entry.default) : NaN;
        if (Number.isFinite(defaultNum) && defaultNum > min && defaultNum < max) {
            const listId = uniqueId('slider-ticks');
            rangeAttrs.list = listId;
            listNode = dom.el('datalist', { attrs: { id: listId } }, [
                dom.el('option', { attrs: { value: String(defaultNum) } })
            ]);
        }
        const range = dom.el('input', { class: 'slider__range', attrs: rangeAttrs });
        let currentDisabled = false;
        const number = buildNumber(row, {
            entry: options.entry,
            onChange: function (text) {
                const parsed = Number(normalizeDecimal(String(text == null ? '' : text).trim()));
                if (Number.isFinite(parsed)) {
                    range.value = String(Math.min(max, Math.max(min, parsed)));
                }
                options.onChange(text);
            }
        });
        range.addEventListener('input', function () {
            const text = normalizeDecimal(range.value);
            number.set(text, { disabled: currentDisabled });
            options.onChange(text);
        });
        const children = listNode ? [range, listNode, number.node] : [range, number.node];
        return {
            node: dom.el('div', { class: 'slider' }, children),
            id: number.id,
            set: function (text, state) {
                currentDisabled = state.disabled === true;
                number.set(text, state);
                const parsed = Number(normalizeDecimal(String(text == null ? '' : text).trim()));
                if (Number.isFinite(parsed)) {
                    range.value = String(Math.min(max, Math.max(min, parsed)));
                }
                range.disabled = currentDisabled;
            },
            focus: function () {
                range.focus();
            }
        };
    }

    function isColorRow(row) {
        const key = row && typeof row.key === 'string' ? row.key.toLowerCase() : '';
        return /_color($|_)/.test(key);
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
        const offered = function (text) {
            return ce.devices && typeof ce.devices.pickerOptions === 'function'
                ? ce.devices.pickerOptions(row.key, text) : null;
        };
        const picker = offered('');
        if (picker && picker.length > 0) {
            const select = dom.el('select', { class: 'select', attrs: { id: id } });
            let shown = '';
            select.addEventListener('change', function () {
                options.onChange(select.value);
            });
            return {
                node: select,
                id: id,
                set: function (text, state) {
                    const value = String(text);
                    const list = (offered(value) || []).filter(function (item, at, all) {
                        return all.findIndex(function (other) { return other.value === item.value; }) === at;
                    });
                    if (!list.some(function (item) { return item.value === value; })) {
                        list.push({ value: value, label: value });
                    }
                    // The entries follow the devices that are connected; a list that is the same stays, so an open one
                    // is not closed under the pointer.
                    const next = JSON.stringify(list);
                    if (next !== shown) {
                        shown = next;
                        dom.clear(select);
                        list.forEach(function (item) {
                            select.appendChild(dom.el('option', { attrs: { value: item.value }, text: item.label }));
                        });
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
                const hex = formats.hexColor(value);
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

    // The path, list and matrix widgets live in js/rows_collections.js; the row hands them over unchanged.
    function buildPath(row, options) {
        return ce.rowCollections.path(row, options);
    }

    // A hotkey field: the button beside it records the combination through the runtime's own capture (js/hotkey_capture.js,
    // frontend/webui/webui_hotkey_api.h). The browser never records it: a keydown cannot see a Win combination or
    // PrintScreen, the browser keeps some keys for itself, and its names are not the ones the settings file parses, which
    // is why this widget only shows the stored text and asks the runtime for a new one.
    function buildHotkey(row, options) {
        return ce.hotkeyCapture.createControl(row, { onChange: options.onChange });
    }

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
        slider: buildSlider,
        choice: buildChoice,
        text: buildText,
        path: buildPath,
        hotkey: buildHotkey,
        list: buildList,
        matrix: buildMatrix,
        ladder: buildLadder,
        tracks: buildTracks
    };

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
        // What the setting costs while it is on. It is advice and not an error, so it does not look or sound like one.
        const load = dom.el('p', { class: 'setting__load', attrs: { role: 'status' }, hidden: true });
        const node = dom.el('div', {
            class: row.expert ? 'setting setting--expert' : 'setting',
            attrs: { 'data-key': row.key }
        }, [
            dom.el('div', { class: 'setting__head' }, [
                dom.el('div', { class: 'setting__words' }, [title, keyChip, help]),
                dom.el('div', { class: 'setting__control' }, [control.node, reset])
            ]),
            load,
            note
        ]);
        control.node.setAttribute('aria-describedby', helpId);
        if (!control.id) control.node.setAttribute('aria-labelledby', labelId);

        function update(state) {
            const current = state || {};
            control.set(current.value === undefined ? '' : current.value, {
                disabled: current.disabled === true,
                edited: current.edited === true,
                // The words the row withholds while another setting has one value (a codec without a 32-bit mode).
                omit: Array.isArray(current.omit) ? current.omit : []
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
            const cost = current.loadNote || '';
            if (cost === '') {
                dom.clear(load);
                delete load.dataset.note;
            } else if (load.hidden || load.dataset.note !== cost) {
                dom.clear(load);
                load.append(ce.icons.create('alert'), dom.el('span', { text: cost }));
                load.dataset.note = cost;
            }
            load.hidden = cost === '';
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
        describeHotkey: describeHotkey
    };
}(window.ce = window.ce || {}));
