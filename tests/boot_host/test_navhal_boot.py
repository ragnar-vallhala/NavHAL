"""Tests for tools/boot_host/navhal_boot.py against the shared vectors and a
simulated loader.

The simulator is the protocol of docs/roadmap/bootloader-field-update.md section
4 written a second time, independently of boot/common/updater.c, so a mismatch
between the two is a failing test here rather than a surprise on a bench.

    python3 -m unittest discover -s tests/boot_host
"""
import json
import os
import struct
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "tools", "boot_host"))
import navhal_boot as nb  # noqa: E402

VEC_DIR = os.path.join(HERE, "..", "vectors", "boot")
with open(os.path.join(VEC_DIR, "vectors.json")) as _f:
    VEC = json.load(_f)
with open(os.path.join(VEC_DIR, VEC["public_key_file"]), "rb") as _f:
    PUB = _f.read()


def image(name):
    with open(os.path.join(VEC_DIR, name), "rb") as f:
        return f.read()


class FakeLoader:
    """A transport that is also a loader. write() takes request bytes; read()
    returns reply bytes, or fewer when there are none (a timeout)."""

    def __init__(self, stage=2, board=2, floor=0, state_image=nb.IMG_INVALID,
                 installed=0, target_max_body=0x60000 - 512, pub=PUB):
        self.stage, self.board, self.floor = stage, board, floor
        self.image_state, self.installed = state_image, installed
        self.max_body = target_max_body
        self.fp = nb.key_fingerprint(pub)
        self.rx = b""
        self.out = b""
        self.erased = False
        self.next_off = 0
        self.crc = 0xFFFFFFFF
        self.mem = bytearray()
        self.drop_write_reply = set()    # write offsets whose reply is lost
        self.corrupt_reply_once = False
        self.fail_verify = False
        self.resets = 0
        self.log = []

    # transport side
    def write(self, data):
        self.rx += data
        self._serve()

    def read(self, n):
        out, self.out = self.out[:n], self.out[n:]
        return out

    # loader side
    def _reply(self, status, code, cmd, data=b""):
        r = nb.reply_bytes(status, code, cmd, data)
        if self.corrupt_reply_once:
            self.corrupt_reply_once = False
            r = r[:-1] + bytes([r[-1] ^ 0xFF])
        self.out += r

    def _serve(self):
        while True:
            i = self.rx.find(nb.SYNC)
            if i < 0 or len(self.rx) < i + 5:
                return
            cmd = self.rx[i + 2:i + 3]
            n = self.rx[i + 3] | (self.rx[i + 4] << 8)
            if len(self.rx) < i + 5 + n + 4:
                return
            body = self.rx[i + 2:i + 5 + n]
            crc = struct.unpack_from("<I", self.rx, i + 5 + n)[0]
            payload = self.rx[i + 5:i + 5 + n]
            self.rx = self.rx[i + 5 + n + 4:]
            if nb.crc32_mpeg2(body) != crc:
                self._reply(nb.NAK, 0x01, b"\x00")
                continue
            self._handle(cmd, payload)

    def _handle(self, cmd, p):
        self.log.append(cmd)
        if cmd == b"I":
            data = bytes([self.stage, self.image_state]) + struct.pack(
                "<H", self.board) + struct.pack(
                "<6I", 0x08020000, 0x60000, self.max_body, 0x00040003,
                self.installed if self.image_state else 0, self.floor) \
                + self.fp + struct.pack("<HH", 256, 0)
            self._reply(nb.ACK, 2, b"I", data)
        elif cmd == b"S":
            state = nb.ST_IDLE if not self.erased else (
                nb.ST_ERASED if self.next_off == 0 else nb.ST_WRITING)
            self._reply(nb.ACK, 0, b"S", bytes([state, 0, 0, 0]) + struct.pack(
                "<II", self.next_off, self.crc))
        elif cmd == b"E":
            self.erased, self.next_off, self.crc = True, 0, 0xFFFFFFFF
            self.mem = bytearray()
            self._reply(nb.ACK, 0, b"E")
        elif cmd == b"W":
            off = struct.unpack_from("<I", p, 0)[0]
            data = p[4:]
            if not self.erased:
                return self._reply(nb.NAK, 0x07, b"W")
            if off != self.next_off:
                return self._reply(nb.NAK, 0x0A, b"W")
            self.mem += data
            self.next_off += len(data)
            self.crc = nb.crc32_mpeg2(data, self.crc)
            if off in self.drop_write_reply:
                self.drop_write_reply.discard(off)
                return  # applied, but the host never hears
            self._reply(nb.ACK, 0, b"W", struct.pack("<I", self.next_off))
        elif cmd == b"V":
            self._reply(*( (nb.NAK, 0x06) if self.fail_verify else (nb.ACK, 0)),
                        b"V")
        elif cmd == b"R":
            self.resets += 1
            self._reply(nb.ACK, 0, b"R")
        else:
            self._reply(nb.NAK, 0x02, cmd)


