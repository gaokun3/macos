/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan+UBSan test suite for libgaokun_cdsprpc + gaokun_apps_std_vfs.
 * Covers:
 *   1. Hardened apps_std reverse-RPC sandbox (traversal, symlink, write, FD limits)
 *   2. FastRPC Unsigned PD init, ListenerNext INIT2/CLOSE, remote_handle64_*
 *   3. IOSurface zero-copy bounds, RO enforcement, cb_reg/IOVA validation
 *   4. Hexagon v68 skel ECHO, ECHO_XOR, GET_CAPS, EXEC_GRAPH & timeout quarantine */
#define GK_CDSPRPC_NO_IOKIT 1
#include "../tools/cdsp-npu/rpc/gaokun_apps_std_vfs.c"
#include "../tools/cdsp-npu/rpc/libgaokun_cdsprpc.c"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- Helpers ---- */
static void write_file_bytes(const char *path, const void *data, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(fd >= 0);
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, (const uint8_t *)data + done, len - done);
        assert(n > 0);
        done += (size_t)n;
    }
    close(fd);
}

static void make_hexagon_elf(uint8_t *buf, size_t len, uint16_t e_type,
                             uint16_t e_machine, uint32_t e_flags) {
    assert(len >= 64u);
    memset(buf, 0, len);
    buf[0] = 0x7fu; buf[1] = 'E'; buf[2] = 'L'; buf[3] = 'F';
    buf[4] = 1u; /* ELFCLASS32 */
    buf[5] = 1u; /* ELFDATA2LSB */
    buf[6] = 1u; /* EV_CURRENT */
    buf[16] = (uint8_t)(e_type & 0xffu);
    buf[17] = (uint8_t)(e_type >> 8);
    buf[18] = (uint8_t)(e_machine & 0xffu);
    buf[19] = (uint8_t)(e_machine >> 8);
    gk_rpc_wr32(buf + 20u, 1u);       /* e_version */
    gk_rpc_wr32(buf + 36u, e_flags);  /* e_flags */
    buf[40] = 52u; buf[41] = 0u;      /* e_ehsize */
}

static uint32_t pack_inbufs_with_outreq(const gk_rev_iobuf_t *in, uint32_t n_in,
                                        const uint32_t *out_req, uint32_t n_out,
                                        uint8_t *dst, uint32_t cap) {
    uint32_t pos = gk_fastrpc_encode_outbufs(in, n_in, dst, cap);
    assert(pos > 0u || n_in == 0u);
    for (uint32_t j = 0u; j < n_out; ++j) {
        assert(pos + 4u <= cap);
        gk_rpc_wr32(dst + pos, out_req[j]);
        pos += 4u;
    }
    return pos;
}

