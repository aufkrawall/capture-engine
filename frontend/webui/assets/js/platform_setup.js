// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// How Capture Engine is set up in Windows: autostart, administrator rights, the elevation service and the PawnIO driver
// (frontend/webui/webui_setup_api.h). They are the tray menu's setup items. Windows keeps them, not the settings file,
// so a press acts at once: there is no draft, no Apply and no reset.
//
// One reading and one running action belong to the page, not to a card: the Settings card and the first-run wizard show
// the same rows, a card built while an action runs shows it running, and the runtime runs one action at a time anyway.
// An action can wait for a permission window on the desktop, so its end is the `command` event (js/command_wait.js) and
// what is shown afterwards is always read again, never assumed.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const ROUTE = 'api/v1/setup';
    // Windows closes a permission window by itself after two minutes. This only bounds a wait whose event was lost with
    // the stream, and leaves a slow driver installer its time.
    const ANSWER_MS = 5 * 60 * 1000;
    const PALETTE_HASH = '#settings/hotkeys';

    const SERVICE_STATES = {
        absent: 'Not installed',
        installed: 'Installed, not running',
        running: 'Running',
        unknown: 'Windows did not say whether it is installed.'
    };

    // `on` reads the switch, `actions` are the wire names for turning it on and off, `state` is the line under it.
    const ITEMS = [
        {
            id: 'autostart',
            label: 'Start with Windows',
            help: 'Starts in the tray when you sign in, without opening this window.',
            on: function (setup) { return setup.autostart === true; },
            actions: ['autostart_on', 'autostart_off'],
            state: function () { return ''; }
        },
        {
            id: 'elevation_service',
            label: 'Use the elevation service',
            help: 'Reads CPU sensors and display timing without running Capture Engine as administrator.',
            on: function (setup) { return service(setup).enabled === true; },
            actions: ['elevation_service_install', 'elevation_service_remove'],
            state: function (setup) { return SERVICE_STATES[service(setup).state] || SERVICE_STATES.unknown; }
        },
        {
            id: 'launch_elevated',
            label: 'Always request administrator privileges',
            help: 'Windows asks for permission when you start Capture Engine.',
            on: function (setup) { return setup.launchElevated === true; },
            actions: ['launch_elevated_on', 'launch_elevated_off'],
            state: function (setup) {
                if (setup.launchElevated === true && setup.processElevated !== true) return 'Applies from the next start.';
                return setup.processElevated === true ? 'Capture Engine is running as administrator.' : '';
            }
        },
        {
            id: 'sensor_driver',
            label: 'PawnIO sensor driver',
            help: 'A Microsoft-signed driver that lets Capture Engine read your processor\'s temperature and package power, and the hotspot of GeForce RTX 50 cards.',
            on: function (setup) { return driverInstalled(setup); },
            actions: ['sensor_driver_install', 'sensor_driver_uninstall'],
            words: ['Install', 'Uninstall'],
            warning: 'Other hardware monitors, such as FanControl or LibreHardwareMonitor, may need this driver too.',
            state: function (setup) {
                if (!driverInstalled(setup)) return 'Not installed';
                return setup.processElevated === true || service(setup).enabled === true ? 'Installed'
                    : 'Installed. Reading it also needs the elevation service or administrator privileges.';
            }
        }
    ];

    let setup = null;       // the last reading, or null
    let readMessage = '';   // why there is none
    let reads = 0;          // the newest read wins
    let reading = Promise.resolve();
    let running = '';       // the item whose action has not finished
    let outcome = null;     // { id, text, error } of the last action
    let wanted = '';        // the item the search asked for, until a card shows it
    const views = new Set();

    function service(reading) {
        return reading.elevationService || {};
    }

    function driverInstalled(reading) {
        return Boolean(reading.sensorDriver) && reading.sensorDriver.installed === true;
    }

    // What the end of an action is called: nothing for a change that shows by itself, a plain fact for a person who
    // declined, and the reason for a failure. `answer` is null when the runtime never said.
    function describeEnd(answer) {
        if (!answer) return { text: 'Capture Engine did not confirm this change. The state shown was read again.', error: true };
        if (answer.ok) return null;
        if (answer.canceled) return { text: 'Permission was not given, so nothing was changed.', error: false };
        const code = /^Windows error (\d+)$/.exec(answer.message);
        if (code) return { text: 'This change did not complete (Windows error ' + code[1] + ').', error: true };
        return {
            text: answer.message === '' ? 'This change did not complete.'
                : answer.message.charAt(0).toUpperCase() + answer.message.slice(1) + '.',
            error: true
        };
    }

    function waitingText(id) {
        return id === 'autostart' && setup && setup.launchElevated !== true ? 'Working…'
            : 'Working… If Windows needs your permission and no window appears, look for a flashing icon in the taskbar.';
    }

    function paintAll() {
        views.forEach(function (paint) { paint(); });
    }

    function refresh() {
        reading = readSetup();
        return reading;
    }

    async function readSetup() {
        reads += 1;
        const read = reads;
        const result = await ce.api.send('GET', ROUTE);
        if (read !== reads) return;
        setup = result.ok && result.data ? result.data : null;
        readMessage = setup ? '' : result.message || 'The setup in Windows could not be read.';
        paintAll();
    }

    async function run(item, turnOn) {
        if (running !== '') return;
        running = item.id;
        outcome = null;
        try {
            paintAll();
            const started = await ce.api.send('POST', ROUTE, { action: item.actions[turnOn ? 0 : 1] });
            const end = started.ok ? describeEnd(await ce.commands.wait(started.data && started.data.request, ANSWER_MS))
                : { text: started.message, error: true };
            outcome = end ? { id: item.id, text: end.text, error: end.error } : null;
            // A person who left the rows while the action ran is told where they are now.
            if (outcome && views.size === 0 && ce.shell) ce.shell.toast(outcome.text, outcome.error ? 'error' : 'info');
            // The controls stay locked until the new state is known, so none of them shows the old one as an offer.
            await refresh();
        } finally {
            running = '';  // whatever went wrong, the rows must not stay locked until the page is loaded again
            paintAll();
        }
    }

    function buildSwitch(item, id) {
        const input = dom.el('input', { class: 'switch__input', attrs: { type: 'checkbox', id: id } });
        const word = dom.el('span', { class: 'switch__word' });
        input.addEventListener('change', function () { run(item, input.checked); });
        return {
            node: dom.el('label', { class: 'switch', attrs: { for: id } }, [
                input, dom.el('span', { class: 'switch__track', attrs: { 'aria-hidden': 'true' } }), word
            ]),
            focus: function () { input.focus(); },
            paint: function (on, locked) {
                // While its own action runs, the switch keeps the position the person gave it.
                if (running !== item.id) input.checked = on;
                input.disabled = locked;
                word.textContent = setup ? (input.checked ? 'On' : 'Off') : '';
            }
        };
    }

    // A driver is installed and removed rather than switched, and removing it asks once more, because other programs may
    // use it: the first press shows the warning and turns the button into the answer to it.
    function buildButton(item, id) {
        const button = dom.el('button', { class: 'button', attrs: { type: 'button', id: id } });
        const keep = dom.el('button', { class: 'button button--quiet', attrs: { type: 'button' }, text: 'Keep it' });
        const warning = dom.el('p', { class: 'setting__load', attrs: { role: 'status' } },
            [ce.icons.create('alert'), dom.el('span', { text: item.warning })]);
        let on = false;
        let asking = false;
        function show() {
            button.textContent = asking ? item.words[1] + ' anyway' : item.words[on ? 1 : 0];
            keep.hidden = !asking;
            warning.hidden = !asking;
        }
        button.addEventListener('click', function () {
            if (on && !asking) {
                asking = true;
                show();
                return;
            }
            asking = false;
            run(item, !on);
        });
        keep.addEventListener('click', function () {
            asking = false;
            show();
            button.focus();
        });
        return {
            node: dom.el('div', { class: 'card__actions' }, [button, keep]),
            below: warning,
            focus: function () { button.focus(); },
            paint: function (next, locked) {
                on = next;
                if (!on || locked) asking = false;
                button.disabled = locked;
                show();
            }
        };
    }

    let ids = 0;
    function buildRow(item) {
        ids += 1;
        const id = 'platform-setup-' + ids;
        const control = item.words ? buildButton(item, id) : buildSwitch(item, id);
        const state = dom.el('p', { class: 'setting__help platform-setup__state' });
        const end = dom.el('p', { class: 'setting__help platform-setup__end', attrs: { role: 'status' } });
        const node = dom.el('div', { class: 'setting', attrs: { 'data-setup': item.id } }, [
            dom.el('div', { class: 'setting__head' }, [
                dom.el('div', { class: 'setting__words' }, [
                    dom.el('div', { class: 'setting__title' }, [
                        dom.el('label', { class: 'setting__label', attrs: { for: id }, text: item.label })
                    ]),
                    dom.el('p', { class: 'setting__help', text: item.help }),
                    state
                ]),
                dom.el('div', { class: 'setting__control' }, [control.node])
            ]),
            control.below || null,
            end
        ]);
        return {
            id: item.id,
            node: node,
            focus: control.focus,
            paint: function () {
                control.paint(setup !== null && item.on(setup), setup === null || running !== '');
                state.textContent = setup ? item.state(setup) : '';
                const said = running === item.id ? { text: waitingText(item.id), error: false }
                    : outcome && outcome.id === item.id ? outcome : null;
                end.textContent = said ? said.text : '';
                end.classList.toggle('setting__note', Boolean(said) && said.error);
            }
        };
    }

    // The rows for `only` (item ids; all of them without it) as a card's body.
    function build(only) {
        const rows = ITEMS.filter(function (item) {
            return !Array.isArray(only) || only.length === 0 || only.indexOf(item.id) >= 0;
        }).map(buildRow);
        const failed = dom.el('p', { class: 'setting__note', attrs: { role: 'status' } });
        const node = dom.el('div', { class: 'platform-setup' }, [failed].concat(rows.map(function (row) {
            return row.node;
        })));
        function paint() {
            failed.textContent = readMessage;
            failed.hidden = readMessage === '';
            rows.forEach(function (row) { row.paint(); });
        }
        function reveal() {
            const row = rows.filter(function (candidate) { return candidate.id === wanted; })[0];
            if (!row || !node.isConnected) return;
            wanted = '';
            row.node.scrollIntoView({ block: 'center' });
            dom.pointOut(row.node);
            // A control takes no focus before the first reading unlocks it.
            reading.then(function () { if (node.isConnected) row.focus(); });
        }
        // The tray menu may have changed something while this tab was in the background.
        function seen() {
            if (!document.hidden && running === '') refresh();
        }
        // What an earlier visit was told is old news on a new one; a running action is not.
        if (running === '') outcome = null;
        views.add(paint);
        paint();
        if (running === '') refresh();
        document.addEventListener('visibilitychange', seen);
        window.addEventListener('ce-setup-wanted', reveal);
        queueMicrotask(reveal);  // the caller has put the card on the page by then
        return {
            node: node,
            destroy: function () {
                views.delete(paint);
                document.removeEventListener('visibilitychange', seen);
                window.removeEventListener('ce-setup-wanted', reveal);
            }
        };
    }

    // The rows as the search finds them (js/boot.js registers this beside the settings).
    function paletteItems() {
        return ITEMS.map(function (item) {
            return {
                id: 'setup:' + item.id,
                label: item.label,
                keywords: item.help + ' autostart startup admin elevated uac',
                hint: 'Settings / Hotkeys and startup',
                icon: 'settings',
                group: 'Settings',
                run: function () {
                    wanted = item.id;
                    if (location.hash === PALETTE_HASH) window.dispatchEvent(new Event('ce-setup-wanted'));
                    else location.hash = PALETTE_HASH;
                }
            };
        });
    }

    ce.cards.register('platform_setup', { build: function () { return build(); } });
    ce.platformSetup = { build: build, items: ITEMS, describeEnd: describeEnd, paletteItems: paletteItems };
}(window.ce = window.ce || {}));
