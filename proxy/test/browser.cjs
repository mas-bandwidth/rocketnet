// Run from the run directory with the native server and gateway built.
const { chromium } = require('playwright');
const { spawn } = require('node:child_process');
const { createInterface } = require('node:readline');
const { once } = require('node:events');
const assert = require('node:assert/strict');

async function check() {
    const children = [];
    async function launch(name, match) {
        const child = spawn(name, [], {stdio:['ignore', 'pipe', 'inherit']});
        const exit = once(child, 'exit');
        children.push({child,exit});
        const stdout = createInterface({input:child.stdout});
        return Promise.race([
            new Promise(resolve => stdout.on('line', line => { if (match.test(line)) resolve(line); })),
            exit.then(([code]) => { throw new Error(name + ' exited at startup: ' + code); })
        ]);
    }
    let browser;
    try {
        assert.match(await launch('./rn_echo', /echo ready/), /echo ready/);
        const origin = await launch('./gateway', /^http:/);
        assert.match(origin, /^http:\/\/localhost:\d+$/);
        browser = await chromium.launch();
        const admission = await browser.newPage();
        await admission.goto(origin);
        const refusals = await admission.evaluate(async () => {
            const cfg = await (await fetch('/config')).json();
            const pin = Uint8Array.from(cfg.sha256.match(/../g), b => parseInt(b, 16));
            const wt = new WebTransport(cfg.url, {serverCertificateHashes:[{algorithm:'sha-256',value:pin}]});
            wt.closed.catch(() => {});
            const rejected = await wt.ready.then(() => false, () => true);
            wt.close();
            const denied = await new Promise(resolve => {
                const ws = new WebSocket(location.origin.replace('http:', 'ws:') + '/ws?count=1&lane=0');
                ws.onopen = () => { ws.close(); resolve(false); };
                ws.onerror = () => resolve(true);
            });
            const http = await fetch('/exchange', {method:'POST'});
            return [rejected, denied, http.status];
        });
        assert.deepEqual(refusals, [true, true, 403]);
        console.log('Tokenless WebTransport, WebSocket and HTTP refused');
        await admission.close();
        for (const [mode, lanes, expected, disabled, stall, limit] of [
            ['auto',4,'webtransport'], ['websocket',1,'websocket'], ['websocket',64,'websocket'],
            ['websocket',4,'websocket',[],true],
            ['auto',64,'websocket',['WebTransport'],false,17],
            ['auto',64,'websocket',['WebTransport'],false,1], ['http',1,'http'], ['auto',4,'websocket',['WebTransport']], ['auto',4,'http',['WebTransport','WebSocket']]
        ]) {
            const page = await browser.newPage();
            const errors = [];
            const sockets = new Set();
            page.on('pageerror', e => errors.push(e.message));

            page.on('websocket', socket => sockets.add(new URL(socket.url()).searchParams.get('lane')));
            if (disabled) await page.addInitScript(names => { for (const name of names) delete window[name]; }, disabled);
            // Simulate a browser cap and make lane zero unavailable.
            // All admitted sockets are real Chromium connections.
            if (limit) await page.addInitScript(max => {
                window.openedLanes = [];
                window.sentLanes = [];
                window.WebSocket = class extends WebSocket {
                    constructor(url) {
                        const lane = Number(new URL(url).searchParams.get('lane'));
                        if (!(lane % 2) || lane > 2 * max - 1) throw new Error('socket limit');
                        super(url);
                        this.lane = lane;
                        this.addEventListener('open', () => window.openedLanes.push(lane));
                    }
                    send(data) {
                        window.sentLanes.push(this.lane);
                        super.send(data);
                    }
                };
            }, limit);
            // Hold lane zero for the entire exchange, including the first
            // connection request. No simulated network timing or UDP changes.
            if (stall) await page.addInitScript(() => {
                const send = WebSocket.prototype.send;
                window.held = 0;
                window.forwarded = 0;
                WebSocket.prototype.send = function (data) {
                    if (new URL(this.url).searchParams.get('lane') === '0') {
                        ++window.held;
                        return;
                    }
                    ++window.forwarded;
                    return send.call(this, data);
                };
            });
            await page.goto(origin);
            await page.selectOption('#mode', mode);
            await page.fill('#lanes', String(lanes));
            await page.click('#run');
            await page.waitForFunction(() => /^(Passed|Failed)/.test(document.querySelector('#result').textContent), null, {timeout:20000});
            const result = await page.locator('#result').textContent();
            console.log(mode, sockets.size, result);
            assert.ok(result.startsWith('Passed over ' + expected), result);
            assert.match(result, /dropped locally 0$/);
            assert.equal(sockets.size, expected === 'websocket' ? (limit || lanes) : 0);
            if (limit) {
                // A cap is an upper bound. The browser may open fewer sockets.
                const [opened, sent] = await page.evaluate(() => [window.openedLanes, window.sentLanes]);
                opened.sort((a,b) => a-b);
                assert.ok(opened.length > 0 && opened.length <= limit && !opened.includes(0));
                assert.ok(result.includes('(' + opened.length + '/64 lanes)'), result);
                assert.ok(sent.length > 0);
                assert.deepEqual(sent, sent.map((_, k) => opened[k % opened.length]));
            }
            if (stall) {
                const counts = await page.evaluate(() => [window.held, window.forwarded]);
                console.log('lane 0 withheld / other lanes forwarded', counts);
                assert.ok(counts[0] > 0 && counts[1] > 0);
                assert.equal(counts[0], Math.ceil((counts[0] + counts[1]) / lanes));
            }
            assert.deepEqual(errors, []);
            await page.close();
        }
    } finally {
        await browser?.close();
        for (const {child,exit} of children.reverse()) { child.kill(); await exit; }
    }
}
check().catch(e => { console.error(e); process.exitCode = 1; });
