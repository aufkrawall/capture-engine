// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The shell: theme, sidebar, navigation, placeholders, page mounting, the connection footer, toasts, banners
// and the command palette.
//
// Ordering matters and is the reason this file starts with the theme rather than with the DOM: the stored
// preference lives on the server, so boot resolves the OS theme synchronously, paints the shell from it, and
// only then reads GET api/v1/prefs and corrects theme, sidebar width and the last page. A user who runs the
// default "system" preference therefore never sees a wrong theme, and the shell is never painted unstyled.
//
// A refused request is not an exception here: every 4xx becomes a banner carrying the server's sentence, and
// the shell keeps working from what it already has.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    // Pages this build does not have yet say so and what to use instead (llm-wiki/webui-plan.md section 13: the
    // settings editor is Slice 1B, games 1C, the overlay preview 1D, the library 2, benchmarks 3). `settingsFile`
    // offers the settings file, which is where those settings live until their page exists.
    const SETTINGS_LATER = 'These settings cannot be changed here yet. Until they can, they are in CaptureEngine\'s ' +
        'settings file, and most changes apply as soon as it is saved.';
    const PAGES = [
        { id: 'home', label: 'Home', icon: 'home' },
        { id: 'games', label: 'Games', icon: 'games', settingsFile: true,
          later: 'Game profiles cannot be edited here yet. Until they can, they are in CaptureEngine\'s ' +
              'settings file.' },
        { id: 'recording', label: 'Recording', icon: 'recording', settingsFile: true, later: SETTINGS_LATER },
        { id: 'audio', label: 'Audio', icon: 'audio', settingsFile: true, later: SETTINGS_LATER },
        { id: 'overlay', label: 'Overlay', icon: 'overlay', settingsFile: true, later: SETTINGS_LATER },
        { id: 'enhancements', label: 'Enhancements', icon: 'enhancements', settingsFile: true,
          later: SETTINGS_LATER },
        { id: 'library', label: 'Library', icon: 'library',
          later: 'Recordings, replays and screenshots are not listed here yet. They are in your output folder.' },
        { id: 'benchmarks', label: 'Benchmarks', icon: 'benchmarks',
          later: 'Benchmark results cannot be compared here yet. Each run writes its own report next to your ' +
              'recordings.' },
        { id: 'settings', label: 'Settings', icon: 'settings', settingsFile: true,
          later: 'Theme and sidebar are at the bottom of the sidebar. Hotkeys, startup and backups cannot be ' +
              'changed here yet; they are in CaptureEngine\'s settings file.' }
    ];

    const THEME_ORDER = ['system', 'dark', 'light'];
    const THEME_LABELS = { system: 'System', dark: 'Dark', light: 'Light' };
    const SIDEBAR_ORDER = ['auto', 'rail', 'full'];
    const SIDEBAR_LABELS = { auto: 'Auto', rail: 'Icon rail', full: 'Expanded' };
    const DEFAULT_PREFS = { theme: 'system', sidebar: 'auto', lastPage: 'home' };
    const CONNECTION_TEXT = { live: 'Live', connecting: 'Connecting', reconnecting: 'Reconnecting' };
    const CONNECTION_TONE = {
        live: 'dot--green',
        connecting: 'dot--amber',
        reconnecting: 'dot--amber',
        closed: 'dot--red'
    };
    // An open tab keeps its session alive, so this mostly follows CaptureEngine exiting or restarting; the idle
    // minute only ends a session no tab was connected to.
    const CLOSED_MESSAGE = 'CaptureEngine closed this page. Click the tray icon to open it again.';
    const TOAST_MS = 4000;

    const els = {};
    const controls = {};
    let prefs = Object.assign({}, DEFAULT_PREFS);
    let links = new Map();
    let palette = null;
    let mounted = null;
    let currentPage = 'home';
    let bannerNode = null;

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
        els.content = document.getElementById('content');
        els.title = document.getElementById('page-title');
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

    function toast(message, kind) {
        if (typeof message !== 'string' || message === '' || !els.toasts) return;
        const node = dom.el('div', { class: kind === 'error' ? 'toast toast--error' : 'toast', text: message });
        els.toasts.appendChild(node);
        window.setTimeout(function () {
            node.remove();
        }, TOAST_MS);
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
            bannerNode.remove();
            bannerNode = null;
        });
        els.bannerHost.appendChild(bannerNode);
    }

    // Sidebar -----------------------------------------------------------------------------------------------

    function buildNav() {
        links = new Map();
        PAGES.forEach(function (page) {
            const link = dom.el('a', {
                class: 'nav-item',
                attrs: { href: '#' + page.id, title: page.label }
            }, [
                ce.icons.create(page.icon),
                dom.el('span', { class: 'nav__label', text: page.label })
            ]);
            links.set(page.id, link);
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

    function buildSideControls() {
        controls.theme = buildControl('contrast', 'Theme: ' + THEME_LABELS[prefs.theme], cycleTheme);
        controls.sidebar = buildControl('sidebar', 'Sidebar: ' + SIDEBAR_LABELS[prefs.sidebar], cycleSidebar);
        els.foot.appendChild(controls.theme.button);
        els.foot.appendChild(controls.sidebar.button);
    }

    function cycleTheme() {
        const next = THEME_ORDER[(THEME_ORDER.indexOf(prefs.theme) + 1) % THEME_ORDER.length];
        applyTheme(next);
        savePrefs({ theme: next });
    }

    function cycleSidebar() {
        const next = SIDEBAR_ORDER[(SIDEBAR_ORDER.indexOf(prefs.sidebar) + 1) % SIDEBAR_ORDER.length];
        applySidebar(next);
        savePrefs({ sidebar: next });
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

    function placeholder(page) {
        const body = [dom.el('p', { class: 'empty', text: page.later || 'This page is not built yet.' })];
        if (page.settingsFile) {
            const open = dom.el('button', {
                class: 'button button--primary',
                attrs: { type: 'button' },
                text: 'Open settings file'
            });
            open.addEventListener('click', function () {
                open.disabled = true;
                ce.api.command('config/open', {}).then(function (result) {
                    open.disabled = false;
                    if (!result.ok) toast(result.message, 'error');
                });
            });
            body.push(dom.el('div', { class: 'card__actions' }, [open]));
        }
        const card = dom.el('article', { class: 'card' }, [
            dom.el('header', { class: 'card__head' }, [dom.el('h2', { class: 'card__title', text: page.label })]),
            dom.el('div', { class: 'card__body' }, body)
        ]);
        return dom.el('div', { class: 'page' }, [card]);
    }

    function mountPage(id, focus) {
        const page = findPage(id) || findPage('home');
        if (mounted && typeof mounted.destroy === 'function') mounted.destroy();
        mounted = null;
        currentPage = page.id;
        dom.clear(els.content);
        els.title.textContent = page.label;
        document.title = page.label + ' - CaptureEngine';
        markCurrent();
        if (page.id === 'home' && ce.home && typeof ce.home.mount === 'function') {
            mounted = ce.home.mount(els.content) || null;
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
        if (location.hash === '#' + page.id) {
            mountPage(page.id, true);
            return;
        }
        location.hash = '#' + page.id;
    }

    // Command palette ---------------------------------------------------------------------------------------

    function buildPalette() {
        const input = dom.el('input', {
            class: 'input palette__input',
            attrs: {
                type: 'text',
                placeholder: 'Jump to a page',
                'aria-label': 'Jump to a page',
                autocomplete: 'off',
                spellcheck: 'false'
            }
        });
        const list = dom.el('ul', { class: 'palette__list', attrs: { role: 'listbox', 'aria-label': 'Pages' } });
        const dialog = dom.el('dialog', { class: 'palette', attrs: { 'aria-label': 'Command palette' } },
            [input, list]);
        document.body.appendChild(dialog);

        const state = { results: [], active: 0 };

        // A browser without <dialog> support gets the attribute fallback rather than a TypeError.
        function openDialog() {
            input.value = '';
            state.active = 0;
            paint();
            if (typeof dialog.showModal === 'function') dialog.showModal();
            else dialog.setAttribute('open', '');
            input.focus();
        }

        function closeDialog() {
            if (typeof dialog.close === 'function') dialog.close();
            else dialog.removeAttribute('open');
        }

        function choose(index) {
            const page = state.results[index];
            if (!page) return;
            closeDialog();
            navigate(page.id);
        }

        function paint() {
            dom.clear(list);
            const query = input.value.trim().toLowerCase();
            state.results = PAGES.filter(function (page) {
                return query === '' || page.label.toLowerCase().indexOf(query) >= 0;
            });
            if (state.results.length === 0) {
                state.active = 0;
                list.appendChild(dom.el('li', { class: 'palette__empty', text: 'No page matches' }));
                return;
            }
            state.active = Math.min(state.active, state.results.length - 1);
            state.results.forEach(function (page, index) {
                const item = dom.el('li', {
                    class: 'palette__item',
                    attrs: {
                        role: 'option',
                        'aria-selected': index === state.active ? 'true' : 'false',
                        id: 'palette-option-' + page.id
                    },
                    on: {
                        click: function () {
                            choose(index);
                        }
                    }
                }, [ce.icons.create(page.icon), dom.el('span', { text: page.label })]);
                list.appendChild(item);
            });
            const active = list.children[state.active];
            if (active) input.setAttribute('aria-activedescendant', active.id);
        }

        function move(step) {
            if (state.results.length === 0) return;
            state.active = (state.active + step + state.results.length) % state.results.length;
            paint();
        }

        input.addEventListener('input', function () {
            state.active = 0;
            paint();
        });

        input.addEventListener('keydown', function (event) {
            if (event.key === 'ArrowDown') {
                event.preventDefault();
                move(1);
            } else if (event.key === 'ArrowUp') {
                event.preventDefault();
                move(-1);
            } else if (event.key === 'Enter') {
                event.preventDefault();
                choose(state.active);
            }
        });

        dialog.addEventListener('close', function () {
            input.removeAttribute('aria-activedescendant');
        });

        return {
            open: openDialog,
            close: closeDialog,
            isOpen: function () {
                return dialog.open === true || dialog.hasAttribute('open');
            }
        };
    }

    function togglePalette() {
        if (!palette) return;
        if (palette.isOpen()) {
            palette.close();
            return;
        }
        palette.open();
    }

    // Preferences -------------------------------------------------------------------------------------------

    function loadPrefs() {
        return ce.api.prefs().then(function (result) {
            if (!result.ok) {
                if (result.status >= 400) banner(result.message);
                return Object.assign({}, DEFAULT_PREFS);
            }
            const data = result.data || {};
            return {
                theme: THEME_LABELS[data.theme] ? data.theme : DEFAULT_PREFS.theme,
                sidebar: SIDEBAR_LABELS[data.sidebar] ? data.sidebar : DEFAULT_PREFS.sidebar,
                lastPage: findPage(data.lastPage) ? data.lastPage : DEFAULT_PREFS.lastPage
            };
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
        ce.api.connect();
    }

    function bindKeyboard() {
        document.addEventListener('keydown', function (event) {
            const key = typeof event.key === 'string' ? event.key.toLowerCase() : '';
            if (key === 'k' && (event.ctrlKey || event.metaKey)) {
                event.preventDefault();
                togglePalette();
            }
        });
        window.addEventListener('hashchange', function () {
            const page = findPage(location.hash.slice(1));
            mountPage(page ? page.id : 'home', true);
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
            }
        };
        applyTheme('system');
        applySidebar('auto');
        renderConnection('connecting');
        watchSystemTheme();
        palette = buildPalette();
        bindKeyboard();

        loadPrefs().then(function (loaded) {
            prefs = loaded;
            applyTheme(prefs.theme);
            applySidebar(prefs.sidebar);
            buildNav();
            buildSideControls();
            const fromHash = findPage(location.hash.slice(1));
            mountPage(fromHash ? fromHash.id : prefs.lastPage);
            startEvents();
        }).catch(function () {
            banner('The page could not be prepared. Open it again from the tray icon.');
        });
    }

    try {
        start();
    } catch (error) {
        banner('The page could not be prepared. Open it again from the tray icon.');
    }
}(window.ce = window.ce || {}));
