// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Inline SVG icons for the shell.
//
// Every icon is a 16x16 viewBox drawn with a 1.5px stroke in currentColor and no fill, built with
// createElementNS here rather than shipped as a file: no icon font, no sprite sheet, no network image, and no
// emoji or unicode glyph in any label. The only absolute URL in the file is the SVG namespace, which is an
// identifier the parser resolves internally and never fetches.
//
// Icons are decorative by contract: each one carries aria-hidden and focusable="false", so the label next to
// it is what a screen reader announces.

(function (ce) {
    'use strict';

    const SVG_NS = 'http://www.w3.org/2000/svg';

    const SHAPES = {
        home: [
            { tag: 'path', d: 'M2.5 7.6 8 2.9l5.5 4.7' },
            { tag: 'path', d: 'M4.2 7.1V13h7.6V7.1' }
        ],
        games: [
            { tag: 'rect', x: 1.8, y: 5.2, width: 12.4, height: 6.6, rx: 2.4 },
            { tag: 'path', d: 'M4.9 8.5h1.6M5.7 7.7v1.6' },
            { tag: 'circle', cx: 10.4, cy: 8.5, r: 0.9 }
        ],
        recording: [
            { tag: 'circle', cx: 8, cy: 8, r: 5.4 },
            { tag: 'circle', cx: 8, cy: 8, r: 1.9 }
        ],
        audio: [
            { tag: 'path', d: 'M3.2 6.3h2L8 3.5v9L5.2 9.7H3.2Z' },
            { tag: 'path', d: 'M10.4 6.2a2.7 2.7 0 0 1 0 3.6' },
            { tag: 'path', d: 'M12.3 4.7a5 5 0 0 1 0 6.6' }
        ],
        overlay: [
            { tag: 'rect', x: 2.2, y: 2.7, width: 8.6, height: 6.4, rx: 1.4 },
            { tag: 'path', d: 'M5.6 12.4h5.4a1.4 1.4 0 0 0 1.4-1.4V6.5' }
        ],
        enhancements: [
            { tag: 'path', d: 'M8 2.4l1.5 4.1 4.1 1.5-4.1 1.5L8 13.6l-1.5-4.1L2.4 8l4.1-1.5Z' }
        ],
        library: [
            { tag: 'path', d: 'M4.3 3v10M7.9 3v10M11.5 3.5l1.4 9.3' }
        ],
        benchmarks: [
            { tag: 'path', d: 'M2.6 13.4h10.8' },
            { tag: 'path', d: 'M5 13.4V8.2M8 13.4V4.6M11 13.4v-3.2' }
        ],
        settings: [
            { tag: 'circle', cx: 8, cy: 8, r: 2.2 },
            { tag: 'path', d: 'M8 1.9v1.7M8 12.4v1.7M1.9 8h1.7M12.4 8h1.7' },
            { tag: 'path', d: 'M3.7 3.7l1.2 1.2M11.1 11.1l1.2 1.2M12.3 3.7l-1.2 1.2M4.9 11.1l-1.2 1.2' }
        ],
        shield: [
            { tag: 'path', d: 'M8 2.2l4.6 1.8v4c0 2.7-1.9 4.6-4.6 5.4-2.7-.8-4.6-2.7-4.6-5.4V4Z' }
        ],
        check: [
            { tag: 'path', d: 'M3.4 8.3 6.4 11.3 12.6 4.9' }
        ],
        contrast: [
            { tag: 'circle', cx: 8, cy: 8, r: 5.3 },
            { tag: 'path', d: 'M8 2.7v10.6' },
            { tag: 'path', d: 'M8 2.7a5.3 5.3 0 0 1 0 10.6Z' }
        ],
        sidebar: [
            { tag: 'rect', x: 2.2, y: 3.2, width: 11.6, height: 9.6, rx: 1.4 },
            { tag: 'path', d: 'M6.2 3.2v9.6' }
        ],
        close: [
            { tag: 'path', d: 'M4.4 4.4l7.2 7.2M11.6 4.4l-7.2 7.2' }
        ],
        folder: [
            { tag: 'path', d: 'M2.2 5.4a1.2 1.2 0 0 1 1.2-1.2h2.4l1.4 1.6h5.4a1.2 1.2 0 0 1 1.2 1.2v4.4a1.2 1.2 0 0 1-1.2 1.2H3.4a1.2 1.2 0 0 1-1.2-1.2Z' }
        ],
        question: [
            { tag: 'circle', cx: 8, cy: 8, r: 5.3 },
            { tag: 'path', d: 'M6.3 6.4a1.7 1.7 0 1 1 2.3 1.6c-.4.2-.6.5-.6.9' },
            { tag: 'path', d: 'M8 10.7v0.01' }
        ]
    };

    // An attribute name that starts with "on" is an inline event handler.
    const ON_ATTRIBUTE = /^on/i;

    function shape(descriptor) {
        const node = document.createElementNS(SVG_NS, descriptor.tag);
        Object.keys(descriptor).forEach(function (name) {
            if (name === 'tag') return;
            // Attribute names here come from a literal descriptor, and an on* name is refused anyway.
            if (ON_ATTRIBUTE.test(name)) return;
            node.setAttribute(name, String(descriptor[name]));
        });
        return node;
    }

    function create(name) {
        const descriptor = Object.prototype.hasOwnProperty.call(SHAPES, name) ? SHAPES[name] : SHAPES.question;
        const svg = document.createElementNS(SVG_NS, 'svg');
        svg.setAttribute('viewBox', '0 0 16 16');
        svg.setAttribute('width', '16');
        svg.setAttribute('height', '16');
        svg.setAttribute('fill', 'none');
        svg.setAttribute('stroke', 'currentColor');
        svg.setAttribute('stroke-width', '1.5');
        svg.setAttribute('stroke-linecap', 'round');
        svg.setAttribute('stroke-linejoin', 'round');
        svg.setAttribute('aria-hidden', 'true');
        svg.setAttribute('focusable', 'false');
        svg.setAttribute('class', 'icon');
        descriptor.forEach(function (item) {
            svg.appendChild(shape(item));
        });
        return svg;
    }

    ce.icons = {
        create: create
    };
}(window.ce = window.ce || {}));
