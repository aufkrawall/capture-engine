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
// message can never become markup. Units are always shown: "kbps", "Mbps", "fps", "B" through "TB", "mm:ss".

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const fmt = ce.format;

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
        dlss: 'DLSS Frame Generation',
        fsr: 'FSR Frame Generation',
        xefg: 'XeSS Frame Generation',
        smooth_motion: 'Smooth Motion'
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

    // A hooked game that has not been seen drawing for this long gets a hint. Longer than most games take from their
    // start to the first picture.
    const SILENT_GAME_MS = 20000;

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
        return date.toLocaleDateString('en', { day: 'numeric', month: 'short' }) + ' ' + time;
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
        const name = dom.el('span', { class: 'stat__label', text: label });
        const value = dom.el('span', { class: 'stat__value', text: fmt.DASH });
        const root = dom.el('div', { class: 'stat' }, [name, value]);
        return {
            root: root,
            label: function (next) {
                dom.set(name, next);
            },
            // Shows the value, or takes the whole figure away while nobody measured it.
            measured: function (next) {
                dom.set(value, next);
                dom.show(root, next !== fmt.DASH);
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

    // Hero: what Capture Engine is doing in one headline, the big Start/Stop button with the other actions and the in-game
    // key beside it, and the summary of what a recording will be (js/home_summary.js). While something records, a strip
    // at its foot carries the running figures; a figure nobody measured takes no place there.

    const START_STOP_KEY = 'Hotkeys.start_stop';

    function buildHero(run) {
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
        // Only once streaming is set up, and only while nothing runs: then the big button is the one that stops it.
        const stream = dom.el('button', {
            class: 'button button--large',
            attrs: { type: 'button', 'data-action': 'start-stream' },
            hidden: true
        }, [ce.icons.create('stream'), dom.el('span', { text: 'Start streaming' })]);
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
            dom.el('span', { class: 'stat__label', text: 'Buffer filled' }),
            meter,
            meterValue
        ]);
        const elapsed = stat('Elapsed');
        const size = stat('File size');
        const bitrate = stat('Bitrate');
        const frames = stat('Dropped / repeated');
        const warnings = dom.el('div', { class: 'hero__warnings', attrs: { role: 'status' }, hidden: true });
        const live = dom.el('div', { class: 'hero__live', hidden: true }, [
            warnings,
            dom.el('div', { class: 'stats' }, [elapsed.root, size.root, bitrate.root, frames.root]),
            meterRow
        ]);

        const menu = ce.recordMenu.build(run);
        const hint = dom.el('p', { class: 'card__hint', hidden: true });
        const summary = ce.homeSummary.build();
        // Stays until the PC restarts, recording or not.
        const restart = dom.el('div', { class: 'hero__notice', attrs: { role: 'status' }, hidden: true }, [
            dom.el('p', { class: 'hero__warning' }, [
                ce.icons.create('alert'),
                dom.el('span', { text: 'Restart the PC when you can: Windows\' GPU scheduling is stuck, probably since a ' +
                    'game crashed or was ended by force. Until then, recordings can lose frames beside demanding games.' })
            ])
        ]);
        // A crash interrupted a recording: its file is not complete before this goes away.
        const repairText = dom.el('span', {});
        const repair = dom.el('div', { class: 'hero__notice', attrs: { role: 'status', 'data-notice': 'repair' }, hidden: true }, [
            dom.el('p', { class: 'hero__warning' }, [ce.icons.create('alert'), repairText])
        ]);
        const hero = dom.el('article', { class: 'card hero' }, [
            restart,
            repair,
            dom.el('div', { class: 'hero__main' }, [
                dom.el('span', { class: 'hero__eyebrow' }, [eyebrowDot, eyebrowText]),
                title,
                lead,
                dom.el('div', { class: 'hero__actions' }, [
                    dom.el('div', { class: 'record record--large' }, [startStop, menu.toggle, menu.menu]), keyHint,
                    stream, saveReplay
                ]),
                hint
            ]),
            dom.el('div', { class: 'hero__side' }, [summary.root]),
            live
        ]);

        return {
            root: hero,
            summary: summary,
            eyebrowDot: eyebrowDot,
            eyebrowText: eyebrowText,
            title: title,
            lead: lead,
            keyHint: keyHint,
            menu: menu,
            live: live,
            restart: restart,
            repair: repair,
            repairText: repairText,
            warnings: warnings,
            elapsed: elapsed,
            size: size,
            bitrate: bitrate,
            frames: frames,
            startStop: startStop,
            startStopIcon: startStopIcon,
            startStopText: startStopText,
            stream: stream,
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
            if (recording.mode === 'stream') {
                const stop = hotkeyText('Hotkeys.stream');
                return {
                    tone: 'dot--live',
                    eyebrow: clock === fmt.DASH ? 'Streaming' : 'Streaming ' + clock,
                    title: 'Streaming',
                    lead: (stop !== '' ? 'Press ' + stop + ' in the game or click' : 'Click') +
                        ' Stop streaming to end the stream.'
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
            return recording.mode === 'stream'
                ? { tone: 'dot--amber', eyebrow: 'Streaming', title: 'Ending the stream', lead: '' }
                : { tone: 'dot--amber', eyebrow: 'Saving', title: 'Finishing the file', lead: '' };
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
            lead: 'Start a game to begin. ' + press + ' to record, or click Start recording below.'
        };
    }

    const REPAIR_TEXT = {
        waiting: 'A recording was interrupted by a crash. It is repaired when the running recording has ended.',
        running: 'Repairing a recording that was interrupted by a crash. A long one can take many minutes. If you quit ' +
            'Capture Engine, the repair starts again next time.'
    };

    function renderHero(hero, status, busy, closed) {
        const recording = status && status.recording ? status.recording : {};
        const finalizing = status && Number.isFinite(status.finalizing) ? status.finalizing : 0;
        const running = recording.state === 'live' || recording.state === 'starting';
        const fill = fmt.ratio(recording.replayFillPermille);

        const words = headline(status, closed);
        hero.eyebrowDot.className = 'dot ' + words.tone;
        hero.eyebrowText.textContent = words.eyebrow;
        hero.title.textContent = words.title;
        hero.lead.textContent = words.lead;
        dom.show(hero.lead, words.lead !== '');

        const replay = recording.mode === 'replay_buffer';
        const streaming = recording.mode === 'stream';
        dom.show(hero.live, running && !closed);
        // A reading the runtime did not measure arrives as null, which the formatters answer with an em dash; the strip
        // leaves such a figure out, so it shows what is known instead of a row of dashes.
        hero.elapsed.measured(fmt.duration(recording.elapsedMs));
        hero.size.label(replay ? 'Buffer size' : streaming ? 'Sent' : 'File size');
        hero.size.measured(fmt.bytes(recording.bytes));
        hero.bitrate.measured(fmt.bitrate(recording.bitrateKbps));
        hero.frames.measured(recording.mode === 'audio' ? fmt.DASH
            : fmt.framePair(recording.droppedFrames, recording.repeatedFrames));

        dom.show(hero.restart, !closed && Boolean(status && status.gpuSchedulingStuck));
        const repair = closed || !status ? '' : REPAIR_TEXT[status.repair] || '';
        dom.show(hero.repair, repair !== '');
        // Not written again while it stays the same, or a screen reader would repeat it.
        if (repair !== '' && hero.repairText.textContent !== repair) dom.set(hero.repairText, repair);

        const problems = closed ? [] : ce.homeSummary.audioWarnings(recording);
        dom.show(hero.warnings, problems.length !== 0);
        // Four status frames a second: the same words are not written again, or a screen reader would repeat them.
        if (hero.warnings.dataset.shown !== problems.join('|')) {
            hero.warnings.dataset.shown = problems.join('|');
            dom.clear(hero.warnings);
            problems.forEach(function (text) {
                hero.warnings.appendChild(dom.el('p', { class: 'hero__warning' }, [
                    ce.icons.create('alert'), dom.el('span', { text: text }),
                    dom.el('a', { attrs: { href: '#audio/sources' }, text: 'Audio settings' })
                ]));
            });
        }

        dom.show(hero.meterRow, replay && fmt.percent(recording.replayFillPermille) !== fmt.DASH);
        hero.fill.style.setProperty('--fill', (fill * 100).toFixed(1) + '%');
        hero.meter.setAttribute('aria-valuenow', String(Math.round(fill * 100)));
        dom.set(hero.meterValue, fmt.percent(recording.replayFillPermille));

        const stopText = streaming ? 'Stop streaming' : 'Stop recording';
        hero.startStopText.textContent = running ? stopText : 'Start recording';
        dom.clear(hero.startStopIcon);
        hero.startStopIcon.appendChild(ce.icons.create(running ? 'stop' : 'record'));
        hero.startStop.disabled = busy || closed || !status || finalizing > 0;
        dom.show(hero.stream, !running && !closed && Boolean(status && status.streaming && status.streaming.available));
        hero.stream.disabled = busy || finalizing > 0;
        dom.show(hero.saveReplay, recording.mode === 'replay_buffer');
        hero.saveReplay.disabled = busy || closed || finalizing > 0;
        dom.show(hero.hint, finalizing > 0);
        hero.hint.textContent = finalizing > 0 ? (streaming ? 'Ending the stream' : 'Finishing the file') : '';

        hero.menu.render(status, closed ? 'closed' : ce.api.connection());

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
        const empty = dom.el('p', { class: 'empty', text: 'No active game' });
        const silent = dom.el('p', {
            class: 'empty',
            hidden: true,
            text: 'Capture Engine is in this game but has not seen it draw anything yet. If the game was already ' +
                'running when it was added, restart it once.'
        });

        const injectedBadge = dom.el('span', { class: 'badge badge--info', hidden: true }, [
            ce.icons.create('overlay'),
            dom.el('span', { text: 'Injected' })
        ]);
        const safeBadge = dom.el('span', { class: 'badge badge--safe', hidden: true }, [
            ce.icons.create('shield'),
            dom.el('span', { text: 'Not injected' })
        ]);

        const head = dom.el('header', { class: 'card__head' }, [
            dom.el('h2', { class: 'card__title', text: 'Active game' }),
            dom.el('div', { class: 'card__actions' }, [injectedBadge, safeBadge])
        ]);
        const body = dom.el('div', { class: 'card__body' }, [empty, list, silent]);

        return {
            root: dom.el('article', { class: 'card' }, [head, body]),
            rows: rows,
            list: list,
            empty: empty,
            silent: silent,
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

    // Recent captures: the newest files of the library, each jumping to the Library page.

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
            const named = typeof item.kind === 'string' && Object.prototype.hasOwnProperty.call(KIND_LABELS, item.kind)
                ? KIND_LABELS[item.kind] : 'File';
            // A file Capture Engine is still writing gets no picture (js/thumbnails.js) and opens nothing.
            const writing = item.inProgress === true;
            const kind = writing ? 'Being written' : named;
            const thumb = dom.el('span', { class: 'recent__thumb' }, [
                ce.icons.create(item.kind === 'screenshots' ? 'library' : 'recording')
            ]);
            const badge = dom.el('span', { class: 'recent__kind', text: kind });
            thumb.appendChild(badge);
            ce.thumbnails.attach(thumb, item, 'recent__image', badge);
            const facts = [when(item.capturedMs), fmt.bytes(item.size)].filter(function (part) {
                return part !== fmt.DASH;
            }).join(' · ');
            card.grid.appendChild(dom.el('button', {
                class: 'recent__tile',
                attrs: { type: 'button', title: typeof item.name === 'string' ? item.name : '' },
                on: {
                    click: function () {
                        if (writing) {
                            notify('Capture Engine is still writing this file. It opens once it is saved.');
                            return;
                        }
                        if (ce.library && typeof ce.library.openPath === 'function' &&
                            typeof item.path === 'string' && item.path !== '') {
                            ce.library.openPath(item.path);
                        }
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
        const hero = buildHero(runCommand);
        const target = buildTarget();
        const recent = buildRecent();
        const health = buildHealth();

        const page = dom.el('div', { class: 'page' }, [
            hero.root,
            dom.el('div', { class: 'page__pair' }, [target.root, health.root]),
            recent.root
        ]);
        dom.append(host, [page]);

        let status = null;
        let busy = false;
        // The session ended (CaptureEngine exited or restarted): the page keeps its last readings but offers no action.
        let closed = ce.api.connection() === 'closed';
        let destroyed = false;
        let recentRequest = 0;
        // The hooked game that shows no picture, and the timer behind its hint: no new reading comes while nothing
        // changes.
        let silent = { pid: 0, timer: 0, due: false };

        function silentForLong() {
            const game = status && status.target ? status.target : null;
            const pid = game && game.injected === true && game.graphicsApi === 'none' ? game.pid : 0;
            if (pid !== silent.pid) {
                window.clearTimeout(silent.timer);
                const watched = { pid: pid, timer: 0, due: false };
                if (pid !== 0) {
                    watched.timer = window.setTimeout(function () {
                        watched.due = true;
                        refresh();
                    }, ce.home.silentGameMs);
                }
                silent = watched;
            }
            return silent.due;
        }

        function refresh() {
            renderHero(hero, status, busy, closed);
            renderTarget(target, status);
            dom.show(target.silent, silentForLong() && !closed);
            renderHealth(health, status);
        }

        // The route answers newest first. A listing asked for later replaces one that is still on its way: a recording
        // ends with two events, and the answer to the first would otherwise take the new file off the page again.
        function loadRecent() {
            recentRequest += 1;
            const request = recentRequest;
            ce.api.send('GET', 'api/v1/library?limit=' + RECENT_LIMIT).then(function (result) {
                if (destroyed || !result.ok || request !== recentRequest) return;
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

        hero.stream.addEventListener('click', function () {
            runCommand('recording/start', { mode: 'stream' });
        });

        hero.saveReplay.addEventListener('click', function () {
            runCommand('replay/save', {});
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

        // A file another program wrote or removed announces nothing, so coming back to the tab looks again.
        function onVisible() {
            if (!document.hidden) loadRecent();
        }
        document.addEventListener('visibilitychange', onVisible);

        refresh();
        load();
        loadRecent();

        return {
            destroy: function () {
                destroyed = true;
                window.clearTimeout(silent.timer);
                document.removeEventListener('visibilitychange', onVisible);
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
        mount: mount,
        silentGameMs: SILENT_GAME_MS
    };
}(window.ce = window.ce || {}));
