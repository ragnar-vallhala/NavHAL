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
"""Provision one STM32F4 board over SWD: stage-1, stage-2, app, then the option bytes.

This is section 5 of docs/roadmap/bootloader-field-update.md as one command:
mass erase, stage-1 raw at 0x08000000, signed stage-2 at 0x08010000, signed app
at 0x08020000, KV sectors left blank, and for a production unit write protection
on sectors 0-1, brown-out level 3, then RDP Level 1 last. A bench unit stops at
RDP0.

It takes the PUBLIC key only. Signing happens elsewhere, with a private key this
tool never sees and nothing here can ask for. The public key is what the tool
checks everything else against:

  * it is found, verbatim, in the stage-1 binary and in the stage-2 body, so the
    loaders really trust the key you named;
  * both signed images verify against it (needs PyNaCl or cryptography), carry
    the right image type, and are for --board;
  * its trust domain, --domain dev or prod, fits the unit, --unit bench or
    production. A development key on a production unit, or a production key on a
    bench unit, is refused: a development image must not boot on a shipped unit,
    and a production key does not belong on a bench board where it is one lost
    laptop away from the fleet.

Nothing is touched without --commit; without it the checks run and the plan is
printed. RDP Level 2 does not exist here (see tools/optionbytes.py).

  tools/provision.py --location 3-1 --board navixsm_f401re --pubkey dev.pub \\
      --domain dev --unit bench --stage1 s1.bin --stage2 s2.img --app app.img [--commit]

  tools/provision.py --location 3-1 --board navixsm_f401re check --port /dev/ttyACM0

A unit at RDP1 needs a power-on reset, not an SWD reset, and must not have a
debugger attached when it comes up, so the last step is yours: unplug it, plug it
in, and run `check`.
"""

import argparse
import os
import re
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "boot_host"))
import navhal_boot as nb  # noqa: E402
import optionbytes as ob  # noqa: E402

STAGE1_ADDR = 0x08000000
STAGE2_ADDR = 0x08010000
APP_ADDR = 0x08020000

#: which key domain may be used on which kind of unit
ALLOWED = {("dev", "bench"), ("prod", "production")}


class Refused(Exception):
    pass


def read(path):
    with open(path, "rb") as f:
        return f.read()


def check_inputs(a):
    """Everything that can be decided without touching a board. Returns the plan
    (a list of (what, argv-less step description)); raises Refused with a reason."""
    if (a.domain, a.unit) not in ALLOWED:
        why = {("dev", "production"): "a development key must not be on a production unit: "
                                      "a development image would boot on a shipped board",
               ("prod", "bench"): "a production key does not belong on a bench board"}[(a.domain, a.unit)]
        raise Refused(f"--domain {a.domain} with --unit {a.unit} is refused: {why}")

    pub = read(a.pubkey)
    if len(pub) != 32:
        raise Refused(f"{a.pubkey} is {len(pub)} bytes; a public key file is 32. "
                      "(A private key file is longer or different: this tool never wants one.)")
    fp = nb.key_fingerprint(pub).hex()

    s1 = read(a.stage1)
    if len(s1) > 0x8000:
        raise Refused(f"stage-1 is {len(s1)} bytes; sectors 0-1 hold {0x8000}")
    if s1.count(pub) != 1:
        raise Refused(f"stage-1 does not contain the public key {fp} exactly once "
                      f"(found {s1.count(pub)}): it was built with a different key")

    images = {}
    for label, path, want_type, addr in (("stage-2", a.stage2, nb.TYPE_STAGE2, STAGE2_ADDR),
                                         ("app", a.app, nb.TYPE_APP, APP_ADDR)):
        data = read(path)
        try:
            h = nb.check_structure(data)
        except nb.Refused as e:
            raise Refused(f"{label} image {path}: {e}")
        if h.image_type != want_type:
            raise Refused(f"{label} image {path} has image type {h.image_type}, "
                          f"not {want_type}")
        if h.board_id != nb.BOARDS[a.board]:
            raise Refused(f"{label} image {path} is for board {h.board_id}, "
                          f"not {a.board} ({nb.BOARDS[a.board]})")
        ok = nb.verify_signature(h, pub)
        if ok is False:
            raise Refused(f"{label} image {path} is not signed by {fp}")
        if ok is None and not a.allow_unchecked_signatures:
            raise Refused("no Ed25519 library (PyNaCl or cryptography) to check the "
                          "signatures with; install one, or pass "
                          "--allow-unchecked-signatures to go on without that check")
        if label == "stage-2" and data[nb.HEADER_SIZE:].count(pub) != 1:
            raise Refused(f"stage-2 body does not contain the public key {fp} exactly "
                          "once: stage-2 would trust a different key than stage-1")
        images[label] = (path, addr, len(data), h.version)

    plan = [("mass erase", None),
            ("stage-1 raw", (a.stage1, STAGE1_ADDR, len(s1))),
            ("stage-2", (a.stage2,) + images["stage-2"][1:3]),
            ("app", (a.app,) + images["app"][1:3])]
    if a.unit == "production":
        plan += [("write protect sectors 0-1 and BOR level 3", None),
                 ("RDP level 1 (last)", None)]
    return fp, images, plan


