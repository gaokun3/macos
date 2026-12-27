#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the 26C62 bluetoothd adapter and QcaBTType0.dylib from a local Apple input.

The stock arm64e bluetoothd slice is not redistributed by this repository.
"""
import argparse
import hashlib
import json
import os
import platform
import struct
import subprocess
import sys
from pathlib import Path
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT))
import native_macos26c62 as n  # noqa: E402

SOURCE = ROOT / 'Type0.c'
NAME = n.NATIVE_DYLIB.decode()
LIB = '/usr/lib/libSystem.B.dylib'
TARGET = 'arm64e-apple-macos27.0'
LD = os.getenv('APPLE_LD', '/opt/unixnu-linux/CommandLineTools/usr/bin/ld')
FLAGS = ['-target', TARGET, '-O2', '-Wall', '-Wextra', '-Werror',
         '-fvisibility=hidden', '-fstack-protector-strong',
         '-DQBT_LAYOUT_HEADER="qbt_macos27_layout.h"']


def call(*cmd):
    subprocess.run(cmd, check=True)


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def check(condition, reason):
    if not condition:
        raise ValueError(reason)


def commands(path, kind):
    data = path.read_bytes()
    magic, cpu, subtype, filetype, count, size = struct.unpack_from('<6I', data)
    check((magic, cpu, subtype, filetype) == (0xfeedfacf, 0x100000c, 0x80000002, kind),
          f'wrong arm64e ABI or Mach-O type for {path.name}')
    pos = 32
    loads = []
    for _ in range(count):
        tag, length = struct.unpack_from('<II', data, pos)
        check(8 <= length <= 32 + size - pos, 'invalid load command')
        loads.append((tag, data[pos:pos + length]))
        pos += length
    check(pos == 32 + size, 'load command size differs')
    return loads


def dependencies(loads, tag):
    return [c[struct.unpack_from('<I', c, 8)[0]:].split(b'\0')[0].decode()
            for op, c in loads if op == tag]


def cross_link(tmp, obj, result):
    """Linux cross-build: Zig headers, syslog and Apple ld with a symbol-only libSystem stub."""
    import ziglang
    libc = Path(ziglang.__path__[0]) / 'lib/libc'
    text = SOURCE.read_text()
    for before, after in [('#include <os/log.h>', '#include <syslog.h>'),
                          ('static os_log_t logger;', ''),
                          ('os_log(logger, ', 'syslog(LOG_INFO, '),
                          ('    logger = os_log_create("org.unixnu.bluetooth", "Type0");', '')]:
        check(text.count(before) == 1, 'unexpected Type0 logging interface')
        text = text.replace(before, after)
    source = tmp / 'Type0.c'
    source.write_text(text)
    call('clang', *FLAGS, '-nostdlibinc', '-isystem', libc / 'include/any-macos-any',
         '-I', str(tmp), '-c', source, '-o', obj)
    commands(obj, 1)
    flags = ['-arch', 'arm64e', '-platform_version', 'macos', '27.0', '27.0', '-dylib']
    # Verify every dependency with Zig's real TAPI export list. LLD emits
    # subtype ALL for this target, so its output is never the final library.
    call('ld64.lld', '-Z', *flags, '-install_name', NAME, obj, libc / 'darwin/libSystem.tbd',
         '-o', tmp / 'tapi-probe')
    imports = sorted(subprocess.check_output(['llvm-nm', '-u', obj], text=True).split())
    check(imports == sorted(['__dyld_get_image_header', '__dyld_get_image_vmaddr_slide',
                             '_abort', '_syslog$DARWIN_EXTSN']), 'unexpected libSystem imports')
    # This ld64 build does not parse TAPI. Provide a temporary, symbol-only
    # MH_DYLIB_STUB (no instructions). Never retag a compiled object or output.
    asm = tmp / 'imports.s'
    asm.write_text(''.join(f'.globl {s}\n{s}:\n' for s in imports))
    call('clang', '-target', TARGET, '-c', asm, '-o', tmp / 'imports.o')
    stub = tmp / 'libSystem.dylib'
    call('ld64.lld', '-Z', *flags, '-no_adhoc_codesign', '-install_name', LIB,
         '-current_version', '1351', '-compatibility_version', '1',
         tmp / 'imports.o', '-o', stub)
    metadata = bytearray(stub.read_bytes())
    check(struct.unpack_from('<I', metadata, 12)[0] == 6, 'unexpected stub container')
    struct.pack_into('<II', metadata, 8, 0x80000002, 9)
    stub.write_bytes(metadata)
    check(dependencies(commands(stub, 9), 13) == [LIB], 'unexpected import stub')
    call(LD, '-Z', *flags, '-install_name', NAME, '-L' + str(tmp), '-lSystem', obj, '-o', result)
    check(sorted(subprocess.check_output(['llvm-nm', '-u', result], text=True).split()) == imports,
          'linker changed imports')
    return imports


def native_link(tmp, result):
    """macOS build with the installed Xcode SDK; no Zig or stub is needed."""
    sdk = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()
    call('xcrun', '--sdk', 'macosx', 'clang', '-isysroot', sdk, *FLAGS,
         '-I', str(tmp), '-dynamiclib', '-install_name', NAME, str(SOURCE), '-o', str(result))
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path, help='arm64e slice of the original 26C62 bluetoothd')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    daemon = out / 'bluetoothd.patched'
    if args.image.resolve() == daemon.resolve() or (daemon.exists() and args.image.samefile(daemon)):
        parser.error('refusing to overwrite the input image')

    image = n.NativeImage(args.image).vendor_routing().h4_shutdown().capability_adapter()
    daemon.write_bytes(image.data)
    with TemporaryDirectory() as temp:
        tmp = Path(temp)
        header = tmp / 'qbt_macos27_layout.h'
        header.write_text(n.layout_header())
        native = platform.system() == 'Darwin'
        obj = tmp / 'Type0.o'
        result = tmp / 'QcaBTType0.dylib'
        imports = native_link(tmp, result) if native else cross_link(tmp, obj, result)
        loads = commands(result, 6)
        check(dependencies(loads, 13) == [NAME], 'install name differs')
        check(dependencies(loads, 12) == [LIB], 'unexpected dylib dependencies')
        check(any(tag == 0x32 and struct.unpack_from('<II', c, 8) == (1, 27 << 16)
                  for tag, c in loads), 'deployment target differs')
        library = out / result.name
        library.write_bytes(result.read_bytes())
        (out / header.name).write_text(n.layout_header())
    report = dict(target=TARGET, native_sdk=native, verified_abi=True,
                  input_sha256=n.ORIGINAL_SHA256, input_uuid=n.ORIGINAL_UUID,
                  candidate_sha256=sha(daemon), library_sha256=sha(library),
                  source_sha256=sha(SOURCE), layout_sha256=sha(out / 'qbt_macos27_layout.h'),
                  imports=imports, deployable=False, hardware_verified=False,
                  patches=image.report())
    (out / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'patched bluetoothd: {daemon} ({report["candidate_sha256"]})')
    print(f'QcaBTType0.dylib:   {library} ({report["library_sha256"]})')
    print(f'report:             {out / "report.json"}')


if __name__ == '__main__':
    main()
