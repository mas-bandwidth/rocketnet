// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

// Which way joins the game: WebTransport or WebSockets. While the page asks for its admission each is
// opened to the gateway and asked for one echo, all at once. That WebTransport opens is enough. Nothing is remembered from another visit and no
// browser is known by name: this link, now.
//
// The rules alone: no clock, no network. Times are milliseconds, handed in. ways.mjs does the asking.
// proofs/tla/Ways.tla is the contract. gateway/test/trace_ways.sh holds this file to it.
export const WAYS = ['webtransport', 'websocket'];

// A way costs its round trip and what a lost segment does to it, in milliseconds. WebTransport loses a packet: it
// is taken whenever it answers, however far away it is. WebSockets hold what is behind a lost segment on one of
// many, and packets come in bunches.
export const COST = {webtransport:0, websocket:5000};
const NOTHING_CAME = 10000;         // it joined the time before and brought no picture
// How long a better way may still answer before this one is settled for. WebTransport answers by opening. A Safari
// had it open, waited a second for an echo and was put on sockets, with hitches. On a lossy link a socket's first
// packet may be lost, even twice: it is sent again after one second and after three.
export const WINDOW = {webtransport:3000, websocket:3000};

export class Choice {
    constructor(now, barren) {
        this.begun = now;
        this.barren = barren;
        this.ways = Object.fromEntries(WAYS.map(way => {
            const least = COST[way]+(way === barren ? NOTHING_CAME : 0);
            return [way, {state:'asked', least, cost:least}];
        }));
        this.joined = null;
        this.lost = false;
    }
    over(way, now) { return now-this.begun >= WINDOW[way]; }
    // When the next window ends.
    next(now) {
        return Math.min(...WAYS.map(way => this.begun+WINDOW[way]).filter(at => at > now));
    }
    answered(way, rtt) {
        const w = this.ways[way];
        if (w.state === 'asked') Object.assign(w, {state:'answered', cost:w.least+Math.round(rtt)});
    }
    // It did not open, or the join on it did not. The admission has a pass for each way, so the next best may try.
    failed(way) {
        this.ways[way].state = 'failed';
        if (this.joined === way) this.joined = null;
    }
    // The admission is here. The way to join on: the best that answered, at once if only lesser ways are still
    // asked, and at the end of its window whatever is. If none has answered by then, the first that does.
    decide(now) {
        if (this.joined || this.lost) return null;
        const is = state => WAYS.filter(way => this.ways[way].state === state);
        const answered = is('answered'), asked = is('asked');
        const may = answered.filter(way => this.over(way, now) || asked.every(other => this.ways[other].least > this.ways[way].least));
        this.joined = may.reduce((a, b) => a && this.ways[a].cost <= this.ways[b].cost ? a : b, null);
        // Sockets refused and WebTransport did not answer. Blocked datagrams never say so.
        this.lost = !answered.length && asked.every(way => way === 'webtransport');
        return this.joined;
    }
}

// How many sockets this link needs: enough that a game's packets, some 1,250 a second, find one whose
// last packet has been acknowledged.
export const sockets = (rtt, most) => Math.min(most, 8+Math.ceil(rtt*1.25));
