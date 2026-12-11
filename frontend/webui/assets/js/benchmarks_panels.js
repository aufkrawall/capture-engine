// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// What the Benchmarks page shows about the runs on screen: the statistics table, the sensor table and the charts. One
// run is shown on its own, as its report file shows it; two to four are shown beside each other, with every number's
// distance from the first one.
//
// Each builder takes the runs and the mode and answers nodes; which runs those are is js/benchmarks.js's. The numbers
// come from js/benchmarks_report.js, which read them out of the reports.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const fmt = ce.format;
    const report = ce.benchmarksReport;

    // One colour per run, in the order it was picked: tokens, so a theme switch repaints the charts too.
    const RUN_TOKENS = ['--accent-text', '--status-green', '--status-amber', '--status-sky'];
    const RUN_FALLBACKS = ['#60A5FA', '#30A46C', '#E5A00D', '#38BDF8'];
    const CHART_BOX = 150;
    const SINGLE_CHART_BOX = 260;
    const AXIS = { left: 52, right: 14, top: 12, bottom: 20 };
    // What each statistic means, for a person who meets "1% low" here for the first time.
    const STAT_HELP = Object.freeze({
        avg: 'All frames of the run divided by its length',
        avgMs: 'How long one frame was on screen on average',
        onePct: 'The frame rate of the slowest 1% of frames',
        zeroOnePct: 'The frame rate of the slowest 0.1% of frames',
        max: 'The fastest single frame',
        min: 'The slowest single frame'
    });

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

    function numberText(value, digits) {
        if (typeof value !== 'number' || !isFinite(value)) return fmt.DASH;
        return value.toFixed(digits);
    }

    // How far a number moved from the baseline, in its own unit and as a percentage of it.
    function deltaText(delta, digits) {
        if (!delta) return fmt.DASH;
        const sign = delta.abs > 0 ? '+' : '';
        return sign + delta.abs.toFixed(digits) + ' (' + sign + delta.pct.toFixed(1) + '%)';
    }

    // One value cell of a run. `better` is 1 where more is better, -1 where less is, 0 where neither says anything - a
    // sensor that reads higher is a fact, not a verdict.
    function valueCell(run, base, value, digits, unit, better) {
        const cell = dom.el('td', { class: 'benchmarks__kpi-value', attrs: { 'data-run': run.label } }, [
            dom.el('span', { text: numberText(value, digits) + (value === null ? '' : ' ' + unit) })
        ]);
        if (base === undefined) return cell;
        const delta = report.deltaOf(base, value);
        const note = dom.el('span', { class: 'benchmarks__delta',
            text: delta === null ? fmt.DASH : deltaText(delta, digits) });
        if (delta !== null && better !== 0) {
            note.setAttribute('data-tone', delta.abs === 0 ? 'same' : (delta.abs * better > 0 ? 'better' : 'worse'));
        }
        cell.appendChild(note);
        return cell;
    }

    function headRow(first, runs) {
        const row = dom.el('tr', {}, [dom.el('th', { attrs: { scope: 'col' }, text: first })]);
        runs.forEach(function (run, index) {
            const text = runs.length === 1 ? run.label : run.label + (index === 0 ? ' (baseline)' : ' vs. baseline');
            row.appendChild(dom.el('th', { attrs: { scope: 'col' }, text: text }));
        });
        return row;
    }

    // One row per statistic: the first run, then every other one with its distance from it. A run that was never measured
    // says so instead of showing a zero, and a percentage of a zero baseline is left out.
    function statistics(runs, mode) {
        const stats = runs.map(function (run) { return report.statsFor(run.report, mode); });
        return {
            head: headRow('Statistic', runs),
            rows: report.statKeys.map(function (key) {
                const digits = key === 'avgMs' ? 2 : 1;
                const row = dom.el('tr', { class: 'benchmarks__kpi-row' }, [
                    dom.el('th', { class: 'benchmarks__kpi-label', attrs: { scope: 'row', title: STAT_HELP[key] || '' },
                        text: report.statLabels[key] })
                ]);
                stats.forEach(function (values, index) {
                    // A frame time that grew is a slower run even though the number is bigger.
                    row.appendChild(valueCell(runs[index], index === 0 ? undefined : stats[0][key], values[key], digits,
                        report.statUnits[key] || '', key === 'avgMs' ? -1 : 1));
                });
                return row;
            })
        };
    }

    // One row per sensor any of the runs recorded. One run has room for its average, highest and lowest value; several
    // runs show their averages beside each other, with the span of each in the cell's title. Null when none recorded one.
    function sensors(runs) {
        const rows = [];
        report.metrics.forEach(function (metric) {
            if (metric.frame) return;
            const found = runs.map(function (run) {
                return report.summaryOf(report.metricSeries(run.report, metric, 'pres').values);
            });
            if (!found.some(Boolean)) return;
            const row = dom.el('tr', {}, [
                dom.el('th', { class: 'benchmarks__kpi-label', attrs: { scope: 'row' }, text: metric.label })
            ]);
            if (runs.length === 1) {
                ['avg', 'max', 'min'].forEach(function (part) {
                    row.appendChild(valueCell(runs[0], undefined, found[0][part], metric.digits, metric.unit, 0));
                });
            } else {
                found.forEach(function (one, index) {
                    const cell = valueCell(runs[index], index === 0 ? undefined : (found[0] ? found[0].avg : null),
                        one ? one.avg : null, metric.digits, metric.unit, 0);
                    if (one) {
                        cell.setAttribute('title', 'From ' + numberText(one.min, metric.digits) + ' to ' +
                            numberText(one.max, metric.digits) + ' ' + metric.unit);
                    }
                    row.appendChild(cell);
                });
            }
            rows.push(row);
        });
        if (rows.length === 0) return null;
        const head = runs.length > 1 ? headRow('Sensor (average)', runs)
            : dom.el('tr', {}, ['Sensor', 'Average', 'Highest', 'Lowest'].map(function (text) {
                return dom.el('th', { attrs: { scope: 'col' }, text: text });
            }));
        return { head: head, rows: rows };
    }

    // The metrics at least one of the runs recorded: what the chart can show.
    function chartMetrics(runs, mode) {
        return report.metrics.filter(function (metric) {
            return runs.some(function (run) {
                return report.metricSeries(run.report, metric, mode).values.some(function (value) { return value !== null; });
            });
        });
    }

    // A round number at or above `value` whose third is round too: the top of a chart with three grid steps.
    function niceTop(value) {
        if (!(value > 0)) return 1;
        const third = value / 3;
        const power = Math.pow(10, Math.floor(Math.log10(third)));
        const step = [1, 1.5, 2, 2.5, 3, 4, 5, 6, 8, 10].filter(function (one) { return one * power >= third; })[0];
        return step * power * 3;
    }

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

    // One canvas per run, all over one time axis and one value axis. The crosshair is shared: moving the pointer over any
    // chart marks the same second on every one, which is what makes two runs' stalls comparable.
    function charts(runs, mode, metric) {
        const single = runs.length === 1;
        const box = single ? SINGLE_CHART_BOX : CHART_BOX;
        const series = runs.map(function (run) { return report.metricSeries(run.report, metric, mode); });
        let maxTime = 0;
        series.forEach(function (one) {
            const last = one.times.length > 0 ? one.times[one.times.length - 1] : 0;
            if (typeof last === 'number' && last > maxTime) maxTime = last;
        });
        const reach = report.chartReach(series, metric);
        const topFor = function (value) { return metric.unit === '%' ? 100 : niceTop(value); };
        let top = topFor(reach.typical);
        maxTime = maxTime > 0 ? maxTime : 1;
        let hoverSeconds = null;

        const readout = dom.el('div', { class: 'benchmarks__readout' });
        // Only a chart that leaves something out offers the choice.
        const rangeWords = dom.el('span');
        const rangeButton = dom.el('button', { class: 'benchmarks__mode', attrs: { type: 'button' } });
        const range = dom.el('div', { class: 'benchmarks__readout benchmarks__range' }, [rangeWords, rangeButton]);
        let whole = false;
        function describeRange() {
            const highest = numberText(reach.highest, metric.digits) + ' ' + metric.unit;
            dom.set(rangeWords, whole ? 'Showing everything, up to ' + highest + '.'
                : 'Peaks reach ' + highest + ' and are cut off at the top so the rest stays readable.');
            dom.set(rangeButton, whole ? 'Show the usual range' : 'Show full peaks');
        }
        rangeButton.addEventListener('click', function () {
            whole = !whole;
            top = topFor(whole ? reach.highest : reach.typical);
            describeRange();
            draw();
        });
        describeRange();
        dom.show(range, reach.highest > top);
        const canvases = [];

        function drawOne(entry, index) {
            const one = series[index];
            const canvas = entry.canvas;
            const width = canvas.clientWidth || 640;
            const dpr = window.devicePixelRatio || 1;
            canvas.width = Math.round(width * dpr);
            canvas.height = Math.round(box * dpr);
            const ctx = canvas.getContext('2d');
            if (!ctx) return;
            ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
            ctx.clearRect(0, 0, width, box);
            const plotWidth = width - AXIS.left - AXIS.right;
            const plotHeight = box - AXIS.top - AXIS.bottom;
            if (plotWidth <= 0 || plotHeight <= 0) return;
            const colour = runColour(index);
            const floor = AXIS.top + plotHeight;
            const xOf = function (seconds) { return AXIS.left + plotWidth * (seconds / maxTime); };
            const yOf = function (value) { return floor - plotHeight * (Math.min(value, top) / top); };

            // Three steps are what a chart of this height carries without turning into a table.
            ctx.strokeStyle = token('--border', '#262C38');
            ctx.lineWidth = 1;
            ctx.fillStyle = token('--text-muted', '#8D96A5');
            ctx.font = '11px ' + token('--font-sans', 'sans-serif');
            ctx.textAlign = 'right';
            for (let step = 0; step <= 3; step += 1) {
                const value = (top * step) / 3;
                const y = yOf(value);
                ctx.beginPath();
                ctx.moveTo(AXIS.left, y);
                ctx.lineTo(AXIS.left + plotWidth, y);
                ctx.stroke();
                ctx.fillText(top >= 30 ? String(Math.round(value)) : value.toFixed(top >= 3 ? 1 : 2), AXIS.left - 8, y + 4);
            }
            ctx.textAlign = 'center';
            const tickStep = Math.max(maxTime < 10 ? 1 : 5, Math.round(maxTime / 6));
            for (let seconds = 0; seconds <= maxTime; seconds += tickStep) {
                ctx.fillText(seconds + 's', xOf(seconds), box - 6);
            }

            // The curve, in pieces: a hole in the data is a gap and not a drop to zero.
            const pieces = [];
            let piece = null;
            for (let at = 0; at < one.values.length && at < one.times.length; at += 1) {
                if (one.values[at] === null || one.times[at] === null) {
                    piece = null;
                    continue;
                }
                if (piece === null) {
                    piece = [];
                    pieces.push(piece);
                }
                piece.push([xOf(one.times[at]), yOf(one.values[at])]);
            }
            const trace = function (points) {
                points.forEach(function (point, at) {
                    if (at === 0) ctx.moveTo(point[0], point[1]);
                    else ctx.lineTo(point[0], point[1]);
                });
            };
            ctx.fillStyle = colour;
            ctx.globalAlpha = 0.12;
            pieces.forEach(function (points) {
                ctx.beginPath();
                trace(points);
                ctx.lineTo(points[points.length - 1][0], floor);
                ctx.lineTo(points[0][0], floor);
                ctx.closePath();
                ctx.fill();
            });
            ctx.globalAlpha = 1;
            ctx.strokeStyle = colour;
            ctx.lineWidth = 1.5;
            ctx.beginPath();
            pieces.forEach(trace);
            ctx.stroke();

            if (hoverSeconds === null) return;
            const x = xOf(hoverSeconds);
            ctx.strokeStyle = token('--text', '#EDF0F5');
            ctx.lineWidth = 1;
            ctx.setLineDash([4, 4]);
            ctx.beginPath();
            ctx.moveTo(x, AXIS.top);
            ctx.lineTo(x, floor);
            ctx.stroke();
            ctx.setLineDash([]);
            const at = nearest(one.times, hoverSeconds);
            if (at < 0 || typeof one.values[at] !== 'number') return;
            ctx.fillStyle = colour;
            ctx.beginPath();
            ctx.arc(xOf(one.times[at]), yOf(one.values[at]), 4, 0, Math.PI * 2);
            ctx.fill();
            ctx.strokeStyle = token('--card', '#13161C');
            ctx.lineWidth = 2;
            ctx.stroke();
        }

        // One run has room for everything it recorded at that moment; several show the charted value of each.
        function drawReadout() {
            dom.clear(readout);
            if (hoverSeconds === null) {
                readout.appendChild(dom.el('span', { class: 'benchmarks__readout-hint', text: single
                    ? 'Hover the chart to read every value of that moment.'
                    : 'Hover a chart to read the same second on every run.' }));
                return;
            }
            if (single) {
                const times = series[0].times;
                const at = nearest(times, hoverSeconds);
                if (at < 0) return;
                readout.appendChild(dom.el('span', { text: numberText(times[at], 2) + ' s, frame ' + (at + 1) }));
                report.metrics.forEach(function (one) {
                    const value = report.metricSeries(runs[0].report, one, mode).values[at];
                    if (typeof value !== 'number') return;
                    readout.appendChild(dom.el('span', { class: 'benchmarks__readout-run' }, [
                        dom.el('span', { class: 'benchmarks__readout-hint', text: one.label }),
                        dom.el('strong', { text: numberText(value, one.digits) + ' ' + one.unit })
                    ]));
                });
                return;
            }
            readout.appendChild(dom.el('span', { text: hoverSeconds.toFixed(2) + ' s:' }));
            runs.forEach(function (run, index) {
                const at = nearest(series[index].times, hoverSeconds);
                const value = at >= 0 ? series[index].values[at] : null;
                const text = typeof value === 'number' ? numberText(value, metric.digits) + ' ' + metric.unit : fmt.DASH;
                readout.appendChild(dom.el('span', { class: 'benchmarks__readout-run' }, [
                    dom.el('span', { class: 'benchmarks__swatch', attrs: { 'data-colour': String(index) } }),
                    dom.el('span', { text: run.label + ': ' + text })
                ]));
            });
        }

        function draw() {
            canvases.forEach(drawOne);
            drawReadout();
        }

        function hoverFrom(clientX, canvas) {
            const rect = canvas.getBoundingClientRect();
            const plotWidth = rect.width - AXIS.left - AXIS.right;
            if (plotWidth <= 0) return null;
            const ratio = (clientX - rect.left - AXIS.left) / plotWidth;
            return ratio < 0 || ratio > 1 ? null : ratio * maxTime;
        }

        const list = dom.el('div', { class: 'benchmarks__charts' });
        runs.forEach(function (run, index) {
            const canvas = dom.el('canvas', {
                class: 'benchmarks__chart' + (single ? ' benchmarks__chart--single' : ''),
                attrs: { role: 'img', 'aria-label': run.label + ', ' + metric.label.toLowerCase() + ' over time' }
            });
            canvases.push({ canvas: canvas });
            canvas.addEventListener('mousemove', function (event) {
                hoverSeconds = hoverFrom(event.clientX, canvas);
                draw();
            });
            canvas.addEventListener('mouseleave', function () {
                hoverSeconds = null;
                draw();
            });
            list.appendChild(dom.el('figure', { class: 'benchmarks__figure' }, [
                canvas,
                dom.el('figcaption', { class: 'benchmarks__caption' }, [
                    dom.el('span', { class: 'benchmarks__swatch', attrs: { 'data-colour': String(index) } }),
                    dom.el('span', { text: run.label })
                ])
            ]));
        });
        return { root: dom.el('div', { class: 'benchmarks__chart-host' }, [list, range, readout]), draw: draw };
    }

    ce.benchmarksPanels = {
        statistics: statistics,
        sensors: sensors,
        chartMetrics: chartMetrics,
        charts: charts
    };
}(window.ce = window.ce || {}));