class Vectors(unittest.TestCase):
    def test_crc_check_value(self):
        self.assertEqual(nb.crc32_mpeg2(b"123456789"), 0x0376E6E7)

    def test_request_frames_match_the_vectors(self):
        rf = VEC["request_frames"]
        self.assertEqual(nb.frame(b"I").hex(), rf["info"])
        self.assertEqual(nb.frame(b"S").hex(), rf["status"])
        self.assertEqual(nb.frame(b"E").hex(), rf["erase"])
        self.assertEqual(nb.frame(b"W", struct.pack("<I", 0) + bytes([1, 2, 3, 4])
                                  ).hex(), rf["write_off0_4bytes"])

    def test_reply_frames_parse(self):
        class T:
            def __init__(self, b): self.b = b
            def read(self, n):
                o, self.b = self.b[:n], self.b[n:]
                return o
        r = nb.read_reply(T(bytes.fromhex(VEC["reply_frames"]["info_ack"])))
        info = nb.parse_info(r)
        ex = VEC["info_example"]
        self.assertEqual((info.stage, info.image_state, info.board_id), (
            ex["stage"], ex["image_state"], ex["board_id"]))
        self.assertEqual(info.target_base, ex["target_base"])
        self.assertEqual(info.floor, ex["floor"])
        self.assertEqual(info.key_fp.hex(), ex["key_fp"])
        st = nb.parse_status(nb.read_reply(T(bytes.fromhex(
            VEC["reply_frames"]["status_writing"]))))
        self.assertEqual((st.state, st.next_off, st.crc_so_far), (
            2, 12, VEC["status_example"]["crc_so_far"]))

    def test_a_corrupt_reply_is_dropped_not_parsed(self):
        raw = bytearray(bytes.fromhex(VEC["reply_frames"]["info_ack"]))
        raw[10] ^= 0x01

        class T:
            def __init__(self, b): self.b = bytes(b)
            def read(self, n):
                o, self.b = self.b[:n], self.b[n:]
                return o
        self.assertIsNone(nb.read_reply(T(raw)))

    def test_a_v1_reply_is_recognised(self):
        class T:
            b = bytes.fromhex(VEC["v1_reply_example"])
            def read(self, n):
                o, T.b = T.b[:n], T.b[n:]
                return o
        with self.assertRaises(nb.LegacyLoader):
            nb.read_reply(T())

    def test_the_enter_sequence(self):
        self.assertEqual(nb.ENTER_SEQUENCE.hex(), VEC["enter_sequence"])


class Images(unittest.TestCase):
    def test_every_fixture_parses_and_matches_its_recorded_digest(self):
        for im in VEC["images"]:
            data = image(im["file"])
            h = nb.check_structure(data)
            self.assertEqual(h.digest.hex(), im["digest"], im["file"])
            self.assertEqual(h.version, im["version"])
            self.assertEqual(h.image_type, im["image_type"])
            self.assertEqual(h.board_id, im["board_id"])
            self.assertEqual(h.length, im["body_length"])

    def test_every_listed_image_is_valid_and_every_fixture_is_listed(self):
        listed = {im["file"] for im in VEC["images"]}
        on_disk = {n for n in os.listdir(VEC_DIR) if n.endswith(".img")}
        self.assertEqual(listed, on_disk)
        for im in VEC["images"]:
            self.assertEqual(im["verdict"], "valid", im["file"])

    def test_signatures_verify_against_the_public_key(self):
        for im in VEC["images"]:
            h = nb.parse_header(image(im["file"]))
            ok = nb.verify_signature(h, PUB)
            if ok is None:
                self.skipTest("no Ed25519 library installed")
            self.assertTrue(ok, im["file"])

    def test_a_tampered_body_is_refused_by_structure(self):
        data = bytearray(image("app_navixsm_v7.img"))
        data[nb.HEADER_SIZE + 100] ^= 1
        with self.assertRaises(nb.Refused):
            nb.check_structure(bytes(data))

    def test_an_edited_board_id_breaks_the_digest_or_signature(self):
        data = bytearray(image("app_nucleo_v7.img"))
        struct.pack_into("<H", data, 0x0E, 2)
        with self.assertRaises(nb.Refused):
            nb.check_structure(bytes(data))

    def test_a_v1_header_is_refused_with_a_reason(self):
        data = bytearray(image("app_navixsm_v7.img"))
        struct.pack_into("<I", data, 0, nb.V1_MAGIC)
        with self.assertRaisesRegex(nb.Refused, "version 1"):
            nb.parse_header(bytes(data))

    def test_the_fingerprint_matches_the_vector(self):
        self.assertEqual(nb.key_fingerprint(PUB).hex(),
                         VEC["public_key_fingerprint"])


