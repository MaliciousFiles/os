#!/usr/bin/env python3
"""Boot the dedicated PlaybackState test kernel; never run SpinLock on the host."""

import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
BUILD = ROOT / "build/playback-state-tests"
PREFERRED_QEMU = Path("/u/gheith/public/tools26/bin/qemu-system-x86_64")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--smp", nargs="+", type=int, choices=range(1, 65), default=[1, 4])
    parser.add_argument("--timeout", type=int, choices=range(1, 61), default=45)
    parser.add_argument("--build", type=Path, default=BUILD,
                        help="test build directory (relative to the repository root)")
    parser.add_argument("--qemu", default=str(PREFERRED_QEMU) if PREFERRED_QEMU.is_file()
                        else shutil.which("qemu-system-x86_64"))
    args = parser.parse_args()
    build = args.build if args.build.is_absolute() else ROOT / args.build
    image = build / "boot.img"
    if not image.is_file():
        parser.error("build the test image first: make -f tests/audio/Makefile")
    if not args.qemu:
        parser.error("qemu-system-x86_64 is unavailable; supply --qemu")

    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ-")
    run_dir = Path(tempfile.mkdtemp(prefix=f"run-{stamp}", dir=build))
    print(f"Artifacts: {run_dir.relative_to(ROOT)}", flush=True)
    results = []
    for index, cores in enumerate(args.smp):
        stem = f"smp{cores}-{index + 1}"
        serial = run_dir / f"{stem}.serial.log"
        console = run_dir / f"{stem}.qemu.log"
        command = [args.qemu, "-no-reboot", "-accel", "tcg,thread=multi",
                   "-machine", "q35", "-cpu", "max", "-smp", str(cores),
                   "-m", "128m", "-display", "none", "-monitor", "none",
                   "-serial", f"file:{serial}", "-serial", "null",
                   "-drive", f"file={image},index=0,media=disk,format=raw,file.locking=off",
                   "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04"]
        (run_dir / f"{stem}.command.txt").write_text(shlex.join(command) + "\n")
        timed_out = False
        error = None
        returncode = None
        print(f"Booting SMP={cores}, timeout={args.timeout}s", flush=True)
        with console.open("wb") as output:
            try:
                completed = subprocess.run(command, cwd=ROOT, stdin=subprocess.DEVNULL,
                                           stdout=output, stderr=subprocess.STDOUT,
                                           timeout=args.timeout, check=False)
                returncode = completed.returncode
            except subprocess.TimeoutExpired:
                timed_out = True
            except OSError as exc:
                error = str(exc)
        text = serial.read_text(errors="replace") if serial.exists() else ""
        for line in text.splitlines():
            if "[playback-state]" in line or "assertion failed:" in line:
                print(line, flush=True)
        summary = re.search(r"\[playback-state\] SUMMARY checks=(\d+) failures=(\d+)", text)
        # shutdown() writes zero to isa-debug-exit: QEMU's normal status is 1.
        passed = (not timed_out and error is None and returncode == 1
                  and summary is not None and int(summary[1]) > 0 and int(summary[2]) == 0
                  and f"[playback-state] BEGIN cores={cores}\n" in text
                  and "PROCESSOR SHUTDOWN" in text
                  and "assertion failed:" not in text
                  and "[playback-state] FAIL " not in text)
        result = {"smp": cores, "passed": passed, "timed_out": timed_out,
                  "qemu_status": returncode, "error": error,
                  "checks": int(summary[1]) if summary else None,
                  "failures": int(summary[2]) if summary else None,
                  "serial_log": str(serial.relative_to(ROOT)),
                  "qemu_log": str(console.relative_to(ROOT))}
        results.append(result)
        print(f"SMP={cores}: {'PASS' if passed else 'FAIL'} "
              f"(qemu_status={returncode}, timeout={timed_out}, "
              f"checks={result['checks']}, failures={result['failures']})", flush=True)
        if error:
            print(error, flush=True)
        if not summary or timed_out:
            print(f"Inspect {serial.relative_to(ROOT)} and {console.relative_to(ROOT)}", flush=True)
    (run_dir / "results.json").write_text(json.dumps(results, indent=2) + "\n")
    return 0 if all(result["passed"] for result in results) else 1


if __name__ == "__main__":
    raise SystemExit(main())
