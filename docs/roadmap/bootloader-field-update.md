@page roadmap_bootloader_field Bootloader: signing, update protocol, provisioning

# Bootloader: signing, update protocol, provisioning

> Status: **design note, no code.** Written 2026-12-17 against `main` at 0.4.3.
> Companion to @ref roadmap_bootloader, which records the decisions already made
> and the measurements behind them. This page does not repeat them. It answers
> the open questions for putting the bootloader on the **Navix SM
> (STM32F401RE)** bench board and then on shipped units, and it is the protocol
> reference a host uploader is written against.

## 0. Where things stand

The bootloader is not greenfield. On `main` today:

| Piece | State |
|---|---|
| Partition map (`hal_bootmap.h`), per-image linker scripts | done; `app.ld` exists for the Navix SM, `stage1.ld`/`stage2.ld` only for the Nucleo |
| Ed25519 (Monocypher) over SHA-256, `tools/sign/navhal_sign` | done, vectors and Wycheproof on host |
| Stage-1 (verify stage-2, UART and CDC recovery), stage-2 (verify app, rollback floor, UART and CDC update) | done, validated on the Nucleo-F401RE and on the navixsm for CDC |
| Frame protocol (`boot/common/updater.h`) | done, version 1 |
| Boot block, crashloop counter, console sniffer | done |
| RDP1 provisioning (`tools/optionbytes.py`) and the RDP1 pass | done, measured |

What this work adds is the part that was never needed on the Nucleo: a Navix SM
build of all three images, a protocol that survives an interrupted transfer,
closing two holes found while writing this note (section 2), and the host side.
Section 8 lists the work in order.

Everything below is stated against the F401RE map: stage-1 `0x08000000`
(sectors 0-1), KV `0x08008000` (2-3), stage-2 `0x08010000` (4), app
`0x08020000` (5-7), 512 B header on stage-2 and app.

## 1. Signature scheme

**Ed25519 over a SHA-256 digest.** Unchanged from the roadmap; restated because
the host has to reproduce it.

```
header  (512 B, at the partition base), format version 2
  +0x00  magic       u32      0x3249484E ("NHI2" in a hex dump), little-endian
  +0x04  version     u32      monotonic
  +0x08  length      u32      body bytes after the header
  +0x0C  image_type  u16      1 stage-2, 2 app
  +0x0E  board_id    u16      1 nucleo_f401re, 2 navixsm_f401re; never 0
  +0x10  digest      u8[32]   SHA-256( header[0x00..0x10) || body )
  +0x30  sig         u8[64]   Ed25519( digest )
  +0x70  pad         0xFF to 0x200
body    (at +0x200)          vector table first; 512 B aligned for VTOR
```

* **What is signed:** magic, version, length, image type, board id and the whole body, through the
  digest. The signature covers the digest, not the message, which is what lets
  stage-1 hash a 384 KiB image from flash in place without buffering it.
* **Version and anti-rollback:** `version` is compared against a floor held in
  the KV store (key `0x21`). Stage-2 refuses an app below the floor at boot and
  on `VERIFY`. Stage-1 enforces no floor on stage-2 (see the roadmap: whatever
  could roll stage-2 back is the same thing that could rewrite the floor).
* **`length` is clamped to the partition before it bounds the hash.** Kept as is.

### 1.1 Two changes made before any unit ships

Both are cheap now (only bench boards exist, so there is no field to migrate)
and expensive after, because the header is the root of trust's input format.

**(a) Bind the image to what it is for (done, header format version 2).** The
version 1 signed prefix was magic, version and length. Nothing said "this is an app" or "this is for the Navix SM".
A signed app image is therefore accepted by stage-1 into the stage-2 partition
(it verifies; it then jumps to a vector table linked for `0x08020200` and
crashes), and an image signed for a Nucleo is accepted by a Navix SM. Neither is
a security hole, since the key holder signed both, but both are the kind of
operator error that bricks a bench board and wastes an afternoon. Version 2
extends the signed prefix with `image_type` (u16: 1 stage-2, 2 app) and
`board_id` (u16, allocated in `hal_bootmap.h`), and have the verifier reject a
mismatch. The header `magic` changed, so version 1 images fail closed: a board flashed with
version 1 images needs its stage-2 and app re-signed and reflashed over SWD (or
stage-1 recovery for stage-2). Only bench boards are affected.

