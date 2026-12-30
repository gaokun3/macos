/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* cdsp-probe: CLI diagnostic utility for SC8280XP CDSP0 (GaokunCdsp).
 *
 * Commands:
 *   cdsp-probe --info [--json]
 *   cdsp-probe --echo [text] [--dsp-dir DIR] [--skel URI]
 *   cdsp-probe --iosurface-roundtrip [--bytes N] [--dsp-dir DIR] [--skel URI]
 *   cdsp-probe --exec-skel <so_name> [--sym SYMBOL] [--dsp-dir DIR] [--json] */
#include "libgaokun_cdsprpc.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__) && !defined(GK_CDSPRPC_NO_IOKIT)
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurface.h>
#define GK_HAS_IOSURFACE 1
#else
#define GK_HAS_IOSURFACE 0
#endif

static const char *kDefaultSkelUri =
    "file:///libgaokun_htp_v68_skel.so?gaokun_htp_v68_skel_invoke&_modver=1.0&_dom=cdsp";

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  --info                     Query GaokunCdsp kernel driver status\n"
            "  --echo [TEXT]              Init Unsigned PD, open skel, run method 0 ECHO\n"
            "  --iosurface-roundtrip      Create IOSurface, zero-copy import, ECHO roundtrip\n"
            "  --exec-skel <SO_NAME>      Load <SO_NAME> from dsp-dir, query GET_CAPS + ECHO\n"
            "  --sym <SYMBOL>             Skel entry symbol (default: gaokun_htp_v68_skel_invoke)\n"
            "  --dsp-dir <DIR>            Sandboxed DSP library dir (default: %s)\n"
            "  --bytes <N>                IOSurface byte size (default: 65536)\n"
            "  --json                     Print structured JSON output\n",
            prog, GK_APPS_STD_DEFAULT_ROOT);
}

static int cmd_info(gk_cdsp_session_t *sess, int as_json) {
    gaokun_cdsp_info_t info;
    const int rc = gk_cdsp_get_info(sess, &info);
    if (rc != 0) {
        fprintf(stderr, "cdsp-probe: GetInfo failed: %d (%s)\n", rc, strerror(-rc));
        return 1;
    }
    if (as_json) {
        printf("{\"abi_version\":%u,\"stage\":%u,\"smp2p_ready\":%u,\"glink_up\":%u,"
               "\"cb_reg\":%u,\"smmu_cb_idx\":%u,\"sid\":%u,\"pd_unsigned\":%u,"
               "\"invoke_count\":%" PRIu64 ",\"invoke_err_count\":%" PRIu64 ","
               "\"mapped_bytes\":%" PRIu64 ",\"iosurface_hits\":%" PRIu64 "}\n",
               info.abi_version, info.stage, info.smp2p_ready, info.glink_up,
               info.cb_reg, info.smmu_cb_idx, info.sid, info.pd_unsigned,
               info.invoke_count, info.invoke_err_count,
               info.mapped_bytes, info.iosurface_hits);
    } else {
        printf("GaokunCdsp abi=0x%08x stage=%u smp2p=%u glink=%u cb_reg=%u smmu_cb=%u "
               "sid=0x%04x unsigned=%u invokes=%" PRIu64 " errs=%" PRIu64
               " mapped=%" PRIu64 " iosurf_hits=%" PRIu64 "\n",
               info.abi_version, info.stage, info.smp2p_ready, info.glink_up,
               info.cb_reg, info.smmu_cb_idx, info.sid, info.pd_unsigned,
               info.invoke_count, info.invoke_err_count,
               info.mapped_bytes, info.iosurface_hits);
    }
    return 0;
}

static int start_unsigned_and_open(gk_cdsp_session_t *sess, const char *uri,
                                   uint64_t *out_handle,
                                   gaokun_cdsp_session_init_resp_t *out_pd) {
    int rc = gk_cdsp_init_unsigned_pd(sess, GK_CDSP_DEFAULT_SHELL, out_pd);
    if (rc != 0) {
        fprintf(stderr, "cdsp-probe: init_unsigned_pd failed: %d (%s)\n", rc, strerror(-rc));
        return rc;
    }
    rc = gk_cdsp_listener_start(sess);
    if (rc != 0) {
        fprintf(stderr, "cdsp-probe: listener_start failed: %d (%s)\n", rc, strerror(-rc));
        return rc;
    }
    char dlerr[256];
    rc = gk_remote_handle64_open(sess, uri, out_handle, dlerr, sizeof(dlerr));
    if (rc != 0) {
        fprintf(stderr, "cdsp-probe: remote_handle64_open(%s) failed: %d (%s) dlerr='%s'\n",
                uri, rc, strerror(-rc), dlerr);
        return rc;
    }
    return 0;
}

