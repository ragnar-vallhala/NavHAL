# Changelog

Releases before 0.5.0 are described in their GitHub release notes.

## 0.5.1

A security fix for stage-2 (read the first item), and a fix for the key-value store
(`hal_flash_*`), which the 0.5.0 notes listed as not power-fail safe.
`hal_boot_rollback_floor` is added; `HAL_API_VERSION` stays 1.

### Security

* **Stage-2 could have its stack overrun through the key-value store.** The
  bootloader read the rollback floor (key `0x21`) with `hal_flash_read` into a
  4-byte buffer, but that call has no capacity argument and copies the whole
  stored value, up to 255 bytes. The store does not enforce who owns a key, so
  anything able to write the store (an application, for one) could leave a long
  value at `0x21` and overrun stage-2's stack at the next boot, **before any
  signature is checked**. Not demonstrated as code execution, but treat it as a
  way past secure boot. **Affected: the stage-2 of every 0.5.0 build** (earlier
  loaders were not checked). **Fix: rebuild and reflash stage-2 from 0.5.1**; the
  application-side reader, `hal_boot_rollback_floor`, is also added, with the same
  fix. A bench or fleet unit running a 0.5.0 stage-2 stays exposed until stage-2 is
  replaced, and stage-2 is replaced by a signed update through stage-1.

### Fixed

* **The store survives a power cut at any step.** A save, a delete and a
  compaction are ordered so that a cut leaves every key either at the value it had
  or at the value being written, and no other key lost or changed. A record is
  written without being valid and becomes valid in its last step; the record it
  replaces is deleted only afterwards, and a lookup takes the newest of two;
  compaction seals its copy (length and Fletcher-16 checksum) before it erases the
  original, and the next call into the store finishes or discards an interrupted
  one. **The on-flash format is unchanged**: flash written by earlier versions
  reads correctly; flash written by this one reads correctly with earlier versions
  except in the window after a cut that left two valid records of one key, where
  they return the older.
* **A 255-byte value always read back corrupt** (this predates 0.5.0): the padding
  to an even length wrapped to zero in a `uint8_t` and nothing was written.
* **A copy larger than 64 KiB** could not be recovered after a cut (its sealed
  length was 16 bits).
* **The flash controller is no longer written while it is busy.** A wait that
  timed out was ignored, and the code then cleared the erase bit and locked the
  controller mid-erase. Erase and program now stop without touching `FLASH_CR` and
  report a timeout. The busy budget was also too short for a 256 KiB sector on the
  STM32F7 at 216 MHz (up to ~2.6 s), and is now ten times longer.
* **Cortex-M7:** each program and erase drops the L1 data-cache lines it changes,
  so the store reads back what it wrote when the D-cache is on.

### Changed

* `hal_flash_erase()` now returns the controller's fault (`HAL_ERR_TIMEOUT`)
  instead of always `HAL_OK`.
* `hal_flash_read()` documents that `HAL_ERR` with `*size == 0` means the key is
  absent and `HAL_ERR` with `*size > 0` means a record was found and its CRC
  failed. The key ranges are documented in `hal_flash.h`: 0x00-0x1F reserved,
  0x20-0x2F NavHAL (0x21 is the bootloader's rollback floor), 0x30-0xFF the
  application.
* Recovery of an interrupted compaction runs at the start of every store
  operation, reads included, so the first read or save after a power cut can erase
  up to two sectors and stall for that long. Do one store operation at start-up,
  with nothing armed.

### Known limits

* **This has not run on real silicon.** The evidence is a host test that cuts the
  power at every flash program and erase of each operation (three ways each, plus
  an interrupted-erase case and a second cut inside the recovery) and the STM32F4
  Renode job. It has run on neither a real STM32F4 nor a real STM32F7.
* The STM32F767 Renode platform does not model the flash controller, so the two
  store tests skip on that job (`tools/renode/stm32f767zi.repl` says so).
* The bootloader-chain limits listed under 0.5.0 still stand.

## 0.5.0

The signed-bootloader work, from the design note in
`docs/roadmap/bootloader-field-update.md`. Everything below is the bootloader
chain, its tools and one USB change; no other driver changed.

### Changed: read this before upgrading

* **The USB CDC serial number changed.** Every STM32F4 CDC device used to report
  the fixed string `NAVHAL-0001`; it now reports `NH-` followed by 24 hex digits
  of the chip's unique id (UID at `0x1FFF7A10`), so two boards no longer look
  alike to a host. Anything that matched `NAVHAL-0001` (udev rules, scripts,
  a device list) has to match the new form or the product string.
* **The loader protocol is version 2, and the `F` (set rollback floor) command is
  gone.** It was unauthenticated: anyone with console access could lock out
  updates or defeat rollback protection. `F` now answers `NAK 0x02`. The floor
  is raised only by stage-2, to the version of an image it has verified.
  Replies are framed (`N H status code cmd len crc32 data`) and carry an echo of
  the command; a version 1 loader's bare two-byte reply is detected by
  `tools/boot_host/navhal_boot.py`. Resume survives a link hiccup, not a power
  cycle.
* **Image header version 2.** The signed prefix now includes the image type
  (stage-2 or app) and a board id, so an app cannot be loaded as a stage-2 and an
  image for one board is refused by another. The magic changed to `0x3249484E`,
  so version 1 images fail closed: re-sign and reflash bench boards.
  `navhal_sign` now requires `--board nucleo_f401re|navixsm_f401re`.

### Added

* `CONFIG_BOOT_BLOCK`: the 16-byte boot block and `hal_boot_request()` without the
  console byte-sequence watcher. `CONFIG_BOOT_SNIFFER` selects it and adds the
  watcher. See the note, section 3.2, for what an application needs (the
  `.noinit` section at the start of RAM).
* `hal_usb_cdc_set_product()`: set the USB product string before init. The
  loaders use it to announce themselves as `NavHAL Loader 1` and
  `NavHAL Loader 2`.
* The NAVIXSM-F401RE loader chain: boot defconfig and linker scripts for
  stage-1 and stage-2.
* `tools/boot_host/navhal_boot.py`, a reference host uploader for loader
  protocol 2 (UART or CDC), with shared test vectors in `tests/vectors/boot/`
  and a simulated loader in `tests/boot_host/`.
* `tools/provision.py`: blank board to provisioned over SWD, public key only,
  with a dev/prod key-domain check. Not yet run on a board.
* `tools/boot_matrix.py` rows for header v2 and the field-update path, and a
  `--no-uart` mode for benches without a console serial adapter. Not yet run
  on a board.

### Fixed

* `hal_usb_cdc_set_product()` refuses a too-long name without changing the
  current one.

### Known limits

* The bootloader chain has been run on the Navix SM bench board as far as
  stage-1, stage-2 and an app slot image booting from a throwaway key. The
  update-over-UART/CDC, resume and reset-during-write rows have not run on a
  board yet; the power-cut rows need a relay the bench does not have.
* The key-value store (`hal_flash_*`) is not power-fail safe: a power cut while a
  value is being replaced can lose that value, and a cut during compaction can
  lose others. Do not rely on it for data that must survive a power cut; a fix
  is planned.
