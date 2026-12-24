import { Stripes } from "./stripe.mjs";

const SETUP_MS = 4000;
const POLL_MS = 25;
const MIN_DATAGRAM_BYTES = 1100;
const MAX_PACKET_BYTES = 1452;
const PACKETS_PER_POLL = 16;
const DISCONNECT_PACKETS = 10;

function validPacketSize(length, limit = MAX_PACKET_BYTES) {
  return length > 0 && length <= limit;
}

// A missing message makes expiry a normal wakeup (poll or freeze lanes).
// The signal belongs to setup only. Established transports close explicitly.
function withTimeout(promise, message, {
  deadlineMs = Date.now() + SETUP_MS, signal, cancel,
} = {}) {
  let timer, abort;
  const timeout = new Promise((resolve, reject) => {
    abort = () => {
      reject(signal.reason);
      cancel?.();
    };
    if (signal?.aborted) return abort();
    signal?.addEventListener("abort", abort, { once: true });
    timer = setTimeout(() => {
      if (message) reject(new Error(message));
      else resolve();
      cancel?.();
    }, Math.max(0, deadlineMs - Date.now()));
  });
  return (promise === null ? timeout : Promise.race([promise, timeout])).finally(() => {
    clearTimeout(timer);
    signal?.removeEventListener("abort", abort);
  });
}

function waitForPoll({signal, deadlineMs}, ended = null) {
  return withTimeout(ended, null, { signal, deadlineMs: Math.min(deadlineMs, Date.now() + POLL_MS) });
}

// Derived from the exact base64 bytes delivered by the backend. The raw
// connect token never appears in a request URL. Each setup choice has a
// separate short-lived handle, which must also be kept out of logs.
export async function edgeProofs(token, lanes) {
  if (!(token instanceof Uint8Array) || token.length !== 416) {
    throw new Error("A RocketNet connect token is required");
  }
  async function derive(kind, count) {
    const prefix = new TextEncoder().encode(`rn-proxy-v1/${kind}/${count}/`);
    const data = new Uint8Array(prefix.length + token.length);
    data.set(prefix);
    data.set(token, prefix.length);
    try {
      const digest = new Uint8Array(await crypto.subtle.digest("SHA-256", data), 0, 16);
      return Array.from(digest, byte => byte.toString(16).padStart(2, "0")).join("");
    } finally {
      data.fill(0);
    }
  }
  const [wt, multi, single, http] = await Promise.all([
    derive("wt", 1), derive("ws", lanes), derive("ws", 1), derive("http", 1),
  ]);
  return {wt, multi, single, http};
}

function gatewayURL(path, group) {
  const url = new URL(path, location.href);
  const host = url.hostname;
  const loopback = host === "localhost" || host === "[::1]" || /^127(?:\.\d{1,3}){3}$/.test(host);
  if (url.protocol !== "https:" && !(url.protocol === "http:" && loopback)) {
    throw new Error("The edge requires HTTPS outside loopback");
  }
  url.searchParams.set("group", group);
  return url;
}

// The two halves of a session's datagrams. A datagram that is refused is a lost
// packet, not a dead connection: it is counted and dropped, and a stream that
// failed with it is opened again. Only a half that cannot be opened again ends
// the session.
function datagramStreams(datagrams) {
  const openWriter = () => (datagrams.createWritable?.() ?? datagrams.writable).getWriter();
  let writer = openWriter();
  let reader = datagrams.readable.getReader();
  let refused = 0;
  let failedReads = 0; // in a row
  let released = false;
  return {
    get refused() { return refused; },
    get readerClosed() { return reader.closed; },
    write(packet) {
      const used = writer;
      return used.write(packet).catch(error => {
        refused++;
        if (released || writer !== used) return; // over, or a later one is open already
        if (!datagrams.createWritable) throw error;
        used.releaseLock();
        writer = openWriter();
      });
    },
    async read() {
      for (;;) {
        try {
          const result = await reader.read();
          failedReads = 0;
          return result;
        } catch (error) {
          if (released || failedReads++) throw error;
          reader.releaseLock();
          reader = datagrams.readable.getReader();
        }
      }
    },
    release() {
      released = true;
      reader.releaseLock();
      writer.releaseLock();
    },
  };
}

