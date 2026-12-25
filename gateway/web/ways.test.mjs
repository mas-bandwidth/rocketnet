// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

import assert from 'node:assert/strict';
import test from 'node:test';
import {createWays, firstOpen} from './ways.mjs';
import {sockets} from './choice.mjs';

// The real choice and asking over made-up transports and a made-up clock. A way answers after `at` ms, is
// refused after `refuse`, or is never heard of again.
function world(t, link) {
    // The test browser has a socket API even on Node releases without one.
    if (typeof WebSocket !== 'function') {
        globalThis.WebSocket = class {};
        t.after(() => { delete globalThis.WebSocket; });
    }
    let time = 1000, timers = [];
    t.mock.method(globalThis, 'setTimeout', (f, ms) => { const x = {f, at:time+ms}; timers.push(x); return x; });
    t.mock.method(globalThis, 'clearTimeout', x => { timers = timers.filter(y => y !== x); });
    t.mock.method(Date, 'now', () => time);
    const settle = async () => { for (let i = 0; i < 30; ++i) await null; };
    // The thread is held: time passes and nothing runs.
    const hold = ms => { time += ms; };
    async function run(ms) {
        const end = time+ms;
        for (;;) {
            await settle();
            const next = timers.reduce((a, b) => !a || b.at < a.at ? b : a, null);
            if (!next || next.at > end) break;
            time = Math.max(time, next.at);
            timers = timers.filter(x => x !== next);
            next.f();
        }
        time = end;
        await settle();
    }
    const joins = [], closed = [], asks = [];
    const edge = kind => ({kind});
    const ask = way => async () => {
        asks.push(way);
        const {at, refuse, echo, rtt = 40} = link[way] ?? {refuse:0};
        await new Promise((resolve, reject) => {
            if (refuse !== undefined) setTimeout(() => reject(Error('refused')), refuse);
            else if (at !== undefined) setTimeout(resolve, at);
        });
        return {rtt, echo:new Promise(heard => { if (echo !== undefined) setTimeout(heard, echo); }), close:() => closed.push(way), open:async handle => {
            joins.push([way, handle, time-1000]);
            if (link[way].noJoin) throw Error('no');
            return edge(way);
        }};
    };
    const transports = {askWebTransport:ask('webtransport'), askWebSocket:ask('websocket'), askHTTP:ask('http'),
        async openEdge(config, onPacket, onClose, {mode, origin, socketLimit, readySockets}) {
            joins.push([mode, origin, time-1000, ...(mode === 'websocket' ? [socketLimit, readySockets] : [])]);
            if (link[mode]?.noJoin ?? !link[mode]) throw Error('no');
            if (link[mode].mute) await new Promise(() => {});
            return edge(mode);
        }};
    const ways = createWays({transports, origin:'https://page', webSocketOrigin:'https://gateway', config:async () => ({}), now:() => time});
    const open = async (after = 0, budget = 8000) => {
        await run(after);
        const result = {};
        ways.open({proofs:{wt:'pass'}, webSockets:64}, null, null, {signal:new AbortController().signal, deadlineMs:time+budget})
            .then(e => { result.edge = e; }, e => { result.failed = e; });
        return result;
    };
    return {ways, run, hold, open, joins, closed, asks, now:() => time};
}

test('WebSockets go to the name the gateway gives itself, asked once for both ways', async t => {
    const w = world(t, {websocket:{at:45}}), asked = [], joined = [];
    let questions = 0;
    const ways = createWays({origin:'https://page', webSocketOrigin:({name}) => new URL(name).origin, now:w.now,
        config:async () => { ++questions; return {name:'https://machine:8443/game'}; },
        transports:{askWebTransport:async () => { throw Error('refused'); }, askWebSocket:async origin => { asked.push(origin); return {rtt:40, close() {}}; },
            openEdge:async (config, onPacket, onClose, {mode, origin}) => { joined.push([mode, origin]); return {kind:mode}; }}});
    ways.ask();
    await w.run(0);
    ways.open({name:'https://other:8443/game', proofs:{}}, null, null, {signal:new AbortController().signal, deadlineMs:w.now()+8000});
    await w.run(4000);
    assert.deepEqual([questions, asked, joined], [1, ['https://machine:8443'], [['websocket', 'https://other:8443']]]);
});

