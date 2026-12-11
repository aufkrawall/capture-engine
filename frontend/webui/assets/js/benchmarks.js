// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Benchmarks page: the reports the benchmarks folder holds, one of them in full or two to four compared, and the
// charts of everything they recorded.
//
// A run opens by its name: its statistics, the sensors it recorded, the machine it ran on and a chart of any of those
// values - what its own report file shows. Ticking further runs puts them beside it. "Open report" hands the file itself
// to the browser of the person at the desk, through the agent (`POST api/v1/benchmarks/open?name=`).
//
// The wire is frontend/webui/webui_benchmarks_api.h's: `GET api/v1/benchmarks` lists the folder the settings name, and
// `GET api/v1/benchmarks/report?name=` answers one report's bytes as plain text. The format of those bytes is
// js/benchmarks_report.js's: a current report carries a `ce-benchmark-meta` element, an old one only the `const DATA`
// literal, and that module turns either into one run model. Nothing is evaluated: a report is a document a game's name
// and a profile's text went into, and this page only reads it.
//
// A run is read when a person picks it, not when the page opens: a folder of twenty reports would otherwise cost twenty
// reads of a text document on the server's loop thread. The first pick is the baseline of a comparison and the mode switch
// picks which of the report's two readings (frame start or display cadence) the statistics and the charts show. The
// tables and charts are js/benchmarks_panels.js's.
//
// Every string reaches the DOM through textContent (js/dom.js). Exports are built in the page from what was read, so
// nothing is written back and no request carries a value out.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const fmt = ce.format;
    const report = ce.benchmarksReport;
    const panels = ce.benchmarksPanels;

    const ROUTES = {
        list: 'api/v1/benchmarks',
        report: 'api/v1/benchmarks/report',
        open: 'api/v1/benchmarks/open'
    };

    // Up to four runs compare at once.
    const MAX_COMPARE = 4;

    function reportUrl(name) {
        return ROUTES.report + '?name=' + encodeURIComponent(name);
    }

    // A byte count as the table shows it: a report of a long run is megabytes, and the number is not the point.
    function sizeText(bytes) {
        return fmt.bytes(typeof bytes === 'number' ? bytes : NaN);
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

    // The page ------------------------------------------------------------------------------------------------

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
        const shell = { mode: 'pres', metric: 'fps', selected: [], reports: [], available: true, message: '', folder: '', truncated: false,
            missing: false, loading: false };

        const statusLine = dom.el('p', { class: 'benchmarks__status' });
        const tableBody = dom.el('tbody');
        const table = dom.el('table', { class: 'benchmarks__table' }, [
            dom.el('thead', {}, [dom.el('tr', {}, [
                dom.el('th', { attrs: { scope: 'col' }, text: 'Compare' }),
                dom.el('th', { attrs: { scope: 'col' }, text: 'Run' }),
                dom.el('th', { attrs: { scope: 'col' }, text: 'Recorded' }),
                dom.el('th', { attrs: { scope: 'col' }, text: 'Size' }),
                dom.el('th', { attrs: { scope: 'col', 'aria-label': 'Report file' } })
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
        const kpiTableHost = dom.el('table', { class: 'benchmarks__kpi' }, [dom.el('thead'), dom.el('tbody')]);
        const resultTitle = dom.el('h2', { class: 'card__title', text: 'Results' });
        const machine = dom.el('div', { class: 'benchmarks__machine' });
        const compareHint = dom.el('p', { class: 'benchmarks__hint' });
        const compareCard = dom.el('article', { class: 'card' }, [
            dom.el('header', { class: 'card__head' }, [
                resultTitle,
                dom.el('div', { class: 'card__actions' }, [csvButton, jsonButton])
            ]),
            dom.el('div', { class: 'card__body' }, [compareHint, machine, modeBar, kpiTableHost])
        ]);

        const chartBody = dom.el('div', { class: 'card__body' });
        const metricSelect = dom.el('select', { class: 'select', attrs: { 'aria-label': 'What the chart shows' } });
        metricSelect.addEventListener('change', function () {
            shell.metric = metricSelect.value;
            renderCharts();
        });
        const sensorTable = dom.el('table', { class: 'benchmarks__sensors' }, [dom.el('thead'), dom.el('tbody')]);
        const sensorCard = dom.el('article', { class: 'card' }, [
            dom.el('header', { class: 'card__head' }, [dom.el('h2', { class: 'card__title', text: 'Hardware sensors' })]),
            dom.el('div', { class: 'card__body' }, [sensorTable])
        ]);
        const chartCard = dom.el('article', { class: 'card' }, [
            dom.el('header', { class: 'card__head' }, [
                dom.el('h2', { class: 'card__title', text: 'Over time' }),
                dom.el('div', { class: 'card__actions' }, [metricSelect])
            ]),
            chartBody
        ]);

        const page = dom.el('div', { class: 'page benchmarks' }, [listCard, compareCard, chartCard, sensorCard]);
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
                const name = dom.el('button', {
                    class: 'benchmarks__run',
                    attrs: { type: 'button', title: 'Show this run on its own' },
                    text: run.label
                });
                name.disabled = run.state === 'failed';
                name.addEventListener('click', function () { view(run); });
                const words = dom.el('div', { class: 'benchmarks__words' }, [name]);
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
                const open = dom.el('button', {
                    class: 'button button--small',
                    attrs: { type: 'button', title: 'Opens the report file itself in your browser' },
                    text: 'Open report'
                });
                open.addEventListener('click', function () { openFile(run, open); });
                const save = dom.el('a', {
                    class: 'button button--quiet button--small benchmarks__open',
                    attrs: { href: reportUrl(run.name), download: run.name, title: 'Saves a copy of the report file' },
                    text: 'Download'
                });
                tableBody.appendChild(dom.el('tr', {
                    class: 'benchmarks__row' + (box.checked ? ' benchmarks__row--shown' : '')
                }, [
                    dom.el('td', {}, [box]),
                    dom.el('td', {}, [words]),
                    dom.el('td', { class: 'benchmarks__when', text: run.recorded === '' ? fmt.DASH : run.recorded }),
                    dom.el('td', { class: 'benchmarks__size', text: sizeText(run.size) }),
                    dom.el('td', {}, [dom.el('div', { class: 'benchmarks__file' }, [open, save])])
                ]));
            });
        }

        function fill(tableNode, content) {
            const head = tableNode.querySelector('thead');
            const body = tableNode.querySelector('tbody');
            dom.clear(head);
            dom.clear(body);
            dom.show(tableNode, content !== null);
            if (content === null) return;
            head.appendChild(content.head);
            dom.append(body, content.rows);
        }

        // What the report files say at their top about one run: how long it was and the machine it ran on.
        function renderMachine(runs) {
            dom.clear(machine);
            dom.show(machine, runs.length === 1);
            if (runs.length !== 1) return;
            const length = report.lengthOf(runs[0].report);
            const facts = [];
            if (length.seconds !== null) facts.push({ label: 'Length', text: length.seconds.toFixed(1) + ' s' });
            if (length.frames > 0) facts.push({ label: 'Frames', text: length.frames.toLocaleString('en') });
            facts.concat(runs[0].report.hardware || [], report.metaFields(runs[0].report)).forEach(function (fact) {
                machine.appendChild(dom.el('span', { class: 'benchmarks__fact' }, [
                    dom.el('span', { text: fact.label }), dom.el('strong', { text: fact.text })
                ]));
            });
        }

        function renderCompare() {
            const runs = selectedRuns();
            const any = runs.length > 0;
            resultTitle.textContent = runs.length === 1 ? runs[0].label : (any ? 'Comparison' : 'Results');
            dom.set(compareHint, any
                ? (runs.length === 1
                    ? 'Tick another run above to compare it with this one.'
                    : runs.length + ' runs, each compared with the first one. Higher frame rates and lower frame times are better.')
                : (shell.reports.length === 0 ? 'Nothing to show yet.'
                    : 'Click a run above to see its results, or tick two to four to compare them.'));
            dom.show(modeBar, any);
            renderMachine(runs);
            fill(kpiTableHost, any ? panels.statistics(runs, shell.mode) : null);
            const sensorRows = any ? panels.sensors(runs) : null;
            fill(sensorTable, sensorRows);
            dom.show(sensorCard, sensorRows !== null);
            const ready = any && runs.length === shell.selected.length;
            csvButton.disabled = !ready;
            jsonButton.disabled = !ready;
        }

        function renderCharts() {
            const runs = selectedRuns();
            dom.clear(chartBody);
            chartPanelCurrent = null;
            const metrics = runs.length === 0 ? [] : panels.chartMetrics(runs, shell.mode);
            dom.show(chartCard, metrics.length > 0);
            if (metrics.length === 0) return;
            const metric = metrics.filter(function (one) { return one.key === shell.metric; })[0] || metrics[0];
            dom.clear(metricSelect);
            metrics.forEach(function (one) {
                metricSelect.appendChild(dom.el('option', { attrs: { value: one.key }, text: one.label }));
            });
            metricSelect.value = metric.key;
            chartPanelCurrent = panels.charts(runs, shell.mode, metric);
            dom.append(chartBody, [chartPanelCurrent.root]);
            chartPanelCurrent.draw();
        }

        function render() {
            dom.clear(statusLine);
            if (!shell.available) {
                dom.append(statusLine, [dom.el('span', { class: 'benchmarks__status-line',
                    text: shell.message || 'Your benchmark reports cannot be listed here.' })]);
            } else if (shell.loading) {
                dom.append(statusLine, [dom.el('span', { text: 'Reading your benchmarks folder...' })]);
            } else if (shell.reports.length > 0) {
                const where = shell.folder === '' ? 'your benchmarks folder' : shell.folder;
                let text = shell.reports.length + (shell.reports.length === 1 ? ' report' : ' reports') + ' in ' + where
                    + '.';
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

        // Shows one run on its own, whatever was picked before.
        function view(run) {
            shell.selected = [run.name];
            if (run.report === null && run.state !== 'reading') read(run);
            else render();
            compareCard.scrollIntoView({ block: 'nearest' });
        }

        function openFile(run, button) {
            button.disabled = true;
            ce.api.send('POST', ROUTES.open + '?name=' + encodeURIComponent(run.name), {}).then(function (result) {
                button.disabled = false;
                if (!ce.shell || typeof ce.shell.toast !== 'function') return;
                if (result.ok) ce.shell.toast('The report opens in your browser.');
                else ce.shell.toast(result.message, 'error');
            });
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
                chartPanelCurrent = null;
                dom.clear(page);
            }
        };
    }

    ce.benchmarks = {
        mount: mount
    };
}(window.ce = window.ce || {}));