class Upload(unittest.TestCase):
    def sess(self, **kw):
        dev = FakeLoader(**kw)
        return nb.Session(dev), dev

    def test_a_good_upload_lands_byte_for_byte_and_verifies(self):
        s, dev = self.sess(stage=2, board=2)
        img = image("app_navixsm_v7.img")
        s.upload(img, PUB)
        self.assertEqual(bytes(dev.mem), img)
        self.assertIn(b"V", dev.log)

    def test_a_lost_write_ack_resumes_without_erasing_again(self):
        s, dev = self.sess(stage=2, board=2)
        img = image("app_navixsm_v7.img")
        dev.drop_write_reply = {512}
        s.upload(img, PUB)
        self.assertEqual(bytes(dev.mem), img)
        self.assertEqual(dev.log.count(b"E"), 1)

    def test_a_corrupt_write_reply_resumes_too(self):
        s, dev = self.sess(stage=2, board=2)
        img = image("app_navixsm_v7.img")
        dev.corrupt_reply_once = False
        orig = dev._handle

        def flaky(cmd, p):
            if cmd == b"W" and struct.unpack_from("<I", p)[0] == 256:
                dev.corrupt_reply_once = True
            orig(cmd, p)
        dev._handle = flaky
        s.upload(img, PUB)
        self.assertEqual(bytes(dev.mem), img)
        self.assertEqual(dev.log.count(b"E"), 1)

    def test_wrong_board_is_refused_before_anything_is_sent(self):
        s, dev = self.sess(stage=2, board=2)
        with self.assertRaisesRegex(nb.Refused, "board"):
            s.upload(image("app_nucleo_v7.img"), PUB)
        self.assertNotIn(b"E", dev.log)

    def test_stage2_image_to_the_app_loader_is_refused(self):
        s, dev = self.sess(stage=2, board=2)
        with self.assertRaisesRegex(nb.Refused, "takes app"):
            s.upload(image("stage2_navixsm_v3.img"), PUB)
        self.assertNotIn(b"E", dev.log)

    def test_app_image_to_stage1_is_refused(self):
        s, dev = self.sess(stage=1, board=2)
        with self.assertRaisesRegex(nb.Refused, "takes stage-2"):
            s.upload(image("app_navixsm_v7.img"), PUB)

    def test_below_the_floor_is_refused_before_erasing(self):
        s, dev = self.sess(stage=2, board=2, floor=8)
        with self.assertRaisesRegex(nb.Refused, "floor"):
            s.upload(image("app_navixsm_v7.img"), PUB)
        self.assertNotIn(b"E", dev.log)

    def test_a_device_trusting_another_key_is_refused(self):
        s, dev = self.sess(stage=2, board=2, pub=b"\x01" * 32)
        with self.assertRaisesRegex(nb.Refused, "different public key"):
            s.upload(image("app_navixsm_v7.img"), PUB)
        self.assertNotIn(b"E", dev.log)

    def test_a_crc_nak_on_info_is_retried_and_succeeds(self):
        s, dev = self.sess(stage=2, board=2)
        orig, hit = dev.write, []

        def noisy(data):
            if not hit and data[2:3] == b"I":
                hit.append(1)
                data = data[:-1] + bytes([data[-1] ^ 0xFF])
            orig(data)
        dev.write = noisy
        self.assertEqual(s.info().stage, 2)
        self.assertEqual(hit, [1])

    def test_a_crc_nak_on_status_in_the_resume_path_is_retried(self):
        s, dev = self.sess(stage=2, board=2)
        img = image("app_navixsm_v7.img")
        dev.drop_write_reply = {512}
        orig, hit = dev.write, []

        def noisy(data):
            if not hit and data[2:3] == b"S":
                hit.append(1)
                data = data[:-1] + bytes([data[-1] ^ 0xFF])
            orig(data)
        dev.write = noisy
        s.upload(img, PUB)
        self.assertEqual(bytes(dev.mem), img)
        self.assertEqual(hit, [1])

    def test_a_crc_nak_on_erase_is_not_retried(self):
        s, dev = self.sess(stage=2, board=2)
        orig = dev.write

        def bad(data):
            if data[2:3] == b"E":
                data = data[:-1] + bytes([data[-1] ^ 0xFF])
            orig(data)
        dev.write = bad
        with self.assertRaises(nb.DeviceRefused) as cm:
            s.erase()
        self.assertEqual(cm.exception.code, 0x01)

    def test_a_crc_nak_on_one_write_is_resent_and_the_upload_completes(self):
        s, dev = self.sess(stage=2, board=2)
        img = image("app_navixsm_v7.img")
        orig, hit = dev.write, []

        def noisy(data):
            if (not hit and data[2:3] == b"W" and
                    struct.unpack_from("<I", data, 5)[0] == 256):
                hit.append(1)
                data = data[:-1] + bytes([data[-1] ^ 0xFF])
            orig(data)
        dev.write = noisy
        s.upload(img, PUB)
        self.assertEqual(bytes(dev.mem), img)
        self.assertEqual(hit, [1])
        self.assertEqual(dev.log.count(b"E"), 1)
        self.assertNotIn(b"S", dev.log)  # resent directly, no resume detour

    def test_a_persistent_crc_nak_gives_up_with_its_code(self):
        s, dev = self.sess(stage=2, board=2)
        orig = dev.write

        def always_bad(data):
            if data[2:3] == b"W":
                data = data[:-1] + bytes([data[-1] ^ 0xFF])
            orig(data)
        dev.write = always_bad
        with self.assertRaises(nb.DeviceRefused) as cm:
            s.upload(image("app_navixsm_v7.img"), PUB)
        self.assertEqual(cm.exception.code, 0x01)
        self.assertEqual(dev.log.count(b"E"), 1)

    def test_a_hard_write_refusal_aborts_with_its_code(self):
        s, dev = self.sess(stage=2, board=2)
        orig = dev._handle

        def flash_error(cmd, p):
            if cmd == b"W" and struct.unpack_from("<I", p)[0] == 256:
                return dev._reply(nb.NAK, 0x05, b"W")
            orig(cmd, p)
        dev._handle = flash_error
        with self.assertRaises(nb.DeviceRefused) as cm:
            s.upload(image("app_navixsm_v7.img"), PUB)
        self.assertEqual(cm.exception.code, 0x05)
        self.assertEqual(dev.log.count(b"E"), 1)
        self.assertNotIn(b"V", dev.log)

    def test_a_device_verify_failure_is_reported(self):
        s, dev = self.sess(stage=2, board=2)
        dev.fail_verify = True
        with self.assertRaises(nb.DeviceRefused) as cm:
            s.upload(image("app_navixsm_v7.img"), PUB)
        self.assertEqual(cm.exception.code, 0x06)

    def test_info_works_with_an_invalid_image_in_the_partition(self):
        s, dev = self.sess(stage=2, board=2, state_image=nb.IMG_INVALID,
                           installed=99)
        i = s.info()
        self.assertEqual(i.image_state, nb.IMG_INVALID)
        self.assertEqual(i.installed_version, 0)

    def test_status_reports_the_resume_point(self):
        s, dev = self.sess()
        s.erase()
        s.write(0, b"\x01" * 8)
        st = s.status()
        self.assertEqual((st.state, st.next_off), (nb.ST_WRITING, 8))
        self.assertEqual(st.crc_so_far, nb.crc32_mpeg2(b"\x01" * 8))

    def test_a_v1_loader_is_reported_as_such(self):
        class V1:
            def write(self, d): pass
            def read(self, n): return bytes.fromhex("4b01")[:n]
        with self.assertRaises(nb.LegacyLoader):
            nb.Session(V1()).info()


if __name__ == "__main__":
    unittest.main()