def openocd_program(location, path, addr):
    out = ob.openocd(location, [f"program {path} 0x{addr:08x} verify"])
    if "Verified OK" not in out:
        raise RuntimeError(f"programming {path} at 0x{addr:08x} failed:\n{out[-400:]}")


def provision(a, openocd_program=openocd_program, run=subprocess.run, read_word=ob.read_word,
              mass_erase=None):
    fp, images, plan = check_inputs(a)
    print(f"  public key {fp} ({a.domain}) for a {a.unit} {a.board} unit")
    print(f"  stage-2 version {images['stage-2'][3]}, app version {images['app'][3]}")
    print("  plan:")
    for i, (what, step) in enumerate(plan, 1):
        where = f"  -> 0x{step[1]:08x}, {step[2]} bytes" if step else ""
        print(f"    {i}. {what}{where}")
    if not a.commit:
        print("\n  Checks passed. Nothing was touched: add --commit to run the plan.")
        return 0

    optcr = read_word(a.location, ob.OPTCR)
    if (optcr >> 8) & 0xFF != ob.RDP_LEVEL0:
        raise Refused("the part is read protected, so flash cannot be programmed. "
                      "tools/optionbytes.py unlock --commit mass-erases it back to RDP0 "
                      "(and loses everything on it); then run this again.")

    print("\n  mass erasing...")
    (mass_erase or default_mass_erase)(a.location)
    for what, step in plan[1:4]:
        print(f"  programming {what}...")
        openocd_program(a.location, step[0], step[1])

    if a.unit == "production":
        tool = os.path.join(HERE, "optionbytes.py")
        for args in (["set", "--wrp-stage1", "--bor", "3", "--commit"],
                     ["set", "--rdp1", "--commit"]):      # RDP1 last, always
            print(f"  optionbytes {' '.join(args)}")
            r = run([sys.executable, tool, "--location", a.location] + args,
                    capture_output=True, text=True, timeout=180)
            if r.returncode != 0:
                raise RuntimeError(f"optionbytes {' '.join(args)} failed:\n{r.stdout}{r.stderr}")
        print("\n  Done. Unplug the board, plug it back in with no debugger attached, and run:")
        print(f"    tools/provision.py --location {a.location} --board {a.board} check --port <tty>")
    else:
        print("\n  Done (bench unit, left at RDP0). Reset it and run `check`.")
    return 0


def default_mass_erase(location):
    ob.openocd(location, ["reset halt", "stm32f2x mass_erase 0"])


def check(a):
    """Step 7: the console banners from both loaders and the app, and an INFO."""
    import serial
    want = [r"stage1:", r"stage2:", r"app: running"]
    seen = []
    with serial.Serial(a.port, 115200, timeout=1) as s:
        end = time.time() + a.seconds
        while time.time() < end:
            line = s.readline().decode(errors="replace").strip()
            if line:
                seen.append(line)
                if all(any(re.search(w, l) for l in seen) for w in want):
                    break
    missing = [w for w in want if not any(re.search(w, l) for l in seen)]
    for l in seen[-8:]:
        print(f"    {l}")
    if missing:
        print(f"  FAIL: no console line matching {missing}")
        return 1
    print("  PASS: stage-1, stage-2 and the app all announced themselves")
    return 0


def parser():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--location", required=True,
                    help="probe USB location, e.g. 3-1 (never a serial number)")
    ap.add_argument("--board", required=True, choices=sorted(nb.BOARDS))
    sub = ap.add_subparsers(dest="cmd")
    c = sub.add_parser("check", help="step 7: read the console banners after a power cycle")
    c.add_argument("--port", required=True)
    c.add_argument("--seconds", type=int, default=30)
    ap.add_argument("--pubkey", help="the 32-byte PUBLIC key file")
    ap.add_argument("--domain", choices=["dev", "prod"])
    ap.add_argument("--unit", choices=["bench", "production"])
    ap.add_argument("--stage1")
    ap.add_argument("--stage2", help="signed stage-2 image")
    ap.add_argument("--app", help="signed app image")
    ap.add_argument("--commit", action="store_true")
    ap.add_argument("--allow-unchecked-signatures", action="store_true",
                    help="go on when no Ed25519 library is installed")
    return ap


def main(argv=None):
    ap = parser()
    a = ap.parse_args(argv)
    try:
        if a.cmd == "check":
            return check(a)
        for need in ("pubkey", "domain", "unit", "stage1", "stage2", "app"):
            if getattr(a, need) is None:
                ap.error(f"--{need} is required")
        return provision(a)
    except Refused as e:
        print(f"Refused: {e}", file=sys.stderr)
        return 2
    except (RuntimeError, OSError) as e:
        print(f"Failed: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
