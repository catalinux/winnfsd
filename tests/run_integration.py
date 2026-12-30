"""Run the Windows integration tests against disposable loopback servers."""
import argparse
import contextlib
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess as sp
import sys
import tempfile
import time
import unittest
import xml.etree.ElementTree as ET

import rpc_tcp_test
from native_results import report

TESTS = Path(__file__).resolve().parent
LAB = TESTS / "integration"
SUITES = ("node", "python", "unc", "vagrant")


class Run:
    def __init__(self, work, logs, offset):
        self.work, self.logs = work, logs
        self.ports = [base + offset for base in (111, 1058, 2049)]
        self.exe = work / "WinNFSd.exe"
        self.env = dict(os.environ, WINNFSD_TEST_PORT_OFFSET=str(offset),
                        CODEX_TEST_SERVER_EXE=str(self.exe), WINNFSD_TEST_CP932="0")
        for key in ("CODEX_TEST_EXPORT_PATH", "WINNFSD_TEST_UNC_ROOT", "WINNFSD_TEST_WORKDIR",
                    "WINNFSD_RESTRICTED_UNC_ROOT"):
            self.env.pop(key, None)

    def command(self, name, args, *, env=None, cwd=None, timeout=120, data=None, expected_exit=0):
        print(f"  {name}", flush=True)
        log = self.logs / (name + ".log")
        with log.open("wb") as stream:
            result = sp.run(args, cwd=cwd or self.work, env=env or self.env, input=data,
                            stdout=stream, stderr=sp.STDOUT, timeout=timeout)
        output = log.read_text(encoding="utf-8", errors="replace")
        if result.returncode != expected_exit:
            raise RuntimeError(f"{name} exited {result.returncode}, expected {expected_exit}\n{output[-1200:]}")
        return output

    def build(self):
        for folder, patterns in (("src", ("*.h", "*.hh")),
                                 ("tests", ("*.cpp", "*.js", "cp932.manifest", "run_tests.cmd"))):
            dest = self.work / folder
            dest.mkdir()
            for pattern in patterns:
                for source in (TESTS.parent / folder).glob(pattern):
                    shutil.copyfile(source, dest / source.name)
        project = ET.parse(TESTS.parent / "src/WinNFSd.vcxproj")
        for item in project.findall(".//{*}ClCompile[@Include]"):
            filename = item.attrib["Include"]
            shutil.copyfile(TESTS.parent / "src" / filename, self.work / "src" / Path(filename).name)
        (self.work / "build-codex").mkdir()
        shutil.copyfile(LAB / "build.cmd", self.work / "build.cmd")
        self.command("build", ["cmd.exe", "/d", "/c", "build.cmd"], timeout=300)

    def check_ports(self):
        for port in self.ports:
            for kind in (socket.SOCK_STREAM, socket.SOCK_DGRAM):
                with socket.socket(socket.AF_INET, kind) as sock:
                    sock.bind(("127.0.0.1", port))

    def check_startup(self, export):
        self.check_ports()
        version = self.command("startup-version", [self.exe, "-version"], timeout=15)
        if "WinNFSd dev [local]" not in version.splitlines() or "Listening on" in version:
            raise RuntimeError(f"Unexpected version output: {version}")

        def rejected(name, args, diagnostic):
            output = self.command("startup-" + name, [self.exe, "-addr", "127.0.0.1", *args],
                                  data=b"quit\n", timeout=15, expected_exit=1)
            if diagnostic not in output or "daemon started" in output or "Listening on" in output:
                raise RuntimeError(f"{name} did not fail before startup\n{output[-1200:]}")

        for args in (["-id"], ["-id", "1000"], ["-log"], ["-addr"], ["-pathFile"]):
            rejected("missing" + "-".join(args), args, f"Missing argument for {args[0]}.")
        for name, args in (
            ("uid", ["-id", "abc", "1"]), ("gid", ["-id", "0", "12x"]),
            ("negative", ["-id", "-1", "0"]), ("overflow", ["-id", "1", "4294967296"]),
            ("empty", ["-id", "", "1"]), ("log", ["-log", "maybe"]),
            ("ip", ["-addr", "127.0.0.256"]), ("short-ip", ["-addr", "127.1"]),
            ("broadcast", ["-addr", "255.255.255.255"]),
            ("unknown", ["-bogus"]),
        ):
            rejected(name, [*args, export, "/lab"], args[0])
        rejected("extra", [export, "/lab", "extra"], "Too many arguments")
        paths = self.work / "paths.txt"
        paths.write_text("# no exports\n\n", encoding="ascii")
        rejected("empty-file", ["-pathFile", paths], "No valid exports")
        paths.write_text(f"{export} > invalid\n{export}>\n{export}>/lab>typo\n", encoding="ascii")
        rejected("invalid-file", ["-pathFile", paths], "No valid exports")
        for name, path, alias in (("bad-alias", export, "invalid"), ("dot-alias", export, "/../bad"),
                                  ("not-directory", paths, "/lab"), ("missing-path", export / "absent", "/lab")):
            rejected(name, [path, alias], "Invalid export")
        paths.write_text(f"# comment\n{export} > invalid\n{export} > /lab\n", encoding="ascii")
        for name, args in (("mixed", ["-pathFile", paths]), ("implicit", [export]),
                           ("cwd", [".", "/lab"]), ("implicit-cwd", ["."])):
            output = self.command("startup-" + name, [self.exe, "-addr", "127.0.0.1", "-id", "0", "4294967295",
                                                       "-log", "ON", *args], data=b"quit\n", timeout=15)
            if "Listening on 127.0.0.1" not in output or "Path #1" not in output:
                raise RuntimeError(f"{name} did not register a usable export\n{output[-1200:]}")
            self.check_ports()
        for port in self.ports:
            for protocol, kind in (("TCP", socket.SOCK_STREAM), ("UDP", socket.SOCK_DGRAM)):
                with socket.socket(socket.AF_INET, kind) as blocker:
                    blocker.bind(("127.0.0.1", port))
                    if kind == socket.SOCK_STREAM:
                        blocker.listen()
                    name = f"startup-{protocol}-{port}"
                    output = self.command(name, [self.exe, "-addr", "127.0.0.1", export, "/lab"],
                                          data=b"quit\n", timeout=15, expected_exit=1)
                    if f"{protocol} port {port}" not in output or "Listening on" in output:
                        raise RuntimeError(f"{name} did not report the failed endpoint\n{output[-1200:]}")
                # All earlier listeners must be available again after a partial startup.
                self.check_ports()

    @contextlib.contextmanager
    def server(self, name, export, *, log_requests=False):
        self.check_ports()
        with (self.logs / f"{name}-server.log").open("wb") as log:
            proc = sp.Popen([self.exe, "-addr", "127.0.0.1", "-log", "on" if log_requests else "off",
                             "-id", "1000", "1000", export, "/lab"],
                            cwd=self.work, stdin=sp.PIPE, stdout=log, stderr=sp.STDOUT)
            try:
                for _ in range(30):
                    if proc.poll() is not None:
                        raise RuntimeError(f"{name} server exited before startup")
                    lines = sp.check_output(["netstat", "-ano", "-p", "tcp"], text=True).splitlines()
                    owned = {r[1] for r in map(str.split, lines) if len(r) == 5
                             and r[3] == "LISTENING" and r[4] == str(proc.pid)}
                    if all(f"127.0.0.1:{port}" in owned for port in self.ports):
                        break
                    time.sleep(0.2)
                else:
                    raise RuntimeError("Test server did not acquire its loopback ports")
                yield proc.pid
                if proc.poll() is not None:
                    raise RuntimeError(f"{name} server exited during tests")
            finally:
                if proc.poll() is None:
                    try:
                        proc.communicate(b"quit\ny\n", timeout=5)
                    except sp.TimeoutExpired:
                        proc.kill()
                        proc.wait()
            if proc.returncode != 0:
                raise RuntimeError(f"{name} server exited {proc.returncode} after quit")

    def node(self):
        self.check_ports()
        self.command("rpc-node", ["node", "tests/rpc_tcp_node_test.js"])
        for suffix in ("", "932"):
            self.check_ports()
            env = dict(self.env, CODEX_TEST_SERVER_EXE=str(self.work / f"WinNFSd{suffix}.exe"),
                       WINNFSD_TEST_CP932="1" if suffix else "0")
            self.command("junction" + suffix, ["node", "tests/junction_isolation_test.js"], env=env)

    def python(self):
        cases = unittest.defaultTestLoader.getTestCaseNames(rpc_tcp_test.RpcTcpTests)
        if not cases:
            raise RuntimeError("No RPC tests discovered")
        export = self.work / "python-export"
        export.mkdir()
        self.check_startup(export)
        with self.server("python", export) as pid:
            for case in cases:
                self.command(case, [sys.executable, "-B", TESTS / "rpc_tcp_test.py",
                                    "--case", case, "--pid", str(pid), "--port", str(self.ports[0])])

    def unc(self, root):
        if not root:
            # Keep the UNC fixture beside this run's logs, separate from the binaries.
            if not self.logs.drive.endswith(":"):
                raise ValueError("Specify --unc-root for a checkout on a network drive")
            root = rf"\\localhost\{self.logs.drive[0]}$" + str(self.logs)[2:]
        if not root.startswith("\\\\") or root.startswith(("\\\\?\\", "\\\\.\\")):
            raise ValueError("Use a standard UNC path such as " + r"\\server\share\tests")
        with tempfile.TemporaryDirectory(prefix="unc-test-", dir=root) as export:
            print(f"  UNC export parent length: {len(export)}", flush=True)
            env = dict(self.env, WINNFSD_TEST_UNC_ROOT=export, CODEX_TEST_EXPORT_PATH=export)
            try:
                output = self.command("native-unc", ["cmd.exe", "/d", "/c", r"tests\run_tests.cmd"],
                                      env=env, timeout=600)
            except (RuntimeError, sp.TimeoutExpired):
                report((self.logs / "native-unc.log").read_text(errors="replace"),
                       "UNC", os.getenv("GITHUB_STEP_SUMMARY"))
                raise
            complete = report(output, "UNC", os.getenv("GITHUB_STEP_SUMMARY"))
            if (not complete or "/unc-extended" not in output or "UNC mount integration skipped" in output
                    or "PASS UNC sweep" not in output
                    or "PASS UNC creation retry: rollback and injected denial" not in output.splitlines()):
                raise RuntimeError("Native UNC checks did not run")
            self.check_ports()
            self.command("node-unc", ["node", "tests/rpc_tcp_node_test.js"], env=env)

    def prepare_guest_export(self, export):
        for i in range(4):
            folder = export / f"sub-{i}"
            folder.mkdir()
            (folder / "marker").write_text(f"{self.work.name}-{i}", encoding="ascii")
        # Build on the host. The mounted client must see exactly these names.
        large = export / "large"
        large.mkdir()
        for i in range(33000):
            (large / f"{i:05d}").touch()

    @staticmethod
    def check_retries(log):
        # A complete listing alone could be a cache hit, or hide repeated stalls.
        counts = {"READDIR": 0, "READDIRPLUS": 0}
        with log.open(encoding="utf-8", errors="replace") as stream:
            for line in stream:
                if line.rstrip().endswith(" JUKEBOX"):
                    for proc in counts:
                        if f"NFS {proc} " in line:
                            counts[proc] += 1
        for proc, count in counts.items():
            # Nine cold windows. The last reader may need a second retry
            # if no earlier reader left a usable predecessor.
            if not 9 <= count <= 10:
                raise RuntimeError(f"Expected 9-10 {proc} JUKEBOX replies, got {count}")
        return counts

    def vagrant(self):
        # Keep the VM metadata available for recovery if destruction fails.
        guest = self.logs / "guest"
        guest.mkdir()
        shutil.copyfile(LAB / "Vagrantfile", guest / "Vagrantfile")
        env = {k: v for k, v in self.env.items()
               if not k.startswith("VAGRANT_") or k == "VAGRANT_HOME"}
        env.update(VAGRANT_NO_PLUGINS="1", VAGRANT_CHECKPOINT_DISABLE="1",
                   VAGRANT_BOX_UPDATE_CHECK_DISABLE="1")

        def vagrant(name, *args):
            return self.command(name, ["vagrant", *args], env=env, cwd=guest, timeout=600)

        try:
            try:
                vagrant("up", "up", "--provider=virtualbox", "--no-provision")
            except RuntimeError as error:
                # VirtualBox can report "unknown" briefly during the first boot.
                if "'unknown' state" not in str(error):
                    raise
                time.sleep(15)
                vagrant("up-retry", "up", "--provider=virtualbox", "--no-provision")
            config = self.work / "ssh.config"
            config.write_bytes(sp.check_output(["vagrant", "ssh-config"], env=env,
                                               cwd=guest, timeout=90))
            export = self.work / "guest-export"
            export.mkdir()
            (export / "marker").write_text(self.work.name, encoding="ascii")
            self.prepare_guest_export(export)
            ssh = ["ssh.exe", "-F", config, "-o", "BatchMode=yes", "-o", "ExitOnForwardFailure=yes",
                   "-o", "ServerAliveInterval=20"]
            for port in self.ports[1:]:
                ssh += ["-R", f"127.0.0.1:{port}:127.0.0.1:{port}"]
            ssh += ["default", "cat > /tmp/wn-suite.sh && bash /tmp/wn-suite.sh "
                    f"{self.ports[1]} {self.ports[2]} {self.work.name}"]
            with self.server("vagrant", export, log_requests=True):
                output = self.command("vagrant-suite", ssh, timeout=2400,
                                      data=(LAB / "guest.sh").read_bytes().replace(b"\r\n", b"\n"))
                for check in ("Connectathon b", "Connectathon g", "Connectathon s",
                              "Connectathon l", "Git", "Composer", "Linux RENAME",
                              "Linux links and names", "Linux concurrent MOUNT",
                              "Linux listing READDIR", "Linux listing READDIRPLUS"):
                    if f"PASS {check}" not in output.splitlines():
                        raise RuntimeError(f"No result for {check}")
                for line in output.splitlines():
                    if "WARNING!" in line or "skipping test" in line or "not available" in line:
                        print("  " + line.strip())
            counts = self.check_retries(self.logs / "vagrant-server.log")
            print(f"  PASS Linux listings, JUKEBOX replies {counts}")
        finally:
            if (guest / ".vagrant/machines/default/virtualbox/id").is_file():
                vagrant("destroy", "destroy", "-f", "default")
                if (guest / ".vagrant/machines/default/virtualbox/id").exists():
                    raise RuntimeError(f"VM cleanup incomplete in {guest}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--suites", nargs="+", choices=SUITES, default=SUITES)
    parser.add_argument("--offset", type=int, default=30000)
    parser.add_argument("--unc-root", default=os.environ.get("WINNFSD_TEST_UNC_ROOT"),
                        help="Writable UNC directory (default: local drive share for the run logs)")
    args = parser.parse_args()
    if not 1 <= args.offset <= 65535 - 2049:
        parser.error("--offset must be between 1 and 63486")
    if os.name != "nt":
        parser.error("WinNFSd integration requires Windows")

    parent = TESTS.parent / "build" / "integration"
    parent.mkdir(parents=True, exist_ok=True)
    logs = Path(tempfile.mkdtemp(prefix="run-", dir=parent))
    print(f"Logs: {logs}", flush=True)
    results = {}
    with tempfile.TemporaryDirectory(prefix="wn-") as work:
        run = Run(Path(work), logs, args.offset)
        steps = {"build": run.build, "node": run.node, "python": run.python,
                 "unc": lambda: run.unc(args.unc_root), "vagrant": run.vagrant}
        for name in ("build", *dict.fromkeys(args.suites)):
            start = time.monotonic()
            try:
                steps[name]()
                status = "PASS"
            except (OSError, ValueError, RuntimeError, sp.SubprocessError) as error:
                print(error, file=sys.stderr)
                status = "FAIL"
            results[name] = dict(status=status, seconds=round(time.monotonic() - start, 2))
            print(f"[{status}] {name}", flush=True)
            (logs / "results.json").write_text(json.dumps(results, indent=2), encoding="utf-8")
            if name == "build" and status == "FAIL":
                break
    return int(any(r["status"] != "PASS" for r in results.values()))


if __name__ == "__main__":
    sys.exit(main())