async function openWebTransport({ url, sha256, proofs }, onPacket, onClose, setup) {
  if (typeof sha256 !== "string" || !/^[0-9a-f]{64}$/i.test(sha256)) {
    throw new Error("WebTransport requires an exact SHA-256 certificate pin");
  }
  const value = Uint8Array.from(sha256.match(/../g), pair => parseInt(pair, 16));
  const endpoint = new URL(url);
  endpoint.searchParams.set("group", proofs.wt);
  const transport = new WebTransport(endpoint.href, {
    requireUnreliable: true,
    serverCertificateHashes: [{ algorithm: "sha-256", value }],
  });
  const lost = new Error("WebTransport closed");
  const ended = transport.closed.then(() => { throw lost; });
  let streams;
  let closed = false;
  function stop(error) {
    if (closed) return;
    closed = true;
    transport.close();
    streams?.release();
    if (error) onClose(error);
  }

  try {
    await withTimeout(Promise.race([transport.ready, ended]), "WebTransport connection timed out", setup);
    const { datagrams } = transport;
    while (datagrams.maxDatagramSize === 0 && Date.now() < setup.deadlineMs) {
      await waitForPoll(setup, ended);
    }
    setup.signal?.throwIfAborted();
    if (!(datagrams.maxDatagramSize >= MIN_DATAGRAM_BYTES)) {
      throw new Error("WebTransport datagrams must support 1100 bytes");
    }
    // One SDK tick can emit a burst, including ten disconnect copies.
    // Limit unresolved writes ourselves. A stream high-water mark of one
    // would otherwise discard every datagram after the first in each tick.
    let inFlight = 0;
    let lastWrite;
    let gracefulClosePromise;
    streams = datagramStreams(datagrams);
    // Check for an already closed reader without waiting for its first packet.
    if (await Promise.race([streams.readerClosed, ended, true]) !== true) throw lost;
    void ended.catch(stop);
    void (async () => {
      while (!closed) {
        const { done, value } = await streams.read();
        if (done) throw lost;
        if (!closed && validPacketSize(value.byteLength)) onPacket(value);
      }
    })().catch(stop);
    const flush = () => withTimeout(lastWrite, "WebTransport flush timed out");
    return {
      kind: "webtransport",
      get refused() { return streams.refused; }, // datagrams the browser would not send
      send(packet) {
        const limit = Math.min(MAX_PACKET_BYTES, datagrams.maxDatagramSize);
        if (closed || gracefulClosePromise || inFlight >= 32 || !validPacketSize(packet.byteLength, limit)) {
          return false;
        }
        ++inFlight;
        // Notify the owner immediately and preserve the rejection for flush().
        lastWrite = streams.write(packet.slice()).finally(() => --inFlight);
        void lastWrite.catch(stop);
        return true;
      },
      flush,
      close({ graceful = false } = {}) {
        if (!graceful) return stop();
        return gracefulClosePromise ??= flush().finally(() => stop());
      },
    };
  } catch (error) {
    stop();
    throw error;
  }
}

