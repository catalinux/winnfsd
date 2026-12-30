"""Check failure handling without a running server, share or hypervisor."""
import contextlib
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from run_integration import Run
from native_results import report


class IntegrationRunnerTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.base = Path(folder.name)
        self.logs = self.base / "logs"
        self.logs.mkdir()
        self.run_tests = Run(self.base, self.logs, 30000)

    def test_unc_requires_share_results_and_reports_conditional_cases(self):
        scratch = self.base / "scratch"
        scratch.mkdir()
        local = ("PASS sparse WRITE across and above 4 GiB\nPASS CP932 CREATE/LOOKUP\n"
                 "PASS creation retry: rollback permitted\nPASS creation retry: injected DELETE denial\n")
        markers = ("/unc-extended", "PASS UNC sweep", "PASS UNC creation retry: rollback and injected denial")
        for index, missing in enumerate((*markers, None)):
            output = local + "\n".join(line for line in markers if line != missing)
            summary = self.base / f"summary-{index}.md"
            with (
                self.subTest(missing=missing),
                patch.dict(os.environ, GITHUB_STEP_SUMMARY=str(summary)),
                patch("run_integration.tempfile.TemporaryDirectory", return_value=contextlib.nullcontext(str(scratch))),
                patch.object(self.run_tests, "check_ports"),
                patch.object(self.run_tests, "command", return_value=output) as cmd,
            ):
                if missing:
                    with self.assertRaisesRegex(RuntimeError, "UNC checks did not run"):
                        self.run_tests.unc(r"\\server\share")
                    self.assertEqual(cmd.call_count, 1)
                else:
                    self.run_tests.unc(r"\\server\share")
                    self.assertEqual(cmd.call_args.args[0], "node-unc")
                text = summary.read_text(encoding="utf-8")
                self.assertIn("Sparse WRITE >4 GiB | PASS", text)
                self.assertIn("CP932 filesystem | PASS", text)

    def test_failed_unc_native_run_reports_partial_log_and_preserves_error(self):
        scratch = self.base / "export"
        scratch.mkdir()
        for timeout in (False, True):
            summary = self.base / f"summary-{timeout}.md"

            def fail_native(args, *, env, stdout, **options):
                self.assertEqual(env["WINNFSD_TEST_UNC_ROOT"], str(scratch))
                self.assertNotIn("WINNFSD_RESTRICTED_UNC_ROOT", env)
                stdout.write(b"PASS sparse WRITE across and above 4 GiB\r\n")
                if timeout:
                    raise subprocess.TimeoutExpired(args, options["timeout"])
                return subprocess.CompletedProcess(args, 17)

            with (
                self.subTest(timeout=timeout),
                patch.dict(os.environ, GITHUB_STEP_SUMMARY=str(summary),
                           WINNFSD_RESTRICTED_UNC_ROOT="reserved-for-manual-tests"),
                patch("run_integration.tempfile.TemporaryDirectory", return_value=contextlib.nullcontext(str(scratch))),
                patch("run_integration.sp.run", side_effect=fail_native) as command,
            ):
                runner = Run(self.base, self.logs, 30000)
                if timeout:
                    with self.assertRaises(subprocess.TimeoutExpired):
                        runner.unc(r"\\server\share")
                else:
                    with self.assertRaisesRegex(RuntimeError, "native-unc exited 17"):
                        runner.unc(r"\\server\share")
                command.assert_called_once()
                text = summary.read_text(encoding="utf-8")
                self.assertIn("Sparse WRITE >4 GiB | PASS", text)
                self.assertIn("CP932 filesystem | FAIL", text)

    def test_native_summary_distinguishes_skips_and_missing_checks(self):
        summary = self.base / "summary.md"
        passed = "PASS sparse WRITE across and above 4 GiB\nPASS CP932 CREATE/LOOKUP\n"
        self.assertTrue(report(passed, "Win32", summary))
        skipped = "SKIP large WRITE: sparse files unavailable\nSKIP CP932 filesystem calls: ACP mismatch\n"
        self.assertTrue(report(skipped, "x64", summary))
        self.assertFalse(report("PASS sparse WRITE only\n", "incomplete", summary))
        self.assertFalse(report(passed + skipped, "conflict", None))
        text = summary.read_text(encoding="utf-8")
        self.assertIn("CP932 filesystem | PASS", text)
        self.assertIn("SKIP — sparse files unavailable", text)
        self.assertIn("SKIP — ACP mismatch", text)
        self.assertIn("CP932 filesystem | FAIL", text)

    def test_local_directory_is_not_an_unc_share(self):
        with self.assertRaisesRegex(ValueError, "standard UNC"):
            self.run_tests.unc(str(self.base))

    def test_linux_retries_require_bounded_jukebox_per_procedure(self):
        log = self.logs / "vagrant-server.log"
        plain = "[12:34:56] NFS READDIR large  JUKEBOX\n"
        plus = "[12:34:57] NFS READDIRPLUS large  JUKEBOX\n"
        for a, b in ((0, 0), (8, 10), (9, 11), (11, 9), (10, 8)):
            log.write_text(plain * a + plus * b)
            with self.assertRaisesRegex(RuntimeError, "JUKEBOX"):
                Run.check_retries(log)
        log.write_text(plain * 9 + plus * 10 + "[12:35:02] NFS READDIRPLUS JUKEBOX-test/large  \n")
        self.assertEqual(Run.check_retries(log), {"READDIR": 9, "READDIRPLUS": 10})

    def test_failed_guest_is_destroyed_in_its_own_environment(self):
        calls = []

        def command(name, args, *, cwd=None, env=None, **options):
            calls.append(name)
            if name == "vagrant-suite":
                return "PASS Git\nPASS Composer\n"
            self.assertEqual(cwd, self.logs / "guest")
            self.assertNotIn("VAGRANT_CWD", env)
            self.assertNotIn("VAGRANT_DOTFILE_PATH", env)
            self.assertEqual(env["VAGRANT_NO_PLUGINS"], "1")
            vm_id = cwd / ".vagrant/machines/default/virtualbox/id"
            if name == "up":
                vm_id.parent.mkdir(parents=True)
                vm_id.write_text("test-only")
            elif name == "destroy":
                vm_id.unlink()

        overrides = {"VAGRANT_CWD": "other", "VAGRANT_DOTFILE_PATH": "other"}
        with patch.dict(os.environ, overrides), patch("run_integration.sp.check_output", return_value=b""), \
                patch.object(Run, "command", side_effect=command), \
                patch.object(Run, "prepare_guest_export"), \
                patch.object(Run, "server", return_value=contextlib.nullcontext()):
            with self.assertRaisesRegex(RuntimeError, "No result for Connectathon b"):
                Run(self.base, self.logs, 30000).vagrant()
        self.assertEqual(calls, ["up", "vagrant-suite", "destroy"])


if __name__ == "__main__":
    unittest.main()