/* ---- Suite 1: Hardened apps_std Reverse-RPC Sandbox ---- */
static void test_apps_std_sandbox(const char *root_dir, const char *outside_file) {
    gk_apps_std_vfs_t vfs;
    /* Finding #6: require_root_owned=1 must fail on non-root-owned sandbox root */
    if (geteuid() != 0u) {
        assert(gk_apps_std_init(&vfs, root_dir, 1) == -EPERM);
    }
    assert(gk_apps_std_init(&vfs, root_dir, 0) == 0);

    uint8_t in_enc[4096], out_enc[4096], scratch[4096];
    uint32_t res = 0u, out_len = 0u;

    /* 1. localctl open("apps_std") -> handle 1; unknown interface -> ENOSUCHINTERFACE */
    {
        uint8_t hdr[8];
        gk_rpc_wr32(hdr + 0u, 9u);
        gk_rpc_wr32(hdr + 4u, 64u);
        const gk_rev_iobuf_t ib[2] = {{hdr, 8u}, {(const uint8_t *)"apps_std", 9u}};
        const uint32_t oreq[2] = {8u, 64u};
        uint32_t ilen = pack_inbufs_with_outreq(ib, 2u, oreq, 2u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&vfs, 0u, GK_FASTRPC_SCALARS(0u, 2u, 2u),
                             in_enc, ilen, out_enc, sizeof(out_enc),
                             scratch, sizeof(scratch), &res, &out_len);
        assert(res == GK_RPC_AEE_SUCCESS && out_len > 0u);
        gk_rev_decoded_call_t dec;
        assert(gk_fastrpc_decode_inbufs(out_enc, out_len, 2u, 0u, &dec));
        assert(dec.in[0].s == 8u && gk_rpc_rd32(dec.in[0].p) == 1u);

        const gk_rev_iobuf_t bad_ib[2] = {{hdr, 8u}, {(const uint8_t *)"evil_svc", 9u}};
        ilen = pack_inbufs_with_outreq(bad_ib, 2u, oreq, 2u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&vfs, 0u, GK_FASTRPC_SCALARS(0u, 2u, 2u),
                             in_enc, ilen, out_enc, sizeof(out_enc),
                             scratch, sizeof(scratch), &res, &out_len);
        assert(res == GK_RPC_AEE_ENOSUCHINTERFACE);
    }

    /* 2. Reject ALL path traversal / absolute escape / control-char / backslash / NUL attacks */
    const char *bad_paths[] = {
        "..",
        "../outside_secret.txt",
        "sub/../libtest.so",
        "sub/..",
        "/etc/passwd",
        "//etc/passwd",
        "/private/var/db/gaokun-cdsp_evil/libtest.so",
        "/private/var/db/gaokun-cdsp/../etc/passwd",
        "/private/var/db/gaokun-cdsp/sub/../../etc/passwd",
        "/usr/local/lib/dsp/../../etc/passwd",
        "a\\b.so",
        "libtest.so/",
        "./libtest.so",
        "a//b.so",
        "libtest.so\n",
        "libtest.so\r",
        "a/b/c/d/e.so",
        outside_file,
    };
    const uint32_t prev_trav = vfs.diag.traversal_rejected;
    for (size_t i = 0u; i < sizeof(bad_paths) / sizeof(bad_paths[0]); ++i) {
        uint8_t hdr[8] = {0};
        const size_t plen = strlen(bad_paths[i]) + 1u;
        const gk_rev_iobuf_t ib[3] = {
            {hdr, 8u},
            {(const uint8_t *)bad_paths[i], (uint32_t)plen},
            {(const uint8_t *)"rb", 3u},
        };
        const uint32_t ilen = gk_fastrpc_encode_outbufs(ib, 3u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&vfs, 1u, GK_FASTRPC_SCALARS(0u, 3u, 1u),
                             in_enc, ilen, out_enc, sizeof(out_enc),
                             scratch, sizeof(scratch), &res, &out_len);
        assert(res == GK_RPC_AEE_EPRIVLEVEL && out_len == 0u);
    }
    assert(vfs.diag.traversal_rejected == prev_trav + sizeof(bad_paths) / sizeof(bad_paths[0]));

    /* Embedded NUL inside declared string buffer must be rejected */
    {
        uint8_t hdr[8] = {0};
        const uint8_t nul_path[] = {'l','i','b','t','e','s','t','.','s','o', 0, '.','.','/' ,'x', 0};
        const gk_rev_iobuf_t ib[3] = {{hdr, 8u}, {nul_path, (uint32_t)sizeof(nul_path)}, {(const uint8_t *)"r", 2u}};
        const uint32_t ilen = gk_fastrpc_encode_outbufs(ib, 3u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&vfs, 1u, GK_FASTRPC_SCALARS(0u, 3u, 1u),
                             in_enc, ilen, out_enc, sizeof(out_enc),
                             scratch, sizeof(scratch), &res, &out_len);
        assert(res == GK_RPC_AEE_EINVALID);
    }

    /* 3. Reject symlinks (leaf & intermediate directory) atomically via openat(O_NOFOLLOW) */
    const char *symlinks[] = {"evil_link.so", "sub_link/outside_secret.txt", "sub/nested_escape.so"};
    const uint32_t prev_sym = vfs.diag.symlink_rejected;
    for (size_t i = 0u; i < 3u; ++i) {
        uint8_t hdr[8] = {0};
        const gk_rev_iobuf_t ib[3] = {
            {hdr, 8u},
            {(const uint8_t *)symlinks[i], (uint32_t)(strlen(symlinks[i]) + 1u)},
            {(const uint8_t *)"rb", 3u},
        };
        const uint32_t ilen = gk_fastrpc_encode_outbufs(ib, 3u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&vfs, 1u, GK_FASTRPC_SCALARS(0u, 3u, 1u),
                             in_enc, ilen, out_enc, sizeof(out_enc),
                             scratch, sizeof(scratch), &res, &out_len);
        assert(res == GK_RPC_AEE_EPRIVLEVEL && out_len == 0u);
    }
    assert(vfs.diag.symlink_rejected == prev_sym + 3u);

    /* Reject opening a directory as a file */
    {
        uint8_t hdr[8] = {0};
        const gk_rev_iobuf_t ib[3] = {{hdr, 8u}, {(const uint8_t *)"sub", 4u}, {(const uint8_t *)"r", 2u}};
        const uint32_t ilen = gk_fastrpc_encode_outbufs(ib, 3u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&vfs, 1u, GK_FASTRPC_SCALARS(0u, 3u, 1u),
                             in_enc, ilen, out_enc, sizeof(out_enc),
                             scratch, sizeof(scratch), &res, &out_len);
        assert(res == GK_RPC_AEE_EPRIVLEVEL);
    }

    /* Finding #6: intermediate directory ownership check when require_root_owned == 1 */
    if (geteuid() != 0u) {
        const uint32_t prev_ref = vfs.diag.refused_cnt;
        vfs.require_root_owned = 1;
        uint8_t hdr[8] = {0};
        const gk_rev_iobuf_t ib[3] = {
            {hdr, 8u},
            {(const uint8_t *)"sub/nested_ok.so", 17u},
            {(const uint8_t *)"rb", 3u},
        };
        const uint32_t ilen = gk_fastrpc_encode_outbufs(ib, 3u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&vfs, 1u, GK_FASTRPC_SCALARS(0u, 3u, 1u),
                             in_enc, ilen, out_enc, sizeof(out_enc),
                             scratch, sizeof(scratch), &res, &out_len);
        assert(res == GK_RPC_AEE_EPRIVLEVEL && vfs.diag.refused_cnt == prev_ref + 1u);
        vfs.require_root_owned = 0;
    }

    /* 4. Reject write modes & mutating RPC methods */
    const char *bad_modes[] = {"w", "wb", "a", "r+", "rb+", "W", ""};
    for (size_t i = 0u; i < sizeof(bad_modes) / sizeof(bad_modes[0]); ++i) {
        uint8_t hdr[8] = {0};
        const gk_rev_iobuf_t ib[3] = {
            {hdr, 8u},
            {(const uint8_t *)"libtest.so", 11u},
            {(const uint8_t *)bad_modes[i], (uint32_t)(strlen(bad_modes[i]) + 1u)},
        };
        const uint32_t ilen = gk_fastrpc_encode_outbufs(ib, 3u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&vfs, 1u, GK_FASTRPC_SCALARS(0u, 3u, 1u),
                             in_enc, ilen, out_enc, sizeof(out_enc),
                             scratch, sizeof(scratch), &res, &out_len);
        assert(res == GK_RPC_AEE_EUNSUPPORTED);
    }
    const uint32_t bad_methods[] = {5u, 24u, 29u, 30u, 32u, 33u};
    for (size_t i = 0u; i < sizeof(bad_methods) / sizeof(bad_methods[0]); ++i) {
        uint8_t mhdr[4];
        gk_rpc_wr32(mhdr, bad_methods[i]);
        const gk_rev_iobuf_t ib[1] = {{mhdr, 4u}};
        const uint32_t ilen = gk_fastrpc_encode_outbufs(ib, 1u, in_enc, sizeof(in_enc));
        const uint32_t sc = (bad_methods[i] >= 31u)
                                ? GK_FASTRPC_SCALARS(31u, 1u, 0u)
                                : GK_FASTRPC_SCALARS(bad_methods[i], 1u, 0u);
        gk_apps_std_dispatch(&vfs, 1u, sc, in_enc, ilen, out_enc, sizeof(out_enc),
                             scratch, sizeof(scratch), &res, &out_len);
        assert(res == GK_RPC_AEE_EUNSUPPORTED);
    }

    /* 5. Valid read-only open (via virtual prefix + fopen_with_env), flen, fseek, fread, stat, close */
    uint32_t fd_id = 0u;
    {
        uint8_t hdr[8] = {0};
        const char *vp = "/private/var/db/gaokun-cdsp/libtest.so";
        const gk_rev_iobuf_t ib[5] = {
            {hdr, 8u},
            {(const uint8_t *)"ADSP_LIBRARY_PATH", 18u},
            {(const uint8_t *)";", 2u},
            {(const uint8_t *)vp, (uint32_t)(strlen(vp) + 1u)},
            {(const uint8_t *)"rb", 3u},
        };
        const uint32_t ilen = gk_fastrpc_encode_outbufs(ib, 5u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&vfs, 1u, GK_FASTRPC_SCALARS(19u, 5u, 1u),
                             in_enc, ilen, out_enc, sizeof(out_enc),
                             scratch, sizeof(scratch), &res, &out_len);
        assert(res == GK_RPC_AEE_SUCCESS);
        gk_rev_decoded_call_t dec;
        assert(gk_fastrpc_decode_inbufs(out_enc, out_len, 1u, 0u, &dec));
        fd_id = gk_rpc_rd32(dec.in[0].p);
        assert(fd_id >= 1u && fd_id < GK_APPS_STD_MAX_FDS);
    }
    /* flen == 128 */
    {
        uint8_t fd4[4];
        gk_rpc_wr32(fd4, fd_id);
        const gk_rev_iobuf_t ib[1] = {{fd4, 4u}};
        const uint32_t ilen = gk_fastrpc_encode_outbufs(ib, 1u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&vfs, 1u, GK_FASTRPC_SCALARS(10u, 1u, 1u),
                             in_enc, ilen, out_enc, sizeof(out_enc),
                             scratch, sizeof(scratch), &res, &out_len);
        assert(res == GK_RPC_AEE_SUCCESS);
        gk_rev_decoded_call_t dec;
        assert(gk_fastrpc_decode_inbufs(out_enc, out_len, 1u, 0u, &dec));
        assert(gk_rpc_rd64(dec.in[0].p) == 128ULL);
    }
    /* fseek OOB rejected, valid seek + fread succeeds */
    {
        uint8_t sk[12];
        gk_rpc_wr32(sk + 0u, fd_id);
        gk_rpc_wr32(sk + 4u, (uint32_t)-1);
        gk_rpc_wr32(sk + 8u, 0u /* SEEK_SET */);
        const gk_rev_iobuf_t ib[1] = {{sk, 12u}};
        uint32_t ilen = gk_fastrpc_encode_outbufs(ib, 1u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&vfs, 1u, GK_FASTRPC_SCALARS(9u, 1u, 0u),
                             in_enc, ilen, out_enc, sizeof(out_enc),
                             scratch, sizeof(scratch), &res, &out_len);
        assert(res == GK_RPC_AEE_EINVALID);

        gk_rpc_wr32(sk + 4u, 16u);
        ilen = gk_fastrpc_encode_outbufs(ib, 1u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&vfs, 1u, GK_FASTRPC_SCALARS(9u, 1u, 0u),
                             in_enc, ilen, out_enc, sizeof(out_enc),
                             scratch, sizeof(scratch), &res, &out_len);
        assert(res == GK_RPC_AEE_SUCCESS);

        uint8_t rd[8];
        gk_rpc_wr32(rd + 0u, fd_id);
        gk_rpc_wr32(rd + 4u, 200u);
        const gk_rev_iobuf_t rib[1] = {{rd, 8u}};
        const uint32_t oreq[2] = {8u, 200u};
        ilen = pack_inbufs_with_outreq(rib, 1u, oreq, 2u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&vfs, 1u, GK_FASTRPC_SCALARS(4u, 1u, 2u),
                             in_enc, ilen, out_enc, sizeof(out_enc),
                             scratch, sizeof(scratch), &res, &out_len);
        assert(res == GK_RPC_AEE_SUCCESS);
        gk_rev_decoded_call_t dec;
        assert(gk_fastrpc_decode_inbufs(out_enc, out_len, 2u, 0u, &dec));
        assert(gk_rpc_rd32(dec.in[0].p + 0u) == 112u); /* 128 - 16 */
        assert(gk_rpc_rd32(dec.in[0].p + 4u) == 1u);   /* EOF */
        assert(dec.in[1].p[0] == 3u && dec.in[1].p[2] == 0xa4u); /* ET_DYN / EM_HEXAGON */
    }
    /* fclose */
    {
        uint8_t fd4[4];
        gk_rpc_wr32(fd4, fd_id);
        const gk_rev_iobuf_t ib[1] = {{fd4, 4u}};
        const uint32_t ilen = gk_fastrpc_encode_outbufs(ib, 1u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&vfs, 1u, GK_FASTRPC_SCALARS(3u, 1u, 0u),
                             in_enc, ilen, out_enc, sizeof(out_enc),
                             scratch, sizeof(scratch), &res, &out_len);
        assert(res == GK_RPC_AEE_SUCCESS);
    }

    /* 5b. Finding #3 regression: fread(65536) & getenv(65536) with 64 KiB listener out_enc
     * MUST NOT overflow encoding or corrupt s->pos! */
    {
        uint8_t *big_out = (uint8_t *)malloc(GK_CDSP_LISTENER_BUF_SIZE);
        uint8_t *big_scr = (uint8_t *)malloc(GK_APPS_STD_MAX_READ_BYTES);
        assert(big_out != NULL && big_scr != NULL);

        uint8_t hdr[8] = {0};
        const gk_rev_iobuf_t oib[3] = {
            {hdr, 8u},
            {(const uint8_t *)"big_lib.so", 11u},
            {(const uint8_t *)"rb", 3u},
        };
        uint32_t ilen = gk_fastrpc_encode_outbufs(oib, 3u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&vfs, 1u, GK_FASTRPC_SCALARS(0u, 3u, 1u),
                             in_enc, ilen, big_out, GK_CDSP_LISTENER_BUF_SIZE,
                             big_scr, GK_APPS_STD_MAX_READ_BYTES, &res, &out_len);
        assert(res == GK_RPC_AEE_SUCCESS);
        gk_rev_decoded_call_t dec;
        assert(gk_fastrpc_decode_inbufs(big_out, out_len, 1u, 0u, &dec));
        const uint32_t big_fd = gk_rpc_rd32(dec.in[0].p);

        /* First 65536 B read clamps cleanly to 65512 B (65536 - 24 B framing) */
        uint8_t rd[8];
        gk_rpc_wr32(rd + 0u, big_fd);
        gk_rpc_wr32(rd + 4u, 65536u);
        const gk_rev_iobuf_t rib[1] = {{rd, 8u}};
        const uint32_t oreq[2] = {8u, 65536u};
        ilen = pack_inbufs_with_outreq(rib, 1u, oreq, 2u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&vfs, 1u, GK_FASTRPC_SCALARS(4u, 1u, 2u),
                             in_enc, ilen, big_out, GK_CDSP_LISTENER_BUF_SIZE,
                             big_scr, GK_APPS_STD_MAX_READ_BYTES, &res, &out_len);
        assert(res == GK_RPC_AEE_SUCCESS && out_len == GK_CDSP_LISTENER_BUF_SIZE);
        assert(gk_fastrpc_decode_inbufs(big_out, out_len, 2u, 0u, &dec));
        assert(gk_rpc_rd32(dec.in[0].p + 0u) == 65512u);
        assert(gk_rpc_rd32(dec.in[0].p + 4u) == 0u); /* not EOF yet */
        assert(dec.in[1].s == 65512u);
        for (uint32_t i = 0u; i < 65512u; ++i) {
            assert(dec.in[1].p[i] == (uint8_t)((i * 13u + 7u) & 0xffu));
        }

        /* Tiny out_enc_cap=12 MUST return ENOMEMORY without advancing s->pos! */
        gk_apps_std_dispatch(&vfs, 1u, GK_FASTRPC_SCALARS(4u, 1u, 2u),
                             in_enc, ilen, big_out, 12u,
                             big_scr, GK_APPS_STD_MAX_READ_BYTES, &res, &out_len);
        assert(res == GK_RPC_AEE_ENOMEMORY && out_len == 0u);

        /* Verify ftell is STILL exactly 65512 */
        uint8_t fd4[4], tin_enc[64];
        gk_rpc_wr32(fd4, big_fd);
        const gk_rev_iobuf_t tib[1] = {{fd4, 4u}};
        const uint32_t tilen = gk_fastrpc_encode_outbufs(tib, 1u, tin_enc, sizeof(tin_enc));
        gk_apps_std_dispatch(&vfs, 1u, GK_FASTRPC_SCALARS(8u, 1u, 1u),
                             tin_enc, tilen, big_out, GK_CDSP_LISTENER_BUF_SIZE,
                             big_scr, GK_APPS_STD_MAX_READ_BYTES, &res, &out_len);
        assert(res == GK_RPC_AEE_SUCCESS);
        assert(gk_fastrpc_decode_inbufs(big_out, out_len, 1u, 0u, &dec));
        assert(gk_rpc_rd32(dec.in[0].p) == 65512u);

        /* Second 65536 B read finishes the remaining 4488 B cleanly with EOF=1 */
        gk_apps_std_dispatch(&vfs, 1u, GK_FASTRPC_SCALARS(4u, 1u, 2u),
                             in_enc, ilen, big_out, GK_CDSP_LISTENER_BUF_SIZE,
                             big_scr, GK_APPS_STD_MAX_READ_BYTES, &res, &out_len);
        assert(res == GK_RPC_AEE_SUCCESS);
        assert(gk_fastrpc_decode_inbufs(big_out, out_len, 2u, 0u, &dec));
        assert(gk_rpc_rd32(dec.in[0].p + 0u) == 4488u);
        assert(gk_rpc_rd32(dec.in[0].p + 4u) == 1u);
        for (uint32_t i = 0u; i < 4488u; ++i) {
            assert(dec.in[1].p[i] == (uint8_t)(((65512u + i) * 13u + 7u) & 0xffu));
        }

        /* Close big_fd */
        gk_apps_std_dispatch(&vfs, 1u, GK_FASTRPC_SCALARS(3u, 1u, 0u),
                             tin_enc, tilen, big_out, GK_CDSP_LISTENER_BUF_SIZE,
                             big_scr, GK_APPS_STD_MAX_READ_BYTES, &res, &out_len);
        assert(res == GK_RPC_AEE_SUCCESS);

        /* getenv("ADSP_LIBRARY_PATH") with out_req[1] == 65536 & out_enc_cap == 65536 */
        uint8_t ghdr[4];
        gk_rpc_wr32(ghdr, 18u);
        const gk_rev_iobuf_t gib[2] = {{ghdr, 4u}, {(const uint8_t *)"ADSP_LIBRARY_PATH", 18u}};
        const uint32_t goreq[2] = {4u, 65536u};
        const uint32_t gilen = pack_inbufs_with_outreq(gib, 2u, goreq, 2u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&vfs, 1u, GK_FASTRPC_SCALARS(16u, 2u, 2u),
                             in_enc, gilen, big_out, GK_CDSP_LISTENER_BUF_SIZE,
                             big_scr, GK_APPS_STD_MAX_READ_BYTES, &res, &out_len);
        assert(res == GK_RPC_AEE_SUCCESS && out_len == GK_CDSP_LISTENER_BUF_SIZE);
        assert(gk_fastrpc_decode_inbufs(big_out, out_len, 2u, 0u, &dec));
        assert(strcmp((const char *)dec.in[1].p, GK_APPS_STD_DEFAULT_ROOT) == 0);

        free(big_scr);
        free(big_out);
    }

    /* 6. FD exhaustion check (31 open slots allowed, 32nd returns ENOMEMORY) */
    uint32_t open_fds[GK_APPS_STD_MAX_FDS];
    for (uint32_t i = 0u; i < GK_APPS_STD_MAX_FDS - 1u; ++i) {
        uint8_t hdr[8] = {0};
        const gk_rev_iobuf_t ib[3] = {{hdr, 8u}, {(const uint8_t *)"libtest.so", 11u}, {(const uint8_t *)"r", 2u}};
        const uint32_t ilen = gk_fastrpc_encode_outbufs(ib, 3u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&vfs, 1u, GK_FASTRPC_SCALARS(0u, 3u, 1u),
                             in_enc, ilen, out_enc, sizeof(out_enc),
                             scratch, sizeof(scratch), &res, &out_len);
        assert(res == GK_RPC_AEE_SUCCESS);
        gk_rev_decoded_call_t dec;
        assert(gk_fastrpc_decode_inbufs(out_enc, out_len, 1u, 0u, &dec));
        open_fds[i] = gk_rpc_rd32(dec.in[0].p);
    }
    {
        uint8_t hdr[8] = {0};
        const gk_rev_iobuf_t ib[3] = {{hdr, 8u}, {(const uint8_t *)"libtest.so", 11u}, {(const uint8_t *)"r", 2u}};
        const uint32_t ilen = gk_fastrpc_encode_outbufs(ib, 3u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&vfs, 1u, GK_FASTRPC_SCALARS(0u, 3u, 1u),
                             in_enc, ilen, out_enc, sizeof(out_enc),
                             scratch, sizeof(scratch), &res, &out_len);
        assert(res == GK_RPC_AEE_ENOMEMORY);
    }
    (void)open_fds;
    gk_apps_std_destroy(&vfs);
}

