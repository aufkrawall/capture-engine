// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The menu beside the top bar's Record button: everything else a hotkey can do, with the key that does it in a game.
//
// The same list feeds the search (js/palette.js), so "screenshot" typed there does what the menu entry does. An entry
// says when it cannot work instead of failing on the press: a benchmark and the overlay belong to a hooked game, and a
// second recording cannot start beside a running one. js/shell_chrome.js mounts it and hands it every status.
//
// Keyboard: the arrow button opens it with Enter, Space or Arrow down; inside, the arrows, Home and End move, Escape and
// Tab leave. A press anywhere else closes it.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    function hooked(state) {
        return state.target !== '';
    }

    function idle(state) {
        return !state.running && !state.finalizing;
    }

    const STOP_FIRST = 'Stop what is running first.';

    // `needs` is the sentence an unavailable entry shows as its tooltip and in the search; a function where it depends
    // on the state.
    const ACTIONS = [
        { id: 'stream', label: 'Start streaming', icon: 'stream', hotkey: 'Hotkeys.stream',
          command: 'recording/start', body: { mode: 'stream' },
          ready: function (state) { return state.streaming && idle(state); },
          needs: function (state) {
              return state.streaming ? STOP_FIRST : 'Set it up in Recording > Streaming first.';
          } },
        { id: 'screenshot', label: 'Take a screenshot', icon: 'camera', hotkey: 'Hotkeys.screenshot',
          command: 'screenshot', body: {}, ready: function () { return true; }, needs: '' },
        { id: 'replay', label: 'Start the replay buffer', icon: 'replay', hotkey: 'Hotkeys.toggle_replay',
          command: 'recording/start', body: { mode: 'replay_buffer' }, ready: idle,
          needs: STOP_FIRST },
        { id: 'audio', label: 'Record audio only', icon: 'audio', hotkey: 'Hotkeys.audio_only',
          command: 'recording/start', body: { mode: 'audio' }, ready: idle,
          needs: STOP_FIRST },
        { id: 'benchmark', label: 'Start or stop a benchmark', icon: 'benchmarks', hotkey: 'Hotkeys.benchmark',
          command: 'benchmark/toggle', body: {}, ready: hooked, needs: 'Needs a hooked game.' },
        { id: 'overlay', label: 'Show or hide the overlay', icon: 'overlay', hotkey: 'Hotkeys.toggle_overlay',
          command: 'overlay/toggle', body: {}, ready: hooked, needs: 'Needs a hooked game.' }
    ];

    // What an entry reads of the status document; a page without one can do nothing.
    function stateOf(status, connection) {
        const recording = status && status.recording ? status.recording : {};
        return {
            usable: Boolean(status) && connection === 'live' && status.state === 'ready',
            running: recording.state === 'live' || recording.state === 'starting' || recording.state === 'stopping',
            finalizing: Boolean(status) && Number.isFinite(status.finalizing) && status.finalizing > 0,
            streaming: Boolean(status && status.streaming && status.streaming.available === true),
            target: status && status.target && typeof status.target.process === 'string' ? status.target.process : ''
        };
    }

    function available(action, state) {
        return state.usable && action.ready(state);
    }

    // `run(command, body)` is the shell's own command call, which reports a refusal.
    function build(run) {
        let state = stateOf(null, '');
        const toggle = dom.el('button', {
            class: 'button button--record record__more',
            attrs: { type: 'button', 'aria-haspopup': 'menu', 'aria-expanded': 'false', 'aria-label': 'More actions',
                title: 'Streaming, screenshot, replay buffer and more' }
        }, [ce.icons.create('chevron')]);
        const menu = dom.el('div', { class: 'record__menu', attrs: { role: 'menu', 'aria-label': 'More actions' },
            hidden: true });
        const entries = ACTIONS.map(function (action) {
            const keys = dom.el('span', { class: 'record__keys' });
            const button = dom.el('button', {
                class: 'record__item',
                attrs: { type: 'button', role: 'menuitem', tabindex: '-1', 'data-action': action.id }
            }, [ce.icons.create(action.icon), dom.el('span', { class: 'record__label', text: action.label }), keys]);
            button.addEventListener('click', function () {
                close(true);
                run(action.command, action.body);
            });
            menu.appendChild(button);
            return { action: action, button: button, keys: keys };
        });

        function enabled() {
            return entries.filter(function (entry) { return !entry.button.disabled; });
        }

        function paint() {
            entries.forEach(function (entry) {
                const ready = available(entry.action, state);
                entry.button.disabled = !ready;
                const needs = typeof entry.action.needs === 'function' ? entry.action.needs(state) : entry.action.needs;
                entry.button.setAttribute('title', ready || !state.usable ? '' : needs);
                dom.clear(entry.keys);
                const chord = ce.chrome.hotkeyKeys(entry.action.hotkey);
                if (chord) entry.keys.appendChild(chord);
            });
        }

        function open() {
            paint();
            menu.hidden = false;
            toggle.setAttribute('aria-expanded', 'true');
            const first = enabled()[0];
            if (first) first.button.focus();
            document.addEventListener('pointerdown', onOutside, true);
        }

        function close(refocus) {
            if (menu.hidden) return;
            menu.hidden = true;
            toggle.setAttribute('aria-expanded', 'false');
            document.removeEventListener('pointerdown', onOutside, true);
            if (refocus) toggle.focus();
        }

        function onOutside(event) {
            if (!menu.contains(event.target) && !toggle.contains(event.target)) close(false);
        }

        function move(step) {
            const list = enabled();
            if (list.length === 0) return;
            const at = list.map(function (entry) { return entry.button; }).indexOf(document.activeElement);
            const next = step === 'first' ? 0 : step === 'last' ? list.length - 1 : (at + step + list.length) % list.length;
            list[next].button.focus();
        }

        toggle.addEventListener('click', function () {
            if (menu.hidden) open();
            else close(false);
        });
        toggle.addEventListener('keydown', function (event) {
            if (event.key !== 'ArrowDown' || !menu.hidden) return;
            event.preventDefault();
            open();
        });
        menu.addEventListener('keydown', function (event) {
            const steps = { ArrowDown: 1, ArrowUp: -1, Home: 'first', End: 'last' };
            if (event.key === 'Escape') {
                event.preventDefault();
                close(true);
            } else if (event.key === 'Tab') {
                close(false);
            } else if (Object.prototype.hasOwnProperty.call(steps, event.key)) {
                event.preventDefault();
                move(steps[event.key]);
            }
        });

        return {
            toggle: toggle,
            menu: menu,
            render: function (status, connection) {
                state = stateOf(status, connection);
                if (!menu.hidden) paint();
            },
            // The actions that work right now, as the search lists them.
            items: function () {
                return ACTIONS.filter(function (action) { return available(action, state); }).map(function (action) {
                    return {
                        id: 'action:' + action.id,
                        label: action.label,
                        hint: ce.chrome.hotkeyText(action.hotkey),
                        icon: action.icon,
                        group: 'Actions',
                        run: function () {
                            run(action.command, action.body);
                        }
                    };
                });
            }
        };
    }

    ce.recordMenu = { build: build };
}(window.ce = window.ce || {}));
