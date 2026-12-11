// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The two Enhancements cards the layout hands to a view instead of a column of rows.
//
// The DLSS presets are one grid, because a preset is chosen per quality mode and a single column of six selects hides
// that the modes are a set: `dlss_matrix` lays the rows the card names out as a grid of cells, each cell the ordinary
// row the editor builds, so the values, the words and the bounds stay where they always come from - the schema through
// js/rows.js and the layout. The third-party tools are one ordered list, because their order is the setting:
// `third_party_list` renders the rows the card names as numbered steps, and the custom DLL list keeps its chips and
// writes through the same apply flow every other row uses.
//
// Neither view knows a key, a value or a bound. A view that had to name one would be a second copy of the schema.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    // One grid of rows. The cells are the rows themselves, so a row keeps its label, its unit, its validation and its
    // "not applied yet" line without this file knowing what it edits.
    function buildMatrix(rows) {
        const binding = ce.rowBinding.mount(rows);
        const grid = dom.el('div', { class: 'preset-matrix', attrs: { role: 'group' } });
        binding.nodes.forEach(function (node) {
            grid.appendChild(node);
        });
        return {
            node: grid,
            destroy: binding.destroy,
            nodeFor: binding.nodeFor,
            // The card's rows stay reachable for the command palette, exactly as a card of plain rows is: the settings
            // view registers this in the same owner map it fills for its own bindings.
            focus: binding.focus
        };
    }

    // The load order as an ordered list. The browser numbers the steps, so the order on the page is the order of the
    // layout and neither can drift from the other.
    function buildLoadOrder(rows) {
        const binding = ce.rowBinding.mount(rows);
        const list = dom.el('ol', { class: 'load-order' });
        binding.nodes.forEach(function (node) {
            list.appendChild(dom.el('li', { class: 'load-order__step' }, [node]));
        });
        const node = dom.el('div', { class: 'load-order__frame' }, [
            list,
            dom.el('p', {
                class: 'card__hint',
                text: 'Entries are loaded in this order when Capture Engine hooks a game. Adding or removing one ' +
                    'takes effect after you apply changes below.'
            })
        ]);
        return {
            node: node,
            destroy: binding.destroy,
            nodeFor: binding.nodeFor,
            focus: binding.focus
        };
    }

    ce.cards.register('dlss_matrix', { build: buildMatrix });
    ce.cards.register('third_party_list', { build: buildLoadOrder });
}(window.ce = window.ce || {}));
