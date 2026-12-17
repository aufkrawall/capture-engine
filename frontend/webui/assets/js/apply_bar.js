// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The apply bar: the one place that says what is unsaved, what applying would change, and what went wrong (the web
// UI plan, sections 9.6 and 10).
//
// It floats over the bottom of a settings page whenever there is something to say - an unsaved edit, a refusal without
// a row, a conflict, a save in flight - because "these edits are not saved yet" is the fact a person must not have to
// scroll to find; with nothing to say it stays out of the way. Ctrl+S applies; Escape closes the review popover. A refusal keeps its sentences on
// the rows they belong to and puts only the ones without a known key here, and a 409 is not an error but a question:
// the settings moved, so reload them or keep what this page has. An edit the runtime would not understand keeps Apply
// off and is named here, because it may sit on a page that is not on screen.
//
// The bar reads everything from ce.store and js/pending_changes.js - the edits of every scope, not only of the one on
// screen - and never owns a value of its own.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const CONFLICT_TEXT = 'The settings changed elsewhere while this page was open. Reload them, or keep what you ' +
        'changed here.';

    let state = null;

    function describe(line, labels) {
        const known = labels[line.key] || null;
        const label = known && known.label ? known.label : ce.store.labelFor(line.key);
        const after = describeStored(line.text, known);
        if (line.kind === 'removed') {
            return line.scope === 'global'
                ? label + ' returns to its default'
                : label + ' takes the global value again';
        }
        if (line.was === null || line.was === undefined) return label + ' is set to ' + after;
        return label + ' changes from ' + describeStored(line.was, known) + ' to ' + after;
    }

    const TRUE_WORDS = ['true', '1', 'yes', 'on'];
    const FALSE_WORDS = ['false', '0', 'no', 'off'];

    // A stored value shown through the row's own words when it has them ("On" rather than "true"), so the review
    // reads like the page and not like the file.
    function describeStored(text, known) {
        if (text === null || text === undefined) return 'nothing';
        if (known && known.valueLabels && known.valueLabels[text] !== undefined) return known.valueLabels[text];
        if (known && known.row) return ce.valueFormats.describe(known.row, text);
        if (known && known.widget === 'toggle') {
            const lower = String(text).toLowerCase();
            if (TRUE_WORDS.indexOf(lower) >= 0) return 'On';
            if (FALSE_WORDS.indexOf(lower) >= 0) return 'Off';
        }
        if (text === '') return 'empty';
        return text;
    }

    function buildDiff() {
        const labels = state.labels || {};
        const lines = ce.pendingChanges.lines();
        const body = dom.el('div', { class: 'diff__body' });
        if (lines.length === 0) {
            body.appendChild(dom.el('p', { class: 'empty', text: 'Nothing to apply yet.' }));
        }
        lines.forEach(function (line) {
            const known = labels[line.key];
            const name = known && known.label ? known.label : ce.store.labelFor(line.key);
            body.appendChild(dom.el('p', { class: 'diff__line' }, [
                dom.el('span', { class: 'diff__key', text: line.scope === 'global' ? name : line.scope + ': ' + name }),
                dom.el('span', { class: 'diff__text', text: describe(line, labels) })
            ]));
        });
        return body;
    }

    function mount(host, options) {
        if (!host) return { destroy: function () {}, update: function () {} };
        const spec = options || {};
        state = { labels: spec.labels || {}, note: '', saving: false };

        const summary = dom.el('p', { class: 'applybar__summary', attrs: { role: 'status' } });
        const loose = dom.el('p', { class: 'applybar__loose', attrs: { role: 'alert' }, hidden: true });
        const review = dom.el('button', {
            class: 'button',
            attrs: { type: 'button' },
            text: 'Review changes'
        });
        const discard = dom.el('button', {
            class: 'button button--quiet',
            attrs: { type: 'button' },
            text: 'Discard'
        });
        const apply = dom.el('button', {
            class: 'button button--primary',
            attrs: { type: 'button' },
            text: 'Apply changes'
        });
        const conflictText = dom.el('p', { class: 'applybar__conflict-text', text: CONFLICT_TEXT });
        const reload = dom.el('button', { class: 'button', attrs: { type: 'button' }, text: 'Reload settings' });
        const keep = dom.el('button', {
            class: 'button button--primary',
            attrs: { type: 'button' },
            text: 'Keep mine'
        });
        const conflict = dom.el('div', { class: 'applybar__conflict', attrs: { role: 'alert' }, hidden: true },
            [conflictText, dom.el('div', { class: 'applybar__conflict-actions' }, [reload, keep])]);
        const actions = dom.el('div', { class: 'applybar__actions' }, [review, discard, apply]);
        const bar = dom.el('div', { class: 'applybar', attrs: { 'aria-label': 'Unsaved changes' } },
            [conflict, dom.el('div', { class: 'applybar__words' }, [summary, loose]), actions]);
        host.appendChild(bar);

        const popover = dom.el('dialog', { class: 'diff', attrs: { 'aria-label': 'Changes to apply' } });
        const closePopover = dom.el('button', {
            class: 'button button--quiet',
            attrs: { type: 'button' },
            text: 'Close'
        });
        const popoverBody = dom.el('div', { class: 'diff__host' });
        popover.appendChild(dom.el('header', { class: 'diff__head' }, [
            dom.el('h2', { class: 'card__title', text: 'Changes to apply' }),
            closePopover
        ]));
        popover.appendChild(popoverBody);
        document.body.appendChild(popover);
        closePopover.addEventListener('click', function () {
            popover.close();
        });

        function openPopover() {
            dom.clear(popoverBody);
            popoverBody.appendChild(buildDiff());
            if (typeof popover.showModal === 'function') popover.showModal();
            else popover.setAttribute('open', '');
        }

        function render() {
            if (!state) return;
            const count = ce.pendingChanges.lines().length;
            summary.textContent = state.saving ? 'Saving...' : ce.pendingChanges.summary();
            const problems = ce.pendingChanges.problems();
            // The row says the same under its control, but it may be on another page or in another profile.
            const looseMessages = problems.map(function (problem) {
                return (problem.scope === ce.store.scope() ? '' :
                    problem.scope === 'global' ? 'Global settings, ' : problem.scope + ', ') +
                    problem.label + ': ' + problem.message;
            }).concat(ce.store.looseDiagnostics());
            loose.textContent = looseMessages.join(' ');
            loose.hidden = looseMessages.length === 0;
            const conflictState = ce.store.conflict();
            conflict.hidden = !conflictState;
            conflictText.textContent = conflictState && state.note ? state.note : CONFLICT_TEXT;
            apply.disabled = count === 0 || state.saving || problems.length !== 0;
            keep.disabled = problems.length !== 0;
            discard.disabled = count === 0 || state.saving;
            review.disabled = false;
            bar.classList.toggle('applybar--dirty', count !== 0);
            bar.hidden = count === 0 && !state.saving && loose.hidden && conflict.hidden;
        }

        async function runApply() {
            if (state.saving) return;
            state.note = '';
            state.saving = true;
            render();
            let result;
            try {
                result = await ce.pendingChanges.apply();
            } finally {
                // The page may have changed while the engine answered; a destroyed bar has no state to keep.
                if (state) {
                    state.saving = false;
                    render();
                }
            }
            // An empty apply posted nothing, so there is nothing to report and nothing to claim.
            if (result && (result.empty || result.invalid)) return;
            if (result && result.ok) {
                if (typeof spec.onApplied === 'function') spec.onApplied();
                return;
            }
            if (result && result.refused) {
                if (typeof spec.onRefused === 'function') spec.onRefused();
                return;
            }
            if (result && result.conflict) return;
            if (typeof spec.onFailed === 'function') spec.onFailed(result || {});
        }

        apply.addEventListener('click', runApply);
        review.addEventListener('click', openPopover);
        discard.addEventListener('click', ce.pendingChanges.discard);
        reload.addEventListener('click', function () {
            ce.store.reload();
        });
        // The answer to a conflict either saves the scope that holds the edits or says that nothing was saved: it is
        // never a success the page cannot point at.
        async function runKeep() {
            state.note = '';
            const result = await ce.pendingChanges.keepMine();
            if (result && result.invalid) return;
            if (result && result.ok) {
                if (typeof spec.onApplied === 'function') spec.onApplied(result);
                return;
            }
            if (result && result.conflict) return;
            if (result && result.empty) {
                const rawScope = result.scope || ce.store.scope();
                const name = rawScope === 'global' ? 'Global settings' : rawScope;
                state.note = 'Nothing was applied: the conflict is about ' + name +
                    ', which has no unsaved edits to send.';
                render();
                return;
            }
            if (typeof spec.onFailed === 'function') spec.onFailed(result || {});
        }

        keep.addEventListener('click', runKeep);

        function onKeydown(event) {
            // A hotkey capture owns the keyboard while it runs: Ctrl+S is a combination somebody may be recording, and
            // an apply in the middle of one would send the draft the chord has not reached yet.
            if (ce.hotkeyCapture && ce.hotkeyCapture.active()) return;
            const key = typeof event.key === 'string' ? event.key.toLowerCase() : '';
            if (key !== 's' || !(event.ctrlKey || event.metaKey)) return;
            event.preventDefault();
            if (ce.store.dirtyScopes().length !== 0) runApply();
        }
        document.addEventListener('keydown', onKeydown);
        const unsubscribe = ce.store.subscribe(function () {
            render();
        });
        render();

        return {
            update: render,
            destroy: function () {
                unsubscribe();
                document.removeEventListener('keydown', onKeydown);
                popover.remove();
                bar.remove();
                state = null;
            }
        };
    }

    ce.applyBar = {
        mount: mount
    };
}(window.ce = window.ce || {}));
