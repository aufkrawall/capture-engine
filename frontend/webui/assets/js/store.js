// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The settings editor's state: the layout document, the runtime's schema, the stored snapshot, the draft, and the
// apply that turns the draft into settings.
//
// The wire shapes are the ones frontend/webui/webui_settings_api.h fixes, and every key is the settings file's spelling
// ("Overlay.position"). The layout says where a key appears and under which widget, the schema says what it means
// (bounds, enum values, flags), the snapshot says what is stored and what it resolves to; a key the schema does not
// describe yet still renders, because the layout carries the widget and the words, so a page never goes blank.
//
// The draft is per scope, not per row: one edit map and one removed set for the global settings and one of each for
// every profile, plus the base revision every draft was taken against - which is exactly what the apply contract
// takes (`profile`, `values`, `removed`). A conflict (409) therefore has one meaning - the settings moved - and the
// apply bar asks whether to reload or to keep the draft.

(function (ce) {
    'use strict';

    const GLOBAL_SCOPE = 'global';
    // The section the settings file keeps a profile in, so the prefix a stored address of one carries.
    const PROFILE_PREFIX = 'profile.';
    // The schema flag a value must never be exported or logged with; spelled as config_schema.cpp emits it.
    const SECRET_FLAG = 'secret';
    const PREVIEW_MS = 200;
    const ROUTES = {
        layout: 'layout/settings_layout.json',
        schema: 'api/v1/settings/schema',
        snapshot: 'api/v1/settings/snapshot',
        draft: 'api/v1/settings/draft',
        apply: 'api/v1/settings/apply',
        importPreview: 'api/v1/settings/import_preview',
        paths: 'api/v1/settings/paths',
        pickFolder: 'api/v1/settings/pick_folder'
    };
    const WIDGETS = ['segmented', 'toggle', 'select', 'number', 'text', 'path', 'hotkey', 'list', 'matrix', 'ladder'];

    let layout = null;
    let layoutProblem = '';
    let rowIndex = new Map();
    let schema = new Map();
    let schemaSpelling = new Map();
    let schemaLoaded = false;
    let snapshot = null;
    let effectiveIndex = new Map();
    let storedIndex = new Map();
    let paths = null;
    let pendingImport = null;
    let loadMessage = '';
    let ready = false;

    let scope = GLOBAL_SCOPE;
    let revision = 0;
    // One draft per scope, because the apply contract carries a profile: an edit made while Global is selected must
    // never travel into a profile the user did not edit there, and the reverse holds too.
    const drafts = new Map();
    const removals = new Map();
    let draft = draftOf(GLOBAL_SCOPE);
    let removed = removedOf(GLOBAL_SCOPE);
    let diagnostics = new Map();
    let conflict = null;
    let previewTimer = 0;
    let previewInFlight = false;
    let previewAgain = false;
    let applying = false;

    const listeners = new Set();

    function subscribe(handler) {
        if (typeof handler !== 'function') return function off() {};
        listeners.add(handler);
        return function off() {
            listeners.delete(handler);
        };
    }

    function notify(kind) {
        listeners.forEach(function (handler) {
            try {
                handler(kind);
            } catch (error) {
                // One view must never stop the others from updating.
            }
        });
    }

    function folded(key) {
        return typeof key === 'string' ? key.toLowerCase() : '';
    }

    function hasOwn(object, key) {
        return Object.prototype.hasOwnProperty.call(object, key);
    }

    // The spelling the server uses for a key, whichever way the caller wrote it.
    function canonical(key) {
        const name = folded(key);
        return schemaSpelling.has(name) ? schemaSpelling.get(name) : key;
    }

    // Layout ------------------------------------------------------------------------------------------------

    // The server validates the same document before it is packed, so this is a safety net rather than the rule: a
    // malformed entry is dropped instead of taking the page down with it.
    function parseLayout(document) {
        if (!document || !Array.isArray(document.pages)) return null;
        const pages = [];
        // The row of any key the pages place, so a card that is not itself a row (the backup card) can name a setting
        // with the words the rest of the page uses.
        const placed = new Map();
        document.pages.forEach(function (rawPage) {
            if (!rawPage || typeof rawPage.id !== 'string' || !Array.isArray(rawPage.tabs)) return;
            const tabs = [];
            rawPage.tabs.forEach(function (rawTab) {
                if (!rawTab || typeof rawTab.id !== 'string' || !Array.isArray(rawTab.cards)) return;
                const cards = [];
                rawTab.cards.forEach(function (rawCard) {
                    if (!rawCard || typeof rawCard.id !== 'string') return;
                    const rows = [];
                    (Array.isArray(rawCard.rows) ? rawCard.rows : []).forEach(function (rawRow) {
                        if (!rawRow || typeof rawRow.key !== 'string' || typeof rawRow.label !== 'string') return;
                        if (WIDGETS.indexOf(rawRow.widget) < 0) return;
                        const row = {
                            key: rawRow.key,
                            expert: rawRow.tier === 'expert',
                            widget: rawRow.widget,
                            label: rawRow.label,
                            help: typeof rawRow.help === 'string' ? rawRow.help : '',
                            unit: typeof rawRow.unit === 'string' ? rawRow.unit : '',
                            value_labels: rawRow.value_labels && typeof rawRow.value_labels === 'object'
                                ? rawRow.value_labels
                                : {}
                        };
                        rows.push(row);
                        placed.set(folded(row.key), row);
                    });
                    cards.push({
                        id: rawCard.id,
                        title: typeof rawCard.title === 'string' ? rawCard.title : '',
                        source: typeof rawCard.source === 'string' ? rawCard.source : '',
                        rows: rows
                    });
                });
                tabs.push({
                    id: rawTab.id,
                    label: typeof rawTab.label === 'string' ? rawTab.label : rawTab.id,
                    cards: cards
                });
            });
            pages.push({
                id: rawPage.id,
                label: typeof rawPage.label === 'string' ? rawPage.label : rawPage.id,
                icon: typeof rawPage.icon === 'string' ? rawPage.icon : 'settings',
                tabs: tabs
            });
        });
        const hidden = [];
        (Array.isArray(document.hidden) ? document.hidden : []).forEach(function (entry) {
            if (entry && typeof entry.key === 'string') {
                hidden.push({ key: entry.key, reason: typeof entry.reason === 'string' ? entry.reason : '' });
            }
        });
        rowIndex = placed;
        return { pages: pages, hidden: hidden };
    }

    // The row the pages place a key under, or null for a key no page shows.
    function rowFor(key) {
        return rowIndex.get(folded(key)) || null;
    }

    // What a person calls a key; one no page places keeps the file's spelling, so an unwritten name stays recognisable.
    function labelFor(key) {
        const row = rowFor(key);
        return row && row.label !== '' ? row.label : key;
    }

    // Schema ------------------------------------------------------------------------------------------------

    function indexSchema(document) {
        schema = new Map();
        schemaSpelling = new Map();
        const entries = document && Array.isArray(document.schema) ? document.schema : [];
        entries.forEach(function (entry) {
            if (!entry || typeof entry.section !== 'string' || typeof entry.key !== 'string') return;
            const key = entry.section === '' ? entry.key : entry.section + '.' + entry.key;
            schema.set(folded(key), {
                key: key,
                type: typeof entry.type === 'string' ? entry.type : 'string',
                default: typeof entry.default === 'string' ? entry.default : '',
                min: typeof entry.min === 'string' ? entry.min : '',
                max: typeof entry.max === 'string' ? entry.max : '',
                values: Array.isArray(entry.values) ? entry.values : [],
                flags: Array.isArray(entry.flags) ? entry.flags : [],
                depends_on: entry.depends_on && typeof entry.depends_on.key === 'string' ? entry.depends_on : null
            });
            schemaSpelling.set(folded(key), key);
        });
        schemaLoaded = schema.size !== 0;
    }

    // The snapshot spells a profile's entry "Profile.hots.Video.encoder" (or "Profile.hots.process" for a setting of
    // the profile itself) while the schema describes the setting: the profile part comes off before the lookup, or the
    // address names no schema key and its flags - a secret's among them - are never found.
    function entry(address) {
        const name = folded(address);
        if (schema.has(name)) return schema.get(name);
        if (name.indexOf(PROFILE_PREFIX) !== 0) return null;
        const rest = name.slice(PROFILE_PREFIX.length);
        const dot = rest.indexOf('.');
        if (dot < 0) return null;
        const setting = rest.slice(dot + 1);
        return schema.get(PROFILE_PREFIX + '*.' + setting) || schema.get(setting) || null;
    }

    // The flags of a stored address. A profile address the schema cannot classify fails CLOSED: a profile name may
    // contain a dot, and a miss must never read as "safe to export" - over-excluding is recoverable, leaking is not.
    function flags(address) {
        const known = entry(address);
        if (known) return known.flags;
        return folded(address).indexOf(PROFILE_PREFIX) === 0 ? [SECRET_FLAG] : [];
    }

    // Snapshot ----------------------------------------------------------------------------------------------

    function indexSnapshot(document) {
        snapshot = document && typeof document === 'object' ? document : null;
        effectiveIndex = new Map();
        storedIndex = new Map();
        if (!snapshot) return;
        const values = snapshot.values && typeof snapshot.values === 'object' ? snapshot.values : {};
        Object.keys(values).forEach(function (key) {
            if (typeof values[key] === 'string') storedIndex.set(GLOBAL_SCOPE + '\u0000' + folded(key), values[key]);
        });
        const profiles = Array.isArray(snapshot.profiles) ? snapshot.profiles : [];
        profiles.forEach(function (profile) {
            if (!profile || typeof profile.name !== 'string' || !profile.overrides) return;
            Object.keys(profile.overrides).forEach(function (key) {
                if (typeof profile.overrides[key] === 'string') {
                    storedIndex.set(folded(profile.name) + '\u0000' + folded(key), profile.overrides[key]);
                }
            });
        });
        const effective = snapshot.effective && typeof snapshot.effective === 'object' ? snapshot.effective : {};
        Object.keys(effective).forEach(function (name) {
            const rows = new Map();
            const scopeRows = effective[name];
            if (scopeRows && typeof scopeRows === 'object') {
                Object.keys(scopeRows).forEach(function (key) {
                    const reading = scopeRows[key];
                    if (reading && typeof reading.value === 'string') {
                        rows.set(folded(key), {
                            value: reading.value,
                            origin: typeof reading.origin === 'string' ? reading.origin : 'default'
                        });
                    }
                });
            }
            effectiveIndex.set(folded(name), rows);
        });
        if (typeof snapshot.revision === 'number') revision = snapshot.revision;
    }

    function storedValue(key) {
        const found = storedIndex.get(folded(scope) + '\u0000' + folded(key));
        return typeof found === 'string' ? found : null;
    }

    // The global settings' stored text, whichever scope the page shows. A backup and an import are about the settings
    // file rather than about the scope on screen, and a profile's override must never answer for the file itself.
    function globalStored(key) {
        const found = storedIndex.get(GLOBAL_SCOPE + '\u0000' + folded(key));
        return typeof found === 'string' ? found : null;
    }

    // The keys the settings file stores for the global settings, in the file's order: what a backup can write. A key
    // taking its default is not in the file, so it is not part of the document either.
    function storedKeys() {
        const keys = [];
        const values = snapshot && snapshot.values && typeof snapshot.values === 'object' ? snapshot.values : {};
        Object.keys(values).forEach(function (key) {
            if (typeof values[key] === 'string') keys.push(key);
        });
        return keys;
    }

    // A profile's map holds the schema default of every key it may override, so an entry that is still a default means
    // the profile does not name the key: the loader takes the global value then, and so does this.
    function effectiveValue(key) {
        const name = folded(key);
        const rows = effectiveIndex.get(folded(scope));
        const own = rows && rows.get(name) ? rows.get(name) : null;
        if (own && (scope === GLOBAL_SCOPE || own.origin !== 'default')) return own;
        const shared = effectiveIndex.get(GLOBAL_SCOPE);
        const global = scope !== GLOBAL_SCOPE && shared && shared.get(name) ? shared.get(name) : null;
        return global || own;
    }

    function scopes() {
        const list = [{ name: GLOBAL_SCOPE, label: 'Global' }];
        const profiles = snapshot && Array.isArray(snapshot.profiles) ? snapshot.profiles : [];
        profiles.forEach(function (profile) {
            if (profile && typeof profile.name === 'string' && profile.name !== GLOBAL_SCOPE) {
                list.push({ name: profile.name, label: profile.name });
            }
        });
        return list;
    }

    // Values and the draft -----------------------------------------------------------------------------------

    function draftOf(name) {
        let entries = drafts.get(name);
        if (!entries) {
            entries = new Map();
            drafts.set(name, entries);
        }
        return entries;
    }

    function removedOf(name) {
        let entries = removals.get(name);
        if (!entries) {
            entries = new Set();
            removals.set(name, entries);
        }
        return entries;
    }

    function value(key) {
        const name = canonical(key);
        if (draft.has(name)) return draft.get(name);
        const effective = effectiveValue(name);
        if (effective) return effective.value;
        // A snapshot without an effective reading (a runtime that reports only what is stored) still shows the
        // stored value rather than a default the file does not hold.
        const stored = storedValue(name);
        if (stored !== null) return stored;
        const known = entry(name);
        return known ? known.default : '';
    }

    function origin(key) {
        const name = canonical(key);
        if (draft.has(name)) return 'draft';
        if (removed.has(name)) return 'removed';
        const effective = effectiveValue(name);
        if (effective) return effective.origin;
        if (storedValue(name) === null) return 'default';
        return scope === GLOBAL_SCOPE ? 'global' : 'profile';
    }

    // True where the row shows a value this scope does not own: editing a profile shows the global value it
    // inherits, and that is the one case a person has to be told about.
    function inherited(key) {
        if (scope === GLOBAL_SCOPE) return false;
        const where = origin(key);
        return where !== 'profile' && where !== 'draft' && where !== 'removed';
    }

    function inheritedFrom(key) {
        return origin(key) === 'global' ? 'global' : 'default';
    }

    function overridden(key) {
        return scope !== GLOBAL_SCOPE && origin(key) === 'profile';
    }

    function canReset(key) {
        const name = canonical(key);
        if (draft.has(name) || removed.has(name)) return true;
        return storedValue(name) !== null;
    }

    function set(key, text) {
        const name = canonical(key);
        const base = storedValue(name);
        const next = typeof text === 'string' ? text : String(text);
        if (base === next) draft.delete(name);
        else draft.set(name, next);
        // Whichever way the edit went, the key is not "reset" any more: a draft value wins over a removal, and typing
        // the stored value back leaves the key unmodified instead of asking Apply to delete it.
        removed.delete(name);
        diagnostics = new Map();
        notify('edit');
        schedulePreview();
    }

    function reset(key) {
        const name = canonical(key);
        draft.delete(name);
        if (storedValue(name) !== null) removed.add(name);
        else removed.delete(name);
        diagnostics = new Map();
        notify('edit');
        schedulePreview();
    }

    function resetAll() {
        draft.clear();
        removed.clear();
        diagnostics = new Map();
        notify('edit');
        schedulePreview();
    }

    function dirtyKeys() {
        const keys = [];
        draft.forEach(function (text, key) {
            keys.push(key);
        });
        removed.forEach(function (key) {
            if (keys.indexOf(key) < 0) keys.push(key);
        });
        return keys;
    }

    function dirtyCount() {
        return draft.size + removed.size;
    }

    // True while any scope holds unsaved work. A settings change from elsewhere must not throw away the edits of a
    // scope the page is not showing, so the reload that follows one asks this rather than the visible count.
    function anyDirty() {
        let count = 0;
        drafts.forEach(function (entries) {
            count += entries.size;
        });
        removals.forEach(function (entries) {
            count += entries.size;
        });
        return count !== 0;
    }

    // What applying would change, as the review popover lists it: one line per key, with the value it would take.
    function diff() {
        const lines = [];
        draft.forEach(function (text, key) {
            lines.push({ key: key, kind: 'set', text: text, was: storedValue(key) });
        });
        removed.forEach(function (key) {
            lines.push({ key: key, kind: 'removed', text: '', was: storedValue(key) });
        });
        lines.sort(function (left, right) {
            return left.key < right.key ? -1 : (left.key > right.key ? 1 : 0);
        });
        return lines;
    }

    // Diagnostics -------------------------------------------------------------------------------------------

    function indexDiagnostics(list) {
        const collected = new Map();
        (Array.isArray(list) ? list : []).forEach(function (item) {
            if (!item || typeof item.message !== 'string') return;
            const key = typeof item.key === 'string' && item.key !== '' ? folded(item.key) : '';
            if (!collected.has(key)) collected.set(key, []);
            collected.get(key).push(item.message);
        });
        diagnostics = collected;
    }

    // The rows a refusal belongs to; a diagnostic without a known key is the apply bar's.
    function diagnosticsFor(key) {
        return diagnostics.get(folded(key)) || [];
    }

    function looseDiagnostics() {
        return diagnostics.get('') || [];
    }

    // Routes ------------------------------------------------------------------------------------------------

    function schedulePreview() {
        if (!ready) return;
        if (previewTimer) window.clearTimeout(previewTimer);
        previewTimer = window.setTimeout(function () {
            previewTimer = 0;
            preview();
        }, PREVIEW_MS);
    }

    // Live preview: the runtime keeps one edit per tab so a slider can move the overlay before Apply, and a refused
    // draft puts its diagnostics on the rows while they are typed; the apply answers with its own.
    function preview() {
        if (!ready) return Promise.resolve();
        if (previewInFlight) {
            previewAgain = true;
            return Promise.resolve();
        }
        // The scope and its draft as they were when the request went out: an answer that arrives after the scope
        // select moved must not describe the scope the page shows now.
        const asked = scope;
        const edited = draft;
        const dropped = removed;
        const body = { profile: asked, values: {}, removed: Array.from(dropped) };
        edited.forEach(function (text, key) {
            body.values[key] = text;
        });
        previewInFlight = true;
        return ce.api.send('POST', ROUTES.draft, body).then(function (result) {
            previewInFlight = false;
            const repeat = previewAgain;
            previewAgain = false;
            // An answer that arrives after the scope select moved says nothing about the rows on screen now. A 422
            // carries the diagnostics per key; a 200 carries none, so an accepted draft clears the earlier ones.
            if (asked === scope && (result.ok || (result.status === 422 && result.data))) {
                indexDiagnostics(result.ok ? [] : result.data.diagnostics);
                notify('diagnostics');
            }
            if (repeat) return preview();
            return undefined;
        }, function () {
            previewInFlight = false;
        });
    }

    async function refreshSnapshot() {
        const result = await ce.api.send('GET', ROUTES.snapshot);
        if (result.ok && result.data) {
            indexSnapshot(result.data);
            return true;
        }
        return false;
    }

    async function apply(options) {
        // An apply names the scope it sends, because the answer to a conflict belongs to the scope that was refused
        // rather than to the one the select shows now.
        const asked = options && typeof options.scope === 'string' ? options.scope : scope;
        const edited = draftOf(asked);
        const dropped = removedOf(asked);
        if (applying) return { ok: false, busy: true };
        // Nothing was sent, so nothing was applied: a caller must not read this as a save.
        if (edited.size + dropped.size === 0) return { ok: true, empty: true, scope: asked };
        applying = true;
        const body = { base_revision: revision, profile: asked, values: {}, removed: Array.from(dropped) };
        edited.forEach(function (text, key) {
            body.values[key] = text;
        });
        const result = await ce.api.send('POST', ROUTES.apply, body);
        applying = false;
        if (result.ok) {
            edited.clear();
            dropped.clear();
            if (asked === scope) diagnostics = new Map();
            conflict = null;
            if (result.data && typeof result.data.revision === 'number') revision = result.data.revision;
            const refreshed = await refreshSnapshot();
            notify('apply');
            return { ok: true, refreshed: refreshed, revision: revision, scope: asked };
        }
        const data = result.data && typeof result.data === 'object' ? result.data : {};
        if (result.status === 409) {
            conflict = { revision: typeof data.revision === 'number' ? data.revision : null, scope: asked };
            notify('conflict');
            return { ok: false, conflict: true, revision: conflict.revision };
        }
        if (result.status === 422) {
            const list = Array.isArray(data.diagnostics) ? data.diagnostics : [];
            indexDiagnostics(list);
            notify('diagnostics');
            // The sentences travel with the refusal as well as onto the rows: the import card is not the page the rows
            // are on. A warning refuses nothing, so the refused count is the errors and the warnings sit beside them.
            const errors = list.filter(function (item) {
                return item && item.severity === 'error';
            }).length;
            return { ok: false, refused: true, count: errors, warnings: list.length - errors, diagnostics: list };
        }
        notify('apply');
        return { ok: false, message: result.message || '', status: result.status };
    }

    // "Keep mine" sends the draft again over the revision the runtime reported, for the scope that was refused rather
    // than the one on screen - a switch to an empty scope must not become a save that posted nothing - and reports that
    // nothing was sent when nothing is left there.
    async function keepMine() {
        if (!conflict) return { ok: false, empty: true, scope: scope };
        const asked = typeof conflict.scope === 'string' ? conflict.scope : scope;
        if (typeof conflict.revision === 'number') revision = conflict.revision;
        if (draftOf(asked).size + removedOf(asked).size === 0) return { ok: false, empty: true, scope: asked };
        conflict = null;
        notify('conflict');
        return apply({ scope: asked });
    }

    async function reload() {
        // The snapshot is the base every draft was taken against, so a reload supersedes all of them and not only the
        // one the page is showing.
        drafts.clear();
        removals.clear();
        draft = draftOf(scope);
        removed = removedOf(scope);
        diagnostics = new Map();
        conflict = null;
        const refreshed = await refreshSnapshot();
        notify('reload');
        return refreshed;
    }

    // Import ------------------------------------------------------------------------------------------------

    // The preview of a pasted document: what it would store and what the runtime objects to. Nothing is written, which
    // is why its revision is remembered and the apply that follows must name it.
    async function previewImport(text) {
        const result = await ce.api.send('POST', ROUTES.importPreview, { format: 'ini', text: text });
        if (!result.ok) {
            pendingImport = null;
            return { ok: false, status: result.status, code: result.code, message: result.message };
        }
        const data = result.data && typeof result.data === 'object' ? result.data : {};
        const values = {};
        const profileKeys = [];
        const stored = data.values && typeof data.values === 'object' ? data.values : {};
        Object.keys(stored).forEach(function (key) {
            if (typeof stored[key] !== 'string') return;
            // "Profile.hots.Video.fps" belongs to a profile, and an apply carries one profile: keeping those out of the
            // global draft is what stops a profile's value from being written into the settings file's global section.
            if (folded(key).indexOf('profile.') === 0) {
                profileKeys.push(key);
                return;
            }
            values[canonical(key)] = stored[key];
        });
        pendingImport = {
            revision: typeof data.revision === 'number' ? data.revision : revision,
            values: values,
            diagnostics: Array.isArray(data.diagnostics) ? data.diagnostics : [],
            profileKeys: profileKeys
        };
        return {
            ok: true,
            revision: pendingImport.revision,
            values: values,
            diagnostics: pendingImport.diagnostics,
            profileKeys: profileKeys
        };
    }

    // Confirming an import travels through the apply the pages already use: the previewed values become the global
    // draft, the base revision is the one the preview answered, and the answer is the answer every apply gives - a new
    // revision, a 409 the apply bar turns into a question, or the diagnostics of a refusal.
    async function applyImport() {
        if (!pendingImport) return { ok: false, empty: true };
        const imported = pendingImport;
        const written = Object.keys(imported.values);
        if (written.length === 0) return { ok: false, empty: true };
        const edited = draftOf(GLOBAL_SCOPE);
        if (typeof imported.revision === 'number') revision = imported.revision;
        written.forEach(function (key) {
            edited.set(key, imported.values[key]);
        });
        const result = await apply({ scope: GLOBAL_SCOPE });
        if (result.ok) {
            pendingImport = null;
            notify('import');
            return { ok: true, empty: result.empty === true, count: written.length, revision: result.revision };
        }
        // The revision a conflict reports is the base the next attempt needs; keeping it stops a second stale press.
        if (result.conflict && typeof result.revision === 'number') imported.revision = result.revision;
        return result;
    }

    // Dropping the preview takes back the entries the confirmation wrote into the global draft: they are exactly the
    // preview's values, a refusal or a conflict leaves them there, and the card sends the person here. An entry that no
    // longer holds the imported text was edited after the import and keeps it; a preview needs an empty draft anyway.
    function discardImport() {
        if (!pendingImport) return;
        const imported = pendingImport;
        const edited = draftOf(GLOBAL_SCOPE);
        Object.keys(imported.values).forEach(function (key) {
            if (edited.get(key) === imported.values[key]) edited.delete(key);
        });
        pendingImport = null;
        // The refusal's sentences and the conflict's question describe the change set the preview held, so they go.
        conflict = null;
        diagnostics = new Map();
        notify('edit');
    }

    // Load --------------------------------------------------------------------------------------------------

    async function load() {
        loadMessage = '';
        if (!ready) {
            const result = await ce.api.send('GET', ROUTES.layout);
            if (result.ok) {
                layout = parseLayout(result.data);
                if (!layout) layoutProblem = 'the settings layout could not be read';
            } else {
                layoutProblem = result.message || 'the settings layout could not be loaded';
            }
            const schemaResult = await ce.api.send('GET', ROUTES.schema);
            if (schemaResult.ok) {
                indexSchema(schemaResult.data);
                if (schemaResult.data && typeof schemaResult.data.revision === 'number') {
                    revision = schemaResult.data.revision;
                }
            } else if (!schemaLoaded) {
                // Every flag comes from the schema, so without it no value can be classified and the export refuses.
                loadMessage = 'Capture Engine did not describe its settings, so the page cannot tell a secret from an ' +
                    'ordinary value. Reload the page to try again.';
            }
        }
        const [snapshotOk, pathsResult] = await Promise.all([refreshSnapshot(), ce.api.send('GET', ROUTES.paths)]);
        if (pathsResult.ok && pathsResult.data) paths = pathsResult.data;
        ready = true;
        if (!snapshotOk) loadMessage = 'Capture Engine could not read the stored settings. Try again in a moment.';
        notify('load');
        return ready;
    }

    function reloadSchema() {
        return ce.api.send('GET', ROUTES.schema).then(function (result) {
            if (result.ok) {
                indexSchema(result.data);
                notify('schema');
            }
            return result.ok;
        });
    }

    ce.store = {
        load: load,
        reloadSchema: reloadSchema,
        ready: function () {
            return ready;
        },
        layout: function () {
            return layout;
        },
        layoutProblem: function () {
            return layoutProblem;
        },
        loadMessage: function () {
            return loadMessage;
        },
        entry: entry,
        flags: flags,
        schemaLoaded: function () {
            return schemaLoaded;
        },
        rowFor: rowFor,
        labelFor: labelFor,
        paths: function () {
            return paths;
        },
        revision: function () {
            return revision;
        },
        scope: function () {
            return scope;
        },
        setScope: function (name) {
            const next = scopes().some(function (item) {
                return item.name === name;
            }) ? name : GLOBAL_SCOPE;
            if (next === scope) return;
            scope = next;
            // Each scope shows its own unsaved work: the edit map, the removals and the count follow the selection.
            draft = draftOf(scope);
            removed = removedOf(scope);
            diagnostics = new Map();
            notify('scope');
            schedulePreview();
        },
        scopes: scopes,
        value: value,
        origin: origin,
        inherited: inherited,
        inheritedFrom: inheritedFrom,
        overridden: overridden,
        canReset: canReset,
        set: set,
        reset: reset,
        resetAll: resetAll,
        dirtyKeys: dirtyKeys,
        dirtyCount: dirtyCount,
        anyDirty: anyDirty,
        diff: diff,
        diagnosticsFor: diagnosticsFor,
        looseDiagnostics: looseDiagnostics,
        conflict: function () { return conflict; },
        apply: apply,
        keepMine: keepMine,
        rejectConflict: function () { conflict = null; notify('conflict'); },
        pickFolder: function (start) { return ce.api.send('POST', ROUTES.pickFolder, { start: start || '' }); },
        reload: reload,
        globalStored: globalStored,
        storedKeys: storedKeys,
        previewImport: previewImport,
        applyImport: applyImport,
        discardImport: discardImport,
        subscribe: subscribe
    };
}(window.ce = window.ce || {}));
