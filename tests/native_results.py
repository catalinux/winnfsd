"""Publish the conditional native checks without hiding the suite exit code."""
import os
from pathlib import Path
import subprocess
import sys


def report(output, label, summary):
    cases = (
        ("Sparse WRITE >4 GiB", "PASS sparse WRITE ", "SKIP large WRITE: "),
        ("CP932 filesystem", "PASS CP932 CREATE/", "SKIP CP932 filesystem calls: "),
    )
    rows = [f"### Native checks ({label})", "", "| Case | Result |", "| --- | --- |"]
    complete = True
    for name, passed, skipped in cases:
        results = [line for line in output.splitlines() if line.startswith((passed, skipped))]
        if len(results) != 1:
            status = "FAIL (missing or ambiguous result)"
            complete = False
        elif results[0].startswith(skipped):
            status = "SKIP — " + results[0][len(skipped):]
        else:
            status = "PASS"
        rows.append(f"| {name} | {status} |")
    if summary:
        with Path(summary).open("a", encoding="utf-8") as stream:
            stream.write("\n".join(rows) + "\n\n")
    return complete


if __name__ == "__main__":
    win32 = sys.argv[1:] == ["--storage-win32"]
    command = ["cmd.exe", "/d", "/c", r"tests\run_tests.cmd"]
    if win32:
        command.append("--storage-win32")
    run = subprocess.run(command, cwd=Path(__file__).resolve().parents[1],
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    sys.stdout.buffer.write(run.stdout)
    complete = report(run.stdout.decode(errors="replace"), "Win32" if win32 else "x64",
                      os.getenv("GITHUB_STEP_SUMMARY"))
    sys.exit(run.returncode or int(not complete))