async function openWebSocket(count, onPacket, onClose, group, setup) {
  const url = gatewayURL("/ws", group);
  if (typeof WebSocket !== "function") throw new Error("WebSocket unavailable");
  url.protocol = url.protocol === "https:" ? "wss:" : "ws:";
  url.searchParams.set("count", count);
  const sockets = [];
  let active = [];
  let stripes;
  let closed = false;
  function stop(error) {
    if (closed) return;
    closed = true;
    for (const socket of sockets) socket.close();
    if (error) onClose(error);
  }

  // A browser may reject a constructor, asynchronously refuse a lane, or
  // leave it pending. Freeze the subset at the deadline, never filling holes
  // with pending sockets. Later disconnects shrink the set in the same order.
  try {
    const attempts = [];
    // Stagger bursts so a browser need not start 64 handshakes in one turn.
    // Never wait for one batch to finish before trying later lane numbers.
    for (let lane = 0; lane < count; lane++) {
      if (lane && lane % 8 === 0) await waitForPoll(setup);
      setup.signal?.throwIfAborted();
      if (Date.now() >= setup.deadlineMs) break;
      url.searchParams.set("lane", lane);
      let socket;
      try { socket = new WebSocket(url.href); }
      catch { continue; }
      sockets.push(socket);
      socket.binaryType = "arraybuffer";
      attempts.push(new Promise(resolve => {
        socket.addEventListener("open", () => resolve(), { once: true });
        const lost = () => {
          resolve();
          if (closed || !active.includes(socket)) return;
          active = active.filter(s => s !== socket && s.readyState === 1);
          if (active.length) stripes.retainSockets(active);
          else stop(new Error("All WebSocket lanes closed"));
        };
        socket.addEventListener("error", lost);
        socket.addEventListener("close", lost);
        socket.addEventListener("message", event => {
          if (!closed && active.includes(socket) && event.data instanceof ArrayBuffer &&
              validPacketSize(event.data.byteLength)) onPacket(new Uint8Array(event.data));
        });
      }));
    }
    await withTimeout(Promise.all(attempts), null, setup);
    setup.signal?.throwIfAborted();
    active = sockets.filter(socket => socket.readyState === 1);
    for (const socket of sockets) if (socket.readyState !== 1) socket.close();
    if (!active.length) throw new Error("No WebSocket lane connected");
    stripes = new Stripes(active);
    return {
      kind: "websocket",
      get lanes() { return active.length; },
      send: packet => !closed && validPacketSize(packet.byteLength) && stripes.send(packet),
      close: () => stop(),
    };
  } catch (error) {
    stop();
    throw error;
  }
}

function encodePackets(packets) {
  const bytes = new Uint8Array(packets.reduce((sum, packet) => sum + 2 + packet.byteLength, 0));
  const view = new DataView(bytes.buffer);
  let offset = 0;
  for (const packet of packets) {
    view.setUint16(offset, packet.byteLength);
    bytes.set(packet, offset + 2);
    offset += 2 + packet.byteLength;
  }
  return bytes;
}

function decodePackets(buffer) {
  const bytes = new Uint8Array(buffer);
  const view = new DataView(buffer);
  const packets = [];
  let offset = 0;
  while (offset < bytes.byteLength) {
    if (bytes.byteLength - offset < 2 || packets.length === PACKETS_PER_POLL) {
      throw new Error("Invalid HTTP packet records");
    }
    const length = view.getUint16(offset);
    offset += 2;
    if (!validPacketSize(length) || length > bytes.byteLength - offset) {
      throw new Error("Invalid HTTP packet length");
    }
    packets.push(bytes.subarray(offset, offset + length));
    offset += length;
  }
  return packets;
}

