// SPDX-License-Identifier: GPL-3.0-or-later
// Run with the Playwright Node package and its Chromium browser installed.
const assert = require('node:assert/strict');
const {readFileSync} = require('node:fs');
const {resolve} = require('node:path');
const {chromium} = require('playwright');

const source = readFileSync(resolve(__dirname, '../source/local_remote_page.hpp'), 'utf8');
const html = source.match(/R"HTML\(([\s\S]*?)\)HTML"/)[1];
const key = '1234567890abcdef1234567890abcdef';
const base = 'http://127.0.0.1:8080';
const library = {id: 'tv', name: 'TV library', type: 'CollectionFolder', collectionType: 'tvshows', folder: true};
const episode = {id: 'episode', name: 'A <new> episode', type: 'Episode', folder: false, playable: true};
const numberedEpisode = {...episode, episodeNumber: 3};

(async () => {
    const browser = await chromium.launch();
    try {
        const page = await browser.newPage({viewport: {width: 1280, height: 800}});
        await page.clock.install();
        const errors = [], commands = [];
        let status = {active: false}, expired = false, statusChecks = 0;
        page.on('pageerror', error => errors.push(error));
        await page.route(base + '/**', async route => {
            const request = route.request();
            const url = new URL(request.url());
            if (url.pathname === '/') return route.fulfill({contentType: 'text/html', body: html});
            if (expired || request.headers().authorization !== 'Bearer ' + key)
                return route.fulfill({status: 401, json: {}});
            if (url.pathname === '/api/status') {
                statusChecks++;
                return route.fulfill({json: status});
            }
            if (url.pathname === '/api/command') {
                const command = request.postDataJSON();
                commands.push(command);
                if (command.command === 'Play' || command.command === 'Resume')
                    status = {active: true, title: episode.name, paused: false, duration: 240,
                        position: command.command === 'Resume' ? 90 : 0,
                        tracks: {itemId: episode.id,
                            audio: {selected: 0, options: [{index: 0, label: 'English'}, {index: 1, label: 'Spanish'}]},
                            subtitles: {selected: -1, options: [{index: -1, label: 'Off'}, {index: 2, label: 'English CC'}]}}};
                else if (command.command === 'SetAudioStreamIndex') status.tracks.audio.selected = command.index;
                else if (command.command === 'SetSubtitleStreamIndex') status.tracks.subtitles.selected = command.index;
                else if (command.command === 'PlayPause') status.paused = !status.paused;
                else if (command.command === 'Seek') status.position = command.seconds;
                else if (command.command === 'Stop') status = {active: false};
                return route.fulfill({status: 202, json: {ok: true}});
            }
            const query = url.searchParams;
            if (query.get('resume')) return route.fulfill({json: {items: [numberedEpisode], total: 1}});
            if (query.get('search') === 'slow') {
                await new Promise(resolve => setTimeout(resolve, 400));
                return route.fulfill({json: {items: [{...episode, name: 'Stale result'}], total: 1}});
            }
            if (query.get('search')) {
                const start = Number(query.get('start'));
                return route.fulfill({json: {
                    items: Array.from({length: start ? 1 : 50}, (_, i) => ({...episode, name: 'Result ' + (start + i + 1)})),
                    total: 51
                }});
            }
            return route.fulfill({json: {items: [query.get('parent') ? numberedEpisode : library], total: 1}});
        });

        await page.goto(base + '/');
        await page.getByLabel('Pairing code').fill('invalid');
        await page.getByRole('button', {name: 'Connect to Switch'}).click();
        await page.getByRole('alert').getByText(/32-character/).waitFor();
        await page.goto(base + '/#pair=' + key);
        await page.reload();
        await page.getByRole('button', {name: /Resume 3\. A <new> episode/}).waitFor();
        const tvLibrary = page.getByRole('button', {name: 'Browse TV library, TV shows'});
        assert.equal(await tvLibrary.locator('.item-art').textContent(), '📺');
        await tvLibrary.click();
        assert.equal(new URL(page.url()).hash, '');
        assert.equal(await page.getByText('Continue Watching').isVisible(), false);
        const episodeButton = page.getByRole('button', {name: 'Play 3. A <new> episode, Episode'});
        assert.equal(await episodeButton.locator('.item-copy > span').textContent(), '3. A <new> episode');
        await episodeButton.click();
        await page.getByRole('button', {name: 'Pause playback'}).click();
        await page.getByRole('button', {name: 'Resume playback'}).waitFor();
        await page.getByRole('slider', {name: 'Playback position'}).press('End');
        await page.getByText('4:00 / 4:00').waitFor();
        await page.setViewportSize({width: 320, height: 650});
        await page.waitForFunction(() => {
            const dock = document.querySelector('#player').getBoundingClientRect();
            return dock.bottom >= innerHeight - 16 && dock.height < 320;
        });
        assert.equal(await page.evaluate(() => document.documentElement.scrollWidth), 320);
        await page.getByText('Audio & subtitles').click();
        await page.getByLabel('Audio track').selectOption('1');
        await page.getByLabel('Subtitles').selectOption('2');
        await page.getByLabel('Subtitles').selectOption('-1');
        await page.getByText('Audio & subtitles').click();
        await page.getByRole('button', {name: 'Stop playback'}).click();
        await page.getByText('Nothing playing').waitFor();
        assert.deepEqual(commands, [
            {command: 'Play', id: 'episode'}, {command: 'PlayPause'},
            {command: 'Seek', seconds: 240},
            {command: 'SetAudioStreamIndex', id: 'episode', index: 1},
            {command: 'SetSubtitleStreamIndex', id: 'episode', index: 2},
            {command: 'SetSubtitleStreamIndex', id: 'episode', index: -1},
            {command: 'Stop'}
        ]);

        await page.getByRole('button', {name: /Back/}).click();
        await page.waitForFunction(() => document.activeElement.dataset.id === 'tv');
        await page.getByRole('button', {name: /Resume 3\. A <new> episode/}).click();
        await page.getByText('1:30 / 4:00').waitFor();
        assert.deepEqual(commands.at(-1), {command: 'Resume', id: 'episode'});
        const search = page.getByRole('searchbox');
        await search.fill('slow');
        const slow = page.waitForRequest(request => new URL(request.url()).searchParams.get('search') === 'slow');
        await search.press('Enter');
        await slow;
        await search.fill('fast');
        await search.press('Enter');
        await page.getByRole('button', {name: 'Play Result 1, Episode'}).waitFor();
        await page.getByRole('button', {name: 'Next →'}).click();
        await page.getByRole('button', {name: /Result 51/}).waitFor();
        assert.equal(await page.getByText('Stale result').count(), 0);

        await page.evaluate(() => {
            Object.defineProperty(document, 'hidden', {configurable: true, value: true});
            document.dispatchEvent(new Event('visibilitychange'));
        });
        const checksBeforeHide = statusChecks;
        await page.clock.fastForward(10000);
        assert.equal(statusChecks, checksBeforeHide, 'Hidden tab pauses polling');
        const statusRequest = page.waitForResponse(base + '/api/status');
        await page.evaluate(() => {
            delete document.hidden;
            document.dispatchEvent(new Event('visibilitychange'));
        });
        await statusRequest;

        expired = true;
        await page.getByRole('button', {name: 'Refresh items'}).click();
        await page.getByRole('alert').getByText(/expired/).waitFor();
        assert.deepEqual(errors, []);
        console.log('Browser remote pairing, navigation, stale search, playback, and expiry checks passed.');
    } finally {
        await browser.close();
    }
})().catch(error => { console.error(error); process.exitCode = 1; });
