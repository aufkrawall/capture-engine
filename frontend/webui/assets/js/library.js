// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Library page: recordings, replays and screenshots from the three settings folders as one grid with a filter row,
// and a lightbox that plays or shows one file at a time (contract: frontend/webui/webui_library_api.h; the grid:
// js/library_grid.js; the lightbox's markup: js/library_dialog.js; playback: js/player.js; full-size picture view:
// js/library_viewer.js).
//
// Open outside (`open_external`) and Show in folder (`reveal`) stay separate; HDR screenshot pairs show the SDR PNG
// with an AVIF toggle; multi-track recordings offer a track switcher over fragmented segments. Every string reaches
// the DOM through textContent (js/dom.js), so a file name, a folder name or a server sentence can never become markup.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const fmt = ce.format;
    const pick = ce.libraryItem.pick;
    const list = ce.libraryItem.list;
    const number = ce.libraryItem.number;
    const pairOf = ce.libraryItem.pairOf;
    const stamp = ce.libraryItem.stamp;
    const titleOf = ce.libraryItem.titleOf;
    const kindWord = ce.libraryItem.kindWord;
    const isPicture = ce.libraryItem.isPicture;

    const ROUTES = Object.freeze({
        list: 'api/v1/library',
        info: 'api/v1/library/info',
        image: 'api/v1/library/image',
        rename: 'api/v1/library/rename',
        recycle: 'api/v1/library/recycle',
        reveal: 'api/v1/library/reveal',
        open: 'api/v1/library/open'
    });
    // The two serve paths the lightbox plays through (webui_media_api.h); a tile's picture is js/thumbnails.js's.
    const MEDIA_ROUTE = 'api/v1/library/media?path=';
    const SEGMENT_ROUTE = 'api/v1/library/segment?path=';

    // The audio switcher: the mix every track is summed into, one entry per track the probe reported, and one for the
    // audio the file already holds - the three values the segment route takes for them (webui_media_api.h). The last one
    // is what an opened recording plays until somebody chooses otherwise, so the switcher has to be able to show it. A
    // file with one track needs no switcher, because there is nothing to choose between.
    const MIXED_VALUE = -2;
    const MIXED_LABEL = 'All tracks mixed';
    const OWN_VALUE = -1;
    const OWN_LABEL = 'Original track (direct)';
    const TRACK_LABEL = 'Track ';
    const NO_TRACK_CHOICE =
        'This browser plays the file as it stands, so it cannot choose an audio track. Open it in your player to ' +
        'choose one there.';
    const NO_PLAYER = 'This browser cannot play that file. Open it in your player instead.';
    // One-shot file path handed over by another page (Home's recent captures) to open as soon as the listing loads.
    let pendingOpenPath = '';

    function toast(message, kind) {
        if (ce.shell && typeof ce.shell.toast === 'function') ce.shell.toast(message, kind || 'info');
    }

    function banner(message) {
        if (ce.shell && typeof ce.shell.banner === 'function') ce.shell.banner(message);
    }

    // The address of a picture's own bytes. The version - the write time the listing carries and the size - changes with
    // the file, which is what lets the browser keep the answer (webui_library_api.h, `v`).
    function imageUrl(item, pair) {
        const file = pair || item;
        return ROUTES.image + '?path=' + encodeURIComponent(pick(file, 'path')) + '&v=' +
            (number(item, 'modifiedMs') || 0) + '-' + (number(file, 'size') || 0);
    }

    // One segment request: the five parameters webui_media_api.h declares, plus the page's own path. `audio` is the
    // selection the lightbox's switcher names - -1 for the file's own audio, a track's ordinal, or -2 for the mix - and
    // it is read when the request is built, so a player that outlives one press still asks for what is chosen now.
    function segmentUrl(item, choice) {
        const path = encodeURIComponent(pick(item, 'path'));
        return function (start, end, index) {
            return SEGMENT_ROUTE + path + '&start=' + Math.round(start) + '&end=' + Math.round(end) + '&index=' +
                index + '&count=1&audio=' + choice.audio;
        };
    }

    // What the audio switcher offers, from the tracks the probe reported: the mix of every track first, then one entry
    // per track in the file's own order, then the audio the file already holds. A pure function of the probe's answer, so
    // the page's node harness can pin it without a DOM: every entry carries the value the segment route takes, the words
    // the switcher shows, and the facts of the track alone - the last of which the facts row uses when a file holds
    // exactly one track.
    function audioChoices(tracks) {
        const records = Array.isArray(tracks) ? tracks : [];
        const choices = [{ value: MIXED_VALUE, label: MIXED_LABEL, detail: '' }];
        records.forEach(function (record, position) {
            const index = number(record, 'index');
            if (index === null || index < 0) return;
            const codec = pick(record, 'codec');
            const channels = number(record, 'channels');
            const rate = number(record, 'sampleRate');
            const language = pick(record, 'language');
            const facts = [];
            if (codec !== '') facts.push(codec);
            if (channels !== null && channels > 0) facts.push(channels === 1 ? '1 channel' : channels + ' channels');
            if (rate !== null && rate > 0) facts.push(rate + ' Hz');
            // A tag the file carries is worth a word; "und" is the probe saying it named none.
            if (language !== '' && language !== 'und') facts.push(language);
            const detail = facts.join(', ');
            // What the file calls the track, unless that is only its number again (older recordings).
            const title = pick(record, 'title').trim();
            const named = title === '' || /^track \d+$/i.test(title) ? '' : ': ' + title;
            choices.push({
                value: index,
                label: TRACK_LABEL + String(position + 1) + named + (detail === '' ? '' : ' (' + detail + ')'),
                detail: detail
            });
        });
        // The file's own audio is a choice of its own and not a synonym for the first track: the route copies that
        // track's codec as it stands, where a track's own ordinal carries the codec rule. It is what the walk starts
        // with, so a file that holds any track offers it.
        if (choices.length > 1) choices.push({ value: OWN_VALUE, label: OWN_LABEL, detail: '' });
        return choices;
    }

    // Whether those choices are worth a switcher: only a file with more than one track has sounds to choose between. One
    // track's mix, the track and the file's own audio are the same sound - or, for a codec the route cannot convert, a
    // copy beside two entries that would refuse - so that file names its track in the facts row instead.
    function offersTrackChoice(choices) {
        return (Array.isArray(choices) ? choices : []).filter(function (entry) { return entry.value >= 0; }).length > 1;
    }

    // The lightbox --------------------------------------------------------------------------------------------

    // One fact row, returned as the two nodes a <dl> takes.
    function factRow(term, value) {
        return [dom.el('dt', { text: term }), dom.el('dd', { text: value })];
    }

    // Mount ---------------------------------------------------------------------------------------------------

    function mount(host) {
        let listing = null;
        let openItem = null;
        let player = null;
        let busy = false;
        let destroyed = false;
        let listRequest = 0;
        // The audio selection of the open file, read when a segment request is built: -1 is the audio the file already
        // holds, which is what a recording plays before anyone touches the switcher.
        const choice = { audio: -1 };
        // The duration the probe reported for the open file. The listing carries none, so a walk that is re-opened for a
        // chosen track has to be told it: a player without a duration never asks for a piece.
        let openDurationMs = null;

        const grid = ce.libraryGrid.create({
            open: function (item) {
                // A file Capture Engine is still writing opens nothing: the listing shows it again under its final name.
                if (item.inProgress === true) {
                    toast('Capture Engine is still writing this file. It opens here once it is saved.');
                } else {
                    open(item);
                }
            },
            refresh: function () {
                ce.thumbnails.retry();
                load();
            }
        });
        const dialog = ce.library.dialog.build({
            rename: function (value, sentence, button) {
                if (openItem === null || busy) return;
                const next = typeof value === 'string' ? value.trim() : '';
                const current = pick(openItem, 'name');
                if (next === current) {
                    sentence.textContent = 'That is the name it already has.';
                    return;
                }
                if (next === '') {
                    sentence.textContent = 'Enter a new file name.';
                    return;
                }
                busy = true;
                button.disabled = true;
                ce.api.send('POST', ROUTES.rename, { folder: pick(openItem, 'kind'), name: current, to: next })
                    .then(function (result) {
                        busy = false;
                        button.disabled = false;
                        if (!result.ok) {
                            sentence.textContent = result.message;
                            return;
                        }
                        toast('Renamed to ' + pick(result.data, 'name') + '.');
                        close();
                        load();
                    });
            },
            reveal: function (button, sentence) {
                if (openItem === null || busy) return;
                busy = true;
                button.disabled = true;
                ce.api.send('POST', ROUTES.reveal, { folder: pick(openItem, 'kind'), name: pick(openItem, 'name') })
                    .then(function (result) {
                        busy = false;
                        button.disabled = false;
                        if (!result.ok) {
                            sentence.textContent = result.message;
                            return;
                        }
                        toast('Shown in Explorer.');
                    });
            },
            open: openOutside,
            recycle: function (button, sentence) {
                if (openItem === null || busy) return;
                if (button.dataset.confirmed !== 'true') {
                    // Two presses: a Recycle Bin move is the one action here that changes the folder on disk.
                    button.dataset.confirmed = 'true';
                    button.textContent = 'Move to Recycle Bin?';
                    return;
                }
                busy = true;
                button.disabled = true;
                ce.api.send('POST', ROUTES.recycle, { folder: pick(openItem, 'kind'), name: pick(openItem, 'name') })
                    .then(function (result) {
                        busy = false;
                        button.disabled = false;
                        button.dataset.confirmed = 'false';
                        button.textContent = 'Move to Recycle Bin';
                        if (!result.ok) {
                            sentence.textContent = result.message;
                            return;
                        }
                        const bytes = number(result.data, 'size');
                        toast('Moved to the Recycle Bin' +
                              (bytes === null ? '.' : ' (' + fmt.bytes(bytes) + ').'));
                        close();
                        load();
                    });
            }
        });

        // Hands the open file to the program Windows associates with it.
        function openOutside(button, sentence) {
            if (openItem === null || busy) return;
            busy = true;
            button.disabled = true;
            ce.api.send('POST', ROUTES.open, { folder: pick(openItem, 'kind'), name: pick(openItem, 'name') })
                .then(function (result) {
                    busy = false;
                    button.disabled = false;
                    if (result.ok) toast('Opened in its own program.');
                    else sentence.textContent = result.message;
                });
        }

        // The screenshots the filter shows, in the order of the grid: what the full-size view walks through. Closing it
        // leaves the lightbox on the picture that was last on screen.
        const viewer = ce.libraryViewer.create({
            address: function (item) { return imageUrl(item); },
            title: titleOf,
            // The view's close event is a task of its own, so another file may be open by the time it comes: that one
            // stays. A listing read meanwhile holds new records, so a file is told by its path.
            closed: function (item, from) {
                const path = pick(item, 'path');
                if (openItem === from && path !== '' && path !== pick(from, 'path')) open(item);
            }
        });

        // The open recording's picture for the whole screen, once it is there. It is asked for after the file's own facts,
        // so the player's first request never waits for it.
        let preview = '';
        let giveUpPreview = null;
        let stageVideo = null;

        function dropPreview() {
            if (giveUpPreview) giveUpPreview();
            giveUpPreview = null;
            preview = '';
        }

        function close() {
            openItem = null;
            dropPreview();
            resetStage();
            if (dialog.root.open) dialog.root.close();
        }

        // Escape closes the dialog itself, so the page's own state is reset from the element's event rather than from the
        // two buttons: a keyboard user must not leave a player running behind a closed window.
        dialog.root.addEventListener('close', function () {
            // A dialog's close event is delivered as its own task, so a person who closes one item and opens the next
            // quickly gets that event after the new item is on screen. It belongs to the dialog they already left: the
            // state of the one they are looking at - its player, its probe answer, its switcher - must survive it.
            if (dialog.root.open) return;
            openItem = null;
            dropPreview();
            ce.thumbnails.hold(false);
            resetStage();
        });

        function resetStage() {
            if (player && typeof player.destroy === 'function') player.destroy();
            player = null;
            stageVideo = null;
            dom.clear(dialog.stage);
        }

        function addFacts(rows) {
            rows.forEach(function (row) {
                dialog.facts.appendChild(row[0]);
                dialog.facts.appendChild(row[1]);
            });
        }

        // A picture: its own bytes, at its own size, and the HDR variant of the same capture when one was published.
        function showPicture(item) {
            const picture = dom.el('img', { class: 'library__picture', attrs: { alt: '' } });
            picture.src = imageUrl(item);
            picture.addEventListener('error', function () {
                dialog.sentence.textContent = 'That picture could not be shown.';
            });
            dialog.stage.appendChild(dom.el('button', {
                class: 'library__zoom',
                attrs: { type: 'button', title: 'Show in full size', 'aria-label': 'Show in full size' },
                on: { click: function () {
                    const path = pick(item, 'path');
                    const pictures = grid.shown().filter(isPicture);
                    viewer.open(pictures, item, pictures.findIndex(function (one) { return pick(one, 'path') === path; }));
                } }
            }, [picture]));
            dialog.saveCopy.hidden = false;
            dialog.saveCopy.setAttribute('href', imageUrl(item));
            dialog.saveCopy.setAttribute('download', pick(item, 'name'));
            const pair = pairOf(item);
            if (pair === null) return;
            addFacts([[
                dom.el('dt', { text: 'HDR variant' }),
                dom.el('dd', { text: pick(pair, 'name') + ' (' + fmt.bytes(number(pair, 'size')) + ')' })
            ]]);
            // The second variant of this one capture, as an action beside the others: the picture on screen is the SDR
            // file, and this is the HDR one published beside it.
            const toggle = dom.el('button', {
                class: 'button button--quiet library__pair',
                attrs: { type: 'button' },
                text: 'Show the HDR version'
            });
            toggle.addEventListener('click', function () {
                picture.src = imageUrl(item, pair);
                toggle.disabled = true;
                toggle.textContent = 'Showing the HDR version';
            });
            dialog.footer.insertBefore(toggle, dialog.saveCopy);
        }

        // A recording: the player's own decision about this browser, and the honest sentence for a file it cannot play.
        // `choice` is the audio selection the switcher holds, read when each segment request is built; `atMs` is where
        // the walk begins, which is what lets a track be changed without losing the playhead; and `preferSegments` asks
        // for the fragmented path, because a chosen track only exists in a segment the agent built.
        function startVideo(item, atMs, preferSegments) {
            resetStage();
            if (!ce.player || typeof ce.player.create !== 'function') {
                showUnplayable(item, NO_PLAYER);
                return;
            }
            const video = dom.el('video', {
                class: 'library__video',
                attrs: { controls: '', preload: 'metadata' }
            });
            dialog.stage.appendChild(video);
            const controller = ce.player.create(video, {
                name: pick(item, 'name'),
                container: pick(item, 'container'),
                durationMs: openDurationMs === null ? number(item, 'durationMs') : openDurationMs,
                sizeBytes: number(item, 'size'),
                startMs: atMs,
                preferSegments: preferSegments,
                mediaUrl: MEDIA_ROUTE + encodeURIComponent(pick(item, 'path')),
                segmentUrl: segmentUrl(item, choice),
                onTransport: function (transport) {
                    dialog.stage.dataset.mode = transport;
                    if (transport === 'mse') {
                        dialog.sentence.textContent =
                            'Streaming in segments because this browser cannot play the container directly.';
                    }
                },
                onFailed: function (text) {
                    // The player may give up while it is being built, so the answer waits until it is the page's.
                    window.queueMicrotask(function () {
                        if (openItem === item && player === controller) showUnplayable(item, text);
                    });
                }
            });
            player = controller;
            stageVideo = video;
            const poster = preview || ce.thumbnails.address(item);
            if (poster !== '') video.setAttribute('poster', poster);
            // What this browser decided is on the stage, so the page can be read the way a person reads it and a test
            // can ask rather than assume: "native", "mse" or "none".
            dialog.stage.dataset.mode = controller.decision.mode;
        }

        // The track switcher stays: what was refused may be the chosen track, and another one can still play.
        function showUnplayable(item, reason) {
            resetStage();
            dialog.stage.dataset.mode = 'none';
            dialog.sentence.textContent = '';
            dialog.stage.appendChild(ce.library.dialog.unplayable({
                reason: reason,
                picture: ce.thumbnails.address(item),
                open: function (button) { openOutside(button, dialog.sentence); }
            }));
        }

        // The switcher, drawn from the tracks the probe reported: one entry for the mix of every track, one per track and
        // one for the audio the file already holds - which is where it starts, because that is what an opened recording
        // plays. A file that holds no track, or a browser that cannot take the fragmented path, gets no switcher - either
        // there is nothing to choose between, or the choice could not reach the picture.
        function showTracks(tracks) {
            const choices = audioChoices(tracks);
            dom.clear(dialog.trackSelect);
            const playable = ce.player && typeof ce.player.fragmentsSupported === 'function';
            const choosable = offersTrackChoice(choices);
            const switchable = choosable && playable && ce.player.fragmentsSupported() !== 'none';
            if (!switchable) {
                dialog.tracks.hidden = true;
                if (choosable) dialog.sentence.textContent = NO_TRACK_CHOICE;
                return;
            }
            choices.forEach(function (entry) {
                dialog.trackSelect.appendChild(dom.el('option', {
                    attrs: { value: String(entry.value) },
                    text: entry.label
                }));
            });
            // The switcher starts on the selection the walk was started with, which is the file's own audio until
            // somebody chooses another: a select that showed a track while the player carried the file itself would name
            // a sound the player is not using. An answer whose value is not offered falls back to the first track, which
            // is the same sound for a file whose first track is one the route copies.
            let current = choices[1];
            for (let index = 0; index < choices.length; index += 1) {
                if (choices[index].value === choice.audio) current = choices[index];
            }
            dialog.trackSelect.value = String(current.value);
            choice.audio = current.value;
            dialog.tracks.hidden = false;
        }

        function open(item) {
            openItem = item;
            dropPreview();
            ce.thumbnails.hold(true);
            resetStage();
            dom.clear(dialog.facts);
            dialog.sentence.textContent = '';
            // The switcher belongs to the file that was open, so it starts hidden and empty: the probe fills it, and only
            // when the file holds more than one track.
            dialog.tracks.hidden = true;
            dom.clear(dialog.trackSelect);
            choice.audio = -1;
            openDurationMs = null;
            dialog.rename.hidden = true;
            dialog.input.value = pick(item, 'name');
            dialog.recycleButton.dataset.confirmed = 'false';
            dialog.recycleButton.textContent = 'Move to Recycle Bin';
            dialog.recycleButton.hidden = false;
            dialog.renameButton.hidden = false;
            dialog.revealButton.hidden = false;
            dialog.openWords(isPicture(item));
            dialog.saveCopy.hidden = true;
            // The previous picture's HDR toggle belongs to that picture, so it goes with it.
            const toggles = dialog.footer.querySelectorAll('.library__pair');
            for (let index = 0; index < toggles.length; index += 1) toggles[index].remove();
            dialog.title.textContent = titleOf(item);
            dialog.title.setAttribute('title', pick(item, 'name'));
            // The dialog names the file it is showing, so a reader (or a test that opened the previous one) can tell the
            // two apart instead of inferring it from a stage that may still hold the older item.
            dialog.root.dataset.name = pick(item, 'name');
            dialog.kind.textContent = kindWord(item);
            addFacts([
                factRow('Name', pick(item, 'name')),
                number(item, 'capturedMs') !== null || number(item, 'modifiedMs') === null
                    ? factRow('Captured', stamp(number(item, 'capturedMs')))
                    : factRow('Last changed', stamp(number(item, 'modifiedMs'))),
                factRow('Size', fmt.bytes(number(item, 'size'))),
                factRow('Folder', kindWord(item) + ' in ' + pick(item, 'folder'))
            ]);
            if (isPicture(item)) {
                showPicture(item);
            } else {
                // The file's own audio, which is what it has always played; the probe then draws the switcher if there is
                // a choice to make.
                startVideo(item, 0, false);
                probe(item);
            }
            if (!dialog.root.open) dialog.root.showModal();
        }

        // The probe is what the page can say about the file itself: its container, its duration, its frame size, whether
        // it holds a video and an audio stream, and which audio tracks those are. It is asked once per file, when one is
        // opened - never on a timer, because the answer is a property of the file and not of the session.
        function probe(item) {
            const row = factRow('Format', 'Reading file info...');
            addFacts([row]);
            const cell = row[1];
            ce.api.send('GET', ROUTES.info + '?path=' + encodeURIComponent(pick(item, 'path'))).then(function (result) {
                if (openItem !== item) return;
                if (!result.ok) {
                    cell.textContent = result.message;
                    // Without the file's length there is no first piece to ask for.
                    if (player) player.giveUp('The file could not be read: ' + result.message);
                    return;
                }
                const data = result.data || {};
                // The player needs the duration before it can ask for the first segment, and only the probe knows it - so
                // it is remembered for every later player this file gets, which is what the track switcher re-opens.
                openDurationMs = number(data, 'durationMs');
                if (player) player.setFacts(openDurationMs, data.video === true);
                if (data.video === true) {
                    dropPreview();
                    giveUpPreview = ce.thumbnails.sharpen(item, function (address) {
                        preview = address;
                        if (stageVideo) stageVideo.setAttribute('poster', address);
                    });
                }
                const tracks = list(data, 'audioTracks');
                const streams = [];
                if (data.video === true) streams.push('video');
                if (data.audio === true) {
                    // One track is named in the row itself, because there is no switcher to name it; more than one is
                    // counted here and listed there.
                    const only = audioChoices(tracks)[1];
                    streams.push(tracks.length === 1 && only && only.detail !== ''
                                     ? 'audio (' + only.detail + ')'
                                     : tracks.length > 1 ? 'audio (' + tracks.length + ' tracks)' : 'audio');
                }
                const width = number(data, 'width');
                const height = number(data, 'height');
                const container = pick(data, 'container');
                cell.textContent = [
                    container === '' ? 'unknown container' : container,
                    number(data, 'durationMs') === null ? fmt.DASH : fmt.duration(number(data, 'durationMs')),
                    width === null || height === null || width === 0 || height === 0 ? fmt.DASH : width + 'x' + height,
                    streams.length === 0 ? 'no streams reported' : streams.join(' and ')
                ].join(' - ');
                showTracks(tracks);
            }, function () {
                // A request that never answers is a fact about the session, and the row must not sit on "Reading the file"
                // for ever: the file still plays, and the switcher simply is not offered.
                if (openItem !== item) return;
                cell.textContent = 'The file could not be read.';
                if (player) player.giveUp('The file could not be read.');
            });
        }

        function openPending() {
            const target = pendingOpenPath;
            pendingOpenPath = '';
            if (target === '') return;
            const match = list(listing, 'items').find(function (item) {
                return pick(item, 'path') === target && item.inProgress !== true;
            });
            if (match) open(match);
        }

        // A listing asked for later replaces one that is still on its way: a recording ends with two events, and the
        // answer to the first would otherwise take the new file off the page again.
        function load() {
            listRequest += 1;
            const request = listRequest;
            grid.busy(true);
            const settle = function (document) {
                if (destroyed || request !== listRequest) return false;
                grid.busy(false);
                listing = document;
                grid.show(listing);
                return true;
            };
            ce.api.send('GET', ROUTES.list).then(function (result) {
                if (result.ok) {
                    if (settle(result.data || null)) openPending();
                    return;
                }
                if (!settle({ available: false, message: result.message })) return;
                pendingOpenPath = '';
                if (result.status >= 400) banner(result.message);
            }, function () {
                if (settle({ available: false, message: 'Capture Engine is not answering.' })) pendingOpenPath = '';
            });
        }

        // A chosen track is a different recording to the agent, so the walk is re-opened: the picture is re-asked for in
        // pieces from the position the playhead reached, with the selection the switch names. Only a segment carries a
        // chosen track, which is why the re-open asks for the fragmented path.
        dialog.trackSelect.addEventListener('change', function () {
            if (openItem === null) return;
            const chosen = Number(dialog.trackSelect.value);
            if (!Number.isFinite(chosen)) return;
            const video = dialog.stage.querySelector('.library__video');
            const at = video === null ? 0 : Math.max(0, video.currentTime * 1000);
            choice.audio = chosen;
            dialog.sentence.textContent = '';
            startVideo(openItem, Number.isFinite(at) ? at : 0, true);
        });

        const page = dom.el('div', { class: 'page' }, [grid.root]);
        dom.append(host, [page, dialog.root, viewer.root]);

        // The runtime wrote a new file or finished one: the folders changed under the page, so the listing is re-read.
        const offScreenshot = ce.api.on('screenshot', load);
        const offReplay = ce.api.on('replay', load);
        const offRecording = ce.api.on('recording', function (payload) {
            const data = payload && typeof payload === 'object' ? payload : {};
            if (data.phase === 'finalized' || data.phase === 'recovered') load();
        });
        const offConnection = ce.api.on('connection', function (state) {
            if (state !== 'live') return;
            ce.thumbnails.retry();
            load();
        });

        // A file another program wrote or removed announces nothing, so coming back to the tab looks again.
        function onVisible() {
            if (!document.hidden) load();
        }
        document.addEventListener('visibilitychange', onVisible);

        grid.show(null);
        load();

        return {
            destroy: function () {
                destroyed = true;
                pendingOpenPath = '';
                // A probe still on its way must not find its file open when it answers: the identity check below
                // would pass, and the answer would start the full-screen picture and draw the switcher into a dialog
                // this page has already taken down.
                openItem = null;
                document.removeEventListener('visibilitychange', onVisible);
                grid.destroy();
                offScreenshot();
                offReplay();
                offRecording();
                offConnection();
                dropPreview();
                ce.thumbnails.hold(false);
                resetStage();
                dom.clear(page);
                dom.clear(dialog.root);
                // The lightbox is a child of the document, not of this page's host, so clearing the page leaves it
                // behind: a second mount would then answer document-wide lookups with the dead one. It goes with the
                // page that opened it.
                dialog.root.remove();
                viewer.root.remove();
            }
        };
    }

    // The lightbox module installed its factory here first (js/library_dialog.js loads before this file), so the page
    // adds its own two members to that object instead of replacing it.
    ce.library = ce.library || {};
    ce.library.mount = mount;
    ce.library.openPath = function (path) {
        pendingOpenPath = typeof path === 'string' ? path : '';
    };
    ce.library.audioChoices = audioChoices;
    ce.library.offersTrackChoice = offersTrackChoice;
}(window.ce = window.ce || {}));
