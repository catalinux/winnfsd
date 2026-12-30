"""Exercise two real MSVC builds in the same checkout and temporary directory."""
from concurrent.futures import ThreadPoolExecutor
import ctypes
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest
from unittest.mock import patch


def run_native(parent):
    # An environment variable overrides cmd's dynamic %RANDOM% in both runs.
    env = dict(os.environ, WINNFSD_TEST_WORKDIR=parent, RANDOM="1212")
    env.pop("WINNFSD_TEST_UNC_ROOT", None)
    env.pop("WINNFSD_RESTRICTED_UNC_ROOT", None)
    return subprocess.run(
        ["cmd.exe", "/d", "/c", r"tests\run_tests.cmd"],
        cwd=Path(__file__).resolve().parents[1], env=env, timeout=600,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")


@unittest.skipUnless(os.name == "nt", "requires Windows and MSVC")
class NativeRunnerTests(unittest.TestCase):
    def test_concurrent_runs(self):
        with tempfile.TemporaryDirectory(prefix="WinNFSd native ") as tmp:
            root = Path(tmp).resolve()
            short = ctypes.create_unicode_buffer(32768)
            size = ctypes.windll.kernel32.GetShortPathNameW(str(root), short, len(short))
            self.assertTrue(0 < size < len(short))
            alias = Path(short.value)
            self.assertTrue(alias.samefile(root))
            if alias == root:
                print("SKIP 8.3 alias unavailable, testing concurrency with two long paths")

            occupied = root / "winnfsd-1212-1212-1"
            occupied.mkdir()
            marker = occupied / "keep.txt"
            marker.write_bytes(b"untouched")
            # Local builds must ignore both inherited SMB fixtures. Invalid
            # local values make an accidental share run fail without network I/O.
            with (
                patch.dict(os.environ, WINNFSD_TEST_UNC_ROOT="invalid-local-root",
                           WINNFSD_RESTRICTED_UNC_ROOT="invalid-restricted-root"),
                ThreadPoolExecutor(max_workers=2) as pool,
            ):
                runs = list(pool.map(run_native, [str(root), str(alias)]))

            workspaces = set()
            for run in runs:
                self.assertEqual(run.returncode, 0, run.stdout)
                self.assertIn("5/5 suites passed", run.stdout)
                match = re.search(r'Test workspace "([^"]+)"', run.stdout)
                self.assertIsNotNone(match, run.stdout)
                workspaces.add(Path(match.group(1)).name)
            self.assertEqual(workspaces, {"winnfsd-1212-1212-2", "winnfsd-1212-1212-3"})
            self.assertEqual(marker.read_bytes(), b"untouched")
            self.assertEqual(list(root.iterdir()), [occupied])

if __name__ == "__main__":
    unittest.main()
