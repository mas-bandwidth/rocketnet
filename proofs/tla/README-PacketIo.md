# PacketIo

RocketNet. Copyright 2026 Más Bandwidth LLC. Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

The gateway's packet I/O (`gateway/core/packet_io.h`) shares two kinds of memory with the kernel: the buffers it receives into and the trains it sends from. A buffer or a train used again too early corrupts a packet and nothing reports it. `proofs/tla/PacketIoReceiveLayout.tla` and `proofs/tla/PacketIoSendLayout.tla` model both with the code's index arithmetic, and walks of the code are held to them event by event.

## Receive buffers

The kernel takes buffers from a ring of entries, fills one for each run of packets and posts a completion. The core hands the runs up as a batch and gives the batch back at the start of the next update. This is one channel: the sockets to the game server have a ring of their own and work the same, except that their runs wait in the core and not in the completion ring (`hand_up_runs`). In the model both are `cq`.

| `proofs/tla/PacketIoReceiveLayout.tla` | Code |
| --- | --- |
| `Entry`, `AddAll`, `brTail`, `entries` | `add_buffer` and `publish_buffers` in `gateway/core/packet_io.cpp` |
| `Begin`, `FirstBegin` | `packet_io_update` up to its system call: `release_batch`, `arm_receive` |
| `Take` | the rest of it: `take_completions` |
| `KernelReceive`, `KernelNoBuffers`, `KernelCancel` | the kernel. In a walk, `gateway/test/fake_kernel.h` |

`MC_PacketIoReceiveLayout_code4.cfg` (4 buffers, counters that wrap at 8, 7 runs) and `_code2.cfg` check that what the layer above reads does not change under it (`NoTornRead`), that a buffer is in one place (`BuffersKept`, `NoDoubleTake`), that every run is handed up once and in order (`InOrder`, `Accounted`), that the completion ring cannot overflow (`CompletionsFit`), and that a core that keeps updating hands up everything (`AllDelivered`).

## Trains

Slots of memory, a stack of the free ones and a queue of the committed ones. There are slots for every owner's share.

| `proofs/tla/PacketIoSendLayout.tla` | Code |
| --- | --- |
| `Begin`, `Commit`, `Abort` | `packet_io_begin`, `packet_io_commit`, `packet_io_abort` |
| `Stage` | `stage_sends` |
| `Take`, `Settle`, `FreeSettled` | `complete_send` for each answer, then `settle_sends` |
| `Writable` | the poll's completion in `take_completions` |
| `Old` | `drop_old`. The model may call any train at the front old |
| `inUse`, `Share` | `in_use`, `packet_io_player_trains` |

`MC_PacketIoSendLayout_code3.cfg` and `_code4.cfg` (3 slots of one owner, and 2 owners with 2 each; a socket that refuses any train it likes) check that no train leaves with another's bytes (`NoTornSend`), that a slot is in one place (`SlotsKept`), that the queue never runs over its front (`QueueFits`), that an owner under its share always finds a free slot, whatever the others hold (`SharesHeld`), and that every train leaves once, fails once or is still queued (`Accounted`, `NoneTwice`). `_order4.cfg` adds `InOrder` for a socket that stays full once it is full.

## Reversed

| Case | The rule it breaks |
| --- | --- |
| `MC_PacketIoReceiveLayout_early_NoTornRead.cfg` | the batch goes back as it is handed up: the kernel fills a buffer that is being read |
| `MC_PacketIoReceiveLayout_three_NoDoubleTake.cfg` | 3 buffers: the mask folds two entries into one. `packet_io_create` takes only powers of two |
| `MC_PacketIoSendLayout_stage_NoTornSend.cfg` | a slot is free as it is given to the kernel: the next train is written over one not yet sent |
| `MC_PacketIoSendLayout_answer_QueueFits.cfg` | a slot is free on its own answer, before its submission is settled. The first version of the code did this. `test_batch_between_answers` in `gateway/test/packet_io_test.cpp` is the same run |
| `MC_PacketIoSendLayout_drop_Accounted.cfg` | refused trains are not put back |
| `MC_PacketIoSendLayout_any_InOrder.cfg` | a socket that refuses one train and takes the next reorders them. The interface says so |

The cases named `Witness` show that the wraps, the empty ring and the kept trains are reached.

## Bound to the code

`gateway/test/trace_packet_io.sh` walks the code at random over the stand-in kernel (`gateway/test/packet_io_walk.cpp`) and has TLC follow each event through `proofs/tla/PacketIoReceiveLayoutTrace.tla` and `proofs/tla/PacketIoSendLayoutTrace.tla`, comparing every index, ring entry, stack place and buffer. Two wrong builds, one that gives a batch back early and one that frees a slot at staging, are stopped by TLC at their first wrong event, and fail the unit test.

## Not modelled

The real kernel (the socket test runs on it), several sockets on one channel, that a core which waits is woken when a full socket has room (`test_submission_limits` checks that it asks), failure of the ring, `packet_io_leave`, and memory ordering. A core shares memory with the kernel only, through one release store of the buffer tail and the ring's own indices.
