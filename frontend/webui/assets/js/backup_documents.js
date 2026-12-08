// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The documents a settings backup is made of, and the two ways one leaves the page (the web UI plan, slice 1B item 7).
//
// Nothing here touches a settings value that a person did not ask for. The secret rule is the point of this file: a
// key the runtime's schema flags "secret" is left out of every document unless the caller says otherwise, and the
// flag is read from the schema the page already fetched rather than from a list written down here, so a key the
// runtime starts calling secret is excluded without a change in this tree.
//
// The INI half is the settings file's own dialect: a section header, then one "key=value" line each, because the
// import route parses exactly what config.ini holds. JSON keeps every value exactly, including the ones whose text
// cannot be a line of INI, which is why it is the format a backup defaults to.

(function (ce) {
    'use strict';

    const dom = ce.dom;

    // The two documents a backup can be. JSON keeps every value exactly; INI is the settings file's own text, so it
    // reads like config.ini and pastes back as it is.
    const FORMATS = {
        json: { extension: 'json', type: 'application/json' },
        ini: { extension: 'ini', type: 'text/plain' }
    };
    // Mirrors kMaxImportBodyBytes in frontend/webui/webui_settings_api.h: the route refuses a larger body with 413, and
    // the page refuses to send one, because a person who pasted a huge document should hear about it in the words of
    // the page rather than as a server status.
    const MAX_IMPORT_BYTES = 2 * 1024 * 1024;
    const DOCUMENT_FORMAT = 'captureengine-settings';
    const DOCUMENT_VERSION = 1;
    const SECRET_FLAG = 'secret';
    const PROFILE_PREFIX = 'profile.';
    const PROFILE_HEADER = 'profile';
    const LINE_BREAK = /\r|\n/;
    // How many names a sentence carries before it counts the rest, so a document with sixty settings stays one line.
    const MAX_LISTED = 4;

    // Words -------------------------------------------------------------------------------------------------

    function plural(count, one, many) {
        return count === 1 ? one : many;
    }

    // "Stream key", "Server address" and 2 more.
    function nameList(names) {
        const shown = names.slice(0, MAX_LISTED).map(function (name) {
            return '"' + name + '"';
        });
        if (names.length > MAX_LISTED) shown.push((names.length - MAX_LISTED) + ' more');
        if (shown.length === 1) return shown[0];
        return shown.slice(0, shown.length - 1).join(', ') + ' and ' + shown[shown.length - 1];
    }

    // Fails closed: with no schema loaded nothing can be classified, and "no flags" must never mean "not secret".
    function isSecret(key) {
        if (!ce.store.schemaLoaded()) return true;
        return ce.store.flags(key).indexOf(SECRET_FLAG) >= 0;
    }

    function secretKeys() {
        return ce.store.storedKeys().filter(function (key) {
            return isSecret(key);
        });
    }

    // Documents ---------------------------------------------------------------------------------------------

    // The stored settings in the order the settings file holds them. A secret the caller did not include is counted
    // here and never carried, so the card can still say what stayed out without knowing a value.
    function collect(includeSecrets) {
        const entries = [];
        const left = [];
        ce.store.storedKeys().forEach(function (key) {
            if (isSecret(key)) {
                left.push(key);
                if (!includeSecrets) return;
            }
            const value = ce.store.globalStored(key);
            entries.push({ key: key, value: typeof value === 'string' ? value : '' });
        });
        return { entries: entries, secret: left };
    }

    // "Video.fps" is the section "Video" and the key "fps". A profile's entry keeps the shape the settings file holds it
    // in: "Profile.hots.Video.encoder" is the section "Profile.hots" with the line "Video.encoder", and
    // "Profile.hots.process" is that section with the line "process" - the split the import route makes at the same dot.
    // An address without a section cannot be written into an INI line at all, so such a key is reported, not written.
    function splitAddress(address) {
        const first = address.indexOf('.');
        if (first <= 0 || first + 1 >= address.length) return null;
        const section = address.slice(0, first);
        const rest = address.slice(first + 1);
        if (section.toLowerCase() !== PROFILE_HEADER) return { section: section, key: rest };
        const second = rest.indexOf('.');
        if (second <= 0 || second + 1 >= rest.length) return null;
        return { section: address.slice(0, first + 1 + second), key: rest.slice(second + 1) };
    }

    // Mirrors the reader the runtime imports with (common/config/config_ini_reader.cpp): the value is trimmed of blanks
    // and one matching pair of quotes around it is taken off. A value that would lose something that way - its own outer
    // blanks or a quote pair it holds itself - is written inside one more pair, which that reader removes again.
    function iniValue(text) {
        const outer = text.charAt(0);
        const last = text.charAt(text.length - 1);
        const quoted = text.length >= 2 && (outer === '"' || outer === "'") && last === outer;
        if (text === '' || (text === text.trim() && !quoted)) return text;
        return '"' + text + '"';
    }

    function toIni(entries, header) {
        const order = [];
        const sections = new Map();
        const skipped = [];
        entries.forEach(function (entry) {
            if (LINE_BREAK.test(entry.value)) {
                skipped.push(entry.key);
                return;
            }
            const address = splitAddress(entry.key);
            if (!address) {
                skipped.push(entry.key);
                return;
            }
            if (!sections.has(address.section)) {
                sections.set(address.section, []);
                order.push(address.section);
            }
            sections.get(address.section).push(address.key + '=' + iniValue(entry.value));
        });
        const lines = header.slice();
        order.forEach(function (section) {
            lines.push('[' + section + ']');
            sections.get(section).forEach(function (line) {
                lines.push(line);
            });
        });
        return { text: lines.join('\n') + '\n', skipped: skipped };
    }

    function toJson(entries, includeSecrets, when) {
        const values = {};
        entries.forEach(function (entry) {
            values[entry.key] = entry.value;
        });
        const document = {
            format: DOCUMENT_FORMAT,
            version: DOCUMENT_VERSION,
            written: when.toISOString(),
            secrets_included: includeSecrets === true,
            values: values
        };
        return JSON.stringify(document, null, 2) + '\n';
    }

    function fileName(format, when) {
        const chosen = FORMATS[format] ? format : 'json';
        return 'captureengine-settings-' + when.toISOString().slice(0, 10) + '.' + FORMATS[chosen].extension;
    }

    // One document, with the file name it is offered under and the counts its confirmation needs.
    function build(format, includeSecrets, when) {
        const chosen = FORMATS[format] ? format : 'json';
        const gathered = collect(includeSecrets === true);
        const header = ['; Capture Engine settings, written by the settings page.'];
        if (!includeSecrets && gathered.secret.length !== 0) {
            header.push('; ' + gathered.secret.length + ' ' + plural(gathered.secret.length, 'setting', 'settings') +
                ' the runtime marks secret ' + plural(gathered.secret.length, 'is', 'are') + ' left out.');
        }
        const document = {
            format: chosen,
            name: fileName(chosen, when),
            secret: gathered.secret,
            skipped: []
        };
        if (chosen === 'json') {
            document.text = toJson(gathered.entries, includeSecrets === true, when);
            document.count = gathered.entries.length;
            return document;
        }
        const ini = toIni(gathered.entries, header);
        document.text = ini.text;
        document.skipped = ini.skipped;
        document.count = gathered.entries.length - ini.skipped.length;
        return document;
    }

    // Delivery ----------------------------------------------------------------------------------------------

    // A Blob and an object URL: the document never travels to the server and back. The anchor has to be part of the
    // document for the click to be one the browser follows, and the URL is released once the download has started.
    function saveFile(name, text, type) {
        let url = '';
        try {
            url = URL.createObjectURL(new Blob([text], { type: type + ';charset=utf-8' }));
        } catch (error) {
            return false;
        }
        const link = dom.el('a', { attrs: { href: url, download: name } });
        document.body.appendChild(link);
        link.click();
        link.remove();
        window.setTimeout(function () {
            URL.revokeObjectURL(url);
        }, 1000);
        return true;
    }

    // The clipboard is a browser permission. Where it is missing the person is told to use the file, because a hidden
    // text field is not a fallback: it would put settings values into the page that must not be there.
    function copyToClipboard(text) {
        if (!navigator.clipboard || typeof navigator.clipboard.writeText !== 'function') {
            return Promise.reject(new Error('unsupported'));
        }
        return navigator.clipboard.writeText(text);
    }

    // Reading a document ------------------------------------------------------------------------------------

    // A JSON document starts with a brace; anything else is taken as INI, which the import route reads itself.
    function detectFormat(text) {
        const head = text.replace(/^\s+/, '');
        return head.charAt(0) === '{' ? 'json' : 'ini';
    }

    // Turns a JSON document into the values it carries. A document this page wrote keeps its settings under "values";
    // any other object whose members are all single values is read as that map, because a hand-written file is the
    // common case and the runtime's schema is what judges the keys.
    function valuesFromJson(text) {
        let document;
        try {
            document = JSON.parse(text);
        } catch (error) {
            return { error: 'That is not readable as JSON. Check it for a missing comma or quote, then try again.' };
        }
        if (!document || typeof document !== 'object' || Array.isArray(document)) {
            return { error: 'A settings document is one JSON object. Check that the whole document is that object.' };
        }
        if (typeof document.format === 'string' && document.format !== DOCUMENT_FORMAT) {
            return {
                error: 'That document was written by another program. Export the settings from this page, or paste ' +
                    'the settings file itself.'
            };
        }
        const marked = document.values && typeof document.values === 'object' && !Array.isArray(document.values);
        const source = marked ? document.values : document;
        const values = [];
        const refused = [];
        Object.keys(source).forEach(function (key) {
            if (!marked && (key === 'format' || key === 'version' || key === 'written' ||
                key === 'secrets_included')) {
                return;
            }
            const raw = source[key];
            if (typeof raw === 'string') {
                values.push({ key: key, value: raw });
                return;
            }
            if (typeof raw === 'boolean') {
                values.push({ key: key, value: raw ? 'true' : 'false' });
                return;
            }
            if (typeof raw === 'number' && Number.isFinite(raw)) {
                values.push({ key: key, value: String(raw) });
                return;
            }
            refused.push(key);
        });
        if (refused.length !== 0) {
            return {
                error: 'A setting is one line of text, and these are not: ' + nameList(refused) +
                    '. Write each value as text and try again.'
            };
        }
        if (values.length === 0) {
            return { error: 'That document holds no settings. Check that it is the settings document you meant.' };
        }
        return { values: values };
    }

    // A profile section ("[Profile.hots]") would be read back as that profile's values, and an import writes the global
    // settings: the card names the profile instead of writing those values where they do not belong. A document written
    // while the export spelled the header "[Profile]" carries the name in its keys, and the same test catches it.
    function profileSections(text) {
        const found = [];
        let bare = false;
        function add(name) {
            if (name !== '' && found.indexOf(name) < 0) found.push(name);
        }
        text.split(LINE_BREAK).forEach(function (raw) {
            const line = raw.trim();
            if (line.charAt(0) === '[') {
                const close = line.indexOf(']');
                const name = (close < 0 ? line.slice(1) : line.slice(1, close)).trim();
                bare = name.toLowerCase() === PROFILE_HEADER;
                if (name.toLowerCase().indexOf(PROFILE_PREFIX) === 0) add(name.slice(PROFILE_PREFIX.length).trim());
                return;
            }
            if (!bare || line === '') return;
            const equals = line.indexOf('=');
            const key = (equals < 0 ? line : line.slice(0, equals)).trim();
            const dot = key.indexOf('.');
            if (dot > 0) add(key.slice(0, dot));
        });
        return found;
    }

    // The INI text the import route takes, or a sentence saying why the document cannot be read. A JSON document is
    // converted here, because the runtime has no JSON parser and the page does.
    function documentText(raw) {
        if (detectFormat(raw) !== 'json') return { text: raw };
        const read = valuesFromJson(raw);
        if (read.error) return { error: read.error };
        const written = toIni(read.values, []);
        if (written.skipped.length !== 0) {
            return {
                error: 'A setting in that document cannot be written into the settings file: ' +
                    nameList(written.skipped) + '. A setting is one line of text addressed as Section.key.'
            };
        }
        return { text: written.text };
    }

    ce.backupDocuments = {
        formats: FORMATS,
        maxImportBytes: MAX_IMPORT_BYTES,
        plural: plural,
        nameList: nameList,
        isSecret: isSecret,
        secretKeys: secretKeys,
        build: build,
        saveFile: saveFile,
        copyToClipboard: copyToClipboard,
        profileSections: profileSections,
        documentText: documentText
    };
}(window.ce = window.ce || {}));
