// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

import assert from "node:assert/strict";
import test from "node:test";
import { setTimeout as delay } from "node:timers/promises";
import { askWebSocket, askWebTransport, farewell, openEdge } from "./edge.mjs";

const pin = "0123456789abcdef".repeat(4);
const proofs = {wt:"1".repeat(32), multi:"2".repeat(32), single:"3".repeat(32), http:"4".repeat(32)};
const config = { proofs, url: "https://transport.example.test:4433/wt", sha256: pin };

function replaceGlobal(t, name, value) {
  const original = Object.getOwnPropertyDescriptor(globalThis, name);
  Object.defineProperty(globalThis, name, { value, configurable: true, writable: true });
  t.after(() => {
    if (original) Object.defineProperty(globalThis, name, original);
    else delete globalThis[name];
  });
}

function deferred() {
  let resolve;
  const promise = new Promise(done => { resolve = done; });
  return { promise, resolve };
}

function fakeSockets(t, connect) {
  const sockets = [];
  class FakeWebSocket extends EventTarget {
    readyState = 0;
    bufferedAmount = 0;
    sent = [];

    constructor(url) {
      super();
      this.url = new URL(url);
      sockets.push(this);
      connect?.(this);
    }

    open() {
      this.readyState = 1;
      this.dispatchEvent(new Event("open"));
    }

    send(packet) {
      this.sent.push(packet.slice());
    }

    receive(...bytes) {
      this.dispatchEvent(new MessageEvent("message", { data: Uint8Array.of(...bytes).buffer }));
    }

    close() {
      if (this.readyState === 3) return;
      this.readyState = 3;
      this.dispatchEvent(new Event("close"));
    }
  }
  replaceGlobal(t, "WebSocket", FakeWebSocket);
  return sockets;
}

test("WebTransport uses the exact pin and hands 1024-byte packets to streams", async t => {
  const wrote = deferred();
  const got = deferred();
  let stream;
  let instance;
  class FakeWebTransport {
    ready = Promise.resolve();
    #close = deferred();
    closed = this.#close.promise;
    datagrams = {
      incomingHighWaterMark: 1,
      maxDatagramSize: 0,
      createWritable: () => new WritableStream({ write: wrote.resolve }),
      readable: new ReadableStream({ start(controller) { stream = controller; } }),
    };
    constructor(url, options) {
      this.url = url;
      this.options = options;
      instance = this;
      setTimeout(() => { this.datagrams.maxDatagramSize = 1024; }, 5);
    }
    close() { this.#close.resolve(); }
  }
  replaceGlobal(t, "WebTransport", FakeWebTransport);
  const edge = await openEdge(config, got.resolve, assert.fail);
  t.after(() => edge.close());
  assert.equal(edge.kind, "webtransport");
  assert.equal(instance.datagrams.incomingHighWaterMark, 512);
  assert.equal(instance.url, config.url + "?group=" + proofs.wt);
  assert.deepEqual(instance.options, {
    requireUnreliable: true,
    serverCertificateHashes: [{ algorithm: "sha-256", value: new Uint8Array(Buffer.from(pin, "hex")) }],
  });

  const packet = new Uint8Array(1024).fill(171);
  assert.equal(edge.send(new Uint8Array()), false);
  assert.equal(edge.send(new Uint8Array(1025)), false);
  assert.equal(edge.send(packet), true);
  packet.fill(0);
  assert.deepEqual(await wrote.promise, new Uint8Array(1024).fill(171));
  stream.enqueue(packet);
  assert.equal(await got.promise, packet);
  edge.close();
  assert.equal(edge.send(packet), false);
});

test("auto falls back when the ready WebTransport receive stream has already ended", async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test"));
  let closed = false;
  class FakeWebTransport {
    ready = Promise.resolve();
    #close = deferred();
    closed = this.#close.promise;
    datagrams = {
      maxDatagramSize: 1252,
      writable: new WritableStream(),
      readable: new ReadableStream({ start(controller) { controller.close(); } }),
    };
    close() {
      closed = true;
      this.#close.resolve();
    }
  }
  replaceGlobal(t, "WebTransport", FakeWebTransport);
  const sockets = fakeSockets(t, socket => queueMicrotask(() => socket.open()));
  const edge = await openEdge(config, assert.fail, assert.fail, { lanes: 1 });
  t.after(() => edge.close());
  assert.equal(closed, true);
  assert.equal(edge.kind, "websocket");
  assert.equal(edge.send(Uint8Array.of(42)), true);
  assert.deepEqual(sockets[0].sent, [Uint8Array.of(42)]);
});

test("WebSocket awaits every lane and delivers each incoming packet immediately", async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test/game"));
  const sockets = fakeSockets(t);
  const received = [];
  const losses = [];
  let ready = false;
  const opening = openEdge(config, packet => received.push(packet), error => losses.push(error), {
    mode: "websocket", lanes: 4,
  }).then(edge => { ready = true; return edge; });
  assert.equal(sockets.length, 4);
  const groups = new Set();
  for (const [lane, socket] of sockets.entries()) {
    assert.equal(socket.url.origin, "wss://fixture.example.test");
    assert.equal(socket.url.pathname, "/ws");
    assert.equal(socket.url.searchParams.get("lane"), String(lane));
    assert.equal(socket.url.searchParams.get("count"), "4");
    assert.equal(socket.binaryType, "arraybuffer");
    groups.add(socket.url.searchParams.get("group"));
    if (lane < 3) socket.open();
  }
  assert.equal(groups.size, 1);
  assert.match([...groups][0], /^[0-9a-f]{32}$/);
  await delay(0);
  assert.equal(ready, false);
  sockets[3].open();
  const edge = await opening;
  assert.equal(edge.kind, "websocket");
  assert.equal(edge.send(Uint8Array.of(1)), true);
  assert.equal(edge.send(Uint8Array.of(2)), true);
  assert.deepEqual(sockets[0].sent, [Uint8Array.of(1)]);
  assert.deepEqual(sockets[1].sent, [Uint8Array.of(2)]);
  sockets[1].receive(2);
  assert.deepEqual(received, [Uint8Array.of(2)]);
  sockets[0].receive(1);
  assert.deepEqual(received, [Uint8Array.of(2), Uint8Array.of(1)]);
  sockets[1].close();
  assert.equal(edge.lanes, 3);
  assert.equal(losses.length, 0);
  for (const socket of sockets) socket.close();
  assert.equal(losses.length, 1);
  assert.ok(sockets.every(socket => socket.readyState === 3));
  assert.equal(edge.send(Uint8Array.of(3)), false);
  edge.close();
  assert.equal(losses.length, 1);
});