test('a clean link joins on WebTransport the moment it answers, whatever the others do', async t => {
    const w = world(t, {webtransport:{at:120}, websocket:{at:45}});
    w.ways.ask();
    const joined = await w.open();
    await w.run(119);
    assert.deepEqual(w.joins, []);
    await w.run(1);
    assert.equal(joined.edge.kind, 'webtransport');
    assert.deepEqual([w.joins, w.closed], [[['webtransport', 'pass', 120]], ['websocket']]);
});

test('a held thread reads what came meanwhile before it settles for WebSocket', async t => {
    const w = world(t, {webtransport:{at:240}, websocket:{at:250}});
    w.ways.ask();
    await w.run(10);
    w.hold(6000);
    const joined = await w.open(40); // the admission takes a moment more
    await w.run(300);
    assert.equal(w.asks.length, 2); // nobody was asked twice
    assert.equal(joined.edge.kind, 'webtransport');
    assert.deepEqual(w.joins.map(join => join[0]), ['webtransport']);
});

// A rejoin: the thread is held before anything has left, so WebTransport opens only after it.
test('WebTransport has its whole window on a free thread, before and after a hold', async t => {
    for (const later of [300, 950, 2900]) {
        const w = world(t, {webtransport:{at:5000+later}, websocket:{at:20}});
        w.ways.ask();
        await w.run(0);
        w.hold(5000);
        const joined = await w.open(100);
        await w.run(3000);
        assert.equal(joined.edge?.kind, 'webtransport', `opened ${later} ms after the hold`);
        t.mock.restoreAll();
    }
});

test('a held thread waits one window for a WebTransport that is blocked, and no more', async t => {
    const w = world(t, {webtransport:{}, websocket:{at:20}});
    w.ways.ask();
    await w.run(0);
    w.hold(5000);
    const joined = await w.open(100);
    await w.run(2850);
    assert.deepEqual(w.joins, []);
    await w.run(60);
    assert.equal(joined.edge.kind, 'websocket');
});

test('an admission that comes after the answers waits for nothing', async t => {
    const w = world(t, {webtransport:{}, websocket:{at:130}});
    w.ways.ask();
    const joined = await w.open(3200);
    await w.run(0);
    assert.equal(joined.edge.kind, 'websocket');
    assert.deepEqual(w.joins, [['websocket', 'https://gateway', 3200, 58, 1]]);
});

test('blocked datagrams cost one window, a missing WebTransport nothing', async t => {
    let w = world(t, {webtransport:{}, websocket:{at:130}});
    w.ways.ask();
    await w.open();
    await w.run(3100);
    assert.deepEqual(w.joins.map(j => [j[0], j[2]]), [['websocket', 3000]]);
    t.mock.restoreAll();
    w = world(t, {websocket:{at:130}});
    w.ways.ask();
    await w.open();
    await w.run(2000);
    assert.deepEqual(w.joins.map(j => [j[0], j[2]]), [['websocket', 130]]);
});

test('a late WebSocket answer can still carry the join while admission has time', async t => {
    const w = world(t, {webtransport:{}, websocket:{at:3200}});
    w.ways.ask();
    const joined = await w.open();
    await w.run(3300);
    assert.equal(joined.edge.kind, 'websocket');
    assert.deepEqual(w.joins.map(j => [j[0], j[2]]), [['websocket', 3200]]);
});