/* ---- Suite 2: Mock Transport End-to-End FastRPC Client ---- */
typedef struct {
    int       used;
    uint32_t  handle;
    uint32_t  cb_reg;
    uint32_t  iova;
    uint32_t  size;
    int       read_only;
    uint8_t  *mem;
} mock_buf_t;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    uint32_t        next_handle;
    uint32_t        next_iova;
    uint32_t        cb_reg;
    int             session_open;
    int             session_closed;
    int             unmaps_before_close;
    int             unmaps_after_close;
    int             inject_bad_cb_reg;
    int             inject_bad_init_cb_reg;
    int             inject_bad_iova;
    int             inject_timeout_invoke;
    int             inject_session_init_rc;
    int             inject_session_close_rc;
    int             listener_step;
    int             saw_init2;
    int             saw_close_flag;
    int             worker_got_777;
    uint32_t        flushed_ctx_on_close;
    uint32_t        flushed_res_on_close;
    uint32_t        flushed_len_on_close;
    uint32_t        last_prev_ctx;
    uint32_t        last_prev_res;
    uint32_t        last_prev_out_len;
    uint8_t         last_reply_bytes[256];
    uint64_t        next_mmap_vaddr;
    uint64_t        last_mmap_vaddr;
    uint64_t        last_mmap_size;
    int             mmap_calls;
    int             munmap_calls;
    int             inject_mmap_rc;
    mock_buf_t      bufs[64];
} mock_cdsp_t;

static void mock_init(mock_cdsp_t *m, uint32_t cb_reg) {
    memset(m, 0, sizeof(*m));
    assert(pthread_mutex_init(&m->mu, NULL) == 0);
    assert(pthread_cond_init(&m->cv, NULL) == 0);
    m->next_iova = GAOKUN_CDSP_IOVA_MIN;
    m->next_mmap_vaddr = 0x70000000ULL;
    m->cb_reg = cb_reg;
}

static void mock_destroy(mock_cdsp_t *m) {
    pthread_cond_destroy(&m->cv);
    pthread_mutex_destroy(&m->mu);
}

static mock_buf_t *mock_find(mock_cdsp_t *m, uint32_t h) {
    for (size_t i = 0u; i < 64u; ++i) {
        if (m->bufs[i].used && m->bufs[i].handle == h) return &m->bufs[i];
    }
    return NULL;
}

