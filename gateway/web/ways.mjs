// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

// The transmission screen's transport: ask every way for an echo while the admission is on its way, then join
// once, on the best. choice.mjs decides. Asking spends no admission and opens no game connection.
import {Choice, WAYS, sockets} from './choice.mjs';

// The gateway lets go of a session that has not joined after 15 s. Creating the client may hold this thread for five of
// them on a slow machine, and what was asked before is still good after that.
const ASKING = 14000;
const JOINING = 4000;   // for the gateway to take the join on a session that has opened
const STALE = 12000;    // a queue may be long: ask again
const BEAT = 50, HELD = 250; // a thread that misses its beat by this much was held: that time does not count
const FIRST_SOCKETS = 1; // to start on: the rest open behind the game, while the screen is still up

// `transports` is edge.mjs. `config` resolves to the gateway's settings. `webSocketOrigin` is an address, or what gives it from those settings.
export function createWays({transports, origin, webSocketOrigin = origin, config, now = () => performance.now(), observe = () => {}}) {
    let round, barren, record;
    const socketOrigin = settings => typeof webSocketOrigin === 'function' ? webSocketOrigin(settings) : webSocketOrigin;

    // Call it when the page starts to join. open() does if nobody has.
    function ask() {
        round?.end();
        const abort = new AbortController(), answers = {}, asked = round = {choice:new Choice(now(), barren), answers, end};
        asked.change = new Promise(resolve => { asked.changed = resolve; });
        asked.at = asked.beat = now();
        // Creating the client holds this thread, on a rejoin before WebTransport has even opened. What came meanwhile is
        // unread and what was to be sent has not left, so no window runs: each way has all of its own on a free thread.
        asked.look = () => {
            const held = now()-asked.beat;
            if (held > HELD) asked.choice.begun += held;
            asked.beat = now();
        };
        (function beat() { asked.look(); asked.timer = setTimeout(beat, BEAT); })();
        function end(kept) {
            clearTimeout(asked.timer);
            abort.abort();
            for (const way of WAYS) if (way !== kept) answers[way]?.close();
        }
        const setup = {signal:abort.signal, deadlineMs:Date.now()+ASKING};
        // For the page's record: when each way opened and when its echo came, ms after asking. 0 is never.
        const seen = asked.seen = record = {wtOpen:0, wtEcho:0, wsOpen:0, wsEcho:0, joined:0, why:''};
        const at = asked.when = () => Math.max(1, Math.round(now()-asked.at));
        let told;
        const settings = () => told ??= config(abort.signal); // one question for both ways
        const questions = {
            // That it opens is the answer. Its echo may say how far away the gateway is, and never that it will not do.
            webtransport:async () => {
                const answer = await transports.askWebTransport(await settings(), setup);
                seen.wtOpen = at();
                answer.echo?.then(() => { seen.wtEcho = at(); });
                return answer;
            },
            websocket:async () => transports.askWebSocket(typeof webSocketOrigin === 'function' ? socketOrigin(await settings()) : webSocketOrigin, {...setup, opened:() => { seen.wsOpen = at(); }}),
        };
        for (const way of WAYS) questions[way]().then(answer => {
            if (abort.signal.aborted) return answer.close();
            answers[way] = answer;
            if (way === 'websocket') seen.wsEcho = at();
            asked.choice.answered(way, answer.rtt);
            observe({way, rtt:answer.rtt, at:now()});
        }, () => {
            if (abort.signal.aborted) return;
            asked.choice.failed(way);
        }).then(() => {
            const {changed} = asked;
            asked.change = new Promise(resolve => { asked.changed = resolve; });
            changed();
        });
    }

    function join(way, answer, config, onPacket, onClose, options) {
        // All the time there is: a client being created may hold this thread for seconds, and the way did answer.
        const setup = {...options, origin:way === 'websocket' ? socketOrigin(config) : origin};
        // It has opened, so only a gateway that says nothing at all gives it up, and the next best way still has time.
        if (way === 'webtransport' && answer) return answer.open(config.proofs.wt, onPacket, onClose,
            {...setup, deadlineMs:Math.min(setup.deadlineMs, Date.now()+JOINING)});
        const socketLimit = sockets(answer?.rtt ?? 100, config.webSockets ?? 64);
        return transports.openEdge(config, onPacket, onClose,
            {...setup, mode:way, socketLimit, readySockets:Math.min(FIRST_SOCKETS, socketLimit)});
    }

    // edge.mjs's openEdge, on the way chosen.
    async function open(config, onPacket, onClose, options) {
        if (!round || now()-round.at > STALE) ask();
        const asked = round, {choice, answers} = asked, {signal, deadlineMs} = options;
        const probeDeadline = deadlineMs-JOINING; // reserve time to open a transport even if neither probe responds
        let kept, error;
        const took = (way, why) => { asked.seen.joined = asked.when(); asked.seen.why = why; };
        try {
            while (Date.now() < deadlineMs) {
                signal?.throwIfAborted();
                asked.look();
                const {change} = asked, way = choice.decide(now());
                // The probes can refuse or stay pending. In either case, leave time for a direct join.
                if (!way && (choice.lost || Date.now() >= probeDeadline)) {
                    const edge = await firstOpen(WAYS.map(way => signal => join(way, null, config, onPacket, onClose, {...options, signal})), options);
                    took(edge.kind, 'nobody answered');
                    observe({way:edge.kind, joined:true, at:now()});
                    return edge;
                }
                if (!way) {
                    await until(change, Math.min(probeDeadline-Date.now(), choice.next(now())-now()), signal);
                    continue;
                }
                try {
                    const edge = await join(way, answers[way], config, onPacket, onClose, options);
                    kept = way;
                    const {state} = choice.ways.webtransport;
                    took(way, way === 'webtransport' ? 'opened' : choice.barren === 'webtransport' ? 'no picture before' : state === 'failed' ? 'failed' : 'not open yet');
                    observe({way, joined:true, at:now()});
                    return edge;
                } catch (failure) {
                    signal?.throwIfAborted();
                    error = failure;
                    choice.failed(way);
                }
            }
            throw error ?? Error('Transport setup timed out');
        } catch (failure) {
            signal?.throwIfAborted();
            // A gateway refusal or timeout can clear on the next join. Only missing browser APIs are final.
            if (typeof WebTransport === 'function' || typeof WebSocket === 'function') throw failure;
            throw Object.assign(Error('This browser has no way to the game', {cause:failure}), {code:'TRANSPORT_UNAVAILABLE'});
        } finally {
            round = undefined;
            asked.end(kept);
            if (asked.seen.joined) barren = undefined; // used up by a join, not by asking: ways are asked again when a queue is long
        }
    }

    // `way` joined and brought no picture: the next choice takes it last.
    return {ask, open, record:() => record, nothingCame(way) { barren = way; }};
}

