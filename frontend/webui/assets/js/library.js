// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The Library page: the media the three folders of the settings hold, drawn as one grid with a filter row, and a
// lightbox that plays or shows one file at a time.
//
// The wire is frontend/webui/webui_library_api.h's: `GET api/v1/library` lists the recordings, the replays and the
// screenshots, `GET api/v1/library/info` is one file's probed facts, `GET api/v1/library/image` is one picture's bytes,
// and `POST .../rename`, `.../recycle`, `.../reveal` and `.../open` are the four actions a tile offers. The player is
// js/player.js: a native MP4/MOV comes from `api/v1/library/media` (a bounded Range answer), and a container the browser
// cannot demux - Matroska is the runtime's default - comes from `api/v1/library/segment` as fragmented-MP4 pieces over
// Media Source Extensions.
//
// The lightbox's markup is js/library_dialog.js; this module is the page that drives it, because one file cannot hold
// both and stay under the line ceiling.
//
// Handing a recording to the person at the desk is two actions, and the page keeps them apart: "Open in your player"
// asks the agent's `open_external` for the program Windows associates with the file, and "Show in folder" asks `reveal`
// for an Explorer window with it selected. For a screenshot the first reads "Open in your image viewer". A screenshot
// is also one press away from its full size in the page itself (js/library_viewer.js).
//
// One thing this page states rather than fakes, because this build cannot do it: what a screenshot shows. A capture is
// one SDR PNG, and an HDR source yields the 4:4:4 AVIF beside it under one name seed; the page shows the PNG and offers
// the AVIF as the second variant of that one capture. A capture the runtime published as AVIF alone is its own file.
//
// The audio of a recording is not on that list: `probe_media` reports one record per audio track and `media_segment`
// takes the track's ordinal, so the lightbox offers the mix of every track, each track by name and the audio the file
// already holds, and re-opens the walk at the playhead when the choice changes. A file that holds one track draws no
// switcher, because there is nothing to choose between.
//
// Every string reaches the DOM through textContent (js/dom.js), so a file name, a folder name or a server sentence can
// never become markup.

