#!/usr/bin/env python3
#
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
#/
"""Host side of the NavHAL loader protocol, version 2.

The reference implementation of docs/roadmap/bootloader-field-update.md section 4,
and the thing other uploaders are tested against: they must produce and accept
the frames in tests/vectors/boot/vectors.json.

    tools/boot_host/navhal_boot.py --port /dev/ttyACM0 info
    tools/boot_host/navhal_boot.py --port /dev/ttyACM0 upload app.img
    tools/boot_host/navhal_boot.py --port /dev/ttyACM0 enter     # app -> loader

The library half has no dependency on a serial port: a Session wraps anything with
write(bytes) and read(n) -> bytes, which is how the tests drive it against a
simulated device. Signature checking is optional and uses PyNaCl or cryptography
if either is installed; the device's own verify is always the final word.
"""
import argparse
import hashlib
import struct
import sys
import time
from dataclasses import dataclass

SYNC = b"NH"
ACK, NAK = 0x4B, 0x4E

CMD_INFO, CMD_STATUS, CMD_ERASE = b"I", b"S", b"E"
CMD_WRITE, CMD_VERIFY, CMD_RUN = b"W", b"V", b"R"

CHUNK = 256
PROTOCOL = 2

IMG_INVALID, IMG_OK, IMG_OLD = 0, 1, 2
ST_IDLE, ST_ERASED, ST_WRITING = 0, 1, 2

TYPE_STAGE2, TYPE_APP = 1, 2
BOARDS = {"nucleo_f401re": 1, "navixsm_f401re": 2}

HEADER_MAGIC = 0x3249484E  # "NHI2"
HEADER_SIZE = 512
SIGNED_PREFIX = 16
V1_MAGIC = 0x4D49484E  # "NHIM": header version 1, refused by every v2 loader

#: The console sequence that makes a running application reboot into stage-2's
#: loader. Mirrors hal_boot_seq in src/common/hal_boot.c.
ENTER_SEQUENCE = bytes([0xB0, 0x07, 0xC0, 0xDE, 0xA5, 0x3C, 0x69, 0x96])

ERR_CRC = 0x01
WRITE_CRC_RESENDS = 3

ERRORS = {
    0x00: "none",
    0x01: "frame CRC mismatch",
    0x02: "unknown command",
    0x03: "bad payload length",
    0x04: "write outside the partition",
    0x05: "flash erase or program failed",
    0x06: "image does not verify (or is for another board or partition)",
    0x07: "write before erase",
    0x08: "image version is below the rollback floor",
    0x09: "the key-value store refused the write",
    0x0A: "write offset is not the next expected offset",
}


class ProtocolError(Exception):
    """The device did something the protocol does not allow."""


class DeviceRefused(ProtocolError):
    def __init__(self, cmd, code):
        self.cmd, self.code = cmd, code
        super().__init__(f"{cmd!r} refused: {ERRORS.get(code, hex(code))}")


class LegacyLoader(ProtocolError):
    """A version 1 loader answered; this library speaks version 2."""


class Refused(Exception):
    """The host refuses to send an image, with the reason, before sending any."""


# ---- framing ---------------------------------------------------------------


def crc32_mpeg2(data, crc=0xFFFFFFFF):
    """CRC-32/MPEG-2: poly 0x04C11DB7, init 0xFFFFFFFF, no reflection, no xorout.

    Not zlib's crc32. The check value for b"123456789" is 0x0376E6E7."""
    for byte in data:
        crc ^= byte << 24
        for _ in range(8):
            crc = ((crc << 1) ^ 0x04C11DB7) & 0xFFFFFFFF if crc & 0x80000000 \
                else (crc << 1) & 0xFFFFFFFF
    return crc


def frame(cmd, payload=b""):
    """A request: N H cmd len_lo len_hi payload crc32le."""
    head = bytes(cmd) + struct.pack("<H", len(payload))
    return SYNC + head + payload + struct.pack("<I", crc32_mpeg2(head + payload))


@dataclass
class Reply:
    status: int
    code: int
    cmd: bytes
    data: bytes

    @property
    def ok(self):
        return self.status == ACK


def reply_bytes(status, code, cmd, data=b""):
    """A reply frame as a device sends it. Used by the simulator and the vectors."""
    body = bytes([status, code]) + bytes(cmd) + struct.pack("<H", len(data)) + data
    return SYNC + body + struct.pack("<I", crc32_mpeg2(body))


