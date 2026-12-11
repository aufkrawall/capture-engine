// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The first-run wizard (the web UI plan, section 10 and section 13 slice 1C item 8): the one page a person sees once,
// over the shell, the first time the editor opens.
//
// Four steps in the plan's order - where recordings go, which encoder records them, the keys the settings already
// carry, and the two platform extras CaptureEngine can already report - then Done. Nothing here invents a capability:
// the folder is typed (a folder window belongs to the desktop-user agent), the folder and the encoder are the same
// rows the Recording page shows, the hotkeys are read-only (capturing a combination is a separate unit), and the two
// platform extras are shown with the state the runtime reports and pointed at the tray menu, which is where they are
// actually set up.
//
// Whether it shows is one fact, and it lives in the settings: [UI] first_run_done. Done and Skip both write it through
// the editor's own draft and apply (ce.store.set + ce.store.apply: no new write surface), and both close the wizard
// even when that write failed, with a toast naming what failed and with the marker taken back out of the draft, because
// a refused write saved nothing. Escape counts as Skip: whoever dismissed the window has seen it, and asking again on
// every start is what made the wizard a nuisance. It also does not ask while the store could not read the settings at
// all: there the marker is unknown rather than absent (see shouldShow).
//
// Every string that reaches the DOM goes through textContent (js/dom.js), so a path or a runtime sentence can never
// become markup.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    // The marker the wizard owns. It is a schema key (common/config/config_schema_tweaks.cpp) and one of the layout's
    // hidden ones, because a row for it would ask a person to set a marker by hand.
    const MARKER_KEY = 'UI.first_run_done';
    const OUTPUT_KEY = 'Output.output_dir';
    const ENCODER_KEY = 'Video.encoder';
    // The spellings the settings loader accepts for a boolean (common/config/config.cpp): the marker counts as written
    // for any of them, so a settings file edited by hand does not bring the wizard back.
    const TRUE_WORDS = ['true', '1', 'yes', 'on'];
    // The one word the wizard needs for an encoder value when the settings layout did not load: a stored spelling is
    // never shown to a person (the web UI plan, section 9.6).
    const ENCODER_WORDS = { auto: 'Automatic' };
    // The eight hotkeys of the settings file, in the order the Settings page lists them. Their words come from the
    // layout's own rows, so the wizard and the settings page cannot name one key two ways.
    const HOTKEYS = [
        'Hotkeys.start_stop',
        'Hotkeys.toggle_overlay',
        'Hotkeys.screenshot',
        'Hotkeys.audio_only',
        'Hotkeys.benchmark',
        'Hotkeys.save_replay',
        'Hotkeys.toggle_replay',
        'Hotkeys.stream'
    ];
    // What the platform step offers: the id webui_health.cpp answers for each one, what it is for, and what to call it.
    const SETUP_OFFERS = [
        {
            id: 'elevation_service',
            title: 'Elevation service',
            what: 'Reads CPU sensors and display timing without running Capture Engine as administrator.'
        },
        {
            id: 'sensor_driver',
            title: 'PawnIO sensor driver',
            what: 'A Microsoft-signed driver that lets Capture Engine read your processor\'s temperature and ' +
                'package power.'
        }
    ];
    const NOT_INSTALLED = 'Not installed';
    const NOT_REPORTED = 'Not reported';
    const SETUP_UNREADABLE = 'Capture Engine did not answer with its setup state, so only the settings file can ' +
        'tell whether either one is installed.';

    let dialog = null;
    let binding = null;
    let state = null;

    function isTrue(text) {
        return TRUE_WORDS.indexOf(String(text).toLowerCase()) >= 0;
    }

    function toast(message, kind) {
        if (!ce.shell || typeof ce.shell.toast !== 'function') return;
        ce.shell.toast(message, kind);
    }

    // Markup ------------------------------------------------------------------------------------------------

    function rowSpec(key, widget, label, help, extra) {
        const spec = {
            key: key,
            widget: widget,
            label: label,
            help: help,
            unit: '',
            value_labels: {},
            expert: false
        };
        if (extra) {
            Object.keys(extra).forEach(function (name) {
                spec[name] = extra[name];
            });
        }
        return spec;
    }

    // The encoder's friendly value words, taken from the row the settings layout places for the key: the wizard shows
    // the same choices in the same words as the Recording page rather than a second copy of sixteen labels.
    function encoderWords() {
        const row = ce.store && typeof ce.store.rowFor === 'function' ? ce.store.rowFor(ENCODER_KEY) : null;
        const words = Object.assign({}, ENCODER_WORDS);
        const known = row && row.value_labels ? row.value_labels : {};
        Object.keys(known).forEach(function (value) {
            words[value] = known[value];
        });
        return words;
    }

    function combinationOf(key) {
        const text = ce.store.value(key);
        const written = ce.rows && typeof ce.rows.describeHotkey === 'function'
            ? ce.rows.describeHotkey(text)
            : String(text === null || text === undefined ? '' : text);
        return written === '' ? 'Not set' : written;
    }

    function stepHead(title, intro, icon) {
        return dom.el('div', { class: 'wizard__words' }, [
            dom.el('span', { class: 'wizard__glyph' }, [ce.icons.create(icon)]),
            dom.el('h3', { class: 'wizard__title', text: title }),
            dom.el('p', { class: 'wizard__intro', text: intro })
        ]);
    }

    // Step one: the folder recordings are written to, as the path row of the Recording page behaves - a typed path
    // with the same validation, because a folder window is what the desktop-user agent would have to offer.
    function buildOutputStep() {
        return [
            stepHead('Where your recordings go',
                'Recordings are written to this folder. Choose one with Browse, type its full path, or leave the ' +
                'field empty to keep recordings next to Capture Engine.', 'folder'),
            binding.nodeFor(OUTPUT_KEY)
        ];
    }

    // Step two: the encoder, showing the value the settings already hold - Automatic unless a person chose otherwise.
    function buildEncoderStep() {
        return [
            stepHead('Which encoder records your video',
                'Automatic uses the encoder your graphics card handles best, so you never have to know which ' +
                'encoders it has.', 'film'),
            binding.nodeFor(ENCODER_KEY)
        ];
    }

    // Step three: the configured hotkeys, read from the settings snapshot and shown as words. This step changes
    // nothing, because choosing a combination means capturing a key, which is a unit of its own.
    //
    // The sentence names no focused window on purpose: the keys are registered with the system
    // (`RegisterHotKey(NULL, ...)`) and a low-level keyboard hook covers the foreground application that suppresses them,
    // which is why the hook exists at all (runtime/desktop/hotkey_input_hook.h). A first-run user must not read that a
    // game has to be running and in front.
    function buildHotkeysStep() {
        const list = dom.el('dl', { class: 'wizard__keys' });
        let shown = 0;
        HOTKEYS.forEach(function (key) {
            const label = typeof ce.store.labelFor === 'function' ? ce.store.labelFor(key) : '';
            // A key the layout does not place answers with its own address, which no page shows: it is left out
            // instead of putting a file spelling in front of a person.
            if (label === '' || label === key) return;
            shown += 1;
            list.appendChild(dom.el('div', { class: 'wizard__key' }, [
                dom.el('dt', { class: 'wizard__key-label', text: label }),
                dom.el('dd', { class: 'wizard__key-value', text: combinationOf(key) })
            ]));
        });
        const body = [
            stepHead('The keys you can press',
                'These work while Capture Engine runs. Each one can be changed later in Settings > Hotkeys and startup.',
                'keyboard')
        ];
        if (shown === 0) {
            body.push(dom.el('p', { class: 'empty', text: 'The configured hotkeys could not be read.' }));
            return body;
        }
        body.push(list);
        return body;
    }

    // Step four: the two platform extras. Neither can be set up from this page, so the step says where the setup
    // lives and offers the one action the page already has - the settings file, which is where the rest of the setup
    // and every other setting is.
    function buildSetupStep() {
        const list = dom.el('ul', { class: 'wizard__setup' });
        const views = new Map();
        const status = dom.el('p', { class: 'wizard__status', attrs: { role: 'status' }, hidden: true });
        state.setup = views;
        state.setupStatus = status;
        SETUP_OFFERS.forEach(function (offer) {
            const mark = dom.el('span', { class: 'wizard__setup-mark', attrs: { 'aria-hidden': 'true' } });
            const stateLine = dom.el('p', { class: 'wizard__setup-state', text: 'Checking' });
            views.set(offer.id, { mark: mark, status: stateLine });
            list.appendChild(dom.el('li', { class: 'wizard__setup-item' }, [
                dom.el('div', { class: 'wizard__setup-head' }, [
                    mark,
                    dom.el('span', { class: 'wizard__setup-title', text: offer.title })
                ]),
                dom.el('p', { class: 'wizard__setup-what', text: offer.what }),
                stateLine
            ]));
        });
        const open = dom.el('button', {
            class: 'button',
            attrs: { type: 'button' },
            text: 'Open the settings file'
        });
        open.addEventListener('click', function () {
            open.disabled = true;
            ce.api.command('config/open', {}).then(function (result) {
                open.disabled = false;
                if (!result.ok) toast(result.message, 'error');
            });
        });
        return [
            stepHead('Two optional extras',
                'Neither is needed to record, and neither can be set up from this page: both are handled from the ' +
                'Capture Engine tray menu.', 'shield'),
            list,
            status,
            dom.el('p', {
                class: 'wizard__note',
                text: 'You can adjust all other settings on the Recording, Audio, Overlay, Enhancements, and ' +
                    'Settings pages, or edit config.ini directly.'
            }),
            dom.el('div', { class: 'card__actions' }, [open])
        ];
    }

    // Each step's short name is what the rail lists; the step's own heading says the rest.
    const STEPS = [
        { id: 'output', label: 'Recordings folder', build: buildOutputStep },
        { id: 'encoder', label: 'Encoder', build: buildEncoderStep },
        { id: 'hotkeys', label: 'Hotkeys', build: buildHotkeysStep },
        { id: 'setup', label: 'Optional extras', build: buildSetupStep }
    ];

    // Steps -------------------------------------------------------------------------------------------------

    function showStep(index, focus) {
        if (!state) return;
        const next = Math.min(Math.max(index, 0), STEPS.length - 1);
        state.step = next;
        state.bodies.forEach(function (body, position) {
            body.hidden = position !== next;
        });
        state.counter.textContent = 'Step ' + (next + 1) + ' of ' + STEPS.length;
        // The rail: steps before this one are done (a check in place of the number), this one is current.
        state.progress.forEach(function (item, position) {
            const done = position < next;
            item.button.dataset.state = done ? 'done' : position === next ? 'current' : 'todo';
            if (position === next) item.button.setAttribute('aria-current', 'step');
            else item.button.removeAttribute('aria-current');
            dom.clear(item.bubble);
            if (done) item.bubble.appendChild(ce.icons.create('check'));
            else item.bubble.textContent = String(position + 1);
        });
        state.back.hidden = next === 0;
        state.next.hidden = next === STEPS.length - 1;
        state.done.hidden = next !== STEPS.length - 1;
        if (focus) state.bodies[next].focus();
    }

    function loadSetup() {
        if (!state) return;
        ce.api.status().then(function (result) {
            if (!state) return;
            paintSetup(result.ok && result.data && Array.isArray(result.data.health) ? result.data.health : null);
        }, function () {
            if (state) paintSetup(null);
        });
    }

    // One row per offer: the runtime's own sentence when it reports the item, "Not installed" when it does not (a row
    // exists only for something installed, running, or asked for and missing - webui_health.cpp), and a green check or
    // an amber dot beside it, never a colour alone.
    function paintSetup(entries) {
        if (!state || !state.setup) return;
        SETUP_OFFERS.forEach(function (offer) {
            const view = state.setup.get(offer.id);
            if (!view) return;
            dom.clear(view.mark);
            if (entries === null) {
                view.status.textContent = NOT_REPORTED;
                return;
            }
            let found = null;
            entries.forEach(function (entry) {
                if (entry && entry.id === offer.id) found = entry;
            });
            if (!found) {
                view.status.textContent = NOT_INSTALLED;
                return;
            }
            if (found.ok === true) {
                const check = ce.icons.create('check');
                check.classList.add('health__check');
                view.mark.appendChild(check);
            } else {
                view.mark.appendChild(dom.el('span', { class: 'dot dot--amber' }));
            }
            view.status.textContent = typeof found.label === 'string' && found.label !== '' ? found.label : NOT_REPORTED;
        });
        if (state.setupStatus) {
            state.setupStatus.textContent = entries === null ? SETUP_UNREADABLE : '';
            state.setupStatus.hidden = entries !== null;
        }
    }

    // The marker ----------------------------------------------------------------------------------------------

    // What a person is told when the marker did not reach the settings: the sentence names the thing that failed and
    // what happens next, and it carries the runtime's own words when they exist.
    function failureText(result) {
        const said = [];
        if (result && Array.isArray(result.diagnostics)) {
            result.diagnostics.forEach(function (item) {
                if (item && typeof item.message === 'string' && item.message !== '') said.push(item.message);
            });
        }
        if (said.length !== 0) return 'Could not save setup completion. ' + said.join(' ');
        if (result && result.conflict) {
            return 'Could not save setup completion because settings changed while this page was open. ' +
                'Setup will appear again next time.';
        }
        if (result && result.busy) {
            return 'Capture Engine was busy saving another change, so setup completion was not saved. ' +
                'Setup will appear again next time.';
        }
        if (result && typeof result.message === 'string' && result.message !== '') return result.message;
        return 'Could not save setup completion. Setup will appear again next time.';
    }

    // The marker goes back out of the draft through the store's own two paths: the text the file already holds, spelled
    // back through `set`, which drops an edit equal to the stored value; or - for a file that never wrote the key, which
    // is every first run - `reset`, which deletes the draft entry and adds no removal because there is nothing to
    // remove. An empty string would be a value, not an absence.
    //
    // Why it has to leave: a draft that kept it would put an INI address in the apply bar's review (the layout places no
    // row for the key, so the popover falls through to the key itself), and `anyDirty` would stay true, so `boot.js`
    // would stop reloading a settings page when another tab saved until the person discarded.
    function withdrawMarker() {
        const stored = typeof ce.store.globalStored === 'function' ? ce.store.globalStored(MARKER_KEY) : null;
        if (stored === null) ce.store.reset(MARKER_KEY);
        else ce.store.set(MARKER_KEY, stored);
    }

    // The one write: the editor's own draft for the global settings, then the editor's own apply. No route is added,
    // and the marker travels exactly as a row's edit does. A refusal writes nothing and leaves the draft where it was, so
    // the one entry this function added is taken back before the dialog closes - and the person's own edits to other
    // rows, which the same apply carried, stay in the draft for the next press.
    async function saveMarker() {
        const previous = ce.store.scope();
        const moved = previous !== 'global' && typeof ce.store.setScope === 'function';
        if (moved) ce.store.setScope('global');
        ce.store.set(MARKER_KEY, 'true');
        const result = await ce.store.apply({ scope: 'global' });
        if (!result || result.ok !== true) withdrawMarker();
        if (moved && ce.store.scope() === 'global') ce.store.setScope(previous);
        return result || { ok: false };
    }

    function complete() {
        if (!state || state.saving) return;
        state.saving = true;
        state.skip.disabled = true;
        state.back.disabled = true;
        state.next.disabled = true;
        state.done.disabled = true;
        saveMarker().then(function (result) {
            destroy();
            if (!result.ok) toast(failureText(result), 'error');
        }, function () {
            // The store could not even run the apply, so nothing was sent: the marker comes back out here too.
            withdrawMarker();
            destroy();
            toast('Could not save setup completion. Setup will appear again next time.', 'error');
        });
    }

    // Build and teardown -------------------------------------------------------------------------------------

    function createDialog() {
        const counter = dom.el('p', { class: 'wizard__step' });
        const skip = dom.el('button', {
            class: 'button button--quiet wizard__skip',
            attrs: { type: 'button', title: 'Close this and stop asking' },
            text: 'Skip setup'
        });
        const back = dom.el('button', { class: 'button', attrs: { type: 'button' }, text: 'Back' });
        const next = dom.el('button', { class: 'button button--primary', attrs: { type: 'button' }, text: 'Next' });
        const done = dom.el('button', { class: 'button button--primary', attrs: { type: 'button' }, text: 'Done' });

        back.addEventListener('click', function () {
            if (state) showStep(state.step - 1, true);
        });
        next.addEventListener('click', function () {
            if (state) showStep(state.step + 1, true);
        });
        done.addEventListener('click', complete);
        skip.addEventListener('click', complete);

        // The rail names every step and lets a person go straight to one: nothing in a step depends on another, so
        // there is no order to enforce beyond the one Next suggests.
        const progress = STEPS.map(function (step, position) {
            const bubble = dom.el('span', { class: 'wizard__bubble', attrs: { 'aria-hidden': 'true' } });
            const button = dom.el('button', {
                class: 'wizard__progress-step',
                attrs: { type: 'button', 'data-step': step.id }
            }, [bubble, dom.el('span', { class: 'wizard__progress-label', text: step.label })]);
            button.addEventListener('click', function () {
                if (state) showStep(position, true);
            });
            return { button: button, bubble: bubble };
        });
        const rail = dom.el('aside', { class: 'wizard__rail' }, [
            dom.el('div', { class: 'wizard__brand' }, [
                dom.el('span', { class: 'brand__mark', attrs: { 'aria-hidden': 'true' } }, [
                    dom.el('span', { class: 'brand__lens' })
                ]),
                dom.el('span', { class: 'wizard__brand-words' }, [
                    dom.el('span', { class: 'wizard__brand-name', text: 'Capture Engine' }),
                    dom.el('span', { class: 'wizard__brand-sub', text: 'First-time setup' })
                ])
            ]),
            dom.el('ol', { class: 'wizard__progress', attrs: { 'aria-label': 'Setup steps' } },
                progress.map(function (item) {
                    return dom.el('li', {}, [item.button]);
                })),
            dom.el('p', { class: 'wizard__rail-note', text: 'Everything here can be changed later in Capture Engine.' })
        ]);
        const node = dom.el('dialog', { class: 'wizard', attrs: { 'aria-label': 'Set up Capture Engine' } }, [
            rail,
            dom.el('div', { class: 'wizard__main' }, [
                dom.el('header', { class: 'wizard__head' }, [counter]),
                dom.el('div', { class: 'wizard__steps' }),
                dom.el('footer', { class: 'wizard__foot' }, [
                    dom.el('div', { class: 'wizard__foot-start' }, [skip]),
                    dom.el('div', { class: 'wizard__actions' }, [back, next, done])
                ])
            ])
        ]);
        state = {
            counter: counter,
            progress: progress,
            bodies: [],
            step: 0,
            setup: null,
            setupStatus: null,
            skip: skip,
            back: back,
            next: next,
            done: done,
            saving: false
        };
        return node;
    }

    function open() {
        if (dialog || !ce.store) return;
        if (!ce.rowBinding || typeof ce.rowBinding.mount !== 'function') return;
        binding = ce.rowBinding.mount([
            rowSpec(OUTPUT_KEY, 'path', 'Recordings folder',
                'Leave this empty to use the captures folder next to Capture Engine.'),
            rowSpec(ENCODER_KEY, 'select', 'Encoder',
                'A named encoder is used exactly as chosen and never switched behind your back.',
                { value_labels: encoderWords() })
        ]);
        const node = createDialog();
        dialog = node;
        const host = node.querySelector('.wizard__steps');
        STEPS.forEach(function (step) {
            const body = dom.el('div', {
                class: 'wizard__body',
                attrs: { tabindex: '-1', 'data-step': step.id }
            }, step.build());
            state.bodies.push(body);
            host.appendChild(body);
        });
        document.body.appendChild(node);
        // Escape is a dismissal like Skip: the marker is written and the wizard does not come back. `destroy` removes
        // its own listener before it closes the element.
        node.addEventListener('cancel', function (event) {
            event.preventDefault();
            complete();
        });
        node.addEventListener('close', destroy);
        showStep(0, false);
        loadSetup();
        if (typeof node.showModal === 'function') node.showModal();
        else node.setAttribute('open', '');
        state.next.focus();
    }

    function destroy() {
        const node = dialog;
        if (!node) return;
        dialog = null;
        state = null;
        node.removeEventListener('close', destroy);
        if (binding) {
            binding.destroy();
            binding = null;
        }
        if (node.open === true && typeof node.close === 'function') node.close();
        node.remove();
    }

    // Public surface ------------------------------------------------------------------------------------------

    // True while the settings say the setup has not been completed: the marker is absent, or it holds a spelling that
    // is not one of the true ones. Read through the store, because that is the page's one view of the settings.
    //
    // Both facts the store offers are asked, because a marker nobody could read is not an absent one. `ready` is true
    // even when the reads failed (store.js sets it after the attempt), and the marker then answers "" - no schema and no
    // snapshot - or a schema default nobody read. So a person who reloads a page whose session has closed would meet
    // "Set up CaptureEngine" over the closed-page state, where Done can only fail. The store's own load failure is that
    // second fact: with it, no dialog opens, the page keeps showing the store's sentence where the settings belong, and
    // the next start that reads the settings asks.
    function shouldShow() {
        if (!ce.store || typeof ce.store.value !== 'function') return false;
        if (typeof ce.store.ready === 'function' && !ce.store.ready()) return false;
        if (typeof ce.store.loadMessage === 'function' && ce.store.loadMessage() !== '') return false;
        return !isTrue(ce.store.value(MARKER_KEY));
    }

    function openIfNeeded() {
        if (!shouldShow()) return false;
        open();
        return dialog !== null;
    }

    ce.wizard = {
        shouldShow: shouldShow,
        open: open,
        openIfNeeded: openIfNeeded,
        close: destroy
    };
}(window.ce = window.ce || {}));
