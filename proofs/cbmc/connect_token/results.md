# Connect-token readers: ESBMC 8.5 results

**A run at the current sizes is owed.** Connect token version 3 (v1.4.0)
replaced the signed, sealed-box token with one sealed by XChaCha20-Poly1305
under the server key: token 312 bytes, connect data 248, sealed block 152,
private block 136, with the server key id, the token nonce and a 7-byte zero
pad in the connect data. The harnesses moved with it:

- `harness_read_connect_token`: the three fields (connect data, then the two
  clear keys) at their offsets, the last ending at the token's end; unwind 249.
- `harness_read_connect_data` (was `harness_read_signed_connect_data`): every
  field at its offset, the server key id and token nonce among them, the pad
  skipped, the sealed block ending at the connect data's end; unwind 153.
- `harness_connect_data_pad_is_zero` (new): the pad check reads only the pad
  and answers exactly whether it is zero; unwind 8.
- `harness_read_connect_token_private`: client id, the two keys and the user
  data, ending exactly at the block's end; unwind 65.
- `harness_open_connect_token` (was `harness_open_connect_token_private`): the
  open model checks the sealed block, the token nonce and the associated data
  (connect data bytes 0 to 71) at their offsets and lengths, and the output
  length; unwind 137.
- `harness_connect_token_identifier`: the hash of the 248-byte connect data;
  unwind 17.

Removed, with their subject: `harness_verify_signed_connect_data` (the token
carries no signature) and `harness_private_consistent` (the private block no
longer repeats the protocol id and expire; the open model's associated-data
assertions now carry that property, every public field bound to the seal).
ESBMC has not been run at these bounds; the table below records the version 2
sizes and counts nothing for this tree. The run that discharges it:

    make -C proofs/cbmc proofs-connect_token

The results below are for token version 2, before the 2026-11-25 user data change.

The nightly target includes the actual `sdk/rocketnet_connect_token.cpp` through
`proof_connect_token.cpp`. The shared `../esbmc_shim.h` models the CBMC-style
assume/assert/extent/nondeterministic-write calls. Libsodium calls are modeled
at their documented buffer lengths; libsodium itself is not verified. Each
input array is exactly its documented size: token 768 bytes, signed data 576
bytes, private data 384 bytes, signature 64 bytes, and key 32 bytes.

The target uses `--std c++17 --z3 --overflow-check` with ESBMC's default
pointer, bounds and divide-by-zero checks, `-DROCKETNET_ESBMC -DNDEBUG`,
a 30-minute wall timeout and 8 GiB address-space cap per harness. The
field-copy paths use unwind 577, 433, and 257 respectively to cover ESBMC's
byte-copy library model; the verifier and consistency paths use 1, the
identifier hash-output model 17, and the private-block open model 385 to
cover the shim's nondeterministic byte-write loop.

| Harness | Bound | Unwind | Proved | Refuted | Timed out | Other/unproved |
| --- | --- | ---: | ---: | ---: | ---: | --- |
| `harness_read_connect_token` | 768-byte symbolic token | 577 | 25/25 | 0 | 0 | 0 |
| `harness_read_signed_connect_data` | 576-byte symbolic signed block | 433 | 88/88 | 0 | 0 | 0 |
| `harness_read_connect_token_private` | 384-byte symbolic private block | 257 | 61/61 | 0 | 0 | 0 |
| `harness_verify_signed_connect_data` | 576-byte signed block, 64-byte signature, 32-byte key | 1 | 14/14 | 0 | 0 | 0 |
| `harness_open_connect_token_private` | 576-byte signed block, 432-byte sealed block, 384-byte output | 385 | 63/63 | 0 | 0 | 0 |
| `harness_private_consistent` | symbolic private fields and 576-byte signed block | 1 | 36/36 | 0 | 0 | 0 |
| `harness_connect_token_identifier` | 576-byte signed block, 16-byte identifier output | 17 | 10/10 | 0 | 0 | 0 |

All seven ESBMC 8.5.0 runs ended `VERIFICATION SUCCESSFUL` at the full listed
array bounds: 297/297 checked properties passed, with zero refuted, timed out,
or otherwise unproved. Counts as of 2026-11-14 (aws-mut-3, ESBMC 8.5.0 x86_64
release build, `make -C proofs/cbmc proofs-connect_token`, 53.7 s): the verify
and open harnesses gained their tally accessor and the `sodium_is_zero` model.
Without the accessor's body ESBMC failed the tally increment at
`sdk/rocketnet_connect_token.cpp:431` as a dereference (nightly run
43543134012); without the model a pad read one byte past the private block
verified. The earlier 289/289 record's raw output is saved in the allocated
Linux gate job's `evidence/harness_*.log`; its make summary is
`evidence/make-connect-token-r3.log`.
Each run used one CPU at nice 19; the target applied `timeout 1800s` and
`prlimit --as=8589934592` separately to each ESBMC invocation. No reduced
buffer bound was used.

The existing per-commit `make -C proofs/cbmc` target also exited 0 on this
tree. It ran its original CBMC leaves only; the new reader remains
nightly-only.

The first trial with unwind 1 failed only an unwinding assertion in ESBMC's
byte-copy model (`/esbmc-vfs/libc/library/string.c:284`), not in RocketNet.
Raising that harness to 577 discharged it. The carried prior-attempt CBMC
5.95.1 results remain historical and are not counted as ESBMC evidence.
