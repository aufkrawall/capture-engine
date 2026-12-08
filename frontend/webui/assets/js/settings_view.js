// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The settings pages: the layout, the scope switcher, the cards, the expert sections and the rows (the web UI plan,
// sections 9.5, 9.6 and 10).
//
// Everything visible comes from frontend/webui/assets/layout/settings_layout.json, so no key is listed in this file.
// A page is a layout page, a tab is a layout tab, a card is a layout card, and a row is rendered by js/rows.js from
// its widget. What this file adds is the behaviour around a row: which scope is being edited, what a value inherits,
// whether the row applies at all (the schema's depends_on), what the runtime refused, and how the command palette
// reaches a row.
//
// The scope rule is the plan's: editing a profile shows a muted value with "From the global value" until the profile
// overrides it, and an overridden row says so and offers to reset. A row that only applies while another setting has
// one value is hidden until that setting has it, instead of offering a setting that would do nothing.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    function layoutPages() {
        const layout = ce.store.layout();
        return layout && Array.isArray(layout.pages) ? layout.pages : [];
    }

    function pageById(id) {
        const pages = layoutPages();
        for (let index = 0; index < pages.length; index += 1) {
            if (pages[index].id === id) return pages[index];
        }
        return null;
    }

    function tabById(page, id) {
        if (!page) return null;
        for (let index = 0; index < page.tabs.length; index += 1) {
            if (page.tabs[index].id === id) return page.tabs[index];
        }
        return null;
    }

    function mount(host, options) {
        if (!host) return { destroy: function () {}, showTab: function () {} };
        const spec = options || {};
        const tabHost = spec.tabHost || null;
        const state = {
            page: pageById(spec.page),
            tab: null,
            // The live rows of the tab, and the one binding that owns each key: a row is a widget plus the store state
            // it shows (js/row_binding.js), wherever it sits on the page and whichever module built its card.
            bindings: [],
            owners: new Map(),
            tabButtons: new Map(),
            experts: [],
            // The cards the page builds itself keep a subscription of their own, so the page holds their release.
            cards: []
        };
        if (!state.page && !spec.page) {
            const pages = layoutPages();
            state.page = pages.length > 0 ? pages[0] : null;
        }
        if (!state.page) {
            host.appendChild(emptyState());
            return { destroy: function () {}, showTab: function () {} };
        }
        state.tab = tabById(state.page, spec.tab) || state.page.tabs[0] || null;

        const scopeSelect = dom.el('select', { class: 'select scopebar__select', attrs: { id: 'scope-select' } });
        const scopeLabel = dom.el('label', { class: 'scopebar__label', text: 'Editing' });
        scopeLabel.setAttribute('for', 'scope-select');
        const scopeHint = dom.el('p', { class: 'scopebar__hint' });
        const scopeBar = dom.el('div', { class: 'scopebar' }, [scopeLabel, scopeSelect, scopeHint]);
        const content = dom.el('div', { class: 'settings' });
        host.appendChild(scopeBar);
        host.appendChild(content);

        scopeSelect.addEventListener('change', function () {
            ce.store.setScope(scopeSelect.value);
        });

        const applyHost = document.getElementById('apply-host');
        const applyBar = ce.applyBar.mount(applyHost, {
            labels: labelsForApplyBar(),
            onApplied: function (result) {
                // A keep answers for the scope that held the edits, which is not always the one on screen.
                const applied = result && result.scope ? result.scope : '';
                ce.shell.toast(applied !== '' && applied !== ce.store.scope()
                    ? 'Your settings for ' + applied + ' were applied.'
                    : 'Your settings were applied.');
            },
            onFailed: function (result) {
                ce.shell.banner(result.message || 'Capture Engine did not apply the settings. Try again in a moment.');
            }
        });

        const unsubscribeStore = ce.store.subscribe(function (kind) {
            if (kind === 'scope' || kind === 'reload' || kind === 'apply') {
                renderScope();
                refresh();
            } else if (kind === 'edit' || kind === 'diagnostics' || kind === 'conflict') {
                refresh();
            }
        });
        const unregisterPalette = ce.palette.register('settings', paletteItems);

        // The honest answer to "why is this page empty": the layout's own problem when it did not load, and the page
        // that is missing from it when it loaded but does not cover what was asked for.
        function emptyState() {
            const missing = 'The settings layout has no ' + (spec.page || 'settings') + ' page. ' +
                'Open the page again from the tray icon.';
            const problem = ce.store.layoutProblem();
            const message = problem !== '' ? problem : missing;
            return dom.el('div', { class: 'page' }, [
                dom.el('article', { class: 'card' }, [
                    dom.el('header', { class: 'card__head' }, [
                        dom.el('h2', { class: 'card__title', text: 'Settings' })
                    ]),
                    dom.el('div', { class: 'card__body' }, [dom.el('p', { class: 'empty', text: message })])
                ])
            ]);
        }

        // The apply bar names a key as a person sees it, so the review reads like the page and not like the file.
        function labelsForApplyBar() {
            const labels = {};
            layoutPages().forEach(function (page) {
                page.tabs.forEach(function (tab) {
                    tab.cards.forEach(function (card) {
                        card.rows.forEach(function (row) {
                            labels[row.key] = { label: row.label, valueLabels: row.value_labels };
                        });
                    });
                });
            });
            return labels;
        }

        // Scope ------------------------------------------------------------------------------------------

        function renderScope() {
            const scopes = ce.store.scopes();
            dom.clear(scopeSelect);
            scopes.forEach(function (scope) {
                scopeSelect.appendChild(dom.el('option', {
                    attrs: { value: scope.name },
                    text: scope.name === 'global' ? 'Global settings' : scope.label
                }));
            });
            scopeSelect.value = ce.store.scope();
            scopeSelect.disabled = scopes.length <= 1;
            scopeHint.textContent = scopes.length <= 1
                ? 'These settings apply to every recording.'
                : 'Values this profile does not change come from the global settings.';
            const selected = scopes.filter(function (scope) {
                return scope.name === ce.store.scope();
            })[0];
            scopeSelect.setAttribute('aria-label', 'Settings this page edits: ' +
                (selected ? selected.label : 'Global settings'));
        }

        // Tabs -------------------------------------------------------------------------------------------

        function renderTabs() {
            state.tabButtons = new Map();
            if (!tabHost) return;
            dom.clear(tabHost);
            const strip = dom.el('div', { class: 'tabs', attrs: { role: 'tablist', 'aria-label': 'Sections' } });
            state.page.tabs.forEach(function (tab) {
                const button = dom.el('button', {
                    class: 'tabs__tab',
                    attrs: { type: 'button', role: 'tab' },
                    text: tab.label
                });
                button.addEventListener('click', function () {
                    showTab(tab.id);
                });
                state.tabButtons.set(tab.id, button);
                strip.appendChild(button);
            });
            strip.addEventListener('keydown', onStripKeydown);
            tabHost.appendChild(strip);
            markTab();
        }

        // The strip is one stop for Tab, and inside it the arrow keys walk the sections: Left and Right move one tab,
        // Home and End go to the ends, and moving the focus selects the tab, so the strip is usable with the keyboard
        // alone (Enter and Space activate the focused tab too, as every button does).
        function onStripKeydown(event) {
            // A hotkey capture is a row of this strip's page, and the runtime swallows the keys it records: one that
            // still arrives belongs to the combination, not to the section tabs.
            if (ce.hotkeyCapture && ce.hotkeyCapture.active()) return;
            const ids = state.page.tabs.map(function (tab) {
                return tab.id;
            });
            if (ids.length === 0) return;
            const focused = ids.indexOf(focusedTabId());
            if (focused < 0) return;
            const key = event.key;
            if (key === 'ArrowRight') {
                event.preventDefault();
                showTab(ids[(focused + 1) % ids.length], undefined, true);
            } else if (key === 'ArrowLeft') {
                event.preventDefault();
                showTab(ids[(focused - 1 + ids.length) % ids.length], undefined, true);
            } else if (key === 'Home') {
                event.preventDefault();
                showTab(ids[0], undefined, true);
            } else if (key === 'End') {
                event.preventDefault();
                showTab(ids[ids.length - 1], undefined, true);
            }
        }

        function focusedTabId() {
            let found = '';
            state.tabButtons.forEach(function (button, id) {
                if (button === document.activeElement) found = id;
            });
            return found;
        }

        function markTab() {
            state.tabButtons.forEach(function (button, id) {
                const current = Boolean(state.tab) && state.tab.id === id;
                button.setAttribute('aria-selected', current ? 'true' : 'false');
                button.tabIndex = current ? 0 : -1;
            });
        }

        function showTab(id, focusRowKey, focusTab) {
            const next = tabById(state.page, id);
            if (!next) return;
            state.tab = next;
            markTab();
            renderCards();
            refresh();
            if (focusTab === true) {
                const button = state.tabButtons.get(next.id);
                if (button) button.focus();
            }
            if (typeof spec.onTab === 'function') spec.onTab(state.page.id, next.id);
            if (typeof focusRowKey === 'string') focusKey(focusRowKey);
        }

        // Cards and rows ---------------------------------------------------------------------------------

        function renderCards() {
            dom.clear(content);
            state.bindings.forEach(function (binding) {
                binding.destroy();
            });
            state.bindings = [];
            state.owners = new Map();
            state.experts = [];
            state.cards.forEach(function (release) {
                release();
            });
            state.cards = [];
            if (!state.tab) {
                content.appendChild(dom.el('p', { class: 'empty', text: 'This page has no sections yet.' }));
                return;
            }
            const message = ce.store.loadMessage();
            if (message) {
                content.appendChild(dom.el('p', { class: 'settings__notice', attrs: { role: 'alert' }, text: message }));
            }
            // A pane is a card that names no row and stays in view while the rows beside it scroll (the Overlay page's
            // preview), so a tab that has one is laid out in two columns: the cards, and the pane beside them. Every
            // other tab is one column, exactly as before.
            const panes = state.tab.cards.filter(paneCard);
            const listed = state.tab.cards.filter(function (card) {
                return !paneCard(card);
            });
            if (panes.length === 0) {
                listed.forEach(function (card) {
                    content.appendChild(cardNode(card));
                });
            } else {
                content.appendChild(dom.el('div', { class: 'settings__split' }, [
                    dom.el('div', { class: 'settings__column' }, listed.map(cardNode)),
                    dom.el('div', { class: 'settings__column settings__column--pane' }, panes.map(cardNode))
                ]));
            }
            if (state.tab.cards.length === 0) {
                content.appendChild(dom.el('p', { class: 'empty', text: 'This section has nothing to show yet.' }));
            }
        }

        // True for a card the page renders in its own sticky column (js/card_sources.js says which sources are panes).
        function paneCard(card) {
            return Boolean(card.source) && Boolean(ce.cards) && ce.cards.isPane(card.source);
        }

        function cardNode(card) {
            const head = dom.el('header', { class: 'card__head' }, [
                dom.el('h2', { class: 'card__title', text: card.title })
            ]);
            const article = dom.el('article', { class: 'card', attrs: { 'data-card': card.id } }, [head]);
            if (card.source === 'prefs') {
                article.appendChild(dom.el('div', { class: 'card__body' }, [prefsCard()]));
                return article;
            }
            if (card.source === 'file') {
                article.appendChild(dom.el('div', { class: 'card__body' }, [fileCard()]));
                return article;
            }
            // The export and import card: it names no key, so the layout says which card it is and this file builds it.
            if (card.source === 'backup') {
                if (!ce.backup || typeof ce.backup.mountCard !== 'function') {
                    article.appendChild(dom.el('div', { class: 'card__body' }, [
                        dom.el('p', {
                            class: 'empty',
                            text: 'The export and import controls could not be loaded. Open the page again from the ' +
                                'tray icon.'
                        })
                    ]));
                    return article;
                }
                const built = ce.backup.mountCard();
                state.cards.push(built.destroy);
                article.appendChild(dom.el('div', { class: 'card__body' }, [built.node]));
                return article;
            }
            // A card a page module builds from its own source (the DLSS preset grid, the third-party load order, the
            // overlay preview): the module lays the rows out and the registry keeps the release.
            if (card.source !== '' && ce.cards && ce.cards.has(card.source)) {
                const built = ce.cards.build(card.source, card.rows);
                if (!built) {
                    article.appendChild(dom.el('div', { class: 'card__body' }, [
                        dom.el('p', {
                            class: 'empty',
                            text: 'This card could not be built. Open the page again from the tray icon.'
                        })
                    ]));
                    return article;
                }
                state.cards.push(built.destroy);
                // A card the page builds is reached the way a card of plain rows is: the module hands back one focus
                // handle for every row it lays out, and `focusKey` uses it (the DLSS grid, the load order).
                if (built.focus) {
                    card.rows.forEach(function (row) {
                        state.owners.set(row.key, built);
                    });
                }
                article.appendChild(dom.el('div', { class: 'card__body' }, [built.node]));
                return article;
            }
            const binding = ce.rowBinding.mount(card.rows);
            state.bindings.push(binding);
            card.rows.forEach(function (row) {
                state.owners.set(row.key, binding);
            });
            const basic = card.rows.filter(function (row) {
                return !row.expert;
            });
            const expert = card.rows.filter(function (row) {
                return row.expert;
            });
            const body = dom.el('div', { class: 'card__body' }, basic.map(function (row) {
                return binding.nodeFor(row.key);
            }));
            article.appendChild(body);
            if (expert.length !== 0) {
                const count = dom.el('span', { class: 'expert__count', hidden: true });
                const summary = dom.el('summary', { class: 'expert__summary' }, [
                    dom.el('span', { class: 'expert__title', text: 'Expert settings' }),
                    count
                ]);
                const node = dom.el('details', { class: 'expert' }, [
                    summary,
                    dom.el('div', { class: 'card__body' }, expert.map(function (row) {
                        return binding.nodeFor(row.key);
                    }))
                ]);
                article.appendChild(node);
                state.experts.push({ count: count, keys: expert.map(function (row) {
                    return row.key;
                }) });
            }
            return article;
        }

        // The theme and the sidebar are page preferences the shell owns, not settings-file keys.
        function prefsCard() {
            if (ce.shell && typeof ce.shell.prefsCard === 'function') return ce.shell.prefsCard();
            return dom.el('p', { class: 'empty', text: 'The theme and sidebar controls are not available here.' });
        }

        // The settings file itself: where it is, and the one action on it the page can perform today.
        function fileCard() {
            const paths = ce.store.paths();
            const path = paths && typeof paths.config_path === 'string' ? paths.config_path : '';
            const body = [
                dom.el('p', {
                    class: 'card__hint',
                    text: path === ''
                        ? 'Capture Engine keeps these settings in its settings file.'
                        : 'Every setting on these pages is also in this file:'
                })
            ];
            if (path !== '') body.push(dom.el('p', { class: 'path__value', text: path }));
            const open = dom.el('button', {
                class: 'button',
                attrs: { type: 'button' },
                text: 'Open settings file'
            });
            open.addEventListener('click', function () {
                open.disabled = true;
                ce.api.command('config/open', {}).then(function (result) {
                    open.disabled = false;
                    if (!result.ok) ce.shell.toast(result.message, 'error');
                });
            });
            body.push(dom.el('div', { class: 'card__actions' }, [open]));
            return dom.el('div', { class: 'card__stack' }, body);
        }

        // The rows are live through their bindings, so this only keeps what the page itself shows in step: the
        // expert disclosures' counts and the accent on a card that holds unsaved work. The bindings are updated first,
        // because the accent is read from the rows' own classes.
        function refresh() {
            state.bindings.forEach(function (binding) {
                binding.update();
            });
            state.experts.forEach(function (expert) {
                const changed = expert.keys.filter(function (key) {
                    const where = ce.store.origin(key);
                    return where === 'draft' || where === 'removed';
                }).length;
                expert.count.textContent = changed + ' changed';
                expert.count.hidden = changed === 0;
            });
            // The card carries the accent while any of its rows is unsaved, so a long page shows where the work is.
            // Queried rather than walked, because a tab with a pane holds its cards one level deeper.
            const cards = content.querySelectorAll('.card');
            for (let index = 0; index < cards.length; index += 1) {
                cards[index].classList.toggle('card--dirty', cards[index].querySelector('.setting--dirty') !== null);
            }
        }

        // Palette ----------------------------------------------------------------------------------------

        // Every row of this page, so Ctrl+K finds a setting on another tab of the same page and opens it there.
        function paletteItems() {
            const items = [];
            state.page.tabs.forEach(function (tab) {
                tab.cards.forEach(function (card) {
                    card.rows.forEach(function (row) {
                        items.push({
                            id: 'setting:' + row.key,
                            label: row.label,
                            hint: state.page.label + ' / ' + tab.label + (row.expert ? ' / expert' : ''),
                            icon: state.page.icon,
                            group: 'Settings',
                            run: function () {
                                if (!state.tab || state.tab.id !== tab.id) showTab(tab.id, row.key);
                                else focusKey(row.key);
                            }
                        });
                    });
                });
            });
            return items;
        }

        function focusKey(key) {
            const binding = state.owners.get(key);
            if (binding) binding.focus(key);
        }

        renderScope();
        renderTabs();
        renderCards();
        refresh();

        return {
            showTab: showTab,
            focusKey: focusKey,
            destroy: function () {
                state.bindings.forEach(function (binding) {
                    binding.destroy();
                });
                state.bindings = [];
                state.cards.forEach(function (release) {
                    release();
                });
                state.cards = [];
                unsubscribeStore();
                unregisterPalette();
                applyBar.destroy();
            }
        };
    }

    ce.settingsView = {
        routes: function () {
            return layoutPages().map(function (page) {
                return page.id;
            });
        },
        mount: mount
    };
}(window.ce = window.ce || {}));
