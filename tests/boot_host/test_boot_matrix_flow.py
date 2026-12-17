"""The update rows of tools/boot_matrix.py, driven against the simulated loader.

No board is involved: flashing, resetting and the console are replaced, and the
loader is the same simulator the library tests use. What this checks is the
script's own flow -- that every row ends in the state it claims -- so a typo does
not cost a bench session.
"""
import argparse
import io
import os
import sys
import unittest
from contextlib import redirect_stdout

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "..", "tools"))
sys.path.insert(0, os.path.join(HERE, "..", "..", "tools", "boot_host"))

try:
    import serial  # noqa: F401  (boot_matrix imports it at module level)
except ImportError:
    serial = None

import test_navhal_boot as tb  # noqa: E402

if serial is not None:
    import boot_matrix as bm  # noqa: E402


class Wire:
    """A transport onto the one simulated loader, whatever 'port' is opened."""

    def __init__(self, dev):
        self.dev = dev

    def write(self, b): self.dev.write(b)
    def flush(self): pass
    def read(self, n): return self.dev.read(n)
    def set_timeout(self, t): pass
    def close(self): pass


@unittest.skipIf(serial is None, "pyserial not installed")
class UpdateRows(unittest.TestCase):
    def run_rows(self, **kw):
        dev = tb.FakeLoader(stage=2, board=2)
        seen = {"resets": 0}
        saved = (bm.flash, bm.reset, bm.console, bm.Port, bm.find_cdc, bm.subprocess.run)

        def reset(loc):
            dev.erased, dev.next_off, dev.crc = False, 0, 0xFFFFFFFF
            dev.rx = dev.out = b""

        def console(port, secs, stop=None):
            if dev.resets > seen["resets"]:
                seen["resets"] = dev.resets
                return ["app: running"]
            return ["stage2: update mode"]

        bm.flash = lambda loc, path, addr: None
        bm.reset = reset
        bm.console = console
        bm.Port = lambda path, baud=115200: Wire(dev)
        bm.find_cdc = lambda product, exclude, seconds=15: "/dev/ttyACM9"
        bm.subprocess.run = lambda *a_, **k_: reset(None)
        a = argparse.Namespace(
            location="1-1", key=os.path.join(HERE, "no.sec"),
            pubkey=os.path.join(tb.VEC_DIR, tb.VEC["public_key_file"]),
            board="navixsm_f401re", cdc=kw.get("cdc", False),
            power_cycle_cmd=kw.get("power"))
        out = io.StringIO()
        try:
            with redirect_stdout(out):
                fails, n = bm.update_rows(
                    a, "/dev/ttyACM0", "/tmp",
                    os.path.join(tb.VEC_DIR, "stage2_navixsm_v3.img"),
                    os.path.join(tb.VEC_DIR, "app_navixsm_v7.img"))
        finally:
            (bm.flash, bm.reset, bm.console, bm.Port, bm.find_cdc,
             bm.subprocess.run) = saved
        return fails, n, out.getvalue()

    def test_uart_rows_all_pass(self):
        fails, n, out = self.run_rows()
        self.assertEqual(fails, 0, out)
        self.assertEqual(n, 4, out)          # upload, resume, reset x2
        self.assertIn("erase of the app partition", out)

    def test_without_a_console_the_cdc_rows_run_from_swd_and_usb(self):
        """No UART: rows are read from VTOR and the USB product string, and the
        update rows run over CDC only."""
        dev = tb.FakeLoader(stage=2, board=2)
        st = {"app": False, "seen": 0}
        saved = (bm.flash, bm.reset, bm.read_vtor, bm.Port, bm.find_cdc, bm.console)

        def reset(loc):
            dev.erased, dev.next_off, dev.crc = False, 0, 0xFFFFFFFF
            dev.rx = dev.out = b""
            st["app"] = False
            st["seen"] = dev.resets     # an R sent after this reset starts the app

        def vtor(loc):
            if dev.resets > st["seen"]:
                st["app"] = True
            return bm.APP_VTOR if st["app"] else 0x08010200

        bm.flash = lambda loc, path, addr: None
        bm.reset = reset
        bm.read_vtor = vtor
        bm.console = lambda *a_, **k_: self.fail("the console must not be read")
        bm.Port = lambda path, baud=115200: Wire(dev)
        bm.find_cdc = lambda product, exclude, seconds=15: (
            None if (st["app"] or "Loader 1" in product) else "/dev/ttyACM9")
        a = argparse.Namespace(
            location="1-1", key=os.path.join(HERE, "no.sec"),
            pubkey=os.path.join(tb.VEC_DIR, tb.VEC["public_key_file"]),
            board="navixsm_f401re", cdc=False, no_uart=True, power_cycle_cmd=None)
        out = io.StringIO()
        try:
            with redirect_stdout(out):
                fails, n = bm.update_rows(
                    a, None, "/tmp",
                    os.path.join(tb.VEC_DIR, "stage2_navixsm_v3.img"),
                    os.path.join(tb.VEC_DIR, "app_navixsm_v7.img"))
        finally:
            (bm.flash, bm.reset, bm.read_vtor, bm.Port, bm.find_cdc,
             bm.console) = saved
        self.assertEqual(fails, 0, out.getvalue())
        self.assertEqual(n, 4, out.getvalue())     # upload, resume, reset x2, CDC only
        self.assertIn("UART update rows: not run", out.getvalue())

    def test_cdc_and_power_rows_are_added_when_asked(self):
        fails, n, out = self.run_rows(cdc=True, power="true")
        self.assertEqual(fails, 0, out)
        self.assertEqual(n, 12, out)         # (2 + 2 + 2) per transport


if __name__ == "__main__":
    unittest.main()
