#!/bin/bash
# Builds ISPC, Intel's compiler for vectorized code, with support for Windows targets, which Epic's copy for Linux doesn't have.
# The result is part of this repository, so this is only needed to move to another ISPC version: set the versions and checksums,
# run this script, commit the folder it names, delete the old version's folder, and run SetupWin64.sh to unpack it.
#
# usage: Engine/Build/BatchFiles/Linux/BuildISPC.sh      (after Setup.sh and SetupWin64.sh; takes 6 minutes on a 32-thread PC)
#
# It needs CMake, make, bison, flex, m4 and python3. Set CMAKE to the path of a cmake program if it isn't on PATH.
# ISPC is built from its unmodified release and the LLVM version that release is made with, including ISPC's own LLVM patches.
# It builds with the engine's own Clang and Linux system files, so the program runs wherever the engine's other tools do.
# The same versions always give the same program.

set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../../../.."

# From https://github.com/ispc/ispc. The release notes and "ispc --version" of the official release give its LLVM version and date.
ISPC_VERSION=1.32.0
ISPC_SHA256=705b818062602a0c6b62965a8aa011508ef7f9decce716cf1645f2b04ba1e9f8 # the source archive of the version's tag
ISPC_DATE=2026-10-12
# llvm-project-*.src.tar.xz, from https://github.com/llvm/llvm-project/releases
LLVM_VERSION=23.1.2
LLVM_SHA256=c98bbef08a2b4c2613cd50e9aa9ae7b69b1fe6c16b2c40373bc0ab6116fdf78a
LLVM_PATCHES=(23_1_x86_mul_lohi_vXi64_32bit.patch) # the ones for this LLVM version in ISPC's llvm_patches folder

fail() { printf 'BuildISPC ERROR: %s\n' "$@" >&2; exit 1; }

