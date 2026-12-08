// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The backup card of the Settings page: saving the stored settings to a file or the clipboard, and importing a
// document a person pasted or dropped (the web UI plan, slice 1B item 7).
//
// Export runs in the page. The editor already holds the snapshot, so the document is built from it and handed to the
// browser as a Blob and an object URL, and no request carries a settings value to the server and back. The secret rule
// lives in js/backup_documents.js, which is also what reads a document back.
//
// Import is two steps on purpose. The document goes to the import preview route, this card shows what would change and
// what the runtime objects to, and nothing is written until the person confirms. The confirmation then travels through
// the editor's own apply path with the revision the preview answered, so settings that changed in between arrive as the
// conflict the apply bar already knows how to ask about.
//
// A settings value never reaches a toast, a banner or the console from here: a failure names the setting and the
// reason, and a secret keeps its value out of the card entirely, where the words only say that one would change.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    function mountCard() {
        const docs = ce.backupDocuments;
        const state = {
            format: 'json',
            includeSecrets: false,
            busy: false,
            hasPreview: false,
            changeCount: 0,
            errorCount: 0,
            pending: null
        };

        // Export half

        const formatSelect = dom.el('select', { class: 'select', attrs: { id: 'backup-format' } }, [
            dom.el('option', { attrs: { value: 'json' }, text: 'JSON, one document' }),
            dom.el('option', { attrs: { value: 'ini' }, text: 'INI, the settings file text' })
        ]);
        const formatHint = dom.el('p', { class: 'field__hint' });
        const secretsInput = dom.el('input', {
            class: 'switch__input',
            attrs: { type: 'checkbox', id: 'backup-secrets' }
        });
        const secretsWord = dom.el('span', { class: 'switch__word' });
        const secretsSwitch = dom.el('label', { class: 'switch', attrs: { for: 'backup-secrets' } }, [
            secretsInput,
            dom.el('span', { class: 'switch__track', attrs: { 'aria-hidden': 'true' } }),
            dom.el('span', { class: 'switch__text', text: 'Include secret values' }),
            secretsWord
        ]);
        const secretsHint = dom.el('p', { class: 'field__hint' });
        const exportStatus = dom.el('p', { class: 'field__hint', attrs: { role: 'status' } });
        const exportButton = dom.el('button', {
            class: 'button button--primary',
            attrs: { type: 'button' },
            text: 'Export to a file'
        });
        const copyButton = dom.el('button', {
            class: 'button',
            attrs: { type: 'button' },
            text: 'Copy to the clipboard'
        });

        // Import half

        const importText = dom.el('textarea', {
            class: 'input backup__input',
            attrs: {
                id: 'backup-import-text',
                rows: '6',
                spellcheck: 'false',
                placeholder: 'Paste a settings document here.'
            }
        });
        const importNote = dom.el('p', { class: 'field__hint', hidden: true });
        const previewButton = dom.el('button', {
            class: 'button',
            attrs: { type: 'button' },
            text: 'Preview import'
        });
        const clearButton = dom.el('button', {
            class: 'button button--quiet',
            attrs: { type: 'button' },
            text: 'Clear'
        });
        const previewSummary = dom.el('p', { class: 'backup__summary', attrs: { role: 'status' } });
        const previewNotes = dom.el('div', { class: 'backup__notes' });
        const previewList = dom.el('ul', { class: 'backup__list' });
        const applyButton = dom.el('button', {
            class: 'button button--primary',
            attrs: { type: 'button' },
            text: 'Apply changes'
        });
        const discardButton = dom.el('button', {
            class: 'button button--quiet',
            attrs: { type: 'button' },
            text: 'Discard preview'
        });
        const previewPanel = dom.el('div', { class: 'backup__preview', hidden: true }, [
            previewSummary,
            previewNotes,
            previewList,
            dom.el('div', { class: 'card__actions' }, [applyButton, discardButton])
        ]);
        const dropZone = dom.el('div', { class: 'field backup__drop' }, [
            dom.el('label', {
                class: 'field__label',
                attrs: { for: 'backup-import-text' },
                text: 'Settings document'
            }),
            importText,
            dom.el('p', {
                class: 'field__hint',
                text: 'Paste a document, or drop a .json or .ini file on this box. Nothing is written until you ' +
                    'confirm the preview.'
            }),
            importNote,
            dom.el('div', { class: 'card__actions' }, [previewButton, clearButton]),
            previewPanel
        ]);

        const node = dom.el('div', { class: 'card__stack backup' }, [
            dom.el('section', { class: 'backup__section' }, [
                dom.el('h3', { class: 'backup__heading', text: 'Save a copy' }),
                dom.el('p', {
                    class: 'card__hint',
                    text: 'Every value the settings file stores, written as one document you can keep.'
                }),
                dom.el('div', { class: 'field' }, [
                    dom.el('label', { class: 'field__label', attrs: { for: 'backup-format' }, text: 'Format' }),
                    formatSelect,
                    formatHint
                ]),
                secretsSwitch,
                secretsHint,
                dom.el('div', { class: 'card__actions' }, [exportButton, copyButton]),
                exportStatus
            ]),
            dom.el('section', { class: 'backup__section' }, [
                dom.el('h3', { class: 'backup__heading', text: 'Restore from a document' }),
                dom.el('p', {
                    class: 'card__hint',
                    text: 'An import changes the global settings. A document written here keeps each profile in its own ' +
                        '[Profile.<name>] section, and this screen does not apply those values.'
                }),
                dropZone
            ])
        ]);

        // Wording that depends on what is stored or chosen

        function renderSecretHint() {
            if (!ce.store.schemaLoaded()) {
                // Nothing is classified without the schema, so the switch states what it cannot do.
                state.includeSecrets = false;
                secretsInput.checked = false;
                secretsInput.disabled = true;
                secretsWord.textContent = 'Off';
                secretsHint.textContent = 'The runtime has not described its settings yet, so a stored value cannot ' +
                    'be told from a secret one. Reload the page to try again.';
                return;
            }
            const stored = docs.secretKeys();
            if (stored.length === 0) {
                // A switch that could not change the document would be a promise the card cannot keep.
                state.includeSecrets = false;
                secretsInput.checked = false;
                secretsInput.disabled = true;
                secretsWord.textContent = 'Off';
                secretsHint.textContent = 'No stored setting is marked secret, so a document holds every value.';
                return;
            }
            secretsInput.disabled = false;
            secretsWord.textContent = state.includeSecrets ? 'On' : 'Off';
            const names = docs.nameList(stored.map(function (key) {
                return ce.store.labelFor(key);
            }));
            secretsHint.textContent = state.includeSecrets
                ? 'The document will contain the stored value of ' + names + '.'
                : 'Left out: ' + stored.length + ' ' + docs.plural(stored.length, 'setting', 'settings') +
                    ' the runtime marks secret (' + names + ').';
        }

        function renderFormatHint() {
            formatHint.textContent = state.format === 'ini'
                ? 'The text config.ini holds, section by section, with each profile in its own section.'
                : 'One document that keeps every value exactly as the file stores it.';
        }

        function updateButtons() {
            exportButton.disabled = state.busy;
            copyButton.disabled = state.busy;
            previewButton.disabled = state.busy;
            clearButton.disabled = state.busy;
            discardButton.disabled = state.busy;
            applyButton.disabled = state.busy || !state.hasPreview || state.errorCount !== 0 ||
                state.changeCount === 0;
        }

        // Export

        function exportWords(message, bad) {
            exportStatus.textContent = message;
            if (bad) exportStatus.setAttribute('data-tone', 'error');
            else exportStatus.removeAttribute('data-tone');
        }

        function keptOutWords(count) {
            if (count === 0) return '';
            return ' ' + count + ' ' + docs.plural(count, 'secret setting was', 'secret settings were') +
                ' left out.';
        }

        function skippedWords(count) {
            if (count === 0) return '';
            return ' ' + count + ' ' + docs.plural(count, 'setting holds', 'settings hold') +
                ' more than one line of text and stayed out; export JSON to keep ' + docs.plural(count, 'it', 'them') +
                '.';
        }

        // An export refuses to guess: without the schema nothing is classified, and a secret would go out as an ordinary
        // value. It says why and what to do rather than writing the file.
        function exportBlocked() {
            if (ce.store.schemaLoaded()) return false;
            exportWords('The runtime has not described its settings, so the page cannot tell a secret from an ordinary ' +
                'value. Reload the page, then export again.', true);
            return true;
        }

        function warningWords(count) {
            if (!count) return '';
            return ' ' + count + ' ' + docs.plural(count, 'warning was', 'warnings were') + ' reported beside it.';
        }

        function runExport(where) {
            if (state.busy) return;
            if (exportBlocked()) return;
            if (ce.store.loadMessage() !== '') {
                exportWords('The stored settings could not be read, so there is nothing to save. Reload the page ' +
                    'and try again.', true);
                return;
            }
            const built = docs.build(state.format, state.includeSecrets, new Date());
            const left = state.includeSecrets ? 0 : built.secret.length;
            const counted = built.count + ' ' + docs.plural(built.count, 'setting', 'settings');
            if (where === 'file') {
                if (!docs.saveFile(built.name, built.text, docs.formats[built.format].type)) {
                    exportWords('This browser did not let the page save the file. Try again, or copy the document ' +
                        'to the clipboard instead.', true);
                    return;
                }
                exportWords(built.count === 0
                    ? 'Saved ' + built.name + '. The settings file holds no value yet, so the document is empty.'
                    : 'Saved ' + built.name + ' with ' + counted + '.' + keptOutWords(left) +
                        skippedWords(built.skipped.length), false);
                return;
            }
            docs.copyToClipboard(built.text).then(function () {
                exportWords('Copied ' + (built.count === 0 ? 'an empty document' : counted) + ' to the clipboard.' +
                    keptOutWords(left) + skippedWords(built.skipped.length), false);
            }, function () {
                exportWords('This browser did not let the page copy to the clipboard. Use Export to a file instead.',
                    true);
            });
        }

        // Import

        function clearImportNote() {
            importNote.textContent = '';
            importNote.removeAttribute('data-tone');
            importNote.hidden = true;
        }

        function failImport(message) {
            importNote.textContent = message;
            importNote.setAttribute('data-tone', 'error');
            importNote.hidden = false;
            updateButtons();
        }

        // A settled import is not a failure: the sentence says what happened, without the red tone of a refusal.
        function settleImport(message) {
            importNote.textContent = message;
            importNote.removeAttribute('data-tone');
            importNote.hidden = false;
        }

        function closePreview() {
            state.hasPreview = false;
            state.changeCount = 0;
            state.errorCount = 0;
            previewPanel.hidden = true;
            dom.clear(previewNotes);
            dom.clear(previewList);
            previewSummary.textContent = '';
            updateButtons();
        }

        function describeValue(row, text) {
            if (row && row.value_labels && typeof row.value_labels[text] === 'string') return row.value_labels[text];
            if (text === '') return 'empty';
            return text;
        }

        // What the row would read after the import, in the row's own words. A secret's value never reaches this text:
        // the sentence says that one changes and stops there.
        function changeSentence(change, row) {
            if (change.value === undefined) return '';
            // Nothing is printed that the page cannot classify: a value whose flags never arrived stays out of the card.
            if (!ce.store.schemaLoaded()) return 'Its value is not shown: the runtime has not described its settings.';
            if (docs.isSecret(change.key)) {
                return change.was === null ? 'A secret value would be added.' : 'Its secret value would be replaced.';
            }
            const after = describeValue(row, change.value);
            if (change.was === null) return 'Set to ' + after + '.';
            return 'Changes from ' + describeValue(row, change.was) + ' to ' + after + '.';
        }

        function diagnosticNode(item) {
            return dom.el('p', {
                class: item.severity === 'error' ? 'backup__problem' : 'backup__warning',
                text: typeof item.message === 'string' ? item.message : ''
            });
        }

        function entryNode(change, diagnostics) {
            const parts = [dom.el('p', { class: 'backup__entry-label', text: ce.store.labelFor(change.key) })];
            const sentence = changeSentence(change, ce.store.rowFor(change.key));
            if (sentence !== '') parts.push(dom.el('p', { class: 'backup__entry-change', text: sentence }));
            diagnostics.forEach(function (item) {
                parts.push(diagnosticNode(item));
            });
            return dom.el('li', { class: 'backup__entry' }, parts);
        }

        function groupDiagnostics(list) {
            const byKey = new Map();
            const loose = [];
            (Array.isArray(list) ? list : []).forEach(function (item) {
                if (!item || typeof item.message !== 'string') return;
                if (typeof item.key !== 'string' || item.key === '') {
                    loose.push(item);
                    return;
                }
                const name = item.key.toLowerCase();
                if (!byKey.has(name)) byKey.set(name, []);
                byKey.get(name).push(item);
            });
            return { byKey: byKey, loose: loose };
        }

        // The preview answers "Profile.hots.Video.fps" for a profile section; the name is what the sentence needs.
        function profileNames(keys) {
            const names = [];
            keys.forEach(function (key) {
                const rest = key.slice(key.indexOf('.') + 1);
                const dot = rest.indexOf('.');
                const name = dot < 0 ? rest : rest.slice(0, dot);
                if (name !== '' && names.indexOf(name) < 0) names.push(name);
            });
            return names;
        }

        function renderPreview(result) {
            const values = result.values && typeof result.values === 'object' ? result.values : {};
            const diagnoses = Array.isArray(result.diagnostics) ? result.diagnostics : [];
            const grouped = groupDiagnostics(diagnoses);
            const changes = [];
            const listed = new Set();
            Object.keys(values).forEach(function (key) {
                const was = ce.store.globalStored(key);
                if (was === values[key]) return;
                changes.push({ key: key, was: was, value: values[key] });
                listed.add(key.toLowerCase());
            });
            // A key the runtime objects to without changing anything is still a key the person has to see.
            const extra = [];
            grouped.byKey.forEach(function (list) {
                if (listed.has(list[0].key.toLowerCase())) return;
                extra.push(list[0].key);
            });
            const errors = diagnoses.filter(function (item) {
                return item.severity === 'error';
            }).length;

            dom.clear(previewNotes);
            dom.clear(previewList);
            grouped.loose.forEach(function (item) {
                previewNotes.appendChild(diagnosticNode(item));
            });
            const profiles = profileNames(Array.isArray(result.profileKeys) ? result.profileKeys : []);
            if (profiles.length !== 0) {
                previewNotes.appendChild(dom.el('p', {
                    class: 'backup__warning',
                    text: 'Settings for ' + docs.nameList(profiles) + ' are not part of the preview: an import ' +
                        'writes the global settings, so edit the profile itself instead.'
                }));
            }
            changes.forEach(function (change) {
                previewList.appendChild(entryNode(change, grouped.byKey.get(change.key.toLowerCase()) || []));
            });
            extra.forEach(function (key) {
                previewList.appendChild(entryNode({ key: key, was: null, value: undefined },
                    grouped.byKey.get(key.toLowerCase()) || []));
            });

            if (errors !== 0) {
                previewSummary.textContent = errors + ' ' + docs.plural(errors, 'setting is', 'settings are') +
                    ' refused by Capture Engine. Fix the sentences below in the document, then preview again.';
            } else if (changes.length === 0) {
                previewSummary.textContent = 'Nothing would change: the document holds the values already stored.';
            } else {
                previewSummary.textContent = changes.length + ' ' +
                    docs.plural(changes.length, 'setting would', 'settings would') + ' change.';
            }

            state.hasPreview = true;
            state.changeCount = changes.length;
            state.errorCount = errors;
            applyButton.textContent = changes.length === 0
                ? 'Apply changes'
                : 'Apply ' + changes.length + ' ' + docs.plural(changes.length, 'change', 'changes');
            previewPanel.hidden = false;
            updateButtons();
        }

        function failureWords(result) {
            if (result.status === 413) {
                return 'That document is larger than an import accepts (2 MB at most). Remove what you do not need, ' +
                    'or split it.';
            }
            if (result.code === 'unsupported_format') {
                return 'Capture Engine reads INI documents here, and this document did not arrive as one. Convert it ' +
                    'and try again.';
            }
            if (result.code === 'invalid_body') {
                return 'Capture Engine could not read that request. Reload the page and try again.';
            }
            if (result.code === 'unavailable') {
                return 'This runtime has no settings store, so nothing can be imported. Restart Capture Engine and ' +
                    'open the page again.';
            }
            if (typeof result.message === 'string' && result.message !== '') return result.message;
            return 'Capture Engine did not read that document. Try again in a moment.';
        }

        function startPreview(raw) {
            clearImportNote();
            closePreview();
            if (typeof raw !== 'string' || raw.trim() === '') {
                failImport('Paste a settings document or drop one on the box first.');
                return;
            }
            if (raw.length > docs.maxImportBytes) {
                failImport('That document is larger than an import accepts (2 MB at most). Remove what you do not ' +
                    'need, or split it.');
                return;
            }
            if (ce.store.anyDirty()) {
                failImport('You have unsaved changes. Apply or discard them first, then preview the import.');
                return;
            }
            const read = docs.documentText(raw);
            if (read.error) {
                failImport(read.error);
                return;
            }
            const profiles = docs.profileSections(read.text);
            if (profiles.length !== 0) {
                failImport('That document also holds settings for ' + docs.nameList(profiles) + '. An import writes ' +
                    'the global settings only; edit the profile itself instead.');
                return;
            }
            state.busy = true;
            updateButtons();
            ce.store.previewImport(read.text).then(function (result) {
                state.busy = false;
                if (!result.ok) {
                    failImport(failureWords(result));
                    return;
                }
                state.pending = result;
                renderPreview(result);
            });
        }

        function confirmImport() {
            if (state.busy || !state.hasPreview) return;
            state.busy = true;
            updateButtons();
            ce.store.applyImport().then(function (result) {
                state.busy = false;
                updateButtons();
                if (result.ok) {
                    closePreview();
                    importText.value = '';
                    settleImport(result.empty
                        ? 'Nothing was imported: the document matches the settings already stored.'
                        : result.count + ' ' + docs.plural(result.count, 'setting was', 'settings were') +
                            ' imported.');
                    return;
                }
                if (result.conflict) {
                    // The apply bar has already raised the reload-or-keep question, and the preview carries the revision
                    // the runtime reported: this points at that question instead of posting a base already refused.
                    failImport('The settings changed elsewhere while this preview was open. Answer the reload-or-keep ' +
                        'question in the apply bar; the preview stays as it is, and Apply takes the revision ' +
                        'Capture Engine reported.');
                    return;
                }
                if (result.refused) {
                    // The preview is redrawn with the commit's own sentences: a value the preview accepted can still be
                    // refused by the commit, and these are the words the runtime stands behind.
                    if (state.pending) {
                        renderPreview({
                            values: state.pending.values,
                            diagnostics: result.diagnostics,
                            profileKeys: state.pending.profileKeys
                        });
                    }
                    failImport('Capture Engine refused ' + result.count + ' ' +
                        docs.plural(result.count, 'setting', 'settings') + ', so nothing was written.' +
                        warningWords(result.warnings) + ' The values stay unsaved: fix the settings above and confirm ' +
                        'again, or discard the preview.');
                    return;
                }
                if (result.busy) {
                    failImport('Capture Engine is already writing a change. Try again in a moment.');
                    return;
                }
                failImport(result.message || 'Capture Engine did not apply the import. Try again in a moment.');
            });
        }

        // A dropped file is read in the page and never uploaded: the import route takes text, so the whole trip stays
        // one preview request.
        function readFile(file) {
            if (!file) return;
            if (typeof file.size === 'number' && file.size > docs.maxImportBytes) {
                failImport('That file is ' + ce.format.bytes(file.size) + ', and an import accepts 2 MB at most. ' +
                    'Remove what you do not need, or import a smaller document.');
                return;
            }
            const read = typeof file.text === 'function'
                ? file.text()
                : new Promise(function (resolve, reject) {
                    const reader = new FileReader();
                    reader.onload = function () {
                        resolve(String(reader.result || ''));
                    };
                    reader.onerror = function () {
                        reject(new Error('unreadable'));
                    };
                    reader.readAsText(file);
                });
            read.then(function (text) {
                importText.value = text;
                startPreview(text);
            }, function () {
                failImport('That file could not be read. Save it again, or paste its text instead.');
            });
        }

        // Events

        formatSelect.addEventListener('change', function () {
            state.format = docs.formats[formatSelect.value] ? formatSelect.value : 'json';
            renderFormatHint();
            exportWords('', false);
        });
        secretsInput.addEventListener('change', function () {
            state.includeSecrets = secretsInput.checked;
            renderSecretHint();
            exportWords('', false);
        });
        exportButton.addEventListener('click', function () {
            runExport('file');
        });
        copyButton.addEventListener('click', function () {
            runExport('clipboard');
        });
        previewButton.addEventListener('click', function () {
            startPreview(importText.value);
        });
        clearButton.addEventListener('click', function () {
            importText.value = '';
            clearImportNote();
            closePreview();
        });
        applyButton.addEventListener('click', confirmImport);
        discardButton.addEventListener('click', function () {
            ce.store.discardImport();
            closePreview();
            clearImportNote();
        });
        dropZone.addEventListener('dragover', function (event) {
            event.preventDefault();
            dropZone.classList.add('backup__drop--over');
        });
        dropZone.addEventListener('dragleave', function () {
            dropZone.classList.remove('backup__drop--over');
        });
        dropZone.addEventListener('drop', function (event) {
            event.preventDefault();
            dropZone.classList.remove('backup__drop--over');
            const transfer = event.dataTransfer;
            if (!transfer) return;
            if (transfer.files && transfer.files.length > 0) {
                if (transfer.files.length > 1) {
                    failImport('Drop one document at a time.');
                    return;
                }
                readFile(transfer.files[0]);
                return;
            }
            const text = transfer.getData('text/plain');
            if (typeof text === 'string' && text.trim() !== '') {
                importText.value = text;
                startPreview(text);
            }
        });

        // A settings change from elsewhere invalidates a preview taken against the old revision, and the secret count
        // of the export half follows what is stored, so both are rebuilt from the store. The view that mounted this
        // card is what releases the subscription.
        const unsubscribe = ce.store.subscribe(function (kind) {
            if (kind !== 'apply' && kind !== 'reload' && kind !== 'import') return;
            renderSecretHint();
            closePreview();
        });

        renderFormatHint();
        renderSecretHint();
        updateButtons();

        return {
            node: node,
            destroy: function () {
                unsubscribe();
            }
        };
    }

    ce.backup = {
        mountCard: mountCard
    };
}(window.ce = window.ce || {}));
