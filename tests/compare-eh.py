#!/usr/bin/env python3
"""Compare two x86-64 KUnit bzImages built with compare-eh.c."""

import argparse
import os
import re
import signal
import subprocess
from pathlib import Path


def boot(image, params):
    cmd = ["qemu-system-x86_64", "-accel", "tcg", "-nodefaults", "-display",
           "none", "-serial", "stdio", "-no-reboot", "-kernel", image,
           "-append", ("console=ttyS0 " + params).strip()]
    for flag, key in (("-L", "QEMU_DATA_DIR"), ("-bios", "QEMU_BIOS")):
        if key in os.environ:
            cmd.extend((flag, os.environ[key]))
    lines = []
    with subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, errors="replace") as vm:
        signal.alarm(45)
        try:
            for line in vm.stdout:
                lines.append(line)
                if re.search(r"BUG:|WARNING:|Kernel panic|not ok \d+", line):
                    break
                if line.strip() == "ok 1 - pmp-four":
                    return "".join(lines).split("TAP version 14\n")[-1]
        finally:
            signal.alarm(0)
            vm.terminate()
            try:
                vm.wait(timeout=5)
            except subprocess.TimeoutExpired:
                vm.kill()
    raise RuntimeError("Missing test pass:\n" + "".join(lines[-60:]))


def check(log, local, limit):
    tests = re.findall(r"AB begin case=(\w+) retries_in=(\d+)\n(.*?)AB end (.*?)\n", log, re.S)
    if [t[0] for t in tests] != ["unsupported", "repeat", "supported", "fail_once"]:
        raise RuntimeError("Incomplete comparison:\n" + log)
    for name, previous, events, result in tests:
        one = local and name == "supported"
        fail = local and name == "fail_once"
        targets = [1] if one else [15, 0, 1, 2, 3]
        order = [f"{op}.{disk:02d}" for disk in targets for op in "HS"]
        if fail:
            order.insert(0, "H.01")
        actual = re.findall(r"AB ([HS]\.\d\d) rc=", events)
        ids = re.findall(r"AB ID\.(\d\d)", events)
        retries = "5" if limit and not local and name == "repeat" else previous
        if (actual != order or ids != (["01"] if one else ["00", "01", "02", "03"])
                or f"completed=1 retries_out={retries}/5" not in result
                or ("AB mock_fence=" in events) != local
                or ("AB H.01 rc=-5" in events) != fail):
            raise RuntimeError(f"{name} unexpected result: {result}\n{events}")
        print(f"{name:12} {' '.join(actual):55} {result}")


def timeout(signum, frame):
    raise TimeoutError("QEMU timeout")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("baseline", type=Path)
    cli.add_argument("candidate", type=Path)
    cli.add_argument("--out", type=Path, required=True)
    args = cli.parse_args()
    signal.signal(signal.SIGALRM, timeout)
    records = []
    for name, kernel, flags in [
            ("baseline", args.baseline, ""),
            ("patched-default", args.candidate, ""),
            ("retry-only", args.candidate, "libata.pmp_limit_read_retry=1"),
            ("local-only", args.candidate, "libata.pmp_local_read=1"),
            ("both", args.candidate, "libata.pmp_limit_read_retry=1 libata.pmp_local_read=1")]:
        print(name, flags)
        text = boot(kernel, flags)
        check(text, "pmp_local_read=1" in flags, "pmp_limit_read_retry=1" in flags)
        records.append(f"=== {name} | console=ttyS0 {flags}".rstrip() + " ===\n"
                       + "TAP version 14\n" + text)
    args.out.write_text("\n".join(records))
