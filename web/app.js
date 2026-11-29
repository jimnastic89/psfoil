// SPDX-License-Identifier: GPL-3.0-or-later
'use strict';
const $ = id => document.getElementById(id);
let config, activeStore, entries = [], groups = [], selection, stopped = false;
let deletionDialogOpen = false;
let bootConfig;
let metadataWatcher = false;
let metadataWarm = false;
let localEntries = [], installedIds = new Set();
let historySnapshot = '';
let settingsBaseline = null;
const observedCompletions = new Set();

try {
    bootConfig = JSON.parse($('bootstrapSettings').textContent);
} catch (_) {}

history.replaceState({
    screen: 'stores',
    depth: 0
}, '', '#stores');

const kindName = type => type === 'installed' ? 'Local library' : type === 'ownfoil' ? 'Ownfoil API' : 'Tinfoil JSON';

function message(value = '', error = false) {
    $('message').textContent = value;
    $('message').className = error ? 'error' : '';
}

// A visible, ticking indicator for anything waiting on the console payload.
// Nested callers are counted so the bar stays up until the last one finishes.
let activityDepth = 0, activityLabel = '', activityTimer = 0, activityStart = 0;
function activity(label = '') {
    if (label)
        activityLabel = label;
    activityDepth += 1;
    $('activityText').textContent = activityLabel || 'Working';
    $('activity').hidden = false;
    if (!activityTimer) {
        activityStart = Date.now();
        activityTimer = setInterval(() => {
            $('activityElapsed').textContent = ' ' + Math.round((Date.now() - activityStart) / 1000) + 's';
        }, 250);
    }
}
// Relabel the current activity without claiming another nested slot, so a
// long step inside one task can report progress and still be closed once.
function activityLabelSet(label) {
    activityLabel = label;
    if (activityDepth)
        $('activityText').textContent = label;
}
function activityDone() {
    activityDepth = Math.max(0, activityDepth - 1);
    if (activityDepth)
        return;
    clearInterval(activityTimer);
    activityTimer = 0;
    activityStart = 0;
    activityLabel = '';
    $('activity').hidden = true;
    $('activityElapsed').textContent = '';
}

function show(id, push = true) {
    if (push && history.state && history.state.screen !== id)
        history.pushState({
            screen: id,
            storeId: activeStore && activeStore.id,
            depth: history.state.depth + 1
        }, '', '#' + id);
    ['stores', 'catalogue', 'settings', 'downloads', 'stopped'].forEach(x => $(x).hidden = x !== id);
    $('backButton').hidden = !history.state || history.state.depth === 0;
    applyAppearance(id === 'settings');
    updateSettingsPrompt();
}

function applyAppearance(preview = false) {
    document.documentElement.dataset.theme = preview ? $('theme').value : (config && config.theme || 'red');
    document.documentElement.dataset.appearance = preview ? ($('lightMode').checked ? 'light' : 'dark') : (config && config.appearance || 'dark');
}

function element(tag, text, className) {
    const e = document.createElement(tag);
    if (text)
        e.textContent = text;
    if (className)
        e.className = className;
    return e;
}

function makeDialog(id, initialFocus) {
    const overlay = $(id);
    let returnFocus;
    function close() {
        overlay.hidden = true;
        document.body.classList.remove('modalOpen');
        if (returnFocus && returnFocus.isConnected)
            returnFocus.focus();
    }
    overlay.addEventListener('click', event => {
        if (event.target === overlay)
            close();
    });
    overlay.addEventListener('keydown', event => {
        if (event.key === 'Escape') {
            event.preventDefault();
            close();
        }
        if (event.key === 'Tab') {
            const controls = [...overlay.querySelectorAll('input,select,button,[tabindex="0"]')].filter(control => !control.disabled && control.getClientRects().length);
            const first = controls[0],
            last = controls[controls.length - 1];
            if (event.shiftKey && document.activeElement === first) {
                event.preventDefault();
                last.focus();
            } else if (!event.shiftKey && document.activeElement === last) {
                event.preventDefault();
                first.focus();
            }
        }
    });
    return {
        open(trigger) {
            returnFocus = trigger || document.activeElement;
            overlay.hidden = false;
            document.body.classList.add('modalOpen');
            $(initialFocus).focus();
        },
        close
    };
}

function assetIcon(name, fallback, className = '') {
    const url = window.PSFOIL_ICONS && window.PSFOIL_ICONS[name];
    if (!url)
        return fallback;
    const img = element('img', '', 'uiIcon ' + className);
    img.src = url;
    img.alt = '';
    img.setAttribute('aria-hidden', 'true');
    return img;
}

function storeSymbol() {
    const ns = 'http://www.w3.org/2000/svg',
    svg = document.createElementNS(ns, 'svg');
    svg.setAttribute('viewBox', '0 0 32 32');
    svg.setAttribute('aria-hidden', 'true');
    svg.classList.add('storeIcon');
    const path = document.createElementNS(ns, 'path');
    path.setAttribute('d', 'M5 13v15h22V13M3 13l3-9h20l3 9M3 13c0 5 6 5 6 0 0 5 7 5 7 0 0 5 7 5 7 0 0 5 6 5 6 0M12 28V19h8v9');
    path.setAttribute('fill', 'none');
    path.setAttribute('stroke', 'currentColor');
    path.setAttribute('stroke-width', '2');
    path.setAttribute('stroke-linejoin', 'round');
    svg.append(path);
    return assetIcon('store', svg, 'storeIcon');
}

function downloadSymbol() {
    const ns = 'http://www.w3.org/2000/svg',
    svg = document.createElementNS(ns, 'svg'),
    path = document.createElementNS(ns, 'path');
    svg.setAttribute('viewBox', '0 0 24 24');
    svg.setAttribute('aria-hidden', 'true');
    path.setAttribute('d', 'M12 3v12m-5-5 5 5 5-5M4 16v5h16v-5');
    path.setAttribute('fill', 'none');
    path.setAttribute('stroke', 'currentColor');
    path.setAttribute('stroke-width', '2');
    path.setAttribute('stroke-linecap', 'round');
    path.setAttribute('stroke-linejoin', 'round');
    svg.append(path);
    return svg;
}

