#!/bin/bash
# Cross-compiles EDuke32 for e-ink readers (Kobo and its Tolino relatives) and packages it:
#
#   eduke32-kobo-r<revision>.zip
#
# The archive is extracted at the top of the reader's storage. It holds the game in
# .adds/eduke32/ and a NickelMenu entry in .adds/nm/eduke32. See platform/EInk/notes.txt.
#
# Usage: platform/einkbuild.sh [--skip-build] [make arguments]
#
# Everything this downloads or builds lives in .eink/ at the top of the repository:
# the cross-compiler (override: KOBO_TOOLCHAIN_ROOT, a directory holding x-tools/) and
# a static SDL2 without any desktop video or audio driver.

set -euo pipefail

sourcedir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$sourcedir"

skip_build=0
makeargs=()
while [ $# -gt 0 ]; do
    case "$1" in
        --skip-build) skip_build=1 ;;
        -h | --help) sed -n '2,14p' "$0"; exit 0 ;;
        *) makeargs+=("$1") ;;
    esac
    shift
done

get_num_logical_cpus()
{
    getconf _NPROCESSORS_ONLN 2>/dev/null || getconf NPROCESSORS_ONLN 2>/dev/null || echo 1
}

sha256_of()
{
    if command -v sha256sum >/dev/null; then sha256sum "$1" | cut -d' ' -f1; else shasum -a 256 "$1" | cut -d' ' -f1; fi
}

# fetch URL SHA256 FILE
fetch()
{
    curl -fL --retry 3 -o "$3" "$1"
    local got
    got="$(sha256_of "$3")"
    if [ "$got" != "$2" ]; then
        echo "error: checksum mismatch for $1: got $got" >&2
        rm -f "$3"
        exit 1
    fi
}

work="$sourcedir/.eink"
cpus=$(get_num_logical_cpus)

# koxtoolchain's "kobo" toolchain. Its C library goes into the program, which then asks
# no more of a reader than a Linux 2.6.33 kernel or later and an ARMv7 processor.
tc=arm-kobo-linux-gnueabihf
tc_url=https://github.com/koreader/koxtoolchain/releases/download/2026.08/kobo.tar.zst
tc_sha256=326dd2a2a5ca371073c4ebc783d578f93f4122d83c46b84ec85b9e3ed5ff2305
tc_root="${KOBO_TOOLCHAIN_ROOT:-$work}"

sdl_version=2.32.10
sdl_url=https://github.com/libsdl-org/SDL/releases/download/release-$sdl_version/SDL2-$sdl_version.tar.gz
sdl_sha256=5f5993c530f084535c65a6879e9b26ad441169b3e25d789d83287040a9ca5165
# Goes up when the way SDL is configured below changes, so that it is built again.
sdl_build="$sdl_version-6"
prefix="$work/prefix"

if [ "$skip_build" = 0 ]; then
    mkdir -p "$work"

    if [ ! -x "$tc_root/x-tools/$tc/bin/$tc-gcc" ]; then
        echo "==> Fetching the $tc toolchain"
        mkdir -p "$tc_root"
        fetch "$tc_url" "$tc_sha256" "$tc_root/kobo.tar.zst"
        tar --zstd -xf "$tc_root/kobo.tar.zst" -C "$tc_root"
        rm "$tc_root/kobo.tar.zst"
    fi
    export PATH="$tc_root/x-tools/$tc/bin:$PATH"

    # SDL2 gives the game its timers, threads and event queue. The screen and the touch
    # panel are driven by the game itself (source/build/src/eink*.cpp), so SDL is built
    # with its "dummy" video and audio drivers only. Joysticks are left out because SDL
    # would take a reader's motion sensor for one, and loading shared objects because a
    # statically linked program cannot.
    if [ ! -f "$prefix/lib/libSDL2.a" ] || [ "$(cat "$prefix/.sdl-version" 2>/dev/null)" != "$sdl_build" ]; then
        echo "==> Building SDL $sdl_version for $tc"
        rm -rf "$work/SDL2-$sdl_version" "$work/SDL2-build" "$prefix"
        fetch "$sdl_url" "$sdl_sha256" "$work/SDL2-$sdl_version.tar.gz"
        tar -xzf "$work/SDL2-$sdl_version.tar.gz" -C "$work"
        rm "$work/SDL2-$sdl_version.tar.gz"
        mkdir -p "$work/SDL2-build"
        (
            cd "$work/SDL2-build"
            "$work/SDL2-$sdl_version/configure" --host="$tc" --prefix="$prefix" \
                --disable-shared --enable-static --disable-loadso \
                --disable-joystick --disable-haptic --disable-hidapi --disable-sensor --disable-power \
                --disable-video-x11 --disable-video-wayland --disable-video-kmsdrm --disable-video-rpi \
                --disable-video-vivante --disable-video-directfb --disable-video-opengl \
                --disable-video-opengles --disable-video-vulkan --disable-video-offscreen \
                --disable-alsa --disable-oss --disable-jack --disable-esd --disable-pulseaudio \
                --disable-pipewire --disable-arts --disable-nas --disable-sndio --disable-fusionsound \
                --disable-diskaudio --disable-libsamplerate \
                --disable-dbus --disable-ime --disable-ibus --disable-fcitx --disable-libudev \
                --disable-misc --disable-locale \
                CPPFLAGS=-DDYNAPI_NEEDS_DLOPEN \
                >configure.log 2>&1 || { tail -n 30 configure.log >&2; exit 1; }
            # SDL would still look functions up at run time, to name its threads with and to
            # let another SDL take its place, which crashes a statically linked program.
            # Without dlopen() it does neither; the setting above is what makes all of its
            # files see that.
            sed -i 's|^#define HAVE_DLOPEN 1$|/* #undef HAVE_DLOPEN */|' include/SDL_config.h
            make -j"$cpus" >make.log 2>&1 || { tail -n 30 make.log >&2; exit 1; }
            make install >install.log 2>&1 || { tail -n 30 install.log >&2; exit 1; }
        )
        echo "$sdl_build" >"$prefix/.sdl-version"
        rm -rf "$work/SDL2-$sdl_version" "$work/SDL2-build"
    fi

    make=( make PLATFORM=EINK EINK_PREFIX="$prefix" -j"$cpus" eduke32.eink )
    if [ ${#makeargs[@]} -gt 0 ]; then
        make+=( "${makeargs[@]}" )
    fi
    echo "==> ${make[*]}"
    "${make[@]}"
fi

if [ ! -f eduke32.eink ]; then
    echo "error: eduke32.eink was not built" >&2
    exit 1
fi


# Package:

rev=$(git rev-list --count HEAD 2>/dev/null || echo Unknown)
stage="$work/package/root"
app="$stage/.adds/eduke32"
rm -rf "$work/package"

install -Dm755 eduke32.eink "$app/eduke32"
install -Dm755 platform/EInk/eduke32.sh "$app/eduke32.sh"
install -Dm644 platform/EInk/nickelmenu "$stage/.adds/nm/eduke32"
install -Dm644 platform/EInk/notes.txt "$app/notes.txt"
install -m644 package/common/buildlic.txt package/common/gpl-2.0.txt "$app/"

out="$sourcedir/eduke32-kobo-r$rev.zip"
rm -f "$out"
(cd "$stage" && zip -qrX "$out" .adds)
echo "==> $out"
