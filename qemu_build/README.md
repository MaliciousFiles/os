# Local QEMU

Build once from the repository root (no administrator access needed):

```sh
bash qemu_build/build.sh
```

The script sources `../.env` itself (`COURSE_ENV=/path/to/.env` overrides this
for worktrees outside the course directory). It builds official **QEMU 9.0.0**
(x2APIC under TCG) with the **SLIRP revision pinned by that release**
(`26be815b86e8d49add8c9a8b320239b9594ff03d`) for `-netdev user`.
Both source archives are SHA-256 checked. Meson comes from the QEMU release;
SLIRP is compiled into QEMU, without needing system SLIRP headers.

All downloads, extracted sources, build files, Python caches, and installed
files stay in `/tmp/opencode/qemu-build-$(id -u)/`. Nothing large is stored in
the repository or home directory. Builds default to two jobs; for example,
`JOBS=4 bash qemu_build/build.sh` changes that. Required host tools include
a C/C++ compiler, Python with venv/ensurepip, Ninja, pkg-config, curl, tar,
xz, sha256sum, flock, and GLib/pixman development packages.

The Makefile uses `qemu_build/qemu-system-x86_64`, a launcher for this temporary
installation. Normal `make` commands need no QEMU overrides. There is no
fallback to the incompatible system/course emulators. VNC support is enabled
for graphics/input demos; tests default to `QEMU_DISPLAY=none`, retaining the
guest framebuffer and input devices. For a remotely viewable test, use
`make graphics_demo.test TESTS_DIR=tests/demos QEMU_DISPLAY=vnc=127.0.0.1:1 QEMU_TIMEOUT=120` and
connect a VNC viewer through an SSH tunnel to port 5901. Firmware is installed
alongside the executable. Host shared libraries are
still required: this is not a portable, statically linked distribution.

Re-running the script reuses a VNC-capable completed installation (older builds
are upgraded) or resumes a failed
build. Temporary storage is local to the machine and may be cleared; run the
script again on a new host or after cleanup. It never builds or runs kernel
tests. No automatic deletion is performed; the temporary tree is exclusively
for this user's QEMU build and can be removed manually when no longer needed.
