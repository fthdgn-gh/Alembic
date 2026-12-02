#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds Alembic's console app (a native PS5 title drawn with ps5-homebrew-ui)
# into build-app/dist/<TITLE_ID> (for development) and the image releases
# ship, <TITLE_ID>.ffpkg (UFS2, made by Alembic itself: ALEMBIC_CLI, default
# build/alembic), for ShadowMount+'s /data/homebrew. Adapted from ps5-homebrew-ui's tools/build.sh (GPL-3.0).
#
#   app/build.sh
#
# Needs clang 18 (Homebrew's llvm@18 on a Mac), ninja, python3, curl, unzip
# and, on a Mac, GNU coreutils and findutils (Homebrew). The PS5 payload SDK
# v0.42, zlib, the ps5-opengl SDK and (on a Mac) clang's x86-64 builtins are
# downloaded into build-app/ and checked against pinned SHA-256s.
# The app's version is Alembic's (CMakeLists.txt's project version), or
# ALEMBIC_APP_VERSION=X.Y.Z (an older one tests updating the app); it goes
# into param.json's contentVersion and the app's code.
# ALEMBIC_ENGINE_ELF=FILE puts that engine payload into the app, which sends
# it to the ELF loader when no engine answers (default: build-ps5/alembic.elf
# when it exists; "none" for an app without one, which downloads its
# version's payload from GitHub the first time instead).
# ALEMBIC_APP_VARIANT=bench builds the "Probe Bench (dev)" development title
# instead (PPSA99595, app/bench/main.cpp, amber-framed icon): the engine's
# process checks run in a game process, beside the engine's own (see
# NOTES.md). It carries the same engine payload. Never released.
set -euo pipefail

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
kit="$repo/third_party/ps5-homebrew-ui"
app="$repo/app"
work="$repo/build-app"
export HUI_WORK="$work/hui"
mkdir -p "$work" "$HUI_WORK"

source "$app/tools/host_env.sh"

param="$app/sce_sys/param.json"
title_id=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["titleId"])' "$param")
[[ $title_id =~ ^[A-Z]{4}[0-9]{5}$ ]] || { echo "bad titleId in $param" >&2; exit 2; }
variant=${ALEMBIC_APP_VARIANT:-app}
case $variant in
    app) main_source="$app/src/main.cpp" ;;
    bench) main_source="$app/bench/main.cpp"; title_id=PPSA99595 ;;
    *) echo "ALEMBIC_APP_VARIANT is app or bench, not '$variant'" >&2; exit 2 ;;
esac

# Loader and container constants the kit validated on firmware 6.02 and 12.70.
module_sdk=0x02000009
companion_sdk=0x08050001
fself_magic=0x1D3D154F

version=${ALEMBIC_APP_VERSION:-$(sed -n 's/^project(Alembic VERSION \([0-9.]*\).*/\1/p' "$repo/CMakeLists.txt")}
[[ $version =~ ^[0-9]{1,2}\.[0-9]{1,3}\.[0-9]{1,3}$ ]] || { echo "bad version '$version'" >&2; exit 2; }
IFS=. read -r v_major v_minor v_patch <<<"$version"
content_version=$(printf '%02d.%03d.%03d' "$((10#$v_major))" "$((10#$v_minor))" "$((10#$v_patch))")
# The homebrew catalog reads contentVersion from the committed param.json at
# the release's tag: it must be the version the build ships (raise both
# together in a version bump). ALEMBIC_APP_VERSION builds (update tests) skip this.
committed=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["contentVersion"])' "$param")
if [[ -z ${ALEMBIC_APP_VERSION:-} && $committed != "$content_version" ]]; then
    echo "app/sce_sys/param.json has contentVersion $committed, but Alembic is $version ($content_version): update it" >&2
    exit 2
fi

bash "$kit/tools/validate-assets.sh" "$app/sce_sys"
bash "$kit/tools/prepare-opengl.sh" >/dev/null
sdk_root="$HUI_WORK/.deps/native/ps5-payload-sdk"
opengl="$HUI_WORK/.deps/ps5-opengl/current"
build="$work/build"
[[ $variant == app ]] || build="$work/build-$variant"
tool="$HUI_WORK/build/host/ps5-native-tool"
[[ -f $HUI_WORK/runtime/libc.prx ]] || bash "$kit/tools/rebuild-libc.sh" >/dev/null
bash "$kit/tools/build-host-tools.sh"
mkdir -p "$build/obj" "$build/gen"
# The version for the code; rewritten only when it changes (no needless rebuild).
version_header="$build/gen/app_version.h"
printf '#pragma once\n#define ALEMBIC_APP_VERSION "%s"\n' "$version" > "$version_header.new"
if cmp -s "$version_header.new" "$version_header"; then rm "$version_header.new"; else mv "$version_header.new" "$version_header"; fi