def read_reply(transport):
    """Read one reply. Returns None on a timeout or a CRC failure; raises
    LegacyLoader if a version 1 loader's bare two-byte reply arrived."""
    first = transport.read(2)
    if len(first) != 2:
        return None
    if first != SYNC:
        raise LegacyLoader("the loader speaks protocol 1")
    rest = transport.read(5)
    if len(rest) != 5:
        return None
    n = rest[3] | (rest[4] << 8)
    data = transport.read(n)
    crc = transport.read(4)
    if len(data) != n or len(crc) != 4:
        return None
    if crc32_mpeg2(rest + data) != struct.unpack("<I", crc)[0]:
        return None
    return Reply(rest[0], rest[1], bytes(rest[2:3]), bytes(data))


# ---- blocks the device returns --------------------------------------------


@dataclass
class Info:
    protocol: int
    stage: int
    image_state: int
    board_id: int
    target_base: int
    target_size: int
    target_max_body: int
    loader_version: int
    installed_version: int
    floor: int
    key_fp: bytes
    max_chunk: int


def parse_info(reply):
    if len(reply.data) != 40:
        raise ProtocolError(f"info block is {len(reply.data)} bytes, expected 40")
    d = reply.data
    stage, state, board = d[0], d[1], struct.unpack_from("<H", d, 2)[0]
    base, size, maxb, lver, iver, floor = struct.unpack_from("<6I", d, 4)
    return Info(reply.code, stage, state, board, base, size, maxb, lver, iver,
                floor, bytes(d[28:36]), struct.unpack_from("<H", d, 36)[0])


@dataclass
class Status:
    state: int
    next_off: int
    crc_so_far: int


def parse_status(reply):
    if len(reply.data) != 12:
        raise ProtocolError(f"status block is {len(reply.data)} bytes, expected 12")
    return Status(reply.data[0], *struct.unpack_from("<II", reply.data, 4))


# ---- image header -----------------------------------------------------------


@dataclass
class Header:
    magic: int
    version: int
    length: int
    image_type: int
    board_id: int
    digest: bytes
    sig: bytes


def parse_header(image):
    """Parse a version 2 header. Raises Refused for anything that is not one."""
    if len(image) < HEADER_SIZE:
        raise Refused("image is shorter than a header")
    magic, version, length, itype, board = struct.unpack_from("<IIIHH", image, 0)
    if magic == V1_MAGIC:
        raise Refused("this is a version 1 image header; re-sign it with a "
                      "current navhal_sign")
    if magic != HEADER_MAGIC:
        raise Refused(f"not a NavHAL image (magic {magic:#010x})")
    return Header(magic, version, length, itype, board, bytes(image[16:48]),
                  bytes(image[48:112]))


def compute_digest(image, header=None):
    """SHA-256 over the first 16 header bytes, then the body."""
    h = header or parse_header(image)
    body = image[HEADER_SIZE:HEADER_SIZE + h.length]
    return hashlib.sha256(bytes(image[:SIGNED_PREFIX]) + bytes(body)).digest()


def check_structure(image):
    """Everything checkable without a key: magic, length, digest."""
    h = parse_header(image)
    if h.length == 0 or len(image) != HEADER_SIZE + h.length:
        raise Refused("header length does not match the image size")
    if compute_digest(image, h) != h.digest:
        raise Refused("the digest in the header is not the image's digest")
    return h


def verify_signature(header, pubkey):
    """Check the Ed25519 signature over the digest. Returns True/False, or None
    if no Ed25519 library is installed (never a silent pass)."""
    try:
        from nacl.signing import VerifyKey
        from nacl.exceptions import BadSignatureError
        try:
            VerifyKey(pubkey).verify(header.digest, header.sig)
            return True
        except BadSignatureError:
            return False
    except ImportError:
        pass
    try:
        from cryptography.exceptions import InvalidSignature
        from cryptography.hazmat.primitives.asymmetric.ed25519 import \
            Ed25519PublicKey
        try:
            Ed25519PublicKey.from_public_bytes(pubkey).verify(header.sig,
                                                              header.digest)
            return True
        except InvalidSignature:
            return False
    except ImportError:
        return None


def key_fingerprint(pubkey):
    return hashlib.sha256(pubkey).digest()[:8]