**(b) Make the rollback floor tamper-proof (done, protocol v2).** See section 2.1.

### 1.2 Key custody

* **One Ed25519 keypair per trust domain, two domains:** a *development* key
  trusted by bench and dev units, and a *production* key trusted by shipped
  units. A development image must not be bootable on a production unit. The
  public key is baked into stage-1 and stage-2 at build time
  (`-DNAVHAL_BOOT_PUBKEY=<32-byte file>`, never a file in the tree).
* **The private keys are never in a repo, a room, a CI log or an agent's
  environment.** Where they live is the owner's decision. My recommendation:
  the production key offline (an encrypted USB key or a hardware token, with the
  sealed backup somewhere else), used by a person on a signing machine; the
  development key as a CI secret scoped to the firmware repo's release job,
  never to forks or pull-request builds.
* **Generating the keys is for ashu, not for an agent.** `navhal_sign --genkey`
  is the tool; I will not run it for a production key, and no key will pass
  through any room. I will use a throwaway key generated in a scratch directory
  for tests only, and say so each time.
* **Rotation is the weak point and should be decided now.** Stage-1 is
  write-protected and carries the key, so changing it on a shipped unit means
  lifting RDP1, which mass-erases. Options: (1) accept it (a fleet-wide key loss
  is a recall), (2) carry two public keys in stage-1 and accept either, so a
  second key can be brought into service and the first retired by shipping a
  stage-2 that refuses it. Option 2 costs 32 bytes and a loop. **Decision for
  ashu**, recommended: option 2, with the second slot filled with a key whose
  private half is sealed and unused.

## 2. Verify chain, and two holes found

```
reset
 stage-1  (WRP, no header, trusts K)     verify stage-2 against K
                                          fail  -> stage-1 loader (UART + CDC)
 stage-2  (signed by K, trusts K)         verify app against K and the floor
                                          fail  -> stage-2 loader (UART + CDC)
 app      (signed by K)
```

The same public key serves both stages, deliberately, so there is one answer to
"who may update this board". Stage-1 is the trust anchor and is never
signature-checked; it is protected by WRP and, at RDP1, by the fact that
reading or rewriting it needs a mass erase.

### 2.1 The `F` (set-floor) command is unauthenticated

`RECOVERY_CMD_FLOOR` in stage-2's loader sets the rollback floor to whatever the
host sends, with no signature. Anyone able to write to the console can:

* **raise it** to `0xFFFFFFFF`: every signed app is then refused by the floor
  check, on every boot and on `VERIFY`, and the board cannot be updated again. At
  RDP1 the only repair is a mass erase;
* **lower it** to 0: defeats anti-rollback, so an old, validly signed image with
  a known fault is accepted again.

Fix: remove `F` from the wire protocol. The floor is already an output of
stage-2 rather than an input where it matters: at boot, once an app has verified
and is not below the floor, stage-2 raises the floor to that app's version
(`boot/stage2/main.c`, "the floor advances to what is about to run"). `F` was
the only path that took a number from the host. With it gone the floor only ever
rises, and only to a version that carries a valid signature. A deliberate "lower
the floor" would be a signed, separate operation and is out of scope until a
need exists.

### 2.2 The loader trusts the host's offsets

`W` writes wherever the offset says within the partition, in any order, and the
only check on the final image is the signature. That is fine for integrity (a
bad image never boots) but it means a transfer cannot be resumed with any
confidence, which is section 4.

## 3. Boot and entry paths (summary)

Already built and not changed here: crashloop (three watchdog resets) goes to
stage-2's loader; a stage-2 that fails verification goes to stage-1's loader; the
console sniffer reboots into stage-2's loader (`HAL_BOOT_REQ_LOADER`) and into
stage-1's only for `HAL_BOOT_REQ_STAGE1`. Entry is an availability boundary, and
the vehicle disables it while armed (`hal_boot_entry_disable()`). CDC
enumeration (about 495 ms) is the largest single boot term and is bounded by a
window of roughly 750 ms; a board with nothing plugged in boots normally.

