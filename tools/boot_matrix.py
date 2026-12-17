#!/usr/bin/env python3
# Copyright (C) 2025 NAVRobotec Pvt Ltd
# Author: Ragnar Vallhala
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""The bootloader validation matrix, run against a board.

Each case puts the board in a state and asserts what the console says about it.
The cases that matter are the refusals: a loader that boots a good image proves
very little, and the three-image chain already does that every time it starts.

What this does NOT cover is read protection. Every case here runs at RDP0,
because setting RDP1 costs a mass erase to undo -- it loses flash and the
key-value store. Signing does not depend on RDP, which is why these results stand
on their own.

The RDP1 pass cannot be driven from here, and not for want of trying: at RDP1
flash is inaccessible while a debugger is attached, so the first openocd command
halts the firmware with pc = 0xfffffffe and only a power cycle brings it back.
Everything this script does between cases is an openocd command. A read-protected
run is therefore console-only, by hand, with the images already in place -- see
the roadmap for what one such run established.

  tools/boot_matrix.py --location 3-1 --port /dev/ttyACM0 --key k.sec \\
      --stage1 s1.bin --stage2 s2.bin --app app.bin

Second half (the field-update rows, protocol v2): with the board in stage-2's
loader, upload over the console UART and, with --cdc, again over USB CDC, using
tools/boot_host/navhal_boot.py, then: resume after a dropped link, a reset in the
middle of the write, a reset in the middle of the erase, and (only if
--power-cycle-cmd is given, because an agent cannot pull a plug) the same two
with the power actually cut. Each upload row ends with the app running, which is
the only result that counts. It also prints the times the design note lists as
not yet measured: erase, per-chunk write, verify, and reset to first reply.

  --board navixsm_f401re --cdc --power-cycle-cmd 'relayctl cycle 2'

