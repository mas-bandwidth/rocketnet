// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

const OPEN = 1;

// Each lane is a distinct WebSocket. The caller owns its message and failure handlers.
export class Stripes {
  #lanes;
  #maxBufferedBytes;
  #nextPacket = 0;
  #closed = false;

  constructor(sockets, maxBufferedBytes = 65536) {
    if (!Array.isArray(sockets) || sockets.length < 1 || sockets.length > 64) {
      throw new RangeError("Stripes requires 1 to 64 WebSockets");
    }
    if (!Number.isSafeInteger(maxBufferedBytes) || maxBufferedBytes < 0) {
      throw new RangeError("Invalid WebSocket buffer limit");
    }
    const lanes = [...sockets];
    if (new Set(lanes).size !== lanes.length ||
        lanes.some(socket => typeof socket?.send !== "function" ||
                             typeof socket.close !== "function")) {
      throw new TypeError("Each stripe must have a distinct WebSocket");
    }
    this.#lanes = lanes.map(socket => ({socket, accepted: 0, dropped: 0}));
    this.#maxBufferedBytes = maxBufferedBytes;
  }

  retainSockets(sockets) {
    const retained = new Set(sockets);
    this.#lanes = this.#lanes.filter(({socket}) => retained.has(socket));
  }

  // The open sockets now, in lane order. Those kept keep their counts.
  useSockets(sockets) {
    const kept = new Map(this.#lanes.map(lane => [lane.socket, lane]));
    this.#lanes = sockets.map(socket => kept.get(socket) ?? {socket, accepted: 0, dropped: 0});
  }

  // Send one whole packet. A drop still consumes the packet's slot.
  send(packet) {
    if (this.#closed || !this.#lanes.length) return false;

    const lane = this.#lanes[this.#nextPacket++ % this.#lanes.length];
    const {socket} = lane;
    if (socket.readyState !== OPEN ||
        socket.bufferedAmount + packet.byteLength > this.#maxBufferedBytes) {
      lane.dropped++;
      return false;
    }

    try {
      socket.send(packet);
    } catch {
      lane.dropped++;
      return false;
    }
    lane.accepted++;
    return true;
  }

  stats() {
    return this.#lanes.map(({socket, accepted, dropped}) => ({
      accepted,
      dropped,
      bufferedAmount: socket.bufferedAmount,
    }));
  }

  close() {
    if (this.#closed) return;
    this.#closed = true;
    for (const {socket} of this.#lanes) socket.close();
  }
}