### 3.1 When the rollback floor rises

Stage-2 raises the floor to an app's version on the boot path, as soon as that app
has verified and is not below the floor, and **before** the app has shown it is
healthy (`boot/stage2/main.c`, "the floor advances to what is about to run"). That
is deliberate and this is the reason: the signature cannot tell a downgrade from
a rollback, only the floor can, and a floor that rose only after a healthy run
would leave a window in which an old, validly signed image with a known fault
could be flashed and booted again. The cost is that a signed new image that
crashloops has already locked out the previous version, so the way out of a bad
release is to sign and flash a fixed newer one, never to go back. That is a
release-process rule as much as a firmware one: **a version number is published
only after the image has been run on a bench unit.** Raising the floor after the
first healthy run instead would reverse that trade, and it is a policy choice for
the owner, not a code question; the code change is small if it is wanted.

### 3.2 What an application needs to ask for update mode

An application that wants to enter update mode from its own protocol (a NavLink
command, say) with no byte sequence involved needs:

1. `CONFIG_BOOT_BLOCK=y` (needs `CONFIG_DRV_RESET=y`). This compiles
   `hal_boot_request()`, `hal_boot_set_prepare()`, `hal_boot_entry_disable()` and
   the boot block, without the console matcher. `CONFIG_BOOT_SNIFFER=y` adds the
   matcher and selects it.
2. The boot block in RAM: **16 bytes at the very start of RAM**
   (`0x20000000` on the F401), in a `.noinit (NOLOAD)` output section placed first,
   at the same address in the app and in both loaders. A project linking with a
   NavHAL linker script (a board script, or `app.ld`, which includes
   `src/arch/armv7e-m/link/cortex-m4.ld`) already has it and needs nothing. A
   project with its **own** linker script must add, ahead of `.data` and `.bss`:

   ```
   .noinit (NOLOAD) : {
     . = ALIGN(8);
     _snoinit = .;
     KEEP(*(.noinit*))
     . = _snoinit + 16;
     . = ALIGN(8);
     _enoinit = .;
   } > RAM
   ```

   The section must start at the RAM origin, because the loaders and the app
   share it at a fixed address, and `.data`/`.bss` must start after it.
3. For a slot image, the vector table at `0x08020200` (flash origin of the app
   plus the 512-byte header), and VTOR written from the image's own table (the
   vaios change already does this), because a loader's `jump_to` sets VTOR and
   then the app's own start-up must not overwrite it with a hard-coded address.

The call is `hal_boot_request()`: it writes the request, recomputes the check word
and resets, after running the prepare hook if one is set. While armed, the app
calls `hal_boot_entry_disable()` and the request is refused with `HAL_ERR_BUSY`.

## 4. Update protocol, version 2

Version 1 is `boot/common/updater.h`: `'N' 'H' cmd len_lo len_hi payload[len]
crc32le`, CRC-32/MPEG-2 over cmd, length and payload, two-byte reply
`status code`. It works and a host can be written from that header. Its gaps for
a real uploader:

1. `INFO` returns only the protocol version, so a host cannot tell stage-1 from
   stage-2, which partition it would write, the board, or the sizes.
2. Resume is impossible: the host cannot ask how far a transfer got, and a power
   loss or USB glitch mid-write means restart from `ERASE`.
3. `F` is unauthenticated (section 2.1).
4. Replies carry no sequence, so a stale reply after a resync can be read as the
   answer to the next frame.

### 4.1 Framing (unchanged)

```
'N' 'H' | cmd u8 | len u16le | payload[len] | crc32 u32le
crc32 = CRC-32/MPEG-2 (poly 0x04C11DB7, init 0xFFFFFFFF, no reflect, no xorout)
        over cmd, len_lo, len_hi, payload
```

Same on UART (115200 8N1 on the board console) and USB CDC (the bytes are the
stream; CDC packet boundaries mean nothing). `len` up to 260. The loader
resynchronises on `'N' 'H'`, so a host that died mid-frame needs no reset.

