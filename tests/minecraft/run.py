#!/usr/bin/env python3
"""Evaluate requirements without changing kernel behavior or accepting known bugs."""
import argparse
import json
from pathlib import Path
import subprocess
from datetime import datetime, timezone
import socket
import time
import tempfile
import shutil
import re
import hashlib

ROOT = Path(__file__).resolve().parents[2]
SUITE = Path("tests/minecraft")
GROUPS = {"input": 1, "graphics": 2, "elf": 3, "vm": 4,
          "audio": 5, "syscalls": 6, "network": 7}
SUPPLEMENTAL = {
    "elf": ["fulltest", "dynhello"],
    "vm": ["vm_layout", "mprotect"],
    "syscalls": ["clocks", "process_info", "futex_timeouts", "jvm_clone",
                 "jvm_condtimed", "jvm_threads", "jvm_tls", "signal_eintr"],
    "network": ["net_demo", "net_poll", "net_socketpair", "net_udp", "tcp", "http_example"],
    "integration": ["integration_waits"],
}


def inject_input(process, path, stdout_path):
    """Drive actual PS/2 decoding through QEMU, not fabricated guest records."""
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline and process.poll() is None:
        if path.exists() and stdout_path.exists() and "INPUT_READY" in stdout_path.read_text(errors="replace"):
            break
        time.sleep(0.02)
    else:
        raise RuntimeError("input probe did not become ready")
    with socket.socket(socket.AF_UNIX) as client:
        client.settimeout(3)
        client.connect(str(path))
        wire = client.makefile("rwb", buffering=0)
        json.loads(wire.readline())  # QMP greeting
        def command(name, arguments=None):
            request = {"execute": name}
            if arguments is not None:
                request["arguments"] = arguments
            wire.write((json.dumps(request) + "\n").encode())
            while True:
                reply = json.loads(wire.readline())
                if "error" in reply:
                    raise RuntimeError(str(reply["error"]))
                if "return" in reply:
                    return reply["return"]
        command("qmp_capabilities")
        def event(kind, data):
            command("input-send-event", {"events": [{"type": kind, "data": data}]})
            time.sleep(0.04)
        for down in (True, False):
            event("key", {"down": down, "key": {"type": "qcode", "data": "a"}})
        event("rel", {"axis": "x", "value": 10})
        event("rel", {"axis": "y", "value": 5})
        for button in ("left", "wheel-up"):
            for down in (True, False):
                event("btn", {"down": down, "button": button})