static int cmd_echo(gk_cdsp_session_t *sess, const char *uri, const char *text, int as_json) {
    uint64_t handle = 0ULL;
    gaokun_cdsp_session_init_resp_t pd;
    if (start_unsigned_and_open(sess, uri, &handle, &pd) != 0) return 1;

    const char *msg = (text && text[0]) ? text : "gaokun3-cdsp-echo-v68";
    const uint32_t len = (uint32_t)strlen(msg) + 1u;
    uint8_t *rx = (uint8_t *)calloc(1u, len);
    if (!rx) {
        (void)gk_remote_handle64_close(sess, handle);
        return 1;
    }

    int32_t dsp_rv = 0;
    const int rc = gk_cdsp_skel_echo(sess, handle, (const uint8_t *)msg, len, rx, &dsp_rv);
    const int match = (rc == 0 && memcmp(msg, rx, len) == 0);
    (void)gk_remote_handle64_close(sess, handle);

    if (as_json) {
        printf("{\"ok\":%s,\"rc\":%d,\"dsp_rv\":%d,\"bytes\":%u,\"cb_reg\":%u,\"sid\":%u}\n",
               match ? "true" : "false", rc, dsp_rv, len, pd.cb_reg, pd.sid);
    } else {
        printf("ECHO %s rc=%d dsp_rv=%d bytes=%u cb_reg=%u sid=0x%04x\n",
               match ? "PASS" : "FAIL", rc, dsp_rv, len, pd.cb_reg, pd.sid);
    }
    free(rx);
    return match ? 0 : 1;
}

static int cmd_exec_skel(gk_cdsp_session_t *sess, const char *so_name, const char *sym, int as_json) {
    if (!so_name || !so_name[0] || strchr(so_name, '/') || strstr(so_name, "..")) {
        fprintf(stderr, "cdsp-probe: --exec-skel requires a bare .so filename inside dsp-dir\n");
        return 2;
    }
    const char *entry = (sym && sym[0]) ? sym : "gaokun_htp_v68_skel_invoke";
    char uri[GK_FASTRPC_MAX_URI_LEN];
    const int n = snprintf(uri, sizeof(uri), "file:///%s?%s&_modver=1.0&_dom=cdsp", so_name, entry);
    if (n <= 0 || (size_t)n >= sizeof(uri)) return 2;

    uint64_t handle = 0ULL;
    gaokun_cdsp_session_init_resp_t pd;
    if (start_unsigned_and_open(sess, uri, &handle, &pd) != 0) return 1;

    gk_cdsp_skel_caps_t caps;
    int32_t caps_rv = 0;
    const int crc = gk_cdsp_skel_get_caps(sess, handle, &caps, &caps_rv);

    const uint8_t probe[16] = "GK3_SKEL_PROBE!";
    uint8_t rx[16];
    memset(rx, 0, sizeof(rx));
    int32_t echo_rv = 0;
    const int erc = gk_cdsp_skel_echo(sess, handle, probe, sizeof(probe), rx, &echo_rv);
    const int echo_ok = (erc == 0 && memcmp(probe, rx, sizeof(probe)) == 0);
    (void)gk_remote_handle64_close(sess, handle);

    gk_apps_std_diag_t vdiag;
    (void)gk_cdsp_get_vfs_diag(sess, &vdiag);

    if (as_json) {
        printf("{\"ok\":%s,\"skel\":\"%s\",\"cb_reg\":%u,\"sid\":%u,"
               "\"caps_rc\":%d,\"arch_version\":%u,\"hvx_width\":%u,\"hvx_threads\":%u,"
               "\"hmx_supported\":%u,\"vtcm_scratch_bytes\":%u,\"pcycles_now\":%" PRIu64 ","
               "\"echo_ok\":%s,\"vfs_rev_calls\":%u,\"vfs_open_ok\":%u}\n",
               (crc == 0 && echo_ok) ? "true" : "false", so_name, pd.cb_reg, pd.sid,
               crc, caps.arch_version, caps.hvx_width_bytes, caps.hvx_threads,
               caps.hmx_supported, caps.vtcm_scratch_bytes, caps.pcycles_now,
               echo_ok ? "true" : "false", vdiag.rev_calls, vdiag.open_ok);
    } else {
        printf("SKEL %s %s cb_reg=%u sid=0x%04x arch=0x%x hvx=%ux%uB hmx=%u vtcm=%u echo=%s vfs=%u/%u\n",
               so_name, (crc == 0 && echo_ok) ? "PASS" : "FAIL",
               pd.cb_reg, pd.sid, caps.arch_version, caps.hvx_threads, caps.hvx_width_bytes,
               caps.hmx_supported, caps.vtcm_scratch_bytes, echo_ok ? "OK" : "FAIL",
               vdiag.open_ok, vdiag.rev_calls);
    }
    return (crc == 0 && echo_ok) ? 0 : 1;
}

