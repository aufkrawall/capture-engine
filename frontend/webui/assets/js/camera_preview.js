// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Recording page's Face camera pane (frontend/webui/webui_camera_api.h): one frame from the camera the Camera row
// names, beside the placement rows that decide where that camera sits in the recording.
//
// Four rules shape this file, and they are the Overlay pane's rules applied to a device instead of a canvas:
//
// * The picture is the runtime's. The route answers straight-alpha BGRA and this file only swaps the red and blue bytes
//   into the order putImageData takes, then sizes the canvas from the answer's own X-CE headers - the frame is the
//   device's, not the size this file asked for.
// * No polling and no storm. A request is made when the Camera row's value changes (once per settled change, 120 ms)
//   or when Refresh is pressed, never on a timer, and at most one is in flight: a second device waits for the first
//   answer instead of opening a second camera. The row is never disabled and no control is blocked while it loads.
// * Every state a camera can be in reads as one sentence: a recording that owns the device answers 409 with its own
//   note, a missing camera 404, a runtime without the preview 503. A tab with no camera named and a tab with no camera
//   at all both stay usable - the rows beside this pane never depend on it.
// * Nothing of the user's leaves the page: the settings row holds the device, and the request carries that text and
//   the two edges, nothing else.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    // The route and the row: the device the pane shows and the only input a request is built from.
    const ROUTE = 'api/v1/camera/preview';
    const DEVICE_KEY = 'FaceCamera.device';
    // The canvas this pane asks for. A camera picture is a still for a page, so 640 x 360 is what the request names and
    // the answer's headers are what the canvas becomes: a device that answers 4:3 is painted 4:3.
    const ASK_WIDTH = 640;
    const ASK_HEIGHT = 360;
    // One request per settled device: the Camera row is a text field, and this is a picture, not a live view.
    const DEBOUNCE_MS = 120;
    // The store changes that can change the device this pane shows: an edit, a scope switch, a reload, an apply or an
    // import. A change to any other row arrives here too and costs no request - the device text is compared first.
    const STORE_KINDS = ['edit', 'scope', 'reload', 'apply', 'import'];

    function mount() {
        // The intrinsic size is the request, so the frame has a shape before the first answer arrives; the answer's own
        // headers replace it, because the frame is the device's.
        const canvas = dom.el('canvas', {
            class: 'camera__canvas',
            attrs: {
                role: 'img',
                'aria-label': 'The camera as it would appear in a recording',
                width: String(ASK_WIDTH),
                height: String(ASK_HEIGHT)
            }
        });
        const frame = dom.el('div', { class: 'camera__frame' }, [canvas]);
        const deviceLine = dom.el('p', { class: 'camera__device' });
        const refresh = dom.el('button', {
            class: 'button button--quiet',
            attrs: { type: 'button' },
            text: 'Refresh'
        });
        const status = dom.el('p', { class: 'camera__status', attrs: { role: 'status' } });
        status.hidden = true;

        const node = dom.el('div', { class: 'camera' }, [
            dom.el('div', { class: 'camera__head' }, [deviceLine, refresh]),
            frame,
            status,
            dom.el('p', {
                class: 'card__hint',
                text: 'A still frame from the camera the Camera row names, so a corner or a size can be judged ' +
                    'before it is recorded. It is asked for when that row changes and when you press Refresh, ' +
                    'never on a timer, and only one request is open at a time.'
            })
        ]);

        let timer = 0;
        let newest = 0;
        let inFlight = false;
        let pending = false;
        let lastSeen = '';
        let destroyed = false;

        // The camera the row holds, in the scope on screen: a draft value shows the picture the draft would record.
        function device() {
            if (!ce.store || typeof ce.store.value !== 'function') return '';
            return String(ce.store.value(DEVICE_KEY) || '').trim();
        }

        // The row's own word for "the camera the settings name": "default" is its schema default, the route matches it
        // case-insensitively, and the row's help calls it "Automatic" rather than by the token.
        const AUTOMATIC = 'default';

        // The name above the picture, in the row's own words. A row that holds the settings' word for the configured
        // camera is labelled with the word the row's help uses for it, because "Camera: default" beside a picture is a
        // token rather than a camera; an empty row is labelled with what the pane does for it, which is nothing: no
        // request is made, so it must not be labelled as if a picture were on its way.
        function label() {
            const name = device();
            if (name === '') {
                deviceLine.textContent = 'No camera named yet';
            } else if (name.toLowerCase() === AUTOMATIC) {
                deviceLine.textContent = 'Camera: Automatic';
            } else {
                deviceLine.textContent = 'Camera: ' + name;
            }
        }

        function say(text) {
            status.textContent = text;
            status.hidden = text === '';
        }

        // The picture a failed answer must not leave behind: a note beside the last frame reads as if that frame were
        // the answer.
        function clear() {
            const context = canvas.getContext('2d');
            if (context) context.clearRect(0, 0, canvas.width, canvas.height);
        }

        function address(name) {
            return ROUTE + '?device=' + encodeURIComponent(name) + '&width=' + ASK_WIDTH + '&height=' + ASK_HEIGHT;
        }

        // The frame the runtime actually answered: a device has its own size, so the headers decide the canvas.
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
            label();
            const name = device();
            if (name === '') {
                clear();
                say('');
                frame.removeAttribute('aria-busy');
                return;
            }
            if (inFlight) {
                // At most one request: the newer device waits for the answer that is open, and takes its turn below.
                pending = true;
                return;
            }
            inFlight = true;
            pending = false;
            newest += 1;
            const id = newest;
            frame.setAttribute('aria-busy', 'true');
            const finish = function () {
                inFlight = false;
                if (destroyed) return;
                if (id === newest) frame.removeAttribute('aria-busy');
                if (pending) load();
            };
            ce.api.bytes(address(name)).then(function (result) {
                // A device the row no longer names owns the pane now: an older frame must not paint under the new name,
                // and the debounced request for the current one follows from `finish`.
                if (destroyed || id !== newest || device() !== name) return finish();
                if (!result.ok) {
                    // The route's own sentence: a recording that owns the camera, a camera that is not connected, or a
                    // runtime without the preview. One sentence each, and this pane shows it as written.
                    clear();
                    say(result.message || 'The camera picture is not available right now.');
                    return finish();
                }
                if (!paint(result)) {
                    clear();
                    say('The camera answered without a picture.');
                    return finish();
                }
                say('');
                finish();
            }, function () {
                if (!destroyed && id === newest && device() === name) {
                    clear();
                    say('The camera picture could not be loaded.');
                }
                finish();
            });
        }

        function schedule() {
            if (destroyed) return;
            window.clearTimeout(timer);
            timer = window.setTimeout(load, DEBOUNCE_MS);
        }

        // Refresh is the second request a tab can make, and an explicit one: a change that was already scheduled is
        // answered by it instead of after it.
        refresh.addEventListener('click', function () {
            window.clearTimeout(timer);
            load();
        });

        const release = ce.store.subscribe(function (kind) {
            if (STORE_KINDS.indexOf(kind) === -1) return;
            const name = device();
            // A row that is not the camera changed: no request, and the picture already on screen stays valid.
            if (name === lastSeen) return;
            lastSeen = name;
            label();
            schedule();
        });

        label();
        lastSeen = device();
        load();

        return {
            node: node,
            destroy: function () {
                destroyed = true;
                window.clearTimeout(timer);
                release();
            }
        };
    }

    ce.cards.register('camera_preview', { pane: true, build: mount });
}(window.ce = window.ce || {}));