def dynamic_fixture(output):
    """Stage only this test's real-libc dependencies under the /tmp-backed build."""
    suite = output / "elf-fixture"
    fixture = suite / "elf.dir"
    shutil.copytree(ROOT / SUITE / "elf.dir", fixture)
    shutil.copy2(ROOT / SUITE / "elf.ok", suite / "elf.ok")
    (fixture / "bin").mkdir()
    (fixture / "lib").mkdir()
    executable, library = fixture / "bin/dynamic", fixture / "lib/libmcprobe.so"
    subprocess.run(["/usr/bin/gcc", "-O2", "-Wall", "-Wextra", "-Werror", "-fPIE", "-pie",
                    str(ROOT / SUITE / "dynamic/main.c"), "-pthread", "-ldl", "-o", str(executable)], check=True)
    subprocess.run(["/usr/bin/gcc", "-O2", "-Wall", "-Wextra", "-Werror", "-shared", "-fPIC",
                    str(ROOT / SUITE / "dynamic/library.c"), "-o", str(library)], check=True)
    evidence = []
    for binary in (executable, library):
        linked = subprocess.check_output(["ldd", str(binary)], text=True)
        evidence.append(f"{binary.name}:\n{linked}")
        for path in re.findall(r"(?:=>\s+|^\s*)(/\S+)", linked, re.MULTILINE):
            source = Path(path)
            destination = fixture / source.relative_to("/")
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source, destination)
    (output / "dynamic-dependencies.txt").write_text("\n".join(evidence))
    return str(suite.relative_to(ROOT))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--smp", nargs="+", type=int, choices=range(1, 65), default=[1, 4])
    parser.add_argument("--probes-only", action="store_true")
    args = parser.parse_args()
    latest = ROOT / "build/tests/minecraft"
    output = latest / "runs" / datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S.%fZ")
    output.mkdir(parents=True, exist_ok=True)
    monitor_directory = tempfile.TemporaryDirectory(prefix="mc-qmp-", dir="/tmp/opencode")
    # Force rebuilding these small binaries so probe.h changes are not missed.
    subprocess.run(["make", "-s", "-B", "-C", "user"] + [
        f"../{SUITE}/{name}.dir/sbin/init" for name in GROUPS], cwd=ROOT, check=True)
    elf_suite = dynamic_fixture(output)
    metadata = {
        "started_utc": datetime.now(timezone.utc).isoformat(),
        "head": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip(),
        "working_tree": subprocess.check_output(["git", "status", "--short"], cwd=ROOT, text=True),
        "smp": args.smp, "qemu_mem": "Makefile/environment default",
        "dynamic_compiler": subprocess.check_output(["/usr/bin/gcc", "--version"], text=True).splitlines()[0],
        "probe_source_sha256": {
            str(path.relative_to(ROOT)): hashlib.sha256(path.read_bytes()).hexdigest()
            for path in sorted((ROOT / SUITE).rglob("*"))
            if path.is_file() and path.suffix in (".c", ".h", ".py", ".ok")
        },
    }
    records = []
    for smp in args.smp:
        cases = [(name, elf_suite if name == "elf" else str(SUITE), f"PR{pr}") for name, pr in GROUPS.items()]
        if not args.probes_only:
            cases += [(name, "tests/regression", group) for group, names in SUPPLEMENTAL.items() for name in names]
        for name, suite, owner in cases:
            log = output / f"smp{smp}-{name}.make.log"
            base = ROOT / "build" / suite
            command = ["make", "-s", f"{name}.test", f"TESTS_DIR={suite}",
                       f"QEMU_SMP={smp}", "QEMU_TIMEOUT=30"]
            injection_error = None
            monitor = Path(monitor_directory.name) / f"smp{smp}.qmp"
            if name == "input":
                command.append(f"QEMU_DEBUG=-qmp unix:{monitor},server=on,wait=off")
            with log.open("w") as stream:
                run = subprocess.Popen(command, cwd=ROOT, stdout=stream, stderr=subprocess.STDOUT)
                if name == "input":
                    try:
                        inject_input(run, monitor, base / "input.out")
                    except (OSError, ValueError, RuntimeError) as error:
                        injection_error = str(error)
                run.wait()
            def text(ext):
                path = base / f"{name}.{ext}"
                return path.read_text(errors="replace") if path.exists() else ""
            stdout, debug = text("out"), text("debug")
            clean = (run.returncode == 0 and "PROCESSOR SHUTDOWN" in debug and
                     "assertion failed:" not in debug and text("time").strip() != "timeout")
            probe = name in GROUPS
            complete = "COMPLETE" in stdout.splitlines() if probe else text("result").strip() == "pass"
            passed = clean and complete and text("result").strip() == "pass" and not injection_error
            record = dict(smp=smp, name=name, owner=owner, passed=passed,
                          clean_shutdown=clean, complete=complete, output=stdout,
                          make_status=run.returncode, injection_error=injection_error)
            records.append(record)
            # Preserve each CPU configuration before make overwrites its logs.
            for ext in ("out", "debug", "diff", "result", "time", "failure"):
                (output / f"smp{smp}-{name}.{ext}").write_text(text(ext))
            print(f"SMP={smp} {name}: {'PASS' if passed else 'FAIL'}", flush=True)
    (output / "results.json").write_text(json.dumps(records, indent=2) + "\n")
    kernel = ROOT / "build/kernel.elf"
    if kernel.exists():
        metadata["kernel_sha256"] = hashlib.sha256(kernel.read_bytes()).hexdigest()
    (output / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")
    report = ["# Minecraft runtime observations", "",
              "PASS is bounded test coverage, not JVM/Minecraft compatibility. DEFER is unverified.", ""]
    for r in records:
        report += [f"## {r['owner']} / {r['name']} / SMP={r['smp']}", "",
                   f"Result: {'PASS' if r['passed'] else 'FAIL'}; clean shutdown: {r['clean_shutdown']}; complete: {r['complete']}",
                   f"Input injection error: {r['injection_error']}" if r["injection_error"] else "",
                   "", "```text", r["output"].rstrip(), "```", ""]
    (output / "REPORT.md").write_text("\n".join(report))
    (latest / "REPORT.md").write_text("\n".join(report))
    (latest / "results.json").write_text(json.dumps(records, indent=2) + "\n")
    print(f"Report: {output / 'REPORT.md'}")
    monitor_directory.cleanup()
    return int(any(not r["passed"] for r in records))


if __name__ == "__main__":
    raise SystemExit(main())