test("auto retries a failed multi-lane setup with a fresh single WebSocket", async t => {
  replaceGlobal(t, "location", new URL("http://127.0.0.1:8080"));
  replaceGlobal(t, "WebTransport", undefined);
  const sockets = fakeSockets(t, socket => queueMicrotask(() => {
    if (socket.url.searchParams.get("count") === "1") socket.open();
    else socket.close();
  }));
  const edge = await openEdge(config, assert.fail, assert.fail, { lanes: 2 });
  t.after(() => edge.close());
  assert.equal(edge.kind, "websocket");
  assert.equal(sockets.length, 3);
  assert.ok(sockets.slice(0, 2).every(socket => socket.readyState === 3));
  assert.notEqual(sockets[0].url.searchParams.get("group"), sockets[2].url.searchParams.get("group"));
  assert.equal(sockets[2].url.protocol, "ws:");
  assert.equal(sockets[2].url.searchParams.get("lane"), "0");
});

test("auto releases timed-out transports, reports the last setup error and permits a fresh retry", { timeout: 2000 }, async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test"));
  // Expire idle handshakes on the next turn. Successful replies still win in a microtask.
  const schedule = setTimeout;
  replaceGlobal(t, "setTimeout", (callback, ms, ...args) => schedule(callback, 0, ...args));
  const events = [];
  replaceGlobal(t, "WebTransport", class {
    ready = deferred().promise;
    closed = deferred().promise;
    constructor(url) {
      events.push(new URL(url).searchParams.get("group"));
    }
    close() { events.push("closed WT"); }
  });
  const retry = { ...proofs, wt: "5".repeat(32), multi: "6".repeat(32) };
  const sockets = fakeSockets(t, socket => {
    const group = socket.url.searchParams.get("group");
    events.push(group);
    socket.addEventListener("close", () => events.push("closed WS"));
    if (group === retry.multi) queueMicrotask(() => socket.open());
  });

  const open = proofs => openEdge({ ...config, proofs }, assert.fail, assert.fail, { lanes: 2 });
  await assert.rejects(open(proofs), /No WebSocket lane connected/);
  assert.deepEqual(events, [
    proofs.wt, "closed WT",
    proofs.multi, proofs.multi, "closed WS", "closed WS",
    proofs.single, "closed WS",
  ]);

  events.length = 0;
  const edge = await open(retry);
  t.after(() => edge.close());
  assert.deepEqual(events, [retry.wt, "closed WT", retry.multi, retry.multi]);
  assert.equal(edge.lanes, 2);
  assert.equal(edge.send(Uint8Array.of(42)), true);
  assert.deepEqual(sockets[3].sent, [Uint8Array.of(42)]);
});

test("forced setup rejects a bad pin and rejects insecure non-loopback fallback", async t => {
  replaceGlobal(t, "location", new URL("http://127.fixture.example.test"));
  await assert.rejects(openEdge({ ...config, sha256: "01" }, assert.fail, assert.fail, {
    mode: "webtransport",
  }), /SHA-256/);
  await assert.rejects(openEdge(config, assert.fail, assert.fail, { mode: "websocket" }), /requires HTTPS/);
});

test("WebTransport accepts a disconnect burst and bounds pending writes", async t => {
  const resume = deferred();
  const writes = [];
  class Transport {
    ready = Promise.resolve();
    closed = new Promise(() => {});
    datagrams = {
      maxDatagramSize: 1252,
      writable: new WritableStream({ async write(packet) {
        await resume.promise;
        writes.push(packet[0]);
      }}),
      readable: new ReadableStream(),
    };
    close() {}
  }
  replaceGlobal(t, "WebTransport", Transport);
  const edge = await openEdge(config, assert.fail, assert.fail, {mode:"webtransport"});
  t.after(() => edge.close());
  for (let i = 0; i < 32; ++i) assert.equal(edge.send(Uint8Array.of(i)), true);
  assert.equal(edge.send(Uint8Array.of(32)), false);
  const closing = edge.close({ graceful: true });
  assert.equal(edge.close({ graceful: true }), closing);
  resume.resolve();
  await closing;
  assert.deepEqual(writes, Array.from({length:32}, (_, i) => i));
});

test("64 requested lanes compact to the open subset and shrink on loss", async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test"));
  const sockets = fakeSockets(t, socket => {
    const lane = Number(socket.url.searchParams.get("lane"));
    if (lane % 2 === 0) throw new Error("simulated browser limit");
    queueMicrotask(() => lane <= 33 ? socket.open() : socket.close());
  });
  const edge = await openEdge(config, assert.fail, assert.fail, {mode:"websocket"});
  t.after(() => edge.close());
  assert.equal(sockets.length, 64);
  assert.equal(edge.lanes, 17);
  for (let i = 0; i < 34; i++) assert.equal(edge.send(Uint8Array.of(i)), true);
  for (let i = 0; i < 17; i++) {
    assert.deepEqual(sockets[2*i+1].sent, [Uint8Array.of(i),Uint8Array.of(i+17)]);
  }
  sockets[1].bufferedAmount = 65536;
  assert.equal(edge.send(Uint8Array.of(34)), false);
  sockets[1].close();
  assert.equal(edge.lanes, 16);
  assert.equal(edge.send(Uint8Array.of(35)), true);
  assert.deepEqual(sockets[9].sent.at(-1), Uint8Array.of(35));
});

