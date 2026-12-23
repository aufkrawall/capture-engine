// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Library's full-size picture view: one screenshot over the whole window, with the ones before and after it one key
// away.
//
// It opens fitted to the window, whatever the picture's size. A press on the picture (or Z) switches to its own pixels,
// where the view scrolls and starts at the point that was pressed; another press goes back. Left and Right walk the
// list the Library shows, Home and End go to its ends, and Escape or a press beside the picture closes the view. The
// list is asked for when the view opens, so it is the filtered one the person was looking at.
//
// The pictures are the files themselves over api/v1/library/image, the route the lightbox uses; nothing is scaled on
// the way. Once the picture on screen has arrived, the next one in the direction the person is walking is asked for, and
// then the one on the other side: one at a time, so a picture somebody asks for never waits behind more than one other.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    // `options.address(item)` answers a picture's address, `options.title(item)` its words, `options.closed(item,
    // from)` hears which picture was last on screen and which one the view was opened from.
    function create(options) {
        const picture = dom.el('img', { class: 'viewer__picture', attrs: { alt: '' } });
        const frame = dom.el('div', { class: 'viewer__frame', attrs: { tabindex: '-1' } }, [picture]);
        const title = dom.el('span', { class: 'viewer__title' });
        const place = dom.el('span', { class: 'viewer__place' });
        const problem = dom.el('p', { class: 'viewer__problem', attrs: { role: 'status' }, hidden: true });
        const button = function (label, icon, turn) {
            const node = dom.el('button', {
                class: 'viewer__button' + (turn ? ' viewer__button--' + turn : ''),
                attrs: { type: 'button', 'aria-label': label, title: label }
            }, [ce.icons.create(icon)]);
            return node;
        };
        const tab = dom.el('a', {
            class: 'viewer__link',
            attrs: { target: '_blank', rel: 'noopener', href: '#' },
            text: 'Open in a new tab'
        });
        const close = button('Close', 'close', '');
        const before = button('Previous picture', 'chevron', 'before');
        const after = button('Next picture', 'chevron', 'after');
        const root = dom.el('dialog', { class: 'viewer', attrs: { 'aria-label': 'Screenshot in full size' } }, [
            frame, problem, before, after,
            dom.el('header', { class: 'viewer__bar' }, [title, place, tab, close])
        ]);
        let items = [];
        let index = 0;
        let opened = null;
        let step = 1;          // the direction of the last walk
        let ahead = null;      // the picture being asked for ahead of time

        function dropAhead() {
            if (ahead) ahead.removeAttribute('src');
            ahead = null;
        }

        // Asks for the neighbours of the picture on screen, each once the one before it has been answered.
        function lookAhead(places) {
            dropAhead();
            const at = places.find(function (place) { return place >= 0 && place < items.length; });
            if (at === undefined) return;
            const rest = places.slice(places.indexOf(at) + 1);
            const image = dom.el('img', { attrs: { alt: '' } });
            const done = function () { if (ahead === image) lookAhead(rest); };
            image.addEventListener('load', done);
            image.addEventListener('error', done);
            ahead = image;
            image.src = options.address(items[at]);
        }

        function fit() {
            root.classList.remove('viewer--actual');
        }

        function show(next) {
            if (next < 0 || next >= items.length) return;
            if (next !== index) step = next < index ? -1 : 1;
            index = next;
            dropAhead();
            const item = items[index];
            fit();
            problem.hidden = true;
            picture.hidden = false;
            picture.src = options.address(item);
            picture.alt = options.title(item);
            title.textContent = options.title(item);
            place.textContent = items.length > 1 ? (index + 1) + ' of ' + items.length : '';
            tab.setAttribute('href', options.address(item));
            before.disabled = index === 0;
            after.disabled = index === items.length - 1;
        }

        // The picture's own pixels, with the pressed point kept under the pointer.
        function toggle(event) {
            if (root.classList.contains('viewer--actual')) {
                fit();
                return;
            }
            const box = picture.getBoundingClientRect();
            const atX = event && box.width > 0 ? (event.clientX - box.left) / box.width : 0.5;
            const atY = event && box.height > 0 ? (event.clientY - box.top) / box.height : 0.5;
            root.classList.add('viewer--actual');
            frame.scrollLeft = picture.offsetWidth * atX - frame.clientWidth / 2;
            frame.scrollTop = picture.offsetHeight * atY - frame.clientHeight / 2;
        }

        picture.addEventListener('load', function () { lookAhead([index + step, index - step]); });
        picture.addEventListener('error', function () {
            picture.hidden = true;
            problem.hidden = false;
            problem.textContent = 'This browser cannot show that picture. Open it in your image viewer instead.';
        });
        picture.addEventListener('click', toggle);
        frame.addEventListener('click', function (event) {
            if (event.target === frame) root.close();
        });
        close.addEventListener('click', function () { root.close(); });
        before.addEventListener('click', function () { show(index - 1); });
        after.addEventListener('click', function () { show(index + 1); });
        root.addEventListener('keydown', function (event) {
            const steps = { ArrowLeft: index - 1, ArrowRight: index + 1, Home: 0, End: items.length - 1 };
            // At its own size the arrows scroll the picture, as they do in every scrolling view.
            const scrolls = root.classList.contains('viewer--actual');
            if (Object.prototype.hasOwnProperty.call(steps, event.key) && !scrolls) {
                event.preventDefault();
                show(steps[event.key]);
            } else if (event.key === 'z' || event.key === 'Z') {
                event.preventDefault();
                toggle(null);
            }
        });
        root.addEventListener('close', function () {
            picture.removeAttribute('src');
            dropAhead();
            if (typeof options.closed === 'function') options.closed(items[index], opened);
            items = [];
        });

        return {
            root: root,
            // `item` is the picture it was opened from and `at` its place in `list`, or -1 when the list lost it.
            open: function (list, item, at) {
                opened = item;
                items = at < 0 ? [item] : list;
                index = Math.max(0, at);
                step = 1;
                root.showModal();
                show(Math.max(0, at));
                frame.focus();
            }
        };
    }

    ce.libraryViewer = { create: create };
}(window.ce = window.ce || {}));
