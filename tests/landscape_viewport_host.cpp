// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan tests for GaokunLandscape.h (1:1 viewport fast path & scaled path).
#include "../board/gaokun3/display/GaokunLandscape.h"
#include <cassert>
#include <cstdio>
#include <vector>

namespace {

void checkViewport(uint32_t W, uint32_t H,
                   uint32_t srcW_buf, uint32_t srcH_buf,
                   uint32_t srcX, uint32_t srcY, uint32_t srcW, uint32_t srcH,
                   uint32_t dstX, uint32_t dstY, uint32_t dstW, uint32_t dstH) {
    std::vector<uint32_t> src(size_t(srcW_buf) * srcH_buf);
    for (uint32_t y = 0; y < srcH_buf; ++y) {
        for (uint32_t x = 0; x < srcW_buf; ++x) {
            src[size_t(y) * srcW_buf + x] = 0xff000000u | ((x & 0xffu) << 16) | ((y & 0xffu) << 8) | ((x ^ y) & 0xffu);
        }
    }
    std::vector<uint32_t> dst(size_t(W) * H, 0xdeadbeefu);
    auto id = [](uint32_t p) { return p; };
    const bool ok = gaokunLandscapeScaled<uint32_t>(
        dst.data(), dst.size() * 4, uint64_t(H) * 4,
        src.data(), src.size() * 4, uint64_t(srcW_buf) * 4,
        srcX, srcY, srcW, srcH, dstX, dstY, dstW, dstH, W, H, id);
    assert(ok);

    // Reference check: landscape (x, y) -> portrait (H - 1 - y, x)
    const uint64_t xStep = (uint64_t(srcW) << 32) / dstW;
    for (uint32_t y = 0; y < H; ++y) {
        uint64_t xPos = 0;
        for (uint32_t x = 0; x < W; ++x) {
            uint32_t expect = 0xff000000u;
            if (x >= dstX && x < dstX + dstW) {
                uint32_t sx = (srcW == dstW) ? (x - dstX) : uint32_t(xPos >> 32);
                if (sx >= srcW) sx = srcW - 1;
                xPos += xStep;
                if (y >= dstY && y < dstY + dstH) {
                    uint32_t sy = (srcH == dstH) ? (y - dstY) : uint32_t((uint64_t(y - dstY) * srcH) / dstH);
                    if (sy >= srcH) sy = srcH - 1;
                    expect = src[size_t(srcY + sy) * srcW_buf + (srcX + sx)];
                }
            }
            const uint32_t got = dst[size_t(x) * H + (H - 1 - y)];
            assert(got == expect);
        }
    }
}

} // namespace

int main() {
    // 1. Exact Boot #9626/#9719 centered/underscanned 1:1 viewport pattern (scaled down size for fast ASan):
    //    unaligned dstY=13, dstH=58 (spans partial top band, 2 full interior 16-row bands, partial bottom band).
    checkViewport(128, 96, 128, 96, 0, 0, 102, 58, 11, 13, 102, 58);

    // 2. Non-zero srcX/srcY 1:1 sub-rect viewport.
    checkViewport(64, 64, 96, 96, 7, 5, 40, 40, 12, 12, 40, 40);

    // 3. Scaled HiDPI full-screen & letterboxed viewport.
    checkViewport(64, 48, 96, 72, 0, 0, 96, 72, 0, 0, 64, 48);
    checkViewport(64, 48, 80, 60, 4, 2, 72, 54, 4, 6, 56, 36);

    // 4. Narrow path (height not multiple of 16).
    checkViewport(32, 30, 32, 30, 0, 0, 24, 20, 4, 5, 24, 20);

    // 5. Invalid bounds rejection.
    {
        std::vector<uint32_t> src(64 * 48, 0), dst(64 * 48, 0);
        auto id = [](uint32_t p) { return p; };
        assert(!gaokunLandscapeScaled<uint32_t>(
            dst.data(), dst.size() * 4, 48 * 4,
            src.data(), src.size() * 4, 64 * 4,
            0, 0, 0, 48, 0, 0, 64, 48, 64, 48, id));
        assert(!gaokunLandscapeScaled<uint32_t>(
            dst.data(), dst.size() * 4, 48 * 4,
            src.data(), src.size() * 4, 64 * 4,
            0, 0, 64, 48, 4, 0, 64, 48, 64, 48, id));
    }

    puts("PASS host landscape viewport: 1:1 fast path, scaled HiDPI, narrow fallback & bounds");
    return 0;
}