for (const [requested, live] of [[4, [1, 3]], [9, [0, 4, 8]]]) {
  test(`a full send buffer affects only its lane with ${live.length} of ${requested} lanes open`, async t => {
    replaceGlobal(t, "location", new URL("https://fixture.example.test"));
    replaceGlobal(t, "WebTransport", undefined);
    replaceGlobal(t, "fetch", assert.fail);
    const sockets = fakeSockets(t, socket => queueMicrotask(() => {
      const lane = Number(socket.url.searchParams.get("lane"));
      if (live.includes(lane)) socket.open();
      else socket.close();
    }));
    const received = [];
    const edge = await openEdge(config, packet => received.push(packet[0]), assert.fail, {
      lanes: requested,
    });
    t.after(() => edge.close());
    assert.equal(edge.kind, "websocket");
    assert.equal(edge.lanes, live.length);
    assert.equal(sockets.length, requested);

    const [slow, ...fast] = live.map(lane => sockets[lane]);
    const width = live.length;
    for (let i = 0; i < width; i++) assert.equal(edge.send(Uint8Array.of(i)), true);
    slow.bufferedAmount = 65536;
    for (let i = width; i < 2 * width; i++) {
      assert.equal(edge.send(Uint8Array.of(i)), i !== width);
    }
    assert.deepEqual(slow.sent, [Uint8Array.of(0)]);
    for (const [i, socket] of fast.entries()) {
      assert.deepEqual(socket.sent, [Uint8Array.of(i + 1), Uint8Array.of(i + 1 + width)]);
      socket.receive(i + 1);
      socket.receive(i + 1 + width);
    }
    const fastReplies = fast.flatMap((_, i) => [i + 1, i + 1 + width]);
    assert.deepEqual(received, fastReplies);
    slow.receive(0);
    assert.deepEqual(received, [...fastReplies, 0]);

    slow.bufferedAmount = 0;
    assert.equal(edge.send(Uint8Array.of(2 * width)), true);
    assert.deepEqual(slow.sent, [Uint8Array.of(0), Uint8Array.of(2 * width)]);
  });
}

test("pending lanes cannot prevent use of a single successful lane", async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test"));
  const sockets = fakeSockets(t);
  const opening = openEdge(config, assert.fail, assert.fail, {mode:"websocket", lanes:3});
  sockets[2].open();
  const edge = await opening;
  t.after(() => edge.close());
  assert.equal(edge.lanes, 1);
  assert.equal(edge.send(Uint8Array.of(1)), true);
  assert.deepEqual(sockets[2].sent,[Uint8Array.of(1)]);
  assert.equal(sockets[0].readyState,3);
  assert.equal(sockets[1].readyState,3);
});

test("WebTransport graceful close reports a rejected final write exactly once", async t => {
  const failure = new Error("last datagram write failed");
  const resume = deferred();
  const errors = [];
  let closes = 0;
  class Transport {
    ready = Promise.resolve();
    closed = new Promise(() => {});
    datagrams = {
      maxDatagramSize: 1252,
      readable: new ReadableStream(),
      writable: new WritableStream({ async write() {
        await resume.promise;
        throw failure;
      }}),
    };
    close() { ++closes; }
  }
  replaceGlobal(t, "WebTransport", Transport);
  const edge = await openEdge(config, assert.fail, error => errors.push(error), {mode:"webtransport"});
  assert.equal(edge.send(Uint8Array.of(1)), true);
  const closing = edge.close({graceful: true});
  assert.equal(edge.send(Uint8Array.of(2)), false);
  resume.resolve();
  await assert.rejects(closing, error => error === failure);
  assert.equal(edge.close({graceful: true}), closing);
  edge.close();
  assert.equal(closes, 1);
  assert.deepEqual(errors, [failure]);
});

test("auto fallback stripes packets across alternating successful WebSocket constructors", async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test/game"));
  replaceGlobal(t, "WebTransport", undefined);
  replaceGlobal(t, "fetch", assert.fail);
  const sockets = fakeSockets(t, socket => {
    const lane = Number(socket.url.searchParams.get("lane"));
    if (lane % 2 === 0) throw new Error("simulated browser lane limit");
    queueMicrotask(() => socket.open());
  });
  const received = [];
  const edge = await openEdge(config, packet => received.push(packet), assert.fail, { lanes: 6 });
  t.after(() => edge.close());

  assert.equal(edge.kind, "websocket");
  assert.deepEqual(sockets.map(socket => socket.url.searchParams.get("lane")), ["0", "1", "2", "3", "4", "5"]);
  assert.equal(edge.lanes, 3);
  for (let value = 1; value <= 6; value++) {
    assert.equal(edge.send(Uint8Array.of(value)), true);
  }
  assert.deepEqual(sockets.map(socket => socket.sent), [
    [], [Uint8Array.of(1), Uint8Array.of(4)],
    [], [Uint8Array.of(2), Uint8Array.of(5)],
    [], [Uint8Array.of(3), Uint8Array.of(6)],
  ]);

  sockets[5].receive(30);
  sockets[1].receive(10);
  sockets[3].receive(20);
  assert.deepEqual(received, [Uint8Array.of(30), Uint8Array.of(10), Uint8Array.of(20)]);
});