function groupSummary(group) {
    const sorted = group.entries.slice().sort((a, b) => Number(b.version || 0) - Number(a.version || 0));
    const item = sorted.find(e => e.kind === 'UPDATE') || sorted.find(e => e.kind === 'BASE') || sorted[0];
    let version = item && (item.displayVersion || (item.version != null ? 'v' + item.version : 'Version unknown'));
    const count = new Set(group.entries.filter(e => e.kind === 'DLC').map(e => e.appId)).size;
    return version + (count ? ' · ' + count + ' DLC' : '');
}

function symbol(name) {
    const paths = {
        downloads: 'M4 4h16v16H4zM12 7v9m-4-4 4 4 4-4',
        settings: 'M4 6h16M4 12h16M4 18h16M8 3v6m8 0v6m-6 0v6',
        quit: 'M12 2v10M6 5a9 9 0 1 0 12 0',
        add: 'M12 4v16M4 12h16',
        library: 'M3 3h7v7H3zM14 3h7v7h-7zM3 14h7v7H3zM14 17l3 3 5-6',
        tick: 'M4 12l5 5L20 6',
        trash: 'M4 6h16M9 6V3h6v3M6 6l1 15h10l1-15M10 10v7m4-7v7'
    };
    const svg = downloadSymbol();
    svg.querySelector('path').setAttribute('d', paths[name]);
    return assetIcon(name, svg);
}

function iconButton(id, name, label) {
    const button = $(id);
    button.replaceChildren(symbol(name));
    button.classList.add('iconButton');
    button.setAttribute('aria-label', label);
    button.title = label;
}

[['downloadsButton', 'downloads', 'Downloads'], ['settingsButton', 'settings', 'Settings'], ['quitButton', 'quit', 'Quit'], ['addStore', 'add', 'Add store'], ['newStore', 'add', 'Add store']].forEach(args => iconButton(...args));

const brandIcon = assetIcon('logo', null, 'brandIcon');

if (brandIcon)
    $('home').replaceChildren(brandIcon, element('strong', 'PSFoil'));

function updateInstalled(items) {
    localEntries = items;
    installedIds = new Set(items.filter(e => e.kind === 'BASE').map(e => e.titleId));
}

function totalSize(group) {
    const files = new Map();
    group.entries.forEach(e => files.set(e.fileId || e.entryId || e.path || e.appId, e.size));
    const known = [...files.values()].filter(n => n != null && Number.isFinite(Number(n)) && Number(n) >= 0);
    return sizeLabel(known.reduce((sum, n) => sum + Number(n), 0)) + (known.length < files.size ? ' + unknown' : '');
}

async function api(path, options = {}) {
    const headers = Object.assign({
        'Content-Type': 'application/json'
    }, options.headers);
    const response = await fetch('/api/' + path, Object.assign({}, options, {
                headers
            }));
    const body = await response.json();
    if (!response.ok)
        throw new Error(body.error || 'Request failed');
    return body;
}

async function task(button, action) {
    button.disabled = true;
    button.setAttribute('aria-busy', 'true');
    message();
    let pending = false;
    const timer = setTimeout(() => {
        pending = true;
        activity();
    }, 400);
    try {
        await action();
    } catch (e) {
        message(e.message, true);
    } finally {
        clearTimeout(timer);
        if (pending)
            activityDone();
        button.disabled = false;
        button.removeAttribute('aria-busy');
    }
}

function artwork(entry) {
    const art = element('div', '', 'art');
    const candidates = [...new Set([entry.artworkUrl, entry.metadata && entry.metadata.iconUrl, entry.metadata && entry.metadata.sourceIconUrl].filter(Boolean))];
    const load = () => {
        const url = candidates.shift();
        if (!url) {
            art.textContent = '?';
            return;
        }
        try {
            const parsed = new URL(url, location.href);
            if ((parsed.origin === location.origin || parsed.protocol === 'https:') && !parsed.username && !parsed.password) {
                const img = document.createElement('img');
                const spinner = element('span', '', 'artSpinner');
                img.alt = '';
                // Keep the image in the layout and eager-load it. Hiding it with
                // display:none while using loading=lazy can prevent the console
                // browser from starting the request at all.
                img.loading = 'eager';
                img.style.visibility = 'hidden';
                img.referrerPolicy = 'no-referrer';
                img.decoding = 'async';
                // The payload caches artwork in the background and answers 404
                // until the image is ready, so poll with a backoff that outlasts
                // a couple of queued CDN downloads before falling back.
                const delays = [500, 1500];
                let attempt = 0;
                const retry = () => {
                    // A local proxy miss means its background cache job has not
                    // finished. Try the direct titledb/store URL immediately
                    // instead of making the tile wait through proxy retries.
                    if (parsed.origin === location.origin || attempt >= delays.length) {
                        load();
                        return;
                    }
                    const delay = delays[attempt];
                    attempt += 1;
                    setTimeout(() => {
                        // Skip the request when the tile was re-rendered meanwhile.
                        if (!img.isConnected)
                            return;
                        img.src = url + (url.includes('?') ? '&' : '?') + 'retry=' + attempt;
                    }, delay);
                };
                img.onerror = retry;
                img.onload = () => {
                    spinner.remove();
                    img.style.visibility = 'visible';
                };
                img.src = url;
                art.textContent = '';
                art.append(spinner, img);
            } else
                load();
        } catch (_) {
            load();
        }
    };
    load();
    return art;
}

async function home(push = true) {
    if (bootConfig)
        config = bootConfig;
    else {
        activity('Loading stores...');
        try {
            config = await api('settings');
        } finally {
            activityDone();
        }
    }
    bootConfig = undefined;
    $('lanAddress').textContent = 'http://' + location.host;
    $('storeGrid').textContent = '';
    const library = element('button', '', 'store localLibrary');
    library.type = 'button';
    library.append(symbol('library'), element('strong', 'Installed games'), element('span', 'On this console', 'badge'));
    library.onclick = () => task(library, () => openStore({
            id: 'installed',
            name: 'Installed games',
            type: 'installed'
        }));
    $('storeGrid').append(library);
    config.stores.forEach(store => {
        const button = element('button', '', 'store');
        button.append(storeSymbol(), element('strong', store.name), element('span', kindName(store.type), 'badge'));
        button.type = 'button';
        button.onclick = () => task(button, () => openStore(store));
        $('storeGrid').append(button);
    });
    if (!config.stores.length)
        $('storeGrid').append(element('p', 'Add your first store in Settings.', 'muted'));
    show('stores', push);
    api('status').then(status => {
        if (status.lanUrls && status.lanUrls.length)
            $('lanAddress').textContent = status.lanUrls.join(' · ');
    }).catch(() => {});
}

