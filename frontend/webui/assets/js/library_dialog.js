// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Library lightbox's own markup: the <dialog> a tile opens, its footer of actions, the rename form and the audio
// switcher's frame. js/library.js is the page that drives it - which file is open, what the player does with it, what the
// probe answered, which action a press becomes - and this module is the nodes alone, which is what keeps the page inside
// the repository's line ceiling without a second place that decides anything.
//
// The footer carries four actions, and the two that are easy to confuse are named apart on purpose: "Open in your
// player" hands the file to the program Windows associates with it (the agent's `open_external`), and "Show in folder"
// opens an Explorer window with the file selected (the agent's `reveal`). Neither is the other's fallback.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    // The dialog and its footer, wired to the actions the page passes in: rename, reveal, open and recycle.
    function build(actions) {
        const title = dom.el('h2', { class: 'library__title' });
        const kind = dom.el('span', { class: 'badge' });
        const stage = dom.el('div', { class: 'library__stage' });
        const sentence = dom.el('p', { class: 'library__sentence' });
        // The audio switcher: a label and one <select> of the tracks the probe reported. It is hidden until the probe
        // answers with more than one track, because a control that cannot change anything is a lie with a handle on it.
        const trackSelect = dom.el('select', { class: 'library__track-select', attrs: { 'aria-label': 'Audio track' } });
        const tracks = dom.el('div', { class: 'library__tracks', hidden: true }, [
            dom.el('label', { class: 'library__track-label', text: 'Audio' }),
            trackSelect
        ]);
        const facts = dom.el('dl', { class: 'library__facts' });
        const input = dom.el('input', { class: 'library__input', attrs: { type: 'text', 'aria-label': 'New name' } });
        const save = dom.el('button', { class: 'button', attrs: { type: 'submit' }, text: 'Save' });
        const cancel = dom.el('button', { class: 'button button--quiet', attrs: { type: 'button' }, text: 'Cancel' });
        const rename = dom.el('form', { class: 'library__rename', hidden: true }, [input, save, cancel]);
        const renameButton = dom.el('button', { class: 'button', attrs: { type: 'button' }, text: 'Rename' });
        const revealButton = dom.el('button', { class: 'button', attrs: { type: 'button' }, text: 'Show in folder' });
        const openButton = dom.el('button', {
            class: 'button',
            attrs: { type: 'button' },
            text: 'Open in your player'
        });
        const recycleButton = dom.el('button', {
            class: 'button button--quiet',
            attrs: { type: 'button' },
            text: 'Move to Recycle Bin'
        });
        const saveCopy = dom.el('a', {
            class: 'button button--quiet',
            attrs: { download: '', href: '#', hidden: true },
            text: 'Save a copy'
        });
        const closeButton = dom.el('button', {
            class: 'button button--quiet',
            attrs: { type: 'button' },
            text: 'Close'
        });
        const root = dom.el('dialog', { class: 'library__dialog' }, [
            dom.el('header', { class: 'library__dialog-head' }, [title, kind]),
            stage,
            sentence,
            facts,
            tracks,
            rename,
            dom.el('footer', { class: 'library__actions' },
                [renameButton, revealButton, openButton, recycleButton, saveCopy, closeButton])
        ]);
        closeButton.addEventListener('click', function () {
            root.close();
        });
        cancel.addEventListener('click', function () {
            rename.hidden = true;
        });
        rename.addEventListener('submit', function (event) {
            event.preventDefault();
            actions.rename(input.value, sentence, save);
        });
        renameButton.addEventListener('click', function () {
            rename.hidden = !rename.hidden;
            if (!rename.hidden) input.focus();
        });
        revealButton.addEventListener('click', function () {
            actions.reveal(revealButton, sentence);
        });
        openButton.addEventListener('click', function () {
            actions.open(openButton, sentence);
        });
        recycleButton.addEventListener('click', function () {
            actions.recycle(recycleButton, sentence);
        });
        return {
            root: root,
            title: title,
            kind: kind,
            stage: stage,
            sentence: sentence,
            tracks: tracks,
            trackSelect: trackSelect,
            facts: facts,
            input: input,
            rename: rename,
            renameButton: renameButton,
            revealButton: revealButton,
            openButton: openButton,
            recycleButton: recycleButton,
            saveCopy: saveCopy,
            footer: root.querySelector('.library__actions')
        };
    }

    ce.library = ce.library || {};
    ce.library.dialog = { build: build };
}(window.ce = window.ce || {}));