test("WebSocket sends through lane eight while the earlier batch fails to connect", { timeout: 2000 }, async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test"));
  const sockets = fakeSockets(t, socket => {
    if (socket.url.searchParams.get("lane") !== "8") return;
    queueMicrotask(() => {
      socket.open();
      for (const pending of sockets.slice(0, 8)) pending.close();
    });
  });
  const opening = openEdge(config, assert.fail, assert.fail, { mode: "websocket", lanes: 9 });
  const firstBatchStates = sockets.map(socket => socket.readyState);
  const edge = await opening;
  t.after(() => edge.close());

  assert.deepEqual(firstBatchStates, Array(8).fill(0));
  assert.deepEqual(sockets.map(socket => Number(socket.url.searchParams.get("lane"))),
    [0, 1, 2, 3, 4, 5, 6, 7, 8]);
  assert.equal(edge.kind, "websocket");
  assert.equal(edge.lanes, 1);
  assert.ok(sockets.slice(0, 8).every(socket => socket.readyState === 3));

  const packets = [Uint8Array.of(21), Uint8Array.of(22), Uint8Array.of(23)];
  for (const packet of packets) assert.equal(edge.send(packet), true);
  assert.deepEqual(sockets.map(socket => socket.sent), [[], [], [], [], [], [], [], [], packets]);
});

test("WebSocket sends rotate by lane ID when lanes open in reverse order", async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test"));
  const sockets = fakeSockets(t);
  const opening = openEdge(config, assert.fail, assert.fail, { mode: "websocket", lanes: 4 });
  const byLane = new Map(sockets.map(socket => [Number(socket.url.searchParams.get("lane")), socket]));
  for (const lane of [3, 2, 1, 0]) byLane.get(lane).open();

  const edge = await opening;
  t.after(() => edge.close());
  assert.equal(edge.lanes, 4);
  for (let packet = 0; packet < 8; packet++) {
    assert.equal(edge.send(Uint8Array.of(packet)), true);
  }
  for (let lane = 0; lane < 4; lane++) {
    assert.deepEqual(byLane.get(lane).sent, [Uint8Array.of(lane), Uint8Array.of(lane + 4)]);
  }
});

test("a lane that closes during WebSocket setup is excluded from the connected lanes", async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test"));
  const sockets = fakeSockets(t);
  const opening = openEdge(config, assert.fail, assert.fail, { mode: "websocket", lanes: 2 });
  assert.equal(sockets.length, 2);
  const [early, final] = sockets;
  early.open();
  early.close();
  final.open();

  const edge = await opening;
  t.after(() => edge.close());
  assert.equal(edge.lanes, 1);
  assert.equal(edge.send(Uint8Array.of(1)), true);
  assert.equal(edge.send(Uint8Array.of(2)), true);
  assert.deepEqual(early.sent, []);
  assert.deepEqual(final.sent, [Uint8Array.of(1), Uint8Array.of(2)]);
});

test("WebSocket reports one loss when a partial lane set closes", async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test"));
  const sockets = fakeSockets(t, socket => queueMicrotask(() => {
    const lane = Number(socket.url.searchParams.get("lane"));
    if (lane === 0 || lane === 2) socket.open();
    else socket.close();
  }));
  const losses = [];
  const edge = await openEdge(config, assert.fail, error => losses.push(error), {
    mode: "websocket", lanes: 4,
  });
  t.after(() => edge.close());
  assert.equal(sockets.length, 4);
  assert.equal(edge.lanes, 2);

  const first = sockets[0];
  const last = sockets[2];
  first.readyState = 2;
  first.dispatchEvent(new Event("error"));
  assert.equal(edge.lanes, 1);
  assert.equal(losses.length, 0);
  await delay(0);
  first.close();
  assert.equal(edge.lanes, 1);
  assert.equal(losses.length, 0);
  const packet = Uint8Array.of(7);
  assert.equal(edge.send(packet), true);
  assert.deepEqual(last.sent, [packet]);

  last.close();
  assert.equal(edge.lanes, 0);
  assert.equal(losses.length, 1);
  assert.match(losses[0].message, /All WebSocket lanes closed/);
  await delay(0);
  last.dispatchEvent(new Event("error"));
  edge.close();
  assert.equal(losses.length, 1);
  assert.equal(edge.send(packet), false);
});

test("simultaneous WebSocket closes leave the surviving lane usable", async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test"));
  const sockets = fakeSockets(t, socket => queueMicrotask(() => socket.open()));
  const losses = [];
  const edge = await openEdge(config, assert.fail, error => losses.push(error), {
    mode: "websocket", lanes: 3,
  });
  t.after(() => edge.close());
  assert.equal(edge.lanes, 3);
  const [first, survivor, last] = sockets;

  // Both sockets enter CLOSING before either close event is delivered.
  first.readyState = 2;
  last.readyState = 2;
  first.close();
  assert.equal(edge.lanes, 1);
  last.close();
  assert.equal(edge.lanes, 1);
  assert.deepEqual(losses, []);

  const packet = Uint8Array.of(42);
  assert.equal(edge.send(packet), true);
  assert.deepEqual(survivor.sent, [packet]);
  assert.deepEqual([first.sent, last.sent], [[], []]);
});