TOOLCHAIN=$(sed -n 's/.*"MainVersion" *: *"\([^"]*\)".*/\1/p' Engine/Config/Linux/Linux_SDK.json | head -n 1)
SYSROOT="$PWD/Engine/Extras/ThirdPartyNotUE/SDKs/HostLinux/Linux_x64/$TOOLCHAIN/x86_64-unknown-linux-gnu"
[ -x "$SYSROOT/bin/clang++" ] || fail "the engine's Linux toolchain is missing. Run Setup.sh first."
shopt -s nullglob
WINDOWS_SDK="$PWD/Engine/Extras/ThirdPartyNotUE/SDKs/HostLinux/Win64"
UCRT=("$WINDOWS_SDK/Windows Kits/10/Include"/*/ucrt)
MSVC=("$WINDOWS_SDK/VC/Tools/MSVC"/*/include)
[ ${#UCRT[@]} -gt 0 ] && [ ${#MSVC[@]} -gt 0 ] || fail "the Windows SDK is missing. Run SetupWin64.sh first."
CMAKE="${CMAKE:-cmake}"
for TOOL in "$CMAKE" make bison flex m4 python3 curl patch xz; do
	command -v "$TOOL" > /dev/null || fail "$TOOL is needed. Install it, then run this script again."
done

WORK_DIR="$PWD/Engine/Intermediate/BuildISPC"
rm -rf "$WORK_DIR"
mkdir -p "$WORK_DIR"/{ispc,llvm,include/gnu,windows}
trap 'rm -rf "$WORK_DIR"' EXIT

download() { # URL SHA256 FILE
	curl -fsSL --retry 3 -o "$3" "$1" || fail "couldn't download $1"
	echo "$2  $3" | sha256sum --check --status || fail "$1 doesn't have the expected checksum."
}
run() { # LOG COMMAND...
	local LOG="$WORK_DIR/$1.log"; shift
	"$@" >> "$LOG" 2>&1 || { tail -n 40 "$LOG" >&2; fail "the build failed."; }
}

echo "Downloading ISPC $ISPC_VERSION and LLVM $LLVM_VERSION (about 200 MB)..."
download "https://github.com/ispc/ispc/archive/refs/tags/v$ISPC_VERSION.tar.gz" "$ISPC_SHA256" "$WORK_DIR/ispc.tar.gz"
download "https://github.com/llvm/llvm-project/releases/download/llvmorg-$LLVM_VERSION/llvm-project-$LLVM_VERSION.src.tar.xz" "$LLVM_SHA256" "$WORK_DIR/llvm.tar.xz"
tar -xzf "$WORK_DIR/ispc.tar.gz" -C "$WORK_DIR/ispc" --strip-components=1
tar -xJf "$WORK_DIR/llvm.tar.xz" -C "$WORK_DIR/llvm" --strip-components=1 "llvm-project-$LLVM_VERSION.src"/{llvm,clang,cmake,third-party,libc}
for PATCH in "${LLVM_PATCHES[@]}"; do
	run llvm patch -d "$WORK_DIR/llvm" -p1 --forward -i "$WORK_DIR/ispc/llvm_patches/$PATCH"
done

FLAGS="--target=x86_64-unknown-linux-gnu --sysroot=\"$SYSROOT\" -ffunction-sections -fdata-sections -ffile-prefix-map=\"$WORK_DIR\"=."
LINK_FLAGS="-fuse-ld=lld -static-libstdc++ -static-libgcc -L\"$SYSROOT/lib64\" -lc++abi -lpthread -ldl"
COMMON=(-G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER="$SYSROOT/bin/clang" -DCMAKE_CXX_COMPILER="$SYSROOT/bin/clang++"
	-DCMAKE_AR="$SYSROOT/bin/llvm-ar" -DCMAKE_RANLIB="$SYSROOT/bin/llvm-ranlib" -DCMAKE_C_FLAGS="$FLAGS"
	-DCMAKE_EXE_LINKER_FLAGS="$LINK_FLAGS -Wl,--gc-sections -Wl,-s" -DCMAKE_SHARED_LINKER_FLAGS="$LINK_FLAGS")

echo "Building LLVM..."
LLVM_BUILD="$WORK_DIR/llvm-build"
run llvm "$CMAKE" "${COMMON[@]}" -S "$WORK_DIR/llvm/llvm" -B "$LLVM_BUILD" -DCMAKE_CXX_FLAGS="$FLAGS -stdlib=libc++" \
	-DLLVM_ENABLE_PROJECTS=clang -DLLVM_TARGETS_TO_BUILD=X86 -DLLVM_DEFAULT_TARGET_TRIPLE=x86_64-unknown-linux-gnu -DLLVM_APPEND_VC_REV=OFF \
	-DLLVM_ENABLE_ASSERTIONS=OFF -DLLVM_ENABLE_DUMP=OFF -DCLANG_ENABLE_STATIC_ANALYZER=OFF \
	-DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF -DLLVM_ENABLE_LIBXML2=OFF -DLLVM_ENABLE_LIBEDIT=OFF -DLLVM_ENABLE_LIBPFM=OFF -DLLVM_ENABLE_FFI=OFF \
	-DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF -DLLVM_INCLUDE_DOCS=OFF -DCLANG_INCLUDE_TESTS=OFF
run llvm make -C "$LLVM_BUILD" -j "$(nproc)" clang llvm-as llvm-config llvm-libraries clang-libraries

# That Clang compiles ISPC's built-in functions. Its configuration files make it use the engine's Linux headers, not this PC's. They lack
# an (empty) header for 32-bit code, which ISPC also builds. The links are for the folder names that ISPC expects.
: > "$WORK_DIR/include/gnu/stubs-32.h"
for NAME in clang clang++; do
	printf -- '--sysroot="%s"\n-idirafter "%s"\n-ffile-prefix-map="%s"=.\n' "$SYSROOT" "$WORK_DIR/include" "$WORK_DIR" > "$LLVM_BUILD/bin/$NAME.cfg"
done
mkdir -p "$WORK_DIR/windows"/{sdk,msvc}
ln -s "$(dirname "${UCRT[-1]}")" "$WORK_DIR/windows/sdk/include"
ln -s "${MSVC[-1]}" "$WORK_DIR/windows/msvc/include"

echo "Building ISPC..."
export SOURCE_DATE_EPOCH # for the date in "ispc --version"
SOURCE_DATE_EPOCH=$(date -u -d "$ISPC_DATE" +%s)
export GIT_CEILING_DIRECTORIES="$WORK_DIR" # so that it doesn't report the engine's commit as its own
run ispc "$CMAKE" "${COMMON[@]}" -S "$WORK_DIR/ispc" -B "$WORK_DIR/ispc-build" \
	-DCMAKE_CXX_FLAGS="$FLAGS -stdlib=libc++ -I\"$WORK_DIR/llvm/clang/include\" -I\"$LLVM_BUILD/tools/clang/include\"" \
	-DLLVM_CONFIG_EXECUTABLE="$LLVM_BUILD/bin/llvm-config" -DX86_ENABLED=ON -DARM_ENABLED=OFF \
	-DISPC_CROSS=ON -DISPC_LINUX_TARGET=ON -DISPC_WINDOWS_TARGET=ON -DISPC_WINDOWS_SDK_PATH="$WORK_DIR/windows/sdk" -DISPC_WINDOWS_VCTOOLS_PATH="$WORK_DIR/windows/msvc" \
	-DISPC_FREEBSD_TARGET=OFF -DISPC_ANDROID_TARGET=OFF -DISPC_MACOS_TARGET=OFF -DISPC_IOS_TARGET=OFF -DISPC_PS_TARGET=OFF \
	-DISPC_INCLUDE_EXAMPLES=OFF -DISPC_INCLUDE_TESTS=OFF -DISPC_INCLUDE_RT=OFF -DISPC_INCLUDE_UTILS=OFF -DISPC_LIBRARY=OFF -DISPC_LIBRARY_JIT=OFF
run ispc make -C "$WORK_DIR/ispc-build" -j "$(nproc)" ispc

ISPC="$WORK_DIR/ispc-build/bin/ispc"
echo 'export void Test(uniform float A[], uniform int N) { foreach (I = 0 ... N) { A[I] = sqrt(A[I]); } }' > "$WORK_DIR/test.ispc"
for OS in linux windows; do
	run ispc "$ISPC" --target-os=$OS --arch=x86-64 --target=avx512skx-i32x8,avx2,avx,sse4 "$WORK_DIR/test.ispc" -o "$WORK_DIR/test-$OS.o"
done

# Compressed, because GitHub doesn't accept files over 100 MB
OUT_DIR="Engine/Binaries/Linux/ISPC/$ISPC_VERSION"
mkdir -p "$OUT_DIR"
xz -9 --threads=1 --stdout "$ISPC" > "$OUT_DIR/ispc.xz"
install -m 644 "$WORK_DIR/ispc/LICENSE.txt" "$WORK_DIR/ispc/third-party-programs.txt" "$OUT_DIR/"
echo "Built ISPC $ISPC_VERSION in $OUT_DIR:"
sha256sum "$ISPC" "$OUT_DIR/ispc.xz"