// Open the ways one after the other, the next when the one before has failed or has kept us waiting. The first to
// open is taken and the rest are let go. A WebTransport that never answers costs a second, not all of its time.
const PATIENCE = 1000;
export function firstOpen(starts, {signal, deadlineMs}) {
    return new Promise((resolve, reject) => {
        const tries = [];
        let running = 0, timer, deadline, winner, done = false, error = Error('Transport setup timed out');
        function finish(settle, value) {
            done = true;
            clearTimeout(timer);
            clearTimeout(deadline);
            signal?.removeEventListener('abort', stop);
            for (const abort of tries) if (abort !== winner) abort.abort(Error('Another way is open'));
            settle(value);
        }
        const stop = () => finish(reject, signal.reason);
        function begin() {
            clearTimeout(timer);
            if (tries.length === starts.length || Date.now() >= deadlineMs) return running ? undefined : finish(reject, error);
            const abort = new AbortController();
            if (tries.length < starts.length-1) {
                const wait = Math.min(PATIENCE, (deadlineMs-Date.now()) / 2);
                timer = setTimeout(begin, wait);
            }
            running++;
            starts[tries.push(abort)-1](abort.signal).then(edge => {
                running--;
                if (done) return Promise.resolve(edge.close()).catch(() => {});
                winner = abort;
                finish(resolve, edge);
            }, failure => {
                running--;
                error = failure;
                if (!done && !running) begin();
            });
        }
        if (signal?.aborted) return stop();
        signal?.addEventListener('abort', stop, {once:true});
        deadline = setTimeout(() => finish(reject, Error('Transport setup timed out')), Math.max(0, deadlineMs-Date.now()));
        begin();
    });
}

function until(change, ms, signal) {
    let timer, stop;
    return Promise.race([change, new Promise((resolve, reject) => {
        timer = setTimeout(resolve, Math.max(0, ms));
        stop = () => reject(signal.reason);
        signal?.addEventListener('abort', stop, {once:true});
    })]).finally(() => {
        clearTimeout(timer);
        signal?.removeEventListener('abort', stop);
    });
}