test("closing from a WebSocket packet callback drops queued packets and rejects further sends", async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test"));
  const sockets = fakeSockets(t, socket => queueMicrotask(() => socket.open()));
  const received = [];
  const losses = [];
  const sendsAfterClose = [];
  const edge = await openEdge(config, packet => {
    received.push(packet);
    edge.close();
    sendsAfterClose.push(edge.send(Uint8Array.of(20)));
  }, error => losses.push(error), { mode: "websocket", lanes: 2 });
  t.after(() => edge.close());
  assert.equal(edge.lanes, 2);

  const [first, second] = sockets;
  const outgoing = Uint8Array.of(10);
  assert.equal(edge.send(outgoing), true);
  await Promise.all([
    Promise.resolve().then(() => first.receive(1)),
    Promise.resolve().then(() => first.receive(2)),
    Promise.resolve().then(() => second.receive(3)),
    Promise.resolve().then(() => second.dispatchEvent(new Event("error"))),
  ]);

  assert.deepEqual(received, [Uint8Array.of(1)]);
  assert.deepEqual(sendsAfterClose, [false]);
  assert.equal(edge.send(Uint8Array.of(30)), false);
  assert.deepEqual(sockets.map(socket => socket.sent), [[outgoing], []]);
  assert.deepEqual(sockets.map(socket => socket.readyState), [3, 3]);
  assert.deepEqual(losses, []);
});

test("auto closes ready WebTransport with 1023-byte datagrams and uses the open WebSocket lanes", async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test"));
  replaceGlobal(t, "fetch", assert.fail);
  const transportClosed = deferred();
  let transportCloses = 0;
  class FakeWebTransport {
    ready = Promise.resolve();
    closed = transportClosed.promise;
    datagrams = {
      maxDatagramSize: 1023,
      readable: new ReadableStream(),
      writable: new WritableStream(),
    };

    close() {
      transportCloses++;
      transportClosed.resolve();
    }
  }
  replaceGlobal(t, "WebTransport", FakeWebTransport);
  const transportClosesAtSocketSetup = [];
  const sockets = fakeSockets(t, socket => {
    transportClosesAtSocketSetup.push(transportCloses);
    queueMicrotask(() => {
      if (socket.url.searchParams.get("lane") === "1") socket.close();
      else socket.open();
    });
  });
  const received = [];
  const edge = await openEdge(config, packet => received.push(packet), assert.fail, {
    mode: "auto", lanes: 3,
  });
  t.after(() => edge.close());

  assert.equal(transportCloses, 1);
  assert.deepEqual(transportClosesAtSocketSetup, [1, 1, 1]);
  assert.equal(edge.kind, "websocket");
  assert.equal(edge.lanes, 2);
  assert.deepEqual(sockets.map(socket => socket.readyState), [1, 3, 1]);
  const packet = new Uint8Array(1252).fill(42);
  assert.equal(edge.send(packet), true);
  assert.equal(edge.send(Uint8Array.of(43)), true);
  assert.deepEqual(sockets.map(socket => socket.sent), [[packet], [], [Uint8Array.of(43)]]);
  sockets[2].receive(44);
  assert.deepEqual(received, [Uint8Array.of(44)]);
});

test("WebTransport graceful close shares its promise and releases idle stream locks", async t => {
  const readable = new ReadableStream();
  const writable = new WritableStream();
  const closed = deferred();
  const errors = [];
  let closes = 0;
  class FakeWebTransport {
    ready = Promise.resolve();
    closed = closed.promise;
    datagrams = { maxDatagramSize: 1252, readable, writable };

    close() {
      ++closes;
      closed.resolve();
    }
  }

  replaceGlobal(t, "WebTransport", FakeWebTransport);
  const edge = await openEdge(config, assert.fail, error => errors.push(error), { mode: "webtransport" });
  t.after(() => edge.close());
  assert.equal(edge.kind, "webtransport");
  assert.equal(readable.locked, true);
  assert.equal(writable.locked, true);

  const closing = edge.close({ graceful: true });
  assert.ok(closing instanceof Promise);
  assert.strictEqual(edge.close({ graceful: true }), closing);
  await closing;

  assert.equal(readable.locked, false);
  assert.equal(writable.locked, false);
  assert.equal(closes, 1);
  assert.deepEqual(errors, []);
});

test("WebTransport graceful close waits for a delayed write and refuses new sends", { timeout: 2000 }, async t => {
  const writing = deferred();
  const finishWrite = deferred();
  const transportClosed = deferred();
  const events = [];
  class Transport {
    ready = Promise.resolve();
    closed = transportClosed.promise;
    datagrams = {
      maxDatagramSize: 1252,
      readable: new ReadableStream(),
      writable: new WritableStream({
        async write(packet) {
          writing.resolve();
          await finishWrite.promise;
          events.push(["write finished", ...packet]);
        },
      }),
    };
    close() {
      events.push(["transport closed"]);
      transportClosed.resolve();
    }
  }

  replaceGlobal(t, "WebTransport", Transport);
  const edge = await openEdge(config, assert.fail, assert.fail, { mode: "webtransport" });
  t.after(() => edge.close());
  assert.equal(edge.send(Uint8Array.of(1)), true);
  await writing.promise;

  const closing = edge.close({ graceful: true }).then(() => {
    events.push(["graceful close finished"]);
  });
  const acceptedDuringClose = edge.send(Uint8Array.of(2));
  finishWrite.resolve();
  await closing;

  assert.equal(acceptedDuringClose, false);
  assert.deepEqual(events, [["write finished", 1], ["transport closed"], ["graceful close finished"]]);
});

test("WebTransport reports an orderly datagram reader end once after delivering a packet", async t => {
  const transportEnded = deferred();
  const received = [];
  const errors = [];
  let receive;
  let closes = 0;
  class Transport {
    ready = Promise.resolve();
    closed = transportEnded.promise;
    datagrams = {
      maxDatagramSize: 1252,
      readable: new ReadableStream({ start(controller) { receive = controller; } }),
      writable: new WritableStream(),
    };
    close() { ++closes; }
  }

  replaceGlobal(t, "WebTransport", Transport);
  const edge = await openEdge(config, packet => received.push(packet), error => errors.push(error), {
    mode: "webtransport",
  });
  t.after(() => edge.close());

  const packet = Uint8Array.of(42);
  receive.enqueue(packet);
  await delay(0);
  assert.deepEqual(received, [packet]);
  assert.deepEqual(errors, []);
  assert.equal(edge.send(packet), true);
  await edge.flush();

  receive.close();
  await delay(0);
  assert.equal(errors.length, 1);
  assert.match(errors[0].message, /WebTransport closed/);
  assert.equal(edge.send(packet), false);

  transportEnded.resolve();
  await delay(0);
  assert.equal(errors.length, 1);
  assert.equal(closes, 1);
  assert.equal(edge.send(packet), false);
});