### 4.2 Replies and commands, version 2

A reply is a frame, so a noisy line cannot hand the host half of one:

```
'N' 'H' | status u8 | code u8 | cmd u8 | len u16le | data[len] | crc32 u32le
crc32 = same function as 4.1, over status, code, cmd, len and data
```

`status` is `K` (ACK) or `N` (NAK); `code` is the error code on a NAK and, on the
INFO ACK, the protocol number; `cmd` echoes the command being answered, so a stale
reply read after a resync is recognisable; `data` is present only on an ACK.
A version 1 loader answers with a bare two bytes `status code`; a v2 host tells
the two apart because a v1 NAK code is never `'H'`, so the second byte decides
(`tools/recover.py` does this).

| cmd | name | request payload | ACK data |
|---|---|---|---|
| `I` | info | none | the 40-byte info block, 4.3 |
| `S` | status | none | 12 bytes, below |
| `E` | erase | none | none |
| `W` | write | `off u32le` + 1..256 data bytes | `next_off u32le` |
| `V` | verify | none | none |
| `R` | run | none | none; the board then resets |
| `F` | set floor | removed in v2 | `NAK` code `0x02` (unknown command) |

`S` data: `state u8, zero u8[3], next_off u32le, crc_so_far u32le`, where state is
`0` idle (this session has not erased), `1` erased and nothing written, `2`
writing. `crc_so_far` is CRC-32/MPEG-2 over the bytes accepted since the erase,
the same function as the frame CRC.

Error codes `0x00`-`0x09` are unchanged; new: `0x0A` ERR_ORDER (write offset is
not `next_off`). A wrong image type or board id is reported as `ERR_VERIFY`
(`0x06`) by `V` and `R`, like any other image the verifier refuses; a host that
wants to say why checks the image header against `INFO.board_id` and the stage
before it sends anything.

### 4.3 `INFO` data, 40 bytes, little-endian

```
 0  u8    stage            1 or 2: which loader answered
 1  u8    image state      0 empty or invalid, 1 valid, 2 valid but below the floor
 2  u16   board id         0 = not enforced (header v2 will set it)
 4  u32   target base      partition this loader writes
 8  u32   target size
12  u32   target max body  largest body, header already off
16  u32   loader version   NAVHAL_VERSION of this loader image
20  u32   installed version  header version; 0 when the image state is 0
24  u32   rollback floor   0 from stage-1, which enforces none
28  u8[8] key fingerprint  first 8 bytes of SHA-256 of the embedded public key
36  u16   max chunk        256
38  u16   reserved         0
```

The protocol number rides in the reply's `code` byte (2), so a host reads it
before it has parsed anything else. `INFO` and `S` always answer, including with
an invalid image in the target partition; `E`, `W`, `V` and `R` are always
allowed in a loader, with `R` refusing only a partition that does not verify.

### 4.4 Chunking, ordering, resume

* **Chunk size 256 bytes**, matching the word-programming path and fitting a
  64-byte CDC packet stream with no assumption about packet boundaries.
* **Writes are strictly sequential.** `W` must carry `off == next_off`. The
  loader tracks `next_off`, advances it on each good write, and refuses any
  other offset with `ERR_ORDER`. This replaces "any offset in range".
* **Resume:** after any fault the host sends `S`. If `state` is "writing" and
  `next_off` is non-zero, the host continues from `next_off` without erasing.
  The loader also keeps a running CRC over what it has accepted
  (`crc_so_far`), so the host can confirm the loader's idea of the prefix
  matches its own before continuing, and restarts from `E` if it does not.
* **Erase is explicit and whole-partition**, as today. A 384 KiB app is three
  sector erases of up to roughly 2 s each, the watchdog is kicked inside the
  erase, and the host's timeout for `E` must be at least 8 s.
* **Per-frame timeout:** the loader gives up on a half-received frame after 2 s
  and resynchronises; the host retries a frame up to 3 times before `S`.
* **Verify before run:** `V` runs the same verifier the boot path uses;
  `R` re-runs it and refuses (`ERR_VERIFY`) rather than reset into an image it
  already knows will not boot.

### 4.5 Power-loss story

