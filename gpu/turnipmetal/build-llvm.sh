#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
cd "$1"
common=(-G Ninja -S llvm/llvm -DLLVM_TARGETS_TO_BUILD= -DLLVM_BUILD_TOOLS=OFF -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_DOCS=OFF -DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF -DLLVM_ENABLE_LIBXML2=OFF -DLLVM_ENABLE_LIBEDIT=OFF -DLLVM_ENABLE_LIBPFM=OFF -DLLVM_ENABLE_ASSERTIONS=OFF -DLLVM_ENABLE_CRASH_OVERRIDES=OFF -DLLVM_ENABLE_BACKTRACES=OFF -DCMAKE_BUILD_TYPE=MinSizeRel -DCMAKE_OSX_SYSROOT="$(xcrun -sdk macosx --show-sdk-path)")
cmake "${common[@]}" -B native > cmake-host.log 2>&1
ninja -C native -j10 llvm-tblgen llvm-min-tblgen > ninja-host.log 2>&1
target='-target arm64e-apple-macos27.0 -fstack-protector-strong'
cmake "${common[@]}" -B libbuild -DCMAKE_SYSTEM_NAME=Darwin -DCMAKE_SYSTEM_PROCESSOR=arm64 -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY -DCMAKE_C_FLAGS="$target" -DCMAKE_CXX_FLAGS="$target" -DLLVM_NATIVE_TOOL_DIR="$PWD/native/bin" -DLLVM_TABLEGEN="$PWD/native/bin/llvm-tblgen" -DLLVM_HOST_TRIPLE=arm64e-apple-darwin26 > cmake-lib.log 2>&1
ninja -C libbuild -j10 LLVM{BitReader,ScalarOpts,TransformUtils,Analysis,ProfileData,Core,Remarks,BitstreamReader,BinaryFormat,TargetParser,Support,Demangle} >ninja-lib.log 2>&1