// Start the titledb refresh in the background without claiming the activity bar or
// waiting for it. The installed-games page only needs the filesystem scan; the title
// names and artwork fill in when this dump lands.
async function warmMetadata() {
    if (metadataWarm)
        return;
    metadataWarm = true;
    try {
        let status = await api('status');
        while (status.metadata.loading && !stopped) {
            await new Promise(resolve => setTimeout(resolve, 1000));
            status = await api('status');
        }
        if (status.metadata.loaded || stopped)
            return;
        await api('metadata/refresh', {
            method: 'POST',
            body: '{}'
        });
    } catch (_) { metadataWarm = false; }
}
// Reports title-database progress in the message line while the dump streams in.
// Deliberately not the activity bar: the catalogue's own activity must clear as
// soon as the filesystem scan is done, so this cannot look like the page is stuck.
function metadataProgress(status, prefix = '') {
    const titles = Number(status.metadata && status.metadata.titles) || 0;
    return (prefix ? prefix + ' ' : '') + 'Loading title database' +
        (titles ? ' (' + titles.toLocaleString() + ' titles read)' : ' (86 MB, one time)') + '...';
}
async function ensureLibraryMetadata(refreshOnReady = false, prefix = '') {
    if (metadataWatcher)
        return;
    metadataWatcher = true;
    try {
        let status = await api('status');
        if (status.metadata.loaded && !refreshOnReady)
            return;
        if (status.metadata.loading) {
            message(metadataProgress(status, prefix));
            while (status.metadata.loading && !stopped) {
                await new Promise(resolve => setTimeout(resolve, 1000));
                status = await api('status');
                if (status.metadata.loading && !stopped)
                    message(metadataProgress(status, prefix));
            }
        } else if (!status.metadata.loaded) {
            // Nothing saved yet: ask the payload to download it in the background.
            message(metadataProgress(status, prefix));
            await api('metadata/refresh', {
                method: 'POST',
                body: '{}'
            });
            while (!stopped) {
                await new Promise(resolve => setTimeout(resolve, 1000));
                status = await api('status');
                if (status.metadata.error)
                    throw new Error(status.metadata.error);
                if (!status.metadata.loading)
                    break;
                message(metadataProgress(status, prefix));
            }
        }
        if (stopped)
            return;
        if (status.metadata.error)
            throw new Error(status.metadata.error);
        if (!status.metadata.loaded)
            throw new Error('Title database did not finish loading');
        // Metadata is in memory now, so re-serve the catalogue from the cache: the
        // titles and artwork fill in without waiting on the store or the disk.
        if (activeStore && !$('catalogue').hidden) {
            const selected = selection;
            await openStore(activeStore, false);
            const group = groups.find(g => g.id === selected);
            if (group)
                selectGame(group);
        }
    } catch (error) {
        if (activeStore && activeStore.type === 'installed')
            message('Titles shown without metadata. ' + error.message, true);
    } finally {
        metadataWatcher = false;
    }
}

// Bumped on every catalogue load so a background refresh can tell whether the
// page it was started for is still on screen.
let catalogueGeneration = 0;
// Turns a catalogue response into the grouped list the page renders. Kept apart
// from openStore so a background refresh can swap the list without rebuilding the
// whole screen.
function applyCatalogue(catalogue) {
    entries = catalogue.items || [];
    const map = new Map();
    entries.forEach((entry, i) => {
        const id = entry.titleId || 'unknown-' + i;
        if (!map.has(id))
            map.set(id, {
                id,
                name: entry.name,
                entries: [],
                metadata: entry.metadata,
                artworkUrl: entry.artworkUrl
            });
        const group = map.get(id);
        group.entries.push(entry);
        if (entry.artworkUrl)
            group.artworkUrl = entry.artworkUrl;
        if (entry.kind === 'BASE')
            group.name = entry.name;
    });
    groups = [...map.values()].sort((a, b) => a.name.localeCompare(b.name));
}

function renderCatalogueSummary() {
    const compressedGames = groups.filter(g => g.entries.some(e => e.format === 'NSZ')).length;
    $('convertAll').textContent = 'Convert all NSZ (' + compressedGames + ' ' + (compressedGames === 1 ? 'game' : 'games') + ')';
    $('convertAll').disabled = !compressedGames;
    renderGames();
    sizeDetailsPanel();
}

// Polls the cached catalogue until the background refresh finishes, then swaps in
// the fresh list. Nothing here blocks the page: the cached titles are already up.
async function watchCatalogueRefresh(store, generation) {
    for (let attempt = 0; attempt < 120; attempt++) {
        if (stopped || generation !== catalogueGeneration)
            return;
        await new Promise(resolve => setTimeout(resolve, 1000));
        if (stopped || generation !== catalogueGeneration)
            return;
        let state;
        try {
            state = await api('stores/' + encodeURIComponent(store.id) + '/catalogue?peek=1');
        } catch (_) {
            return;
        }
        if (state.refreshing)
            continue;
        if (state.refreshError) {
            message('Showing the cached catalogue. Refresh failed: ' + state.refreshError, true);
            return;
        }
        if (!state.cached)
            continue;
        const selected = selection;
        applyCatalogue(state);
        if (selected) {
            const group = groups.find(g => g.id === selected);
            if (group)
                selectGame(group);
        }
        renderCatalogueSummary();
        message('Catalogue refreshed from ' + store.name + '.');
        return;
    }
}

