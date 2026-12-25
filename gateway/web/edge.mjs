// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

import { Stripes } from "./stripe.mjs";

const SETUP_MS = 4000;
const POLL_MS = 25;
// The UDP payload of a 1052-byte IPv4 link: less than this and the game cannot play.
const MIN_DATAGRAM_BYTES = 1052 - 20 - 8;
const MAX_PACKET_BYTES = 1452;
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

function gatewayURL(path, group, origin = location.href) {
  const url = new URL(path, origin);
  const host = url.hostname;
  const loopback = host === "localhost" || host === "[::1]" || /^127(?:\.\d{1,3}){3}$/.test(host);
  if (url.protocol !== "https:" && !(url.protocol === "http:" && loopback)) {
    throw new Error("The edge requires HTTPS outside loopback");
  }
  if (group) url.searchParams.set("group", group);
  return url;
}

// The two halves of a session's datagrams. A datagram that is refused is a lost packet, not a dead connection: it
// is counted and dropped, and a stream that failed with it is opened again. Only a half that cannot be opened
// again ends the session.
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

// How long the gateway's name has to itself before its bare address is tried beside it.
const NAME_FIRST_MS = 500;

// The gateway's name has a certificate that browsers trust, and its bare address has a pinned one. Dial the name,
// and the address beside it when the name fails or keeps us waiting. The first to open is taken, the other let go.
async function dialEither({ url, sha256, name }, setup, dial, letGo) {
  if (typeof sha256 !== "string" || !/^[0-9a-f]{64}$/i.test(sha256)) {
    throw new Error("WebTransport requires an exact SHA-256 certificate pin");
  }
  const value = Uint8Array.from(sha256.match(/../g), pair => parseInt(pair, 16));
  const pin = { serverCertificateHashes: [{ algorithm: "sha-256", value }] };
  if (!name) return dial(url, pin, setup);

  const both = new AbortController();
  const abort = () => both.abort(setup.signal.reason);
  if (setup.signal?.aborted) abort();
  setup.signal?.addEventListener("abort", abort, { once: true });
  const { signal } = both;
  const { deadlineMs } = setup;
  const other = new Error("The gateway's other address is open");
  let taken = false;
  async function take(opening) {
    const opened = await opening;
    if (taken) {
      letGo(opened);
      throw other;
    }
    taken = true;
    return opened;
  }
  const named = dial(name, {}, { signal, deadlineMs });
  const first = take(named);
  async function dialAddress() {
    const wait = Math.min(deadlineMs, Date.now() + NAME_FIRST_MS);
    await withTimeout(named.then(() => {}, () => {}), null, { signal, deadlineMs: wait });
    if (taken) throw other;
    return dial(url, pin, { signal, deadlineMs });
  }
  try {
    return await Promise.any([first, take(dialAddress())]);
  } catch (error) {
    setup.signal?.throwIfAborted();
    throw error.errors.at(-1);
  } finally {
    setup.signal?.removeEventListener("abort", abort);
    both.abort(other);
  }
}

// Why the page leaves a session that failed, for the gateway's log: the step, the error's name, the browser and its
// major version. Nothing else, and nothing of the player.
export function farewell(step, error, agent = globalThis.navigator?.userAgent ?? "") {
  const [, name = "other", major = "0"] = /(Edg|Firefox|FxiOS|CriOS|Chrome|Version)\/(\d+)/.exec(agent.replace(/Chrome\/\d+(?=.* Edg\/)/, "")) ?? [];
  return { closeCode: 1, reason: `${step} ${error?.name} ${name === "Version" ? "Safari" : name} ${major}`.slice(0, 64) };
}

// A session at the gateway, ready for datagrams. With no group it has spent no admission: it may only be asked.
function dialWebTransport(config, group, setup) {
  return dialEither(config, setup, (url, trust, setup) => dialSession(url, trust, group, setup), session => session.hangUp());
}

