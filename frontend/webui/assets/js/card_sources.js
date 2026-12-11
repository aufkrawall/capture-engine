// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The card sources a settings layout may name (frontend/webui/webui_layout.h, IsPageSource): a card whose body a page
// module builds instead of a plain column of rows.
//
// The registry is what lets the layout name a card the settings view knows nothing about, and what lets a page module
// arrive without that view growing a branch per card: a module registers a factory under a source name, the layout
// names the source, and the settings view asks here when its own three cards (the theme, the settings file and the
// backup card) are not the answer.
//
// A source is one of two kinds. A pane names no key and is rendered in its own sticky column beside the cards, which
// is the Overlay page's preview. A view names the rows it presents and lays them out its own way, which is the DLSS
// preset grid and the third-party load order.
//
// A factory answers `{ node, destroy, focus }`. It owns whatever it subscribes to, so a tab that renders again destroys
// the previous card instead of leaving a second listener behind, and a card whose module is missing says so instead of
// leaving an empty frame. `focus(key)` is what the settings view registers in place of the binding it builds itself, so
// the command palette reaches a row inside a card the page built (js/settings_view.js `focusKey`).

(function (ce) {
    'use strict';

    const SOURCES = new Map();

    function register(name, spec) {
        if (typeof name !== 'string' || name === '' || typeof spec !== 'object' || spec === null) return;
        if (typeof spec.build !== 'function') return;
        SOURCES.set(name, { pane: spec.pane === true, build: spec.build });
    }

    function has(name) {
        return typeof name === 'string' && SOURCES.has(name);
    }

    function isPane(name) {
        const source = SOURCES.get(name);
        return Boolean(source) && source.pane;
    }

    // The card a layout names, or null when no module registered it: the settings view turns that into a sentence, so
    // a layout that outruns the page never shows an empty card.
    function build(name, rows) {
        const source = SOURCES.get(name);
        if (!source) return null;
        const built = source.build(Array.isArray(rows) ? rows : []);
        if (!built || !built.node) return null;
        return {
            node: built.node,
            destroy: typeof built.destroy === 'function' ? built.destroy : function () {},
            focus: typeof built.focus === 'function' ? built.focus : null,
            nodeFor: typeof built.nodeFor === 'function' ? built.nodeFor : null
        };
    }

    ce.cards = {
        register: register,
        has: has,
        isPane: isPane,
        build: build
    };
}(window.ce = window.ce || {}));
