// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The shell: theme, sidebar, navigation, the page and its sections, the connection state, toasts, banners and the
// command palette. The live state chip, the Record button and the search box are js/shell_chrome.js.
//
// Ordering matters and is the reason this file starts with the theme rather than with the DOM: the stored
// preference lives on the server, so boot resolves the OS theme synchronously, paints the shell from it, and
// only then reads GET api/v1/prefs and corrects theme, sidebar width and the last page. A user who runs the
// default "system" preference therefore never sees a wrong theme, and the shell is never painted unstyled.
//
// A page is built by a module (`ce.home` for Home, `ce.games` for Games, `ce.library` for the Library, `ce.benchmarks`
// for Benchmarks, `ce.settingsView` for the five settings pages the layout covers); a page whose module did not load
// keeps an honest empty state. The page's sections are tabs of its own, so the address of a page is
// "#recording/replay" and a reload lands on the same tab.
//
// A refused request is not an exception here: every 4xx becomes a banner carrying the server's sentence, and
// the shell keeps working from what it already has.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    // Every page is a module of its own; the placeholder below is what the shell shows for one whose module did not load,
    // which is the only way a page can be missing from a shipped build.
    // `group` is the sidebar heading a page sits under (none for the everyday pages at the top, `foot` for Settings,
    // which sits at the bottom of the sidebar); `subtitle` is the one line under the page title that says what the
    // page is for. `measure` is the content width the page reads best at (layout.css, `.main[data-measure]`).
    const PAGES = [
        { id: 'home', label: 'Home', icon: 'home', group: '',
          subtitle: 'Whether Capture Engine is ready, the game it hooked and your latest captures.' },
        { id: 'games', label: 'Games', icon: 'games', group: '',
          subtitle: 'The games Capture Engine knows, and how it captures each one.' },
        { id: 'library', label: 'Library', icon: 'library', group: '',
          subtitle: 'Your recordings, replays and screenshots.' },
        { id: 'recording', label: 'Recording', icon: 'recording', group: 'Configure', measure: 'settings',
          subtitle: 'What a recording looks like and where it is saved.' },
        { id: 'audio', label: 'Audio', icon: 'audio', group: 'Configure', measure: 'settings',
          subtitle: 'Which sounds are recorded, on which tracks, and in which format.' },
        { id: 'overlay', label: 'Overlay', icon: 'overlay', group: 'Configure', measure: 'settings',
          subtitle: 'The in-game overlay (including hardware sensors) and the desktop indicator.' },
        { id: 'enhancements', label: 'Enhancements', icon: 'enhancements', group: 'Configure', measure: 'settings',
          subtitle: 'Frame pacing, graphics, DLSS, Unreal Engine 5, and injected tools.' },
        { id: 'benchmarks', label: 'Benchmarks', icon: 'benchmarks', group: 'Tools',
          subtitle: 'Frame-time benchmark runs and saved reports.' },
        { id: 'settings', label: 'Settings', icon: 'settings', group: 'foot', measure: 'settings',
          subtitle: 'Appearance, hotkeys, startup, backups and logs.' }
    ];

    // The five pages the settings layout covers. They are settings pages whether or not the document loaded: a page
    // whose layout failed has the reason to show, and "this page is not built yet" would hide it.
    const SETTINGS_PAGES = ['recording', 'audio', 'overlay', 'enhancements', 'settings'];

    const THEME_ORDER = ['system', 'dark', 'light'];
    const THEME_LABELS = { system: 'System', dark: 'Dark', light: 'Light' };
    const SIDEBAR_ORDER = ['auto', 'rail', 'full'];
    const SIDEBAR_LABELS = { auto: 'Auto', rail: 'Icon rail', full: 'Expanded' };
    const DEFAULT_PREFS = { theme: 'system', sidebar: 'auto', lastPage: 'home', settingsDetail: 'basic',
        thumbnails: 'all' };
    const DETAIL_LEVELS = ['basic', 'advanced'];
    // The choices a page makes for itself and only stores here, the default first (webui_prefs.h): the page asks with
    // `ce.shell.pref(name)`.
    const PAGE_PREFS = {
        gamesView: ['mine', 'find'],
        gamesSort: ['name', 'added', 'injection', 'capture'],
        findSort: ['name', 'store', 'new']
    };
    const THUMBNAIL_ORDER = ['all', 'local', 'off'];
    const THUMBNAIL_LABELS = { all: 'All', local: 'This PC only', off: 'Off' };
    const CONNECTION_TEXT = { live: 'Connected', connecting: 'Connecting', reconnecting: 'Reconnecting' };
    const CONNECTION_TONE = {
        live: 'dot--green',
        connecting: 'dot--amber',
        reconnecting: 'dot--amber',
        closed: 'dot--red'
    };
    // An open tab keeps its session alive, so this mostly follows CaptureEngine exiting or restarting; the idle
    // minute only ends a session no tab was connected to.
    const CLOSED_MESSAGE = 'Capture Engine closed this page. Click the tray icon to open it again.';
    const TOAST_MS = 4000;
    const TOAST_ACTION_MS = 7000;

    const els = {};
    const controls = {};
    let prefs = Object.assign({}, DEFAULT_PREFS);
    let links = new Map();
    let mounted = null;
    let currentPage = 'home';
    let bannerNode = null;
    // The last chord the runtime captured, held for the hotkey capture unit (webui_events.h, the `hotkey` event).
    let lastHotkey = '';

    // Theme and sidebar -------------------------------------------------------------------------------------

    function systemTheme() {
        if (typeof window.matchMedia !== 'function') return 'dark';
        return window.matchMedia('(prefers-color-scheme: dark)').matches ? 'dark' : 'light';
    }

    function resolveTheme(preference) {
        if (preference === 'dark' || preference === 'light') return preference;
        return systemTheme();
    }

    function applyTheme(preference) {
        const preferenceName = THEME_LABELS[preference] ? preference : 'system';
        document.documentElement.dataset.theme = resolveTheme(preferenceName);
        if (controls.theme) setControlLabel(controls.theme, 'Theme: ' + THEME_LABELS[preferenceName]);
    }

    function applySidebar(preference) {
        const preferenceName = SIDEBAR_LABELS[preference] ? preference : 'auto';
        document.documentElement.dataset.sidebar = preferenceName;
        if (controls.sidebar) setControlLabel(controls.sidebar, 'Sidebar: ' + SIDEBAR_LABELS[preferenceName]);
    }

    function watchSystemTheme() {
        if (typeof window.matchMedia !== 'function') return;
        const query = window.matchMedia('(prefers-color-scheme: dark)');
        if (typeof query.addEventListener !== 'function') return;
        query.addEventListener('change', function () {
            if (prefs.theme === 'system') applyTheme('system');
        });
    }

    // Shell chrome ------------------------------------------------------------------------------------------

    function cacheElements() {
        els.nav = document.getElementById('nav');
        els.foot = document.getElementById('sidebar-foot');
        els.tabs = document.getElementById('page-tabs');
        els.content = document.getElementById('content');
        els.title = document.getElementById('page-title');
        els.subtitle = document.getElementById('page-subtitle');
        els.pageActions = document.getElementById('page-actions');
        els.main = document.getElementById('main');
        els.apply = document.getElementById('apply-host');
        els.connectionText = document.getElementById('connection-text');
        els.connectionDot = document.getElementById('connection-dot');
        els.toasts = document.getElementById('toasts');
        els.bannerHost = document.getElementById('banner-host');
    }

    function renderConnection(state) {
        if (!els.connectionText || !els.connectionDot) return;
        const tone = CONNECTION_TONE[state] || CONNECTION_TONE.connecting;
        els.connectionDot.className = 'dot ' + tone;
        els.connectionText.textContent = state === 'closed'
            ? CLOSED_MESSAGE
            : (CONNECTION_TEXT[state] || CONNECTION_TEXT.connecting);
    }

    function toast(message, kind, actions) {
        if (typeof message !== 'string' || message === '' || !els.toasts) return;
        const list = Array.isArray(actions) ? actions.filter(function (item) {
            return item && typeof item.label === 'string' && typeof item.onClick === 'function';
        }) : [];
        let node;
        if (list.length === 0) {
            node = dom.el('div', { class: kind === 'error' ? 'toast toast--error' : 'toast', text: message });
        } else {
            const buttons = list.map(function (action) {
                const button = dom.el('button', {
                    class: 'button button--quiet toast__action',
                    attrs: { type: 'button' },
                    text: action.label
                });
                button.addEventListener('click', function () {
                    action.onClick();
                    node.remove();
                });
                return button;
            });
            node = dom.el('div', {
                class: kind === 'error' ? 'toast toast--error toast--actions' : 'toast toast--actions'
            }, [
                dom.el('span', { class: 'toast__text', text: message }),
                dom.el('div', { class: 'toast__actions' }, buttons)
            ]);
        }
        els.toasts.appendChild(node);
        window.setTimeout(function () {
            node.remove();
        }, list.length === 0 ? TOAST_MS : TOAST_ACTION_MS);
    }

    function fileActions(folder, payload) {
        const data = payloadOf(payload);
        const file = typeof data.file === 'string' ? data.file : '';
        if (file === '') return [];
        function call(route) {
            ce.api.send('POST', route, { folder: folder, name: file }).then(function (result) {
                if (!result || !result.ok) {
                    toast((result && result.message) || 'Could not open that file.', 'error');
                }
            });
        }
        return [
            { label: 'Open', onClick: function () { call('api/v1/library/open'); } },
            { label: 'Show in folder', onClick: function () { call('api/v1/library/reveal'); } }
        ];
    }

    // The page's wording for the events it words itself (`replay`, `screenshot`, `recording`: webui_events.h). A
    // payload the page cannot read becomes no sentence at all rather than "undefined".
    function payloadOf(payload) {
        return payload && typeof payload === 'object' ? payload : {};
    }

    function fileLine(subject, payload) {
        const data = payloadOf(payload);
        const file = typeof data.file === 'string' ? data.file : '';
        return file === '' ? subject : subject + ': ' + file;
    }

    function fileFailed(subject, payload) {
        const data = payloadOf(payload);
        const reason = typeof data.message === 'string' && data.message !== '' ? data.message : 'did not complete';
        return subject + ' failed: ' + reason;
    }

    function screenshotLine(payload) {
        const data = payloadOf(payload);
        const count = typeof data.count === 'number' ? data.count : 0;
        if (count > 1) return count + ' screenshots saved';
        return fileLine('Screenshot saved', payload);
    }

    function banner(message) {
        if (typeof message !== 'string' || message === '' || !els.bannerHost) return;
        if (bannerNode) {
            bannerNode.remove();
            bannerNode = null;
        }
        const text = dom.el('p', { class: 'banner__text', text: message });
        const dismiss = dom.el('button', { class: 'button button--quiet', attrs: { type: 'button' } }, [
            ce.icons.create('close'),
            dom.el('span', { text: 'Dismiss' })
        ]);
        bannerNode = dom.el('div', { class: 'banner', attrs: { role: 'alert' } }, [text, dismiss]);
        dismiss.addEventListener('click', function () {
            if (bannerNode) bannerNode.remove();
            bannerNode = null;
        });
        els.bannerHost.appendChild(bannerNode);
    }

    // Sidebar -----------------------------------------------------------------------------------------------

    // The everyday pages first, then a heading per group; Settings goes to the foot of the sidebar, above the theme
    // button and the connection state.
    function buildNav() {
        links = new Map();
        let group = '';
        PAGES.forEach(function (page) {
            const link = dom.el('a', {
                class: 'nav-item',
                attrs: { href: '#' + page.id, title: page.label }
            }, [
                ce.icons.create(page.icon),
                dom.el('span', { class: 'nav__label', text: page.label })
            ]);
            links.set(page.id, link);
            if (page.group === 'foot') {
                els.foot.insertBefore(link, els.foot.firstChild);
                return;
            }
            if (page.group !== group) {
                group = page.group;
                if (group !== '') els.nav.appendChild(dom.el('div', { class: 'nav__group', text: group }));
            }
            els.nav.appendChild(link);
        });
    }

    function setControlLabel(control, label) {
        control.label.textContent = label;
        control.button.setAttribute('title', label);
        control.button.setAttribute('aria-label', label);
    }

    function buildControl(iconName, label, onClick) {
        const text = dom.el('span', { class: 'nav__label', text: label });
        const button = dom.el('button', {
            class: 'nav-item',
            attrs: { type: 'button', title: label, 'aria-label': label },
            on: { click: onClick }
        }, [ce.icons.create(iconName), text]);
        return { button: button, label: text };
    }

    // The theme is one click away on every page; the sidebar width lives in Settings > Appearance and the palette,
    // because the breakpoint already picks it and a second button for it only crowded the foot.
    function buildSideControls() {
        controls.theme = buildControl('contrast', 'Theme: ' + THEME_LABELS[prefs.theme], cycleTheme);
        const connection = document.getElementById('connection');
        els.foot.insertBefore(controls.theme.button, connection);
    }

    function pickTheme(next) {
        if (!THEME_LABELS[next]) return;
        applyTheme(next);
        savePrefs({ theme: next });
    }

    function pickSidebar(next) {
        if (!SIDEBAR_LABELS[next]) return;
        applySidebar(next);
        savePrefs({ sidebar: next });
    }

    function pickThumbnails(next) {
        prefs.thumbnails = next;
        ce.thumbnails.setMode(next);
        savePrefs({ thumbnails: next });
    }

    function cycleTheme() {
        const next = THEME_ORDER[(THEME_ORDER.indexOf(prefs.theme) + 1) % THEME_ORDER.length];
        pickTheme(next);
    }

    function cycleSidebar() {
        const next = SIDEBAR_ORDER[(SIDEBAR_ORDER.indexOf(prefs.sidebar) + 1) % SIDEBAR_ORDER.length];
        pickSidebar(next);
    }

    // The two view preferences as rows of the Appearance page. They are the page's own settings, not keys of the
    // settings file, so the shell builds them here and the layout only says where the card goes.
    function segmentedField(label, help, values, labels, current, onPick) {
        const group = dom.el('div', { class: 'segmented', attrs: { role: 'radiogroup', 'aria-label': label } });
        const buttons = values.map(function (value) {
            const button = dom.el('button', {
                class: 'segmented__option',
                attrs: { type: 'button', role: 'radio', 'aria-checked': current === value ? 'true' : 'false' },
                text: labels[value]
            });
            button.addEventListener('click', function () {
                buttons.forEach(function (item) {
                    item.setAttribute('aria-checked', item === button ? 'true' : 'false');
                });
                onPick(value);
            });
            group.appendChild(button);
            return button;
        });
        return dom.el('div', { class: 'setting' }, [
            dom.el('div', { class: 'setting__head' }, [
                dom.el('div', { class: 'setting__words' }, [
                    dom.el('span', { class: 'setting__label', text: label }),
                    dom.el('p', { class: 'setting__help', text: help })
                ]),
                dom.el('div', { class: 'setting__control' }, [group])
            ])
        ]);
    }

    function prefsCard() {
        return dom.el('div', { class: 'card__stack' }, [
            segmentedField('Theme', 'System follows the Windows setting.', THEME_ORDER, THEME_LABELS, prefs.theme,
                pickTheme),
            segmentedField('Sidebar', 'Auto follows the width of the window.', SIDEBAR_ORDER, SIDEBAR_LABELS,
                prefs.sidebar, pickSidebar),
            segmentedField('Thumbnails', 'The pictures of your captures on Home and in the Library. "This PC only" ' +
                'leaves out files on network drives, where generating them can be slow.', THUMBNAIL_ORDER,
            THUMBNAIL_LABELS, prefs.thumbnails, pickThumbnails)
        ]);
    }

    // Pages -------------------------------------------------------------------------------------------------

    function findPage(id) {
        if (typeof id !== 'string') return null;
        for (let index = 0; index < PAGES.length; index += 1) {
            if (PAGES[index].id === id) return PAGES[index];
        }
        return null;
    }

    function markCurrent() {
        links.forEach(function (link, id) {
            if (id === currentPage) link.setAttribute('aria-current', 'page');
            else link.removeAttribute('aria-current');
        });
    }

    // "#recording/replay": the page, then the section of it the layout names.
    function readRoute() {
        const raw = typeof location.hash === 'string' ? location.hash.replace(/^#/, '') : '';
        const parts = raw.split('/');
        return { page: findPage(parts[0]) ? parts[0] : '', tab: parts.length > 1 ? parts[1] : '' };
    }

    function writeRoute(pageId, tabId) {
        const hash = '#' + pageId + (tabId ? '/' + tabId : '');
        if (location.hash === hash) return;
        // replaceState, not location.hash: switching a section is not a new document, and a hash change would
        // remount the page under the pointer.
        if (window.history && typeof window.history.replaceState === 'function') {
            window.history.replaceState(null, '', hash);
        } else {
            location.hash = hash;
        }
    }

    function placeholder(page) {
        const body = [dom.el('p', { class: 'empty', text: page.later || 'This page is not built yet.' })];
        const card = dom.el('article', { class: 'card' }, [
            dom.el('header', { class: 'card__head' }, [dom.el('h2', { class: 'card__title', text: page.label })]),
            dom.el('div', { class: 'card__body' }, body)
        ]);
        return dom.el('div', { class: 'page' }, [card]);
    }

    // A settings page is one the plan places settings on, not one the layout happens to list: an empty or broken
    // layout is exactly the case where the page has to speak, so the view mounts and reports what went wrong.
    function settingsPage(id) {
        if (SETTINGS_PAGES.indexOf(id) < 0) return false;
        return Boolean(ce.settingsView) && typeof ce.settingsView.mount === 'function';
    }

    function mountPage(id, focus, tab) {
        const page = findPage(id) || findPage('home');
        if (mounted && typeof mounted.destroy === 'function') mounted.destroy();
        mounted = null;
        currentPage = page.id;
        dom.clear(els.content);
        if (els.tabs) dom.clear(els.tabs);
        if (els.apply) dom.clear(els.apply);
        if (els.pageActions) dom.clear(els.pageActions);
        els.title.textContent = page.label;
        if (els.subtitle) els.subtitle.textContent = page.subtitle || '';
        if (els.main) els.main.dataset.measure = page.measure || 'wide';
        if (els.main) els.main.dataset.page = page.id;
        document.title = page.label + ' - Capture Engine';
        markCurrent();
        if (page.id === 'home' && ce.home && typeof ce.home.mount === 'function') {
            mounted = ce.home.mount(els.content) || null;
        } else if (page.id === 'games' && ce.games && typeof ce.games.mount === 'function') {
            mounted = ce.games.mount(els.content) || null;
        } else if (page.id === 'library' && ce.library && typeof ce.library.mount === 'function') {
            mounted = ce.library.mount(els.content) || null;
        } else if (page.id === 'benchmarks' && ce.benchmarks && typeof ce.benchmarks.mount === 'function') {
            mounted = ce.benchmarks.mount(els.content) || null;
        } else if (settingsPage(page.id)) {
            mounted = ce.settingsView.mount(els.content, {
                page: page.id,
                tab: tab || '',
                tabHost: els.tabs,
                onTab: function (pageId, tabId) {
                    writeRoute(pageId, tabId);
                }
            });
        } else {
            els.content.appendChild(placeholder(page));
        }
        els.content.scrollTop = 0;
        if (focus) els.content.focus();
        if (prefs.lastPage !== page.id) savePrefs({ lastPage: page.id });
    }

    function navigate(id) {
        const page = findPage(id);
        if (!page) return;
        const route = readRoute();
        if (route.page === page.id) {
            mountPage(page.id, true, route.tab);
            return;
        }
        location.hash = '#' + page.id;
    }

    // Command palette ---------------------------------------------------------------------------------------

    function palettePages() {
        return PAGES.map(function (page) {
            return {
                id: 'page:' + page.id,
                label: page.label,
                hint: 'Page',
                icon: page.icon,
                group: 'Pages',
                run: function () {
                    navigate(page.id);
                }
            };
        });
    }

    function paletteActions() {
        return [
            {
                id: 'action:theme',
                label: 'Switch the theme',
                hint: 'Now: ' + THEME_LABELS[prefs.theme],
                icon: 'contrast',
                group: 'Actions',
                run: cycleTheme
            },
            {
                id: 'action:sidebar',
                label: 'Change the sidebar width',
                hint: 'Now: ' + SIDEBAR_LABELS[prefs.sidebar],
                icon: 'sidebar',
                group: 'Actions',
                run: cycleSidebar
            },
            {
                id: 'action:thumbnails',
                label: 'Change which captures have thumbnails',
                hint: 'Now: ' + THUMBNAIL_LABELS[prefs.thumbnails],
                icon: 'library',
                group: 'Actions',
                run: function () {
                    navigate('settings');
                    if (mounted && typeof mounted.showTab === 'function') mounted.showTab('appearance');
                }
            },
            {
                id: 'action:settings-file',
                label: 'Open the settings file',
                hint: 'Open config.ini in your editor',
                icon: 'settings',
                group: 'Actions',
                run: function () {
                    ce.api.command('config/open', {}).then(function (result) {
                        if (!result.ok) toast(result.message, 'error');
                    });
                }
            }
        ];
    }

    function openSetting(pageId, tabId, rowKey) {
        if (currentPage === pageId && mounted && typeof mounted.showTab === 'function') {
            mounted.showTab(tabId, rowKey);
            return;
        }
        mountPage(pageId, false, tabId);
        writeRoute(pageId, tabId);
        if (mounted && typeof mounted.focusKey === 'function') mounted.focusKey(rowKey);
    }

    function paletteAllSettings() {
        const layout = ce.store && typeof ce.store.layout === 'function' ? ce.store.layout() : null;
        if (!layout || !Array.isArray(layout.pages)) return [];
        const items = [];
        layout.pages.forEach(function (page) {
            (page.tabs || []).forEach(function (tab) {
                (tab.cards || []).forEach(function (card) {
                    (card.rows || []).forEach(function (row) {
                        items.push({
                            id: 'setting:' + row.key,
                            label: row.label,
                            key: row.key,
                            keywords: row.help || '',
                            hint: page.label + ' / ' + tab.label + (row.expert ? ' / advanced' : ''),
                            icon: page.icon,
                            group: 'Settings',
                            run: function () {
                                openSetting(page.id, tab.id, row.key);
                            }
                        });
                    });
                });
            });
        });
        return items;
    }

    // A game profile by its name or by the program it selects. Choosing one edits it: on a page whose rows a profile can
    // override the scope switches in place, anywhere else the Recording page opens on it, as the Games page's Edit does.
    function paletteProfiles() {
        return (ce.store && typeof ce.store.scopes === 'function' ? ce.store.scopes() : []).filter(function (scope) {
            return scope.name !== 'global';
        }).map(function (scope) {
            return {
                id: 'profile:' + scope.name,
                label: scope.label,
                key: scope.selectors.join(' '),
                hint: scope.selectors.length > 0 ? scope.selectors[0] : 'Game profile',
                icon: 'games',
                group: 'Game profiles',
                run: function () {
                    ce.store.setScope(scope.name);
                    if (currentPage === 'settings' || !settingsPage(currentPage)) navigate('recording');
                }
            };
        });
    }

    function startPalette() {
        ce.palette.create();
        ce.palette.register('pages', palettePages);
        ce.palette.register('profiles', paletteProfiles);
        ce.palette.register('actions', paletteActions);
        ce.palette.register('settings', paletteAllSettings);
        ce.palette.register('setup', ce.platformSetup.paletteItems);
    }

    // Preferences -------------------------------------------------------------------------------------------

    function loadPrefs() {
        return ce.api.prefs().then(function (result) {
            if (!result.ok) {
                if (result.status >= 400) banner(result.message);
                return Object.assign({}, DEFAULT_PREFS);
            }
            const data = result.data || {};
            const pages = {};
            Object.keys(PAGE_PREFS).forEach(function (name) {
                if (PAGE_PREFS[name].indexOf(data[name]) >= 0) pages[name] = data[name];
            });
            return Object.assign(pages, {
                theme: THEME_LABELS[data.theme] ? data.theme : DEFAULT_PREFS.theme,
                sidebar: SIDEBAR_LABELS[data.sidebar] ? data.sidebar : DEFAULT_PREFS.sidebar,
                lastPage: findPage(data.lastPage) ? data.lastPage : DEFAULT_PREFS.lastPage,
                settingsDetail: DETAIL_LEVELS.indexOf(data.settingsDetail) >= 0
                    ? data.settingsDetail : DEFAULT_PREFS.settingsDetail,
                thumbnails: THUMBNAIL_LABELS[data.thumbnails] ? data.thumbnails : DEFAULT_PREFS.thumbnails
            });
        });
    }

    function savePrefs(patch) {
        prefs = Object.assign({}, prefs, patch);
        return ce.api.putPrefs(patch).then(function (result) {
            if (!result.ok && result.status >= 400) banner(result.message);
            return result;
        });
    }

    // Boot --------------------------------------------------------------------------------------------------

    function startEvents() {
        ce.api.on('connection', renderConnection);
        ce.api.on('toast', function (payload) {
            const text = payload && typeof payload.text === 'string' ? payload.text : '';
            toast(text, payload && payload.kind === 'error' ? 'error' : 'info');
        });
        // A saved clip or a taken screenshot is the page's own news: the tray words its balloon itself, the page words
        // its toast from the event, so one fact is one notification (webui_events.h documents both payloads).
        ce.api.on('replay', function (payload) {
            const failed = payloadOf(payload).ok === false;
            toast(failed ? fileFailed('Replay save', payload) : fileLine('Replay saved', payload),
                  failed ? 'error' : 'info', failed ? [] : fileActions('replays', payload));
        });
        ce.api.on('screenshot', function (payload) {
            const failed = payloadOf(payload).ok === false;
            toast(failed ? fileFailed('Screenshot', payload) : screenshotLine(payload), failed ? 'error' : 'info',
                  failed ? [] : fileActions('screenshots', payload));
        });
        // A recording that ends is worth a toast; started and stopped only say what the 4 Hz status frame carries, and
        // the Home page re-reads its snapshot from those (home.js owns the timer).
        // A stream leaves no file: its state events, which always come first, say which id was one.
        let streamId = null;
        ce.api.on('recording', function (payload) {
            const data = payloadOf(payload);
            const phase = typeof data.phase === 'string' ? data.phase : '';
            if (data.mode === 'stream') streamId = data.recordingId;
            const streamed = streamId !== null && data.recordingId === streamId;
            if (phase === 'finalized' && streamed) {
                toast('Stream ended', 'info');
            } else if (phase === 'finalized') {
                toast(fileLine('Recording saved', payload), 'info', fileActions('recordings', payload));
            } else if (phase === 'recovered') {
                toast(fileLine('Recovered an interrupted recording', payload), 'info',
                      fileActions('recordings', payload));
            } else if (phase === 'failed') {
                toast(fileFailed(streamed ? 'Stream' : 'Recording', payload), 'error');
            }
        });
        // A settings revision the page did not write means someone else saved: the editor reloads so it cannot
        // apply over a revision it never saw. The revision the payload carries tells the two apart - this tab's own
        // apply already moved the store to it - so a save of its own does not drop a draft nobody discarded.
        ce.api.on('settings', function (payload) {
            const revision = payload && typeof payload.revision === 'number' ? payload.revision : null;
            const known = ce.store && typeof ce.store.revision === 'function' ? ce.store.revision() : null;
            if (revision !== null && revision === known) return;
            // Any scope, not only the visible one: a reload drops every draft, so it waits until none holds work.
            if (currentPage !== 'home' && settingsPage(currentPage) && !ce.store.anyDirty()) {
                ce.store.reload();
            }
        });
        // A finished command: a settings apply waits for its own request's answer (js/command_wait.js).
        ce.api.on('command', function (payload) {
            if (ce.commands) ce.commands.finish(payload);
        });
        // The chord the runtime captured goes to the row that armed the capture (js/hotkey_capture.js), which writes it
        // into that row's draft and disarms it; the shell also remembers it (ce.shell.hotkey()). "" is a capture that
        // was canceled or timed out. Without this hand-over a capture never ended on the page.
        ce.api.on('hotkey', function (payload) {
            lastHotkey = payload && typeof payload.combo === 'string' ? payload.combo : '';
            if (ce.hotkeyCapture && typeof ce.hotkeyCapture.event === 'function') ce.hotkeyCapture.event(payload);
        });
        ce.api.connect();
    }

    function bindKeyboard() {
        document.addEventListener('keydown', function (event) {
            // A capture owns the keyboard while it runs: one that still reaches the page is the combination being
            // recorded, so the shell must not take Ctrl+K as its own shortcut (js/hotkey_capture.js's active(), which
            // the tab strip and the apply bar ask too).
            if (ce.hotkeyCapture && ce.hotkeyCapture.active()) return;
            const key = typeof event.key === 'string' ? event.key.toLowerCase() : '';
            if (key === 'k' && (event.ctrlKey || event.metaKey)) {
                event.preventDefault();
                ce.palette.toggle();
            }
        });
        window.addEventListener('hashchange', function () {
            const route = readRoute();
            mountPage(route.page || 'home', true, route.tab);
        });
        document.addEventListener('visibilitychange', function () {
            if (document.hidden) return;
            if (ce.api.connection() === 'closed') ce.api.reconnect();
        });
    }

    function start() {
        cacheElements();
        ce.shell = {
            toast: toast,
            banner: banner,
            navigate: navigate,
            page: function () {
                return currentPage;
            },
            // The last captured chord, for the hotkey rows a later unit adds; "" is a canceled or timed-out capture.
            hotkey: function () {
                return lastHotkey;
            },
            prefsCard: prefsCard,
            // The top bar's slot for the current page's own controls (a settings page's scope and Advanced switch);
            // cleared on every page change.
            pageActions: function () {
                return els.pageActions || null;
            },
            pref: function (name) {
                return prefs[name] || PAGE_PREFS[name][0];
            },
            setPref: function (name, value) {
                savePrefs({ [name]: value });
            },
            // Whether the settings pages show their advanced rows: a stored page preference, like the theme.
            advanced: function () {
                return prefs.settingsDetail === 'advanced';
            },
            setAdvanced: function (on) {
                savePrefs({ settingsDetail: on ? 'advanced' : 'basic' });
            }
        };
        applyTheme('system');
        applySidebar('auto');
        renderConnection('connecting');
        watchSystemTheme();
        startPalette();
        bindKeyboard();

        const prefsLoaded = loadPrefs().then(function (loaded) {
            prefs = loaded;
            applyTheme(prefs.theme);
            applySidebar(prefs.sidebar);
            ce.thumbnails.setMode(prefs.thumbnails);
            buildNav();
            buildSideControls();
        });
        const settingsLoaded = ce.store && typeof ce.store.load === 'function'
            ? ce.store.load()
            : Promise.resolve(false);
        const devicesLoaded = ce.devices && typeof ce.devices.load === 'function'
            ? ce.devices.load()
            : Promise.resolve(false);
        Promise.all([prefsLoaded, settingsLoaded, devicesLoaded]).then(function () {
            const route = readRoute();
            mountPage(route.page || prefs.lastPage, false, route.tab);
            if (ce.chrome && typeof ce.chrome.mount === 'function') ce.chrome.mount();
            startEvents();
            // The first-run wizard sits over the page that just opened, and only while the settings say the setup has
            // not been done: js/wizard.js decides from [UI] first_run_done in the snapshot.
            if (ce.wizard && typeof ce.wizard.openIfNeeded === 'function') ce.wizard.openIfNeeded();
        }).catch(function () {
            banner('The page could not load. Open it again from the tray icon.');
        });
    }

    try {
        start();
    } catch (error) {
        banner('The page could not load. Open it again from the tray icon.');
    }
}(window.ce = window.ce || {}));