async function dialSession(url, trust, group, setup) {
  const endpoint = new URL(url);
  if (group) endpoint.searchParams.set("group", group);
  const transport = new WebTransport(endpoint.href, {
    requireUnreliable: true,
    ...trust,
  });
  const lost = new Error("WebTransport closed");
  const ended = transport.closed.then(() => { throw lost; });
  let streams;
  function hangUp(step, error) {
    if (step) transport.close(farewell(step, error));
    else transport.close();
    streams?.release();
  }

  try {
    await withTimeout(Promise.race([transport.ready, ended]), "WebTransport connection timed out", setup);
    const { datagrams } = transport;
    while (datagrams.maxDatagramSize === 0 && Date.now() < setup.deadlineMs) {
      await waitForPoll(setup, ended);
    }
    setup.signal?.throwIfAborted();
    if (!(datagrams.maxDatagramSize >= MIN_DATAGRAM_BYTES)) {
      throw new Error(`WebTransport datagrams must support ${MIN_DATAGRAM_BYTES} bytes`);
    }
    // One SDK tick can emit a burst, including ten disconnect copies.
    // Limit unresolved writes ourselves. A stream high-water mark of one
    // would otherwise discard every datagram after the first in each tick.
    // Keep a whole burst available until the browser reader runs.
    if ("incomingHighWaterMark" in datagrams) datagrams.incomingHighWaterMark = 512;
    streams = datagramStreams(datagrams);
    // Check for an already closed reader without waiting for its first packet.
    if (await Promise.race([streams.readerClosed, ended, true]) !== true) throw lost;
    void ended.catch(() => {});
    return { datagrams, streams, ended, lost, hangUp };
  } catch (error) {
    hangUp("setup", error);
    throw error;
  }
}

function carryWebTransport({ datagrams, streams, ended, lost, hangUp }, onPacket, onClose) {
  let inFlight = 0;
  let lastWrite;
  let gracefulClosePromise;
  let closed = false;
  function stop(error, step) {
    if (closed) return;
    closed = true;
    hangUp(step, error);
    if (error) onClose(error);
  }
  void ended.catch(stop);
  void (async () => {
    while (!closed) {
      const { done, value } = await streams.read();
      if (done) throw lost;
      if (!closed && validPacketSize(value.byteLength)) onPacket(value);
    }
  })().catch(error => stop(error, "read"));
  const flush = () => withTimeout(lastWrite, "WebTransport flush timed out");
  return {
    kind: "webtransport",
    get refused() { return streams.refused; },
    send(packet) {
      const limit = Math.min(MAX_PACKET_BYTES, datagrams.maxDatagramSize);
      if (closed || gracefulClosePromise || inFlight >= 32 || !validPacketSize(packet.byteLength, limit)) {
        return false;
      }
      ++inFlight;
      // It fails only when nothing can be sent any more. Notify the owner at once and keep the rejection for flush().
      lastWrite = streams.write(packet.slice()).finally(() => --inFlight);
      void lastWrite.catch(error => stop(error, "write"));
      return true;
    },
    flush,
    close({ graceful = false } = {}) {
      if (!graceful) return stop();
      return gracefulClosePromise ??= flush().finally(() => stop());
    },
  };
}

async function openWebTransport(config, onPacket, onClose, setup) {
  return carryWebTransport(await dialWebTransport(config, config.proofs.wt, setup), onPacket, onClose);
}

const words = new TextDecoder("latin1");

