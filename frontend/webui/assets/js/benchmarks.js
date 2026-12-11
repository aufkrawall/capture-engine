// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Benchmarks page: the reports the benchmarks folder holds, two to four of them compared, and the frame rate
// charts they were recorded with.
//
// The wire is frontend/webui/webui_benchmarks_api.h's: `GET api/v1/benchmarks` lists the folder the settings name, and
// `GET api/v1/benchmarks/report?name=` answers one report's bytes as plain text. The format of those bytes is
// js/benchmarks_report.js's: a current report carries a `ce-benchmark-meta` element, an old one only the `const DATA`
// literal, and that module turns either into one run model. Nothing is evaluated: a report is a document a game's name
// and a profile's text went into, and this page only reads it.
//
// A run is read when a person picks it, not when the page opens: a folder of twenty reports would otherwise cost twenty
// reads of a text document on the server's loop thread. The first pick is the baseline of the delta column, the mode
// switch picks which of the report's two statistics groups (frame start or display cadence) the table and the charts
// show, and every chart shares one time axis and one crosshair, so a stall at 12 s is the same second on all of them.
//
// Every string reaches the DOM through textContent (js/dom.js). Exports are built in the page from what was read, so
// nothing is written back and no request carries a value out.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const fmt = ce.format;
    const report = ce.benchmarksReport;

    const ROUTES = {
        list: 'api/v1/benchmarks',
        report: 'api/v1/benchmarks/report'
    };

    // Up to four runs compare at once, and two are what a comparison needs.
    const MAX_COMPARE = 4;
    const MIN_COMPARE = 2;
    // One colour per compared run, in the order it was picked: tokens, so a theme switch repaints the charts too.
    const RUN_TOKENS = ['--accent-text', '--status-green', '--status-amber', '--status-sky'];
    const RUN_FALLBACKS = ['#60A5FA', '#30A46C', '#E5A00D', '#38BDF8'];
    const CHART_BOX = 150;
    const AXIS = { left: 46, right: 14, top: 12, bottom: 20 };

    // A custom property as a canvas can use it: the token a theme defines, or the fallback a page without one paints.
    function token(name, fallback) {
        try {
            const value = window.getComputedStyle(document.documentElement).getPropertyValue(name);
            const text = value ? value.replace(/\s+/g, ' ').trim() : '';
            return text !== '' ? text : fallback;
        } catch (error) {
            return fallback;
        }
    }

    function runColour(index) {
        const slot = index % RUN_TOKENS.length;
        return token(RUN_TOKENS[slot], RUN_FALLBACKS[slot]);
    }

    function reportUrl(name) {
        return ROUTES.report + '?name=' + encodeURIComponent(name);
    }

    // A byte count as the table shows it: a report of a long run is megabytes, and the number is not the point.
    function sizeText(bytes) {
        return fmt.bytes(typeof bytes === 'number' ? bytes : NaN);
    }

    function numberText(value, digits) {
        if (typeof value !== 'number' || !isFinite(value)) return fmt.DASH;
        return value.toFixed(digits);
    }

    // The delta of one statistic, in the report's own unit and as a percentage of the baseline. A frame time that grew
    // is a slower run even though the number is bigger, which is why the caller says which way is better.
    function deltaText(delta, digits) {
        if (!delta) return fmt.DASH;
        const sign = delta.abs > 0 ? '+' : '';
        return sign + delta.abs.toFixed(digits) + ' (' + sign + delta.pct.toFixed(1) + '%)';
    }

    // The name a saved export gets: the moment it was written and the format, so two exports never land on one file.
    function exportName(extension) {
        const stamp = new Date().toISOString().slice(0, 19).replace(/[:-]/g, '').replace('T', '-');
        return 'benchmarks-' + stamp + '.' + extension;
    }

    function download(name, type, text) {
        const blob = new Blob([text], { type: type });
        const url = URL.createObjectURL(blob);
        const link = dom.el('a', { attrs: { href: url, download: name }, hidden: true });
        document.body.appendChild(link);
        link.click();
        link.remove();
        window.setTimeout(function () {
            URL.revokeObjectURL(url);
        }, 1000);
    }

    // One report as the page holds it: the listing's own facts, and the parsed document once a person picked it.
    function makeRun(entry, previous) {
        const name = entry && typeof entry.name === 'string' ? entry.name : '';
        const run = previous || { name: name, size: 0, report: null, state: 'unread', message: '' };
        run.size = entry && typeof entry.size === 'number' ? entry.size : 0;
        run.recorded = report.recordedOf(name);
        run.label = run.report ? report.labelOf(run.report, name) : report.labelOf(null, name);
        return run;
    }

    // The order a person wants: the newest recording first, which the file name carries even when two profiles share
    // the folder.
    function newestFirst(left, right) {
        if (left.recorded !== right.recorded) return left.recorded < right.recorded ? 1 : -1;
        return left.name < right.name ? 1 : -1;
    }

    // The KPI and delta table -----------------------------------------------------------------------------------

    // One row per statistic: the baseline first, then every other run with how far it moved from the baseline. A run
    // that was never measured says so instead of showing a zero, and a percentage of a zero baseline is left out.
    function kpiTable(runs, mode) {
        const stats = runs.map(function (run) {
            return report.statsFor(run.report, mode);
        });
        const rows = [];
        report.statKeys.forEach(function (key) {
            const unit = report.statUnits[key] || '';
            const digits = key === 'avgMs' ? 2 : 1;
            // A frame time that grew is a slower run even though the number is bigger.
            const lowerIsBetter = key === 'avgMs';
            const row = dom.el('tr', { class: 'benchmarks__kpi-row' }, [
                dom.el('th', { class: 'benchmarks__kpi-label', attrs: { scope: 'row' }, text: report.statLabels[key] })
            ]);
            stats.forEach(function (values, index) {
                const value = values[key];
                const cell = dom.el('td', { class: 'benchmarks__kpi-value', attrs: { 'data-run': runs[index].label } });
                dom.append(cell, [dom.el('span', { text: numberText(value, digits) + (value === null ? '' : ' ' + unit) })]);
                if (index > 0) {
                    const delta = report.deltaOf(stats[0][key], value);
                    const note = dom.el('span', { class: 'benchmarks__delta',
                        text: delta === null ? fmt.DASH : deltaText(delta, digits) });
                    if (delta !== null) {
                        const faster = lowerIsBetter ? delta.abs < 0 : delta.abs > 0;
                        note.setAttribute('data-tone', delta.abs === 0 ? 'same' : (faster ? 'better' : 'worse'));
                    }
                    dom.append(cell, [note]);
                }
                row.appendChild(cell);
            });
            rows.push(row);
        });
        return rows;
    }

    function kpiHead(runs) {
        const row = dom.el('tr', {}, [dom.el('th', { attrs: { scope: 'col' }, text: 'Statistic' })]);
        runs.forEach(function (run, index) {
            const text = index === 0 ? run.label + ' (baseline)' : run.label + ' vs. baseline';
            row.appendChild(dom.el('th', { attrs: { scope: 'col' }, text: text }));
        });
        return row;
    }

    // The charts -----------------------------------------------------------------------------------------------

    // One canvas per run, all over one time axis. The crosshair is a page-wide state: moving the pointer over any chart
    // marks the same second on every chart, which is what makes two runs' stalls comparable.
    function chartPanel(runs, mode) {
        const colours = runs.map(function (unused, index) {
            return runColour(index);
        });
        const series = runs.map(function (run) {
            return report.seriesFor(run.report, mode);
        });
        let maxTime = 0;
        let maxFps = 30;
        series.forEach(function (one) {
            const last = one.times.length > 0 ? one.times[one.times.length - 1] : 0;
            if (typeof last === 'number' && last > maxTime) maxTime = last;
            one.fps.forEach(function (value) {
                if (typeof value === 'number' && value > maxFps) maxFps = value;
            });
        });
        maxFps = Math.ceil(maxFps / 30) * 30;
        maxTime = maxTime > 0 ? maxTime : 1;

        const readout = dom.el('p', { class: 'benchmarks__readout' });
        const canvases = [];

        function nearest(times, seconds) {
            if (times.length === 0) return -1;
            let low = 0;
            let high = times.length - 1;
            while (low < high) {
                const mid = (low + high) >> 1;
                if (times[mid] < seconds) low = mid + 1;
                else high = mid;
            }
            if (low > 0 && Math.abs(times[low - 1] - seconds) <= Math.abs(times[low] - seconds)) return low - 1;
            return low;
        }

        function draw() {
            const border = token('--border', '#262C38');
            const muted = token('--text-muted', '#8D96A5');
            const strong = token('--text', '#EDF0F5');
            canvases.forEach(function (entry, index) {
                const one = series[index];
                const canvas = entry.canvas;
                const width = canvas.clientWidth || 640;
                const dpr = window.devicePixelRatio || 1;
                canvas.width = Math.round(width * dpr);
                canvas.height = Math.round(CHART_BOX * dpr);
                const ctx = canvas.getContext('2d');
                if (!ctx) return;
                ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
                ctx.clearRect(0, 0, width, CHART_BOX);
                const plotWidth = width - AXIS.left - AXIS.right;
                const plotHeight = CHART_BOX - AXIS.top - AXIS.bottom;
                if (plotWidth <= 0 || plotHeight <= 0) return;

                const xOf = function (seconds) {
                    return AXIS.left + plotWidth * (seconds / maxTime);
                };
                const yOf = function (fps) {
                    return AXIS.top + plotHeight - plotHeight * (Math.min(fps, maxFps) / maxFps);
                };

                // Grid and its labels: four lines is what a 150-pixel chart carries without turning into a table.
                ctx.strokeStyle = border;
                ctx.lineWidth = 1;
                ctx.fillStyle = muted;
                ctx.font = '11px ' + token('--font-sans', 'sans-serif');
                ctx.textAlign = 'right';
                const steps = 3;
                for (let step = 0; step <= steps; step += 1) {
                    const value = (maxFps * step) / steps;
                    const y = AXIS.top + plotHeight - (plotHeight * step) / steps;
                    ctx.beginPath();
                    ctx.moveTo(AXIS.left, y);
                    ctx.lineTo(AXIS.left + plotWidth, y);
                    ctx.stroke();
                    ctx.fillText(String(Math.round(value)), AXIS.left - 8, y + 4);
                }
                ctx.textAlign = 'center';
                const tickStep = Math.max(5, Math.round(maxTime / 6));
                for (let seconds = 0; seconds <= maxTime; seconds += tickStep) {
                    ctx.fillText(seconds + 's', xOf(seconds), CHART_BOX - 6);
                }

                // The curve: a gap where a value was never measured, so a hole in the data is not drawn as a drop to zero.
                ctx.strokeStyle = entry.colour;
                ctx.lineWidth = 2;
                ctx.beginPath();
                let drawing = false;
                for (let index = 0; index < one.fps.length && index < one.times.length; index += 1) {
                    const fps = one.fps[index];
                    const seconds = one.times[index];
                    if (typeof fps !== 'number' || typeof seconds !== 'number') {
                        drawing = false;
                        continue;
                    }
                    const x = xOf(seconds);
                    const y = yOf(fps);
                    if (drawing) ctx.lineTo(x, y);
                    else ctx.moveTo(x, y);
                    drawing = true;
                }
                ctx.stroke();

                // The shared crosshair, and the sample the pointer is nearest to on this run.
                if (hoverSeconds !== null) {
                    const x = xOf(hoverSeconds);
                    ctx.strokeStyle = strong;
                    ctx.setLineDash([4, 4]);
                    ctx.beginPath();
                    ctx.moveTo(x, AXIS.top);
                    ctx.lineTo(x, AXIS.top + plotHeight);
                    ctx.stroke();
                    ctx.setLineDash([]);
                    const index = nearest(one.times, hoverSeconds);
                    const fps = index >= 0 ? one.fps[index] : null;
                    const seconds = index >= 0 ? one.times[index] : null;
                    if (typeof fps === 'number' && typeof seconds === 'number') {
                        ctx.fillStyle = entry.colour;
                        ctx.beginPath();
                        ctx.arc(xOf(seconds), yOf(fps), 4, 0, Math.PI * 2);
                        ctx.fill();
                        ctx.strokeStyle = token('--card', '#13161C');
                        ctx.lineWidth = 2;
                        ctx.stroke();
                    }
                }
            });
            // The readout is one line for all charts: the same second, one value per run, in the runs' own colours.
            dom.clear(readout);
            if (hoverSeconds === null) {
                dom.append(readout, [dom.el('span', { class: 'benchmarks__readout-hint',
                    text: 'Hover a chart to read the same second on every run.' })]);
                return;
            }
            dom.append(readout, [dom.el('span', { text: hoverSeconds.toFixed(2) + ' s:' })]);
            runs.forEach(function (run, index) {
                const one = series[index];
                const at = nearest(one.times, hoverSeconds);
                const fps = at >= 0 ? one.fps[at] : null;
                const ms = at >= 0 ? one.ms[at] : null;
                const text = typeof fps === 'number'
                    ? numberText(fps, 1) + ' fps (' + numberText(ms, 2) + ' ms)'
                    : fmt.DASH;
                dom.append(readout, [
                    dom.el('span', { class: 'benchmarks__readout-run' }, [
                        dom.el('span', { class: 'benchmarks__swatch', attrs: { 'data-colour': String(index) } }),
                        dom.el('span', { text: run.label + ': ' + text })
                    ])
                ]);
            });
        }

        function hoverFrom(clientX, canvas) {
            const rect = canvas.getBoundingClientRect();
            const plotWidth = rect.width - AXIS.left - AXIS.right;
            if (plotWidth <= 0) return null;
            const ratio = (clientX - rect.left - AXIS.left) / plotWidth;
            if (ratio < 0 || ratio > 1) return null;
            return ratio * maxTime;
        }

        const chartList = dom.el('div', { class: 'benchmarks__charts' });
        runs.forEach(function (run, index) {
            const canvas = dom.el('canvas', { class: 'benchmarks__chart', attrs: { 'aria-label': run.label + ' frame rate' } });
            const entry = { canvas: canvas, colour: colours[index] };
            canvases.push(entry);
            canvas.addEventListener('mousemove', function (event) {
                hoverSeconds = hoverFrom(event.clientX, canvas);
                draw();
            });
            canvas.addEventListener('mouseleave', function () {
                hoverSeconds = null;
                draw();
            });
            chartList.appendChild(dom.el('figure', { class: 'benchmarks__figure' }, [
                canvas,
                dom.el('figcaption', { class: 'benchmarks__caption' }, [
                    dom.el('span', { class: 'benchmarks__swatch', attrs: { 'data-colour': String(index) } }),
                    dom.el('span', { text: run.label })
                ])
            ]));
        });

        return { root: dom.el('div', { class: 'benchmarks__chart-host' }, [chartList, readout]), draw: draw };
    }

    // The page ------------------------------------------------------------------------------------------------

    let state = null;
    let hoverSeconds = null;

    // What an empty folder says: how a report gets there, with the hotkey as the settings bind it, and - for a folder
    // that does not exist yet - that the first report creates it, so a missing folder is not mistaken for an error.
    function emptyState() {
        const text = dom.el('p', { class: 'empty-state__text' });
        const root = dom.el('div', { class: 'empty-state benchmarks__empty' }, [
            dom.el('span', { class: 'empty-state__icon' }, [ce.icons.create('benchmarks')]),
            dom.el('h3', { class: 'empty-state__title', text: 'No benchmark reports yet' }),
            text,
            dom.el('a', { class: 'button button--quiet', attrs: { href: '#settings/hotkeys' }, text: 'Hotkey settings' })
        ]);
        function update(folder, missing) {
            const key = ce.chrome && typeof ce.chrome.hotkeyText === 'function'
                ? ce.chrome.hotkeyText('Hotkeys.benchmark') : '';
            const where = folder === '' ? 'your benchmarks folder' : folder;
            let words = (key !== '' ? 'Press ' + key : 'Press the benchmark hotkey') + ' in a game to run a benchmark. '
                + 'Its report appears in ' + where + '.';
            if (missing) words += ' That folder does not exist yet: Capture Engine creates it with the first report.';
            dom.set(text, words);
        }
        return { root: root, update: update };
    }

    function mount(host) {
        const shell = { mode: 'pres', selected: [], reports: [], available: true, message: '', folder: '', truncated: false,
            missing: false, loading: false };
        state = shell;

        const statusLine = dom.el('p', { class: 'benchmarks__status' });
        const tableBody = dom.el('tbody');
        const table = dom.el('table', { class: 'benchmarks__table' }, [
            dom.el('thead', {}, [dom.el('tr', {}, [
                dom.el('th', { attrs: { scope: 'col' }, text: 'Compare' }),
                dom.el('th', { attrs: { scope: 'col' }, text: 'Run' }),
                dom.el('th', { attrs: { scope: 'col' }, text: 'Recorded' }),
                dom.el('th', { attrs: { scope: 'col' }, text: 'Size' }),
                dom.el('th', { attrs: { scope: 'col' }, text: 'Report' })
            ])]),
            tableBody
        ]);
        const emptyBox = emptyState();
        const refreshButton = dom.el('button', { class: 'button button--quiet', attrs: { type: 'button' }, text: 'Refresh' });
        const listCard = dom.el('article', { class: 'card' }, [
            dom.el('header', { class: 'card__head' }, [
                dom.el('h2', { class: 'card__title', text: 'Benchmark reports' }),
                dom.el('div', { class: 'card__actions' }, [refreshButton])
            ]),
            dom.el('div', { class: 'card__body' }, [statusLine, emptyBox.root, table])
        ]);

        const modeButtons = {};
        const modeBar = dom.el('div', { class: 'benchmarks__modes' }, report.modes.map(function (mode) {
            const button = dom.el('button', {
                class: 'benchmarks__mode',
                attrs: { type: 'button', 'aria-pressed': mode === 'pres' ? 'true' : 'false' },
                title: mode === 'pres'
                    ? 'Frame start timing as presented by the game'
                    : 'Actual display refresh timing (includes frame generation)',
                text: report.modeLabels[mode]
            });
            button.addEventListener('click', function () {
                shell.mode = mode;
                Object.keys(modeButtons).forEach(function (key) {
                    modeButtons[key].setAttribute('aria-pressed', key === mode ? 'true' : 'false');
                });
                render();
            });
            modeButtons[mode] = button;
            return button;
        }));
        const csvButton = dom.el('button', { class: 'button button--quiet', attrs: { type: 'button' }, text: 'Export CSV' });
        const jsonButton = dom.el('button', { class: 'button button--quiet', attrs: { type: 'button' }, text: 'Export JSON' });
        const kpiBody = dom.el('tbody');
        const kpiTableHost = dom.el('table', { class: 'benchmarks__kpi' }, [dom.el('thead'), kpiBody]);
        const compareHint = dom.el('p', { class: 'benchmarks__hint' });
        const compareCard = dom.el('article', { class: 'card' }, [
            dom.el('header', { class: 'card__head' }, [
                dom.el('h2', { class: 'card__title', text: 'Compare' }),
                dom.el('div', { class: 'card__actions' }, [csvButton, jsonButton])
            ]),
            dom.el('div', { class: 'card__body' }, [modeBar, compareHint, kpiTableHost])
        ]);

        const chartBody = dom.el('div', { class: 'card__body' });
        const chartCard = dom.el('article', { class: 'card' }, [
            dom.el('header', { class: 'card__head' }, [dom.el('h2', { class: 'card__title', text: 'Frame rate over time' })]),
            chartBody
        ]);

        const page = dom.el('div', { class: 'page benchmarks' }, [listCard, compareCard, chartCard]);
        dom.append(host, [page]);

        let chartPanelCurrent = null;

        function selectedRuns() {
            return shell.selected.map(function (name) {
                return shell.reports.filter(function (run) {
                    return run.name === name;
                })[0];
            }).filter(function (run) {
                return Boolean(run) && run.report !== null;
            });
        }

        function renderRows() {
            dom.clear(tableBody);
            if (shell.reports.length === 0) return;
            shell.reports.forEach(function (run) {
                const box = dom.el('input', { attrs: { type: 'checkbox', 'aria-label': 'Compare ' + run.name } });
                box.checked = shell.selected.indexOf(run.name) >= 0;
                box.disabled = run.state === 'failed' || (!box.checked && shell.selected.length >= MAX_COMPARE);
                box.addEventListener('change', function () {
                    if (box.checked) pick(run);
                    else drop(run);
                });
                const facts = run.report ? report.metaFields(run.report) : [];
                const words = dom.el('div', { class: 'benchmarks__words' }, [dom.el('span', { class: 'benchmarks__run',
                    text: run.label })]);
                if (facts.length > 0) {
                    dom.append(words, [dom.el('span', { class: 'benchmarks__facts',
                        text: facts.map(function (entry) {
                            return entry.text;
                        }).join(' - ') })]);
                } else if (run.state === 'loaded') {
                    dom.append(words, [dom.el('span', { class: 'benchmarks__facts',
                        text: 'Older report without run metadata.' })]);
                }
                if (run.message !== '') {
                    dom.append(words, [dom.el('span', { class: 'benchmarks__row-note', text: run.message })]);
                }
                const open = dom.el('a', {
                    class: 'benchmarks__open',
                    attrs: {
                        href: reportUrl(run.name),
                        download: run.name,
                        title: 'Saves the report file exactly as it is, so you can open it in your browser'
                    },
                    text: 'Download report'
                });
                tableBody.appendChild(dom.el('tr', { class: 'benchmarks__row' }, [
                    dom.el('td', {}, [box]),
                    dom.el('td', {}, [words]),
                    dom.el('td', { class: 'benchmarks__when', text: run.recorded === '' ? fmt.DASH : run.recorded }),
                    dom.el('td', { class: 'benchmarks__size', text: sizeText(run.size) }),
                    dom.el('td', {}, [open])
                ]));
            });
        }

        function renderCompare() {
            const runs = selectedRuns();
            dom.clear(kpiTableHost.firstChild);
            dom.clear(kpiBody);
            if (runs.length === 0) {
                kpiTableHost.hidden = true;
                dom.set(compareHint, shell.reports.length === 0
                    ? 'Nothing to compare yet.'
                    : 'Choose two to four runs above to compare them against the first one you picked.');
            } else if (runs.length < MIN_COMPARE) {
                kpiTableHost.hidden = true;
                dom.set(compareHint, 'Pick one more run to compare it with "' + runs[0].label + '".');
            } else {
                kpiTableHost.hidden = false;
                dom.set(compareHint, runs.length + ' runs (first is baseline). Higher frame rate is better; lower '
                    + 'frame time is better.');
                kpiTableHost.firstChild.appendChild(kpiHead(runs));
                kpiTable(runs, shell.mode).forEach(function (row) {
                    kpiBody.appendChild(row);
                });
            }
            const ready = runs.length > 0 && runs.length === shell.selected.length;
            csvButton.disabled = !ready;
            jsonButton.disabled = !ready;
        }

        function renderCharts() {
            const runs = selectedRuns();
            dom.clear(chartBody);
            chartPanelCurrent = null;
            if (runs.length === 0) {
                dom.append(chartBody, [dom.el('p', { class: 'empty',
                    text: 'Pick a run above and its frame rate is drawn here.' })]);
                return;
            }
            chartPanelCurrent = chartPanel(runs, shell.mode);
            dom.append(chartBody, [chartPanelCurrent.root]);
            chartPanelCurrent.draw();
        }

        function render() {
            hoverSeconds = null;
            dom.clear(statusLine);
            if (!shell.available) {
                dom.append(statusLine, [dom.el('span', { class: 'benchmarks__status-line',
                    text: shell.message || 'Your benchmark reports cannot be listed here.' })]);
            } else if (shell.loading) {
                dom.append(statusLine, [dom.el('span', { text: 'Reading your benchmarks folder...' })]);
            } else if (shell.reports.length > 0) {
                const where = shell.folder === '' ? 'your benchmarks folder' : shell.folder;
                let text = shell.reports.length + (shell.reports.length === 1 ? ' report' : ' reports') + ' in ' + where
                    + '. Choose two to four to compare them.';
                if (shell.truncated) text += ' Only the first reports of the folder are listed here.';
                dom.append(statusLine, [dom.el('span', { text: text })]);
            }
            const empty = shell.available && !shell.loading && shell.reports.length === 0;
            if (empty) emptyBox.update(shell.folder, shell.missing);
            dom.show(emptyBox.root, empty);
            dom.show(statusLine, !empty);
            dom.show(table, shell.reports.length > 0);
            refreshButton.disabled = shell.loading;
            renderRows();
            renderCompare();
            renderCharts();
        }

        function read(run) {
            run.state = 'reading';
            run.message = '';
            ce.api.text(reportUrl(run.name)).then(function (result) {
                if (!result.ok) {
                    run.state = 'failed';
                    run.report = null;
                    run.message = result.message;
                    drop(run);
                    return;
                }
                const parsed = report.parse(result.body);
                if (!parsed.ok) {
                    run.state = 'failed';
                    run.report = null;
                    run.message = 'Could not read this benchmark report.';
                    drop(run);
                    return;
                }
                run.report = parsed;
                run.state = 'loaded';
                run.label = report.labelOf(parsed, run.name);
                render();
            });
            render();
        }

        function pick(run) {
            if (shell.selected.length >= MAX_COMPARE || shell.selected.indexOf(run.name) >= 0) return;
            shell.selected.push(run.name);
            if (run.report === null && run.state !== 'failed') read(run);
            else render();
        }

        function drop(run) {
            shell.selected = shell.selected.filter(function (name) {
                return name !== run.name;
            });
            render();
        }

        function load() {
            shell.loading = true;
            render();
            ce.api.send('GET', ROUTES.list).then(function (result) {
                shell.loading = false;
                if (!result.ok) {
                    shell.available = false;
                    shell.reports = [];
                    shell.selected = [];
                    shell.message = result.message;
                    render();
                    return;
                }
                const data = result.data || {};
                shell.available = data.available !== false;
                shell.folder = typeof data.folder === 'string' ? data.folder : '';
                shell.truncated = data.truncated === true;
                shell.missing = data.missing === true;
                shell.message = typeof data.message === 'string' ? data.message : '';
                const previous = new Map(shell.reports.map(function (run) {
                    return [run.name, run];
                }));
                const entries = Array.isArray(data.reports) ? data.reports : [];
                shell.reports = entries.map(function (entry) {
                    const name = entry && typeof entry.name === 'string' ? entry.name : '';
                    return makeRun(entry, previous.get(name));
                }).filter(function (run) {
                    return run.name !== '';
                }).sort(newestFirst);
                // A refresh keeps what was read: the files are the same files, and re-reading them would cost a request
                // per selected run for an answer the page already has.
                shell.selected = shell.selected.filter(function (name) {
                    return shell.reports.some(function (run) {
                        return run.name === name;
                    });
                });
                render();
            });
        }

        refreshButton.addEventListener('click', function () {
            load();
        });
        csvButton.addEventListener('click', function () {
            const runs = selectedRuns();
            if (runs.length === 0) return;
            download(exportName('csv'), 'text/csv;charset=utf-8', report.toCsv(runs, shell.mode));
        });
        jsonButton.addEventListener('click', function () {
            const runs = selectedRuns();
            if (runs.length === 0) return;
            download(exportName('json'), 'application/json;charset=utf-8',
                report.toJson(runs, shell.mode, new Date().toISOString()));
        });

        function onResize() {
            if (chartPanelCurrent) chartPanelCurrent.draw();
        }
        window.addEventListener('resize', onResize);

        render();
        load();

        return {
            destroy: function () {
                window.removeEventListener('resize', onResize);
                state = null;
                hoverSeconds = null;
                chartPanelCurrent = null;
                dom.clear(page);
            }
        };
    }

    ce.benchmarks = {
        mount: mount
    };
}(window.ce = window.ce || {}));
