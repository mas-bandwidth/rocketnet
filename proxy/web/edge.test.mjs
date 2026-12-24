import assert from "node:assert/strict";
import test from "node:test";
import { setTimeout as delay } from "node:timers/promises";
import { openEdge } from "./edge.mjs";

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

test("WebTransport uses the exact pin and hands 1100-byte packets to streams", async t => {
  const wrote = deferred();
  const got = deferred();
  let stream;
  let instance;
  class FakeWebTransport {
    ready = Promise.resolve();
    #close = deferred();
    closed = this.#close.promise;
    datagrams = {
      maxDatagramSize: 0,
      createWritable: () => new WritableStream({ write: wrote.resolve }),
      readable: new ReadableStream({ start(controller) { stream = controller; } }),
    };
    constructor(url, options) {
      this.url = url;
      this.options = options;
      instance = this;
      setTimeout(() => { this.datagrams.maxDatagramSize = 1100; }, 5);
    }
    close() { this.#close.resolve(); }
  }
  replaceGlobal(t, "WebTransport", FakeWebTransport);
  const edge = await openEdge(config, got.resolve, assert.fail);
  t.after(() => edge.close());
  assert.equal(edge.kind, "webtransport");
  assert.equal(instance.url, config.url + "?group=" + proofs.wt);
  assert.deepEqual(instance.options, {
    requireUnreliable: true,
    serverCertificateHashes: [{ algorithm: "sha-256", value: new Uint8Array(Buffer.from(pin, "hex")) }],
  });

  const packet = new Uint8Array(1100).fill(171);
  assert.equal(edge.send(new Uint8Array()), false);
  assert.equal(edge.send(new Uint8Array(1101)), false);
  assert.equal(edge.send(packet), true);
  packet.fill(0);
  assert.deepEqual(await wrote.promise, new Uint8Array(1100).fill(171));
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
      maxDatagramSize: 1100,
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

test("auto falls back to serialized HTTP with bounded big-endian packet records", async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test/game"));
  replaceGlobal(t, "WebTransport", undefined);
  const sockets = fakeSockets(t, socket => queueMicrotask(() => socket.close()));
  const calls = [];
  const polling = deferred();
  const reply = deferred();
  const received = deferred();
  const deleted = deferred();
  t.after(() => reply.resolve(new Response()));
  replaceGlobal(t, "fetch", async (url, options) => {
    calls.push([url.href, options]);
    if (options.method === "DELETE") {
      deleted.resolve();
      return new Response();
    }
    if (calls.length === 1) return new Response();
    if (calls.length === 2) {
      polling.resolve();
      return reply.promise;
    }
    assert.fail("Unexpected third POST");
  });

  const edge = await openEdge(config, received.resolve, assert.fail, { lanes: 2 });
  t.after(() => edge.close());
  assert.equal(edge.kind, "http");
  assert.equal(sockets.length, 3);
  const [firstURL, first] = calls[0];
  assert.match(firstURL, /^https:\/\/fixture\.example\.test\/exchange\?group=[0-9a-f]{32}$/);
  assert.equal(first.method, "POST");
  assert.equal(first.headers["Content-Type"], "application/octet-stream");
  assert.deepEqual(first.body, new Uint8Array());
  const packet = new Uint8Array(1452).fill(7);
  assert.equal(edge.send(new Uint8Array()), false);
  assert.equal(edge.send(new Uint8Array(1453)), false);
  assert.equal(edge.send(packet), true);
  packet.fill(0);
  for (let index = 1; index < 16; index++) assert.equal(edge.send(Uint8Array.of(index)), true);
  assert.equal(edge.send(Uint8Array.of(16)), false);
  await polling.promise;
  const frame = calls[1][1].body;
  assert.deepEqual(frame.subarray(0, 3), Uint8Array.of(5, 172, 7));
  assert.deepEqual(frame.subarray(2, 1454), new Uint8Array(1452).fill(7));
  assert.deepEqual(frame.subarray(1454), Uint8Array.from(
    Array.from({ length: 15 }, (_, index) => [0, 1, index + 1]).flat()));
  await delay(40);
  assert.equal(calls.length, 2);
  reply.resolve(new Response(Uint8Array.of(0, 2, 13, 17)));
  assert.deepEqual(await received.promise, Uint8Array.of(13, 17));
  edge.close();
  await deleted.promise;
  assert.deepEqual(calls.map(([url, options]) => [url, options.method]), [
    [firstURL, "POST"], [firstURL, "POST"], [firstURL, "DELETE"],
  ]);
  assert.equal(edge.send(Uint8Array.of(1)), false);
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
  const deleted = deferred();
  replaceGlobal(t, "fetch", async (url, { method }) => {
    events.push([method, url.searchParams.get("group")]);
    if (method === "POST") return new Response(null, { status: 503 });
    deleted.resolve();
    return new Response();
  });

  const open = proofs => openEdge({ ...config, proofs }, assert.fail, assert.fail, { lanes: 2 });
  await assert.rejects(open(proofs), /HTTP exchange returned 503/);
  await deleted.promise;
  assert.deepEqual(events, [
    proofs.wt, "closed WT",
    proofs.multi, proofs.multi, "closed WS", "closed WS",
    proofs.single, "closed WS",
    ["POST", proofs.http], ["DELETE", proofs.http],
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
  for (const mode of ["websocket", "http"]) {
    await assert.rejects(openEdge(config, assert.fail, assert.fail, { mode }), /requires HTTPS/);
  }
});

test("HTTP reports a malformed response once and deletes its group", { timeout: 2000 }, async t => {
  replaceGlobal(t, "location", new URL("http://[::1]:8080"));
  const calls = [];
  const losses = [];
  const deleted = deferred();
  replaceGlobal(t, "fetch", async (url, options) => {
    calls.push([url.href, options.method]);
    if (options.method === "DELETE") {
      deleted.resolve();
      return new Response();
    }
    if (calls.length === 1) return new Response();
    return new Response(Uint8Array.of(0, 1, 42, 0, 0));
  });
  const edge = await openEdge(config, assert.fail, error => losses.push(error), { mode: "http" });
  t.after(() => edge.close());
  await deleted.promise;
  assert.match(calls[0][0], /^http:\/\/\[::1\]:8080\/exchange/);
  assert.deepEqual(calls.map(([, method]) => method), ["POST", "POST", "DELETE"]);
  assert.equal(losses.length, 1);
  assert.match(losses[0].message, /Invalid HTTP packet length/);
  assert.equal(edge.send(Uint8Array.of(42)), false);
});

test("WebTransport accepts a disconnect burst and bounds pending writes", async t => {
  const resume = deferred();
  const writes = [];
  class Transport {
    ready = Promise.resolve();
    closed = new Promise(() => {});
    datagrams = {
      maxDatagramSize: 1100,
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

test("HTTP flush sends the final burst before teardown", async t => {
  replaceGlobal(t, "location", new URL("http://localhost:8080"));
  const bodies = [];
  replaceGlobal(t, "fetch", async (url, options) => {
    if (options.method === "POST") bodies.push([...options.body]);
    return new Response();
  });
  const edge = await openEdge(config, assert.fail, assert.fail, {mode:"http"});
  try {
    assert.equal(edge.send(Uint8Array.of(5)), true);
    await edge.flush();
    assert.deepEqual(bodies, [[], [0,1,5]]);
    assert.equal(edge.send(Uint8Array.of(6)), false);
  } finally {
    await edge.close();
  }
});

test("HTTP flush from initial packet delivery waits for one final POST", { timeout: 2000 }, async t => {
  replaceGlobal(t, "location", new URL("http://localhost:8080"));
  const bodies = [];
  const finalPost = deferred();
  const reply = deferred();
  let firstFlush;
  replaceGlobal(t, "fetch", async (url, options) => {
    if (options.method === "DELETE") return new Response();
    bodies.push([...options.body]);
    if (bodies.length === 1) return new Response(Uint8Array.of(0, 1, 9));
    finalPost.resolve();
    return reply.promise;
  });
  const edge = await openEdge(config, () => {
    firstFlush = edge.flush();
  }, assert.fail, { mode: "http" });
  try {
    assert.equal(edge.send(Uint8Array.of(5)), true);
    await finalPost.promise;
    assert.equal(edge.flush(), firstFlush);
    reply.resolve(new Response());
    await firstFlush;
    assert.deepEqual(bodies, [[], [0, 1, 5]]);
  } finally {
    reply.resolve(new Response());
    await edge.close();
  }
});

test("graceful HTTP close drains once and waits for the gateway", { timeout: 2000 }, async t => {
  replaceGlobal(t, "location", new URL("http://localhost:8080"));
  const active = deferred();
  const final = deferred();
  const deleted = deferred();
  const activeReply = deferred();
  const finalReply = deferred();
  const deleteReply = deferred();
  t.after(() => {
    activeReply.resolve(new Response());
    finalReply.resolve(new Response());
    deleteReply.resolve(new Response());
  });
  const calls = [];
  replaceGlobal(t, "fetch", async (url, { method, body }) => {
    calls.push([method, body && [...body]]);
    if (method === "DELETE") {
      deleted.resolve();
      return deleteReply.promise;
    }
    if (calls.length === 1) return new Response();
    if (calls.length === 2) {
      active.resolve();
      return activeReply.promise;
    }
    assert.equal(calls.length, 3);
    final.resolve();
    return finalReply.promise;
  });
  const edge = await openEdge(config, assert.fail, assert.fail, { mode: "http" });
  await active.promise;
  assert.equal(edge.send(Uint8Array.of(42)), true);
  const closing = edge.close({ graceful: true });
  assert.equal(edge.close({ graceful: true }), closing);
  assert.equal(edge.send(Uint8Array.of(43)), false);
  assert.equal(calls.length, 2);
  activeReply.resolve(new Response());
  await final.promise;
  assert.deepEqual(calls[2], ["POST", [0, 1, 42]]);
  finalReply.resolve(new Response());
  await deleted.promise;
  assert.deepEqual(calls.map(([method]) => method), ["POST", "POST", "POST", "DELETE"]);
  let complete = false;
  void closing.then(() => { complete = true; });
  await delay(0);
  assert.equal(complete, false);
  deleteReply.resolve(new Response(null, { status: 204 }));
  await closing;
});

test("graceful HTTP close releases the group after a failed final POST", async t => {
  replaceGlobal(t, "location", new URL("http://localhost:8080"));
  const methods = [];
  replaceGlobal(t, "fetch", async (url, { method }) => {
    methods.push(method);
    if (method === "DELETE") return new Response(null, { status: 204 });
    return new Response(null, { status: methods.length === 1 ? 200 : 503 });
  });
  const edge = await openEdge(config, assert.fail, assert.fail, { mode: "http" });
  assert.equal(edge.send(Uint8Array.of(42)), true);
  await assert.rejects(edge.close({ graceful: true }), /HTTP exchange returned 503/);
  assert.deepEqual(methods, ["POST", "POST", "DELETE"]);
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
      maxDatagramSize: 1100,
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

test("auto drains and closes HTTP when every WebSocket constructor throws", { timeout: 2000 }, async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test/game"));
  replaceGlobal(t, "WebTransport", undefined);
  const attempts = [];
  replaceGlobal(t, "WebSocket", class {
    constructor(url) {
      const { searchParams } = new URL(url);
      attempts.push([Number(searchParams.get("count")), Number(searchParams.get("lane"))]);
      throw new Error("WebSocket construction unavailable");
    }
  });

  const requests = [];
  const finalPost = deferred();
  const finalReply = deferred();
  replaceGlobal(t, "fetch", async (url, { method, body }) => {
    requests.push([url.pathname, method, body && [...body]]);
    if (requests.length === 2 && method === "POST") {
      finalPost.resolve();
      return finalReply.promise;
    }
    return new Response();
  });

  const edge = await openEdge(config, assert.fail, assert.fail, { mode: "auto", lanes: 2 });
  t.after(async () => {
    finalReply.resolve(new Response());
    await edge.close();
  });
  assert.deepEqual(attempts, [[2, 0], [2, 1], [1, 0]]);
  assert.equal(edge.kind, "http");
  assert.equal(edge.send(Uint8Array.of(21, 34)), true);

  const closing = edge.close({ graceful: true });
  assert.equal(edge.send(Uint8Array.of(55)), false);
  await finalPost.promise;
  const posts = [["/exchange", "POST", []], ["/exchange", "POST", [0, 2, 21, 34]]];
  assert.deepEqual(requests, posts);
  finalReply.resolve(new Response());
  await closing;
  assert.deepEqual(requests, [...posts, ["/exchange", "DELETE", undefined]]);
});

test("auto falls back to HTTP after one failed WebSocket lane attempt", async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test/game"));
  replaceGlobal(t, "WebTransport", undefined);
  const attempts = [];
  fakeSockets(t, socket => {
    attempts.push(["WebSocket", socket.url.searchParams.get("count"), socket.url.searchParams.get("lane")]);
    queueMicrotask(() => socket.close());
  });
  replaceGlobal(t, "fetch", async (url, { method }) => {
    attempts.push([method, url.pathname]);
    return new Response();
  });

  const edge = await openEdge(config, assert.fail, assert.fail, { mode: "auto", lanes: 1 });
  try {
    assert.equal(edge.kind, "http");
    assert.deepEqual(attempts, [["WebSocket", "1", "0"], ["POST", "/exchange"]]);
  } finally {
    await edge.close();
  }
});

test("auto closes ready WebTransport with 1099-byte datagrams and uses the open WebSocket lanes", async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test"));
  replaceGlobal(t, "fetch", assert.fail);
  const transportClosed = deferred();
  let transportCloses = 0;
  class FakeWebTransport {
    ready = Promise.resolve();
    closed = transportClosed.promise;
    datagrams = {
      maxDatagramSize: 1099,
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
  const packet = new Uint8Array(1100).fill(42);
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
    datagrams = { maxDatagramSize: 1100, readable, writable };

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
      maxDatagramSize: 1100,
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

test("HTTP fallback refills the bounded queue across polls and closes after delivery", { timeout: 2000 }, async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test/game"));
  replaceGlobal(t, "WebTransport", undefined);
  replaceGlobal(t, "WebSocket", undefined);
  const polls = Array.from({ length: 2 }, () => ({ started: deferred(), reply: deferred() }));
  const requests = [];
  const packets = [];
  const losses = [];
  replaceGlobal(t, "fetch", async (_url, { method, body }) => {
    requests.push(method);
    if (method === "DELETE") return new Response(null, { status: 204 });
    assert.equal(method, "POST");
    if (requests.length === 1) {
      assert.equal(body.byteLength, 0);
      return new Response();
    }
    const poll = polls[requests.length - 2];
    assert.ok(poll, "unexpected additional poll");
    poll.started.resolve(body);
    return poll.reply.promise;
  });

  const edge = await openEdge(config, packet => packets.push([...packet]), error => losses.push(error), {
    lanes: 1,
  });
  try {
    assert.equal(edge.kind, "http");
    for (const [index, poll] of polls.entries()) {
      const values = Array.from({ length: 16 }, (_, offset) => index * 16 + offset);
      for (const value of values) assert.equal(edge.send(Uint8Array.of(value)), true);
      assert.equal(edge.send(Uint8Array.of(99)), false);
      assert.deepEqual(await poll.started.promise, Uint8Array.from(values.flatMap(value => [0, 1, value])));
      if (index === 0) poll.reply.resolve(new Response(Uint8Array.of(0, 2, 41, 42)));
    }

    assert.deepEqual(packets, [[41, 42]]);
    const closing = edge.close({ graceful: true });
    assert.equal(edge.send(Uint8Array.of(100)), false);
    assert.deepEqual(requests, ["POST", "POST", "POST"]);
    polls[1].reply.resolve(new Response(Uint8Array.of(0, 1, 43)));
    await closing;
    assert.deepEqual(packets, [[41, 42], [43]]);
    assert.deepEqual(requests, ["POST", "POST", "POST", "DELETE"]);
    assert.deepEqual(losses, []);
  } finally {
    for (const poll of polls) poll.reply.resolve(new Response());
    await edge.close();
  }
});

test("immediate HTTP close suppresses a late poll response and cleans up once", { timeout: 2000 }, async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test/game"));
  const pollStarted = deferred();
  const pollReply = deferred();
  const calls = [];
  const received = [];
  const losses = [];
  replaceGlobal(t, "fetch", async (url, { method, body }) => {
    calls.push([url.href, method, body && [...body]]);
    if (method === "DELETE") return new Response(null, { status: 204 });
    if (calls.length === 1) return new Response();
    if (calls.length === 2) return new Response(Uint8Array.of(0, 1, 7));
    if (calls.length === 3) {
      pollStarted.resolve();
      return pollReply.promise;
    }
    assert.fail("Unexpected HTTP poll after close");
  });
  const edge = await openEdge(config, packet => received.push([...packet]), error => losses.push(error), {
    mode: "http",
  });
  try {
    await pollStarted.promise;
    assert.deepEqual(received, [[7]]);
    assert.equal(edge.send(Uint8Array.of(8)), true);
    const closing = edge.close();
    assert.equal(edge.close(), closing);
    assert.equal(edge.send(Uint8Array.of(9)), false);
    await delay(0);
    assert.deepEqual(calls.map(([, method]) => method), ["POST", "POST", "POST"]);

    pollReply.resolve(new Response(Uint8Array.of(0, 1, 10)));
    await closing;
    await edge.close();
    await delay(40);
    const [[url]] = calls;
    assert.deepEqual(calls, [
      [url, "POST", []], [url, "POST", []], [url, "POST", []], [url, "DELETE", undefined],
    ]);
    assert.deepEqual(received, [[7]]);
    assert.deepEqual(losses, []);
  } finally {
    pollReply.resolve(new Response());
    await edge.close();
  }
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
      maxDatagramSize: 1100,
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
  let firstPost;
  replaceGlobal(t, "fetch", async (url, {method}) => {
    if (method === "POST") firstPost ??= now;
    return new Response();
  });
  const edge = await openEdge(config, assert.fail, assert.fail, { deadlineMs: 2200 });
  await edge.close();
  assert.equal(edge.kind, "http");
  assert.equal(closed, true);
  assert.equal(sockets.length, 65);
  assert.ok(sockets.every(socket => socket.readyState === 3));
  assert.equal(firstPost, 1900); // 300 ms each for WT, 64 sockets and one socket.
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

test("aborting initial HTTP waits for group cleanup", { timeout: 1000 }, async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test"));
  const controller = new AbortController();
  const deleting = deferred(), reply = deferred();
  let requestSignal;
  replaceGlobal(t, "fetch", async (url, {method, signal}) => {
    if (method === "POST") {
      requestSignal = signal;
      return deferred().promise;
    }
    deleting.resolve();
    return reply.promise;
  });
  let settled = false;
  const opening = openEdge(config, assert.fail, assert.fail, {
    mode: "http", signal: controller.signal,
  }).finally(() => { settled = true; });
  controller.abort();
  await deleting.promise;
  assert.equal(requestSignal.aborted, true);
  await delay(0);
  assert.equal(settled, false);
  reply.resolve(new Response());
  await assert.rejects(opening, { name: "AbortError" });
});

test("HTTP preserves a full ordinary queue and ten final packets in bounded POSTs", async t => {
  replaceGlobal(t, "location", new URL("https://fixture.example.test"));
  const sent = [];
  replaceGlobal(t, "fetch", async (url, {method, body}) => {
    sent.push(method === "DELETE" ? method : [...body]);
    return new Response();
  });
  const edge = await openEdge(config, assert.fail, assert.fail, {mode: "http"});
  t.after(() => edge.close());
  for (let i = 0; i < 16; i++) assert.equal(edge.send(Uint8Array.of(i)), true);
  assert.equal(edge.send(Uint8Array.of(99)), false);
  for (let i = 16; i < 26; i++) assert.equal(edge.send(Uint8Array.of(i), {final: true}), true);
  assert.equal(edge.send(Uint8Array.of(99), {final: true}), false);
  await edge.close({graceful: true});
  const records = Array.from({length: 26}, (_, i) => [0, 1, i]);
  assert.deepEqual(sent, [[], records.slice(0, 16).flat(), records.slice(16).flat(), "DELETE"]);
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
    close() { state.closes++; }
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
