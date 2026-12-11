// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Library's day groups: when a file was made, and the day heading it is shown under.
//
// A file's time is the capture time the runtime wrote into its name (`capturedMs`) and, for a name without one, the
// last write time the agent's listing reported (`modifiedMs`, frontend/webui/webui_library_api.h). Days are the
// person's own calendar days in the browser's time zone, newest first; a file with neither time goes under one last
// "Undated" heading rather than being guessed into a day.

(function (ce) {
    'use strict';

    const DAY_MS = 24 * 60 * 60 * 1000;
    const UNDATED = 'undated';
    // The page's own language, not the browser's: a German Windows must not put "Montag" over an English page.
    const LOCALE = 'en-US';

    function finite(value) {
        return typeof value === 'number' && Number.isFinite(value) && value > 0 ? value : null;
    }

    // The moment the file stands for: its capture when the name carries one, else when it was last written.
    function timeOf(item) {
        if (!item || typeof item !== 'object') return null;
        const captured = finite(item.capturedMs);
        return captured !== null ? captured : finite(item.modifiedMs);
    }

    function dayKey(ms) {
        const when = new Date(ms);
        return when.getFullYear() * 10000 + (when.getMonth() + 1) * 100 + when.getDate();
    }

    function startOfDay(ms) {
        const when = new Date(ms);
        return new Date(when.getFullYear(), when.getMonth(), when.getDate()).getTime();
    }

    // "Today", "Yesterday", a weekday for the rest of the last week, and a date (with the year only when it is not this
    // one's) before that.
    function dayLabel(ms, now) {
        const days = Math.round((startOfDay(now) - startOfDay(ms)) / DAY_MS);
        if (days === 0) return 'Today';
        if (days === 1) return 'Yesterday';
        const when = new Date(ms);
        if (days > 1 && days < 7) return when.toLocaleDateString(LOCALE, { weekday: 'long' });
        const options = { weekday: 'short', day: 'numeric', month: 'long' };
        if (when.getFullYear() !== new Date(now).getFullYear()) options.year = 'numeric';
        return when.toLocaleDateString(LOCALE, options);
    }

    // The items in day groups, newest day first and newest file first inside a day. Items with one time keep the
    // listing's own order among themselves, so a refresh does not shuffle them.
    function group(items, now) {
        const reference = finite(now) !== null ? now : Date.now();
        const dated = [];
        const undated = [];
        (Array.isArray(items) ? items : []).forEach(function (item, index) {
            const ms = timeOf(item);
            if (ms === null) undated.push(item);
            else dated.push({ item: item, ms: ms, index: index });
        });
        dated.sort(function (left, right) {
            return left.ms !== right.ms ? right.ms - left.ms : left.index - right.index;
        });
        const groups = [];
        dated.forEach(function (entry) {
            const key = String(dayKey(entry.ms));
            const last = groups[groups.length - 1];
            if (last && last.key === key) {
                last.items.push(entry.item);
                return;
            }
            groups.push({ key: key, label: dayLabel(entry.ms, reference), items: [entry.item] });
        });
        if (undated.length > 0) groups.push({ key: UNDATED, label: 'Undated', items: undated });
        return groups;
    }

    ce.libraryDays = {
        timeOf: timeOf,
        group: group
    };
}(window.ce = window.ce || {}));
