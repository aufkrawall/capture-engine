// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Home page.
//
// Payload shapes come from the routes: GET api/v1/status carries `state`, `recording`, `output`, `finalizing`,
// `target` and `health`, and the named `status` event repeats the same object, so one renderer serves the first
// paint and every later update. Nothing here invents a field: a value the payload does not carry renders as an
// em dash, and an absent `target` renders the muted "No game hooked" state.
//
// Every string that reaches the DOM goes through textContent (see js/dom.js), so a process name or a server
// message can never become markup. Units are always shown: "kb/s", "Mb/s", "fps", "B" through "TB", "mm:ss".

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const fmt = ce.format;

    const RUNTIME_LABELS = Object.freeze({
        starting: 'Starting',
        ready: 'Ready',
        stopping: 'Stopping',
        stopped: 'Stopped',
        failed: 'Failed'
    });

    const RECORDING_LABELS = Object.freeze({
        idle: 'Idle',
        starting: 'Starting',
        live: 'Live',
        stopping: 'Stopping'
    });

    const MODE_LABELS = Object.freeze({
        none: 'No recording',
        video: 'Video',
        replay_buffer: 'Replay buffer',
        audio: 'Audio only'
    });

    const GRAPHICS_LABELS = Object.freeze({
        d3d8: 'Direct3D 8',
        d3d9: 'Direct3D 9',
        d3d10: 'Direct3D 10',
        d3d11: 'Direct3D 11',
        d3d12: 'Direct3D 12',
        vulkan: 'Vulkan',
        opengl: 'OpenGL',
        ddraw: 'DirectDraw',
        none: 'None',
        unknown: 'Unknown'
    });

    const FRAME_GENERATION_LABELS = Object.freeze({
        none: 'Off',
        dlss: 'DLSS frame generation',
        fsr: 'FSR frame generation',
        xefg: 'Xe frame generation',
        smooth_motion: 'Smooth motion'
    });

    const TARGET_FIELDS = [
        ['process', 'Process'],
        ['profile', 'Profile'],
        ['graphics', 'Graphics API'],
        ['frameGeneration', 'Frame generation'],
        ['factor', 'Frame multiplier'],
        ['fps', 'Frame rate'],
        ['overlay', 'Overlay'],
        ['benchmark', 'Benchmark']
    ];

    const RECENT_LIMIT = 6;
    const KIND_LABELS = Object.freeze({
        recordings: 'Recording',
        replays: 'Replay',
        screenshots: 'Screenshot'
    });

    // Helpers -----------------------------------------------------------------------------------------------

    function captureTitle(name) {
        if (typeof name !== 'string' || name === '') return fmt.DASH;
        const cut = name.search(/_[0-9]{8}T[0-9]{9}Z_p[0-9]+_s[0-9]+/);
        return cut <= 0 ? name : name.slice(0, cut);
    }

    function recentThumbUrl(item) {
        const path = item && typeof item.path === 'string' ? item.path : '';
        const version = item && typeof item.capturedMs === 'number' && Number.isFinite(item.capturedMs)
            ? item.capturedMs : null;
        return 'api/v1/library/thumbnail?path=' + encodeURIComponent(path) + '&width=320&height=180&mtime=' +
            (version === null ? 0 : version) + (version === null ? '' : '&v=' + version);
    }

    // "Today 14:02", "Yesterday 21:40", or the date for anything older: the moment a capture was taken, local time.
    function when(ms) {
        if (!Number.isFinite(ms) || ms <= 0) return fmt.DASH;
        const date = new Date(ms);
        const time = date.toLocaleTimeString([], { hour: '2-digit', minute: '2-digit' });
        const today = new Date();
        today.setHours(0, 0, 0, 0);
        const day = new Date(ms);
        day.setHours(0, 0, 0, 0);
        const days = Math.round((today.getTime() - day.getTime()) / 86400000);
        if (days === 0) return 'Today ' + time;
        if (days === 1) return 'Yesterday ' + time;
        return date.toLocaleDateString([], { day: 'numeric', month: 'short' }) + ' ' + time;
    }

    function pick(map, value) {
        if (typeof value !== 'string') return fmt.DASH;
        return Object.prototype.hasOwnProperty.call(map, value) ? map[value] : fmt.DASH;
    }

    function flag(value) {
        if (value === true) return 'On';
        if (value === false) return 'Off';
        return fmt.DASH;
    }

    function stat(label) {
        const value = dom.el('span', { class: 'stat__value', text: fmt.DASH });
        const root = dom.el('div', { class: 'stat' }, [
            dom.el('span', { class: 'stat__label', text: label }),
            value
        ]);
        return {
            root: root,
            set: function (next) {
                dom.set(value, next);
            }
        };
    }

    function row(label) {
        const value = dom.el('dd', { class: 'rows__value', text: fmt.DASH });
        const root = dom.el('div', { class: 'rows__row' }, [
            dom.el('dt', { class: 'rows__label', text: label }),
            value
        ]);
        return {
            root: root,
            set: function (next) {
                dom.set(value, next);
            }
        };
    }

    function notify(message, kind) {
        if (ce.shell && typeof ce.shell.toast === 'function') ce.shell.toast(message, kind || 'info');
    }

    function report(message) {
        if (ce.shell && typeof ce.shell.banner === 'function') ce.shell.banner(message);
    }

    // Hero: what Capture Engine is doing in one headline, the big Start/Stop button with the in-game key beside it, and
    // the summary of what a recording will be (js/home_summary.js). The readouts of the running session are a card of
    // their own below it; a value nobody measured stays an em dash there.

    const START_STOP_KEY = 'Hotkeys.start_stop';

    function buildHero() {
        const state = stat('State');
        const recording = stat('Recording');
        const mode = stat('Mode');
        const elapsed = stat('Elapsed');
        const size = stat('File size');
        const bitrate = stat('Bitrate');
        const free = stat('Output free space');
        const timeLeft = stat('Time left');
        // Short enough for one line in a stat column: a two-line label pushed its value below the others.
        const frames = stat('Dropped / repeated');

        const eyebrowDot = dom.el('span', { class: 'dot dot--amber', attrs: { 'aria-hidden': 'true' } });
        const eyebrowText = dom.el('span', { text: 'Connecting' });
        const title = dom.el('h2', { class: 'hero__title', text: 'Connecting to Capture Engine' });
        const lead = dom.el('p', { class: 'hero__lead' });

        // The button's text is the whole of its words (the icon is decorative and carries none), so "Start recording"
        // is what a screen reader and a test read; the key it shares a line with is a sibling, not part of it.
        const startStopIcon = dom.el('span', { class: 'hero__button-icon' }, [ce.icons.create('record')]);
        const startStopText = dom.el('span', { text: 'Start recording' });
        const startStop = dom.el('button', {
            class: 'button button--record button--large',
            attrs: { type: 'button' }
        }, [startStopIcon, startStopText]);
        const saveReplay = dom.el('button', {
            class: 'button button--large',
            attrs: { type: 'button' },
            hidden: true
        }, [ce.icons.create('replay'), dom.el('span', { text: 'Save replay' })]);
        const keyHint = dom.el('span', { class: 'hero__key' });

        const fill = dom.el('div', { class: 'meter__fill' });
        const meterValue = dom.el('span', { class: 'meter__value', text: fmt.DASH });
        const meter = dom.el('div', {
            class: 'meter meter--replay',
            attrs: {
                role: 'progressbar',
                'aria-label': 'Replay buffer fill',
                'aria-valuemin': '0',
                'aria-valuemax': '100',
                'aria-valuenow': '0'
            }
        }, [fill]);

        // Only while the replay buffer runs: a fill level of a buffer that does not exist is noise.
        const meterRow = dom.el('div', { class: 'meter-row', hidden: true }, [
            dom.el('span', { class: 'stat__label', text: 'Replay buffer' }),
            meter,
            meterValue
        ]);

        const hint = dom.el('p', { class: 'card__hint', hidden: true });
        const summary = ce.homeSummary.build();
        const hero = dom.el('article', { class: 'card hero' }, [
            dom.el('div', { class: 'hero__main' }, [
                dom.el('span', { class: 'hero__eyebrow' }, [eyebrowDot, eyebrowText]),
                title,
                lead,
                dom.el('div', { class: 'hero__actions' }, [startStop, saveReplay, keyHint]),
                hint
            ]),
            dom.el('div', { class: 'hero__side' }, [summary.root])
        ]);
        const session = dom.el('article', { class: 'card' }, [
            dom.el('header', { class: 'card__head' }, [dom.el('h2', { class: 'card__title', text: 'This session' })]),
            dom.el('div', { class: 'card__body' }, [
                dom.el('div', { class: 'stats' }, [
                    state.root, recording.root, mode.root, elapsed.root, size.root, bitrate.root, free.root,
                    timeLeft.root, frames.root
                ]),
                meterRow
            ])
        ]);

        return {
            root: hero,
            session: session,
            summary: summary,
            eyebrowDot: eyebrowDot,
            eyebrowText: eyebrowText,
            title: title,
            lead: lead,
            keyHint: keyHint,
            state: state,
            recording: recording,
            mode: mode,
            elapsed: elapsed,
            size: size,
            bitrate: bitrate,
            free: free,
            timeLeft: timeLeft,
            frames: frames,
            startStop: startStop,
            startStopIcon: startStopIcon,
            startStopText: startStopText,
            saveReplay: saveReplay,
            fill: fill,
            meter: meter,
            meterRow: meterRow,
            meterValue: meterValue,
            hint: hint
        };
    }

    function hotkeyText(key) {
        return ce.chrome && typeof ce.chrome.hotkeyText === 'function' ? ce.chrome.hotkeyText(key) : '';
    }

    // The headline: one sentence for each state the runtime reports, and what to do next in it.
    function headline(status, closed) {
        const key = hotkeyText(START_STOP_KEY);
        // A closed session's last status is history: saying "Ready" over it would offer a button that cannot work.
        if (closed) {
            return {
                tone: 'dot--red',
                eyebrow: 'Closed',
                title: 'This page was closed',
                lead: 'Click the Capture Engine tray icon to open it again.'
            };
        }
        const press = key !== '' ? 'Press ' + key + ' in the game' : 'Use the recording hotkey in the game';
        if (!status) return { tone: 'dot--amber', eyebrow: 'Connecting', title: 'Connecting to Capture Engine', lead: '' };
        const recording = status.recording || {};
        const finalizing = Number.isFinite(status.finalizing) ? status.finalizing : 0;
        const target = status.target && typeof status.target.process === 'string' ? status.target.process : '';
        if (status.state === 'failed') {
            return {
                tone: 'dot--red',
                eyebrow: 'Stopped',
                title: 'Capture Engine stopped working',
                lead: 'Restart it from the tray icon. Settings > Backup and logs has the log that says why.'
            };
        }
        if (status.state === 'starting') {
            return { tone: 'dot--amber', eyebrow: 'Starting', title: 'Capture Engine is starting', lead: '' };
        }
        if (status.state === 'stopping' || status.state === 'stopped') {
            return { tone: 'dot--amber', eyebrow: 'Stopping', title: 'Capture Engine is stopping', lead: '' };
        }
        if (recording.state === 'live' || recording.state === 'starting') {
            const clock = fmt.duration(recording.elapsedMs);
            if (recording.mode === 'replay_buffer') {
                const save = hotkeyText('Hotkeys.save_replay');
                return {
                    tone: 'dot--live',
                    eyebrow: 'Replay buffer',
                    title: 'Replay buffer running',
                    lead: save !== '' ? 'Press ' + save + ' in the game to save what just happened.'
                        : 'Save replay keeps what just happened.'
                };
            }
            return {
                tone: 'dot--live',
                eyebrow: clock === fmt.DASH ? 'Recording' : 'Recording ' + clock,
                title: recording.mode === 'audio' ? 'Recording audio' : 'Recording',
                lead: press + ' or click Stop recording to finish the file.'
            };
        }
        if (finalizing > 0) {
            return { tone: 'dot--amber', eyebrow: 'Saving', title: 'Finishing the file', lead: '' };
        }
        if (target !== '') {
            return {
                tone: 'dot--green',
                eyebrow: 'Ready',
                title: target + ' is hooked',
                lead: press + ' to record, or start here.'
            };
        }
        return {
            tone: 'dot--green',
            eyebrow: 'Ready',
            title: 'Ready to record',
            lead: 'Start a game: Capture Engine hooks it by itself and shows its overlay. ' + press + ' to record.'
        };
    }

    function renderHero(hero, status, busy, closed) {
        const recording = status && status.recording ? status.recording : {};
        const output = status && status.output ? status.output : {};
        const finalizing = status && Number.isFinite(status.finalizing) ? status.finalizing : 0;
        const running = recording.state === 'live' || recording.state === 'starting';
        const fill = fmt.ratio(recording.replayFillPermille);

        const words = headline(status, closed);
        hero.eyebrowDot.className = 'dot ' + words.tone;
        hero.eyebrowText.textContent = words.eyebrow;
        hero.title.textContent = words.title;
        hero.lead.textContent = words.lead;
        dom.show(hero.lead, words.lead !== '');

        hero.state.set(pick(RUNTIME_LABELS, status ? status.state : null));
        hero.recording.set(pick(RECORDING_LABELS, recording.state));
        hero.mode.set(pick(MODE_LABELS, recording.mode));
        // A reading the runtime did not measure arrives as null, and these formatters answer null with an em dash:
        // formatting a zero nobody measured would show a recording that is not running.
        hero.elapsed.set(fmt.duration(recording.elapsedMs));
        hero.size.set(fmt.bytes(recording.bytes));
        hero.bitrate.set(fmt.bitrate(recording.bitrateKbps));
        hero.frames.set(fmt.framePair(recording.droppedFrames, recording.repeatedFrames));
        hero.free.set(fmt.bytes(output.freeBytes));
        hero.timeLeft.set(ce.homeSummary.timeLeft(output.freeBytes, recording.bitrateKbps));

        dom.show(hero.meterRow, recording.mode === 'replay_buffer');
        hero.fill.style.setProperty('--fill', (fill * 100).toFixed(1) + '%');
        hero.meter.setAttribute('aria-valuenow', String(Math.round(fill * 100)));
        dom.set(hero.meterValue, fmt.percent(recording.replayFillPermille));

        hero.startStopText.textContent = running ? 'Stop recording' : 'Start recording';
        dom.clear(hero.startStopIcon);
        hero.startStopIcon.appendChild(ce.icons.create(running ? 'stop' : 'record'));
        hero.startStop.disabled = busy || closed || !status || finalizing > 0;
        dom.show(hero.saveReplay, recording.mode === 'replay_buffer');
        hero.saveReplay.disabled = busy || closed || finalizing > 0;
        dom.show(hero.hint, finalizing > 0);
        hero.hint.textContent = finalizing > 0 ? 'Finishing the file' : '';

        dom.clear(hero.keyHint);
        const keys = !running && ce.chrome ? ce.chrome.hotkeyKeys(START_STOP_KEY) : null;
        if (keys) dom.append(hero.keyHint, [dom.el('span', { text: 'or press' }), keys, dom.el('span', { text: 'in a game' })]);
        ce.homeSummary.render(hero.summary, status);
    }

    // Hooked game card: every field of the status payload's `target`, or the muted empty state.

    function buildTarget() {
        const rows = {};
        TARGET_FIELDS.forEach(function (entry) {
            rows[entry[0]] = row(entry[1]);
        });
        const list = dom.el('dl', { class: 'rows', hidden: true }, TARGET_FIELDS.map(function (entry) {
            return rows[entry[0]].root;
        }));
        const empty = dom.el('p', { class: 'empty', text: 'No game hooked' });

        const injectedBadge = dom.el('span', { class: 'badge badge--info', hidden: true }, [
            ce.icons.create('shield'),
            dom.el('span', { text: 'Injected' })
        ]);
        const safeBadge = dom.el('span', { class: 'badge badge--safe', hidden: true }, [
            ce.icons.create('check'),
            dom.el('span', { text: 'Safe' })
        ]);

        const head = dom.el('header', { class: 'card__head' }, [
            dom.el('h2', { class: 'card__title', text: 'Hooked game' }),
            dom.el('div', { class: 'card__actions' }, [injectedBadge, safeBadge])
        ]);
        const body = dom.el('div', { class: 'card__body' }, [empty, list]);

        return {
            root: dom.el('article', { class: 'card' }, [head, body]),
            rows: rows,
            list: list,
            empty: empty,
            injectedBadge: injectedBadge,
            safeBadge: safeBadge
        };
    }

    function renderTarget(card, status) {
        const target = status && status.target ? status.target : null;
        const present = target !== null;
        dom.show(card.empty, !present);
        dom.show(card.list, present);
        dom.show(card.injectedBadge, present && target.injected === true);
        dom.show(card.safeBadge, present && target.injected !== true);

        if (!present) {
            TARGET_FIELDS.forEach(function (entry) {
                card.rows[entry[0]].set(fmt.DASH);
            });
            return;
        }
        card.rows.process.set(fmt.text(target.process));
        card.rows.profile.set(fmt.text(target.profile));
        card.rows.graphics.set(pick(GRAPHICS_LABELS, target.graphicsApi));
        card.rows.frameGeneration.set(pick(FRAME_GENERATION_LABELS, target.frameGeneration));
        card.rows.factor.set(multiplier(target.frameGenerationFactor));
        card.rows.fps.set(fmt.fps(target.fps));
        card.rows.overlay.set(flag(target.overlayVisible));
        card.rows.benchmark.set(flag(target.benchmarkActive));
    }

    function multiplier(value) {
        if (!Number.isFinite(value) || value <= 0) return fmt.DASH;
        return String(Math.round(value * 10) / 10) + 'x';
    }

    // Quick launch: one input and one button, disabled while the input is empty.

    function buildLaunch() {
        const input = dom.el('input', {
            class: 'input',
            attrs: {
                type: 'text',
                id: 'launch-command',
                placeholder: 'Path or command line',
                autocomplete: 'off',
                spellcheck: 'false'
            }
        });
        const button = dom.el('button', {
            class: 'button button--primary',
            attrs: { type: 'submit' },
            text: 'Launch'
        });
        button.disabled = true;
        const hint = dom.el('p', { class: 'field__hint' });
        const form = dom.el('form', { class: 'field' }, [
            dom.el('label', { class: 'field__label', attrs: { for: 'launch-command' }, text: 'Game or launcher' }),
            dom.el('div', { class: 'field__row' }, [input, button]),
            hint
        ]);
        const head = dom.el('header', { class: 'card__head' }, [
            dom.el('h2', { class: 'card__title', text: 'Quick launch' })
        ]);
        return {
            root: dom.el('article', { class: 'card' }, [head, dom.el('div', { class: 'card__body' }, [form])]),
            form: form,
            input: input,
            button: button,
            hint: hint
        };
    }

    // Recent captures: up to four newest files from the library, each jumping to the Library page.

    function buildRecent() {
        const openLibrary = dom.el('button', {
            class: 'button button--quiet',
            attrs: { type: 'button' },
            text: 'Open Library',
            on: {
                click: function () {
                    window.location.hash = '#library';
                }
            }
        });
        const grid = dom.el('div', { class: 'recent__grid', hidden: true });
        const empty = dom.el('p', { class: 'empty', text: 'No captures yet' });
        const head = dom.el('header', { class: 'card__head' }, [
            dom.el('h2', { class: 'card__title', text: 'Recent captures' }),
            dom.el('div', { class: 'card__actions' }, [openLibrary])
        ]);
        return {
            root: dom.el('article', { class: 'card' }, [head, dom.el('div', { class: 'card__body' }, [empty, grid])]),
            grid: grid,
            empty: empty
        };
    }

    function renderRecent(card, items) {
        const list = Array.isArray(items) ? items.slice(0, RECENT_LIMIT) : [];
        dom.clear(card.grid);
        dom.show(card.empty, list.length === 0);
        dom.show(card.grid, list.length > 0);
        list.forEach(function (item) {
            if (!item || typeof item !== 'object') return;
            const kind = typeof item.kind === 'string' && Object.prototype.hasOwnProperty.call(KIND_LABELS, item.kind)
                ? KIND_LABELS[item.kind] : 'File';
            const thumb = dom.el('span', { class: 'recent__thumb' }, [
                ce.icons.create(item.kind === 'screenshots' ? 'library' : 'recording')
            ]);
            if (typeof item.path === 'string' && item.path !== '') {
                const img = dom.el('img', {
                    class: 'recent__image',
                    attrs: { alt: '', src: recentThumbUrl(item), loading: 'lazy', decoding: 'async' }
                });
                img.addEventListener('error', function () {
                    img.remove();
                });
                thumb.appendChild(img);
            }
            thumb.appendChild(dom.el('span', { class: 'recent__kind', text: kind }));
            const facts = [when(item.capturedMs), fmt.bytes(item.size)].filter(function (part) {
                return part !== fmt.DASH;
            }).join(' · ');
            card.grid.appendChild(dom.el('button', {
                class: 'recent__tile',
                attrs: { type: 'button', title: typeof item.name === 'string' ? item.name : '' },
                on: {
                    click: function () {
                        window.location.hash = '#library';
                    }
                }
            }, [
                thumb,
                dom.el('span', { class: 'recent__name', text: captureTitle(item.name) }),
                dom.el('span', { class: 'recent__meta', text: facts || kind })
            ]));
        });
    }

    // Setup health: one row per payload entry, a green check or an amber dot.

    function buildHealth() {
        const list = dom.el('ul', { class: 'health' });
        const empty = dom.el('p', { class: 'empty', text: 'No checks reported' });
        const summary = dom.el('span', { class: 'health__summary', hidden: true });
        const head = dom.el('header', { class: 'card__head' }, [
            dom.el('h2', { class: 'card__title', text: 'Setup health' }),
            summary
        ]);
        return {
            root: dom.el('article', { class: 'card' }, [head, dom.el('div', { class: 'card__body' }, [empty, list])]),
            list: list,
            empty: empty,
            summary: summary
        };
    }

    function renderHealth(card, status) {
        const entries = status && Array.isArray(status.health) ? status.health : [];
        dom.clear(card.list);
        dom.show(card.empty, entries.length === 0);
        dom.show(card.list, entries.length > 0);
        const failing = entries.filter(function (entry) {
            return !(entry && entry.ok === true);
        }).length;
        dom.show(card.summary, entries.length > 0);
        card.summary.className = failing > 0 ? 'health__summary health__summary--warn' : 'health__summary';
        card.summary.textContent = failing > 0
            ? failing + (failing === 1 ? ' check needs' : ' checks need') + ' attention'
            : 'All good';
        entries.forEach(function (entry) {
            const ok = entry && entry.ok === true;
            let mark;
            if (ok) {
                mark = ce.icons.create('check');
                mark.classList.add('health__check');
            } else {
                mark = dom.el('span', { class: 'dot dot--amber' });
            }
            const label = entry && typeof entry.label === 'string' && entry.label !== '' ? entry.label : fmt.DASH;
            card.list.appendChild(dom.el('li', { class: 'health__item' }, [
                mark,
                dom.el('span', { class: 'health__label', text: label })
            ]));
        });
    }

    // Mount -------------------------------------------------------------------------------------------------

    function mount(host) {
        const hero = buildHero();
        const target = buildTarget();
        const launch = buildLaunch();
        const recent = buildRecent();
        const health = buildHealth();

        const page = dom.el('div', { class: 'page' }, [
            hero.root,
            hero.session,
            dom.el('div', { class: 'page__pair' }, [
                target.root,
                dom.el('div', { class: 'page__column' }, [health.root, launch.root])
            ]),
            recent.root
        ]);
        dom.append(host, [page]);

        let status = null;
        let busy = false;
        // The session ended (CaptureEngine exited or restarted): the page keeps its last readings but offers no action.
        let closed = ce.api.connection() === 'closed';
        let launching = false;
        let destroyed = false;

        function refresh() {
            renderHero(hero, status, busy, closed);
            renderTarget(target, status);
            renderHealth(health, status);
        }

        function loadRecent() {
            if (!ce.api || typeof ce.api.send !== 'function') return;
            ce.api.send('GET', 'api/v1/library').then(function (result) {
                if (destroyed || !result.ok) return;
                const items = result.data && Array.isArray(result.data.items) ? result.data.items : [];
                renderRecent(recent, items);
            });
        }

        function load() {
            ce.api.status().then(function (result) {
                if (destroyed) return;
                if (result.ok) {
                    status = result.data || null;
                    refresh();
                    return;
                }
                if (result.status >= 400) report(result.message);
            });
        }

        function runCommand(name, body) {
            busy = true;
            refresh();
            ce.api.command(name, body).then(function (result) {
                busy = false;
                if (!result.ok) notify(result.message, 'error');
                refresh();
            });
        }

        hero.startStop.addEventListener('click', function () {
            const recording = status && status.recording ? status.recording : {};
            const running = recording.state === 'live' || recording.state === 'starting';
            runCommand(running ? 'recording/stop' : 'recording/start', running ? {} : { mode: 'video' });
        });

        hero.saveReplay.addEventListener('click', function () {
            runCommand('replay/save', {});
        });

        launch.input.addEventListener('input', function () {
            launch.button.disabled = launching || launch.input.value.trim() === '';
        });

        launch.form.addEventListener('submit', function (event) {
            event.preventDefault();
            const commandLine = launch.input.value.trim();
            if (commandLine === '' || launching) return;
            launching = true;
            launch.button.disabled = true;
            launch.hint.textContent = '';
            launch.hint.removeAttribute('data-tone');
            ce.api.command('target/launch', { command: commandLine }).then(function (result) {
                launching = false;
                if (result.ok) {
                    launch.input.value = '';
                    launch.button.disabled = true;
                    return;
                }
                launch.hint.setAttribute('data-tone', 'error');
                dom.set(launch.hint, result.message);
                launch.button.disabled = launch.input.value.trim() === '';
            });
        });

        const offStatus = ce.api.on('status', function (payload) {
            status = payload || null;
            refresh();
        });

        // A recording event is the timer's own news: the 4 Hz sample would otherwise start or stop the clock up to a
        // quarter second late. Re-reading the snapshot keeps every readout on one document instead of a half state.
        const offRecording = ce.api.on('recording', function () {
            load();
            loadRecent();
        });

        const offReplay = ce.api.on('replay', function () {
            loadRecent();
        });

        const offScreenshot = ce.api.on('screenshot', function () {
            loadRecent();
        });

        // The event stream reconnects on its own; a fresh snapshot closes whatever it missed while it was down.
        const offConnection = ce.api.on('connection', function (state) {
            closed = state === 'closed';
            refresh();
            if (state === 'live') {
                load();
                loadRecent();
            }
        });

        refresh();
        load();
        loadRecent();

        return {
            destroy: function () {
                destroyed = true;
                offStatus();
                offRecording();
                offReplay();
                offScreenshot();
                offConnection();
                dom.clear(page);
            }
        };
    }

    ce.home = {
        mount: mount
    };
}(window.ce = window.ce || {}));
