// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Settings page's hotkey capture control (the web UI plan, section 10 "Hotkeys uses capture"; the routes are
// frontend/webui/webui_hotkey_api.h, the event is frontend/webui/webui_events.h).
//
// A hotkey row cannot record its own combination in the browser: a keydown never sees a Win combination or PrintScreen,
// the browser keeps some combinations for itself, and the names it offers are not the ones the settings file parses. The
// runtime can, because its low-level keyboard hook is already there for the configured hotkeys: while a capture runs it
// consumes every key press, so the chord being recorded cannot fire a CaptureEngine hotkey, a browser shortcut or
// anything in the page. The row's button therefore arms that capture, and the combination arrives afterwards as the
// `hotkey` event carrying the config text the [Hotkeys] loader reads back. The page writes it into the row's draft, never
// into the settings file: a recorded combination is a change a person reviews and applies like any other.
//
// One capture per page. A second row would wait for a chord the runtime has already given away, so the armed row owns
// the button and every other row's button is disabled while it runs. A second tab's begin is answered by the runtime
// itself (its busy answer), which the row shows as it stands.
//
// While a capture runs the runtime swallows the keys, and the page must not act on one it still receives: `active()` is
// what boot.js (Ctrl+K), settings_view.js (the tab strip) and apply_bar.js (Ctrl+S) ask before they treat a key as their
// own, because recording Ctrl+K would otherwise open the palette instead of the combination.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    // The two routes of frontend/webui/webui_hotkey_api.h, relative to the page's directory like every other route.
    const ROUTES = {
        begin: 'api/v1/hotkey/capture',
        cancel: 'api/v1/hotkey/capture/cancel'
    };
    // How often an armed control repaints its countdown. The seconds are read from the clock, never counted down.
    const TICK_MS = 250;
    const IDLE_LABEL = 'Set hotkey';
    const ARMED_LABEL = 'Cancel';
    const IDLE_TITLE = 'Press a key combination to assign this hotkey';
    const ARMED_TITLE = 'Cancel hotkey capture';
    // How a stored combination reads in the field.
    const DISPLAY_WORDS = {
        CTRL: 'Ctrl', CONTROL: 'Ctrl', ALT: 'Alt', SHIFT: 'Shift', WIN: 'Win', WINDOWS: 'Win',
        MINUS: '-', PLUS: '=', EQUALS: '=', SPACE: 'Space',
        PAGEUP: 'Page up', PGUP: 'Page up', PAGEDOWN: 'Page down', PGDN: 'Page down',
        INSERT: 'Insert', INS: 'Insert', DELETE: 'Delete', DEL: 'Delete',
        BACKSPACE: 'Backspace', BACK: 'Backspace', ENTER: 'Enter', RETURN: 'Enter',
        TAB: 'Tab', ESC: 'Esc', ESCAPE: 'Esc', UP: 'Up', DOWN: 'Down', LEFT: 'Left', RIGHT: 'Right',
        PRINTSCREEN: 'Print screen', PRTSC: 'Print screen', SCROLLLOCK: 'Scroll lock', PAUSE: 'Pause', BREAK: 'Pause'
    };

    function describeHotkey(text) {
        if (typeof text !== 'string' || text === '') return '';
        return text.split('+').map(function (part) {
            const upper = part.trim().toUpperCase();
            return DISPLAY_WORDS[upper] || part.trim();
        }).join(' + ');
    }
    // One sentence for every capture that recorded nothing: the empty chord a canceled or timed-out capture sends, and
    // the deadline the page gives a capture whose event never arrives.
    const NOTHING_RECORDED = 'No key pressed; hotkey unchanged.';
    const START_FAILED = 'Could not start hotkey capture. Try again in a moment.';

    // The one capture this page may run ({ key, deadline, onChange }), the sentence a row has to say, and the repaints of
    // the rows that are mounted. Module state rather than row state: "one at a time" is a property of the page, and the
    // row that is not armed still has to say why its button is disabled. `onChange` is the row's own reporter from
    // js/rows.js, so a recorded combination reaches the draft the way every other widget's value does.
    let capture = null;
    let timer = 0;
    let nextId = 0;
    const notices = new Map();
    const paints = new Set();

    // At least one second while a capture runs: the runtime ends it at the deadline, and a row that says "0 s left"
    // claims a state the next tick has already taken away.
    function secondsLeft() {
        if (!capture) return 0;
        return Math.max(1, Math.ceil((capture.deadline - Date.now()) / 1000));
    }

    function stopTimer() {
        if (timer) window.clearInterval(timer);
        timer = 0;
    }

    function paintAll() {
        paints.forEach(function (paint) {
            try {
                paint();
            } catch (error) {
                // One row must never stop the others from repainting.
            }
        });
    }

    // Ends the page's own belief that a capture runs. What was recorded is the event's answer, not this one: this only
    // stops the countdown and lets the rows repaint.
    function finish() {
        capture = null;
        stopTimer();
        paintAll();
    }

    // The runtime ends a capture at its own deadline. The countdown is the same clock, so the row stops claiming to
    // record at that moment instead of waiting for an event that may never arrive (a dropped stream, a closed tab's
    // session). The runtime is not asked to cancel: it has no capture to cancel at that point.
    function expire() {
        if (!capture || Date.now() < capture.deadline) return;
        const key = capture.key;
        notices.set(key, NOTHING_RECORDED);
        finish();
    }

    function arm(key, timeoutMs, onChange) {
        capture = { key: key, deadline: Date.now() + Math.max(0, timeoutMs), onChange: onChange };
        notices.delete(key);
        stopTimer();
        timer = window.setInterval(function () {
            expire();
            paintAll();
        }, TICK_MS);
        paintAll();
    }

    function begin(key, onChange) {
        notices.delete(key);
        ce.api.send('POST', ROUTES.begin, {}).then(function (result) {
            if (!result.ok) {
                // A refusal is the runtime's sentence as the route passes it on (its busy answer, or this build cannot
                // watch the keyboard): the row shows those words rather than a second one of its own.
                notices.set(key, result.message || START_FAILED);
                finish();
                return;
            }
            const data = result.data && typeof result.data === 'object' ? result.data : {};
            arm(key, typeof data.timeout_ms === 'number' ? data.timeout_ms : 0, onChange);
        }, function () {
            notices.set(key, START_FAILED);
            finish();
        });
    }

    function cancel(key) {
        ce.api.send('POST', ROUTES.cancel, {}).then(function (result) {
            if (!result.ok) {
                notices.set(key, result.message || START_FAILED);
            }
            finish();
        }, function () {
            notices.set(key, START_FAILED);
            finish();
        });
    }

    // The button: arm this row's capture, or disarm the one it runs. A row that is not the armed one cannot start a
    // second (its button is disabled), so this has exactly two meanings.
    function toggle(key, onChange) {
        if (!capture) {
            begin(key, onChange);
            return;
        }
        if (capture.key === key) cancel(key);
    }

    // One `hotkey` event: the combination the runtime recorded, or "" for a capture that was canceled or timed out. The
    // text is the config spelling already, so it goes into the row's draft as it stands.
    function event(payload) {
        const combo = payload && typeof payload.combo === 'string' ? payload.combo : '';
        if (!capture) {
            // A capture this page did not start: another tab's, or one whose event arrived after this page gave the
            // capture up. A chord that belongs to no row of this page must not land in one.
            return;
        }
        const armed = capture;
        if (combo !== '') {
            notices.delete(armed.key);
            if (typeof armed.onChange === 'function') armed.onChange(combo);
        } else {
            notices.set(armed.key, NOTHING_RECORDED);
        }
        finish();
    }

    // One row's control: the stored combination, the button that records or cancels, and the one sentence the row has to
    // say. `set` comes from js/rows.js like every other widget's; the capture state is this module's.
    function createControl(row, options) {
        const spec = options || {};
        nextId += 1;
        const id = 'hotkey-' + nextId;
        const stateId = 'hotkey-state-' + nextId;
        const input = dom.el('input', {
            class: 'input hotkey',
            attrs: {
                type: 'text',
                id: id,
                readonly: true,
                autocomplete: 'off',
                spellcheck: 'false',
                placeholder: 'Not set'
            }
        });
        const button = dom.el('button', {
            class: 'button hotkey__record',
            attrs: { type: 'button', 'aria-describedby': stateId }
        });
        // Hotkeys.start_stop always falls back to F9 when empty; every other hotkey can be unbound by clearing it.
        const canUnbind = String(row.key || '').toLowerCase() !== 'hotkeys.start_stop';
        const clear = canUnbind ? dom.el('button', {
            class: 'button button--quiet hotkey__clear',
            attrs: { type: 'button', title: 'Unbind this hotkey', 'aria-label': 'Clear ' + row.label },
            text: 'Clear'
        }) : null;
        const state = dom.el('p', { class: 'hotkey__state', attrs: { id: stateId, role: 'status' } });
        const node = dom.el('div', { class: 'hotkey__field' }, clear ? [input, button, clear, state] : [input, button, state]);
        let text = '';
        let disabled = false;

        // The row's own sentence: what the armed capture says, why the button is disabled while another row records, or
        // what the last attempt answered. A rebuilt row starts clean, which is why the notice is dropped on mount.
        notices.delete(row.key);

        function paint() {
            const armed = capture !== null && capture.key === row.key;
            const busy = capture !== null && !armed;
            input.value = describeHotkey(text);
            input.disabled = disabled;
            input.setAttribute('aria-busy', armed ? 'true' : 'false');
            button.textContent = armed ? ARMED_LABEL : IDLE_LABEL;
            button.disabled = disabled || busy;
            button.setAttribute('title', armed ? ARMED_TITLE : IDLE_TITLE);
            if (clear) {
                clear.hidden = text === '';
                clear.disabled = disabled || armed || busy;
            }
            let words = '';
            if (armed) {
                words = 'Press the keys, Esc cancels - ' + secondsLeft() + ' s left';
            } else if (busy) {
                words = 'Another hotkey is being set.';
            } else {
                words = notices.get(row.key) || '';
            }
            state.textContent = words;
            state.hidden = words === '';
            node.classList.toggle('hotkey__field--armed', armed);
        }

        button.addEventListener('click', function () {
            if (button.disabled) return;
            toggle(row.key, spec.onChange);
        });
        if (clear) {
            clear.addEventListener('click', function () {
                if (clear.disabled) return;
                notices.delete(row.key);
                if (typeof spec.onChange === 'function') spec.onChange('');
            });
        }
        paints.add(paint);
        paint();

        return {
            node: node,
            id: id,
            set: function (value, next) {
                text = value === undefined || value === null ? '' : String(value);
                disabled = Boolean(next && next.disabled === true);
                paint();
            },
            focus: function () {
                input.focus();
            },
            // A row that is rebuilt (a tab switch, a scope change) must not leave a capture running behind it: the
            // runtime would keep the keyboard swallowed and the chord would arrive for a row nobody can see.
            destroy: function () {
                paints.delete(paint);
                notices.delete(row.key);
                if (capture !== null && capture.key === row.key) cancel(row.key);
            }
        };
    }

    ce.hotkeyCapture = {
        active: function () {
            return capture !== null;
        },
        row: function () {
            return capture !== null ? capture.key : '';
        },
        event: event,
        describeHotkey: describeHotkey,
        createControl: createControl
    };
}(window.ce = window.ce || {}));