// Polls the installed-games scan until the walk finishes, then swaps in the
// complete list. The titles are already on screen, so this only fills in the
// packages the scan had to reconcile. It is deliberately silent in the global
// activity bar: a background storage check must never make the UI look blocked.
async function watchLibraryScan(generation) {
    try {
        for (let attempt = 0; attempt < 300; attempt++) {
            if (stopped || generation !== catalogueGeneration || $('catalogue').hidden)
                return;
            // Poll quickly at first: the walk usually publishes within a second and
            // the page should fill in as soon as it does.
            await new Promise(resolve => setTimeout(resolve, attempt < 12 ? 250 : 1000));
            if (stopped || generation !== catalogueGeneration || $('catalogue').hidden)
                return;
            let state;
            try {
                state = await api('library');
            } catch (_) {
                return;
            }
            if (state.scanning) {
                // The payload publishes cache/filename entries as it discovers
                // them. Render that partial snapshot now instead of withholding
                // the entire list until the filesystem walk has completed.
                const selected = selection;
                applyCatalogue(state);
                if (selected && !deletionDialogOpen) {
                    const group = groups.find(g => g.id === selected);
                    if (group)
                        selectGame(group);
                }
                renderCatalogueSummary();
                continue;
            }
            const selected = selection;
            applyCatalogue(state);
            if (selected && !deletionDialogOpen) {
                const group = groups.find(g => g.id === selected);
                if (group)
                    selectGame(group);
            }
            renderCatalogueSummary();
            // The "reading packages" note is only true while the walk runs.
            if (!state.metadata || state.metadata.loaded !== false)
                message('');
            return;
        }
    } finally {}
}

async function openStore(store, push = true, forceRefresh = false) {
    const installed = store.type === 'installed';
    deletionDialogOpen = false;
    const generation = ++catalogueGeneration;
    activeStore = store;
    entries = [];
    groups = [];
    selection = undefined;
    $('storeType').textContent = kindName(store.type);
    $('storeName').textContent = store.name;
    $('search').value = '';
    $('count').textContent = '';
    $('games').replaceChildren();
    $('gameDetails').replaceChildren(element('h2', 'Select a game'));
    $('reload').textContent = installed ? 'Refresh installed games' : 'Refresh catalogue';
    $('installedFilter').hidden = installed;
    $('convertAll').hidden = !installed;
    $('uploadButton').hidden = !installed;
    show('catalogue', push);
    activity(installed ? 'Reading installed games...' : 'Reading store catalogue...');
    let libraryError = '';
    let catalogue;
    // The installed-games walk outlives the first response, but never owns the
    // global activity bar: cached titles are usable while reconciliation runs.
    let watching = false;
    try {
        const refresh = forceRefresh ? '?refresh=1' : '';
        catalogue = await api(installed ? 'library' + refresh : 'stores/' + encodeURIComponent(store.id) + '/catalogue' + refresh);
        activityLabelSet(installed ? 'Reading settings...' : 'Reading installed games...');
        config = await api('settings');
        if (installed)
            updateInstalled(catalogue.items);
        else {
            try {
                const library = await api('library');
                updateInstalled(library.items);
                if (library.warnings.length)
                    libraryError = library.warnings.join('\n');
            } catch (e) {
                updateInstalled([]);
                libraryError = 'Could not read installed games: ' + e.message;
            }
        }
        watching = false;
    } catch (error) {
        $('games').replaceChildren(element('p', 'Could not load this catalogue: ' + error.message, 'muted'));
        throw error;
    } finally {
        if (!watching)
            activityDone();
    }
    if (generation !== catalogueGeneration) {
        if (watching)
            activityDone();
        return;
    }
    selection = undefined;
    applyCatalogue(catalogue);
    $('showInstalled').checked = config.showInstalled === true;
    renderCatalogueSummary();
    const scanMs = Number(catalogue.scanMs) || 0;
    const metadataLoaded = !catalogue.metadata || catalogue.metadata.loaded !== false;
    const metadataPending = installed && catalogue.metadataReady === false;
    const scanning = installed && catalogue.scanning === true;
    const warning = libraryError || (catalogue.warnings && catalogue.warnings.length ? catalogue.warnings.join('\n') : '');
    let note = '';
    if (warning)
        note = warning;
    else if (scanning) {
        note = 'Showing ' + groups.length + ' installed ' + (groups.length === 1 ? 'title' : 'titles') +
            '. Updating the library in the background...';
    } else if (metadataPending) {
        // Titles are listed straight away from the filesystem; the title database
        // fills in names and artwork asynchronously and the page refreshes itself
        // when it lands.
        const read = Number(catalogue.metadata && catalogue.metadata.titles) || 0;
        note = 'Showing ' + groups.length + ' installed ' + (groups.length === 1 ? 'title' : 'titles') +
            ' without metadata. The title database is still loading' +
            (read ? ' (' + read.toLocaleString() + ' titles read so far)' : '') + '...';
    } else if (catalogue.cached && catalogue.refreshing)
        note = 'Showing the cached catalogue. Refreshing from ' + store.name + ' in the background...';
    else if (installed && scanMs >= 1000) {
        const inspected = Number(catalogue.inspected) || 0;
        const inspectMs = Number(catalogue.inspectMs) || 0;
        note = 'Read ' + catalogue.items.length + ' installed entries in ' + (scanMs / 1000).toFixed(1) + ' s' +
            (inspected ? ' (' + inspected + ' ' + (inspected === 1 ? 'package' : 'packages') + ' inspected in ' + (inspectMs / 1000).toFixed(1) + ' s)' : '') + '.';
    }
    message(note, Boolean(warning));
    if (scanning)
        watchLibraryScan(generation);
    if (metadataPending)
        ensureLibraryMetadata(true, 'Showing ' + groups.length + ' installed ' + (groups.length === 1 ? 'title' : 'titles') + ' without metadata.');
    else if (!installed && !metadataLoaded)
        ensureLibraryMetadata(false);
    if (!installed && catalogue.refreshing)
        watchCatalogueRefresh(store, generation);
}

