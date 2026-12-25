// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

// Drives gateway/web/choice.mjs through a seeded world and writes what it did, for proofs/tla/WaysTrace.tla.
//   node ways-walk.mjs <out.ndjson>
import {writeFileSync} from 'node:fs';
import {Choice, WAYS} from './choice.mjs';

const lines = [];
let state = 20261223;
const roll = n => { state = Math.imul(state^state>>>15, 0x2c1b3c6d)+0x9e3779b9|0; let x = state; x ^= x>>>13; x = Math.imul(x, 0x297a2d39); return ((x^x>>>16)>>>0)%n; };

for (let life = 0; life < 450; ++life) {
    let now = 1000;
    const choices = [undefined, undefined, ...WAYS];
    const barren = choices[roll(choices.length)], choice = new Choice(now, barren);
    const write = (op, way = '') => lines.push(JSON.stringify({op, way, barren:barren ?? 'none', over:Number(choice.over('websocket', now)),
        cost:way ? choice.ways[way].cost : 0, st:WAYS.map(w => choice.ways[w].state), joined:choice.joined ?? 'none', lost:choice.lost}));
    write('start');
    // each way answers, is refused, or is never heard of; the admission comes when it comes
    const fate = Object.fromEntries(WAYS.map(w => [w, {at:now+20+roll(4500), how:['answers','answers','answers','refused','mute'][roll(5)]}]));
    const admitted = now+roll(1200);
    while (now < 8000 && !choice.lost) {
        now += 10;
        // The page looks after an answer, a refusal, its admission or the end of the window.
        let look = now-10 < admitted || choice.over('websocket', now) !== choice.over('websocket', now-10);
        for (const way of WAYS) if (fate[way].at <= now && fate[way].at > now-10 && fate[way].how !== 'mute') {
            look = true;
            if (fate[way].how === 'refused') { choice.failed(way); write('failed', way); }
            else { choice.answered(way, [20, 40, 90, 300, 700][roll(5)]); write('answered', way); }
        }
        if (now < admitted) continue;
        if (choice.joined) {
            if (roll(8)) break;
            const way = choice.joined;
            choice.failed(way);
            write('failed', way);
            look = true;
        }
        if (!look) continue;
        choice.decide(now);
        write('look');
    }
}
writeFileSync(process.argv[2], lines.join('\n')+'\n');