test("idle attempts share one budget including lane staggering", { timeout: 2000 }, async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test"));
  const schedule = setTimeout;
  let now = 1000;
  replaceGlobal(t, "Date", class extends Date { static now() { return now; } });
  replaceGlobal(t, "setTimeout", (callback, ms, ...args) => schedule(() => {
    now += ms;
    callback(...args);
  }, 0));
  let closed = false;
  replaceGlobal(t, "WebTransport", class {
    ready = deferred().promise;
    closed = deferred().promise;
    close() { closed = true; }
  });
  const sockets = fakeSockets(t);
  await assert.rejects(openEdge(config, assert.fail, assert.fail, { deadlineMs: 2200 }), /No WebSocket lane connected/);
  assert.equal(closed, true);
  assert.equal(sockets.length, 65);
  assert.ok(sockets.every(socket => socket.readyState === 3));
  assert.equal(now, 2200); // 400 ms each for WebTransport, 64 sockets and one socket.
});

test("cancellation during WebTransport negotiation prevents all fallback", { timeout: 1000 }, async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test"));
  const controller = new AbortController();
  const negotiating = deferred();
  let closed = false;
  replaceGlobal(t, "WebTransport", class {
    ready = Promise.resolve();
    closed = deferred().promise;
    get datagrams() { negotiating.resolve(); return {maxDatagramSize: 0}; }
    close() { closed = true; }
  });
  const sockets = fakeSockets(t);
  replaceGlobal(t, "fetch", assert.fail);
  const opening = openEdge(config, assert.fail, assert.fail, { signal: controller.signal });
  await negotiating.promise;
  controller.abort();
  await assert.rejects(opening, { name: "AbortError" });
  assert.equal(closed, true);
  assert.equal(sockets.length, 0);
});

test("aborting a staggered batch closes open and pending lanes without retries", { timeout: 1000 }, async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test"));
  const controller = new AbortController();
  const sockets = fakeSockets(t);
  const opening = openEdge(config, assert.fail, assert.fail, {
    mode: "websocket", signal: controller.signal,
  });
  sockets[0].open();
  controller.abort();
  await assert.rejects(opening, { name: "AbortError" });
  assert.equal(sockets.length, 8);
  assert.ok(sockets.every(socket => socket.readyState === 3));
});

test("spectators can open a subset of a full group on reload", async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test"));
  const sockets = fakeSockets(t, socket => queueMicrotask(() => socket.open()));
  const edge = await openEdge(config, assert.fail, assert.fail, {mode:"websocket", socketLimit:4});
  t.after(() => edge.close());
  assert.equal(sockets.length, 4);
  assert.equal(edge.lanes, 4);
  assert(sockets.every(s => s.url.searchParams.get("count") === "64"));
});

test("play starts on the first lanes and the rest join behind it in lane order", async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test"));
  const sockets = fakeSockets(t);
  const received = [];
  const opening = openEdge(config, packet => received.push(packet[0]), assert.fail,
    {mode:"websocket", socketLimit:20, readySockets:2});
  sockets[3].open();
  sockets[1].open();
  const edge = await opening;
  t.after(() => edge.close());
  assert.equal(edge.lanes, 2);
  assert.equal(sockets[0].readyState, 0); // still coming, not closed

  // Eight under way at most. A refused lane makes room for the next.
  for (let turn = 0; turn < 100 && sockets.length < 20; turn++) {
    assert.ok(sockets.filter(socket => socket.readyState === 0).length <= 8);
    sockets.find(socket => socket.readyState === 0)?.[turn === 5 ? "close" : "open"]();
    await delay(5);
  }
  for (const socket of sockets) if (socket.readyState === 0) socket.open();
  assert.equal(sockets.length, 20);
  assert.equal(edge.lanes, 19);
  const live = sockets.filter(socket => socket.readyState === 1);
  for (let i = 0; i < 19; i++) assert.equal(edge.send(Uint8Array.of(i)), true);
  assert.deepEqual(live.map(socket => socket.sent.length), Array(19).fill(1));
  live[18].receive(7);
  assert.deepEqual(received, [7]);
  live[18].close();
  assert.equal(edge.lanes, 18);
});

test("closing while lanes are still coming opens no more and leaves none open", async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test"));
  const sockets = fakeSockets(t);
  const losses = [];
  const opening = openEdge(config, assert.fail, error => losses.push(error),
    {mode:"websocket", readySockets:1});
  sockets[0].open();
  const edge = await opening;
  await edge.close();
  const count = sockets.length;
  await delay(60);
  assert.equal(sockets.length, count);
  assert.ok(sockets.every(socket => socket.readyState === 3));
  assert.deepEqual(losses, []);
});

// A session that echoes NP after losing the first word, says busy once and then lets the page join.
function askedTransport(t, answer) {
  const said = [], urls = [];
  let deliver, closed = 0;
  replaceGlobal(t, "WebTransport", class {
    constructor(url) {
      urls.push(url);
      this.ready = Promise.resolve();
      this.closed = new Promise(() => {});
      this.datagrams = {
        maxDatagramSize: 1200,
        readable: new ReadableStream({ start(c) { deliver = c; } }),
        writable: new WritableStream({ write(word) {
          said.push(new TextDecoder().decode(word));
          for (const a of answer(said.at(-1), said.length)) deliver.enqueue(new TextEncoder().encode(a));
        } }),
      };
    }
    close() { closed++; }
  });
  return { said, urls, get closed() { return closed; }, deliver: bytes => deliver.enqueue(bytes) };
}

