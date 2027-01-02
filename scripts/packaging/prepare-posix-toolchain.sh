#!/bin/sh
# Pinned build tools for the Linux (x64, ARM64) / macOS (ARM64, x64) desktop packages.
# Downloads each asset of posix-toolchain.lock for <platform>, checks its SHA-256
# and extracts it under <dest>/<id>; on Linux also prepares the Ubuntu 22.04
# target sysroot (prepare-linux-sysroot.sh) under <dest>/sysroot-jammy.
# A component whose receipt already names the locked digest is reused, so a
# restored CI cache costs nothing. Installs nothing outside <dest>.
#   prepare-posix-toolchain.sh <platform> <dest> [--cmake-only|--cmake-offline]
set -eu
platform=$1 dest=$2
here=$(cd "$(dirname "$0")" && pwd)
lock="$here/posix-toolchain.lock"
case "$platform" in linux-x64 | linux-arm64 | macos-arm64 | macos-x64) ;; *) echo "unsupported platform: $platform" >&2; exit 2 ;; esac
mkdir -p "$dest"
dest=$(cd "$dest" && pwd)
sha256() { if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | cut -d' ' -f1; else shasum -a 256 "$1" | cut -d' ' -f1; fi; }
# The installed AOT supervisor needs only CMake, never the packaging sysroot.
# Its first pass may use a preseeded archive but cannot access the network.
mode=${3:-all}
case "$mode" in all|--cmake-only|--cmake-offline) ;; *) exit 2 ;; esac
verify_cmake() {
  tree=$1
  [ -f "$tree/share/cmake-${version%.*}/Modules/CMake.cmake" ] &&
    [ -x "$tree/bin/cmake" ] && [ -x "$tree/bin/ctest" ] &&
    [ "$(sha256 "$tree/bin/cmake")" = "$(cat "$tree/.x360n-cmake-sha256")" ] &&
    [ "$(sha256 "$tree/bin/ctest")" = "$(cat "$tree/.x360n-ctest-sha256")" ] &&
    [ "$("$tree/bin/cmake" --version | head -n 1)" = "cmake version $version" ] &&
    [ "$("$tree/bin/ctest" --version | head -n 1)" = "ctest version $version" ]
}
prepare_cmake() (
  if [ -f "$receipt" ] && [ "$(cat "$receipt")" = "$sha" ] && verify_cmake "$dest/cmake"; then
    echo "cmake $version: cached"; exit 0
  fi
  archive="$dest/$(basename "$url")"
  if [ ! -f "$archive" ] && [ "$mode" = --cmake-offline ]; then
    echo "CMake $version download required" >&2; exit 42
  fi
  stage=$(mktemp -d "$dest/.cmake.XXXXXXXX")
  trap 'rm -rf "$stage"' EXIT
  if [ ! -f "$archive" ]; then
    archive="$stage/archive.tar.gz"
    curl -fsSL --retry 3 --retry-delay 5 -o "$archive" "$url"
  fi
  [ "$(sha256 "$archive")" = "$sha" ] || { echo "SHA-256 mismatch: $url" >&2; exit 4; }
  tar -xzf "$archive" -C "$stage"
  tree="$stage/$root"
  sha256 "$tree/bin/cmake" > "$tree/.x360n-cmake-sha256"
  sha256 "$tree/bin/ctest" > "$tree/.x360n-ctest-sha256"
  verify_cmake "$tree" || { echo "CMake installation differs from lock" >&2; exit 4; }
  printf '%s\n' "$sha" > "$tree/.x360n-sha256"
  if [ -e "$dest/cmake" ]; then
    backup=$(mktemp -d "$dest/.previous-cmake.XXXXXXXX")
    mv "$dest/cmake" "$backup/cmake"
  fi
  mv "$tree" "$dest/cmake"
  echo "cmake $version: ready"
)
[ "$(awk -v p="$platform" '$1==p && $2=="cmake" && NF==6 {n++} END {print n+0}' "$lock")" = 1 ] ||
  { echo "Missing or duplicate CMake pin: $platform" >&2; exit 4; }
