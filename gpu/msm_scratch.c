// SPDX-License-Identifier: MIT
// Normal DRM render client. Keep the kernel in charge of power, VM, and fences.
#define _GNU_SOURCE
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "msm_drm.h"
#include "GaokunScratch.h"
#if GK_RELAY_TEST
#include "pm4_relay.h"
#endif

static int fd;

static void checked(unsigned long op, void *data, const char *why) {
    if (ioctl(fd, op, data) < 0) {
        perror(why);
        exit(1);
    }
}

static void require(int condition, const char *why) {
    if (!condition) {
        fprintf(stderr, "FAIL %s\n", why);
        exit(1);
    }
}

static uint64_t param(unsigned name) {
    struct drm_msm_param p = {.pipe = MSM_PIPE_3D0, .param = name};
    checked(DRM_IOCTL_MSM_GET_PARAM, &p, "GET_PARAM");
    return p.value;
}

static uint64_t info(unsigned handle, unsigned key, uint64_t value) {
    struct drm_msm_gem_info q = {.handle = handle, .info = key, .value = value};
    checked(DRM_IOCTL_MSM_GEM_INFO, &q, "GEM_INFO");
    return q.value;
}

static struct drm_msm_timespec deadline(void) {
    struct timespec t;
    require(clock_gettime(CLOCK_MONOTONIC, &t) == 0, "clock");
    return (struct drm_msm_timespec){t.tv_sec + 2, t.tv_nsec};
}

static void begin(unsigned handle, unsigned op) {
    struct drm_msm_gem_cpu_prep p = {.handle = handle, .op = op, .timeout = deadline()};
    checked(DRM_IOCTL_MSM_GEM_CPU_PREP, &p, "CPU_PREP");
}

static void end(unsigned handle) {
    struct drm_msm_gem_cpu_fini f = {.handle = handle};
    checked(DRM_IOCTL_MSM_GEM_CPU_FINI, &f, "CPU_FINI");
}

static void *allocate(struct drm_msm_gem_submit_bo *bo, int scratch, size_t size) {
    struct drm_msm_gem_new g = {.size = size, .flags = MSM_BO_WC |
                                 (scratch ? 0 : MSM_BO_GPU_READONLY)};
    checked(DRM_IOCTL_MSM_GEM_NEW, &g, "GEM_NEW");
    // Only request this GPU virtual address in this file's private VM.
    if (scratch) info(g.handle, MSM_INFO_SET_IOVA, GK_SCRATCH_VA);
    bo->handle = g.handle;
    bo->flags = MSM_SUBMIT_BO_READ | (scratch ? MSM_SUBMIT_BO_WRITE : 0);
    bo->presumed = info(g.handle, MSM_INFO_GET_IOVA, 0);
    require(bo->presumed && (!scratch || bo->presumed == GK_SCRATCH_VA), "unexpected IOVA");
    void *cpu = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                     info(g.handle, MSM_INFO_GET_OFFSET, 0));
    require(cpu != MAP_FAILED, "GEM mmap");
    return cpu;
}

int main(void) {
    setbuf(stdout, NULL);
#if GK_RELAY_TEST
    // Strictly one known program plus a per-boot RGB tag. Reject anything
    // else before opening DRM. No custom addresses, shaders or opcodes.
    uint32_t rgb = 0;
    GkBatch received;
    require(fread(&rgb, sizeof(rgb), 1, stdin)==1 &&
            fread(&received, sizeof(received), 1, stdin)==1 &&
            fgetc(stdin)==EOF && !ferror(stdin) && relay_matches(&received,rgb),
            "unexpected XNU diagnostic");
    uint32_t returned[GkPageWords];
    printf("verified XNU program words=%u rgb=%06x\n",GkWords,rgb);
#endif
    fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    require(fd >= 0 && getuid() != 0, "unprivileged render access required");
    char name[16] = {0};
    struct drm_version v = {.name_len = sizeof(name) - 1, .name = name};
    checked(DRM_IOCTL_VERSION, &v, "VERSION");
    require(strcmp(name, "msm") == 0, "DRM driver mismatch");
    const uint64_t chip = param(MSM_PARAM_CHIP_ID);
    const uint64_t faults = param(MSM_PARAM_FAULTS);
    const uint64_t va = param(MSM_PARAM_VA_START), bytes = param(MSM_PARAM_VA_SIZE);
    const size_t size = (size_t)getpagesize();
    printf("driver=msm chip=0x%" PRIx64 " page=%zu faults_before=%" PRIu64 "\n",
           chip, size, faults);
    require((uint32_t)chip == 0x06090000 && param(MSM_PARAM_GMEM_SIZE) == 4194304,
            "expected A690 with 4 MiB GMEM");
    require((size == 4096 || size == 16384) && GK_SCRATCH_VA >= va && bytes >= size &&
            GK_SCRATCH_VA - va <= bytes - size && GK_SCRATCH_VA % size == 0, "VA bounds");

    struct drm_msm_gem_submit_bo bos[2] = {0};
    volatile uint32_t *scratch = allocate(&bos[1], 1, size);
    GkBatch *batch = allocate(&bos[0], 0, size);
    _Static_assert(sizeof(GkBatch) <= 4096, "command buffer overflow");
    begin(bos[1].handle, MSM_PREP_WRITE);
    gk_seed(scratch);
    end(bos[1].handle);
    begin(bos[0].handle, MSM_PREP_WRITE);
#if GK_RELAY_TEST
    memcpy(batch,&received,sizeof received);
#else
    require(gk_encode(batch) == 0, "encode");
#endif
    end(bos[0].handle);
    struct drm_msm_gem_submit_cmd cmd = {
        .type = MSM_SUBMIT_CMD_BUF, .submit_idx = 0, .size = sizeof(*batch)
    };
    struct drm_msm_gem_submit s = {
        .flags = MSM_PIPE_3D0, .nr_bos = 2, .nr_cmds = 1,
        .bos = (uintptr_t)bos, .cmds = (uintptr_t)&cmd
    };
    checked(DRM_IOCTL_MSM_GEM_SUBMIT, &s, "GEM_SUBMIT");
    printf("iova=0x%" PRIx64 " words=%u fence=%u\n", (uint64_t)bos[1].presumed, GkWords, s.fence);
    struct drm_msm_wait_fence w = {.fence = s.fence, .timeout = deadline(), .queueid = s.queueid};
    checked(DRM_IOCTL_MSM_WAIT_FENCE, &w, "WAIT_FENCE");
    begin(bos[1].handle, MSM_PREP_READ);
    GkCheck c;
#if GK_RELAY_TEST
    for (unsigned i=0; i<GkPageWords; ++i) returned[i]=scratch[i];
    int bad = relay_verify(returned,rgb,&c);
#else
    int bad = gk_verify(scratch, &c);
#endif
    end(bos[1].handle);
    const uint64_t now = param(MSM_PARAM_FAULTS);
    printf("wait=ok src_errors=%u dst_errors=%u guard_errors=%u faults_after=%" PRIu64 "\n",
           c.src_errors, c.dst_errors, c.guard_errors, now);
    require(!bad && faults == now && bos[1].presumed == GK_SCRATCH_VA, "readback or MSM fault");
    munmap((void *)scratch, size);
    munmap(batch, size);
    close(fd);
    puts("PASS A690 PM4 fill + clockwise copy + DRM fence + guarded readback");
#if GK_RELAY_TEST
    require(fwrite(returned,sizeof returned,1,stdout)==1,"result transfer");
#endif
    return 0;
}
