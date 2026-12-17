"""tools/provision.py: what it refuses, and the order it does things in.

No board and no openocd: programming, the option-byte tool and the register read
are replaced with recorders. The fixtures are signed with a throwaway key whose
private half is not in the repo.
"""
import argparse
import os
import shutil
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "..", "tools"))
sys.path.insert(0, os.path.join(HERE, "..", "..", "tools", "boot_host"))

import provision as pv  # noqa: E402
import navhal_boot as nb  # noqa: E402
import test_navhal_boot as tb  # noqa: E402

V = tb.VEC_DIR
HAVE_ED = nb.verify_signature(nb.parse_header(tb.image("app_navixsm_v7.img")), tb.PUB) is not None


class Provision(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.d)
        self.s1 = os.path.join(self.d, "s1.bin")
        with open(self.s1, "wb") as f:
            f.write(b"\x00" * 1000 + tb.PUB + b"\xff" * 500)
        self.pub = os.path.join(V, "test_pubkey.bin")

    def args(self, **kw):
        base = dict(location="1-1", board="navixsm_f401re", pubkey=self.pub,
                    domain="dev", unit="bench", stage1=self.s1,
                    stage2=os.path.join(V, "stage2_withkey_navixsm_v3.img"),
                    app=os.path.join(V, "app_navixsm_v7.img"), commit=True,
                    allow_unchecked_signatures=not HAVE_ED)
        base.update(kw)
        return argparse.Namespace(**base)

    def run_it(self, **kw):
        calls = []
        rc = pv.provision(
            self.args(**kw),
            openocd_program=lambda loc, path, addr: calls.append(("program", addr)),
            run=lambda argv, **k_: (calls.append(("optionbytes", tuple(argv[argv.index("set") + 1:])))
                                    or argparse.Namespace(returncode=0, stdout="", stderr="")),
            read_word=lambda loc, addr: 0x0FFFAAEC,    # RDP 0xAA
            mass_erase=lambda loc: calls.append(("erase",)))
        return rc, calls

    def refused(self, pattern, **kw):
        with self.assertRaisesRegex(pv.Refused, pattern):
            pv.check_inputs(self.args(**kw))

    def test_a_bench_unit_is_programmed_in_order_and_left_at_rdp0(self):
        rc, calls = self.run_it()
        self.assertEqual(rc, 0)
        self.assertEqual(calls, [("erase",), ("program", 0x08000000),
                                 ("program", 0x08010000), ("program", 0x08020000)])

    def test_a_production_unit_gets_wrp_and_bor_then_rdp1_last(self):
        rc, calls = self.run_it(domain="prod", unit="production")
        self.assertEqual(calls[:4], [("erase",), ("program", 0x08000000),
                                     ("program", 0x08010000), ("program", 0x08020000)])
        self.assertEqual(calls[4], ("optionbytes", ("--wrp-stage1", "--bor", "3", "--commit")))
        self.assertEqual(calls[5], ("optionbytes", ("--rdp1", "--commit")))
        self.assertEqual(len(calls), 6)

    def test_without_commit_nothing_is_touched(self):
        rc, calls = self.run_it(commit=False)
        self.assertEqual((rc, calls), (0, []))

    def test_a_development_key_on_a_production_unit_is_refused(self):
        self.refused("development key must not be on a production unit",
                     domain="dev", unit="production")

    def test_a_production_key_on_a_bench_unit_is_refused(self):
        self.refused("production key does not belong on a bench board",
                     domain="prod", unit="bench")

    def test_a_key_file_that_is_not_32_bytes_is_refused(self):
        priv = os.path.join(self.d, "k.sec")
        with open(priv, "wb") as f:
            f.write(b"\x01" * 64)
        self.refused("never wants one", pubkey=priv)

    def test_stage1_built_with_another_key_is_refused(self):
        with open(self.s1, "wb") as f:
            f.write(b"\x00" * 1000 + b"\x07" * 32)
        self.refused("stage-1 does not contain the public key")

    def test_stage2_without_the_key_is_refused(self):
        self.refused("stage-2 body does not contain the public key",
                     stage2=os.path.join(V, "stage2_navixsm_v3.img"))

    def test_an_image_for_the_other_board_is_refused(self):
        self.refused("is for board 1", app=os.path.join(V, "app_nucleo_v7.img"))

    def test_an_app_in_the_stage2_position_is_refused(self):
        self.refused("has image type 2, not 1",
                     stage2=os.path.join(V, "app_navixsm_v7.img"))

    def test_a_stage2_in_the_app_position_is_refused(self):
        self.refused("has image type 1, not 2",
                     app=os.path.join(V, "stage2_withkey_navixsm_v3.img"))

    @unittest.skipUnless(HAVE_ED, "no Ed25519 library installed")
    def test_images_signed_by_another_key_are_refused(self):
        other = os.path.join(self.d, "other.pub")
        with open(other, "wb") as f:
            f.write(b"\x09" * 32)
        with open(self.s1, "wb") as f:
            f.write(b"\x00" * 100 + b"\x09" * 32)
        self.refused("not signed by", pubkey=other)

    def test_a_read_protected_part_is_refused_with_the_way_out(self):
        calls = []
        with self.assertRaisesRegex(pv.Refused, "optionbytes.py unlock"):
            pv.provision(self.args(), read_word=lambda loc, addr: 0x0FFF55EC,
                         mass_erase=lambda loc: calls.append(1))
        self.assertEqual(calls, [])

    def test_an_oversized_stage1_is_refused(self):
        with open(self.s1, "wb") as f:
            f.write(b"\x00" * 0x8001)
        self.refused("sectors 0-1 hold")


if __name__ == "__main__":
    unittest.main()