// A Safari: WebTransport had opened, its echo had not come within a second, and he played over
// sockets, with hitches. No change may put him there again: opened is enough, whatever the echo and the thread do.
test('a page like his: WebTransport that opens is what he plays on', async t => {
    for (const at of [300, 500, 1000, 1200, 2000, 2500, 2900]) for (const echo of [undefined, 70, 3000]) for (const hold of [0, 200, 900]) {
        const w = world(t, {webtransport:{at, echo, rtt:at}, websocket:{at:90}});
        w.ways.ask();
        await w.run(0);
        if (hold) { await w.run(hold); w.hold(1000); }
        const joined = await w.open(120);
        await w.run(5000);
        assert.deepEqual([joined.edge?.kind, w.joins.map(join => join[0])], ['webtransport', ['webtransport']], `opens at ${at}, echo ${echo}, held at ${hold}`);
        const {wtOpen, wsEcho, joined:when, why} = w.ways.record();
        assert.ok(wtOpen >= at && when >= wtOpen && wsEcho >= 90 && why === 'opened');
        t.mock.restoreAll();
    }
});

test('sockets only when WebTransport failed or has not opened in three seconds, and the record says so', async t => {
    for (const [link, at, why] of [
        [{}, 3000, 'not open yet'],
        [{refuse:700}, 700, 'failed'],
        [{at:300, noJoin:true}, 300, 'failed'],
    ]) {
        const w = world(t, {webtransport:link, websocket:{at:130}});
        w.ways.ask();
        await w.open();
        await w.run(6000);
        assert.deepEqual([w.joins.at(-1)[0], w.joins.at(-1)[2], w.ways.record().why, w.ways.record().joined], ['websocket', at, why, at]);
        t.mock.restoreAll();
    }
});

test('a join that fails goes to the next best, and past the window to the first that answers', async t => {
    const w = world(t, {webtransport:{at:120, noJoin:true}, websocket:{at:3000}});
    w.ways.ask();
    const joined = await w.open();
    await w.run(3000);
    assert.equal(joined.edge.kind, 'websocket');
    assert.deepEqual(w.joins.map(j => [j[0], j[2]]), [['webtransport', 120], ['websocket', 3000]]);
});

test('a gateway that echoes nothing is still joined, each way in its order', async t => {
    let w = world(t, {websocket:{refuse:10}});
    w.ways.ask();
    const joined = await w.open();
    await w.run(100);
    assert.equal(joined.edge.kind, 'websocket');
    assert.deepEqual(w.joins, [['webtransport', 'https://page', 10], ['websocket', 'https://gateway', 10, 64, 1]]);
    t.mock.restoreAll();
    w = world(t, {});
    const none = await w.open();
    await w.run(100);
    assert.equal(none.failed?.message, 'no');
    assert.deepEqual(w.joins.map(j => j[0]), ['webtransport', 'websocket']);
});

test('ways opened in turn: one that hangs costs a second, and the late one is closed', async t => {
    const w = world(t, {}), closed = [], aborted = [];
    const way = (kind, at, refuse) => signal => new Promise((resolve, reject) => {
        signal.addEventListener('abort', () => aborted.push(kind));
        if (at !== undefined) setTimeout(() => refuse ? reject(Error(kind)) : resolve({kind, close:async () => { closed.push(kind); }}), at);
    });
    const go = async (starts, signal) => {
        const result = {}, from = w.now();
        firstOpen(starts, {signal, deadlineMs:w.now()+8000}).then(e => { result.kind = e.kind; result.at = w.now()-from; }, e => { result.failed = e.message; });
        await w.run(9000);
        return result;
    };
    assert.deepEqual(await go([way('wt'), way('ws', 200)]), {kind:'ws', at:1200});
    assert.deepEqual(aborted.splice(0), ['wt']);
    assert.deepEqual(await go([way('wt', 1500), way('ws', 900)]), {kind:'wt', at:1500});
    assert.deepEqual([aborted.splice(0), closed.splice(0)], [['ws'], ['ws']]);
    assert.deepEqual(await go([way('wt', 5, true), way('ws', 900)]), {kind:'ws', at:905});
    aborted.length = 0;
    assert.deepEqual(await go([way('wt'), way('ws')]), {failed:'Transport setup timed out'});
    assert.deepEqual(aborted.splice(0), ['wt', 'ws']);
    assert.deepEqual(await go([way('wt', 5, true), way('ws', 5, true)]), {failed:'ws'});
    const abort = new AbortController();
    setTimeout(() => abort.abort(Error('left')), 500);
    aborted.length = 0;
    assert.deepEqual(await go([way('wt'), way('ws', 10)], abort.signal), {failed:'left'});
    assert.deepEqual(aborted, ['wt']);
});

