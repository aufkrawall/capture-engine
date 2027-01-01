// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Loads the page again when a part of it did not arrive.
//
// The page is about sixty small files, each over a connection of its own. Windows now and then refuses to open one of them
// (net::ERR_NO_BUFFER_SPACE, seen once in some 300 loads), a browser does not ask for a script twice, and one missing
// module used to end the whole page in "could not load". Everything that did arrive is cached, so another load asks for
// little more than the missing file.
//
// This is the first file of the page and not deferred: only a listener that is already there hears a file fail. What was
// missing is kept for the tab (sessionStorage) until js/boot.js, on a page that works, tells Capture Engine's log. When
// the retries are used up and no module of the page is left to word it, the guard says so itself and forgets the count.

(function (ce) {
    'use strict';

    const KEY = 'ce-load-problem';
    const MAX_RELOADS = 3;
    const failed = [];
    let reloading = false;
    let reported = false;
    // Whether a module of the page called the exported recover: one that is alive words a failure itself, so the
    // guard stays quiet. Only the load listener below calls recover() without setting this.
    let asked = false;

    // The file alone: the path before it is the session's secret.
    function fileOf(url) {
        return String(url || '').split(/[?#]/)[0].split('/').pop();
    }

    function stored() {
        try {
            const value = JSON.parse(window.sessionStorage.getItem(KEY) || 'null');
            return value && typeof value.reloads === 'number' && Array.isArray(value.files) ? value : null;
        } catch (error) {
            return null;
        }
    }

    // True when the page is about to load again; false when nothing is missing or it was tried often enough.
    function recover() {
        if (reloading) return true;
        if (failed.length === 0 || reported) return false;
        const before = stored() || { reloads: 0, files: [] };
        if (before.reloads >= MAX_RELOADS) return false;
        try {
            window.sessionStorage.setItem(KEY, JSON.stringify({
                reloads: before.reloads + 1,
                files: before.files.concat(failed).slice(0, 8)
            }));
        } catch (error) {
            return false;  // without a count this could go on forever
        }
        reloading = true;
        window.location.reload();
        return true;
    }

    // What this and earlier loads missed, in one line; '' for nothing. It ends the attempts of this load and forgets
    // them, so a reload by hand starts to count anew.
    function takeReport() {
        reported = true;
        const value = stored();
        try {
            window.sessionStorage.removeItem(KEY);
        } catch (error) {
            // Nothing was stored either.
        }
        const files = (value ? value.files : []).concat(failed);
        return files.length === 0 ? '' : files.join(', ') + ' (reloads: ' + (value ? value.reloads : 0) + ')';
    }

    // The retries are used up and still no module of the page runs that could say so - boot.js itself may be one of
    // the missing files. The guard words it with the DOM alone, and forgets the count so a reload by hand starts to
    // count anew instead of inheriting an exhausted one.
    function giveUp() {
        const value = stored();
        try {
            window.sessionStorage.removeItem(KEY);
        } catch (error) {
            // Nothing was stored either.
        }
        const files = (value ? value.files : []).concat(failed);
        const notice = document.createElement('p');
        notice.id = 'load-problem';
        notice.setAttribute('role', 'alert');
        notice.textContent = 'Capture Engine could not load' +
            (files.length === 0 ? '' : ': ' + files.join(', ') + ' did not arrive') +
            '. Reload the page, or open it again from the tray icon.';
        const body = document.body || document.documentElement;
        body.insertBefore(notice, body.firstChild);
    }

    window.addEventListener('error', function (event) {
        const part = event.target;
        if (!part || (part.tagName !== 'SCRIPT' && !(part.tagName === 'LINK' && part.rel === 'stylesheet'))) return;
        failed.push(fileOf(part.src || part.href));
    }, true);
    // js/boot.js asks before it starts; this is for a boot.js or a stylesheet that is itself the missing file.
    window.addEventListener('load', function () {
        if (recover()) return;
        // Nothing reloaded and nothing was reported: with the retries used up and no module of the page alive to
        // word it, the guard says so itself.
        if (asked || failed.length === 0 || reported) return;
        const before = stored();
        if (!before || before.reloads < MAX_RELOADS) return;
        giveUp();
    });

    ce.loadGuard = {
        // boot.js calls this one before it starts; the call is what tells the guard that a module of the page is
        // alive to word a failure itself.
        recover: function () {
            asked = true;
            return recover();
        },
        takeReport: takeReport
    };
}(window.ce = window.ce || {}));