function renderGames() {
    $('clearSearch').hidden = !$('search').value;
    const needle = $('search').value.toLowerCase();
    const visible = groups.filter(g => (activeStore.type === 'installed' || $('showInstalled').checked || !installedIds.has(g.id)) && (g.name.toLowerCase().includes(needle) || g.id.toLowerCase().includes(needle)));
    $('games').className = 'games ' + $('view').value;
    $('games').textContent = '';
    $('count').textContent = visible.length + (visible.length === 1 ? ' title · ' : ' titles · ') + entries.length + ' content entries';
    // Render in batches so a large catalogue does not stall the console browser.
    const generation = (renderGames.generation || 0) + 1;
    renderGames.generation = generation;
    let offset = 0;
    function batch() {
        if (renderGames.generation !== generation)
            return;
        visible.slice(offset, offset + 100).forEach(group => {
            const b = element('button', '', 'game' + ($('view').value === 'list' ? ' game-row' : '') + (selection === group.id ? ' selected' : ''));
            b.type = 'button';
            b.setAttribute('aria-pressed', String(selection === group.id));
            b.dataset.group = group.id;
            b.append(artwork(group));
            if (activeStore.type !== 'installed' && installedIds.has(group.id)) {
                const tick = element('span', '', 'installedTick');
                tick.append(symbol('tick'));
                tick.setAttribute('aria-label', 'Installed locally');
                tick.title = 'Installed locally';
                b.append(tick);
            }
            const text = element('span', '', 'gameText');
            text.append(element('strong', group.name));
            if (activeStore.type === 'installed' && group.entries.some(e => e.format === 'NSZ'))
                text.append(element('span', 'NSZ · conversion required', 'nszBadge'));
            const info = element('small', groupSummary(group), 'gameInfo');
            if ($('view').value === 'list')
                info.append(element('span', (group.id.startsWith('unknown-') ? 'Title ID unknown' : group.id), 'gameMeta'), element('span', totalSize(group), 'gameMeta'));
            b.append(text, info);
            b.onclick = () => selectGame(group);
            $('games').append(b);
        });
        offset += 100;
        if (offset < visible.length)
            requestAnimationFrame(batch);
    }
    batch();
    if (!visible.length)
        $('games').append(element('p', 'No matching games.', 'muted'));
}

function sizeLabel(value) {
    if (value == null || !Number.isFinite(Number(value)) || Number(value) < 0)
        return 'size unknown';
    const bytes = Number(value);
    if (bytes < 1000000)
        return (bytes / 1000).toLocaleString('en-US', {
            maximumFractionDigits: 1
        }) + ' KB';
    return bytes < 1000000000 ? Math.round(bytes / 1000000).toLocaleString('en-US') + ' MB' : (bytes / 1000000000).toFixed(2) + ' GB';
}

function selectGame(group) {
    selection = group.id;
    document.querySelectorAll('.game').forEach(b => {
        const selected = b.dataset.group === selection;
        b.classList.toggle('selected', selected);
        b.setAttribute('aria-pressed', String(selected));
    });
    const panel = $('gameDetails');
    panel.scrollTop = 0;
    panel.textContent = '';
    panel.append(artwork(group), element('h2', group.name));
    if (!group.id.startsWith('unknown-'))
        panel.append(element('p', group.id, 'muted'));
    const updates = group.entries.filter(e => e.kind === 'UPDATE');
    const dlc = group.entries.filter(e => e.kind === 'DLC');
    if (activeStore.type === 'installed')
        panel.append(element('h3', 'Installed content'));
    if (activeStore.type === 'ownfoil' || activeStore.type === 'installed') {
        const latest = updates.slice().sort((a, b) => Number(b.version) - Number(a.version))[0];
        const base = group.entries.filter(e => e.kind === 'BASE').sort((a, b) => Number(b.version || 0) - Number(a.version || 0))[0];
        panel.append(element('p', latest ? 'Latest update: ' + (latest.displayVersion || 'v' + latest.version) : base ? 'Base version: ' + (base.displayVersion || (base.version == null ? 'unknown' : 'v' + base.version)) : 'Base version unknown'));
        if (activeStore.type !== 'installed')
            panel.append(downloadAllButton(group));
        else {
            if (group.entries.some(e => e.format === 'NSZ')) {
                const convert = element('button', 'Convert NSZ to NSP', 'downloadAll');
                convert.type = 'button';
                convert.onclick = () => task(convert, () => convertInstalled(group.entries));
                panel.append(convert);
            }
            const remove = element('button', '', 'downloadAll deleteAll');
            remove.type = 'button';
            remove.append(symbol('trash'), element('span', 'Delete all'));
            remove.onclick = () => confirmDeletion(group, group.entries);
            panel.append(remove);
        }
        panel.append(element('p', new Set(dlc.map(x => x.appId)).size + ' DLC items listed'));
    } else {
        panel.append(element('p', 'Version: ' + groupSummary(group)), element('p', 'Total size: ' + totalSize(group)), downloadAllButton(group), element('p', 'Catalogue versions and content types are filename hints. The downloaded package is inspected before sorting.'));
    }
    const list = element('ul');
    group.entries.forEach(e => {
        const row = element('li', '', 'contentRow'),
        label = element('span', (e.kind === 'UNKNOWN' ? e.name : e.kind + ' · ' + (e.displayVersion || (e.version == null ? 'version unknown' : 'v' + e.version))) + ' · ' + sizeLabel(e.size));
        const button = element('button', '', 'contentDownload');
        button.append(assetIcon('download', downloadSymbol()));
        button.type = 'button';
        button.disabled = !e.entryId;
        button.setAttribute('aria-label', 'Download ' + (e.kind === 'UNKNOWN' ? e.name : e.kind) + ' · ' + group.name);
        button.title = 'Download ' + e.kind;
        button.onclick = () => task(button, async() => {
            await queueDownload(e);
            message('Added to downloads.');
        });
        row.append(label);
        if (activeStore.type === 'installed') {
            const remove = element('button', '', 'contentDownload remove');
            remove.type = 'button';
            remove.append(symbol('trash'));
            remove.disabled = !e.fileId;
            remove.setAttribute('aria-label', 'Delete ' + e.kind + ' · ' + group.name);
            remove.title = 'Delete ' + e.kind;
            remove.onclick = () => confirmDeletion(group, [e]);
            row.append(remove, element('p', e.path, 'muted'));
        } else
            row.append(button);
        list.append(row);
    });
    if (activeStore.type === 'installed')
        panel.append(list);
    else {
        const individual = element('details', '', 'individualDownloads');
        individual.append(element('summary', 'Individual files (' + group.entries.length + ')'), list);
        panel.append(individual);
    }
    if (group.metadata && group.metadata.description)
        panel.append(element('p', group.metadata.description));
    sizeDetailsPanel();
}

