// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Overlay page's Sensor read times card: how long each sensor takes to answer, slowest first, so a person can see the
// one that is unusually slow on their PC and switch it off in the card above.
//
// GET api/v1/diagnostics/sensor_times also asks the sensors helper to read although no game runs, so nothing is asked
// before the button is pressed, and nothing while the page is hidden or after the card is gone.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const ROUTE = 'api/v1/diagnostics/sensor_times';
    const POLL_MS = 1000;
    const SOURCES = {
        windows: 'Windows',
        nvml: 'NVIDIA driver (NVML)',
        nvapi: 'NVIDIA driver (NVAPI)',
        library: 'LibreHardwareMonitor'
    };
    // What no settings row names.
    const NAMES = {
        cpu_max_core_clock: 'Fastest CPU core clock',
        library_cpu: 'CPU sensors',
        library_gpu: 'GPU sensors',
        cpu_usage: 'CPU usage',
        core_usage: 'CPU usage per core',
        memory_usage: 'RAM usage',
        gpu_usage: 'GPU usage',
        gpu_engines: 'GPU usage per program',
        vram_usage: 'VRAM usage'
    };

    function nameOf(name) {
        return NAMES[name] || ce.store.labelFor('HardwareSensors.' + name);
    }

    function milliseconds(us) {
        const ms = us / 1000;
        return ms.toFixed(ms < 10 ? 2 : 1) + ' ms';
    }

    // The table's lines: the words of every read, the slowest first.
    function lines(reads) {
        return reads.slice().sort(function (left, right) {
            return right.typical_us - left.typical_us;
        }).map(function (read) {
            const values = Array.isArray(read.values) && read.values.length !== 0 ? read.values : [read.name];
            return {
                name: values.map(nameOf).join(', '),
                source: SOURCES[read.source] || read.source,
                typical: milliseconds(read.typical_us),
                highest: milliseconds(read.highest_us)
            };
        });
    }

    function build() {
        const button = dom.el('button', { class: 'button', attrs: { type: 'button' }, text: 'Show read times' });
        const note = dom.el('p', { class: 'settings__notice', attrs: { role: 'status' }, hidden: true });
        const body = dom.el('tbody');
        const table = dom.el('table', { class: 'sensor-times' }, [
            dom.el('thead', {}, [dom.el('tr', {}, ['Sensor', 'Read through', 'Typical', 'Highest'].map(function (text) {
                return dom.el('th', { attrs: { scope: 'col' }, text: text });
            }))]), body
        ]);
        table.hidden = true;
        const hint = dom.el('p', {
            class: 'card__hint',
            text: 'How long each reading took, over the last 60 readings, slowest first. LibreHardwareMonitor reads all of ' +
                'its values for the CPU or GPU together. Usage values are only read while a game is running.'
        });
        let timer = 0;
        let running = false;
        let round = 0;  // an answer to an earlier start is not this one's

        function say(text) {
            note.textContent = text;
            note.hidden = text === '';
        }

        function paint(result) {
            const data = result.ok && result.data ? result.data : {};
            const reads = Array.isArray(data.reads) ? data.reads : [];
            if (reads.length !== 0) {
                dom.clear(body);
                lines(reads).forEach(function (line) {
                    body.appendChild(dom.el('tr', {}, [
                        dom.el('th', { attrs: { scope: 'row' }, text: line.name }),
                        dom.el('td', { text: line.source }),
                        dom.el('td', { text: line.typical }),
                        dom.el('td', { text: line.highest })
                    ]));
                });
                table.hidden = false;
            } else {
                // No readings in this answer: an earlier table would be obsolete next to the waiting message.
                dom.clear(body);
                table.hidden = true;
            }
            if (!result.ok) say(result.message);
            else if (data.available !== true) {
                say('The sensors are not being read. This starts when the overlay shows CPU, GPU, RAM or VRAM values.');
            } else say(reads.length === 0 ? 'Waiting for the first reading. Sensors that are off are not read.' : '');
        }

        function ask() {
            timer = 0;
            const mine = round;
            const again = function () {
                if (running && mine === round) timer = window.setTimeout(ask, POLL_MS);
            };
            if (document.hidden) {
                again();
                return;
            }
            ce.api.send('GET', ROUTE).then(function (result) {
                if (!running || mine !== round) return;
                paint(result);
                again();
            });
        }

        function stop() {
            running = false;
            round += 1;
            window.clearTimeout(timer);
            button.textContent = 'Show read times';
        }

        button.addEventListener('click', function () {
            if (running) {
                stop();
                return;
            }
            running = true;
            button.textContent = 'Stop';
            ask();
        });

        return {
            node: dom.el('div', { class: 'diagnostics' }, [
                hint, dom.el('div', { class: 'card__actions' }, [button]), note, table
            ]),
            destroy: stop
        };
    }

    ce.cards.register('sensor_times', { build: build });
    ce.sensorTimes = { lines: lines };
}(window.ce = window.ce || {}));
