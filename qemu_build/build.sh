#!/usr/bin/env bash
# Only this script and the launcher live in the repository.
set -eo pipefail

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
# Use the same environment as the kernel build.
source "${COURSE_ENV:-$repo/../.env}"
set -u

version=9.0.0
slirp_revision=26be815b86e8d49add8c9a8b320239b9594ff03d
root=/tmp/opencode/qemu-build-$(id -u)
prefix=$root/install-$version
jobs=${JOBS:-2}
mkdir -p "$root"/{downloads,tmp,cache}
export TMPDIR=$root/tmp XDG_CACHE_HOME=$root/cache
export PIP_CACHE_DIR=$root/cache/pip PYTHONPYCACHEPREFIX=$root/cache/python
export CCACHE_DIR=$root/cache/ccache

# Serialize builds sharing this user's temporary installation.
exec 9>"$root/build.lock"
flock 9
if [[ -f "$prefix/.complete-vnc" && -x "$prefix/bin/qemu-system-x86_64" ]]; then
    echo "Already built: $prefix/bin/qemu-system-x86_64"
    exit 0
fi

download() {
    local url=$1 file=$2 checksum=$3
    if [[ ! -f "$file" ]]; then
        curl --fail --location --retry 3 --output "$file.part" "$url"
        mv -- "$file.part" "$file"
    fi
    echo "$checksum  $file" | sha256sum --check -
}

download "https://download.qemu.org/qemu-$version.tar.xz" \
    "$root/downloads/qemu-$version.tar.xz" \
    32708ac66c30d8c892633ea968c771c1c76d597d70ddead21a0d22ccf386da69
download "https://gitlab.freedesktop.org/slirp/libslirp/-/archive/$slirp_revision/libslirp-$slirp_revision.tar.gz" \
    "$root/downloads/slirp-26be815.tar.gz" \
    abd190c8213f259ab9fc1a411b8dd87c54b7aeba329d3f87f4f4aa82d921bbc9

src=$root/qemu-$version
if [[ ! -f "$src/configure" ]]; then
    tar -xJf "$root/downloads/qemu-$version.tar.xz" -C "$root"
fi
if [[ ! -f "$src/subprojects/slirp/meson.build" ]]; then
    mkdir -p "$src/subprojects/slirp"
    tar -xzf "$root/downloads/slirp-26be815.tar.gz" \
        --strip-components=1 -C "$src/subprojects/slirp"
fi

mkdir -p "$root/build-$version"
cd "$root/build-$version"
"$src/configure" \
    --prefix="$prefix" \
    --cc=/usr/bin/cc --cxx=/usr/bin/c++ \
    --target-list=x86_64-softmmu \
    --without-default-features \
    --enable-system --enable-tcg --enable-slirp --enable-pixman --enable-vnc \
    --enable-fdt=internal \
    -Dforce_fallback_for=slirp -Dslirp:default_library=static \
    --disable-docs --disable-debug-info --disable-werror \
    --enable-strip --disable-download
ninja -j "$jobs"
ninja install
touch "$prefix/.complete"
touch "$prefix/.complete-vnc"
echo "Ready: $prefix/bin/qemu-system-x86_64"