function downloadAllButton(group) {
    const all = element('button', '', 'downloadAll');
    all.append(assetIcon('download', downloadSymbol()), element('span', 'Download all'));
    all.type = 'button';
    all.onclick = () => task(all, async() => {
        const latest = new Map();
        group.entries.forEach(e => {
            const key = e.appId || e.entryId;
            const old = latest.get(key);
            if (!old || Number(e.version || 0) > Number(old.version || 0))
                latest.set(key, e);
        });
        const entryIds = [...new Set([...latest.values()].map(item => item.entryId).filter(Boolean))];
        await api('downloads', {
            method: 'POST',
            body: JSON.stringify({
                storeId: activeStore.id,
                entryIds,
                title: group.name
            })
        });
        message('Game and add-ons added to downloads.');
        await refreshDownloads();
    });
    return all;
}

async function convertInstalled(items) {
    const fileIds = [...new Set(items.filter(e => e.format === 'NSZ').map(e => e.fileId))];
    const result = await api('library/convert', {
        method: 'POST',
        body: JSON.stringify({
            fileIds
        })
    });
    message(result.games + ' ' + (result.games === 1 ? 'game' : 'games') + ' queued for conversion. Original NSZ files are removed after verification.');
    await refreshDownloads();
}

$('convertAll').onclick = () => task($('convertAll'), () => convertInstalled(entries));

function confirmDeletion(group, items) {
    const files = [...new Map(items.filter(e => e.fileId).map(e => [e.fileId, e])).values()];
    if (!files.length)
        return;
    deletionDialogOpen = true;
    const panel = $('gameDetails');
    panel.replaceChildren(element('h2', 'Delete installed files?'), element('p', 'These files will be permanently deleted. Any other content bundled inside them will also be removed.'));
    const list = element('ul');
    files.forEach(e => list.append(element('li', e.path + ' · ' + sizeLabel(e.size))));
    panel.append(list);
    const remove = element('button', 'Delete permanently', 'remove'),
    cancel = element('button', 'Cancel', 'secondary');
    remove.type = cancel.type = 'button';
    remove.onclick = () => task(remove, async() => {
        const result = await api('library/delete', {
            method: 'POST',
            body: JSON.stringify({
                fileIds: files.map(e => e.fileId),
                confirmed: true
            })
        });
        await openStore(activeStore, false);
        message(result.errors.length ? result.errors.map(e => e.path + ': ' + e.error).join('\n') : result.deleted.length + ' file(s) deleted.', Boolean(result.errors.length));
    });
    cancel.onclick = () => {
        deletionDialogOpen = false;
        selectGame(group);
    };
    panel.append(remove, cancel);
    panel.scrollTop = 0;
    sizeDetailsPanel();
}

function sizeDetailsPanel() {
    if ($('catalogue').hidden)
        return;
    const panel = $('gameDetails'),
    top = Math.max(18, panel.getBoundingClientRect().top);
    panel.style.maxHeight = Math.max(180, window.innerHeight - top - 18) + 'px';
}

window.addEventListener('resize', sizeDetailsPanel);
window.addEventListener('scroll', sizeDetailsPanel, {
    passive: true
});

async function queueDownload(entry) {
    return api('downloads', {
        method: 'POST',
        body: JSON.stringify({
            storeId: activeStore.id,
            entryId: entry.entryId
        })
    });
}

function storeEditor(store = {}) {
    const box = element('div', '', 'storeEditor');
    box.dataset.id = store.id || '';
    const header = element('div', '', 'storeEditorHeader'),
    title = element('strong', store.name || 'New store');
    const edit = element('button', 'Edit', 'secondary'),
    remove = element('button', 'Remove', 'remove');
    edit.type = remove.type = 'button';
    const fields = element('div', '', 'fields');
    fields.hidden = Boolean(store.id);
    box.classList.toggle('editing', !fields.hidden);
    edit.setAttribute('aria-expanded', String(!fields.hidden));
    edit.onclick = () => {
        fields.hidden = !fields.hidden;
        box.classList.toggle('editing', !fields.hidden);
        edit.textContent = fields.hidden ? 'Edit' : 'Collapse';
        edit.setAttribute('aria-expanded', String(!fields.hidden));
    };
    remove.onclick = () => {
        box.remove();
        updateSettingsPrompt();
    };
    header.append(title, edit, remove);
    const add = (name, label, type, value) => {
        const l = element('label', label);
        const input = element('input');
        input.name = name;
        input.type = type;
        input.value = value || '';
        input.required = name === 'name' || name === 'url';
        if (type === 'password') {
            input.autocomplete = 'new-password';
            input.placeholder = store.hasPassword ? 'Leave blank to retain saved password' : 'Store password';
        }
        l.append(input);
        fields.append(l);
        if (name === 'name')
            input.oninput = () => {
                title.textContent = input.value || 'New store';
            };
    };
    add('name', 'Store name', 'text', store.name);
    const label = element('label', 'Store type');
    const type = element('select');
    type.name = 'type';
    ['ownfoil', 'tinfoil'].forEach(value => {
        const option = element('option', kindName(value));
        option.value = value;
        type.append(option);
    });
    type.value = store.type || 'ownfoil';
    label.append(type);
    fields.append(label);
    add('url', 'Store URL', 'text', store.url || 'http://10.0.0.1:8465');
    add('username', 'Store username', 'text', store.username);
    add('password', 'Store password', 'password', '');
    edit.textContent = fields.hidden ? 'Edit' : 'Collapse';
    box.append(header, fields);
    $('storeFields').append(box);
}

function readStoreEditor(box) {
    const store = {
        id: box.dataset.id
    };
    box.querySelectorAll('input,select').forEach(input => {
        if (input.name !== 'password' || input.value)
            store[input.name] = input.value;
    });
    return store;
}

function settingsDraft() {
    return {
        region: $('region').value,
        language: $('language').value,
        theme: $('theme').value,
        appearance: $('lightMode').checked ? 'light' : 'dark',
        downloadDirectory: $('downloadDirectory').value,
        splitDownloads: $('splitDownloads').checked,
        stores: [...$('storeFields').querySelectorAll('.storeEditor')].map(readStoreEditor)
    };
}

function settingsChanged() {
    return settingsBaseline !== null && JSON.stringify(settingsDraft()) !== settingsBaseline;
}

function updateSettingsPrompt() {
    const visible = !$('settings').hidden && settingsChanged();
    $('settingsSavePrompt').hidden = !visible;
    document.body.classList.toggle('settingsDirty', visible);
}

