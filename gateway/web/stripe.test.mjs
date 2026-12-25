// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

import assert from "node:assert/strict";
import test from "node:test";
import {Stripes} from "./stripe.mjs";

class FakeWebSocket extends EventTarget {
  readyState = 1;
  bufferedAmount = 0;
  sent = [];
  closeCalls = 0;

  send(packet) {
    this.sent.push(packet.slice());
    this.bufferedAmount += packet.byteLength;
  }

  close() {
    this.closeCalls++;
    this.readyState = 3;
  }
}

function makeSockets(count) {
  return Array.from({length: count}, () => new FakeWebSocket());
}

for (const count of [1, 2, 3, 4, 8, 16, 32, 64]) {
  test(`sends whole packets by index modulo ${count}`, () => {
    const sockets = makeSockets(count);
    const stripes = new Stripes(sockets);
    for (let index = 0; index < count * 3; index++) {
      const packet = Uint8Array.of(255, index, 128).subarray(1);
      assert.equal(stripes.send(packet), true);
    }
    for (const [lane, socket] of sockets.entries()) {
      assert.deepEqual(socket.sent, [
        Uint8Array.of(lane, 128),
        Uint8Array.of(lane + count, 128),
        Uint8Array.of(lane + count * 2, 128),
      ]);
    }
    assert.deepEqual(stripes.stats(), sockets.map(() => ({
      accepted: 3,
      dropped: 0,
      bufferedAmount: 6,
    })));
  });
}

test("a blocked lane consumes its slot and other lanes keep sending", () => {
  const sockets = makeSockets(3);
  const stripes = new Stripes(sockets, 3);
  sockets[0].bufferedAmount = 3;
  sockets[1].bufferedAmount = 2;
  assert.equal(stripes.send(Uint8Array.of(0)), false);
  assert.equal(stripes.send(Uint8Array.of(1)), true);
  assert.equal(stripes.send(Uint8Array.of(2)), true);
  sockets[0].bufferedAmount = 0;
  assert.equal(stripes.send(Uint8Array.of(3)), true);
  assert.equal(stripes.send(Uint8Array.of(4)), false);
  assert.equal(stripes.send(Uint8Array.of(5)), true);
  assert.deepEqual(sockets.map(socket => socket.sent), [
    [Uint8Array.of(3)],
    [Uint8Array.of(1)],
    [Uint8Array.of(2), Uint8Array.of(5)],
  ]);
  assert.deepEqual(stripes.stats(), [
    {accepted: 1, dropped: 1, bufferedAmount: 1},
    {accepted: 1, dropped: 1, bufferedAmount: 3},
    {accepted: 2, dropped: 0, bufferedAmount: 2},
  ]);
});

test("socket message handlers receive independently", () => {
  const sockets = makeSockets(2);
  const stripes = new Stripes(sockets);
  const received = [];
  for (const socket of sockets) {
    socket.addEventListener("message", event => received.push(event.data));
  }
  const first = Uint8Array.of(0);
  const second = Uint8Array.of(1);
  assert.equal(stripes.send(first), true);
  assert.equal(stripes.send(second), true);
  sockets[1].dispatchEvent(new MessageEvent("message", {data: sockets[1].sent[0]}));
  assert.deepEqual(received, [second]);
  sockets[0].dispatchEvent(new MessageEvent("message", {data: sockets[0].sent[0]}));
  assert.deepEqual(received, [second, first]);
});

test("unavailable and throwing sockets drop only their own packets", () => {
  const sockets = makeSockets(3);
  const stripes = new Stripes(sockets);
  sockets[0].readyState = 0;
  sockets[1].send = () => { throw new Error("send failed"); };
  assert.equal(stripes.send(Uint8Array.of(0)), false);
  assert.equal(stripes.send(Uint8Array.of(1)), false);
  assert.equal(stripes.send(Uint8Array.of(2)), true);
  assert.deepEqual(stripes.stats().map(lane => lane.dropped), [1, 1, 0]);
});

test("close stops sending and closes each original lane once", () => {
  const sockets = makeSockets(2);
  const stripes = new Stripes(sockets);
  const original = sockets.shift();
  assert.equal(stripes.send(Uint8Array.of(0)), true);
  assert.equal(original.sent.length, 1);
  stripes.close();
  stripes.close();
  assert.equal(stripes.send(Uint8Array.of(1)), false);
  assert.deepEqual([original, ...sockets].map(socket => socket.closeCalls), [1, 1]);
});

test("rejects out-of-range counts, duplicate sockets and invalid limits", () => {
  const [socket] = makeSockets(1);
  assert.throws(() => new Stripes([]), RangeError);
  assert.throws(() => new Stripes(makeSockets(65)), RangeError);
  assert.throws(() => new Stripes([socket, socket]), TypeError);
  assert.throws(() => new Stripes([socket], -1), RangeError);
});