test("a WebTransport session is asked with no admission and joined by a word", { timeout: 2000 }, async t => {
  let joins = 0;
  const wt = askedTransport(t, (word, n) => word.startsWith("NP") ? (n === 1 ? [] : [word, word]) : ++joins === 1 ? ["NJ503"] : ["NJ200", "NJ200"]);
  const answer = await askWebTransport(config, { deadlineMs: Date.now() + 1000 });
  assert.deepEqual(wt.urls, [config.url]);
  assert(answer.rtt >= 0 && answer.rtt < 90);
  const echo = await answer.echo;
  assert(echo >= 0 && echo < 90); // the lost word does not count
  const packets = [];
  const edge = await answer.open(proofs.wt, p => packets.push(p), () => {}, { deadlineMs: Date.now() + 1000 });
  assert.deepEqual(wt.said.slice(2), ["NJ" + proofs.wt, "NJ" + proofs.wt]);
  wt.deliver(Uint8Array.of(1, 2, 3));
  await delay(5);
  assert.deepEqual(packets, [Uint8Array.of(1, 2, 3)]); // no word reaches the game
  assert.equal(edge.kind, "webtransport");
  edge.close();
  assert.equal(wt.closed, 1);
});

test("a WebTransport session that never echoes may be joined, and one that never answers is given up in time", { timeout: 3000 }, async t => {
  let mute = askedTransport(t, word => word.startsWith("NP") ? [] : ["NJ200"]);
  let answer = await askWebTransport(config, { deadlineMs: Date.now() + 1000 });
  const edge = await answer.open(proofs.wt, () => {}, () => {}, { deadlineMs: Date.now() + 1000 });
  assert.equal(edge.kind, "webtransport");
  edge.close();
  mute = askedTransport(t, () => []);
  answer = await askWebTransport(config, { deadlineMs: Date.now() + 1000 });
  await assert.rejects(answer.open(proofs.wt, () => {}, () => {}, { deadlineMs: Date.now() + 200 }), /did not answer/);
  assert.equal(mute.closed, 1);
});

test("a refused join closes the session", { timeout: 2000 }, async t => {
  const wt = askedTransport(t, word => [word.startsWith("NP") ? word : "NJ403"]);
  const answer = await askWebTransport(config, { deadlineMs: Date.now() + 1000 });
  await assert.rejects(answer.open(proofs.wt, () => {}, () => {}, { deadlineMs: Date.now() + 1000 }), /refused/);
  assert.equal(wt.closed, 1);
});

test("the browser's refusals behind the game end the opening of more sockets", { timeout: 2000 }, async t => {
  const sockets = fakeSockets(t, socket => {
    if (sockets.length > 6) throw new Error("refused");
    queueMicrotask(() => socket.open());
  });
  let tried = 0;
  const Fake = WebSocket;
  globalThis.WebSocket = class extends Fake { constructor(url) { tried++; super(url); } };
  const edge = await openEdge(config, () => {}, () => {}, { mode: "websocket", readySockets: 4, origin: "https://game.example.test" });
  await delay(300);
  assert.equal(edge.lanes, 6);
  assert.equal(tried, 11); // two in the first burst, then three in a row
  edge.close();
});

// A transport whose streams fail as the standard says they do: a write that is refused takes its stream with it,
// and what was queued behind it.
function refusingTransport(t, refuse) {
  const wrote = [], state = { closes: 0, streams: 0 };
  let writes = 0;
  replaceGlobal(t, "WebTransport", class {
    ready = Promise.resolve();
    closed = new Promise((resolve, reject) => { state.lose = reject; });
    datagrams = {
      maxDatagramSize: 1252,
      readable: new ReadableStream({ start(c) { state.deliver = packet => c.enqueue(packet); } }),
      createWritable: () => (state.streams++, new WritableStream({ write(packet) {
        if (refuse(++writes, packet)) throw new Error("datagram refused");
        wrote.push(packet);
      } })),
    };
    close(why) { state.closes++; state.why = why; }
  });
  return Object.assign(state, { wrote });
}

test("a WebTransport that refuses every tenth datagram loses those and plays on", { timeout: 2000 }, async t => {
  const wt = refusingTransport(t, n => n % 10 === 0), errors = [], got = [];
  const edge = await openEdge(config, p => got.push(p), e => errors.push(e), { mode: "webtransport" });
  for (let i = 0; i < 100; i++) {
    assert.equal(edge.send(Uint8Array.of(i)), true);
    await delay(0);
  }
  wt.deliver(Uint8Array.of(7));
  await delay(0);
  assert.deepEqual([wt.wrote.length, edge.refused, wt.closes, errors, got.length], [90, 10, 0, [], 1]);
  // several under way when one is refused: those behind it are lost with it, and the next goes out
  for (let i = 0; i < 32; i++) edge.send(Uint8Array.of(i));
  await delay(5);
  assert.equal(wt.wrote.length + edge.refused, 132);
  assert.equal(edge.send(Uint8Array.of(1)), true);
  await edge.close({ graceful: true });
  assert.deepEqual([wt.closes, errors], [1, []]);
});

test("a WebTransport that refuses every large datagram carries the small ones", { timeout: 2000 }, async t => {
  const wt = refusingTransport(t, (n, packet) => packet.byteLength > 1000), errors = [];
  const edge = await openEdge(config, assert.fail, e => errors.push(e), { mode: "webtransport" });
  for (let i = 0; i < 40; i++) {
    assert.equal(edge.send(new Uint8Array(i % 2 ? 1200 : 100)), true);
    await delay(0);
  }
  assert.deepEqual([wt.wrote.length, edge.refused, wt.closes, errors], [20, 20, 0, []]);
  // the session's own word still ends it, once
  wt.lose(new Error("Connection lost"));
  await delay(0);
  assert.deepEqual([wt.closes, errors.length], [1, 1]);
  assert.equal(edge.send(Uint8Array.of(1)), false);
});