async function loadRawSettings() {
    $('rawConfigJson').textContent = 'Loading saved configuration…';
    try {
        const result = await api('settings/raw');
        $('rawConfigPath').textContent = result.path;
        $('rawConfigJson').textContent = JSON.stringify(result.config, null, 2);
        $('rawConfigNote').textContent = (result.exists ? 'Saved configuration; unsaved edits are not shown.' : 'No settings file exists yet; showing active defaults.') + ' Password values are redacted.';
    } catch (error) {
        $('rawConfigJson').textContent = 'Unable to read saved configuration: ' + error.message;
    }
}

async function settingsPage(push = true, force = false) {
    if (!force && settingsChanged()) {
        show('settings', push);
        return;
    }
    config = await api('settings');
    $('region').value = config.region;
    $('language').value = config.language;
    $('theme').value = config.theme || 'red';
    $('lightMode').checked = config.appearance === 'light';
    $('downloadDirectory').value = config.downloadDirectory || '';
    $('splitDownloads').checked = config.splitDownloads !== false;
    $('storeFields').textContent = '';
    config.stores.forEach(s => storeEditor(s));
    settingsBaseline = JSON.stringify(settingsDraft());
    show('settings', push);
    const status = await api('status');
    $('tileStatus').textContent = status.tile;
    $('rawConfigPath').textContent = status.settingsPath;
    if ($('rawConfigDetails').open)
        await loadRawSettings();
}

$('home').onclick = e => {
    e.preventDefault();
    task($('home'), () => home());
};

function back() {
    if (history.state && history.state.depth > 0)
        history.back();
    else
        task($('backButton'), () => home(false));
}

$('backButton').onclick = back;

window.addEventListener('popstate', () => task($('backButton'), async() => {
        if (stopped)
            return;
        const route = history.state || {
            screen: 'stores',
            depth: 0
        };
        if (route.screen === 'settings')
            await settingsPage(false);
        else if (route.screen === 'catalogue' && activeStore && activeStore.id === route.storeId)
            show('catalogue', false);
        else if (route.screen === 'catalogue') {
            if (route.storeId === 'installed') {
                await openStore({
                    id: 'installed',
                    name: 'Installed games',
                    type: 'installed'
                }, false);
                return;
            }
            config = await api('settings');
            const store = config.stores.find(s => s.id === route.storeId);
            if (store)
                await openStore(store, false);
            else
                await home(false);
        } else if (route.screen === 'downloads') {
            show('downloads', false);
            await refreshDownloads();
        } else
            await home(false);
    })
);

$('settingsButton').onclick = () => task($('settingsButton'), () => settingsPage());

const storeDialog = makeDialog('storeOverlay', 'newStoreName');

function closeStoreOverlay() {
    storeDialog.close();
}

function openStoreOverlay(button) {
    $('addStoreForm').reset();
    $('storeOverlayError').textContent = '';
    storeDialog.open(button);
}

$('addStore').onclick = () => openStoreOverlay($('addStore'));
$('newStore').onclick = () => openStoreOverlay($('newStore'));
$('cancelAddStore').onclick = closeStoreOverlay;
$('addStoreForm').onsubmit = async e => {
    e.preventDefault();
    const save = $('saveNewStore');
    save.disabled = true;
    $('storeOverlayError').textContent = '';
    try {
        const settings = await api('settings');
        const store = {
            name: $('newStoreName').value.trim(),
            type: $('newStoreType').value,
            url: $('storeUrl').value.trim(),
            username: $('storeUsername').value,
            password: $('storePassword').value
        };
        settings.stores.push(store);
        await api('settings', {
            method: 'POST',
            body: JSON.stringify(settings)
        });
        config = await api('settings');
        if (settingsBaseline !== null) {
            const baseline = JSON.parse(settingsBaseline);
            storeEditor(config.stores[config.stores.length - 1]);
            baseline.stores.push(readStoreEditor($('storeFields').lastElementChild));
            settingsBaseline = JSON.stringify(baseline);
            updateSettingsPrompt();
        }
        if ($('settings').hidden)
            await home(false);
        if ($('rawConfigDetails').open)
            await loadRawSettings();
        closeStoreOverlay();
        message('Store saved.');
    } catch (error) {
        $('storeOverlayError').textContent = error.message;
    } finally {
        save.disabled = false;
    }
};
$('cancelSettings').onclick = back;
$('search').oninput = renderGames;
$('view').onchange = renderGames;
$('clearSearch').onclick = () => {
    $('search').value = '';
    renderGames();
    $('search').focus();
};
$('showInstalled').onchange = () => task($('showInstalled'), async() => {
    const showInstalled = $('showInstalled').checked;
    try {
        await api('preferences', {
            method: 'POST',
            body: JSON.stringify({
                showInstalled
            })
        });
        config.showInstalled = showInstalled;
        renderGames();
    } catch (e) {
        $('showInstalled').checked = !showInstalled;
        throw e;
    }
});
$('reload').onclick = () => task($('reload'), () => openStore(activeStore, true, true));
$('settingsForm').onsubmit = e => e.preventDefault();
$('settingsForm').addEventListener('input', updateSettingsPrompt);
$('settingsForm').addEventListener('change', updateSettingsPrompt);
$('rawConfigDetails').ontoggle = () => {
    if ($('rawConfigDetails').open)
        loadRawSettings();
};
$('discardSettings').onclick = () => task($('discardSettings'), () => settingsPage(false, true));
$('settingsForm').addEventListener('keydown', e => {
    if (e.key === 'Enter' && e.target.tagName === 'INPUT')
        e.preventDefault();
});
$('theme').onchange = $('lightMode').onchange = () => applyAppearance(true);
$('saveSettings').onclick = () => {
    document.querySelectorAll('.storeEditor input:invalid').forEach(input => {
        input.closest('.fields').hidden = false;
        input.closest('.storeEditor').classList.add('editing');
    });
    if (!$('settingsForm').reportValidity())
        return;
    task($('saveSettings'), async() => {
        await api('settings', {
            method: 'POST',
            body: JSON.stringify(settingsDraft())
        });
        // Stay on the form after an explicit save, retaining the saved server IDs.
        await settingsPage(false, true);
        message('Settings saved.');
    });
};
$('repairTile').onclick = () => task($('repairTile'), async() => {
    const result = await api('tile/install', {
        method: 'POST',
        body: '{}'
    });
    $('tileStatus').textContent = result.tile;
    message(result.tile);
});
$('metadataRefresh').onclick = () => task($('metadataRefresh'), async() => {
    activity('Downloading titledb metadata...');
    try {
        let status = await api('metadata/refresh', {
            method: 'POST',
            body: '{}'
        });
        while (status.metadata.loading && !stopped) {
            await new Promise(resolve => setTimeout(resolve, 1000));
            status = await api('status');
            if (status.metadata.error)
                throw new Error(status.metadata.error);
        }
        if (status.metadata.error)
            throw new Error(status.metadata.error);
        message('Cached metadata for ' + status.metadata.titles + ' titles. Reopen a store to apply it.');
    } finally {
        activityDone();
    }
});

