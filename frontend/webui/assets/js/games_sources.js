// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Games page's other two ways to find a game (the web UI plan, section 10: "Add game (Installed, Recently detected,
// Running windows, Manual)"), beside the installed list js/games.js draws:
//
// - Recently detected: the processes the runtime hooked recently (`GET api/v1/games/recent`). The runtime knows a
//   process by its name only, so "Use" fills the form with that name, and the profile it adds captures the game without
//   a program to start (webui_games_api.h, POST add).
// - Running now: the programs with a window open, asked of the desktop-user agent (`GET api/v1/games/running`), largest
//   window first, each with the anti-cheat suggestion the agent made for its folders. It is read when the tab opens and
//   when Refresh is pressed, never on a timer: what a person has open is looked at only when they ask.
//
// Both lists hand a row to the same `onUse` the installed list uses, so every way of finding a game ends in the one Add
// game form, and the person still presses Add game and sees what will be written. Text reaches the DOM only through
// js/dom.js.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const ROUTES = { recent: 'api/v1/games/recent', running: 'api/v1/games/running' };
    const TABS = [
        { id: 'installed', label: 'Installed' },
        { id: 'recent', label: 'Recently detected' },
        { id: 'running', label: 'Running now' }
    ];
    const GRAPHICS_LABELS = Object.freeze({
        d3d8: 'Direct3D 8',
        d3d9: 'Direct3D 9',
        d3d10: 'Direct3D 10',
        d3d11: 'Direct3D 11',
        d3d12: 'Direct3D 12',
        vulkan: 'Vulkan',
        opengl: 'OpenGL',
        ddraw: 'DirectDraw'
    });

    function pick(source, name) {
        return source && typeof source[name] === 'string' ? source[name] : '';
    }

    // The program's file name without its extension: the name a profile gets when nothing better is known.
    function stemOf(path) {
        const name = String(path || '').split(/[\\/]/).pop() || '';
        const dot = name.lastIndexOf('.');
        return dot > 0 ? name.slice(0, dot) : name;
    }

    function rowNode(words, action) {
        return dom.el('li', { class: 'games__row' }, [
            dom.el('div', { class: 'games__words' }, words),
            dom.el('div', { class: 'games__actions' }, [action])
        ]);
    }

    function useButton(owner, onClick) {
        const button = dom.el('button', {
            class: owner === '' ? 'button button--primary' : 'button button--quiet',
            attrs: { type: 'button' },
            text: owner === '' ? 'Use' : 'Added: ' + owner
        });
        if (owner !== '') button.disabled = true;
        else button.addEventListener('click', onClick);
        return button;
    }

    function recentRow(target, onUse) {
        const process = pick(target, 'process');
        const owner = pick(target, 'profile');
        const rawApi = pick(target, 'graphicsApi');
        const apiLabel = Object.prototype.hasOwnProperty.call(GRAPHICS_LABELS, rawApi) ? GRAPHICS_LABELS[rawApi] : rawApi;
        const facts = [apiLabel, target && target.injected ? 'injected' : 'not injected']
            .filter(function (word) { return word !== '' && word !== 'none'; }).join(', ');
        return rowNode([
            dom.el('span', { class: 'games__name', text: process }),
            dom.el('p', { class: 'games__meta', text: facts === '' ? 'Detected recently' : 'Detected recently: ' + facts })
        ], useButton(owner, function () {
            onUse({
                executable: process,
                name: stemOf(process),
                safety: 'none',
                sentence: '',
                hint: 'Capture Engine knows this game by its name only, so the profile captures it but cannot start ' +
                    'it. Type the program path or choose its folder to start it from here.'
            });
        }));
    }

    function runningRow(entry, onUse) {
        const title = pick(entry, 'title');
        const executable = pick(entry, 'executable');
        const owner = pick(entry, 'profile');
        const safe = pick(entry, 'safety') === 'safe';
        const words = [
            dom.el('span', { class: 'games__name', text: title === '' ? stemOf(executable) : title }),
            dom.el('p', { class: 'games__meta', text: executable })
        ];
        if (safe) {
            words.push(dom.el('div', { class: 'games__badges' }, [
                dom.el('span', { class: 'badge badge--safe' }, [
                    ce.icons.create('shield'),
                    dom.el('span', { text: 'Anti-cheat detected (no injection)' })
                ])
            ]));
        }
        const sentence = pick(entry, 'sentence');
        if (sentence !== '') words.push(dom.el('p', { class: 'games__sentence', text: sentence }));
        return rowNode(words, useButton(owner, function () {
            onUse({
                executable: executable,
                name: title !== '' ? title.slice(0, 64) : stemOf(executable),
                safety: safe ? 'safe' : 'none',
                sentence: sentence
            });
        }));
    }

    // Adds the tab strip to the installed card and the two panels beside its list. `installed` is js/games.js's card
    // ({ root, list, sentence, rescan }); the strip shows one panel at a time and the installed one is the first.
    function attach(installed, onUse) {
        const strip = dom.el('div', { class: 'segmented games__tabs', attrs: { role: 'tablist' } });
        const panels = {};
        const buttons = {};
        const recentList = dom.el('ul', { class: 'games__list' });
        const recentNote = dom.el('p', { class: 'card__hint' });
        const runningList = dom.el('ul', { class: 'games__list' });
        const runningNote = dom.el('p', { class: 'card__hint' });
        const refresh = dom.el('button', { class: 'button', attrs: { type: 'button' }, text: 'Refresh' });
        panels.recent = dom.el('div', { class: 'games__panel', hidden: true }, [recentNote, recentList]);
        panels.running = dom.el('div', { class: 'games__panel', hidden: true }, [
            dom.el('div', { class: 'card__actions' }, [refresh]), runningNote, runningList
        ]);
        let active = 'installed';
        let runningBusy = false;

        function loadRecent() {
            recentNote.textContent = 'Reading the games Capture Engine hooked recently…';
            ce.api.send('GET', ROUTES.recent).then(function (result) {
                dom.clear(recentList);
                const targets = result.ok && result.data && Array.isArray(result.data.targets) ? result.data.targets : [];
                targets.forEach(function (target) { recentList.appendChild(recentRow(target, onUse)); });
                recentNote.textContent = !result.ok ? result.message
                    : (targets.length === 0 ? 'No game has been hooked since Capture Engine started.' : '');
                recentNote.hidden = recentNote.textContent === '';
            });
        }

        function loadRunning() {
            if (runningBusy) return;
            runningBusy = true;
            refresh.disabled = true;
            runningNote.hidden = false;
            runningNote.textContent = 'Looking at the programs on your desktop…';
            ce.api.send('GET', ROUTES.running).then(function (result) {
                runningBusy = false;
                refresh.disabled = false;
                dom.clear(runningList);
                const data = result.ok && result.data ? result.data : {};
                const windows = Array.isArray(data.windows) ? data.windows : [];
                windows.forEach(function (entry) { runningList.appendChild(runningRow(entry, onUse)); });
                let note = result.ok ? pick(data, 'sentence') : result.message;
                if (data.truncated === true) {
                    note = 'The ' + windows.length + ' largest of ' + data.total + ' program windows are listed.';
                }
                runningNote.textContent = note;
                runningNote.hidden = note === '';
            });
        }
        refresh.addEventListener('click', loadRunning);

        function select(id) {
            active = id;
            TABS.forEach(function (tab) {
                buttons[tab.id].setAttribute('aria-selected', tab.id === id ? 'true' : 'false');
                buttons[tab.id].setAttribute('aria-checked', tab.id === id ? 'true' : 'false');
            });
            installed.list.hidden = id !== 'installed' || installed.list.childNodes.length === 0;
            installed.sentence.hidden = id !== 'installed' || installed.sentence.textContent === '';
            installed.rescan.hidden = id !== 'installed';
            panels.recent.hidden = id !== 'recent';
            panels.running.hidden = id !== 'running';
            if (id === 'recent') loadRecent();
            if (id === 'running') loadRunning();
        }

        TABS.forEach(function (tab) {
            const button = dom.el('button', {
                class: 'segmented__option',
                attrs: { type: 'button', role: 'tab', 'aria-selected': 'false', 'data-tab': tab.id },
                text: tab.label
            });
            button.addEventListener('click', function () { select(tab.id); });
            buttons[tab.id] = button;
            strip.appendChild(button);
        });
        const body = installed.list.parentNode;
        body.insertBefore(strip, body.firstChild);
        body.appendChild(panels.recent);
        body.appendChild(panels.running);
        buttons.installed.setAttribute('aria-selected', 'true');
        buttons.installed.setAttribute('aria-checked', 'true');

        return {
            // The installed list re-renders on every listing; it stays hidden while another tab is open.
            refresh: function () {
                if (active !== 'installed') {
                    installed.list.hidden = true;
                    installed.sentence.hidden = true;
                }
                if (active === 'recent') loadRecent();
            }
        };
    }

    ce.gamesSources = { attach: attach };
}(window.ce = window.ce || {}));