static int cmd_iosurface_roundtrip(gk_cdsp_session_t *sess, const char *uri,
                                   uint32_t nbytes, int as_json) {
#if !GK_HAS_IOSURFACE
    (void)sess; (void)uri; (void)nbytes; (void)as_json;
    fprintf(stderr, "cdsp-probe: IOSurface requires macOS build\n");
    return 1;
#else
    if (nbytes < GAOKUN_CDSP_PAGE_ALIGN) nbytes = GAOKUN_CDSP_PAGE_ALIGN;
    nbytes = (nbytes + GAOKUN_CDSP_PAGE_ALIGN - 1u) & ~(GAOKUN_CDSP_PAGE_ALIGN - 1u);

    uint64_t handle = 0ULL;
    gaokun_cdsp_session_init_resp_t pd;
    if (start_unsigned_and_open(sess, uri, &handle, &pd) != 0) return 1;

    /* Create two 16 KiB-aligned IOSurfaces (RO input + RW output). */
    const int bpr = 4096;
    const int height = (int)(nbytes / (uint32_t)bpr);
    CFStringRef keys[3] = {
        kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement
    };
    int width_val = bpr;
    int bpe_val = 1;
    CFTypeRef vals[3] = {
        CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &width_val),
        CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &height),
        CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bpe_val),
    };
    CFDictionaryRef props = CFDictionaryCreate(
        kCFAllocatorDefault, (const void **)keys, (const void **)vals, 3,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    for (int i = 0; i < 3; ++i) CFRelease(vals[i]);

    IOSurfaceRef in_surf = IOSurfaceCreate(props);
    IOSurfaceRef out_surf = IOSurfaceCreate(props);
    CFRelease(props);
    if (!in_surf || !out_surf) {
        if (in_surf) CFRelease(in_surf);
        if (out_surf) CFRelease(out_surf);
        (void)gk_remote_handle64_close(sess, handle);
        fprintf(stderr, "cdsp-probe: IOSurfaceCreate failed\n");
        return 1;
    }

    IOSurfaceLock(in_surf, 0, NULL);
    uint8_t *in_base = (uint8_t *)IOSurfaceGetBaseAddress(in_surf);
    for (uint32_t i = 0u; i < nbytes; ++i) in_base[i] = (uint8_t)((i * 37u + 13u) & 0xffu);
    IOSurfaceUnlock(in_surf, 0, NULL);

    IOSurfaceLock(out_surf, 0, NULL);
    memset(IOSurfaceGetBaseAddress(out_surf), 0, nbytes);
    IOSurfaceUnlock(out_surf, 0, NULL);

    gk_cdsp_buf_t in_buf, out_buf;
    int rc = gk_cdsp_import_iosurface(sess, IOSurfaceGetID(in_surf), IOSurfaceGetSeed(in_surf),
                                      nbytes, 1 /* RO */, &in_buf);
    if (rc == 0) {
        rc = gk_cdsp_import_iosurface(sess, IOSurfaceGetID(out_surf), IOSurfaceGetSeed(out_surf),
                                      nbytes, 0 /* RW */, &out_buf);
    } else {
        memset(&out_buf, 0, sizeof(out_buf));
    }

    int32_t dsp_rv = 0;
    int match = 0;
    if (rc == 0) {
        gk_cdsp_rpc_arg_t args[2];
        memset(args, 0, sizeof(args));
        args[0].nLen = nbytes;
        args[0].buf_handle = in_buf.buf_handle;
        args[1].nLen = nbytes;
        args[1].buf_handle = out_buf.buf_handle;
        rc = gk_remote_handle64_invoke(sess, handle, GK_FASTRPC_SCALARS(GK_SKEL_METHOD_ECHO, 1u, 1u),
                                       args, 5000u, &dsp_rv);
        if (rc == 0) {
            IOSurfaceLock(in_surf, kIOSurfaceLockReadOnly, NULL);
            IOSurfaceLock(out_surf, kIOSurfaceLockReadOnly, NULL);
            match = (memcmp(IOSurfaceGetBaseAddress(in_surf),
                            IOSurfaceGetBaseAddress(out_surf), nbytes) == 0);
            IOSurfaceUnlock(out_surf, kIOSurfaceLockReadOnly, NULL);
            IOSurfaceUnlock(in_surf, kIOSurfaceLockReadOnly, NULL);
        }
    }

    if (out_buf.buf_handle) (void)gk_cdsp_unmap_buf(sess, &out_buf);
    if (in_buf.buf_handle) (void)gk_cdsp_unmap_buf(sess, &in_buf);
    (void)gk_remote_handle64_close(sess, handle);
    CFRelease(out_surf);
    CFRelease(in_surf);

    if (as_json) {
        printf("{\"ok\":%s,\"rc\":%d,\"dsp_rv\":%d,\"bytes\":%u,\"cb_reg\":%u,\"sid\":%u}\n",
               match ? "true" : "false", rc, dsp_rv, nbytes, pd.cb_reg, pd.sid);
    } else {
        printf("IOSURFACE %s rc=%d dsp_rv=%d bytes=%u cb_reg=%u sid=0x%04x\n",
               match ? "PASS" : "FAIL", rc, dsp_rv, nbytes, pd.cb_reg, pd.sid);
    }
    return match ? 0 : 1;
#endif
}