tr -d '\r' < "$lock" | grep -v '^#' | awk -v p="$platform" '$1 == p && NF == 6' | while read -r _ id version sha root url; do
  receipt="$dest/$id/.x360n-sha256"
  if [ "$id" = cmake ]; then prepare_cmake; continue; fi
  [ "$mode" = all ] || continue
  if [ -f "$receipt" ] && [ "$(cat "$receipt")" = "$sha" ]; then
    if [ "$id" != llvm ] || { [ -f "$dest/llvm/include/c++/v1/format" ] &&
         [ -f "$dest/llvm/include/c++/v1/print" ] &&
         find "$dest/llvm/lib" -name 'libc++.a' | grep -q . &&
         find "$dest/llvm/lib" -name 'libc++abi.a' | grep -q . &&
         find "$dest/llvm/lib" -name 'libunwind.a' | grep -q .; }; then
      echo "$id $version: cached"; continue
    fi
  fi
  rm -rf "$dest/$id" "$dest/.work"
  mkdir -p "$dest/.work/x"
  archive="$dest/.work/$(basename "$url")"
  curl -fsSL --retry 3 --retry-delay 5 -o "$archive" "$url"
  [ "$(sha256 "$archive")" = "$sha" ] || { echo "SHA-256 mismatch: $url" >&2; exit 4; }
  case "$archive" in
    *.zip) unzip -q "$archive" -d "$dest/.work/x" ;;
    *.tar.xz)
      # Only the compiler, linker and binary tools the package build uses: the
      # full LLVM tree is several GB. Missing members are caught by the checks below.
      xz -dc "$archive" | tar -x -C "$dest/.work/x" --wildcards --no-anchored -f - \
        'bin/clang' 'bin/clang++' 'bin/clang-[0-9]*' 'bin/lld' 'bin/ld.lld' 'bin/llvm-ar' 'bin/llvm-ranlib' \
        'bin/llvm-nm' 'bin/llvm-readobj' 'bin/llvm-readelf' 'bin/llvm-objcopy' 'bin/llvm-strip' 'lib/clang/*' \
        'include/c++/*' 'include/*/c++/*' 'lib/libc++*' 'lib/*/libc++*' \
        'lib/libunwind*' 'lib/*/libunwind*' || true ;;
    *) tar -xzf "$archive" -C "$dest/.work/x" ;;
  esac
  if [ "$root" = . ]; then mv "$dest/.work/x" "$dest/$id"; else mv "$dest/.work/x/$root" "$dest/$id"; fi
  rm -rf "$dest/.work"
  case "$id" in
    llvm) for tool in clang clang++ ld.lld llvm-ar llvm-ranlib llvm-readobj; do "$dest/llvm/bin/$tool" --version >/dev/null; done
          [ -f "$dest/llvm/include/c++/v1/format" ] && [ -f "$dest/llvm/include/c++/v1/print" ] ||
            { echo 'Pinned LLVM C++23 runtime headers missing' >&2; exit 4; }
          find "$dest/llvm/lib" -name 'libc++.a' | grep -q . || { echo 'Pinned static libc++ missing' >&2; exit 4; }
          find "$dest/llvm/lib" -name 'libc++abi.a' | grep -q . || { echo 'Pinned static libc++abi missing' >&2; exit 4; }
          find "$dest/llvm/lib" -name 'libunwind.a' | grep -q . || { echo 'Pinned static LLVM unwind support missing' >&2; exit 4; }
          builtins=$("$dest/llvm/bin/clang++" -rtlib=compiler-rt -print-libgcc-file-name)
          [ -f "$builtins" ] || { echo 'Pinned compiler-rt builtins missing' >&2; exit 4; }
          "$dest/llvm/bin/clang++" --version | head -n 1 | grep -q " $version" || { echo "LLVM version differs from the lock" >&2; exit 4; } ;;
    vulkan-headers) [ -f "$dest/vulkan-headers/include/vulkan/vulkan_core.h" ] || { echo 'Pinned Vulkan headers missing' >&2; exit 4; } ;;
    ninja) [ "$("$dest/ninja/ninja" --version)" = "$version" ] || { echo "Ninja version differs from the lock" >&2; exit 4; } ;;
  esac
  printf '%s\n' "$sha" > "$receipt"
  echo "$id $version: ready"
done
[ "$mode" = all ] || exit 0
case "$platform" in
linux-x64) sysroot_lock="$here/linux-sysroot-jammy.lock" sysroot_arch=amd64 ;;
linux-arm64) sysroot_lock="$here/linux-sysroot-jammy-arm64.lock" sysroot_arch=arm64 ;;
*) sysroot_lock="" sysroot_arch="" ;;
esac
if [ -n "$sysroot_lock" ]; then
  if ! cmp -s "$dest/sysroot-jammy/sysroot.lock" "$sysroot_lock" 2>/dev/null &&
     ! tr -d '\r' < "$sysroot_lock" | cmp -s - "$dest/sysroot-jammy/sysroot.lock" 2>/dev/null; then
    rm -rf "$dest/sysroot-jammy"
    sh "$here/prepare-linux-sysroot.sh" "$dest/sysroot-jammy" "$sysroot_lock" "$sysroot_arch"
  else
    echo "sysroot-jammy: cached"
  fi
fi