// Open a session, with no admission. That it opened is the answer: the page may join the game on it at once. An echo
// is asked for meanwhile and says how far away the gateway is. `echo` resolves with that, or never.
// The gateway answers 503 while it cannot take one more, and the page goes on asking.
export async function askWebTransport(config, setup) {
  const from = performance.now();
  const session = await dialWebTransport(config, null, setup);
  const { streams, ended, lost } = session;
  const rtt = performance.now() - from; // or less: opening took one round trip or more
  let word = () => `NP${performance.now()}`; // each says when it was sent, so one that was lost does not count
  let heard;
  const echo = new Promise(resolve => { heard = resolve; });
  // Words are lost both ways, so each is said until it is answered.
  const say = () => { if (word) streams.write(new TextEncoder().encode(word())).catch(() => {}); };
  const again = setInterval(say, 100);
  // One reader until the game's: nothing that arrives is taken by a question that is over.
  const joined = (async () => {
    for (;;) {
      const { done, value } = await Promise.race([streams.read(), ended]);
      if (done) throw lost;
      const answer = words.decode(value);
      if (answer === "NJ200" || answer === "NJ403") return answer;
      if (!answer.startsWith("NP")) continue;
      heard(performance.now() - Number(answer.slice(2)));
      if (word && word().startsWith("NP")) word = null;
    }
  })().finally(() => clearInterval(again));
  void joined.catch(() => {});
  const hangUp = (...why) => { clearInterval(again); session.hangUp(...why); };
  say();
  return {
    rtt, echo,
    close: () => hangUp(),
    async open(handle, onPacket, onClose, setup) {
      try {
        word = () => "NJ" + handle;
        say();
        if (await withTimeout(joined, "WebTransport did not answer", setup) !== "NJ200") throw new Error("The gateway refused the admission");
        // What was said more than once is answered more than once. None of it is the game's.
        const asked = packet => packet.length < 64 && /^N(J200|P[\d.]+)$/.test(words.decode(packet));
        return carryWebTransport(session, packet => { if (!asked(packet)) onPacket(packet); }, onClose);
      } catch (error) {
        hangUp("join", error);
        throw error;
      }
    },
  };
}

// The same question over a socket, which is let go once it has answered.
export async function askWebSocket(origin, setup) {
  const url = gatewayURL("/ws", null, origin);
  url.protocol = url.protocol === "https:" ? "wss:" : "ws:";
  const socket = new WebSocket(url.href);
  socket.binaryType = "arraybuffer";
  try {
    return await withTimeout(new Promise((resolve, reject) => {
      const began = performance.now();
      let from;
      socket.addEventListener("open", () => { from = performance.now(); setup.opened?.(); socket.send(new Uint8Array(8)); });
      // No longer than it took to open, as with WebTransport.
      socket.addEventListener("message", () => resolve({ rtt: Math.min(from - began, performance.now() - from), close() {} }));
      for (const end of ["error", "close"]) socket.addEventListener(end, () => reject(new Error("WebSocket refused")));
    }), "WebSocket did not answer", setup);
  } finally {
    socket.close();
  }
}

