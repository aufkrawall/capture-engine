// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Every unsaved edit of the page, whichever settings it belongs to: the global ones and each game profile's. The apply
// bar counts, shows, saves and discards them as one, so an edit made in one profile cannot be left behind unseen when
// the page moves on to another.
//
// The apply contract carries one scope (js/store.js), so saving sends one request after the other, the scope on screen
// first. Each is complete in itself: when one is refused, the ones before it are saved and the rest stay on the page.

(function (ce) {
    'use strict';

    // [{ scope, key, kind: 'set'|'removed', text, was }], the scope on screen first.
    function lines() {
        const all = [];
        ce.store.dirtyScopes().forEach(function (scope) {
            ce.store.at(scope).diff().forEach(function (line) {
                all.push(Object.assign({ scope: scope }, line));
            });
        });
        return all;
    }

    // The sentence the bar opens with. Edits of another scope than the one on screen are named, because nothing else on
    // the page shows them.
    function summary() {
        const all = lines();
        if (all.length === 0) return 'No unsaved changes.';
        const elsewhere = all.filter(function (line) { return line.scope !== ce.store.scope(); });
        const scopes = Array.from(new Set(elsewhere.map(function (line) { return line.scope; })));
        const total = all.length + (all.length === 1 ? ' unsaved change' : ' unsaved changes');
        if (scopes.length === 0) return total + '.';
        const where = scopes.length > 1 ? 'other profiles' : scopes[0] === 'global' ? 'the global settings' : scopes[0];
        return total + (elsewhere.length === all.length ? ' in ' + where + '.'
            : ', ' + elsewhere.length + ' of them in ' + where + '.');
    }

    // The answer of the last request, or of the one that was refused.
    async function apply() {
        let result = { ok: true, empty: true };
        const scopes = ce.store.dirtyScopes();
        for (let index = 0; index < scopes.length; index += 1) {
            result = await ce.store.apply({ scope: scopes[index] });
            if (!result.ok) return result;
        }
        return result;
    }

    // A conflict belongs to one scope; once that one is saved over it, the others follow as usual.
    async function keepMine() {
        const result = await ce.store.keepMine();
        return result.ok && ce.store.dirtyScopes().length !== 0 ? apply() : result;
    }

    function discard() {
        ce.store.dirtyScopes().forEach(function (scope) {
            ce.store.at(scope).resetAll();
        });
    }

    ce.pendingChanges = {
        lines: lines,
        summary: summary,
        apply: apply,
        keepMine: keepMine,
        discard: discard
    };
}(window.ce = window.ce || {}));
