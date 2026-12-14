import createRocketNet from './rocketnet.mjs';
import {edgeProofs, openEdge} from './edge.mjs';

const result = document.querySelector('#result');
const button = document.querySelector('#run');
const wait = ms => new Promise(resolve => setTimeout(resolve, ms));

async function run(mode, lanes) {
    const config = await (await fetch('/config')).json();
    const rn = await createRocketNet();
    const base = rn._rn_buffer();
    let failure, edge, active = false;
    let sent = 0, received = 0, dropped = 0;
    function incoming(packet) {
        if (!active) return;
        if (!packet.byteLength || packet.byteLength > 1452) {
            failure = new Error('Invalid datagram size');
            return;
        }
        rn.HEAPU8.set(packet, base);
        const accepted = rn._rn_push(packet.byteLength);
        if (accepted === 1) ++received;
        else if (accepted === 0) ++dropped;
        else failure = new Error('RocketNet rejected an incoming datagram');
    }
    try {
        const response = await fetch('/dev/connect?lanes=' + lanes, {method:'POST', cache:'no-store'});
        if (!response.ok) throw new Error('No connect token available');
        const token = new Uint8Array(await response.arrayBuffer());
        try {
            config.proofs = await edgeProofs(token, lanes);
            rn.HEAPU8.set(token, base);
            active = rn._rn_begin_with_token(token.length) === 1;
            if (!active) throw new Error('RocketNet refused the connect token');
        } finally {
            token.fill(0);
        }
        edge = await openEdge(config, incoming, error => { failure = error; }, {mode, lanes});
        result.textContent = 'Connecting over ' + edge.kind;
        const start = performance.now();
        while (!failure) {
            const state = rn._rn_step(Math.floor(performance.now() - start));
            for (;;) {
                const n = rn._rn_pop();
                if (n === 0) break;
                if (n < 0 || n > 1452) throw new Error('Invalid outgoing datagram size');
                if (edge.send(rn.HEAPU8.subarray(base, base + n))) ++sent;
                else ++dropped;
            }
            if (state === 2) {
                active = false;
                await edge.close({graceful: true});
                if (failure) throw failure;
                const routes = edge.kind === 'websocket' ? ' (' + edge.lanes + '/' + lanes + ' lanes)' : '';
                return 'Passed over ' + edge.kind + routes + '\nReliable ordered + unreliable echoed' +
                    '\nPackets sent ' + sent + '  /  received ' + received + '  /  dropped locally ' + dropped;
            }
            if (state !== 1) throw new Error('RocketNet exchange failed over ' + edge.kind);
            await wait(8);
        }
        throw failure;
    } finally {
        active = false;
        try {
            edge?.close();
        } finally {
            rn._rn_end();
        }
    }
}

document.querySelector('#test').onsubmit = async event => {
    event.preventDefault();
    if (button.disabled) return;
    button.disabled = true;
    result.textContent = 'Opening transport…';
    try {
        result.textContent = await run(document.querySelector('#mode').value, Number(document.querySelector('#lanes').value));
    } catch (error) {
        result.textContent = 'Failed: ' + error.message;
    } finally {
        button.disabled = false;
    }
};
