// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Overlay page's preview pane (frontend/webui/webui_overlay_api.h): the overlay's own CPU raster path, painted
// over a backdrop, so a row can be judged by its picture instead of by its name.
//
// Three rules shape this file. The picture is the runtime's, never a second implementation in the page: the route
// answers straight-alpha BGRA and this file only swaps the red and blue bytes into the order putImageData takes.
// The pane never blocks a row: a request is coalesced to one per 120 ms, an answer that a newer request has replaced
// is dropped, and no control is ever disabled while one is in flight, so typing in a row stays immediate even when the
// runtime is slow. And the backdrop is a choice the page owns: three patterns drawn in CSS, plus one file the user
// picks in the browser, which is read by the browser and never named to the server (invariant 3 - a user path is the
// desktop-user agent's to read, and this pane does not need it).
//
// Motion comes from tokens.css and the pane adds none of its own, so `prefers-reduced-motion` reaches it through the
// same tokens every other surface uses: the picture simply appears where it is, and no state is animated.
//
// The pane sits on the In-game tab, because what it draws is the in-game panel: the desktop indicator and the sensors
// are other surfaces with no picture here, and a pane beside their rows would show something they do not change.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    // The route and its three samples, which are CE_OVERLAY_SAMPLE_* in the wire contract.
    const ROUTE = 'api/v1/overlay/preview';
    const SAMPLES = { 0: 'Normal', 1: 'Frame generation', 2: 'Encoder overload' };
    const BACKDROPS = { dark: 'Dark', bright: 'Bright', checker: 'Checker', image: 'Your screenshot' };
    // One request per settled change: a slider dragged across the page asks for one picture, not one per pixel.
    const DEBOUNCE_MS = 120;
    // The canvas a pane asks for. A preview is a picture for a page, not a frame: 960 x 540 keeps the answer at about
    // 2 MiB and the overlay's own layout reads exactly as it does in a game at that shape. The runtime may answer a
    // smaller canvas, and the headers it sends are what this pane sizes itself from.
    const ASK_WIDTH = 960;
    const ASK_HEIGHT = 540;
    // The section the renderer draws. Only these keys are carried as a draft, because a preview of another section is
    // a picture that does not change.
    const SECTION_PREFIX = 'overlay.';

    function mount() {
        // The intrinsic size is what the pane asks for, so the frame has the picture's shape before the first answer
        // arrives; the answer's own headers replace it, because the runtime clamps its canvas.
        const canvas = dom.el('canvas', {
            class: 'preview__canvas',
            attrs: {
                role: 'img',
                'aria-label': 'The overlay as it would appear in a game',
                width: String(ASK_WIDTH),
                height: String(ASK_HEIGHT)
            }
        });
        const backdropImage = dom.el('img', { class: 'preview__backdrop', attrs: { alt: '' } });
        backdropImage.hidden = true;
        const frame = dom.el('div', { class: 'preview__frame', attrs: { 'data-backdrop': 'dark' } },
            [backdropImage, canvas]);
        const status = dom.el('p', { class: 'preview__status', attrs: { role: 'status' } });
        status.hidden = true;
        const file = dom.el('input', {
            class: 'input preview__file',
            attrs: { type: 'file', accept: 'image/*', 'aria-label': 'A screenshot to paint behind the overlay' }
        });
        file.hidden = true;

        const sampleSwitcher = switcher('Sample', SAMPLES, function (value) {
            sample = value;
            schedule();
        }, '0');
        const backdropSwitcher = switcher('Backdrop', BACKDROPS, function (value) {
            backdrop = value;
            chooseBackdrop();
        }, 'dark');

        const node = dom.el('div', { class: 'preview' }, [
            dom.el('div', { class: 'preview__controls' }, [
                control('Sample', sampleSwitcher.node),
                control('Backdrop', backdropSwitcher.node)
            ]),
            frame,
            status,
            file,
            dom.el('p', {
                class: 'card__hint',
                text: 'Drawn from the settings on this page, including the changes you have not applied yet. ' +
                    'Choosing one of your own screenshots reads that file in the browser; it is never sent anywhere.'
            })
        ]);

        let sample = '0';
        let backdrop = 'dark';
        let timer = 0;
        let newest = 0;
        let objectUrl = '';
        let chosenFile = null;
        let destroyed = false;

        // One radiogroup of choices from a fixed table, built with the editor's own group so the keyboard behaviour is
        // the editor's as well.
        function switcher(label, labels, onPick, initial) {
            const group = dom.el('div', {
                class: 'segmented',
                attrs: { role: 'radiogroup', 'aria-label': label }
            });
            const radios = ce.rows.choiceGroup({ key: '', value_labels: labels }, {
                entry: { values: [] },
                onChange: onPick
            }, 'segmented__option');
            radios.buttons.forEach(function (item) {
                group.appendChild(item.button);
            });
            group.addEventListener('keydown', radios.onKeydown);
            radios.set(initial, false);
            return { node: group };
        }

        function control(label, group) {
            return dom.el('div', { class: 'preview__control' }, [
                dom.el('span', { class: 'preview__legend', text: label }),
                group
            ]);
        }

        function say(text) {
            status.textContent = text;
            status.hidden = text === '';
        }

        function applyBackdrop() {
            frame.setAttribute('data-backdrop', backdrop);
            file.hidden = backdrop !== 'image';
            backdropImage.hidden = backdrop !== 'image' || objectUrl === '';
        }

        // The screenshot is held as the file the browser handed over, not as its object URL: the URL exists while the
        // picture is on screen and is released the moment another backdrop replaces it, so nothing of the user's file
        // stays alive behind a CSS pattern. Coming back to the screenshot re-reads the file the page already has.
        function chooseBackdrop() {
            if (backdrop === 'image') {
                if (chosenFile && objectUrl === '') {
                    objectUrl = URL.createObjectURL(chosenFile);
                    backdropImage.src = objectUrl;
                }
            } else if (objectUrl !== '') {
                URL.revokeObjectURL(objectUrl);
                objectUrl = '';
                backdropImage.removeAttribute('src');
            }
            applyBackdrop();
        }

        // The picture a failed answer must not leave behind: an error message beside the last image reads as if that
        // image were the answer.
        function clear() {
            const context = canvas.getContext('2d');
            if (context) context.clearRect(0, 0, canvas.width, canvas.height);
        }

        // The pending [Overlay] values of the scope on screen, which the renderer layers over the saved ones so the
        // pane shows a change before Apply. The wire carries text, not a removal: a reset key therefore travels as the
        // schema's default text when the schema describes one, and is left out when it does not. Two things therefore
        // make the renderer read the saved settings rather than the draft: a key the schema does not describe, and a
        // value the store refuses, which the facade skips when it opens the draft.
        function draftValues() {
            const values = {};
            const lines = ce.store && typeof ce.store.diff === 'function' ? ce.store.diff() : [];
            lines.forEach(function (line) {
                if (String(line.key).toLowerCase().indexOf(SECTION_PREFIX) !== 0) return;
                if (line.kind === 'removed') {
                    const entry = ce.store.entry(line.key);
                    if (entry) values[line.key] = String(entry.default);
                    return;
                }
                values[line.key] = String(ce.store.value(line.key));
            });
            return values;
        }

        function address() {
            const parts = ['sample=' + sample, 'width=' + ASK_WIDTH, 'height=' + ASK_HEIGHT];
            const draft = draftValues();
            if (Object.keys(draft).length > 0) parts.push('draft=' + encodeURIComponent(JSON.stringify(draft)));
            return ROUTE + '?' + parts.join('&');
        }

        // The canvas the runtime actually rendered: it clamps an edge of its own, so the answer's headers decide the
        // size and the request only asks.
        function sizeOf(result) {
            const headers = result.headers;
            if (!headers || typeof headers.get !== 'function') return { width: 0, height: 0 };
            const width = Number.parseInt(headers.get('X-CE-Width') || '', 10);
            const height = Number.parseInt(headers.get('X-CE-Height') || '', 10);
            return {
                width: Number.isFinite(width) ? width : 0,
                height: Number.isFinite(height) ? height : 0
            };
        }

        // The runtime's bytes into the canvas: BGRA to the RGBA order ImageData takes.
        function paint(result) {
            const size = sizeOf(result);
            const width = size.width;
            const height = size.height;
            const expected = width * height * 4;
            if (width <= 0 || height <= 0 || !Number.isFinite(expected)) return false;
            if (!result.buffer || result.buffer.byteLength < expected) return false;
            const source = new Uint8Array(result.buffer, 0, expected);
            const rgba = new Uint8ClampedArray(expected);
            for (let index = 0; index < expected; index += 4) {
                rgba[index] = source[index + 2];
                rgba[index + 1] = source[index + 1];
                rgba[index + 2] = source[index];
                rgba[index + 3] = source[index + 3];
            }
            if (canvas.width !== width || canvas.height !== height) {
                canvas.width = width;
                canvas.height = height;
            }
            const context = canvas.getContext('2d');
            if (!context) return false;
            context.clearRect(0, 0, width, height);
            context.putImageData(new ImageData(rgba, width, height), 0, 0);
            return true;
        }

        function load() {
            timer = 0;
            if (destroyed) return;
            newest += 1;
            const id = newest;
            frame.setAttribute('aria-busy', 'true');
            ce.api.bytes(address()).then(function (result) {
                // A newer request owns the picture now: an older answer must not overwrite it.
                if (destroyed || id !== newest) return;
                frame.removeAttribute('aria-busy');
                if (!result.ok) {
                    clear();
                    say(result.message || 'The preview is not available right now.');
                    return;
                }
                if (!paint(result)) {
                    clear();
                    say('The preview came back without a picture.');
                    return;
                }
                say('');
            }, function () {
                if (destroyed || id !== newest) return;
                frame.removeAttribute('aria-busy');
                clear();
                say('The preview could not be loaded.');
            });
        }

        function schedule() {
            if (destroyed) return;
            window.clearTimeout(timer);
            timer = window.setTimeout(load, DEBOUNCE_MS);
        }

        file.addEventListener('change', function () {
            const picked = file.files && file.files.length > 0 ? file.files[0] : null;
            chosenFile = picked;
            if (objectUrl !== '') {
                URL.revokeObjectURL(objectUrl);
                objectUrl = '';
                backdropImage.removeAttribute('src');
            }
            if (!picked) {
                applyBackdrop();
                return;
            }
            objectUrl = URL.createObjectURL(picked);
            backdropImage.src = objectUrl;
            applyBackdrop();
        });

        const release = ce.store.subscribe(function (kind) {
            if (kind === 'edit' || kind === 'scope' || kind === 'reload' || kind === 'apply' || kind === 'import') {
                schedule();
            }
        });

        applyBackdrop();
        load();

        return {
            node: node,
            destroy: function () {
                destroyed = true;
                window.clearTimeout(timer);
                release();
                if (objectUrl !== '') URL.revokeObjectURL(objectUrl);
                objectUrl = '';
                chosenFile = null;
            }
        };
    }

    ce.cards.register('overlay_preview', { pane: true, build: mount });
}(window.ce = window.ce || {}));