The design is a single slot, so there is a window with no bootable app by
construction; the answer is that every state is recoverable without a debugger.

| Cut during | Result | Recovery |
|---|---|---|
| app erase | partition partly erased, app fails verify | stage-2 boots into its loader; host restarts from `E` |
| app write | partial image, fails verify | same; host may resume from `S` |
| `R` / reset | image already verified | boots normally |
| floor update (KV write) | KV compaction is two-sector with a valid-record rule | floor is the old or the new value, never garbage |
| stage-2 erase/write (via stage-1 loader) | stage-2 fails verify | stage-1 stays in its loader on every boot until a good stage-2 is written; UART or CDC |
| stage-1 | never written in the field | n/a, WRP; rewrite is SWD-only |

The invariant: **stage-1 is never modified after provisioning, and everything
above it is replaceable while the board is held in a loader that is itself
verified-or-WRP.** This was exercised on the Nucleo for the stage-2 and app
cases; the "power cut mid-erase and mid-program" rows are in the RDP1 matrix and
must be re-run on the Navix SM bench board before this is called done. The rows
now exist as code: `tools/boot_matrix.py --board navixsm_f401re --cdc` runs the
refusal rows and then the update rows (upload over UART and CDC, resume after a
dropped link, a reset in the middle of the erase and of the write, and the same
with the power cut when `--power-cycle-cmd` names something that can cut it), and
prints the erase, per-chunk write, verify and reset-to-INFO times. Its flow is
tested against the simulated loader; the results on the bench board are not in
yet. The Navix SM bench board has a bare ST-LINK/V2 dongle (no virtual COM port)
and no USB-serial adapter on the loader UART, so `--no-uart` reads each row from
SWD and USB instead (VTOR says the app is running, the USB product string says
which loader is up, and the INFO block's image state says "below the floor") and
runs the update rows over CDC only. The UART rows are **not run: they need a
USB-serial adapter on the loader UART**, and the power-cut rows need a relay;
both are hardware the bench does not have.

The first `--no-uart` run on that bench read `VTOR = 0x1FFF0000` (the ST ROM
bootloader) on every row: openocd's reset through the legacy HLA driver, with no NRST
wire on the dongle, lands in the system bootloader, while a software reset
(`st-flash --connect-under-reset reset`) boots the chain correctly. The script
therefore flashes without resetting and resets by a chosen method: `--reset-mode
sysresetreq` (a SYSRESETREQ written over SWD), or `--reset-cmd` for any shell
command, with `--openocd-cmd 'reset_config none'` for commands openocd should run
before `init`. Which of these works on that probe is not yet known.

### 4.6 What a host does, in order

```
open port -> I                              (stage, board, installed, floor)
refuse if board_id != image.board_id or image.version < floor or type != target
E          (timeout >= 8 s)
loop: W off=next_off, 256 B                  (ACK carries next_off; on fault: S)
V
R                                            (board resets; wait, re-enumerate, I)
```

To enter a loader from a running app, send the sniffer sequence on the console
(8 bytes, see `hal_boot.h`); stage-1's loader is entered by `HAL_BOOT_REQ_STAGE1`
or by a stage-2 that fails verify and is not reachable from the app by
sniffing.

## 5. SWD path: what a fresh board needs

Required at **RDP0** (the board comes blank or with the flat image), in this
order. This is the existing flow, made one command:

1. Mass erase, to a known state.
2. Program **stage-1** raw at `0x08000000` (no header, carries the public key).
3. Program **stage-2** signed image at `0x08010000`.
4. Program the **app** signed image at `0x08020000`.
5. Leave the KV sectors (2-3) blank; stage-2 treats an absent floor as 0.
6. Provision (`tools/optionbytes.py`, reversible): WRP on sectors 0-1, BOR level
   3, then RDP Level 1 **last**. The tool refuses RDP Level 2. Bench boards
   stay at RDP0.
7. Power-cycle (an RDP1 unit needs a power-on reset, not an SWD reset), then
   check `stage1:`/`stage2:` banner lines on the console and a CDC `INFO`.

The probe is addressed by USB location, not serial (existing lesson). A
debugger must not be attached to an RDP1 unit: it halts the core.

`tools/provision.py` does steps 1-6 against one board from three inputs
(stage-1 raw, signed stage-2, signed app) and `provision.py check --port` does
step 7 after the power cycle that only a person can do. It takes the **public**
key only; signing happens elsewhere. Before it touches the board it checks that
the key is in the stage-1 binary and in the stage-2 body exactly once, that both
images verify against it, carry the right image type and are for `--board`, and
that `--domain dev|prod` fits `--unit bench|production` (a development key on a
production unit, or a production key on a bench unit, is refused). Nothing runs
without `--commit`, and RDP1 is always the last step. Boot defconfig and linker
scripts for the Navix SM are in (sections 6, 8).

## 6. Recovery when an image is bad

| Symptom | Cause | Path back, no debugger |
|---|---|---|
| App will not verify | bad/partial update | stage-2 loader (UART or CDC); re-flash app |
| App crashes after boot, 3 watchdog resets | bad but signed app | stage-2 loader; flash the previous signed app (above the floor) |
| App refused by floor | rolled back | flash an image with `version >= floor` |
| Stage-2 will not verify | bad/partial stage-2 write | stage-1 loader; write stage-2 |
| Stage-1 damaged | cannot happen in the field (WRP) | RDP1: lift (mass erase) and re-provision over SWD |
| Floor raised too far | `F` abuse (closed by 2.1) | KV erase = mass erase at RDP1 |

A unit with USB only and no UART is recoverable over CDC at both stages; a
unit with a UART only is recoverable over UART at both. Neither needs BOOT0 or
the ROM DFU, and at RDP1 the ROM DFU cannot read flash anyway.

## 7. Host tooling

Three pieces, in `tools/` here, so the repo that owns the format owns the
tools. the Navigator Firmware page and uploader are built against section
4 and `tools/boot_host/` (below), not against Rust re-derivations of the header.

1. **`navhal_sign`** (exists): `--genkey`, `--partition stage2|app --board
   nucleo_f401re|navixsm_f401re --key --version N --in body.bin --out
   image.bin`.
2. **`navhal_boot` host library + CLI** (`tools/boot_host/navhal_boot.py`, with
   shared vectors in `tests/vectors/boot/` and a simulated-loader test suite in
   `tests/boot_host/`): `info`, `upload
   <image>` (steps in 4.6, with resume), `verify`, `run`, and `enter` (send the
   sniffer sequence). Transport-agnostic: serial port path or a CDC device. This
   is the reference implementation of the protocol and doubles as the test
   harness; Navigator ports or wraps it.
3. **`tools/provision.py`** (new): section 5.

The signed header format and the protocol are the contract. A conformance test
sends the CRC and framing test vectors from section 4.1 and a good/bad image
pair, and is shared with the uploader.

The signing step and the key never run in the same place as the uploader: the
uploader only ever sees signed images.

## 8. Work, in reviewable pieces

Matches the agreed order: slot app first, storage second, bootloader third.
This work starts only when the app boots from a slot on the bench board (vayu,
step 1).

1. **Navix SM build of the chain:** `stage1.ld`, `stage2.ld`, a `boot_` defconfig,
   board console/CDC wiring; chain boots on the bench board at RDP0. (PR 1.)
2. **Protocol v2** (INFO, S, sequential W, no F, framed replies) plus the floor
   moved into stage-2's boot path (2.1), with host tests for the framing,
   resume and the floor. (PR 2.)
3. **Header v2** (image type + board id), signer, verifier, roundtrip. Ships
   with PR 2 or straight after it, before any non-bench unit. (PR 3.)
4. **`navhal_boot` host CLI and library** and the conformance vectors. This is
   what the Navigator host side is unblocked by, so the **protocol section of this
   page is the early spec**; PR 4 follows PR 2. (PR 4.)
5. **`tools/provision.py`** and the two-key (dev/prod) refusal. (PR 5.)
6. **Navix SM matrix on hardware:** every row of the roadmap's matrix, the
   power-cut rows included, over UART and CDC, at RDP0, then one RDP1 pass.
   (PR 6, results in the PR.)

Field migration of boards already running the flat image is last and is a
separate note.

## 9. Open decisions for ashu

1. **Two public keys in stage-1** (rotation path, 1.2). Recommended: yes.
2. **Header v2 now** (1.1a). Recommended: yes, before any shipped unit.
3. **Where the production key lives and who signs.** Recommended: offline, by a
   person; the development key as a CI secret on the release job only.
4. **Remove `F` from the protocol** (2.1). Recommended: yes, nothing in this
   repo depends on it.

Items 1 and 3 are for him; none of them blocks PR 1.

## 10. Host-side answers (Navigator host-side questions)

1. **INFO** is widened as in 4.3 (stage, board, partition base/size/max body,
   proto, loader version, installed state/version, floor, key fingerprint).
2. **Resume** is in: `S` returns `next_off` and a running CRC; resume means
   "continue from `next_off`", falling back to erase and restart if the CRC
   differs. A loader that has reset has lost `next_off`: resume works across
   a USB or serial hiccup, not across a power cycle, where the answer is erase
   and restart (the partition is partly written and fails verify).
3. **Timing.** Strictly stop-and-wait, one frame then one reply, v1 and v2.
   Known: app erase is up to about 2 s per 128 KiB sector, three sectors, so
   set the `E` timeout to 8 s or more; a 384 KiB app hash is 371 ms and the
   Ed25519 verify 29 ms, so `V` is about 0.4 s for a full app and `R` the same
   plus the reset. **Not yet measured:** per-chunk write time and the reset to
   re-enumeration time; PR 6 measures them on the Navix SM and I will publish
   the numbers here. Until then use generous timeouts (2 s per `W`). The
   chunk stays 256 bytes in v2; `INFO.max_chunk` is advertised so a later
   version can raise it without a host change. No pipelining: the loader has
   one static 260-byte payload buffer and no flow control beyond the ack. At
   115200 baud 384 KiB is about 34 s of wire time plus ack round trips; over
   CDC it is far faster, so CDC is the normal path.
4. **Entering update mode.** From the app, the console sniffer sequence
   (`hal_boot_seq`, 8 distinct bytes, defined in `src/` and readable from
   `include/common/hal_boot.h`) sent on UART or CDC, with no framing or gap
   rules: it matches byte by byte and is immune to fragmentation. The app must
   have the sniffer enabled and wired (`CONFIG_BOOT_SNIFFER`). A NavLink "enter
   update mode" command is a good idea but it belongs to the app's protocol (the
   flight firmware), which calls `hal_boot_request()`. Arming policy is on the
   device: `hal_boot_entry_disable()` while armed, and the device is the
   authority; Navigator refusing as well is courtesy only.