static int mock_call(void *vctx, uint32_t sel,
                     const uint64_t *sin, uint32_t sin_cnt,
                     const void *st_in, size_t st_in_sz,
                     uint64_t *sout, uint32_t *sout_cnt,
                     void *st_out, size_t *st_out_sz) {
    (void)sout; (void)sout_cnt;
    mock_cdsp_t *m = (mock_cdsp_t *)vctx;
    pthread_mutex_lock(&m->mu);
    int ret = -ENOSYS;

    if (sel == GaokunCdspMethodGetInfo) {
        assert(st_out && st_out_sz && *st_out_sz >= sizeof(gaokun_cdsp_info_t));
        gaokun_cdsp_info_t info;
        memset(&info, 0, sizeof(info));
        info.abi_version = GAOKUN_CDSP_ABI_VERSION;
        info.stage = 4u;
        info.smp2p_ready = 1u;
        info.glink_up = 1u;
        info.cb_reg = m->cb_reg;
        info.smmu_cb_idx = 105u;
        info.sid = gaokun_cdsp_cb_reg_sid(m->cb_reg);
        info.pd_unsigned = m->session_open ? 1u : 0u;
        memcpy(st_out, &info, sizeof(info));
        *st_out_sz = sizeof(info);
        ret = 0;
    } else if (sel == GaokunCdspMethodAllocDma || sel == GaokunCdspMethodImportIOSurface) {
        uint64_t req_sz = 0u;
        int ro = 0;
        if (sel == GaokunCdspMethodAllocDma) {
            assert(st_in_sz == sizeof(gaokun_cdsp_alloc_dma_req_t));
            const gaokun_cdsp_alloc_dma_req_t *r = (const gaokun_cdsp_alloc_dma_req_t *)st_in;
            req_sz = r->size;
            ro = (r->flags & GAOKUN_CDSP_BUF_FLAG_RO) != 0u;
        } else {
            assert(st_in_sz == sizeof(gaokun_cdsp_import_iosurface_req_t));
            const gaokun_cdsp_import_iosurface_req_t *r = (const gaokun_cdsp_import_iosurface_req_t *)st_in;
            req_sz = (r->expected_bytes + GAOKUN_CDSP_PAGE_ALIGN - 1u) & ~(uint64_t)(GAOKUN_CDSP_PAGE_ALIGN - 1u);
            ro = (r->flags & GAOKUN_CDSP_BUF_FLAG_RO) != 0u;
        }
        mock_buf_t *slot = NULL;
        for (size_t i = 0u; i < 64u; ++i) {
            if (!m->bufs[i].used) { slot = &m->bufs[i]; break; }
        }
        assert(slot != NULL);
        slot->used = 1;
        slot->handle = ++m->next_handle;
        slot->cb_reg = m->inject_bad_cb_reg ? 9u : m->cb_reg;
        slot->iova = m->inject_bad_iova ? 0xf0000000u : m->next_iova;
        if (!m->inject_bad_iova) m->next_iova += (uint32_t)req_sz;
        slot->size = (uint32_t)req_sz;
        slot->read_only = ro;
        slot->mem = (uint8_t *)calloc(1u, (size_t)req_sz);
        assert(slot->mem != NULL);

        gaokun_cdsp_buf_resp_t resp;
        memset(&resp, 0, sizeof(resp));
        resp.buf_handle = slot->handle;
        resp.cb_reg = slot->cb_reg;
        resp.iova = slot->iova;
        resp.mapped_size = slot->size;
        resp.dsp_addr = gaokun_cdsp_encode_dma_addr(slot->cb_reg, slot->iova);
        resp.user_va = (sel == GaokunCdspMethodAllocDma) ? (uint64_t)(uintptr_t)slot->mem : 0ULL;
        memcpy(st_out, &resp, sizeof(resp));
        *st_out_sz = sizeof(resp);
        ret = 0;
    } else if (sel == GaokunCdspMethodUnmapBuf) {
        assert(sin_cnt == 1u && sin != NULL);
        mock_buf_t *b = mock_find(m, (uint32_t)sin[0]);
        if (!b) {
            ret = -ENOENT;
        } else {
            if (m->session_closed) m->unmaps_after_close++;
            else m->unmaps_before_close++;
            free(b->mem);
            memset(b, 0, sizeof(*b));
            ret = 0;
        }
    } else if (sel == GaokunCdspMethodSessionInit) {
        assert(st_in_sz == sizeof(gaokun_cdsp_session_init_req_t));
        const gaokun_cdsp_session_init_req_t *r = (const gaokun_cdsp_session_init_req_t *)st_in;
        if (r->attrs & GAOKUN_CDSP_ATTR_UNSIGNED_MODULE) {
            mock_buf_t *sb = mock_find(m, r->shell_buf_handle);
            assert(sb != NULL && sb->read_only == 0 &&
                   r->shell_bytes > 0u && r->shell_bytes <= sb->size);
            uint32_t fl = 0u;
            assert(gk_cdsp_validate_hexagon_elf(sb->mem, r->shell_bytes, &fl) && fl == 0x68u);
        }
        if (m->inject_session_init_rc != 0) {
            ret = m->inject_session_init_rc;
        } else {
            gaokun_cdsp_session_init_resp_t resp;
            memset(&resp, 0, sizeof(resp));
            resp.client_id = 42u;
            resp.cb_reg = (m->inject_bad_cb_reg || m->inject_bad_init_cb_reg) ? 9u : m->cb_reg;
            resp.smmu_cb_idx = 105u;
            resp.sid = gaokun_cdsp_cb_reg_sid(m->cb_reg);
            resp.dsp_retval = 0;
            resp.flags = (r->attrs & GAOKUN_CDSP_ATTR_UNSIGNED_MODULE)
                             ? (GAOKUN_CDSP_SESSION_FLAG_UNSIGNED | GAOKUN_CDSP_SESSION_FLAG_COHERENT)
                             : GAOKUN_CDSP_SESSION_FLAG_ROOT_PD;
            m->session_open = 1;
            memcpy(st_out, &resp, sizeof(resp));
            *st_out_sz = sizeof(resp);
            ret = 0;
        }
    } else if (sel == GaokunCdspMethodReqMmap) {
        assert(st_in_sz == sizeof(gaokun_cdsp_req_mmap_req_t));
        const gaokun_cdsp_req_mmap_req_t *r = (const gaokun_cdsp_req_mmap_req_t *)st_in;
        assert(r->flags == GAOKUN_CDSP_MMAP_ADD_PAGES && r->reserved == 0u && r->vaddrin == 0ULL);
        assert(r->size >= 1ULL && r->size <= GAOKUN_CDSP_REQ_MMAP_MAX_BYTES);
        if (m->inject_mmap_rc != 0) {
            ret = m->inject_mmap_rc;
        } else {
            const uint64_t aligned = (r->size + GAOKUN_CDSP_PAGE_ALIGN - 1ULL) &
                                     ~(uint64_t)(GAOKUN_CDSP_PAGE_ALIGN - 1ULL);
            gaokun_cdsp_req_mmap_resp_t resp;
            memset(&resp, 0, sizeof(resp));
            resp.vaddrout = m->next_mmap_vaddr;
            resp.mapped_size = aligned;
            resp.dsp_retval = 0;
            m->last_mmap_vaddr = resp.vaddrout;
            m->last_mmap_size = aligned;
            m->next_mmap_vaddr += aligned;
            m->mmap_calls++;
            memcpy(st_out, &resp, sizeof(resp));
            *st_out_sz = sizeof(resp);
            ret = 0;
        }
    } else if (sel == GaokunCdspMethodReqMunmap) {
        assert(st_in_sz == sizeof(gaokun_cdsp_req_munmap_req_t));
        const gaokun_cdsp_req_munmap_req_t *r = (const gaokun_cdsp_req_munmap_req_t *)st_in;
        assert(r->vaddrout != 0ULL && r->reserved == 0ULL);
        if (m->inject_mmap_rc != 0) {
            ret = m->inject_mmap_rc;
        } else {
            gaokun_cdsp_req_munmap_resp_t resp;
            memset(&resp, 0, sizeof(resp));
            resp.dsp_retval = 0;
            m->munmap_calls++;
            memcpy(st_out, &resp, sizeof(resp));
            *st_out_sz = sizeof(resp);
            ret = 0;
        }
    } else if (sel == GaokunCdspMethodSessionClose) {
        if (m->inject_session_close_rc != 0) {
            ret = m->inject_session_close_rc;
        } else {
            m->session_closed = 1;
            m->session_open = 0;
            ret = 0;
        }
    } else if (sel == GaokunCdspMethodListenerNext) {
        assert(st_in_sz == sizeof(gaokun_cdsp_listener_req_t));
        const gaokun_cdsp_listener_req_t *r = (const gaokun_cdsp_listener_req_t *)st_in;
        gaokun_cdsp_listener_resp_t resp;
        memset(&resp, 0, sizeof(resp));

        if (r->flags & GAOKUN_CDSP_LISTENER_FLAG_CLOSE) {
            if (r->prev_ctx != 0u) {
                m->flushed_ctx_on_close = r->prev_ctx;
                m->flushed_res_on_close = r->prev_result;
                m->flushed_len_on_close = r->out_buf_len;
            }
            m->saw_close_flag = 1;
            pthread_cond_broadcast(&m->cv);
            resp.status = GAOKUN_CDSP_LISTENER_CLOSED;
            memcpy(st_out, &resp, sizeof(resp));
            *st_out_sz = sizeof(resp);
            ret = 0;
        } else {
            if (r->flags & GAOKUN_CDSP_LISTENER_FLAG_INIT2) m->saw_init2++;
            if (r->prev_ctx != 0u) {
                m->last_prev_ctx = r->prev_ctx;
                m->last_prev_res = r->prev_result;
                m->last_prev_out_len = r->out_buf_len;
                mock_buf_t *ob = mock_find(m, r->out_buf_handle);
                assert(ob != NULL && r->out_buf_len <= ob->size);
                if (r->out_buf_len <= sizeof(m->last_reply_bytes)) {
                    memcpy(m->last_reply_bytes, ob->mem, r->out_buf_len);
                }
            }
            mock_buf_t *ib = mock_find(m, r->in_buf_handle);
            assert(ib != NULL);

            if (m->listener_step == 0) {
                /* Step 0: DSP requests localctl open("apps_std") */
                uint8_t hdr[8];
                gk_rpc_wr32(hdr + 0u, 9u);
                gk_rpc_wr32(hdr + 4u, 32u);
                const gk_rev_iobuf_t args[2] = {{hdr, 8u}, {(const uint8_t *)"apps_std", 9u}};
                const uint32_t oreq[2] = {8u, 32u};
                resp.ctx = 101u;
                resp.handle = 0u;
                resp.sc = GK_FASTRPC_SCALARS(0u, 2u, 2u);
                resp.in_buf_len = pack_inbufs_with_outreq(args, 2u, oreq, 2u, ib->mem, ib->size);
                resp.status = GAOKUN_CDSP_LISTENER_OK;
                m->listener_step++;
            } else if (m->listener_step == 1) {
                /* Step 1: DSP requests apps_std fopen("libtest.so", "rb") */
                uint8_t hdr[8] = {0};
                const gk_rev_iobuf_t args[3] = {
                    {hdr, 8u},
                    {(const uint8_t *)"libtest.so", 11u},
                    {(const uint8_t *)"rb", 3u},
                };
                resp.ctx = 102u;
                resp.handle = 1u;
                resp.sc = GK_FASTRPC_SCALARS(0u, 3u, 1u);
                resp.in_buf_len = gk_fastrpc_encode_outbufs(args, 3u, ib->mem, ib->size);
                resp.status = GAOKUN_CDSP_LISTENER_OK;
                m->listener_step++;
            } else if (m->listener_step == 10) {
                /* Deterministic Finding #5 teardown-flush scenario:
                 * Hand ctx=777 to worker, notify main thread, wait until stop() sets
                 * listener_stop=1 and sends FLAG_CLOSE, then return ctx=777 so worker
                 * dispatches it and flushes ctx=777 before exiting! */
                uint8_t hdr[8];
                gk_rpc_wr32(hdr + 0u, 9u);
                gk_rpc_wr32(hdr + 4u, 32u);
                const gk_rev_iobuf_t args[2] = {{hdr, 8u}, {(const uint8_t *)"apps_std", 9u}};
                const uint32_t oreq[2] = {8u, 32u};
                resp.ctx = 777u;
                resp.handle = 0u;
                resp.sc = GK_FASTRPC_SCALARS(0u, 2u, 2u);
                resp.in_buf_len = pack_inbufs_with_outreq(args, 2u, oreq, 2u, ib->mem, ib->size);
                resp.status = GAOKUN_CDSP_LISTENER_OK;
                m->listener_step = 11;
                m->worker_got_777 = 1;
                pthread_cond_broadcast(&m->cv);
                while (!m->saw_close_flag) {
                    pthread_cond_wait(&m->cv, &m->mu);
                }
            } else {
                resp.status = m->saw_close_flag ? GAOKUN_CDSP_LISTENER_CLOSED
                                                : GAOKUN_CDSP_LISTENER_TIMEOUT;
            }
            memcpy(st_out, &resp, sizeof(resp));
            *st_out_sz = sizeof(resp);
            ret = 0;
        }
    } else if (sel == GaokunCdspMethodInvoke) {
        assert(st_in_sz == sizeof(gaokun_cdsp_invoke_req_t));
        const gaokun_cdsp_invoke_req_t *r = (const gaokun_cdsp_invoke_req_t *)st_in;
        assert(r->handle != GK_FASTRPC_HANDLE_INIT);

        gaokun_cdsp_invoke_resp_t resp;
        memset(&resp, 0, sizeof(resp));
        if (m->inject_timeout_invoke) {
            resp.dsp_retval = -110;
            resp.flags = GAOKUN_CDSP_INVOKE_FLAG_TIMEOUT | GAOKUN_CDSP_INVOKE_FLAG_QUARANT;
            memcpy(st_out, &resp, sizeof(resp));
            *st_out_sz = sizeof(resp);
            ret = 0;
        } else {
            const uint32_t method = GK_REMOTE_SCALARS_METHOD(r->sc);
            if (r->handle == GK_FASTRPC_HANDLE_REMOTECTL && method == GK_REMOTECTL_OPEN) {
                uint8_t *out_hdr = (uint8_t *)(uintptr_t)r->args[2].ptr;
                gk_rpc_wr32(out_hdr + 0u, 0x1001u); /* dynamic skel handle */
                gk_rpc_wr32(out_hdr + 4u, 0u);
            } else if (r->handle == GK_FASTRPC_HANDLE_REMOTECTL && method == GK_REMOTECTL_CLOSE) {
                /* clean close */
            } else if (r->handle == 0x1001u && method == GK_SKEL_METHOD_ECHO) {
                const uint8_t *src = r->args[0].buf_handle
                                         ? (mock_find(m, r->args[0].buf_handle)->mem + r->args[0].offset)
                                         : (const uint8_t *)(uintptr_t)r->args[0].ptr;
                if (GK_REMOTE_SCALARS_INBUFS(r->sc) == 1u) {
                    uint8_t *dst = r->args[1].buf_handle
                                       ? (mock_find(m, r->args[1].buf_handle)->mem + r->args[1].offset)
                                       : (uint8_t *)(uintptr_t)r->args[1].ptr;
                    memcpy(dst, src, (size_t)r->args[0].length);
                } else {
                    const uint32_t mask = gk_rpc_rd32((const uint8_t *)(uintptr_t)r->args[1].ptr);
                    uint8_t *dst = (uint8_t *)(uintptr_t)r->args[2].ptr;
                    for (size_t i = 0u; i < (size_t)r->args[0].length; ++i) {
                        dst[i] = (uint8_t)(src[i] ^ (mask & 0xffu));
                    }
                    gk_cdsp_echo_stat_t stat;
                    stat.bytes_echoed = (uint32_t)r->args[0].length;
                    stat.crc32 = 0x12345678u;
                    stat.pcycles = 4096ULL;
                    memcpy((void *)(uintptr_t)r->args[3].ptr, &stat, sizeof(stat));
                }
            } else if (r->handle == 0x1001u && method == GK_SKEL_METHOD_GET_CAPS) {
                gk_cdsp_skel_caps_t caps;
                memset(&caps, 0, sizeof(caps));
                caps.magic = GK_SKEL_CAPS_MAGIC;
                caps.abi_version = GAOKUN_CDSP_ABI_VERSION;
                caps.arch_version = 0x68u;
                caps.hvx_width_bytes = 128u;
                caps.hvx_threads = 4u;
                caps.hmx_supported = 1u;
                caps.vtcm_scratch_bytes = 256u * 1024u;
                caps.pcycles_now = 99999ULL;
                memcpy((void *)(uintptr_t)r->args[0].ptr, &caps, sizeof(caps));
            } else if (r->handle == 0x1001u && method == GK_SKEL_METHOD_EXEC_GRAPH) {
                const gk_cdsp_exec_req_t *ereq = (const gk_cdsp_exec_req_t *)(uintptr_t)r->args[0].ptr;
                const uint32_t inbufs = GK_REMOTE_SCALARS_INBUFS(r->sc);
                const uint32_t outbufs = GK_REMOTE_SCALARS_OUTBUFS(r->sc);
                const uint32_t extra_vtcm = (ereq->flags & GK_SKEL_EXEC_FLAG_CALLER_VTCM) ? 1u : 0u;
                assert(ereq->magic == GK_SKEL_REQ_MAGIC);
                assert(ereq->n_ext_in == inbufs - 2u);
                assert(ereq->n_ext_out == outbufs - 1u - extra_vtcm);
                assert(ereq->n_ext_in == 1u && ereq->n_ext_out == 1u);
                mock_buf_t *in_mb = mock_find(m, r->args[2].buf_handle);
                mock_buf_t *out_mb = mock_find(m, r->args[4].buf_handle);
                assert(in_mb != NULL && out_mb != NULL);
                for (size_t i = 0u; i < (size_t)r->args[2].length; ++i) {
                    out_mb->mem[i] = (uint8_t)(in_mb->mem[i] ^ 0x5au);
                }
                if (extra_vtcm) {
                    const uint32_t vidx = inbufs + 1u + ereq->n_ext_out;
                    assert(r->args[vidx].length > 0ULL);
                    uint8_t *vptr = r->args[vidx].buf_handle
                                        ? (mock_find(m, r->args[vidx].buf_handle)->mem + r->args[vidx].offset)
                                        : (uint8_t *)(uintptr_t)r->args[vidx].ptr;
                    assert(vptr != NULL);
                    vptr[0] = 0xEEu;
                }
                gk_cdsp_exec_resp_t eresp;
                memset(&eresp, 0, sizeof(eresp));
                eresp.magic = GK_SKEL_RESP_MAGIC;
                eresp.abi_version = GAOKUN_CDSP_ABI_VERSION;
                eresp.graph_rc = 0;
                eresp.ops_executed = 5u;
                eresp.total_pcycles = 12345ULL;
                eresp.vtcm_used = extra_vtcm ? 16384u : 8192u;
                memcpy((void *)(uintptr_t)r->args[3].ptr, &eresp, sizeof(eresp));
            } else {
                resp.dsp_retval = -1;
            }
            memcpy(st_out, &resp, sizeof(resp));
            *st_out_sz = sizeof(resp);
            ret = 0;
        }
    }

    pthread_mutex_unlock(&m->mu);
    return ret;
}

