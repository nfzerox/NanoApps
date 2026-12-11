"""Build and run the host test of the resident's Bluetooth serial link (tools/test_bt_link.c)."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
RES = ROOT / 'system/silver_resident'


@unittest.skipUnless(shutil.which('cc'), 'needs a host C compiler')
class BtLinkTests(unittest.TestCase):
    def test_link_against_simulated_device(self):
        with tempfile.TemporaryDirectory(prefix='bt-link-') as td:
            exe = Path(td) / 'test_bt_link'
            subprocess.run([
                'cc', '-std=c99', '-Wall', '-Wextra', '-Werror', '-O1', '-g',
                f'-I{RES}', f'-I{ROOT / "sdk"}',
                str(ROOT / 'tools/test_bt_link.c'), str(RES / 'bt_link.c'), str(RES / 'bt_rfcomm.c'),
                str(RES / 'bt_sdp.c'), str(ROOT / 'sdk/hb_bt.c'), '-o', str(exe),
            ], check=True)
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main()
