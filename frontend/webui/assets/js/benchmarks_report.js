// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The benchmark report's own document format, read without a browser: the meta block a current report carries, the
// `const DATA = { ... }` literal every report carries, and the run model both feed.
//
// A report is standalone HTML that `hook/metrics/benchmark_html_report.cpp` writes next to the recordings. Its data is
// one JavaScript object literal - not JSON, because an old report predates the machine-readable header - so this file
// turns that literal into JSON itself: bare keys get quoted, and the `nan` and `inf` tokens a run that never measured a
// statistic used to print become `null`, because JSON has no such values and `JSON.parse` would refuse the document.
// Nothing here evaluates the report: no eval, no Function, no DOM. Every function is pure, which is what lets the asset
// test run this file under node over three fixtures (tools/tests/test_webui_assets.py).
//
// The meta block is the one a current report carries:
//   <script type="application/json" id="ce-benchmark-meta">{"graphicsApi":"DX12", ...}</script>
// Its text is escaped for the element (`\u003c` for a `<`), so its body is always JSON. A report written before that
// header existed has no such element and falls back to the literal.

(function (ce) {
    'use strict';

    // The element the report promises to carry its identity in (benchmark_html_report.cpp).
    const META_ID = 'id="ce-benchmark-meta"';
    const META_TYPE = 'application/json';
    // The literal the report's own script reads: `const DATA = { times: [...], ... }`.
    const DATA_MARKER = 'const DATA';
    // The six statistics a report holds per mode, and the series a chart is drawn from.
    const STAT_KEYS = Object.freeze(['avg', 'avgMs', 'onePct', 'zeroOnePct', 'max', 'min']);
    const SERIES_KEYS = Object.freeze(['times', 'presFps', 'dispFps', 'presMs', 'dispMs', 'cpu', 'cpuMax', 'gpu', 'ram',
        'vram', 'cpuTemp', 'gpuTemp', 'cpuPower', 'gpuPower', 'gpuFan', 'cpuClock', 'gpuClock', 'gpuMemClock',
        'gpuVoltage', 'gpuHotspot', 'gpuMemTemp']);
    const MODES = Object.freeze(['pres', 'disp']);
    const MODE_LABELS = Object.freeze({ pres: 'Presentation', disp: 'Display cadence' });
    // The names a report's file is built from: <profile>_YYYY-MM-DD_HH-MM-SS.html.
    const STAMP = /(\d{4})-(\d{2})-(\d{2})_(\d{2})-(\d{2})-(\d{2})/;
    // A key may only start after `{` or `,`; a colon right after the identifier is what marks it as one.
    const BARE_KEY = /([{,]\s*)([A-Za-z_$][A-Za-z0-9_$]*)(\s*:)/g;
    // A quoted run inside the literal, kept apart so a `, key:` in a string can never look like a key.
    const QUOTED = /("(?:[^"\\]|\\.)*")/g;
    // The tokens JSON has no value for: what a non-finite double printed before the report wrote `null` itself.
    const NON_FINITE_TOKEN = /-?(?:nan|inf|infinity)\b/gi;

    function isObject(value) {
        return value !== null && typeof value === 'object' && !Array.isArray(value);
    }

    function finiteOrNull(value) {
        return typeof value === 'number' && isFinite(value) ? value : null;
    }

    function parseObject(json) {
        if (typeof json !== 'string' || json === '') return null;
        let value = null;
        try {
            value = JSON.parse(json);
        } catch (error) {
            return null;
        }
        return isObject(value) ? value : null;
    }

    // The body of the meta element, or null for a report written before it existed. The element is found by its id and
    // its type, because its type is what tells the browser not to run it.
    function extractMeta(text) {
        const source = typeof text === 'string' ? text : '';
        let at = source.indexOf('<script');
        while (at >= 0) {
            const close = source.indexOf('>', at);
            if (close < 0) return null;
            const tag = source.slice(at, close + 1);
            if (tag.indexOf(META_ID) >= 0 && tag.indexOf(META_TYPE) >= 0) {
                const bodyEnd = source.indexOf('</script', close + 1);
                if (bodyEnd < 0) return null;
                return parseObject(source.slice(close + 1, bodyEnd));
            }
            at = source.indexOf('<script', close + 1);
        }
        return null;
    }

    // The `const DATA = { ... }` literal, braces balanced and strings skipped, or "" when the document has none.
    function extractDataLiteral(text) {
        const source = typeof text === 'string' ? text : '';
        const marker = source.indexOf(DATA_MARKER);
        if (marker < 0) return '';
        const open = source.indexOf('{', marker + DATA_MARKER.length);
        if (open < 0) return '';
        let depth = 0;
        let quote = '';
        for (let index = open; index < source.length; index += 1) {
            const character = source.charAt(index);
            if (quote !== '') {
                if (character === '\\') {
                    index += 1;
                } else if (character === quote) {
                    quote = '';
                }
                continue;
            }
            if (character === '"' || character === "'") {
                quote = character;
                continue;
            }
            if (character === '{') {
                depth += 1;
            } else if (character === '}') {
                depth -= 1;
                if (depth === 0) return source.slice(open, index + 1);
            }
        }
        return '';
    }

    // The literal as JSON text: a bare key gets quotes, and a `nan` or an `inf` becomes the null a consumer of a
    // never-measured value already handles. Both rewrites run outside strings only, so a value's own text is untouched.
    function literalToJson(literal) {
        if (typeof literal !== 'string' || literal === '') return '';
        const parts = literal.split(QUOTED);
        for (let index = 0; index < parts.length; index += 2) {
            parts[index] = parts[index].replace(BARE_KEY, function (match, before, key, after) {
                return before + '"' + key + '"' + after;
            }).replace(NON_FINITE_TOKEN, 'null');
        }
        return parts.join('');
    }

    // The report's data object, or null when the document carries no literal this reader can parse.
    function extractData(text) {
        return parseObject(literalToJson(extractDataLiteral(text)));
    }

    // One report, as the page holds it: `ok` false only when the document carries neither a header nor a literal, so a
    // report whose data is damaged still lists under its file name and says its numbers are missing.
    function parseReport(text) {
        const source = typeof text === 'string' ? text : '';
        const meta = extractMeta(source);
        const data = extractData(source);
        if (meta === null && data === null) return { ok: false, reason: 'unreadable' };
        return { ok: true, meta: meta || {}, data: data || {}, hardware: extractHardware(source), legacy: meta === null };
    }

    // The machine of the run, from the badges every report shows at its top: the only place that names it. The names a
    // report prints while it knew none say nothing.
    const BADGE = /<div class="badge">(CPU|GPU|RAM|VRAM): ([^<]*)<\/div>/g;
    const UNKNOWN_HARDWARE = ['', 'System CPU', 'System GPU', '0.0 GB'];
    function extractHardware(text) {
        const found = [];
        let match = BADGE.exec(text);
        while (match !== null) {
            const words = match[2].trim();
            if (UNKNOWN_HARDWARE.indexOf(words) < 0) found.push({ key: match[1], label: match[1], text: words });
            match = BADGE.exec(text);
        }
        return found;
    }

    // Everything a report recorded per frame, in the order the pages offer it: `key` is the report's own column, and the
    // two frame columns follow the mode. A sensor whose column is nothing but zeros was never read.
    const METRICS = Object.freeze([
        { key: 'fps', label: 'Frame rate', unit: 'fps', digits: 1, frame: true },
        { key: 'ms', label: 'Frame time', unit: 'ms', digits: 2, frame: true },
        { key: 'gpu', label: 'Graphics card load', unit: '%', digits: 1 },
        { key: 'gpuClock', label: 'Graphics core clock', unit: 'MHz', digits: 0 },
        { key: 'gpuMemClock', label: 'Graphics memory clock', unit: 'MHz', digits: 0 },
        { key: 'gpuTemp', label: 'Graphics card temperature', unit: '\u00b0C', digits: 0 },
        { key: 'gpuHotspot', label: 'Graphics card hotspot', unit: '\u00b0C', digits: 0 },
        { key: 'gpuMemTemp', label: 'Video memory temperature', unit: '\u00b0C', digits: 0 },
        { key: 'gpuPower', label: 'Graphics card power', unit: 'W', digits: 0 },
        { key: 'gpuVoltage', label: 'Graphics core voltage', unit: 'V', digits: 3 },
        { key: 'gpuFan', label: 'Graphics card fan', unit: 'rpm', digits: 0 },
        { key: 'vram', label: 'Video memory', unit: 'GB', digits: 2 },
        { key: 'cpu', label: 'Processor load', unit: '%', digits: 1 },
        { key: 'cpuMax', label: 'Busiest processor core', unit: '%', digits: 1 },
        { key: 'cpuClock', label: 'Processor clock', unit: 'MHz', digits: 0 },
        { key: 'cpuTemp', label: 'Processor temperature', unit: '\u00b0C', digits: 0 },
        { key: 'cpuPower', label: 'Processor power', unit: 'W', digits: 0 },
        { key: 'ram', label: 'Memory', unit: 'GB', digits: 2 }
    ].map(Object.freeze));

    // One metric of one run over time: the time axis and the values, null where a frame has none.
    function metricSeries(report, metric, mode) {
        const series = seriesFor(report, mode);
        if (metric.frame) return { times: series.times, values: series[metric.key] };
        const data = report && isObject(report.data) ? report.data : {};
        const values = numbersOf(data[metric.key]);
        return { times: series.times, values: values.some(function (value) { return value !== null && value !== 0; }) ? values : [] };
    }

    // The average, the highest and the lowest value of one series, or null for one nobody measured.
    function summaryOf(values) {
        let count = 0;
        let sum = 0;
        let max = -Infinity;
        let min = Infinity;
        values.forEach(function (value) {
            if (value === null) return;
            count += 1;
            sum += value;
            if (value > max) max = value;
            if (value < min) min = value;
        });
        return count === 0 ? null : { avg: sum / count, max: max, min: min };
    }

    // How long the run was and how many frames it holds: "60.0 s", "7,213 frames".
    function lengthOf(report) {
        const times = seriesFor(report, 'pres').times;
        const last = times.length === 0 ? null : times[times.length - 1];
        return { seconds: last, frames: times.length };
    }

    function numbersOf(value) {
        if (!Array.isArray(value)) return [];
        return value.map(finiteOrNull);
    }

    // The six statistics of one mode, each a number or null when the report measured nothing (a NaN statistic is
    // written as null, and an old report's bare `nan` reads back as one).
    function statsFor(report, mode) {
        const stats = report && isObject(report.data) && isObject(report.data.stats) ? report.data.stats[mode] : null;
        const values = {};
        STAT_KEYS.forEach(function (key) {
            values[key] = isObject(stats) ? finiteOrNull(stats[key]) : null;
        });
        // A report whose run held an untimed frame (seriesFor) names 0 as its maximum: the frames that were timed know it.
        if (values.max === 0) {
            const measured = summaryOf(seriesFor(report, mode).fps);
            values.max = measured === null ? null : measured.max;
        }
        return values;
    }

    // The series one mode plots: the time axis and its frame rate and frame time. A value the report did not measure is
    // null, and the chart skips it rather than drawing it as zero. A frame nobody could time - a game's first one - was
    // written as 0.00 ms and a million frames per second by reports up to 0.1.7675; it is a null here like today's.
    function seriesFor(report, mode) {
        const data = report && isObject(report.data) ? report.data : {};
        const ms = numbersOf(mode === 'disp' ? data.dispMs : data.presMs);
        const timed = function (value, at) { return ms[at] === 0 ? null : value; };
        return {
            times: numbersOf(data.times),
            fps: numbersOf(mode === 'disp' ? data.dispFps : data.presFps).map(timed),
            ms: ms.map(timed)
        };
    }

    // The highest value a chart of these series has to reach, and the highest they hold. One loading stall of half a
    // second would press every other frame of a run flat onto the axis, so a chart of frames reaches four times the
    // median, and what lies above runs along its top.
    const CHART_MEDIANS = 4;
    function chartReach(series, metric) {
        const values = [].concat.apply([], series.map(function (one) { return one.values; })).filter(function (value) {
            return value !== null;
        }).sort(function (a, b) { return a - b; });
        if (values.length === 0) return { typical: 0, highest: 0 };
        const highest = values[values.length - 1];
        const limit = values[Math.floor(values.length / 2)] * CHART_MEDIANS;
        return { typical: metric.frame === true && limit > 0 ? Math.min(highest, limit) : highest, highest: highest };
    }

    // The moment the report was recorded, from its own file name: "2026-12-01 10:00:00", or "" for a name that carries
    // no stamp. The name is the writer's, so its order is the time's order.
    function recordedOf(name) {
        const match = STAMP.exec(typeof name === 'string' ? name : '');
        if (!match) return '';
        return match[1] + '-' + match[2] + '-' + match[3] + ' ' + match[4] + ':' + match[5] + ':' + match[6];
    }

    // What a person calls one run: the profile the report was recorded under, or the file's name without its stamp.
    function labelOf(report, name) {
        const profile = report && isObject(report.meta) && typeof report.meta.profile === 'string' ? report.meta.profile : '';
        if (profile !== '') return profile;
        const stem = String(typeof name === 'string' ? name : '').replace(/\.html$/i, '');
        const at = stem.search(STAMP);
        if (at > 0) return stem.slice(0, at - 1);
        return stem;
    }

    // The header's facts in the order a person reads them. A report written before the header existed has none, which
    // is what `legacy` says and what the page words.
    function metaFields(report) {
        const meta = report && isObject(report.meta) ? report.meta : {};
        const fields = [];
        if (typeof meta.graphicsApi === 'string' && meta.graphicsApi !== '') {
            fields.push({ key: 'api', label: 'API', text: meta.graphicsApi });
        }
        if (isObject(meta.frameGeneration)) {
            const kind = typeof meta.frameGeneration.kind === 'string' ? meta.frameGeneration.kind : '';
            const factor = finiteOrNull(meta.frameGeneration.factor);
            const on = kind !== '' && kind.toLowerCase() !== 'none';
            const text = on ? kind + (factor !== null && factor > 1 ? ' x' + factor : '') : 'Off';
            fields.push({ key: 'frameGeneration', label: 'Frame generation', text: text });
        }
        if (isObject(meta.resolution)) {
            const width = finiteOrNull(meta.resolution.width);
            const height = finiteOrNull(meta.resolution.height);
            if (width !== null && height !== null && width > 0 && height > 0) {
                fields.push({ key: 'resolution', label: 'Resolution', text: width + 'x' + height });
            }
        }
        if (typeof meta.productVersion === 'string' && meta.productVersion !== '') {
            fields.push({ key: 'productVersion', label: 'Version', text: meta.productVersion });
        }
        if (typeof meta.profile === 'string' && meta.profile !== '') {
            fields.push({ key: 'profile', label: 'Profile', text: meta.profile });
        }
        return fields;
    }

    // Two values of one statistic, as the difference a person compares: the absolute one and the percentage of the
    // baseline. Null when either side was never measured, or when a percentage of zero would divide by nothing.
    function deltaOf(baseline, value) {
        const base = finiteOrNull(baseline);
        const other = finiteOrNull(value);
        if (base === null || other === null || base === 0) return null;
        return { abs: other - base, pct: ((other - base) / Math.abs(base)) * 100 };
    }

    // The labels a statistic is shown under, in the report's own words.
    const STAT_LABELS = Object.freeze({
        avg: 'Average',
        avgMs: 'Average frame time',
        onePct: '1% low',
        zeroOnePct: '0.1% low',
        max: 'Maximum',
        min: 'Minimum'
    });
    const STAT_UNITS = Object.freeze({
        avg: 'fps',
        avgMs: 'ms',
        onePct: 'fps',
        zeroOnePct: 'fps',
        max: 'fps',
        min: 'fps'
    });

    function csvField(value) {
        const text = value === null || value === undefined ? '' : String(value);
        if (text.indexOf('"') < 0 && text.indexOf(',') < 0 && text.indexOf('\n') < 0 && text.indexOf('\r') < 0) return text;
        return '"' + text.replace(/"/g, '""') + '"';
    }

    // One CSV row per run: what the run was, and its six statistics for the mode on screen. A statistic nobody measured
    // is an empty cell, which is what a spreadsheet reads as "no value" rather than as zero.
    function toCsv(runs, mode) {
        const list = Array.isArray(runs) ? runs : [];
        const rows = [['Run', 'Recorded', 'API', 'Frame generation', 'Resolution', 'Version', 'Profile', 'Mode']
            .concat(STAT_KEYS.map(function (key) {
                return STAT_LABELS[key] + (STAT_UNITS[key] ? ' (' + STAT_UNITS[key] + ')' : '');
            }))];
        list.forEach(function (run) {
            const report = run && run.report ? run.report : { meta: {}, data: {} };
            const stats = statsFor(report, mode);
            const facts = metaFields(report);
            const field = function (key) {
                const found = facts.filter(function (entry) {
                    return entry.key === key;
                });
                return found.length === 0 ? '' : found[0].text;
            };
            const row = [run.label, run.recorded, field('api'), field('frameGeneration'), field('resolution'),
                field('productVersion'), field('profile'), MODE_LABELS[mode] || mode];
            STAT_KEYS.forEach(function (key) {
                row.push(stats[key] === null ? '' : stats[key]);
            });
            rows.push(row);
        });
        return rows.map(function (row) {
            return row.map(csvField).join(',');
        }).join('\r\n') + '\r\n';
    }

    // The same runs as one JSON document, with the series the page drew: an export a person can process elsewhere, and
    // one this page's own extractor reads back.
    function toJson(runs, mode, exportedAt) {
        const list = Array.isArray(runs) ? runs : [];
        return JSON.stringify({
            format: 'ce-benchmark-export/1',
            exportedAt: typeof exportedAt === 'string' ? exportedAt : '',
            mode: mode || 'pres',
            runs: list.map(function (run) {
                const report = run && run.report ? run.report : { meta: {}, data: {}, legacy: true };
                const series = seriesFor(report, mode);
                return {
                    name: run.name,
                    label: run.label,
                    recorded: run.recorded,
                    legacy: Boolean(report.legacy),
                    meta: report.meta,
                    stats: statsFor(report, mode),
                    series: { times: series.times, fps: series.fps, ms: series.ms }
                };
            })
        });
    }

    ce.benchmarksReport = {
        parse: parseReport,
        extractMeta: extractMeta,
        extractData: extractData,
        extractDataLiteral: extractDataLiteral,
        literalToJson: literalToJson,
        statsFor: statsFor,
        seriesFor: seriesFor,
        recordedOf: recordedOf,
        labelOf: labelOf,
        metaFields: metaFields,
        metrics: METRICS,
        metricSeries: metricSeries,
        chartReach: chartReach,
        summaryOf: summaryOf,
        lengthOf: lengthOf,
        deltaOf: deltaOf,
        toCsv: toCsv,
        toJson: toJson,
        statKeys: STAT_KEYS,
        seriesKeys: SERIES_KEYS,
        statLabels: STAT_LABELS,
        statUnits: STAT_UNITS,
        modeLabels: MODE_LABELS,
        modes: MODES
    };
}(window.ce = window.ce || {}));
