// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <string_view>

namespace jellyfin {
inline constexpr std::string_view LocalRemotePage = R"HTML(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="referrer" content="no-referrer">
<meta name="theme-color" content="#11111a">
<title>Jellyfin NX Remote</title>
<style>
:root {
    color-scheme: dark;
    font-family: system-ui, sans-serif;
    background: #11111a;
    color: #f5f3fa;
    --surface: #1c1c29;
    --raised: #242436;
    --line: #3b3a50;
    --muted: #b6b4ca;
    --accent: #d2c3ff;
    --mint: #9ae4d3;
    --warn: #ffccab;
    --gutter: clamp(16px, 4vw, 52px);
}
* { box-sizing: border-box; }
[hidden] { display: none !important; }
body { margin: 0; min-height: 100vh; }
button, input, select { color: inherit; font: inherit; }
button {
    display: inline-flex; align-items: center; justify-content: center; gap: 8px;
    min-height: 44px; border: 1px solid var(--line); border-radius: 10px;
    padding: 8px 14px; background: var(--surface); cursor: pointer; font-weight: 650;
}
button:disabled { opacity: .45; cursor: default; }
:focus-visible { outline: 2px solid var(--mint); outline-offset: 3px; }
@media (hover: hover) { button:hover:not(:disabled) { border-color: #8c81ae; background: var(--raised); } }
button.primary { background: var(--accent); border-color: transparent; color: #201934; }
@media (hover: hover) { button.primary:hover:not(:disabled) { background: #e2d9ff; } }
button.ghost { background: transparent; }
input:not([type=range]) {
    min-width: 0; min-height: 46px; padding: 10px 13px;
    background: #151521; border: 1px solid var(--line); border-radius: 10px;
}
input::placeholder { color: var(--muted); }
input[type=range] { accent-color: var(--accent); width: 100%; min-height: 44px; margin: 0; cursor: pointer; }
h1, h2, p { margin: 0; }
h1 { font-size: clamp(30px, 5vw, 54px); line-height: 1.07; letter-spacing: -.05em; overflow-wrap: anywhere; }
small, .muted { color: var(--muted); }
.icon { min-width: 44px; padding: 0; font-size: 18px; }
.sr-only { position: absolute; width: 1px; height: 1px; padding: 0; margin: -1px; overflow: hidden; clip-path: inset(50%); white-space: nowrap; }

.topbar { border-bottom: 1px solid #2a293a; }
.topbar-inner {
    max-width: 1440px; margin: auto; padding: 14px var(--gutter); min-height: 72px;
    display: flex; align-items: center; justify-content: space-between; flex-wrap: wrap; gap: 8px 14px;
}
.brand { display: flex; align-items: center; gap: 10px; font-weight: 750; letter-spacing: -.035em; font-size: 18px; }
.brand-mark {
    display: grid; place-items: center; flex: 0 0 36px; width: 36px; height: 36px;
    border-radius: 11px; background: var(--accent); color: #201934; font-size: 14px;
}
.connection { display: flex; align-items: center; gap: 8px; font-size: 13px; color: var(--muted); }
.connection::before { content: ""; width: 8px; height: 8px; border-radius: 50%; background: #777389; }
.connection[data-state=online]::before { background: var(--mint); }
.connection[data-state=offline]::before { background: var(--warn); }

.pair {
    display: grid; grid-template-columns: minmax(0, 1fr) minmax(0, .95fr); align-items: center;
    gap: clamp(26px, 6vw, 64px); max-width: 1050px; margin: clamp(36px, 10vh, 108px) auto;
    padding: 0 var(--gutter);
}
.pair-art {
    min-height: 340px; display: grid; place-items: center; overflow: hidden;
    border-radius: 26px; border: 1px solid var(--line);
    background: repeating-radial-gradient(circle at center, transparent 0 42px, #ffffff12 43px 44px),
                linear-gradient(144deg, #3b2c64, #232643 58%, #24494c);
}
.console {
    display: grid; grid-template-columns: 24px minmax(0, 150px) 24px; width: min(72%, 198px);
    height: 96px; border-radius: 20px; background: #11111a; box-shadow: 0 22px 45px #100d2a99;
    transform: rotate(-9deg);
}
.console span { position: relative; background: var(--accent); border-radius: 18px 0 0 18px; }
.console span:last-child { background: var(--mint); border-radius: 0 18px 18px 0; }
.console span::after {
    content: ""; position: absolute; left: 8px; top: 30px; width: 8px; height: 8px;
    border-radius: 50%; background: #282540;
}
.console strong { display: grid; place-items: center; margin: 7px; color: var(--accent); background: #292140; border-radius: 6px; font-size: 24px; }
.pair p { line-height: 1.55; margin-top: 14px; }
.pair form { display: grid; gap: 9px; margin-top: 24px; }
.pair label { font-size: 14px; font-weight: 700; }
.pair input { font-family: ui-monospace, monospace; width: 100%; }
.pair .primary { margin-top: 4px; }
.pair .error { margin-top: 0; color: var(--warn); font-size: 14px; }

.workspace {
    display: grid; grid-template-columns: minmax(0, 1fr) minmax(280px, 330px);
    max-width: 1440px; margin: auto; padding: 32px var(--gutter) 56px;
    align-items: start; gap: clamp(24px, 4vw, 54px);
}
.browse { min-width: 0; }
.library-nav { display: flex; flex-wrap: wrap; gap: 8px; margin-bottom: 20px; }
.library-nav button { font-size: 14px; }
.browse-header {
    padding: clamp(18px, 4vw, 32px); border: 1px solid var(--line); border-radius: 20px;
    background: radial-gradient(ellipse at 95% 0%, #3b315a, transparent 63%), var(--surface);
}
.browse-header form { display: flex; gap: 8px; margin-top: 18px; }
.browse-header input { flex: 1; }
.browse-tools {
    display: flex; justify-content: space-between; align-items: center; gap: 12px;
    margin: 16px 0 12px; color: var(--muted); font-size: 14px;
}
.items {
    display: grid; grid-template-columns: repeat(auto-fit,minmax(min(100%, 195px), 1fr));
    gap: 10px; list-style: none; padding: 0; margin: 0;
}
.items li { min-width: 0; }
.item {
    width: 100%; height: 100%; min-height: 76px; text-align: left; justify-content: flex-start;
    gap: 12px; padding: 11px 13px;
}
.item-art {
    display: grid; place-items: center; flex: 0 0 42px; width: 42px; height: 42px; border-radius: 9px;
    background: #373050; color: var(--accent); font-size: 18px;
}
.folder .item-art { background: #263c42; color: var(--mint); }
.item-copy { flex: 1; min-width: 0; }
.item-copy > span { display: block; font-size: 15px; line-height: 1.25; overflow-wrap: anywhere; }
.item-copy small { display: block; margin-top: 4px; font-size: 12px; font-weight: 500; }
.item-action { color: var(--muted); font-size: 16px; }
.items[aria-busy=true] { opacity: .55; }
.empty, .offline-banner { padding: 18px; border: 1px solid var(--line); border-radius: 12px; }
.empty p { margin-top: 6px; color: var(--muted); }
.empty button { margin-top: 12px; }
.offline-banner { color: var(--warn); font-size: 14px; margin-bottom: 20px; }
.page-nav { margin-top: 18px; display: flex; align-items: center; gap: 8px; justify-content: space-between; font-size: 13px; }
.page-nav button { padding-inline: 10px; }

.player {
    position: sticky; top: 16px; min-width: 0; border: 1px solid var(--line);
    border-radius: 20px; background: var(--surface); overflow: hidden;
}
.player-cover {
    margin: 12px 12px 0; height: 126px; display: grid; place-items: center; border-radius: 12px;
    background: repeating-radial-gradient(circle, transparent 0 22px, #ffffff12 23px 24px),
                linear-gradient(130deg, #49356a, #2c2c4a 55%, #285052);
}
.player-cover span {
    display: grid; place-items: center; width: 44px; height: 44px; color: var(--accent);
    background: #15152680; border: 1px solid #ffffff40; border-radius: 50%;
}
.player-main { padding: 17px 14px 12px; }
.now h2 { font-size: 13px; color: var(--muted); font-weight: 650; }
.now strong { display: block; margin-top: 4px; font-size: 19px; line-height: 1.25; overflow-wrap: anywhere; }
.transport { display: grid; grid-template-columns: repeat(6,minmax(0,1fr)); gap: 4px; margin-top: 8px; }
.transport button { padding: 0; font-size: 15px; }
.transport .primary { font-size: 16px; }
.timing { display: flex; justify-content: space-between; align-items: center; gap: 8px; color: var(--muted); font-size: 12px; font-variant-numeric: tabular-nums; }
#position { text-align: right; }
.player-footer {
    border-top: 1px solid #333246; padding: 0 14px;
    display: flex; flex-wrap: wrap; justify-content: space-between; align-items: start; gap: 0 8px;
}
.player-footer button, .player-footer summary { font-size: 13px; }
.player-footer > button { border: 0; padding-inline: 0; color: var(--muted); }
.player-footer details { min-width: 0; flex: 1 0 auto; }
.player-footer details[open] { flex-basis: 100%; }
summary { min-height: 44px; line-height: 44px; cursor: pointer; white-space: nowrap; }
.seek-form { display: flex; gap: 8px; padding-bottom: 12px; }
.seek-form input { width: 100%; }
.track-fields { display: flex; gap: 8px; padding-bottom: 12px; }
.track-fields label { display: grid; flex: 1; gap: 3px; min-width: 0; color: var(--muted); font-size: 13px; }
.track-fields select {
    width: 100%; min-width: 0; min-height: 44px; padding: 6px 8px;
    background: var(--raised); border: 1px solid var(--line); border-radius: 8px;
}
.resume-shelf { margin: 18px 0 22px; }
.resume-shelf h2 { margin-bottom: 8px; font-size: 18px; }
.notice {
    background: var(--raised); border: 1px solid var(--line); border-radius: 10px;
    padding: 10px 12px; margin-top: 12px; font-size: 14px; overflow-wrap: anywhere;
}
.notice:empty { display: none; }
.notice.error { color: var(--warn); }

@media (max-width: 760px) {
    .workspace { display: block; padding-top: 20px; padding-bottom: calc(24px + var(--dock-space, 150px)); }
    .player {
        position: fixed; z-index: 2; left: max(10px,env(safe-area-inset-left)); right: max(10px,env(safe-area-inset-right));
        top: auto; bottom: max(8px,env(safe-area-inset-bottom)); max-height: 70vh; overflow-y: auto;
        box-shadow: 0 8px 40px #080810c0;
    }
    .player-cover { display: none; }
    .player-main { padding-top: 12px; }
    .now strong { font-size: 16px; }
}
@media (max-width: 600px) {
    .pair { grid-template-columns: minmax(0,1fr); margin-top: 24px; }
    .pair-art { min-height: 136px; }
}
@media (max-width: 340px) {
    .browse-header form { flex-wrap: wrap; }
    .browse-header input { flex-basis: 100%; }
    .page-nav { flex-wrap: wrap; }
    .player-main { padding-inline: 10px; }
    .player-footer { padding-inline: 10px; column-gap: 5px; }
    .player-footer button, .player-footer summary { font-size: 12px; }
    .transport { gap: 2px; }
}
@media (max-width: 310px) {
    .transport { grid-template-columns: repeat(3,minmax(0,1fr)); }
}
</style>
</head>
<body>
<header class="topbar"><div class="topbar-inner">
    <div class="brand"><span class="brand-mark" aria-hidden="true">▶</span> Jellyfin NX Remote</div>
    <div class="connection" id="connection" role="status">Not paired</div>
</div></header>

<main>
<section id="pair" class="pair" aria-labelledby="pairTitle">
    <div class="pair-art" aria-hidden="true"><div class="console"><span></span><strong>▶</strong><span></span></div></div>
    <div>
        <h1 id="pairTitle">Pair with your Switch</h1>
        <p class="muted" id="pairHint">Find the pairing code in Jellyfin NX under <strong>Settings → Player → Allow phone remote control</strong>.</p>
        <form id="pairForm">
            <label for="pairCode">Pairing code</label>
            <input id="pairCode" name="code" autocomplete="off" autocapitalize="none" spellcheck="false" maxlength="32" required aria-describedby="pairHint pairError">
            <button id="connectButton" class="primary" type="submit">Connect to Switch</button>
            <p id="pairError" class="error" role="alert" hidden></p>
        </form>
        <p class="muted"><small>Keep Jellyfin NX open and both devices on the same network. Scanning the Switch’s QR code pairs this browser automatically.</small></p>
    </div>
</section>

<div id="remote" class="workspace" hidden>
    <section class="browse" aria-labelledby="heading">
        <p id="offlineBanner" class="offline-banner" hidden>Can’t reach your Switch. Keep Jellyfin NX open and check the network. Retrying automatically.</p>
        <nav id="libraryNav" class="library-nav" aria-label="Library navigation" hidden>
            <button id="home" class="ghost" type="button">Libraries</button>
            <button id="back" class="ghost" type="button" hidden>← Back</button>
        </nav>
        <div class="browse-header">
            <h1 id="heading" tabindex="-1">Libraries</h1>
            <form id="searchForm" role="search">
                <label for="search" class="sr-only">Search all libraries</label>
                <input id="search" type="search" maxlength="200" placeholder="Search all libraries" enterkeyhint="search">
                <button class="primary" type="submit">Search</button>
            </form>
        </div>
        <section id="resumeShelf" class="resume-shelf" aria-labelledby="resumeHeading" hidden>
            <h2 id="resumeHeading">Continue Watching</h2>
            <ul id="resumeItems" class="items"></ul>
        </section>
        <div class="browse-tools">
            <p id="itemCount" role="status"></p>
            <button id="refresh" class="icon ghost" type="button" aria-label="Refresh items" title="Refresh items">↻</button>
        </div>
        <ul id="items" class="items" aria-busy="false"></ul>
        <div id="empty" class="empty" hidden>
            <strong id="emptyTitle"></strong><p id="emptyText"></p>
            <button id="retryBrowse" type="button" hidden>Try again</button>
        </div>
        <nav id="pagination" class="page-nav" aria-label="Browse pages" hidden>
            <button id="prev" type="button">← Previous</button>
            <span id="pageLabel"></span>
            <button id="next" type="button">Next →</button>
        </nav>
    </section>

    <aside id="player" class="player" aria-labelledby="nowLabel">
        <div class="player-cover" aria-hidden="true"><span>▶</span></div>
        <div class="player-main">
            <div class="now"><h2 id="nowLabel">Now on Switch</h2><strong id="playing">Nothing playing</strong></div>
            <div id="playback" hidden>
                <div id="timeline" hidden>
                    <input id="scrubber" type="range" min="0" max="0" step="1" value="0" aria-label="Playback position">
                </div>
                <div class="timing"><span id="playState"></span><span id="position"></span></div>
                <div class="transport">
                    <button type="button" data-command="PreviousTrack" aria-label="Previous track" title="Previous track">▏◀</button>
                    <button type="button" data-command="Rewind" aria-label="Rewind 10 seconds" title="Rewind 10 seconds">↶10</button>
                    <button type="button" id="playPause" class="primary" data-command="PlayPause" aria-label="Play or pause" title="Play or pause">▶</button>
                    <button type="button" data-command="FastForward" aria-label="Forward 10 seconds" title="Forward 10 seconds">10↷</button>
                    <button type="button" data-command="NextTrack" aria-label="Next episode or track" title="Next episode or track">▶▕</button>
                    <button type="button" data-command="Stop" aria-label="Stop playback" title="Stop playback">■</button>
                </div>
            </div>
            <p id="notice" class="notice" role="status"></p>
        </div>
        <div class="player-footer">
            <details id="trackPanel" hidden>
                <summary>Audio &amp; subtitles</summary>
                <div class="track-fields">
                    <label id="audioField">Audio track<select id="audioTrack"></select></label>
                    <label id="subtitleField">Subtitles<select id="subtitleTrack"></select></label>
                </div>
            </details>
            <details id="seekPanel" hidden>
                <summary>Jump to time</summary>
                <form id="seekForm" class="seek-form">
                    <label class="sr-only" for="seek">Position in seconds</label>
                    <input id="seek" type="number" inputmode="numeric" min="0" max="359999" step="1" placeholder="Seconds" required>
                    <button type="submit">Go</button>
                </form>
            </details>
            <button type="button" id="disconnect" class="ghost">Disconnect</button>
        </div>
    </aside>
</div>
</main>

<template id="itemTemplate"><li><button type="button" class="item">
    <span class="item-art" aria-hidden="true"></span><span class="item-copy"><span></span><small></small></span>
    <span class="item-action" aria-hidden="true"></span>
</button></li></template>

<script>
'use strict';
const $ = id => document.getElementById(id);
const pageSize = 50;
const rootView = () => ({parent: '', search: '', start: 0, title: 'Libraries'});
const commandButtons = Array.from(document.querySelectorAll('[data-command]'));
const scrubber = $('scrubber');
const trackMenus = [
    {field: $('audioField'), select: $('audioTrack'), kind: 'audio', command: 'SetAudioStreamIndex'},
    {field: $('subtitleField'), select: $('subtitleTrack'), kind: 'subtitles', command: 'SetSubtitleStreamIndex'}
];
const libraryIcons = new Map([
    ['movies', ['🎬', 'Movies']], ['tvshows', ['📺', 'TV shows']], ['music', ['🎵', 'Music']],
    ['musicvideos', ['🎤', 'Music videos']], ['homevideos', ['📹', 'Home videos']],
    ['photos', ['📷', 'Photos']], ['books', ['📚', 'Books']],
    ['boxsets', ['📦', 'Collections']], ['playlists', ['🎧', 'Playlists']]
]);
let session, browseRequest, playback = {}, timer, noticeTimer, scrubbing = false;
let view = rootView(), stack = [];

function savedKey(value) {
    try {
        if (value === undefined) return sessionStorage.getItem('nx-pair') || '';
        if (value) sessionStorage.setItem('nx-pair', value);
        else sessionStorage.removeItem('nx-pair');
    } catch (_) { return ''; }
}

async function api(path, key, signal, data) {
    const request = new AbortController();
    const cancel = () => request.abort();
    if (signal?.aborted) cancel();
    signal?.addEventListener('abort', cancel, {once: true});
    let timedOut = false;
    const timeout = setTimeout(() => { timedOut = true; cancel(); }, 15000);
    try {
        const headers = {Authorization: 'Bearer ' + key};
        if (data) headers['Content-Type'] = 'application/json';
        const response = await fetch(path, {
            method: data ? 'POST' : 'GET', headers, body: data ? JSON.stringify(data) : undefined,
            signal: request.signal, cache: 'no-store'
        });
        if (response.status === 401) {
            const error = Error('This pairing code is incorrect or expired. Check the code on your Switch.');
            error.pairing = true;
            throw error;
        }
        if (response.status === 204) return {};
        const result = await response.json();
        if (!response.ok) throw Error(result.error || 'The Switch couldn’t complete the request.');
        return result;
    } catch (error) {
        if (timedOut) throw Error('The Switch is taking too long to respond. Try again.');
        if (error instanceof TypeError) throw Error('Can’t reach your Switch. Check the network and try again.');
        throw error;
    } finally {
        clearTimeout(timeout);
        signal?.removeEventListener('abort', cancel);
    }
}

function notice(text, error = false) {
    clearTimeout(noticeTimer);
    $('notice').textContent = text;
    $('notice').classList.toggle('error', error);
    if (text) noticeTimer = setTimeout(() => notice(''), error ? 8000 : 4500);
}

function setConnection(online) {
    session.online = online;
    const state = online ? 'online' : 'offline';
    if ($('connection').dataset.state !== state) {
        $('connection').dataset.state = state;
        $('connection').textContent = online ? 'Switch connected' : 'Switch offline';
    }
    $('offlineBanner').hidden = online;
    updateControls();
}

function pairError(message) {
    $('pairError').textContent = message;
    $('pairError').hidden = !message;
}

function disconnect(message = '') {
    session?.lifetime.abort();
    session = undefined;
    browseRequest?.abort();
    browseRequest = undefined;
    clearTimeout(timer);
    savedKey('');
    notice('');
    scrubbing = false;
    $('seekPanel').open = false;
    $('seek').value = '';
    $('pairCode').value = '';
    $('remote').hidden = true;
    $('pair').hidden = false;
    delete $('connection').dataset.state;
    $('connection').textContent = 'Not paired';
    pairError(message);
    $('pairCode').focus();
}

async function connect(key) {
    if ($('connectButton').disabled) return;
    if (!/^[a-f\d]{32}$/i.test(key)) {
        pairError('Enter the 32-character pairing code shown on your Switch.');
        $('pairCode').focus();
        return;
    }
    $('connectButton').disabled = true;
    $('connectButton').textContent = 'Connecting…';
    pairError('');
    try {
        const status = await api('/api/status', key);
        session = {key, lifetime: new AbortController(), online: true, failures: 0};
        savedKey(key);
        stack = [];
        view = rootView();
        $('search').value = '';
        $('pair').hidden = true;
        $('remote').hidden = false;
        renderPlayback(status);
        setConnection(true);
        browse({focus: true});
    } catch (error) {
        if (error.pairing) savedKey('');
        pairError(error.message);
        $('pairCode').focus();
    } finally {
        $('connectButton').disabled = false;
        $('connectButton').textContent = 'Connect to Switch';
    }
}

function time(value) {
    const seconds = Math.max(0, Math.floor(value || 0));
    const minutes = Math.floor(seconds / 60) % 60;
    const rest = String(seconds % 60).padStart(2, '0');
    return seconds >= 3600 ? Math.floor(seconds / 3600) + ':' + String(minutes).padStart(2, '0') + ':' + rest
                           : minutes + ':' + rest;
}

function displayPosition(position) {
    const label = time(position) + (playback.duration > 0 ? ' / ' + time(playback.duration) : '');
    $('position').textContent = label;
    scrubber.setAttribute('aria-valuetext', label);
}

function updateControls() {
    const available = Boolean(session?.online && !session.commandPending);
    const canControl = available && playback.active;
    for (const button of commandButtons) button.disabled = !canControl;
    for (const field of $('seekForm').elements) field.disabled = !canControl;
    scrubber.disabled = !canControl || !(playback.duration > 0);
    for (const {kind, select, field} of trackMenus)
        select.disabled = !canControl || field.hidden || Boolean(playback.tracks?.[kind]?.busy);
    for (const button of document.querySelectorAll('.items [data-playable]')) button.disabled = !available;
}

function renderTracks(tracks) {
    for (const menu of trackMenus) {
        const track = tracks?.[menu.kind];
        const options = track?.options || [];
        menu.field.hidden = !options.length;
        const listKey = JSON.stringify(options);
        if (menu.listKey !== listKey) {
            menu.listKey = listKey;
            const placeholder = new Option('Current track', '');
            placeholder.disabled = true;
            menu.select.replaceChildren(placeholder, ...options.map(item => new Option(item.label, String(item.index))));
        }
        const selected = options.some(item => item.index === track.selected) ? String(track.selected) : '';
        if (menu.select.value !== selected) menu.select.value = selected;
    }
    $('trackPanel').hidden = trackMenus.every(menu => menu.field.hidden);
    if ($('trackPanel').hidden) $('trackPanel').open = false;
}

function renderPlayback(status) {
    if (!status.active || playback.title !== status.title) scrubbing = false;
    playback = status;
    renderTracks(status.active ? status.tracks : null);
    $('playing').textContent = status.active ? status.title || 'Playing on Switch' : 'Nothing playing';
    $('playback').hidden = $('seekPanel').hidden = !status.active;
    if (!status.active) $('seekPanel').open = false;
    $('playState').textContent = status.paused ? 'Paused' : 'Playing';
    const label = status.paused ? 'Resume playback' : 'Pause playback';
    $('playPause').textContent = status.paused ? '▶' : 'Ⅱ';
    $('playPause').setAttribute('aria-label', label);
    $('playPause').title = label;
    $('timeline').hidden = !(status.duration > 0);
    if (!scrubbing) {
        scrubber.max = Math.min(359999, Math.floor(status.duration || 0));
        scrubber.value = Math.round(status.position || 0);
        displayPosition(status.position);
    }
}

function scheduleStatus(delay) {
    clearTimeout(timer);
    if (!session || document.hidden) return;
    timer = setTimeout(pollStatus, delay ?? (session.failures ? Math.min(15000, session.failures * 5000) : 3000));
}

async function pollStatus() {
    const current = session;
    if (!current || document.hidden || current.polling) return;
    if (browseRequest || current.commandPending) { scheduleStatus(1000); return; }
    current.polling = true;
    try {
        const status = await api('/api/status', current.key, current.lifetime.signal);
        if (current !== session) return;
        current.failures = 0;
        renderPlayback(status);
        setConnection(true);
    } catch (error) {
        if (current !== session) return;
        if (error.pairing) disconnect(error.message);
        else {
            current.failures++;
            setConnection(false);
        }
    } finally {
        current.polling = false;
        if (current === session) scheduleStatus();
    }
}

async function command(data, message) {
    const current = session;
    if (!current?.online || current.commandPending) return;
    current.commandPending = true;
    updateControls();
    try {
        await api('/api/command', current.key, current.lifetime.signal, data);
        if (current === session && message) notice(message);
    } catch (error) {
        if (current !== session) return;
        if (error.pairing) disconnect(error.message);
        else notice(error.message, true);
    } finally {
        current.commandPending = false;
        if (current === session) {
            updateControls();
            scheduleStatus(350);
        }
    }
}

function showEmpty(title, message, retry = false) {
    $('emptyTitle').textContent = title;
    $('emptyText').textContent = message;
    $('retryBrowse').hidden = !retry;
    $('empty').hidden = false;
}

function renderItem(item, resume = false) {
    const types = {
        CollectionFolder: 'Library', UserView: 'Library', MusicAlbum: 'Album',
        MusicArtist: 'Artist', BoxSet: 'Collection', MusicVideo: 'Music video'
    };
    const library = libraryIcons.get(item.collectionType);
    const type = library?.[1] || types[item.type] || item.type || 'Media';
    const title = item.type === 'Episode' && Number.isInteger(item.episodeNumber) && item.episodeNumber >= 0
        ? item.episodeNumber + '. ' + item.name : item.name;
    const card = $('itemTemplate').content.cloneNode(true);
    const button = card.querySelector('button');
    button.dataset.id = item.id;
    button.dataset.name = item.name;
    button.classList.toggle('folder', item.folder);
    card.querySelector('.item-art').textContent = library?.[0] || (item.folder ? '▦' : /Audio|Music/.test(item.type) ? '♫' : '▶');
    card.querySelector('.item-copy > span').textContent = title;
    const detail = library && item.name.toLowerCase() === type.toLowerCase() ? '' :
        item.folder || item.playable ? type : type + ' · Unavailable';
    const meta = card.querySelector('small');
    meta.textContent = detail;
    meta.hidden = !detail;
    card.querySelector('.item-action').textContent = item.folder ? '›' : '';
    if (item.folder || item.playable)
        button.setAttribute('aria-label', (resume ? 'Resume ' : item.folder ? 'Browse ' : 'Play ') + title + (detail ? ', ' + detail : ''));
    if (resume) button.dataset.resume = '';
    if (!item.folder && item.playable) button.dataset.playable = '';
    button.disabled = !item.folder && !item.playable;
    return card;
}

async function browse({focus = false, restore = ''} = {}) {
    const current = session;
    if (!current) return;
    browseRequest?.abort();
    const request = new AbortController();
    browseRequest = request;
    const {parent, search, start, title} = view;
    const home = !parent && !search && start === 0;
    const items = $('items');
    $('resumeShelf').hidden = true;
    $('resumeItems').replaceChildren();
    $('heading').textContent = title;
    $('back').hidden = !stack.length;
    $('libraryNav').hidden = !parent && !search && start === 0;
    $('refresh').disabled = true;
    $('empty').hidden = true;
    $('pagination').hidden = true;
    $('itemCount').textContent = 'Loading items…';
    items.setAttribute('aria-busy', 'true');
    items.replaceChildren();
    if (focus) $('heading').focus();
    try {
        const query = new URLSearchParams({parent, search, start: String(start)});
        const page = await api('/api/browse?' + query, current.key, request.signal);
        if (current !== session || request !== browseRequest) return;
        const cards = document.createDocumentFragment();
        for (const item of page.items) cards.append(renderItem(item));
        items.replaceChildren(cards);
        $('itemCount').textContent = page.total + (page.total === 1 ? ' item' : ' items');
        $('pagination').hidden = start === 0 && page.total <= pageSize;
        $('prev').disabled = start === 0;
        $('next').disabled = !page.items.length || start + page.items.length >= page.total;
        $('pageLabel').textContent = page.items.length ? (start + 1) + '–' + (start + page.items.length) + ' of ' + page.total : 'No items on this page';
        if (!page.items.length) showEmpty(search ? 'No matches' : 'No items', search ? 'Try a different search.' : 'Choose another library or go back.');
        updateControls();
        if (restore && document.activeElement === $('heading')) {
            const previous = Array.from(items.querySelectorAll('button')).find(button => button.dataset.id === restore);
            previous?.focus();
        }
        if (home) {
            const resume = await api('/api/browse?resume=1', current.key, request.signal).catch(() => null);
            if (current !== session || request !== browseRequest || !resume) return;
            const entries = resume.items.filter(item => item.playable && !item.folder);
            $('resumeItems').replaceChildren(...entries.map(item => renderItem(item, true)));
            $('resumeShelf').hidden = !entries.length;
            updateControls();
        }
    } catch (error) {
        if (current !== session || request !== browseRequest) return;
        if (error.pairing) disconnect(error.message);
        else {
            $('itemCount').textContent = 'Items unavailable';
            showEmpty('Couldn’t load items', error.message, true);
        }
    } finally {
        if (request === browseRequest) {
            browseRequest = undefined;
            items.setAttribute('aria-busy', 'false');
            $('refresh').disabled = false;
            scheduleStatus();
        }
    }
}

function navigate(target) {
    stack.push(view);
    view = target;
    $('search').value = view.search;
    browse({focus: true});
}

$('pairForm').addEventListener('submit', event => {
    event.preventDefault();
    connect($('pairCode').value.trim());
});
$('searchForm').addEventListener('submit', event => {
    event.preventDefault();
    const search = $('search').value.trim();
    if (!search) { $('home').click(); return; }
    navigate({...rootView(), search, title: 'Search results for “' + search + '”'});
});
$('home').onclick = () => {
    stack = [];
    view = rootView();
    $('search').value = '';
    browse({focus: true});
};
$('back').onclick = () => {
    if (!stack.length) return;
    const restore = view.parent;
    view = stack.pop();
    $('search').value = view.search;
    browse({focus: true, restore});
};
$('refresh').onclick = $('retryBrowse').onclick = () => browse();
$('prev').onclick = () => { view.start = Math.max(0, view.start - pageSize); browse({focus: true}); };
$('next').onclick = () => { view.start += pageSize; browse({focus: true}); };
function openItem(event) {
    const button = event.target.closest('button[data-id]');
    if (!button || button.disabled) return;
    const {id, name} = button.dataset;
    if (button.classList.contains('folder')) navigate({...rootView(), parent: id, title: name});
    else command({command: button.hasAttribute('data-resume') ? 'Resume' : 'Play', id}, 'Sent to Switch: ' + name);
}
$('items').addEventListener('click', openItem);
$('resumeItems').addEventListener('click', openItem);
for (const button of commandButtons) button.onclick = () => command({command: button.dataset.command});
for (const {kind, select, command: name} of trackMenus) {
    select.onchange = () => {
        const tracks = playback.tracks;
        const index = Number(select.value);
        if (select.value === '' || !tracks?.[kind]?.options.some(item => item.index === index)) return;
        command({command: name, id: tracks.itemId, index});
    };
}
scrubber.oninput = () => { scrubbing = true; displayPosition(Number(scrubber.value)); };
scrubber.onchange = () => { scrubbing = false; command({command: 'Seek', seconds: Number(scrubber.value)}); };
scrubber.onblur = () => { scrubbing = false; };
$('seekForm').addEventListener('submit', event => {
    event.preventDefault();
    command({command: 'Seek', seconds: Number($('seek').value)}, 'Position sent to Switch.');
});
$('disconnect').onclick = () => disconnect();
document.addEventListener('visibilitychange', () => {
    if (document.hidden) clearTimeout(timer);
    else scheduleStatus(0);
});
new ResizeObserver(entries => {
    $('remote').style.setProperty('--dock-space', Math.ceil(entries[0].target.getBoundingClientRect().height) + 'px');
}).observe($('player'));

const fragmentKey = new URLSearchParams(location.hash.slice(1)).get('pair');
if (location.hash) history.replaceState(null, '', location.pathname + location.search);
const initialKey = fragmentKey || savedKey();
if (initialKey) connect(initialKey);
</script>
</body>
</html>)HTML";
} // namespace jellyfin