# ---- session ----------------------------------------------------------------


class Session:
    """One conversation with a loader over a transport.

    transport needs write(bytes), read(n) -> bytes (may return fewer on a
    timeout) and optionally set_timeout(seconds) and flush()."""

    #: Worst-case waits, seconds. The 2 s per 128 KiB sector erase and 371 ms
    #: hash are from the design note; the rest are generous until measured.
    T_FAST = 2.0
    T_ERASE = 12.0
    T_VERIFY = 5.0

    def __init__(self, transport, retries=3):
        self.t = transport
        self.retries = retries

    def _timeout(self, seconds):
        fn = getattr(self.t, "set_timeout", None)
        if fn:
            fn(seconds)

    def request(self, cmd, payload=b"", timeout=None, retries=None):
        """Send one command and return its reply, retrying a lost or corrupt one.
        Only idempotent commands should pass retries > 0 (the default is for I, S, V)."""
        tries = (self.retries if retries is None else retries) + 1
        last = None
        for i in range(tries):
            self._timeout(timeout or self.T_FAST)
            self.t.write(frame(cmd, payload))
            if hasattr(self.t, "flush"):
                self.t.flush()
            reply = read_reply(self.t)
            if reply is not None and self._is_crc_nak(reply):
                # Our frame arrived damaged. Send it again while tries remain;
                # on the last one (or with retries=0, as W uses because it does
                # its own resending) hand the NAK back.
                if i + 1 < tries:
                    last = reply
                    continue
                return reply
            if reply is not None and reply.cmd == bytes(cmd):
                return reply
            last = reply
        raise ProtocolError(f"no valid reply to {bytes(cmd)!r}"
                            + (f" (last: {last})" if last else ""))

    @staticmethod
    def _is_crc_nak(reply):
        """The loader answers a frame whose CRC failed with NAK ERR_CRC and cmd 0,
        since it cannot trust the command byte of a damaged frame."""
        return (not reply.ok) and reply.code == ERR_CRC and reply.cmd == b"\x00"

    def expect_ack(self, cmd, payload=b"", **kw):
        r = self.request(cmd, payload, **kw)
        if not r.ok:
            raise DeviceRefused(bytes(cmd), r.code)
        return r

    def info(self):
        return parse_info(self.expect_ack(CMD_INFO))

    def status(self):
        return parse_status(self.expect_ack(CMD_STATUS))

    def erase(self):
        self.expect_ack(CMD_ERASE, timeout=self.T_ERASE, retries=0)

    def write(self, off, data):
        # ERR_CRC means the loader saw a damaged frame and wrote nothing, so the
        # same chunk at the same offset can be sent again. Every other refusal is
        # the device's answer and is raised.
        for _ in range(WRITE_CRC_RESENDS + 1):
            r = self.request(CMD_WRITE, struct.pack("<I", off) + data, retries=0)
            if r.ok:
                return struct.unpack("<I", r.data)[0]  # next_off
            if r.code != ERR_CRC:
                break
        raise DeviceRefused(CMD_WRITE, r.code)

    def verify(self):
        self.expect_ack(CMD_VERIFY, timeout=self.T_VERIFY)

    def run(self):
        """Ask the board to reset into the image. The reply races the reset, so a
        missing one is not an error."""
        try:
            self.expect_ack(CMD_RUN, retries=0)
        except ProtocolError as e:
            if isinstance(e, DeviceRefused):
                raise

    # -- guards a host should apply before it sends anything --

    @staticmethod
    def check_fit(info, header, stage_expected=None):
        """Refuse an image the device would refuse, with the reason."""
        want = {1: TYPE_STAGE2, 2: TYPE_APP}[info.stage]
        if header.image_type != want:
            raise Refused(f"this loader (stage {info.stage}) takes "
                          f"{'stage-2' if want == TYPE_STAGE2 else 'app'} "
                          f"images, not type {header.image_type}")
        if info.board_id and header.board_id != info.board_id:
            raise Refused(f"image is for board {header.board_id}, this device "
                          f"is board {info.board_id}")
        if header.length > info.target_max_body:
            raise Refused(f"body is {header.length} bytes, the partition holds "
                          f"{info.target_max_body}")
        if info.stage == 2 and header.version < info.floor:
            raise Refused(f"version {header.version} is below the rollback "
                          f"floor {info.floor}")

    def upload(self, image, pubkey=None, progress=None, max_restarts=2):
        """Check, erase, write with resume, verify. Does not reset the board."""
        h = check_structure(image)
        if pubkey is not None:
            ok = verify_signature(h, pubkey)
            if ok is False:
                raise Refused("the image's signature does not verify against the "
                              "given public key")
        info = self.info()
        if info.protocol != PROTOCOL:
            raise Refused(f"loader speaks protocol {info.protocol}")
        if pubkey is not None and info.key_fp != key_fingerprint(pubkey):
            raise Refused("this device trusts a different public key than the "
                          "one given")
        self.check_fit(info, h)

        for attempt in range(max_restarts + 1):
            self.erase()
            if self._send_all(image, progress):
                self.verify()
                return info
        raise ProtocolError("transfer kept failing after restarts")

    def _send_all(self, image, progress):
        off = 0
        faults = 0
        while off < len(image):
            chunk = image[off:off + CHUNK]
            try:
                off = self.write(off, chunk)
            except DeviceRefused as e:
                # A hard refusal (flash error, bad state) is the device's answer,
                # not a lost reply: stop and say why. Only "wrong offset" means
                # our idea of the position is stale, and STATUS fixes that.
                if e.code != 0x0A:
                    raise
                faults += 1
                if faults > 8:
                    return False
                st = self.status()
                if st.state != ST_WRITING or \
                        st.crc_so_far != crc32_mpeg2(image[:st.next_off]):
                    return False
                off = st.next_off
                continue
            except (ProtocolError, OSError):
                faults += 1
                if faults > 8:
                    return False
                # Ask where the device is, and continue only if its idea of the
                # prefix matches ours.
                try:
                    st = self.status()
                except ProtocolError:
                    continue
                if st.state != ST_WRITING or \
                        st.crc_so_far != crc32_mpeg2(image[:st.next_off]):
                    return False
                off = st.next_off
            if progress:
                progress(off, len(image))
        return True