static void mock_close(void *vctx) {
    mock_cdsp_t *m = (mock_cdsp_t *)vctx;
    pthread_mutex_lock(&m->mu);
    for (size_t i = 0u; i < 64u; ++i) {
        if (m->bufs[i].used) {
            free(m->bufs[i].mem);
            memset(&m->bufs[i], 0, sizeof(m->bufs[i]));
        }
    }
    pthread_mutex_unlock(&m->mu);
}

static void test_client_e2e_and_hardening(const char *root_dir) {
    mock_cdsp_t mock;
    mock_init(&mock, 2u);

    gk_cdsp_transport_t tr = {&mock, mock_call, NULL, NULL, mock_close};
    gk_cdsp_open_opts_t opts = {root_dir, 0, &tr};

    gk_cdsp_session_t *sess = NULL;
    assert(gk_cdsp_open(&opts, &sess) == 0 && sess != NULL);

    /* 1. GetInfo */
    gaokun_cdsp_info_t info;
    assert(gk_cdsp_get_info(sess, &info) == 0);
    assert(info.abi_version == GAOKUN_CDSP_ABI_VERSION && info.cb_reg == 2u && info.sid == 0x3182u);

    /* 2. Reject non-v68 shell ELF (flags=0x66) before allocating DMA */
    assert(gk_cdsp_init_unsigned_pd(sess, "bad_v66_shell", NULL) == -ENOEXEC);

    /* 3. Valid Unsigned PD init with fastrpc_shell_unsigned_3 */
    gaokun_cdsp_session_init_resp_t pd_resp;
    assert(gk_cdsp_init_unsigned_pd(sess, NULL, &pd_resp) == 0);
    assert(pd_resp.cb_reg == 2u && pd_resp.sid == 0x3182u &&
           (pd_resp.flags & GAOKUN_CDSP_SESSION_FLAG_UNSIGNED) != 0u);

    /* 4. ListenerNext INIT2 + apps_std reverse-RPC pump */
    assert(gk_cdsp_listener_pump_once(sess, 100u) == 0);
    assert(mock.saw_init2 == 1);
    assert(gk_cdsp_listener_pump_once(sess, 100u) == 0);
    assert(mock.saw_init2 == 1); /* INIT2 sent strictly once */
    assert(mock.last_prev_ctx == 101u && mock.last_prev_res == GK_RPC_AEE_SUCCESS);
    assert(gk_cdsp_listener_pump_once(sess, 100u) == -ETIMEDOUT);
    assert(mock.last_prev_ctx == 102u && mock.last_prev_res == GK_RPC_AEE_SUCCESS);

    gk_apps_std_diag_t diag;
    assert(gk_cdsp_get_vfs_diag(sess, &diag) == 0);
    assert(diag.rev_calls == 2u && diag.open_ok == 1u);

    /* Finding #5 regression: background listener stop while a reply (ctx=777) is pending
     * MUST flush that exact reply with FLAG_CLOSE before pthread_join returns! */
    pthread_mutex_lock(&mock.mu);
    mock.listener_step = 10;
    mock.saw_close_flag = 0;
    mock.worker_got_777 = 0;
    mock.flushed_ctx_on_close = 0u;
    pthread_mutex_unlock(&mock.mu);

    assert(gk_cdsp_listener_start(sess) == 0);
    pthread_mutex_lock(&mock.mu);
    while (!mock.worker_got_777) {
        pthread_cond_wait(&mock.cv, &mock.mu);
    }
    pthread_mutex_unlock(&mock.mu);
    gk_cdsp_listener_stop(sess);
    assert(mock.saw_close_flag == 1);
    assert(mock.flushed_ctx_on_close == 777u);
    assert(mock.flushed_res_on_close == GK_RPC_AEE_SUCCESS);
    assert(mock.flushed_len_on_close > 0u);

    /* 5. IOSurface import validation & zero-copy bounds */
    gk_cdsp_buf_t dummy;
    assert(gk_cdsp_import_iosurface(sess, 0u, 1u, 16384u, 1, &dummy) == -EINVAL);
    assert(gk_cdsp_import_iosurface(sess, 7u, 1u, 0u, 1, &dummy) == -EINVAL);
    assert(gk_cdsp_import_iosurface(sess, 7u, 1u, GK_CDSP_MAX_IOSURFACE_SZ + 1ULL, 1, &dummy) == -EINVAL);

    /* Reject secure cb_reg == 9 or QuRT VA >= 0xf0000000 returned by buggy kernel */
    mock.inject_bad_cb_reg = 1;
    assert(gk_cdsp_import_iosurface(sess, 7u, 1u, 16384u, 1, &dummy) == -EPROTO);
    mock.inject_bad_cb_reg = 0;

    mock.inject_bad_iova = 1;
    assert(gk_cdsp_import_iosurface(sess, 7u, 1u, 16384u, 1, &dummy) == -EPROTO);
    mock.inject_bad_iova = 0;

    /* Valid RO input & RW output IOSurfaces */
    gk_cdsp_buf_t surf_in, surf_out;
    assert(gk_cdsp_import_iosurface(sess, 1001u, 11u, 16384u, 1 /* RO */, &surf_in) == 0);
    assert(gk_cdsp_import_iosurface(sess, 1002u, 22u, 16384u, 0 /* RW */, &surf_out) == 0);
    assert(surf_in.dsp_addr == ((2ULL << 32) | surf_in.iova));
    assert(surf_out.dsp_addr == ((2ULL << 32) | surf_out.iova));

    /* 6. remote_handle64_open + security gates on invoke */
    uint64_t skel_h = 0ULL;
    char dlerr[64];
    assert(gk_remote_handle64_open(
               sess,
               "file:///libgaokun_htp_v68_skel.so?gaokun_htp_v68_skel_invoke&_modver=1.0&_dom=cdsp",
               &skel_h, dlerr, sizeof(dlerr)) == 0);
    assert(skel_h == 0x1001ULL);

    /* Reject forging FASTRPC_INIT_HANDLE (1) */
    assert(gk_remote_handle64_invoke(sess, GK_FASTRPC_HANDLE_INIT, 0u, NULL, 1000u, NULL) == -EPERM);

    /* Reject OOB offset/len, unknown handle, and writing into RO IOSurface */
    {
        gk_cdsp_rpc_arg_t bad_args[2];
        memset(bad_args, 0, sizeof(bad_args));
        bad_args[0].buf_handle = surf_in.buf_handle;
        bad_args[0].offset = 16384u;
        bad_args[0].nLen = 16u;
        bad_args[1].buf_handle = surf_out.buf_handle;
        bad_args[1].nLen = 16u;
        assert(gk_remote_handle64_invoke(sess, skel_h, GK_FASTRPC_SCALARS(0u, 1u, 1u),
                                         bad_args, 1000u, NULL) == -ERANGE);

        /* RO buffer in outbuf slot -> EACCES */
        bad_args[0].offset = 0u;
        bad_args[1].buf_handle = surf_in.buf_handle;
        assert(gk_remote_handle64_invoke(sess, skel_h, GK_FASTRPC_SCALARS(0u, 1u, 1u),
                                         bad_args, 1000u, NULL) == -EACCES);

        /* Unknown handle -> ENOENT */
        bad_args[1].buf_handle = 99999u;
        assert(gk_remote_handle64_invoke(sess, skel_h, GK_FASTRPC_SCALARS(0u, 1u, 1u),
                                         bad_args, 1000u, NULL) == -ENOENT);
    }

    /* 7. Skel ECHO, ECHO_XOR, GET_CAPS, and EXEC_GRAPH (with & without opt_vtcm) */
    {
        const uint8_t msg[] = "HelloHexagonV68";
        uint8_t rx[sizeof(msg)] = {0};
        int32_t rv = -1;
        assert(gk_cdsp_skel_echo(sess, skel_h, msg, (uint32_t)sizeof(msg), rx, &rv) == 0);
        assert(rv == 0 && memcmp(msg, rx, sizeof(msg)) == 0);

        gk_cdsp_echo_stat_t st;
        assert(gk_cdsp_skel_echo_xor(sess, skel_h, msg, (uint32_t)sizeof(msg), 0xa5u, rx, &st, &rv) == 0);
        assert(rv == 0 && st.bytes_echoed == sizeof(msg) && st.crc32 == 0x12345678u);
        for (size_t i = 0u; i < sizeof(msg); ++i) assert(rx[i] == (uint8_t)(msg[i] ^ 0xa5u));

        gk_cdsp_skel_caps_t caps;
        assert(gk_cdsp_skel_get_caps(sess, skel_h, &caps, &rv) == 0);
        assert(caps.magic == GK_SKEL_CAPS_MAGIC && caps.arch_version == 0x68u &&
               caps.hvx_width_bytes == 128u && caps.hvx_threads == 4u && caps.hmx_supported == 1u);

        mock_buf_t *in_mb = mock_find(&mock, surf_in.buf_handle);
        mock_buf_t *out_mb = mock_find(&mock, surf_out.buf_handle);
        for (size_t i = 0u; i < 64u; ++i) in_mb->mem[i] = (uint8_t)(i + 1u);

        const uint8_t fake_plan[32] = {0x52, 0x47, 0x4b, 0x47};
        gk_cdsp_rpc_arg_t ext_in[1] = {{NULL, 64u, surf_in.buf_handle, 0u}};
        gk_cdsp_rpc_arg_t ext_out[1] = {{NULL, 64u, surf_out.buf_handle, 0u}};
        gk_cdsp_exec_resp_t eresp;
        /* Reject uint32 wraparound, unknown flags, CALLER_VTCM without opt_vtcm, and 0-len opt_vtcm */
        assert(gk_cdsp_skel_exec_graph(sess, skel_h, fake_plan, sizeof(fake_plan), 0u,
                                       ext_in, 0xfffffffeu, ext_out, 1u, NULL, 5000u, &eresp, &rv) == -EINVAL);
        assert(gk_cdsp_skel_exec_graph(sess, skel_h, fake_plan, sizeof(fake_plan), 0u,
                                       ext_in, 1u, ext_out, 0xffffffffu, NULL, 5000u, &eresp, &rv) == -EINVAL);
        assert(gk_cdsp_skel_exec_graph(sess, skel_h, fake_plan, sizeof(fake_plan), (1u << 7),
                                       ext_in, 1u, ext_out, 1u, NULL, 5000u, &eresp, &rv) == -EINVAL);
        assert(gk_cdsp_skel_exec_graph(sess, skel_h, fake_plan, sizeof(fake_plan),
                                       GK_SKEL_EXEC_FLAG_CALLER_VTCM,
                                       ext_in, 1u, ext_out, 1u, NULL, 5000u, &eresp, &rv) == -EINVAL);
        uint8_t vtcm_buf[256];
        memset(vtcm_buf, 0, sizeof(vtcm_buf));
        gk_cdsp_rpc_arg_t zero_vtcm = {vtcm_buf, 0u, 0u, 0u};
        assert(gk_cdsp_skel_exec_graph(sess, skel_h, fake_plan, sizeof(fake_plan), 0u,
                                       ext_in, 1u, ext_out, 1u, &zero_vtcm, 5000u, &eresp, &rv) == -EINVAL);

        /* EXEC_GRAPH without opt_vtcm */
        assert(gk_cdsp_skel_exec_graph(sess, skel_h, fake_plan, sizeof(fake_plan), 0u,
                                       ext_in, 1u, ext_out, 1u, NULL, 5000u, &eresp, &rv) == 0);
        assert(rv == 0 && eresp.magic == GK_SKEL_RESP_MAGIC &&
               eresp.ops_executed == 5u && eresp.vtcm_used == 8192u);
        for (size_t i = 0u; i < 64u; ++i) assert(out_mb->mem[i] == (uint8_t)((i + 1u) ^ 0x5au));

        /* Finding #2 regression: EXEC_GRAPH with opt_vtcm auto-sets bit 0 and aligns outbufs */
        gk_cdsp_rpc_arg_t caller_vtcm = {vtcm_buf, sizeof(vtcm_buf), 0u, 0u};
        assert(gk_cdsp_skel_exec_graph(sess, skel_h, fake_plan, sizeof(fake_plan), 0u,
                                       ext_in, 1u, ext_out, 1u, &caller_vtcm, 5000u, &eresp, &rv) == 0);
        assert(rv == 0 && eresp.magic == GK_SKEL_RESP_MAGIC &&
               eresp.vtcm_used == 16384u && vtcm_buf[0] == 0xEEu);
    }

    assert(gk_remote_handle64_close(sess, skel_h) == 0);

    /* Close must run SessionClose BEFORE unmapping shell/listener/remaining IOSurface buffers! */
    const int unmaps_pre = mock.unmaps_before_close;
    gk_cdsp_close(sess);
    assert(mock.session_closed == 1);
    assert(mock.unmaps_before_close == unmaps_pre);
    assert(mock.unmaps_after_close >= 5); /* listener_in, listener_out, shell, surf_in, surf_out */
    mock_destroy(&mock);

    /* 8. PR #135 Timeout Quarantine: timed-out session NEVER calls UnmapBuf */
    mock_init(&mock, 3u);
    assert(gk_cdsp_open(&opts, &sess) == 0);
    assert(gk_cdsp_init_root_pd(sess, NULL) == 0);
    gk_cdsp_buf_t qbuf;
    assert(gk_cdsp_alloc_dma(sess, 16384u, 0, &qbuf) == 0);
    mock.inject_timeout_invoke = 1;
    assert(gk_remote_handle64_invoke(sess, 0x1001ULL, GK_FASTRPC_SCALARS(0u, 0u, 0u),
                                     NULL, 500u, NULL) == -ETIMEDOUT);
    /* Subsequent unmap MUST refuse with -EBUSY, and close MUST NOT call UnmapBuf */
    assert(gk_cdsp_unmap_buf(sess, &qbuf) == -EBUSY);
    gk_cdsp_close(sess);
    assert(mock.session_closed == 1);
    assert(mock.unmaps_before_close == 0 && mock.unmaps_after_close == 0);
    mock_destroy(&mock);

    /* 9. Finding #4 regression (a): SessionClose returning -ETIMEDOUT/-EIO MUST quarantine
     * and NEVER unmap shell/listener/tensor buffers! */
    mock_init(&mock, 4u);
    assert(gk_cdsp_open(&opts, &sess) == 0);
    assert(gk_cdsp_init_unsigned_pd(sess, NULL, NULL) == 0);
    gk_cdsp_buf_t live_buf;
    assert(gk_cdsp_alloc_dma(sess, 16384u, 0, &live_buf) == 0);
    mock.inject_session_close_rc = -ETIMEDOUT;
    gk_cdsp_close(sess);
    assert(mock.session_closed == 0);
    assert(mock.unmaps_before_close == 0 && mock.unmaps_after_close == 0);
    mock_destroy(&mock);

    /* 10. Finding #4 regression (b): malformed Unsigned PD SessionInit resp (rc==0, bad cb_reg)
     * MUST quarantine and NEVER unmap shell_buf or pre-allocated DMA! */
    mock_init(&mock, 5u);
    assert(gk_cdsp_open(&opts, &sess) == 0);
    gk_cdsp_buf_t pre_buf;
    assert(gk_cdsp_alloc_dma(sess, 16384u, 0, &pre_buf) == 0);
    mock.inject_bad_init_cb_reg = 1;
    assert(gk_cdsp_init_unsigned_pd(sess, NULL, NULL) == -EPROTO);
    assert(gk_cdsp_unmap_buf(sess, &pre_buf) == -EBUSY);
    gk_cdsp_close(sess);
    assert(mock.unmaps_before_close == 0 && mock.unmaps_after_close == 0);
    mock_destroy(&mock);

    /* 11. Batch 61 regression: Unsigned PD SessionInit transport -EIO (DSP fatal / SMMU poison)
     * MUST quarantine and NEVER unmap shell_buf (RW) or pre-allocated DMA! */
    mock_init(&mock, 6u);
    assert(gk_cdsp_open(&opts, &sess) == 0);
    mock.inject_session_init_rc = -EIO;
    assert(gk_cdsp_init_unsigned_pd(sess, NULL, NULL) == -EIO);
    gk_cdsp_close(sess);
    assert(mock.unmaps_before_close == 0 && mock.unmaps_after_close == 0);
    mock_destroy(&mock);

    /* 12. Batch 65: apps_mem reverse-RPC (request_map64/unmap64 + 32-bit + bounds + rollback + quarantine) */
    mock_init(&mock, 7u);
    assert(gk_cdsp_open(&opts, &sess) == 0);
    assert(gk_cdsp_init_unsigned_pd(sess, NULL, NULL) == 0);
    {
        uint8_t in_enc[512], out_enc[512], scr[256];
        uint32_t res = 0u, olen = 0u;
        gk_rev_decoded_call_t dec;

        /* localctl_open("apps_mem") -> handle 2 (GK_HANDLE_APPS_MEM) */
        uint8_t lhdr[8];
        gk_rpc_wr32(lhdr + 0u, 9u);
        gk_rpc_wr32(lhdr + 4u, 64u);
        const gk_rev_iobuf_t lib[2] = {{lhdr, 8u}, {(const uint8_t *)"apps_mem", 9u}};
        const uint32_t oreq2[2] = {8u, 64u};
        uint32_t ilen = pack_inbufs_with_outreq(lib, 2u, oreq2, 2u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&sess->vfs, 0u, GK_FASTRPC_SCALARS(0u, 2u, 2u),
                             in_enc, ilen, out_enc, sizeof(out_enc), scr, sizeof(scr), &res, &olen);
        assert(res == GK_RPC_AEE_SUCCESS && olen > 0u);
        assert(gk_fastrpc_decode_inbufs(out_enc, olen, 2u, 0u, &dec));
        assert(gk_rpc_rd32(dec.in[0].p + 0u) == 2u && gk_rpc_rd32(dec.in[0].p + 4u) == 0u);

        /* Method 2 (request_map64): exact live SC8280XP sc=0x02010100, 32 B in -> 16 B out */
        uint8_t m64_in[32];
        memset(m64_in, 0, sizeof(m64_in));
        gk_rpc_wr32(m64_in + 0u, 0u);          /* heapid */
        gk_rpc_wr32(m64_in + 4u, 0xa0000000u); /* lflags */
        gk_rpc_wr32(m64_in + 8u, GAOKUN_CDSP_MMAP_ADD_PAGES);
        gk_rpc_wr64(m64_in + 16u, 0ULL);       /* vin */
        gk_rpc_wr64(m64_in + 24u, 0x1000ULL);  /* len = 4 KiB */
        const gk_rev_iobuf_t m64_ib[1] = {{m64_in, sizeof(m64_in)}};
        const uint32_t m64_oreq[1] = {16u};
        ilen = pack_inbufs_with_outreq(m64_ib, 1u, m64_oreq, 1u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&sess->vfs, 2u, 0x02010100u,
                             in_enc, ilen, out_enc, sizeof(out_enc), scr, sizeof(scr), &res, &olen);
        assert(res == GK_RPC_AEE_SUCCESS && olen > 0u);
        assert(gk_fastrpc_decode_inbufs(out_enc, olen, 1u, 0u, &dec));
        assert(dec.in[0].s == 16u && gk_rpc_rd64(dec.in[0].p + 0u) == 0ULL);
        const uint64_t mapped_va = gk_rpc_rd64(dec.in[0].p + 8u);
        assert(mapped_va == 0x70000000ULL && mock.mmap_calls == 1);

        /* Tiny out_enc_cap MUST roll back kernel mmap via ReqMunmap! */
        gk_apps_std_dispatch(&sess->vfs, 2u, 0x02010100u,
                             in_enc, ilen, out_enc, 8u, scr, sizeof(scr), &res, &olen);
        assert(res == GK_RPC_AEE_ENOMEMORY && mock.mmap_calls == 2 && mock.munmap_calls == 1);

        /* Method 3 (request_unmap64): 16 B in -> 0 out */
        uint8_t u64_in[16];
        gk_rpc_wr64(u64_in + 0u, mapped_va);
        gk_rpc_wr64(u64_in + 8u, 0x1000ULL);
        const gk_rev_iobuf_t u64_ib[1] = {{u64_in, sizeof(u64_in)}};
        ilen = gk_fastrpc_encode_outbufs(u64_ib, 1u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&sess->vfs, 2u, GK_FASTRPC_SCALARS(3u, 1u, 0u),
                             in_enc, ilen, out_enc, sizeof(out_enc), scr, sizeof(scr), &res, &olen);
        assert(res == GK_RPC_AEE_SUCCESS && mock.munmap_calls == 2);

        /* Method 0/1 (32-bit request_map / request_unmap) */
        uint8_t m32_in[20];
        memset(m32_in, 0, sizeof(m32_in));
        gk_rpc_wr32(m32_in + 8u, GAOKUN_CDSP_MMAP_ADD_PAGES);
        gk_rpc_wr32(m32_in + 16u, 8192u);
        const gk_rev_iobuf_t m32_ib[1] = {{m32_in, sizeof(m32_in)}};
        const uint32_t m32_oreq[1] = {8u};
        ilen = pack_inbufs_with_outreq(m32_ib, 1u, m32_oreq, 1u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&sess->vfs, 2u, GK_FASTRPC_SCALARS(0u, 1u, 1u),
                             in_enc, ilen, out_enc, sizeof(out_enc), scr, sizeof(scr), &res, &olen);
        assert(res == GK_RPC_AEE_SUCCESS && gk_fastrpc_decode_inbufs(out_enc, olen, 1u, 0u, &dec));
        assert(dec.in[0].s == 8u && gk_rpc_rd32(dec.in[0].p + 0u) == 0u);
        const uint32_t va32 = gk_rpc_rd32(dec.in[0].p + 4u);
        assert(va32 != 0u);

        uint8_t u32_in[8];
        gk_rpc_wr32(u32_in + 0u, va32);
        gk_rpc_wr32(u32_in + 4u, 8192u);
        const gk_rev_iobuf_t u32_ib[1] = {{u32_in, sizeof(u32_in)}};
        ilen = gk_fastrpc_encode_outbufs(u32_ib, 1u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&sess->vfs, 2u, GK_FASTRPC_SCALARS(1u, 1u, 0u),
                             in_enc, ilen, out_enc, sizeof(out_enc), scr, sizeof(scr), &res, &olen);
        assert(res == GK_RPC_AEE_SUCCESS && mock.munmap_calls == 3);

        /* Reject bad len (<=0, >32 MiB), bad rflags, non-zero vin, zero vadsp */
        gk_rpc_wr64(m64_in + 24u, 0ULL);
        ilen = pack_inbufs_with_outreq(m64_ib, 1u, m64_oreq, 1u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&sess->vfs, 2u, 0x02010100u, in_enc, ilen, out_enc, sizeof(out_enc), scr, sizeof(scr), &res, &olen);
        assert(res == GK_RPC_AEE_EINVALID);

        gk_rpc_wr64(m64_in + 24u, (uint64_t)GK_APPS_MEM_MAX_MAP_BYTES + 1ULL);
        ilen = pack_inbufs_with_outreq(m64_ib, 1u, m64_oreq, 1u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&sess->vfs, 2u, 0x02010100u, in_enc, ilen, out_enc, sizeof(out_enc), scr, sizeof(scr), &res, &olen);
        assert(res == GK_RPC_AEE_EINVALID);

        gk_rpc_wr64(u64_in + 0u, 0ULL);
        ilen = gk_fastrpc_encode_outbufs(u64_ib, 1u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&sess->vfs, 2u, GK_FASTRPC_SCALARS(3u, 1u, 0u), in_enc, ilen, out_enc, sizeof(out_enc), scr, sizeof(scr), &res, &olen);
        assert(res == GK_RPC_AEE_EINVALID);

        /* Undersized out_req[0] (< 16 B) MUST fail fast with ENOMEMORY without calling ReqMmap */
        gk_rpc_wr64(m64_in + 24u, 0x1000ULL);
        const uint32_t small_oreq[1] = {8u};
        const int mmap_before_fastfail = mock.mmap_calls;
        ilen = pack_inbufs_with_outreq(m64_ib, 1u, small_oreq, 1u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&sess->vfs, 2u, 0x02010100u, in_enc, ilen, out_enc, sizeof(out_enc), scr, sizeof(scr), &res, &olen);
        assert(res == GK_RPC_AEE_ENOMEMORY && mock.mmap_calls == mmap_before_fastfail);

        /* Benign -ENOMEM / -ENOSPC / -ENOENT MUST map to AEE_ENOMEMORY / AEE_EFAILED (NOT 0xFFFFFFFF)
         * and MUST NOT falsely quarantine a healthy session! */
        ilen = pack_inbufs_with_outreq(m64_ib, 1u, m64_oreq, 1u, in_enc, sizeof(in_enc));
        mock.inject_mmap_rc = -ENOMEM;
        gk_apps_std_dispatch(&sess->vfs, 2u, 0x02010100u, in_enc, ilen, out_enc, sizeof(out_enc), scr, sizeof(scr), &res, &olen);
        assert(res == GK_RPC_AEE_ENOMEMORY);

        mock.inject_mmap_rc = -ENOSPC;
        gk_apps_std_dispatch(&sess->vfs, 2u, 0x02010100u, in_enc, ilen, out_enc, sizeof(out_enc), scr, sizeof(scr), &res, &olen);
        assert(res == GK_RPC_AEE_ENOMEMORY);

        gk_rpc_wr64(u64_in + 0u, mapped_va);
        mock.inject_mmap_rc = -ENOENT;
        ilen = gk_fastrpc_encode_outbufs(u64_ib, 1u, in_enc, sizeof(in_enc));
        gk_apps_std_dispatch(&sess->vfs, 2u, GK_FASTRPC_SCALARS(3u, 1u, 0u), in_enc, ilen, out_enc, sizeof(out_enc), scr, sizeof(scr), &res, &olen);
        assert(res == GK_RPC_AEE_EFAILED);

        /* Session MUST still be healthy after -ENOMEM / -ENOSPC / -ENOENT! */
        mock.inject_mmap_rc = 0;
        uint64_t ok_va = 0ULL;
        int32_t ok_rv = -1;
        assert(gk_cdsp_req_mmap(sess, GAOKUN_CDSP_MMAP_ADD_PAGES, 0ULL, 4096u, &ok_va, &ok_rv) == 0);
        assert(ok_va != 0ULL && ok_rv == 0);
        assert(gk_cdsp_req_munmap(sess, ok_va, 4096u, &ok_rv) == 0 && ok_rv == 0);

        /* ReqMmap timeout MUST trigger PR #135 quarantine */
        mock.inject_mmap_rc = -ETIMEDOUT;
        uint64_t qva = 0ULL;
        int32_t qrv = -1;
        assert(gk_cdsp_req_mmap(sess, GAOKUN_CDSP_MMAP_ADD_PAGES, 0ULL, 4096u, &qva, &qrv) == -ETIMEDOUT);
        assert(qrv == 0);
        assert(gk_cdsp_req_mmap(sess, GAOKUN_CDSP_MMAP_ADD_PAGES, 0ULL, 4096u, &qva, &qrv) == -EBUSY);
    }
    gk_cdsp_close(sess);
    assert(mock.unmaps_before_close == 0 && mock.unmaps_after_close == 0);
    mock_destroy(&mock);
}