(function (ce) {
    'use strict';

    const dom = ce.dom;
    const fmt = ce.format;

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

    const FILTERS = Object.freeze([
        { id: 'all', label: 'All' },
        { id: 'recordings', label: 'Recordings' },
        { id: 'replays', label: 'Replays' },
        { id: 'screenshots', label: 'Screenshots' }
    ]);
    const KIND_WORDS = Object.freeze({ recordings: 'Recording', replays: 'Replay', screenshots: 'Screenshot' });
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

    function toast(message, kind) {
        if (ce.shell && typeof ce.shell.toast === 'function') ce.shell.toast(message, kind || 'info');
    }

    function banner(message) {
        if (ce.shell && typeof ce.shell.banner === 'function') ce.shell.banner(message);
    }

    function pick(value, name) {
        const source = value && typeof value === 'object' ? value : {};
        return typeof source[name] === 'string' ? source[name] : '';
    }

    function list(value, name) {
        const source = value && typeof value === 'object' ? value : {};
        return Array.isArray(source[name]) ? source[name] : [];
    }

    function number(value, name) {
        const source = value && typeof value === 'object' ? value : {};
        return typeof source[name] === 'number' && Number.isFinite(source[name]) ? source[name] : null;
    }

    function pairOf(item) {
        const pair = item && typeof item.pair === 'object' && item.pair !== null ? item.pair : null;
        return pair !== null && pick(pair, 'path') !== '' ? pair : null;
    }

    // The capture time the listing read out of the file's own name, in the person's own clock. A name without a seed has
    // no time, and an em dash says so rather than a guess.
    function stamp(ms) {
        if (!Number.isFinite(ms)) return fmt.DASH;
        const when = new Date(ms);
        if (!Number.isFinite(when.getTime())) return fmt.DASH;
        const pad = function (value) {
            return String(value).padStart(2, '0');
        };
        return String(when.getFullYear()) + '-' + pad(when.getMonth() + 1) + '-' + pad(when.getDate()) + ' ' +
            pad(when.getHours()) + ':' + pad(when.getMinutes());
    }

    // The name the runtime wrote is `<prefix>_<seed>.<ext>`, so the prefix is what a person calls the recording. A name
    // without a seed is shown whole, because the page cannot tell which part of it means anything.
    function titleOf(item) {
        const name = pick(item, 'name');
        if (name === '') return fmt.DASH;
        const cut = name.search(/_[0-9]{8}T[0-9]{9}Z_p[0-9]+_s[0-9]+/);
        return cut <= 0 ? name : name.slice(0, cut);
    }

    function kindWord(item) {
        const kind = pick(item, 'kind');
        return Object.prototype.hasOwnProperty.call(KIND_WORDS, kind) ? KIND_WORDS[kind] : 'File';
    }

    function isPicture(item) {
        return pick(item, 'kind') === 'screenshots';
    }

    function imageUrl(path) {
        return ROUTES.image + '?path=' + encodeURIComponent(path);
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
            choices.push({
                value: index,
                label: TRACK_LABEL + String(position + 1) + (detail === '' ? '' : ' (' + detail + ')'),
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

    // The grid ------------------------------------------------------------------------------------------------

    function buildGrid() {
        const filters = dom.el('div', {
            class: 'library__filters',
            attrs: { role: 'radiogroup', 'aria-label': 'Which media' }
        });
        const buttons = FILTERS.map(function (filter) {
            const button = dom.el('button', {
                class: 'library__filter',
                attrs: { type: 'button', role: 'radio', 'aria-checked': filter.id === 'all' ? 'true' : 'false' },
                text: filter.label
            });
            filters.appendChild(button);
            return { filter: filter, button: button };
        });
        const count = dom.el('p', { class: 'library__count' });
        const problem = dom.el('p', { class: 'settings__notice', attrs: { role: 'status' }, hidden: true });
        const grid = dom.el('div', { class: 'library__days' });
        const empty = dom.el('p', { class: 'empty' });
        const refresh = dom.el('button', {
            class: 'button button--quiet',
            attrs: { type: 'button', title: 'Read the folders again' },
            text: 'Refresh'
        });
        const head = dom.el('header', { class: 'card__head' }, [
            dom.el('h2', { class: 'card__title', text: 'Your media' }),
            dom.el('div', { class: 'card__actions' }, [refresh])
        ]);
        const root = dom.el('article', { class: 'card library' }, [
            head,
            dom.el('div', { class: 'card__body' }, [filters, count, problem, empty, grid])
        ]);
        return {
            root: root,
            buttons: buttons,
            grid: grid,
            empty: empty,
            count: count,
            problem: problem,
            refresh: refresh
        };
    }

    // One tile: the agent's picture, the name the runtime wrote, and the facts the listing carries - when it was
    // captured and how large it is - with what it is as a badge. A time the name does not carry is left out rather than
    // shown as a dash, and the folder's name stays in the lightbox: on a tile it read as the game ("Fortnite" under a
    // recording of another game that was saved into a folder of that name).
    function buildTile(item, open) {
        const thumb = dom.el('span', { class: 'library__thumb' }, [
            ce.icons.create(isPicture(item) ? 'library' : 'recording')
        ]);
        ce.thumbnails.attach(thumb, item, 'library__image');
        const facts = [stamp(ce.libraryDays.timeOf(item)), fmt.bytes(number(item, 'size'))];
        const meta = dom.el('p', { class: 'library__meta' }, [
            dom.el('span', {
                text: facts.filter(function (fact) {
                    return fact !== '' && fact !== fmt.DASH;
                }).join(' · ')
            })
        ]);
        // A file Capture Engine is still writing opens nothing: the listing shows it again under its final name.
        const writing = item.inProgress === true;
        return dom.el('button', {
            class: 'library__tile',
            attrs: { type: 'button', title: pick(item, 'name') },
            on: {
                click: function () {
                    if (writing) toast('Capture Engine is still writing this file. It opens here once it is saved.');
                    else open(item);
                }
            }
        }, [
            thumb,
            dom.el('span', { class: 'library__name', text: titleOf(item) }),
            meta,
            dom.el('span', { class: 'badge' }, [ce.icons.create('folder'),
                dom.el('span', { text: writing ? 'Being written' : kindWord(item) })])
        ]);
    }

    // The lightbox --------------------------------------------------------------------------------------------

    // One fact row, returned as the two nodes a <dl> takes.
    function factRow(term, value) {
        return [dom.el('dt', { text: term }), dom.el('dd', { text: value })];
    }

    // Mount ---------------------------------------------------------------------------------------------------

    function mount(host) {
        let listing = null;
        let filter = 'all';
        let openItem = null;
        let player = null;
        let busy = false;
        // The audio selection of the open file, read when a segment request is built: -1 is the audio the file already
        // holds, which is what a recording plays before anyone touches the switcher.
        const choice = { audio: -1 };
        // The duration the probe reported for the open file. The listing carries none, so a walk that is re-opened for a
        // chosen track has to be told it: a player without a duration never asks for a piece.
        let openDurationMs = null;

        const grid = buildGrid();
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
            address: function (item) { return imageUrl(pick(item, 'path')); },
            title: titleOf,
            // The view's close event is a task of its own, so another file may be open by the time it comes: that one
            // stays. A listing read meanwhile holds new records, so a file is told by its path.
            closed: function (item, from) {
                const path = pick(item, 'path');
                if (openItem === from && path !== '' && path !== pick(from, 'path')) open(item);
            }
        });

        function shownItems() {
            const shown = list(listing, 'items').filter(matches);
            return ce.libraryDays.group(shown).reduce(function (all, day) { return all.concat(day.items); }, []);
        }

        function close() {
            openItem = null;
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
            ce.thumbnails.hold(false);
            resetStage();
        });

        function resetStage() {
            if (player && typeof player.destroy === 'function') player.destroy();
            player = null;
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
            picture.src = imageUrl(pick(item, 'path'));
            picture.addEventListener('error', function () {
                dialog.sentence.textContent = 'That picture could not be shown.';
            });
            dialog.stage.appendChild(dom.el('button', {
                class: 'library__zoom',
                attrs: { type: 'button', title: 'Show in full size', 'aria-label': 'Show in full size' },
                on: { click: function () {
                    const path = pick(item, 'path');
                    const pictures = shownItems().filter(isPicture);
                    viewer.open(pictures, item, pictures.findIndex(function (one) { return pick(one, 'path') === path; }));
                } }
            }, [picture]));
            dialog.saveCopy.hidden = false;
            dialog.saveCopy.setAttribute('href', imageUrl(pick(item, 'path')));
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
                picture.src = imageUrl(pick(pair, 'path'));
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
            const poster = ce.thumbnails.address(item);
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

        function matches(item) {
            return filter === 'all' || pick(item, 'kind') === filter;
        }

        function render() {
            dom.clear(grid.grid);
            const items = list(listing, 'items');
            const shown = items.filter(matches);
            const available = listing && listing.available === true;
            if (!available) {
                dom.show(grid.grid, false);
                dom.show(grid.empty, true);
                grid.count.textContent = '';
                grid.empty.textContent = pick(listing, 'message') || 'Capture Engine does not know where your media is.';
                return;
            }
            const truncated = listing && listing.truncated === true;
            dom.show(grid.empty, shown.length === 0);
            dom.show(grid.grid, shown.length > 0);
            grid.count.textContent = shown.length + (shown.length === 1 ? ' file' : ' files') +
                (truncated ? ' - older files are not listed' : '');
            grid.problem.textContent = pick(listing, 'problem');
            dom.show(grid.problem, grid.problem.textContent !== '');
            if (shown.length > 0) {
                // One section per calendar day, newest first: the heading is what a person scans for ("yesterday's
                // clip"), and a file without any time is listed last under its own heading.
                ce.libraryDays.group(shown).forEach(function (day) {
                    const tiles = dom.el('div', { class: 'library__grid' }, day.items.map(function (item) {
                        return buildTile(item, open);
                    }));
                    grid.grid.appendChild(dom.el('section', { class: 'library__day', attrs: { 'data-day': day.key } }, [
                        dom.el('h3', { class: 'library__day-title', text: day.label }),
                        tiles
                    ]));
                });
                return;
            }
            grid.empty.textContent = items.length === 0
                ? 'Your folders hold no recordings, replays or screenshots yet.'
                : 'No ' + filter + ' here. Choose All to see the rest.';
        }

        function load() {
            grid.refresh.disabled = true;
            ce.api.send('GET', ROUTES.list).then(function (result) {
                grid.refresh.disabled = false;
                if (result.ok) {
                    listing = result.data || null;
                    render();
                    return;
                }
                listing = { available: false, message: result.message };
                render();
                if (result.status >= 400) banner(result.message);
            }, function () {
                grid.refresh.disabled = false;
                listing = { available: false, message: 'Capture Engine is not answering.' };
                render();
            });
        }

        grid.buttons.forEach(function (entry) {
            entry.button.addEventListener('click', function () {
                filter = entry.filter.id;
                grid.buttons.forEach(function (other) {
                    other.button.setAttribute('aria-checked', other.button === entry.button ? 'true' : 'false');
                });
                render();
            });
        });
        grid.refresh.addEventListener('click', load);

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
            if (state === 'live') load();
        });

        render();
        load();

        return {
            destroy: function () {
                offScreenshot();
                offReplay();
                offRecording();
                offConnection();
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
    // The switcher's model, exported because it is a pure function of the probe's answer: the node harness pins the
    // entries and their labels without a browser, and the page itself uses the same function.
    ce.library.audioChoices = audioChoices;
    ce.library.offersTrackChoice = offersTrackChoice;
}(window.ce = window.ce || {}));
