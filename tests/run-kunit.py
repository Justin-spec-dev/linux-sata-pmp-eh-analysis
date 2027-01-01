#!/usr/bin/env python3
"""Build a disposable x86_64 test kernel from a patched Linux 5.10.276 tree."""

import argparse
import os
from pathlib import Path
import re
import signal
import subprocess
import tempfile


def build(source, output, jobs):
    def make(target):
        subprocess.run(["make", "-s", f"-j{jobs}", f"O={output}", target],
                       cwd=source, check=True)

    make("tinyconfig")
    enable = """64BIT PRINTK PCI BLOCK SCSI BLK_DEV_SD ATA SATA_PMP SATA_AHCI
                KALLSYMS TTY SERIAL_8250 SERIAL_8250_CONSOLE KUNIT
                KERNEL_GZIP HIGH_RES_TIMERS SATA_PMP_KUNIT_TEST""".split()
    flags = [item for name in enable for item in ("-e", name)]
    config = output / ".config"
    subprocess.run(["scripts/config", "--file", config, *flags, "-d", "KERNEL_XZ"],
                   cwd=source, check=True)
    make("olddefconfig")
    if "CONFIG_SATA_PMP_KUNIT_TEST=y" not in config.read_text().splitlines():
        raise SystemExit("Missing CONFIG_SATA_PMP_KUNIT_TEST; apply all five patches first.")
    make("bzImage")
    return output / "arch/x86/boot/bzImage"


def timeout(signum, frame):
    raise TimeoutError("No KUnit result within 60 seconds")


def test(kernel):
    cmd = ["qemu-system-x86_64", "-accel", "tcg", "-nodefaults", "-display", "none",
           "-serial", "stdio", "-no-reboot", "-kernel", kernel, "-append", "console=ttyS0"]
    if os.getenv("QEMU_DATA_DIR"):
        cmd += ["-L", os.environ["QEMU_DATA_DIR"]]
    if os.getenv("QEMU_BIOS"):
        cmd += ["-bios", os.environ["QEMU_BIOS"]]
    signal.signal(signal.SIGALRM, timeout)
    passed = set()
    started = False
    with subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, errors="replace") as vm:
        signal.alarm(60)
        try:
            for line in vm.stdout:
                print(line, end="", flush=True)
                if re.search(r"WARNING:|BUG:|Kernel panic|not ok \d+", line):
                    raise SystemExit("Kernel diagnostic or failing test")
                if "# Subtest: ata-pmp-read" in line:
                    started = True
                if started:
                    case = re.fullmatch(r"ok (\d+) - pmp_\w+_test", line.strip())
                    if case:
                        passed.add(int(case[1]))
                    if re.fullmatch(r"ok \d+ - ata-pmp-read", line.strip()):
                        if passed != set(range(1, 13)):
                            raise SystemExit(f"Incomplete KUnit output: {passed}")
                        return
            raise SystemExit("Guest ended without a passing ata-pmp-read suite")
        finally:
            # KUnit executes before rootfs mounting. No disk or initramfs is needed.
            signal.alarm(0)
            vm.terminate()
            try:
                vm.wait(timeout=5)
            except subprocess.TimeoutExpired:
                vm.kill()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    inp = parser.add_mutually_exclusive_group(required=True)
    inp.add_argument("--source", type=Path, help="patched kernel source")
    inp.add_argument("--kernel", type=Path, help="already built KUnit bzImage")
    parser.add_argument("-j", type=int, default=4)
    args = parser.parse_args()
    if args.kernel:
        test(args.kernel)
    else:
        with tempfile.TemporaryDirectory(prefix="pmp-kunit-") as tmp:
            test(build(args.source.resolve(), Path(tmp).resolve(), args.j))