source "$kit/tools/ninja-build.sh"
ninja_begin "$build/app.ninja"
target_compiler=$(command -v "$PS5_CLANG")
wrapper="$kit/tooling/prospero-clang18"

# The kit (minus its demo app), Alembic's app, and the engine's JSON parser.
sources=()
while IFS= read -r -d '' source; do sources+=("$source"); done < <(
    find "$kit/src" "$app/src" -type f \( -name '*.c' -o -name '*.cpp' \) \
        ! -path "$app/src/host/*" ! -path "$app/src/main.cpp" -print0 | sort -z)
sources+=("$main_source" "$repo/src/engine/json_value.cpp")
[[ $variant != bench ]] || sources+=("$repo/src/engine/probe.cpp")
# HTTPS with the console's libraries and SHA-256: the app downloads its engine
# when it carries none (shared with the engine payload).
sources+=("$repo/src/engine/https_ps5.cpp" "$repo/src/core/sha256.cpp")

includes=(-I"$build/gen" -I"$kit/src" -I"$app/src" -I"$repo/src/engine" -I"$repo/src/core/include" -I"$opengl/include")
objects=()
for source in "${sources[@]}"; do
    relative=${source#"$repo/"}
    object="$build/obj/${relative//\//_}.o"
    if [[ $source == *.c ]]; then standard=-std=c11; else standard=-std=c++20; fi
    # HTTPS (the app downloads its engine when it carries none): libSceNet,
    # Ssl and Http imported, as games do. A game process cannot load them
    # by path (no /system in its sandbox; Probe Bench, 2026-11-08).
    args=("$standard" -O2 -Wall -Wextra -ffunction-sections -fdata-sections -DGL_GLEXT_PROTOTYPES=1
        -DALEMBIC_HTTPS_IMPORTED=1)
    [[ $source == *.c ]] || args+=(-fno-exceptions -fno-rtti)
    # probe.cpp in the app: libkernel functions looked up, not imported.
    [[ $source != */probe.cpp ]] || args+=(-DALEMBIC_PROBE_DYNAMIC=1)
    # Vendored upstream code is built as published.
    [[ $source != "$kit/src/third_party/"* ]] || args+=(-w)
    ninja_inputs=("$source" "$wrapper" "$target_compiler")
    ninja_edge CC "$object" env PS5_PAYLOAD_SDK="$sdk_root" PS5_CLANG="$target_compiler" \
        USE_CCACHE="${USE_CCACHE:-0}" sh "$wrapper" "${args[@]}" "${includes[@]}" \
        -MD -MF "$object.d" -c "$source" -o "$object"
    objects+=("$object")
done
native="$kit/tooling/native"
for name in app_crt app_cpp_runtime; do
    object="$build/obj/$name.o"
    ninja_inputs=("$native/$name.cpp" "$wrapper" "$target_compiler")
    ninja_edge CXX "$object" env PS5_PAYLOAD_SDK="$sdk_root" PS5_CLANG="$target_compiler" \
        USE_CCACHE="${USE_CCACHE:-0}" sh "$wrapper" -std=c++20 -O2 -Wall -Wextra \
        -fno-exceptions -fno-rtti -ffunction-sections -fdata-sections \
        -MD -MF "$object.d" -c "$native/$name.cpp" -o "$object"
done

link_inputs=("$build/obj/app_crt.o" "$build/obj/app_cpp_runtime.o" "${objects[@]}"
    "$HUI_WORK/.deps/ps5-opengl/libps5opengl-group.a")
stubs=("$opengl/lib/libSceAgc.so" "$opengl/lib/libSceAgcDriver.so")
stub_options=()
for stub in "${stubs[@]}"; do stub_options+=(--stub "$stub"); done
# The OpenGL runtime needs the kit's process heap (src/runtime/app_heap.c), and
# the splash stays until the first frame (src/runtime/runtime_shims.c).
wrap_options=(--wrap=sceSystemServiceHideSplashScreen)
for symbol in malloc calloc realloc free posix_memalign malloc_usable_size; do
    wrap_options+=("--wrap=$symbol")
done
ninja_inputs=("$native/ps5-pie.ld" "$native/app-symbols.map" "$sdk_root/bin/prospero-lld"
    "${link_inputs[@]}" "${stubs[@]}" "$sdk_root"/target/lib/*.so)
ninja_edge LINK "$build/llvm-pie.elf" "$sdk_root/bin/prospero-lld" \
    -T "$native/ps5-pie.ld" --eh-frame-hdr "${wrap_options[@]}" \
    --version-script "$native/app-symbols.map" \
    -e _start -o "$build/llvm-pie.elf" "${link_inputs[@]}" \
    --as-needed "${stubs[@]}" "$sdk_root"/target/lib/*.so
ninja_inputs=("$build/llvm-pie.elf" "$tool" "${stubs[@]}" "$sdk_root"/target/lib/*.so)
ninja_edge CONVERT "$build/eboot.elf" "$tool" link --in "$build/llvm-pie.elf" \
    --out "$build/eboot.elf" "${stub_options[@]}" --stub-dir "$sdk_root/target/lib" \
    --module-sdk "$module_sdk" --companion-sdk "$companion_sdk" --file-name eboot.elf
ninja_run

source "$app/tools/fonts.sh"

dist="$work/dist"
out="$dist/$title_id"
rm -rf -- "$out"
mkdir -p "$out/sce_sys" "$out/sce_module" "$out/assets/fonts" "$out/assets/audio/sfx"
"$tool" self --sign --in "$build/eboot.elf" --out "$out/eboot.bin" --magic "$fself_magic"
if [[ $variant == bench ]]; then
    python3 "$app/bench/icon.py" "$app/sce_sys/icon0.png" "$out/sce_sys/icon0.png"
else
    cp "$app/sce_sys/icon0.png" "$out/sce_sys/"
fi
# The home screen's backgrounds (behind the selected tile, and while it
# starts): drawn and BC7-encoded by app/tools/background.cpp.
background_tool="$build/background"
if [[ ! -x $background_tool || $app/tools/background.cpp -nt $background_tool ]]; then
    "${HOST_CXX:-c++}" -std=c++20 -O2 -o "$background_tool" "$app/tools/background.cpp"
fi
[[ -f $build/pic0.dds && $build/pic0.dds -nt $background_tool ]] || "$background_tool" "$build/pic0.dds"
cp "$build/pic0.dds" "$out/sce_sys/pic0.dds"
cp "$build/pic0.dds" "$out/sce_sys/pic1.dds"
bash "$kit/tools/validate-assets.sh" "$out/sce_sys"
python3 - "$param" "$out/sce_sys/param.json" "$content_version" "$variant" <<'PY'
import re, sys
text = open(sys.argv[1]).read()
text, n = re.subn(r'("contentVersion"\s*:\s*")[0-9.]+(")', lambda m: m.group(1) + sys.argv[3] + m.group(2), text)
assert n == 1, "param.json has no contentVersion"
if sys.argv[4] == "bench":
    for old, new in (("PPSA99594", "PPSA99595"), ('"99594"', '"99595"'), ("ALEMBICAPP000000", "ALEMBICBENCH0000"),
                     ('"titleName": "Alembic"', '"titleName": "Probe Bench (dev)"')):
        assert old in text, old
        text = text.replace(old, new)
open(sys.argv[2], "w").write(text)
PY
cp "$fonts"/*.huifont "$out/assets/fonts/"
cp "$kit"/third_party/fonts/{Inter,DejaVu}-LICENSE.txt "$fonts/IBMPlexSansJP-LICENSE.txt" "$fonts/IBMPlexSansSC-LICENSE.txt" "$out/assets/fonts/"
cp -R "$kit/assets/audio/sfx/glass" "$out/assets/audio/sfx/"
# Listing /app0 returns nothing on the console, so the sound folder carries an
# index of its files (read by save::list_files).
(cd "$out/assets/audio/sfx/glass" && find . -maxdepth 1 -type f ! -name index.txt -printf '%f\n' |
    LC_ALL=C sort > index.txt)
# Licences of everything in the app: Alembic, the kit, the OpenGL runtime.
mkdir -p "$out/licenses/ps5-homebrew-ui" "$out/licenses/ps5-opengl"
cp "$repo/LICENSE" "$repo/THIRD_PARTY_NOTICES.md" "$out/licenses/"
cp "$kit/LICENSE" "$kit/THIRD_PARTY_NOTICES.md" "$out/licenses/ps5-homebrew-ui/"
opengl_release=$(cd -P "$opengl/.." && pwd)
cp -R "$opengl_release/LICENSE" "$opengl_release/LICENSES" "$opengl_release/THIRD_PARTY_NOTICES.md" "$out/licenses/ps5-opengl/"
engine_elf=${ALEMBIC_ENGINE_ELF:-$repo/build-ps5/alembic.elf}
if [[ $engine_elf == none ]]; then
    echo "note: no engine payload in the app (ALEMBIC_ENGINE_ELF=none); it downloads its version's from GitHub" >&2
elif [[ -f $engine_elf ]]; then
    cp "$engine_elf" "$out/assets/alembic.elf"
else
    echo "note: no engine payload ($engine_elf); the app downloads its version's from GitHub" >&2
fi
cp "$HUI_WORK/runtime/libc.prx" "$out/sce_module/libc.prx"
"$tool" self --inspect --file "$out/eboot.bin" | grep -E 'integrity' >&2
# The console starts an app only when its files are open to every user
# (0777; else CE-107750-0): in the folder, and stored so in the ZIP.
chmod -R 0777 "$out"
(cd "$dist" && rm -f "$title_id.zip" && python3 -m zipfile -c "$title_id.zip" "$title_id")
python3 "$kit/tools/zip-open-modes.py" "$dist/$title_id.zip"
# The release form: one UFS2 image, files 0555 inside as in every game image
# (no modes to lose on the way). The time stamp is the commit's, so a build
# of the same commit gives the same bytes.
cli=${ALEMBIC_CLI:-$repo/build/alembic}
image="$dist/$title_id.ffpkg"
rm -f "$image"
if [[ -x $cli ]]; then
    stamp=${SOURCE_DATE_EPOCH:-$(git -C "$repo" log -1 --format=%ct 2>/dev/null || date +%s)}
    # Its texts name libSceAmpr (the Components page), which the APR check
    # takes for an import: that warning does not apply to the app.
    log=$("$cli" convert "$out" "$image" --overwrite --ufs2-timestamp "$stamp" --ufs2-pid 1 2>&1) || {
        echo "$log" >&2
        exit 1
    }
    printf '%s\n' "$log" | grep -v "console's APR" >&2 || true
else
    echo "note: no Alembic command-line tool ($cli); no .ffpkg (build it with cmake, or set ALEMBIC_CLI)" >&2
fi
# The same app as a package, installed like any game: only with the key
# files, which are never in this repository (fetched pinned, see
# .github/workflows/build.yml): ALEMBIC_FPKG_KEYS (ProsperoPkgTool's Keys/
# folder), ALEMBIC_PS4_KEYS (LibOrbisPkg's Util/Keys.cs: a debug licence) and
# ALEMBIC_KEYSTONE_KEYS (LibProsperoPKG's Util/Keys.cs: a keystone, which the
# app has none of). The payload in assets/ stays a plain ELF (--no-fake-sign:
# the app sends it to the ELF loader); eboot.bin is signed already.
package="$dist/$title_id.pkg"
rm -f "$package"
if [[ -x $cli && -n ${ALEMBIC_FPKG_KEYS:-} && -n ${ALEMBIC_PS4_KEYS:-} && -n ${ALEMBIC_KEYSTONE_KEYS:-} ]]; then
    log=$("$cli" convert "$out" "$package" --overwrite --no-fake-sign --keys "$ALEMBIC_FPKG_KEYS" \
        --ps4-keys "$ALEMBIC_PS4_KEYS" --keystone-keys "$ALEMBIC_KEYSTONE_KEYS" 2>&1) || {
        echo "$log" >&2
        exit 1
    }
    printf '%s\n' "$log" | grep -v "console's APR" >&2 || true
else
    echo "note: no .pkg (set ALEMBIC_FPKG_KEYS, ALEMBIC_PS4_KEYS and ALEMBIC_KEYSTONE_KEYS)" >&2
fi
echo "App folder: $out (Alembic $version)"
echo "ZIP: $dist/$title_id.zip"
[[ ! -f $image ]] || echo "Image: $image"
[[ ! -f $package ]] || echo "Package: $package"