async function refreshDownloads() {
    const {
        jobs
    } = await api('downloads');
    const completed = jobs.filter(job => job.status === 'completed' && !observedCompletions.has(job.id));
    if (completed.length) {
        activity('Refreshing installed games...');
        try {
            updateInstalled((await api('library')).items);
            if (activeStore && !$('catalogue').hidden) {
                if (activeStore.type === 'installed') {
                    const selected = selection;
                    await openStore(activeStore, false);
                    const group = groups.find(g => g.id === selected);
                    if (group)
                        selectGame(group);
                } else
                    renderGames();
            }
        } catch (_) {} finally {
            activityDone();
        }
        completed.forEach(job => observedCompletions.add(job.id));
    }
    const active = jobs.filter(job => ['queued', 'downloading', 'converting', 'inspecting'].includes(job.status));
    const current = active.find(job => job.status !== 'queued') || active[0];
    $('downloadActivity').hidden = !current;
    sizeDetailsPanel();
    if (current) {
        $('downloadActivityText').textContent = current.name + ' · ' + current.status + (current.status === 'downloading' && current.total ? ' · ' + Math.min(100, Math.floor(current.received / current.total * 100)) + '%' : '') + (active.length > 1 ? ' · ' + (active.length - 1) + ' queued' : '');
        setProgress($('downloadProgress'), current);
    }
    if ($('downloads').hidden)
        return;
    const snapshot = JSON.stringify(jobs);
    if (snapshot === historySnapshot)
        return;
    historySnapshot = snapshot;
    $('downloadJobs').textContent = '';
    if (!jobs.length)
        $('downloadJobs').append(element('p', 'No downloads queued.', 'muted'));
    jobs.forEach(job => {
        const status = job.status.charAt(0).toUpperCase() + job.status.slice(1);
        const row = element('article', '', 'downloadJob'),
        header = element('div', '', 'downloadJobHeader');
        header.append(element('h3', job.name));
        if (['completed', 'failed', 'cancelled'].includes(job.status)) {
            const clear = element('button', '×', 'historyClear');
            clear.type = 'button';
            clear.setAttribute('aria-label', 'Clear ' + job.name + ' from history');
            clear.title = 'Clear history item';
            clear.onclick = () => task(clear, async() => {
                await api('downloads/clear', {
                    method: 'POST',
                    body: JSON.stringify({
                        id: job.id
                    })
                });
                await refreshDownloads();
            });
            header.append(clear);
        }
        row.append(header, element('p', status + (job.received || job.total ? ' ' + (job.status === 'downloading' && job.total ? sizeLabel(job.received) + ' / ' + sizeLabel(job.total) : sizeLabel(job.received || 0)) : '')));
        if (job.converted != null)
            row.append(element('p', 'Converted ' + sizeLabel(job.converted)));
        if (job.error)
            row.append(element('p', job.error));
        if (job.destination) {
            const path = element('p', job.destination, 'downloadPath muted');
            path.title = job.destination;
            row.append(path);
        }
        if (job.stagedPath)
            row.append(element('p', 'Verified file retained at: ' + job.stagedPath, 'muted'));
        if (['downloading', 'converting', 'inspecting'].includes(job.status)) {
            const progress = element('progress');
            setProgress(progress, job);
            row.append(progress);
        }
        if (['queued', 'downloading', 'converting', 'inspecting'].includes(job.status)) {
            const cancel = element('button', 'Cancel', 'secondary');
            cancel.type = 'button';
            cancel.onclick = () => task(cancel, async() => {
                await api('downloads/' + job.id + '/cancel', {
                    method: 'POST',
                    body: '{}'
                });
                await refreshDownloads();
            });
            row.append(cancel);
        }
        $('downloadJobs').append(row);
    });
}
function setProgress(progress, job) {
    progress.max = 1;
    progress.setAttribute('aria-label', job.name + ' · ' + job.status);
    if (job.status === 'downloading' && job.total)
        progress.value = Math.min(1, job.received / job.total);
    else if (job.status === 'converting' && job.conversionTotal)
        progress.value = Math.min(1, (job.converted || 0) / job.conversionTotal);
    else
        progress.removeAttribute('value');
}
$('downloadsButton').onclick = () => task($('downloadsButton'), async() => {
    show('downloads');
    await refreshDownloads();
});
$('clearDownloads').onclick = () => task($('clearDownloads'), async() => {
    await api('downloads/clear', {
        method: 'POST',
        body: '{}'
    });
    await refreshDownloads();
});
$('downloadActivity').onclick = () => task($('downloadsButton'), async() => {
    show('downloads');
    await refreshDownloads();
});
const downloadPoll = setInterval(() => {
    if (!stopped && !document.hidden)
        refreshDownloads().catch(() => {});
}, 1000);
$('quitButton').onclick = () => task($('quitButton'), async() => {
    await api('quit', {
        method: 'POST',
        body: '{}'
    });
    stopped = true;
    clearInterval(downloadPoll);
    message();
    show('stopped', false);
    $('downloadActivity').hidden = true;
    document.querySelectorAll('header button,header a').forEach(e => {
        e.hidden = true;
    });
});
$('retryBoot').onclick = () => location.reload();
(async() => {
    try {
        await home(false);
        $('bootLoading').hidden = true;
        document.body.classList.remove('booting');
        // The 86 MiB titledb dump is the slowest thing PSFoil does. Start it here,
        // in the background, so opening "Installed games" never waits on it.
        warmMetadata();
        refreshDownloads().catch(() => {});
    } catch (error) {
        $('bootLoadingText').textContent = 'Could not load PSFoil: ' + error.message;
        $('retryBoot').hidden = false;
    }
})();