async function openHTTP(onPacket, onClose, group, setup) {
  const url = gatewayURL("/exchange", group);
  const pending = [];
  let active;
  let flushPromise;
  let closePromise;
  let gracefulClosePromise;
  let draining = false;
  let timer;
  let closed = false;
  function stop(error) {
    if (closed) return closePromise;
    closed = true;
    clearTimeout(timer);
    pending.length = 0;
    closePromise = Promise.resolve(active).catch(() => {}).then(async () => {
      const controller = new AbortController();
      const request = fetch(url, { method: "DELETE", keepalive: true, signal: controller.signal });
      const response = await withTimeout(request, "HTTP close timed out", { cancel: () => controller.abort() });
      if (!response.ok) throw new Error(`HTTP close returned ${response.status}`);
    });
    void closePromise.catch(() => {});
    if (error) onClose(error);
    return closePromise;
  }

  function exchange(packets, options) {
    const controller = new AbortController();
    const request = (async () => {
      const response = await fetch(url, {
        method: "POST",
        headers: { "Content-Type": "application/octet-stream" },
        body: encodePackets(packets),
        signal: controller.signal,
      });
      if (!response.ok) throw new Error(`HTTP exchange returned ${response.status}`);
      return decodePackets(await response.arrayBuffer());
    })();
    active = withTimeout(request, "HTTP exchange timed out", { ...options, cancel: () => controller.abort() });
    return active;
  }

  function deliver(packets) {
    for (const packet of packets) {
      if (closed) break;
      onPacket(packet);
    }
  }

  async function poll(initial) {
    try {
      if (initial) deliver(initial);
      if (closed || draining) return;
      deliver(await exchange(pending.splice(0, PACKETS_PER_POLL)));
      if (!closed && !draining) timer = setTimeout(poll, POLL_MS);
    } catch (error) {
      stop(error);
    }
  }

  try {
    const initial = await exchange([], setup);
    timer = setTimeout(poll, POLL_MS, initial);
  } catch (error) {
    await stop().catch(() => {});
    throw error;
  }

  async function drain() {
    draining = true;
    clearTimeout(timer);
    await active;
    while (!closed && pending.length) await exchange(pending.splice(0, PACKETS_PER_POLL));
  }

  function flush() {
    return flushPromise ??= drain();
  }

  return {
    kind: "http",
    send(packet, { final = false } = {}) {
      // Ordinary traffic cannot consume the SDK's disconnect burst allowance.
      const limit = PACKETS_PER_POLL + (final ? DISCONNECT_PACKETS : 0);
      if (closed || draining || !validPacketSize(packet.byteLength) || pending.length >= limit) {
        return false;
      }
      pending.push(packet.slice());
      return true;
    },
    flush,
    close({ graceful = false } = {}) {
      if (!graceful) return stop();
      return gracefulClosePromise ??= flush().then(
        () => stop(),
        async error => {
          await stop().catch(() => {});
          throw error;
        },
      );
    },
  };
}

// Forced modes surface setup errors. Auto tries each transport in order.
export async function openEdge(config, onPacket, onClose, {
  mode = "auto", lanes = 64, signal, deadlineMs = Date.now() + 8000,
} = {}) {
  if (!Number.isFinite(deadlineMs)) throw new RangeError("Invalid setup deadline");
  if (!Number.isInteger(lanes) || lanes < 1 || lanes > 64) {
    throw new RangeError("The edge requires 1 to 64 WebSocket lanes");
  }
  const {proofs} = config;
  if (!proofs || !["wt", "multi", "single", "http"].every(key => /^[0-9a-f]{32}$/.test(proofs[key]))) {
    throw new Error("A RocketNet connect token is required");
  }
  const attempts = [];
  if (mode === "auto" || mode === "webtransport") {
    attempts.push(setup => openWebTransport(config, onPacket, onClose, setup));
  }
  if (mode === "auto" || mode === "websocket") {
    attempts.push(setup => openWebSocket(lanes, onPacket, onClose, proofs.multi, setup));
    if (lanes > 1) attempts.push(setup => openWebSocket(1, onPacket, onClose, proofs.single, setup));
  }
  if (mode === "auto" || mode === "http") attempts.push(setup => openHTTP(onPacket, onClose, proofs.http, setup));
  if (attempts.length === 0) throw new RangeError(`Unknown edge mode: ${mode}`);

  let lastError;
  for (const [index, attempt] of attempts.entries()) {
    signal?.throwIfAborted();
    const now = Date.now();
    if (now >= deadlineMs) throw new Error("Transport setup timed out");
    // Split what is left. Early failures return their unused time to later
    // attempts. Readiness, datagram negotiation and lane staggering all count.
    const share = Math.ceil((deadlineMs - now) / (attempts.length - index));
    let edge;
    try {
      edge = await attempt({ signal, deadlineMs: now + Math.min(SETUP_MS, share) });
    } catch (error) {
      signal?.throwIfAborted();
      lastError = error;
      continue;
    }
    if (!signal?.aborted && Date.now() < deadlineMs) return edge;
    await edge.close();
    signal?.throwIfAborted();
    throw new Error("Transport setup timed out");
  }
  throw lastError;
}