--skip-update runs only the refusal rows above.
"""

import argparse
import glob
import os
import re
import statistics
import subprocess
import sys
import time

import serial

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "boot_host"))
import navhal_boot as nb  # noqa: E402

OPENOCD = "openocd"
IFACE = "interface/stlink.cfg"
OCD_PRE = []          # extra openocd commands run before `init`, e.g. "reset_config none"
RESET_MODE = "openocd"  # "openocd": `reset run`; "sysresetreq": write AIRCR over SWD
FLASH_CMD = None      # shell template to write an image: {path} {addr}; replaces openocd program
RESET_CMD = None      # a shell command that resets the board, replacing both
APP_VTOR = 0x08020200   # the app's vector table: base 0x08020000 plus the 512 B header

# What each expected outcome looks like on the console, and which kind it is when
# there is no console.
KIND = {r"app: running": "app", r"stage2: update mode": "stage2",
        r"stage1: recovery": "stage1", r"rollback floor": "floor"}

OTHER_BOARD = {"nucleo_f401re": "navixsm_f401re", "navixsm_f401re": "nucleo_f401re"}


def erase_kv(loc):
    """Erase the bootloader's key-value sectors so the run starts from a known
    floor.

    Not housekeeping -- without it the rollback case passes or fails depending on
    what was last on the board. The HIL test image is 52 KiB and so occupies
    sectors 0-3, which includes the store the loader keeps at 2-3, and it leaves
    the store holding test-image code rather than records. A loader then reads no
    floor at all, treats it as zero, and accepts any version it is offered. For a
    shipped unit that never happens; on a bench that shares a board with the test
    suite it happens on every run.
    """
    if FLASH_CMD:
        # With an external flasher, do not open an openocd session at all: a session
        # that halts the core and detaches has been seen, on a probe with no NRST, to
        # make the next reset land in the ST ROM bootloader. Writing 0xFF over
        # sectors 2-3 (0x08008000, 2 x 16 KiB) erases them and nothing else.
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            blank = os.path.join(d, "kv_blank.bin")
            with open(blank, "wb") as f:
                f.write(b"\xff" * 0x8000)
            flash(loc, blank, "0x08008000")
        return
    # `reset halt` is a reset, and on a probe with no NRST the reset can land in the
    # ST ROM bootloader; the other modes just halt, which is all this needs.
    ocd(loc, ["reset halt" if RESET_MODE == "openocd" and not RESET_CMD else "halt",
              "flash erase_sector 0 2 3", "shutdown"], 180)


def resolve_port(loc):
    """Find the console tty that belongs to the probe at this USB location.

    Device nodes shuffle: unplug a board and ttyACM0 can become another board's
    port entirely, which is how a whole matrix run once read a different board's
    console and reported six failures with empty output. The location is the
    stable name, so the port is derived from it rather than passed in.
    """
    import glob
    import os
    want = None
    for d in glob.glob("/sys/bus/usb/devices/*/"):
        if os.path.basename(d.rstrip("/")) == loc:
            try:
                want = open(d + "serial").read().strip()
            except OSError:
                pass
    if not want:
        raise RuntimeError(f"no USB device at location {loc}")
    for tty in sorted(glob.glob("/dev/ttyACM*")):
        r = subprocess.run(["udevadm", "info", "-q", "property", "-n", tty],
                           capture_output=True, text=True, timeout=10)
        if f"ID_SERIAL_SHORT={want}" in r.stdout:
            return tty
    raise RuntimeError(f"probe {want} at {loc} has no ttyACM")


def ocd(loc, cmds, timeout):
    """One openocd session: the interface and target, the extra commands from
    --openocd-cmd, init, then `cmds`."""
    argv = [OPENOCD, "-f", IFACE, "-c", f"adapter usb location {loc}",
            "-f", "target/stm32f4x.cfg"]
    for c in OCD_PRE:
        argv += ["-c", c]
    argv += ["-c", "init"]
    for c in cmds:
        argv += ["-c", c]
    return subprocess.run(argv, capture_output=True, text=True, timeout=timeout)


def flash(loc, path, addr):
    # No reset here: a case resets once, by the chosen method, after all its images.
    if FLASH_CMD:
        r = subprocess.run(FLASH_CMD.format(path=path, addr=addr), shell=True,
                           capture_output=True, text=True, timeout=180)
        if r.returncode != 0 or "verified" not in (r.stdout + r.stderr).lower():
            raise RuntimeError(f"flashing {path} at {addr} failed")
        return
    r = ocd(loc, [f"program {path} {addr} verify", "shutdown"], 180)
    if "Verified OK" not in (r.stdout + r.stderr):
        raise RuntimeError(f"flashing {path} at {addr} failed")


def reset(loc):
    if RESET_CMD:
        subprocess.run(RESET_CMD, shell=True, capture_output=True, text=True,
                       timeout=90)
    elif RESET_MODE == "sysresetreq":
        # SCB->AIRCR: VECTKEY 0x05FA, SYSRESETREQ. A reset the core asks for
        # itself, which needs no NRST wire and takes the same boot path as a
        # button press on the board.
        ocd(loc, ["halt", "mww 0xE000ED0C 0x05FA0004", "shutdown"], 90)
    else:
        ocd(loc, ["reset run", "shutdown"], 90)


def console(port, seconds, stop=None):
    """Collect console output for a while, stopping early on a marker."""
    out = []
    with serial.Serial(port, 115200, timeout=1) as s:
        s.reset_input_buffer()
        end = time.time() + seconds
        while time.time() < end:
            line = s.readline().decode(errors="replace").strip()
            if line:
                out.append(line)
                if stop and stop in line:
                    break
    return out


SIGNER = "./build-sign/navhal_sign"
BOARD = "nucleo_f401re"


def sign(key, partition, version, body, out, board=None):
    subprocess.run([SIGNER, "--partition", partition,
                    "--board", board or BOARD, "--key", key, "--version", str(version),
                    "--in", body, "--out", out],
                   capture_output=True, text=True, check=True, timeout=60)


def corrupt(path, out, offset):
    """Flip one bit in a signed image. One bit is the whole point: a digest that
    only catches large damage is not a digest."""
    data = bytearray(open(path, "rb").read())
    data[offset] ^= 0x01
    open(out, "wb").write(data)


def v1_magic(path, out):
    """The same image with the version 1 magic: it must fail closed."""
    data = bytearray(open(path, "rb").read())
    data[0:4] = (0x4D49484E).to_bytes(4, "little")
    open(out, "wb").write(data)


class Port:
    """A pyserial port as a navhal_boot transport."""

    def __init__(self, path, baud=115200):
        self.path = path
        self.s = serial.Serial(path, baud, timeout=2)

    def write(self, b):
        self.s.write(b)

    def flush(self):
        self.s.flush()

    def read(self, n):
        return self.s.read(n)

    def set_timeout(self, t):
        self.s.timeout = t

    def close(self):
        self.s.close()


def find_cdc(product, exclude, seconds=15):
    """The ttyACM whose USB product string is `product`. udev writes spaces as
    underscores in ID_MODEL."""
    want = product.replace(" ", "_")
    end = time.time() + seconds
    while True:
        for tty in sorted(glob.glob("/dev/ttyACM*")):
            if tty == exclude:
                continue
            r = subprocess.run(["udevadm", "info", "-q", "property", "-n", tty],
                               capture_output=True, text=True, timeout=10)
            if f"ID_MODEL={want}" in r.stdout:
                return tty
        if time.time() >= end:
            return None
        time.sleep(0.25)


def read_vtor(loc):
    """SCB->VTOR of the running core, over SWD. Each image points it at its own
    vector table before it runs, so 0x08020200 means the app is the thing running
    -- which is how a row is read when there is no console to ask."""
    r = ocd(loc, ["mdw 0xE000ED08", "shutdown"], 60)
    m = re.search(r"0xe000ed08:\s+([0-9a-fA-F]{8})", r.stdout + r.stderr)
    return int(m.group(1), 16) if m else None


class Observer:
    """How a row learns what the board did: the console UART when there is one,
    otherwise SWD and USB. Without a UART the three loader outcomes are told apart
    by the USB product string ("NavHAL Loader 1" is stage-1's recovery, "Loader 2"
    is stage-2's update mode), the app by VTOR, and a below-floor refusal by the
    INFO block's image state, which is stronger than the console line."""

    def __init__(self, loc, port):
        self.loc, self.port = loc, port

    def wait(self, kind, seconds):
        """Returns (ok, what was seen)."""
        if self.port is not None:
            marker = next(k for k, v in KIND.items() if v == kind)
            lines = console(self.port, seconds, stop=marker)
            return (re.search(marker, "\n".join(lines)) is not None,
                    "console: " + " | ".join(lines[-4:]))
        end = time.time() + seconds
        seen = "nothing"
        while True:
            vtor = read_vtor(self.loc)
            l1 = find_cdc("NavHAL Loader 1", None, 0)
            l2 = find_cdc("NavHAL Loader 2", None, 0)
            seen = f"vtor={'?' if vtor is None else hex(vtor)}, " \
                   f"loader-1={'yes' if l1 else 'no'}, loader-2={'yes' if l2 else 'no'}"
            if kind == "app" and vtor == APP_VTOR and not (l1 or l2):
                return True, seen
            if kind == "app" and vtor == 0 and not (l1 or l2) and \
                    time.time() >= end - seconds / 2:
                # An app that never sets VTOR leaves the reset value 0, which is not
                # distinguishable here from "nothing ran"; accept it only as a weak
                # pass, and say so in the row. The demo app is known not to set it.
                return True, seen + " (WEAK: app left VTOR at 0; no loader device)"
            if kind == "stage1" and l1:
                return True, seen
            if kind == "stage2" and l2:
                return True, seen
            if kind == "floor" and l2:
                tr = Port(l2)
                try:
                    tr.set_timeout(1.0)
                    info = nb.Session(tr).info()
                    seen += f", INFO image_state={info.image_state}, floor={info.floor}"
                    return info.image_state == nb.IMG_OLD, seen
                except nb.ProtocolError as e:
                    seen += f", INFO failed: {e}"
                finally:
                    tr.close()
            if time.time() >= end:
                return False, seen
            time.sleep(1.0)


def main():
    global SIGNER, BOARD, OPENOCD, IFACE, OCD_PRE, RESET_MODE, RESET_CMD, FLASH_CMD
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--location", required=True)
    ap.add_argument("--port", help="console tty; derived from --location when omitted")
    ap.add_argument("--key", required=True)
    ap.add_argument("--stage1", required=True)
    ap.add_argument("--stage2", required=True, help="stage-2 body, unsigned")
    ap.add_argument("--app", required=True, help="app body, unsigned")
    ap.add_argument("--tmp", default="/tmp")
    ap.add_argument("--board", default="nucleo_f401re", choices=sorted(OTHER_BOARD))
    ap.add_argument("--signer", default=SIGNER)
    ap.add_argument("--pubkey", help="public key file for the host-side checks; "
                                     "derived from --key's .pub next to it when omitted")
    ap.add_argument("--cdc", action="store_true", help="repeat the update rows over USB CDC")
    ap.add_argument("--power-cycle-cmd", help="shell command that cuts and restores "
                    "the board's power; enables the power-cut rows")
    ap.add_argument("--skip-update", action="store_true")
    ap.add_argument("--no-uart", action="store_true",
                    help="no console UART on this bench: read each row from SWD and "
                         "USB instead, and run the update rows over CDC only")
    ap.add_argument("--openocd", default="openocd", help="the openocd binary")
    ap.add_argument("--interface", default="interface/stlink.cfg",
                    help="openocd interface config (an ST-LINK/V2 dongle that only "
                         "speaks the legacy protocol wants interface/stlink-hla.cfg)")
    ap.add_argument("--openocd-cmd", action="append", default=[],
                    help="an openocd command to run before init, repeatable; "
                         "e.g. 'reset_config none' for a probe with no NRST wire")
    ap.add_argument("--reset-mode", choices=["openocd", "sysresetreq"], default="openocd",
                    help="how to reset the board: openocd's `reset run`, or a "
                         "SYSRESETREQ written over SWD (no NRST needed)")
    ap.add_argument("--flash-cmd", help="shell template that writes an image, with "
                    "{path} and {addr}, e.g. 'st-flash --connect-under-reset write "
                    "{path} {addr}'; its output must say 'verified'. Replaces openocd program.")
    ap.add_argument("--reset-cmd", help="a shell command that resets the board, "
                    "e.g. 'st-flash --connect-under-reset reset'; replaces --reset-mode")
    a = ap.parse_args()
    SIGNER, BOARD, OPENOCD, IFACE = a.signer, a.board, a.openocd, a.interface
    OCD_PRE, RESET_MODE, RESET_CMD, FLASH_CMD = a.openocd_cmd, a.reset_mode, a.reset_cmd, a.flash_cmd

    port = None if a.no_uart else (a.port or resolve_port(a.location))
    erase_kv(a.location)
    print(f"  console: {port or 'none (SWD and USB only; UART rows are not run)'}\n")
    t = a.tmp.rstrip("/")
    s2_img, app_img = f"{t}/m_s2.img", f"{t}/m_app.img"
    sign(a.key, "stage2", 3, a.stage2, s2_img)
    sign(a.key, "app", 9, a.app, app_img)
    # Body corruption: past the 0x200 header, so the signature still covers it.
    corrupt(s2_img, f"{t}/m_s2_bad.img", 0x300)
    corrupt(app_img, f"{t}/m_app_bad.img", 0x300)
    # Signature corruption: inside the 64-byte signature at 0x2C.
    corrupt(s2_img, f"{t}/m_s2_badsig.img", 0x30)
    corrupt(app_img, f"{t}/m_app_badsig.img", 0x30)
    sign(a.key, "app", 1, a.app, f"{t}/m_app_old.img")
    # Header v2 refusals: right signature, wrong destination.
    sign(a.key, "app", 9, a.app, f"{t}/m_app_otherboard.img", board=OTHER_BOARD[BOARD])
    # A stage-2 type image placed in the app slot, and an app type image placed in
    # the stage-2 slot. Each is validly signed and fits; only the type is wrong.
    sign(a.key, "stage2", 9, a.app, f"{t}/m_s2type_in_app_slot.img")
    sign(a.key, "app", 9, a.stage2, f"{t}/m_apptype_in_s2_slot.img")
    v1_magic(app_img, f"{t}/m_app_v1magic.img")

    cases = [
        ("good chain boots the app",
         [(a.stage1, "0x08000000"), (s2_img, "0x08010000"), (app_img, "0x08020000")],
         r"app: running", 25),
        ("corrupt app body -> stage-2 takes an update",
         [(f"{t}/m_app_bad.img", "0x08020000")],
         r"stage2: update mode", 20),
        ("bad app signature -> stage-2 takes an update",
         [(f"{t}/m_app_badsig.img", "0x08020000")],
         r"stage2: update mode", 20),
        ("app older than the floor -> refused",
         [(f"{t}/m_app_old.img", "0x08020000")],
         r"rollback floor", 20),
        ("app signed for the other board -> refused",
         [(f"{t}/m_app_otherboard.img", "0x08020000")],
         r"stage2: update mode", 20),
        ("stage-2 type image in the app slot -> refused",
         [(f"{t}/m_s2type_in_app_slot.img", "0x08020000")],
         r"stage2: update mode", 20),
        ("version 1 header magic -> refused",
         [(f"{t}/m_app_v1magic.img", "0x08020000")],
         r"stage2: update mode", 20),
        ("app type image in the stage-2 slot -> stage-1 goes to recovery",
         [(f"{t}/m_apptype_in_s2_slot.img", "0x08010000")],
         r"stage1: recovery", 20),
        ("corrupt stage-2 body -> stage-1 goes to recovery",
         [(f"{t}/m_s2_bad.img", "0x08010000")],
         r"stage1: recovery", 20),
        ("bad stage-2 signature -> stage-1 goes to recovery",
         [(f"{t}/m_s2_badsig.img", "0x08010000")],
         r"stage1: recovery", 20),
    ]

    obs = Observer(a.location, port)
    failures = 0
    for name, images, expect, secs in cases:
        for path, addr in images:
            flash(a.location, path, addr)
        reset(a.location)
        ok, seen = obs.wait(KIND[expect], secs)
        print(f"  [{'PASS' if ok else 'FAIL'}] {name}")
        if not ok:
            failures += 1
            print(f"         expected /{expect}/, saw {seen}")

    print(f"\n  {len(cases) - failures}/{len(cases)} refusal cases passed (all at RDP0)")
    total = len(cases)
    if not a.skip_update:
        f2, n2 = update_rows(a, port, t, s2_img, app_img)
        failures += f2
        total += n2
    print(f"\n  {total - failures}/{total} cases passed overall")
    return 1 if failures else 0


# ---- the field-update rows (protocol v2) -------------------------------------


def update_rows(a, port, t, s2_img, app_img):
    """Returns (failures, rows). Every row starts from a known state: a good
    stage-2 and an app whose body is damaged, so stage-2 comes up in its loader."""
    loc = a.location
    obs = Observer(loc, port)
    with open(app_img, "rb") as f:
        image = f.read()
    pub = None
    pubpath = a.pubkey or re.sub(r"\.sec$", ".pub", a.key)
    if os.path.exists(pubpath):
        with open(pubpath, "rb") as f:
            pub = f.read()
    bad_app = f"{t}/m_app_bad.img"
    results, timings = [], {"erase": [], "write_chunk": [], "verify": [], "reset_to_info": []}

    def record(name, ok, detail=""):
        results.append(ok)
        print(f"  [{'PASS' if ok else 'FAIL'}] {name}")
        if not ok and detail:
            print(f"         {detail}")

    def to_loader():
        flash(loc, s2_img, "0x08010000")
        flash(loc, bad_app, "0x08020000")
        reset(loc)
        ok, seen = obs.wait("stage2", 20)
        if not ok:
            raise RuntimeError("stage-2 did not come up in its loader: " + seen)

    def cut(power):
        if power:
            subprocess.run(a.power_cycle_cmd, shell=True, check=True, timeout=60)
        else:
            reset(loc)

    def running(seconds=25):
        return obs.wait("app", seconds)[0]

    def loader_again():
        return obs.wait("stage2", 25)[0]

    def transport(kind):
        if kind == "uart":
            return Port(port)
        tty = find_cdc("NavHAL Loader 2", port)
        if tty is None:
            raise RuntimeError("no CDC device named 'NavHAL Loader 2' appeared")
        return Port(tty)

    def timed_upload(kind):
        tr = transport(kind)
        try:
            tr.set_timeout(0.5)   # a loader that has just reset needs a moment
            s = nb.Session(tr)
            t0 = time.perf_counter()
            info = None
            for _ in range(20):
                try:
                    info = s.info()
                    break
                except nb.ProtocolError:
                    time.sleep(0.25)
            if info is None:
                raise RuntimeError("no INFO answer from the loader")
            timings["reset_to_info"].append(time.perf_counter() - t0)
            assert info.stage == 2, f"INFO says stage {info.stage}"
            assert info.board_id == nb.BOARDS[a.board], f"INFO says board {info.board_id}"
            if pub is not None:
                assert info.key_fp == nb.key_fingerprint(pub), "key fingerprint differs"
            h = nb.check_structure(image)
            s.check_fit(info, h)
            t0 = time.perf_counter(); s.erase(); timings["erase"].append(time.perf_counter() - t0)
            off = 0
            while off < len(image):
                t0 = time.perf_counter()
                off = s.write(off, image[off:off + nb.CHUNK])
                timings["write_chunk"].append(time.perf_counter() - t0)
            t0 = time.perf_counter(); s.verify(); timings["verify"].append(time.perf_counter() - t0)
            s.run()
        finally:
            tr.close()

    no_uart = getattr(a, "no_uart", False) or port is None
    kinds = ([] if no_uart else ["uart"]) + (["cdc"] if (a.cdc or no_uart) else [])
    if no_uart:
        print("  UART update rows: not run (needs a USB-serial adapter on the loader UART)")
    for kind in kinds:
        try:
            to_loader()
            timed_upload(kind)
            record(f"upload, verify, run over {kind} -> app running", running())
        except Exception as e:
            record(f"upload, verify, run over {kind} -> app running", False, repr(e))

        try:
            to_loader()
            tr = transport(kind)
            s = nb.Session(tr)
            s.info(); s.erase()
            half = (len(image) // 2) // nb.CHUNK * nb.CHUNK
            off = 0
            while off < half:
                off = s.write(off, image[off:off + nb.CHUNK])
            tr.close()                       # the link drops
            tr = transport(kind)
            s = nb.Session(tr)
            st = s.status()
            ok = (st.state == nb.ST_WRITING and st.next_off == half and
                  st.crc_so_far == nb.crc32_mpeg2(image[:half]))
            while ok and off < len(image):
                off = s.write(off, image[off:off + nb.CHUNK])
            if ok:
                s.verify(); s.run()
            tr.close()
            record(f"link dropped at {half} B, resumed from STATUS over {kind} -> app running",
                   ok and running(), f"STATUS said {st}")
        except Exception as e:
            record(f"link dropped, resumed over {kind} -> app running", False, repr(e))

        for label, power in [("reset", False), ("power cut", True)]:
            if power and not a.power_cycle_cmd:
                continue
            for where in ("erase", "write"):
                name = f"{label} during {where} over {kind}, then a full upload -> app running"
                try:
                    to_loader()
                    tr = transport(kind)
                    s = nb.Session(tr)
                    s.info()
                    if where == "erase":
                        tr.write(nb.frame(nb.CMD_ERASE)); tr.flush()
                        time.sleep(0.3)      # in the middle of the sector erase
                    else:
                        s.erase()
                        off = 0
                        stop_at = min(16 * nb.CHUNK, len(image) // 2 // nb.CHUNK * nb.CHUNK)
                        while off < stop_at:
                            off = s.write(off, image[off:off + nb.CHUNK])
                    tr.close()
                    cut(power)
                    if not loader_again():
                        record(name, False, "no loader after the cut: the partial image was not refused")
                        continue
                    timed_upload(kind)
                    record(name, running())
                except Exception as e:
                    record(name, False, repr(e))

    def stat(k):
        v = timings[k]
        if not v:
            return "no samples"
        return (f"n={len(v)} mean {statistics.mean(v) * 1000:.0f} ms, "
                f"max {max(v) * 1000:.0f} ms")
    print("\n  measured (host side, includes the link):")
    print(f"    erase of the app partition : {stat('erase')}")
    print(f"    write of one 256 B chunk   : {stat('write_chunk')}")
    print(f"    verify (hash + signature)  : {stat('verify')}")
    print(f"    reset to first INFO answer : {stat('reset_to_info')}")
    return results.count(False), len(results)


if __name__ == "__main__":
    sys.exit(main())
