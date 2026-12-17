# Changelog

Releases before 0.5.0 are described in their GitHub release notes.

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