int main(int argc, char **argv) {
    int do_info = 0;
    int do_echo = 0;
    int do_iosurf = 0;
    int as_json = 0;
    const char *echo_text = NULL;
    const char *exec_skel = NULL;
    const char *skel_sym = NULL;
    const char *skel_uri = kDefaultSkelUri;
    const char *dsp_dir = GK_APPS_STD_DEFAULT_ROOT;
    uint32_t bytes = 65536u;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--info") == 0) {
            do_info = 1;
        } else if (strcmp(argv[i], "--echo") == 0) {
            do_echo = 1;
            if (i + 1 < argc && argv[i + 1][0] != '-') echo_text = argv[++i];
        } else if (strcmp(argv[i], "--iosurface-roundtrip") == 0) {
            do_iosurf = 1;
        } else if (strcmp(argv[i], "--exec-skel") == 0 && i + 1 < argc) {
            exec_skel = argv[++i];
        } else if (strcmp(argv[i], "--sym") == 0 && i + 1 < argc) {
            skel_sym = argv[++i];
        } else if (strcmp(argv[i], "--skel") == 0 && i + 1 < argc) {
            skel_uri = argv[++i];
        } else if (strcmp(argv[i], "--dsp-dir") == 0 && i + 1 < argc) {
            dsp_dir = argv[++i];
        } else if (strcmp(argv[i], "--bytes") == 0 && i + 1 < argc) {
            const char *arg = argv[++i];
            char *endp = NULL;
            errno = 0;
            unsigned long v = strtoul(arg, &endp, 0);
            if (!arg[0] || !endp || *endp != '\0' || errno == ERANGE ||
                v == 0ul || v > GK_CDSP_MAX_IOSURFACE_SZ) {
                fprintf(stderr, "cdsp-probe: invalid --bytes\n");
                return 2;
            }
            bytes = (uint32_t)v;
        } else if (strcmp(argv[i], "--json") == 0) {
            as_json = 1;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    if (!do_info && !do_echo && !do_iosurf && !exec_skel) {
        usage(argv[0]);
        return 2;
    }

    gk_cdsp_open_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.dsp_dir = dsp_dir;
    opts.require_root_owned = 0;

    gk_cdsp_session_t *sess = NULL;
    const int orc = gk_cdsp_open(&opts, &sess);
    if (orc != 0) {
        fprintf(stderr, "cdsp-probe: failed to open %s: %d (%s)\n",
                GAOKUN_CDSP_SERVICE_NAME, orc, strerror(-orc));
        return 1;
    }

    int ret = 0;
    if (do_info) ret |= cmd_info(sess, as_json);
    if (do_echo && ret == 0) ret |= cmd_echo(sess, skel_uri, echo_text, as_json);
    if (do_iosurf && ret == 0) ret |= cmd_iosurface_roundtrip(sess, skel_uri, bytes, as_json);
    if (exec_skel && ret == 0) ret |= cmd_exec_skel(sess, exec_skel, skel_sym, as_json);

    gk_cdsp_close(sess);
    return ret ? 1 : 0;
}
