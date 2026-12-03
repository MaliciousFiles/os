#!/usr/bin/env python3

import argparse
import shutil
import subprocess
from pathlib import Path

PINNED_REVISION = "7f9c6de1162b1d4604b9a2f8bcd6c53021566221"



def main() -> int:
    parser = argparse.ArgumentParser(
        description="Install the /dev/audio0 backend into pinned OpenAL Soft sources"
    )
    parser.add_argument("source", type=Path)
    parser.add_argument("--skip-revision-check", action="store_true")
    args = parser.parse_args()
    source = args.source.resolve()
    overlay = Path(__file__).resolve().parent

    if not (source / "CMakeLists.txt").is_file() or not (source / "alc/alc.cpp").is_file():
        parser.error(f"not an OpenAL Soft source tree: {source}")

    if not args.skip_revision_check:
        result = subprocess.run(
            ["git", "-C", str(source), "rev-parse", "HEAD"],
            check=False,
            capture_output=True,
            text=True,
        )
        if result.returncode != 0:
            parser.error(f"cannot verify OpenAL Soft revision: {result.stderr.strip()}")
        revision = result.stdout.strip()
        if revision != PINNED_REVISION:
            raise SystemExit(
                f"OpenAL Soft revision mismatch: expected {PINNED_REVISION}, got {revision}"
            )

    pending = {}

    def replace_once(path: Path, old: str, new: str) -> None:
        text = pending[path] if path in pending else path.read_text()
        if text.count(new) == 1:
            return
        count = text.count(old)
        if count != 1:
            raise SystemExit(f"expected one integration point in {path}, found {count}")
        pending[path] = text.replace(old, new, 1)

    replace_once(
        source / "config_backends.h.in",
        "#cmakedefine01 HAVE_ALSA\n",
        "#cmakedefine01 HAVE_AUDIO0\n\n#cmakedefine01 HAVE_ALSA\n",
    )
    replace_once(
        source / "alc/alc.cpp",
        '#include "backends/base.h"\n',
        '#include "backends/base.h"\n#if HAVE_AUDIO0\n#include "backends/audio0.h"\n#endif\n',
    )
    replace_once(
        source / "alc/alc.cpp",
        "std::array BackendList{\n",
        'std::array BackendList{\n#if HAVE_AUDIO0\n    BackendInfo{"audio0"sv, Audio0BackendFactory::getFactory},\n#endif\n',
    )
    replace_once(
        source / "CMakeLists.txt",
        "set(HAVE_ALSA       0)\n",
        "set(HAVE_AUDIO0     0)\nset(HAVE_ALSA       0)\n",
    )
    replace_once(
        source / "CMakeLists.txt",
        "# Check PipeWire backend\n",
        "option(ALSOFT_BACKEND_AUDIO0 \"Enable /dev/audio0 backend\" OFF)\n"
        "if(ALSOFT_BACKEND_AUDIO0)\n"
        "    set(HAVE_AUDIO0 1)\n"
        "    set(BACKENDS \"${BACKENDS} Audio0,\")\n"
        "    list(APPEND ALC_SRCS alc/backends/audio0.cpp)\n"
        "    list(APPEND ALC_HDRS alc/backends/audio0.h)\n"
        "endif()\n\n"
        "# Check PipeWire backend\n",
    )

    backend_files = [Path("alc/backends/audio0.cpp"), Path("alc/backends/audio0.h")]
    for relative in backend_files:
        target = source / relative
        if target.exists() and target.read_bytes() != (overlay / relative).read_bytes():
            raise SystemExit(f"refusing to overwrite {target}; use a dedicated clean checkout")

    for path, text in pending.items():
        path.write_text(text)
    for relative in backend_files:
        if not (source / relative).exists():
            shutil.copy2(overlay / relative, source / relative)

    print(f"Installed audio0 backend into {source}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