test("one failed WebTransport read is read again, and a reader that stays broken ends the session", { timeout: 2000 }, async t => {
  const wt = refusingTransport(t, () => false), errors = [], got = [];
  const answers = [Promise.reject(new Error("once")), Promise.resolve({ value: Uint8Array.of(5) }), Promise.reject(new Error("twice")), Promise.reject(new Error("broken"))];
  for (const a of answers) a.catch(() => {});
  let readers = 0;
  const Refusing = WebTransport;
  globalThis.WebTransport = class extends Refusing {
    constructor(...a) {
      super(...a);
      this.datagrams.readable = { getReader: () => (readers++, { closed: new Promise(() => {}), read: () => answers.shift(), releaseLock() {} }) };
    }
  };
  const edge = await openEdge(config, p => got.push(p), e => errors.push(e.message), { mode: "webtransport" });
  await delay(5);
  assert.deepEqual([got, errors, readers, wt.closes], [[Uint8Array.of(5)], ["broken"], 3, 1]);
  edge.close();
});

// The gateway's name first, its pinned address beside it. Each session opens as `opens` says: never, refused, or after ms.
async function eitherAddress(t, opens, options) {
  const name = "https://session.fleet.test:8443/game";
  const seen = [];
  class FakeWebTransport {
    #close = Promise.withResolvers();
    #ready = Promise.withResolvers();
    ready = this.#ready.promise;
    closed = this.#close.promise;
    datagrams = { maxDatagramSize: 1252, writable: new WritableStream(), readable: new ReadableStream() };
    constructor(url, options) {
      this.named = url.startsWith(name);
      this.pinned = "serverCertificateHashes" in options;
      this.at = Date.now();
      this.shut = false;
      seen.push(this);
      const ms = opens[this.named ? "name" : "address"];
      if (ms === "refused") this.#ready.reject(new Error("refused"));
      else if (ms !== "never") setTimeout(this.#ready.resolve, ms);
      this.ready.catch(() => {});
    }
    close() { this.shut = true; this.#close.resolve(); }
  }
  replaceGlobal(t, "WebTransport", FakeWebTransport);
  const from = Date.now();
  const edge = await openEdge({ ...config, name }, assert.fail, assert.fail, { mode: "webtransport", ...options });
  t.after(() => edge.close());
  const ms = Date.now() - from;
  await delay(5);
  return { seen, ms };
}

test("the gateway's name is dialled without a pin, and alone while it answers", async t => {
  const { seen } = await eitherAddress(t, { name: 20, address: 0 });
  await delay(600);
  assert.deepEqual(seen.map(s => [s.named, s.pinned, s.shut]), [[true, false, false]]);
});

test("the pinned address is dialled at once when the name is refused", async t => {
  const { seen, ms } = await eitherAddress(t, { name: "refused", address: 0 });
  assert.deepEqual(seen.map(s => [s.named, s.pinned, s.shut]), [[true, false, true], [false, true, false]]);
  assert.ok(ms < 400, `${ms} ms`);
});

test("the pinned address is dialled beside a name that does not answer", async t => {
  const { seen, ms } = await eitherAddress(t, { name: "never", address: 0 });
  assert.deepEqual(seen.map(s => [s.named, s.shut]), [[true, true], [false, false]]);
  assert.ok(ms >= 450 && ms < 1500, `${ms} ms`);
});

test("a slow name that opens before the pinned address is taken, and the address let go", async t => {
  const { seen } = await eitherAddress(t, { name: 700, address: "never" });
  assert.deepEqual(seen.map(s => [s.named, s.shut]), [[true, false], [false, true]]);
});

test("both addresses are let go when setup is cancelled or neither opens", async t => {
  await assert.rejects(eitherAddress(t, { name: "refused", address: "refused" }), /refused/);
  const abort = new AbortController();
  setTimeout(() => abort.abort(new Error("cancelled")), 600);
  await assert.rejects(eitherAddress(t, { name: "never", address: "never" }, { signal: abort.signal }), /cancelled/);
});

test("a session that failed is closed with its step, the error's name and the browser", { timeout: 2000 }, async t => {
  const wt = refusingTransport(t, () => false);
  const Real = WebTransport;
  globalThis.WebTransport = class extends Real {
    constructor(...a) {
      super(...a);
      delete this.datagrams.createWritable;
      this.datagrams.writable = new WritableStream({ write() { throw new RangeError("private words"); } });
    }
  };
  const errors = [];
  const edge = await openEdge(config, assert.fail, e => errors.push(e), { mode: "webtransport" });
  edge.send(Uint8Array.of(1));
  await delay(5);
  assert.deepEqual([wt.closes, errors.length, wt.why.closeCode], [1, 1, 1]);
  assert.match(wt.why.reason, /^write RangeError \w+ \d+$/);
  const agents = {
    "Mozilla/5.0 (Macintosh) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/27.3 Safari/605.1.15": "Safari 27",
    "Mozilla/5.0 (X11) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/150.0.0.0 Safari/537.36": "Chrome 150",
    "Mozilla/5.0 (Windows) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/150.0.0.0 Safari/537.36 Edg/151.0.0.0": "Edg 151",
    "Mozilla/5.0 (X11; rv:152.0) Gecko/20100101 Firefox/152.0": "Firefox 152",
    "": "other 0",
  };
  for (const [agent, name] of Object.entries(agents)) assert.equal(farewell("read", new TypeError("x"), agent).reason, "read TypeError " + name);
});
