"""Disposable VM Data disk. No persistent backend, no host block device."""

import os
import struct
import sys
import tempfile
from pathlib import Path

from d30 import digest, require
from stack import U, X, run

D = X / "gaokun3/storage/data"
SEED = D / "Data.dbr"
UUID = "6AA92349-6415-46AE-9328-4F1217FF1F60"


def seed_info():
    sys.path.insert(0, str(U / "drivers/DarwinBoot/Test"))
    import uuid

    from packed_ramdisk import logical_hash, regions

    require(SEED.is_file() and not SEED.is_symlink(), "missing private Data seed")
    b = SEED.read_bytes()
    logical, extents = regions(b)
    require(logical == 3 << 30, "wrong Data disk size")
    ids = {
        bytes(v[i + 240 : i + 256])
        for _, v in extents
        for i in range(0, len(v), 4096)
        if bytes(v[i + 32 : i + 36]) == b"APSB"
    }
    require(ids == {uuid.UUID(UUID).bytes}, "wrong Data volume identity")
    return {
        "uuid": UUID,
        "logical_bytes": logical,
        "seed_id": logical_hash(logical, extents),
        "bytes": len(b),
        "sha256": digest(SEED),
    }


def build(tree, out, cc):
    seed_info()
    src = U / "drivers/RamBlock"
    body = (src / "NativeRamBlock.cpp").read_text()
    # Keep the upstream >2 GiB identity calculation. Reuse its pages for the
    # volatile sparse backend instead of opening a physical UFS store.
    at = body.index("    memory=nullptr;", body.index("    seedIdentity(big,"))
    body = (
        body[:at]
        + """
    if (logical!=(3ULL<<30)) return false;
    sparse.pages=static_cast<uint8_t **>(IOMallocZero(logical/4096*sizeof(uint8_t*)));
    if (!sparse.pages) return false;
    for (uint64_t i=0; i<big.count; ++i) sparse.pages[big.index[i]]=big.page[i];
    sparse.resident=big.resident;
    IOFree(big.index,(big.capacity?big.capacity:1)*sizeof(uint64_t));
    IOFree(big.page,(big.capacity?big.capacity:1)*sizeof(uint8_t *));
    big={}; isBig=false;
"""
        + body[at:]
    )
    # No persistent storage backend exists in the VM.
    a = body.index("  void attachStore(")
    b = body.index("  bool available()", a)
    body = body[:a] + "  void attachStore() {}\n" + body[b:]
    body = (
        body.replace("return native_ufs_store_read(b, n, d);", "return false;")
        .replace(
            "return cached ? native_ufs_store_write_cached(b, n, s) : native_ufs_store_write(b, n, s);",
            "return false;",
        )
        .replace("return native_ufs_store_sync();", "return false;")
    )
    source = out / "NativeRamBlock.cpp"
    source.write_text(
        "#include <TargetConditionals.h>\n#undef TARGET_OS_OSX\n#define TARGET_OS_OSX 1\n" + body
    )
    obj = out / "NativeRamBlock.o"
    cc(
        tree,
        source,
        obj,
        [
            "-I" + str(src),
            "-I" + str(tree / "build/storage-abi/include"),
            "-mgeneral-regs-only",
            "-Wno-unused-function",
            "-Wno-unused-private-field",
        ],
    )
    late = out / "NativeRamBlock.late.o"
    run(
        "/opt/homebrew/opt/llvm/bin/llvm-objcopy",
        "--remove-section=__DATA,__mod_init_func",
        "--globalize-symbol=__GLOBAL__sub_I_NativeRamBlock.cpp",
        obj,
        late,
    )
    return late


def stage(pay, modules):
    info = seed_info()
    import shutil

    shutil.copyfile(SEED, pay / "Data.dbr")
    require(digest(pay / "Data.dbr") == info["sha256"], "invalid seed copy")
    with tempfile.TemporaryDirectory(dir=D) as temp:
        work = Path(temp)
        import runpy

        source = runpy.run_path(str(U / "scripts/build-boot-runtime.py"))
        addon = source["build_boot_shims"](work)
        hashes = source["addon_hashes"](addon, work / "checked")
        # Keep only the macOS APFS boot helper. No daemons, UI or user defaults.
        require(
            len(hashes) == 1
            and struct.unpack_from("<I", addon.read_bytes(), 8)[0] == 1
            and (work / "checked/bootshim/apfs_boot_util").is_file(),
            "unexpected shim payload",
        )
        trust = pay / "kernel.macho.trustcache"
        local = work / "owner.bundle"
        source["script"]("trust-append-module.py", trust, local, *hashes)
        shutil.copyfile(addon, pay / "kernel.macho.gpuaddon")
        local.replace(trust)
        print("VM-only APFS helper CDHash", hashes[0])


if __name__ == "__main__":
    os.umask(0o077)
    print(seed_info())