test('a gateway that echoes nothing behind blocked datagrams costs one second', async t => {
    const w = world(t, {webtransport:{mute:true}, websocket:{refuse:80}});
    w.ways.ask();
    await w.open(500);
    await w.run(2000);
    assert.deepEqual(w.joins, [['webtransport', 'https://page', 500], ['websocket', 'https://gateway', 1500, 64, 1]]);
});

test('a long queue asks again, and a way that brought no picture is the last choice once', async t => {
    const w = world(t, {webtransport:{at:120}, websocket:{at:130}});
    w.ways.ask();
    await w.open(60000);
    await w.run(200);
    assert.deepEqual([w.asks.length, w.joins[0][2]], [4, 60120]);
    for (const way of ['websocket', 'webtransport']) {
        if (way === 'websocket') w.ways.nothingCame('webtransport');
        w.ways.ask();
        await w.open();
        await w.run(2000);
        assert.equal(w.joins.at(-1)[0], way);
    }
});

// The admission may come so late that every way is asked again, or not at all.
test('a way that brought no picture is still the last choice when the ways are asked again before the join', async t => {
    for (const again of ['a long queue', 'an admission that failed']) {
        const w = world(t, {webtransport:{at:120}, websocket:{at:130}});
        w.ways.nothingCame('webtransport');
        w.ways.ask();
        if (again === 'an admission that failed') w.ways.ask();
        await w.open(again === 'a long queue' ? 60000 : 0);
        await w.run(2000);
        assert.deepEqual([w.joins.at(-1)[0], w.ways.record().why], ['websocket', 'no picture before'], again);
        await w.open();
        await w.run(2000);
        assert.equal(w.joins.at(-1)[0], 'webtransport', again);
        t.mock.restoreAll();
    }
});

test('sockets for the round trip', () => {
    assert.deepEqual([0, 10, 40, 100, 300].map(rtt => sockets(rtt, 64)), [8, 21, 58, 64, 64]);
    assert.equal(sockets(100, 12), 12);
});

test('both game transports fail even when an HTTP exchange would work', async t => {
    const w = world(t, {http:{at:45}});
    const joined = await w.open();
    await w.run(8000);
    assert.deepEqual(w.asks.sort(), ['websocket', 'webtransport']);
    assert.deepEqual(w.joins.map(([way]) => way), ['webtransport', 'websocket']);
    assert.equal(joined.failed?.message, 'no');
});

test('two pending probes leave time to join before the admission expires', async t => {
    const w = world(t, {webtransport:{mute:true}, websocket:{}, http:{}});
    const joined = await w.open();
    await w.run(7999);
    assert.deepEqual(w.joins, [['webtransport', 'https://page', 4000], ['websocket', 'https://gateway', 5000, 64, 1]]);
    assert.equal(joined.edge?.kind, 'websocket');
});

test('a short admission still gives WebSocket time when WebTransport never opens', async t => {
    const w = world(t, {webtransport:{mute:true}, websocket:{}});
    const joined = await w.open(0, 800);
    await w.run(799);
    assert.deepEqual(w.joins.map(([way, , at]) => [way, at]), [['webtransport', 0], ['websocket', 400]]);
    assert.equal(joined.edge?.kind, 'websocket');
});