# ---- command line ------------------------------------------------------------


def _open(port, baud):
    import serial

    class _T:
        def __init__(self):
            self.s = serial.Serial(port, baud, timeout=2)

        def write(self, b):
            self.s.write(b)

        def flush(self):
            self.s.flush()

        def read(self, n):
            return self.s.read(n)

        def set_timeout(self, t):
            self.s.timeout = t
    return _T()


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--port", required=True)
    ap.add_argument("--baud", type=int, default=115200)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("info")
    up = sub.add_parser("upload")
    up.add_argument("image")
    up.add_argument("--pubkey", help="32-byte public key file; also checked "
                                     "against the device's key fingerprint")
    up.add_argument("--no-run", action="store_true")
    sub.add_parser("verify")
    sub.add_parser("run")
    sub.add_parser("enter")
    args = ap.parse_args(argv)

    tr = _open(args.port, args.baud)
    if args.cmd == "enter":
        tr.write(ENTER_SEQUENCE)
        tr.flush()
        print("sent the loader-entry sequence; the board resets into stage-2")
        return 0

    s = Session(tr)
    try:
        if args.cmd == "info":
            i = s.info()
            print(f"stage {i.stage}, protocol {i.protocol}, board {i.board_id}")
            print(f"  target {i.target_base:#010x} size {i.target_size} "
                  f"max body {i.target_max_body}")
            print(f"  image state {i.image_state} (0 invalid, 1 ok, 2 below "
                  f"floor), installed v{i.installed_version}, floor {i.floor}")
            print(f"  loader {i.loader_version:#010x}, key {i.key_fp.hex()}")
        elif args.cmd == "upload":
            image = open(args.image, "rb").read()
            pub = open(args.pubkey, "rb").read() if args.pubkey else None
            s.upload(image, pub, progress=lambda a, b: print(
                f"\r  {a}/{b}", end="", flush=True))
            print("\n  the board verifies the image it now holds")
            if not args.no_run:
                s.run()
                print("  reset requested; the normal boot path decides from here")
        elif args.cmd == "verify":
            s.verify()
            print("  verifies")
        elif args.cmd == "run":
            s.run()
    except LegacyLoader as e:
        print(f"  {e}; use tools/recover.py for a version 1 loader")
        return 2
    except (Refused, ProtocolError) as e:
        print(f"  {e}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