int main(void) {
    char tmpl[] = "/tmp/gk3_cdsprpc_test_XXXXXX";
    char *base = mkdtemp(tmpl);
    assert(base != NULL);

    char root_dir[512], sub_dir[512], outside_file[512], tmp_path[512];
    snprintf(root_dir, sizeof(root_dir), "%s/dsp", base);
    snprintf(sub_dir, sizeof(sub_dir), "%s/sub", root_dir);
    snprintf(outside_file, sizeof(outside_file), "%s/outside_secret.txt", base);
    assert(mkdir(root_dir, 0755) == 0);
    assert(mkdir(sub_dir, 0755) == 0);
    write_file_bytes(outside_file, "TOP_SECRET_OUTSIDE_SANDBOX", 26u);

    uint8_t elf_v68[128], elf_v66[128];
    make_hexagon_elf(elf_v68, sizeof(elf_v68), 3u, 0xa4u, 0x68u);
    make_hexagon_elf(elf_v66, sizeof(elf_v66), 3u, 0xa4u, 0x66u);

    snprintf(tmp_path, sizeof(tmp_path), "%s/libtest.so", root_dir);
    write_file_bytes(tmp_path, elf_v68, sizeof(elf_v68));
    snprintf(tmp_path, sizeof(tmp_path), "%s/nested_ok.so", sub_dir);
    write_file_bytes(tmp_path, elf_v68, sizeof(elf_v68));
    snprintf(tmp_path, sizeof(tmp_path), "%s/fastrpc_shell_unsigned_3", root_dir);
    write_file_bytes(tmp_path, elf_v68, sizeof(elf_v68));
    snprintf(tmp_path, sizeof(tmp_path), "%s/bad_v66_shell", root_dir);
    write_file_bytes(tmp_path, elf_v66, sizeof(elf_v66));

    /* 70,000-byte file to verify 64 KiB listener fread clamping & s->pos preservation */
    uint8_t *big_data = (uint8_t *)malloc(70000u);
    assert(big_data != NULL);
    for (uint32_t i = 0u; i < 70000u; ++i) big_data[i] = (uint8_t)((i * 13u + 7u) & 0xffu);
    snprintf(tmp_path, sizeof(tmp_path), "%s/big_lib.so", root_dir);
    write_file_bytes(tmp_path, big_data, 70000u);
    free(big_data);

    /* Plant adversarial symlinks inside sandbox */
    snprintf(tmp_path, sizeof(tmp_path), "%s/evil_link.so", root_dir);
    assert(symlink(outside_file, tmp_path) == 0);
    snprintf(tmp_path, sizeof(tmp_path), "%s/sub_link", root_dir);
    assert(symlink(base, tmp_path) == 0);
    snprintf(tmp_path, sizeof(tmp_path), "%s/nested_escape.so", sub_dir);
    assert(symlink("../../outside_secret.txt", tmp_path) == 0);

    test_apps_std_sandbox(root_dir, outside_file);
    test_client_e2e_and_hardening(root_dir);

    /* Cleanup temp directory */
    snprintf(tmp_path, sizeof(tmp_path), "%s/nested_escape.so", sub_dir); unlink(tmp_path);
    snprintf(tmp_path, sizeof(tmp_path), "%s/nested_ok.so", sub_dir); unlink(tmp_path);
    snprintf(tmp_path, sizeof(tmp_path), "%s/sub_link", root_dir); unlink(tmp_path);
    snprintf(tmp_path, sizeof(tmp_path), "%s/evil_link.so", root_dir); unlink(tmp_path);
    snprintf(tmp_path, sizeof(tmp_path), "%s/big_lib.so", root_dir); unlink(tmp_path);
    snprintf(tmp_path, sizeof(tmp_path), "%s/bad_v66_shell", root_dir); unlink(tmp_path);
    snprintf(tmp_path, sizeof(tmp_path), "%s/fastrpc_shell_unsigned_3", root_dir); unlink(tmp_path);
    snprintf(tmp_path, sizeof(tmp_path), "%s/libtest.so", root_dir); unlink(tmp_path);
    rmdir(sub_dir);
    rmdir(root_dir);
    unlink(outside_file);
    rmdir(base);

    puts("PASS gaokun_cdsprpc_host (apps_std sandbox, Unsigned PD, ListenerNext, IOSurface, FastRPC, quarantine)");
    return 0;
}