5. **Re-enumeration.** Today every stage and the app present the same USB
   identity (VID `0x0483`, PID `0x5740`, product "NavHAL USB CDC"), so a host
   cannot tell update mode from the app by descriptor. Proposed change in PR 1: a
   distinct `iProduct` per stage ("NavHAL Loader 1", "NavHAL Loader 2") and a
   per-unit `iSerialNumber` from the device unique ID, so the host matches "the
   same board, now in update mode" by serial. Baud is 115200 in stage-1,
   stage-2 and the app console, so it matches.
6. **Bad image:** yes, as in 4.3.
7. **Host key:** a public key is not a secret, so a file or bundled key is fine.
   Host verification is advisory; `V` on the device stays the final word. The
   host should compare its key's fingerprint with `INFO.key_fp`.
8. **`F`:** removed in v2 (2.1). Do not expose it; v1 devices still have it.
9. **SWD:** document only from the Firmware page; `tools/provision.py` owns
   it and is a bench/factory tool, not something an end-user app calls.
10. **CLI:** one reference implementation in this repo (`navhal_boot`, 7.2),
    which the Navigator library is tested against with the shared vectors.
    `tools/recover.py` is the v1 ancestor and is replaced by it. Navigator
    may carry its own uploader as long as it passes the conformance vectors.
    `recover.py`'s error table stops at `0x07`; the codes `0x08` ROLLBACK and
    `0x09` STORE, and v2's `0x0A`, are in section 4.2.