// Replies come spread over every open lane, so a lost segment holds up only its own lane's packets.
// `ready` lanes are enough to start on. The rest open behind the game and join as they come: browsers
// shake hands with one host a socket at a time, and 64 of them take many seconds on a long path.
async function openWebSocket(count, onPacket, onClose, group, setup, limit = count, ready = limit) {
  const url = gatewayURL("/ws", group, setup.origin);
  if (typeof WebSocket !== "function") throw new Error("WebSocket unavailable");
  url.protocol = url.protocol === "https:" ? "wss:" : "ws:";
  url.searchParams.set("count", count);
  const sockets = [];
  const attempts = [];
  const background = ready < limit;
  let active = [];
  let pending = 0;
  let refused = 0; // in a row: the browser's or the network's word that it is enough
  let stripes;
  let closed = false;
  let started;
  const enough = new Promise(resolve => { started = resolve; });
  const open = () => sockets.filter(socket => socket.readyState === 1);
  function stop(error) {
    if (closed) return;
    closed = true;
    for (const socket of sockets) socket.close();
    if (error) onClose(error);
  }

  function openLane(lane) {
    url.searchParams.set("lane", lane);
    let socket;
    try { socket = new WebSocket(url.href); }
    catch { refused++; return; }
    sockets.push(socket);
    socket.binaryType = "arraybuffer";
    pending++;
    attempts.push(new Promise(resolve => {
      let settled = false;
      const settle = opened => {
        if (!settled) {
          pending--;
          refused = opened ? 0 : refused + 1;
        }
        settled = true;
        resolve();
      };
      socket.addEventListener("open", () => {
        settle(true);
        if (closed) return;
        if (stripes) stripes.useSockets(active = open());
        else if (background && open().length >= ready) started();
      }, { once: true });
      const lost = () => {
        settle(false);
        if (closed || !active.includes(socket)) return;
        active = active.filter(s => s !== socket && s.readyState === 1);
        if (active.length) stripes.useSockets(active);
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

  // Stagger bursts so a browser need not start 64 handshakes in one turn.
  // Never wait for one batch to finish before trying later lane numbers,
  // but behind the game leave only eight under way: Chrome delays every
  // new socket by up to seconds while more than that are pending.
  async function openLanes() {
    const pace = background ? { signal: setup.signal, deadlineMs: Infinity } : setup;
    for (let lane = 0; lane < limit; lane++) {
      if (lane && lane % 8 === 0) await waitForPoll(pace);
      while (background && !closed && pending >= 8) await waitForPoll(pace);
      setup.signal?.throwIfAborted();
      if (closed || Date.now() >= pace.deadlineMs || (background && refused >= 3)) break;
      openLane(lane);
    }
  }

  // A browser may reject a constructor, asynchronously refuse a lane, or
  // leave it pending. Start on what is open at the deadline. Unless lanes
  // may still come behind the game, the subset is frozen there and pending
  // sockets are closed. Later disconnects shrink the set in the same order.
  try {
    if (background) {
      const settled = openLanes().then(() => Promise.all(attempts));
      settled.catch(() => {}); // an abort after setup: the owner closes the edge
      await withTimeout(Promise.race([enough, settled]), null, setup);
    } else {
      await openLanes();
      await withTimeout(Promise.all(attempts), null, setup);
    }
    setup.signal?.throwIfAborted();
    active = open();
    if (!background) for (const socket of sockets) if (socket.readyState !== 1) socket.close();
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

// Forced modes surface setup errors and have all the time given. Auto tries each transport in order.
export async function openEdge(config, onPacket, onClose, {
  mode = "auto", lanes = 64, socketLimit = lanes, readySockets = socketLimit, signal, origin, deadlineMs = Date.now() + 8000,
} = {}) {
  if (!Number.isFinite(deadlineMs)) throw new RangeError("Invalid setup deadline");
  if (!Number.isInteger(lanes) || lanes < 1 || lanes > 64) {
    throw new RangeError("The edge requires 1 to 64 WebSocket lanes");
  }
  if (!Number.isInteger(socketLimit) || socketLimit < 1 || socketLimit > lanes) throw new RangeError("Invalid socket limit");
  if (!Number.isInteger(readySockets) || readySockets < 1 || readySockets > socketLimit) throw new RangeError("Invalid ready sockets");
  const {proofs} = config;
  if (!proofs || !["wt", "multi", "single"].every(key => /^[0-9a-f]{32}$/.test(proofs[key]))) {
    throw new Error("A RocketNet connect token is required");
  }
  const attempts = [];
  if (mode === "auto" || mode === "webtransport") {
    attempts.push(setup => openWebTransport(config, onPacket, onClose, setup));
  }
  if (mode === "auto" || mode === "websocket") {
    attempts.push(setup => openWebSocket(lanes, onPacket, onClose, proofs.multi, setup, socketLimit, readySockets));
    if (lanes > 1) attempts.push(setup => openWebSocket(1, onPacket, onClose, proofs.single, setup));
  }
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
      edge = await attempt({ signal, origin, deadlineMs: now + (attempts.length > 1 ? Math.min(SETUP_MS, share) : share) });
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
