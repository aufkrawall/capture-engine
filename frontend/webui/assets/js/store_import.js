// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Importing a settings document into js/store.js: the preview of a pasted text, the apply that confirms it and the way
// back. Nothing is written by the preview, which is why its revision is remembered and the apply that follows names it.
//
// The store hands over the few things an import needs of it (`access` below); the preview itself is kept here, because no
// other part of the store reads it.

(function (ce) {
    'use strict';

    const ROUTE = 'api/v1/settings/import_preview';

    function create(access) {
        let pending = null;

        // What the document would store and what the runtime objects to.
        async function previewImport(text) {
            const result = await ce.api.send('POST', ROUTE, { format: 'ini', text: text });
            if (!result.ok) {
                pending = null;
                return { ok: false, status: result.status, code: result.code, message: result.message };
            }
            const data = result.data && typeof result.data === 'object' ? result.data : {};
            const values = {};
            const profileKeys = [];
            const stored = data.values && typeof data.values === 'object' ? data.values : {};
            Object.keys(stored).forEach(function (key) {
                if (typeof stored[key] !== 'string') return;
                // "Profile.hots.Video.fps" belongs to a profile, and an apply carries one profile: keeping those out of
                // the global draft is what stops a profile's value from being written into the file's global section.
                if (key.toLowerCase().indexOf('profile.') === 0) {
                    profileKeys.push(key);
                    return;
                }
                values[access.canonical(key)] = stored[key];
            });
            pending = {
                revision: typeof data.revision === 'number' ? data.revision : access.revision(),
                values: values,
                diagnostics: Array.isArray(data.diagnostics) ? data.diagnostics : [],
                profileKeys: profileKeys
            };
            return {
                ok: true,
                revision: pending.revision,
                values: values,
                diagnostics: pending.diagnostics,
                profileKeys: profileKeys
            };
        }

        // Confirming an import travels through the apply the pages already use: the previewed values become the global
        // draft, the base revision is the one the preview answered, and the answer is the answer every apply gives - a
        // new revision, a 409 the apply bar turns into a question, or the diagnostics of a refusal.
        async function applyImport() {
            if (!pending) return { ok: false, empty: true };
            const imported = pending;
            const written = Object.keys(imported.values);
            if (written.length === 0) return { ok: false, empty: true };
            const draft = access.globalDraft();
            access.revision(imported.revision);
            written.forEach(function (key) {
                draft.set(key, imported.values[key]);
            });
            const result = await access.apply();
            if (result.ok) {
                pending = null;
                access.notify('import');
                return { ok: true, empty: result.empty === true, count: written.length, revision: result.revision };
            }
            // The revision a conflict reports is the base the next attempt needs; keeping it stops a second stale press.
            if (result.conflict && typeof result.revision === 'number') imported.revision = result.revision;
            return result;
        }

        // Dropping the preview takes back the entries the confirmation wrote into the global draft: they are exactly the
        // preview's values, a refusal or a conflict leaves them there, and the card sends the person here. An entry that
        // no longer holds the imported text was edited after the import and keeps it; a preview needs an empty draft
        // anyway. The refusal's sentences and the conflict's question describe that change set, so they go too.
        function discardImport() {
            if (!pending) return;
            const imported = pending;
            const draft = access.globalDraft();
            Object.keys(imported.values).forEach(function (key) {
                if (draft.get(key) === imported.values[key]) draft.delete(key);
            });
            pending = null;
            access.clearProblems();
            access.notify('edit');
        }

        return { previewImport: previewImport, applyImport: applyImport, discardImport: discardImport };
    }

    ce.storeImport = { create: create };
}(window.ce = window.ce || {}));
