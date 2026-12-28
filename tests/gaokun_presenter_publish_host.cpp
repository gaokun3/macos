// SPDX-License-Identifier: MIT
// clang++ -std=c++17 tests/gaokun_presenter_publish_host.cpp -o /tmp/gk-pres-pub
#include <cassert>
#include <cstddef>
#include <cstdint>
#include "../gpu/native/GaokunPresentProof.h"

namespace {
struct Memory {
    bool isImported = false;
    bool isWc = false;
    size_t sizeBytes = 4096;
    unsigned publishCalls = 0;
    bool imported() const { return isImported; }
    bool writeCombined() const { return isWc; }
    size_t bytes() const { return sizeBytes; }
    unsigned publishForDevice() {
        ++publishCalls;
        return 0;
    }
};

struct Mapping {
    Memory *memory = nullptr;
    uint64_t handle = 0;
    uint64_t iova = 0;
    bool coherent = false;
    bool panelSoftware = false;
    bool kernelManaged = false;
};

struct MockVm {
    bool attached_ = true;
    bool poisoned_ = false;
    Mapping mappings_[8]{};
    size_t high_ = 0;
    uint64_t nextHandle_ = 1;

    Mapping *find(uint64_t h) {
        for (size_t i = 0; i < high_; ++i) {
            if (mappings_[i].memory && mappings_[i].handle == h) return &mappings_[i];
        }
        return nullptr;
    }

    uint64_t map(Memory *mem, uint64_t iova) {
        size_t slot = high_;
        for (size_t i = 0; i < high_; ++i) {
            if (!mappings_[i].memory) { slot = i; break; }
        }
        assert(slot < 8);
        const uint64_t h = nextHandle_++;
        // Mirrors NativeAdrenoVm::map() aggregate reset on slot reuse.
        mappings_[slot] = {mem, h, iova, false, false, false};
        if (slot >= high_) high_ = slot + 1;
        return h;
    }

    void unmap(uint64_t h) {
        Mapping *m = find(h);
        assert(m != nullptr);
        *m = {};
        while (high_ && !mappings_[high_ - 1].memory) --high_;
    }

    // Exact logic from gpu/native/GaokunLiveVm.inc::markKernelManaged.
    bool markKernelManaged(uint64_t h) {
        if (!attached_ || poisoned_ || !h) return false;
        auto *m = find(h);
        if (!m || m->handle != h || !m->memory || m->memory->imported() ||
            m->iova < gkproof::isolatedEnd) return false;
        m->kernelManaged = true;
        return true;
    }

    void publishMapped() {
        for (size_t i = 0; i < high_; ++i) {
            const Mapping &m = mappings_[i];
            if (!m.memory) continue;
            if (m.kernelManaged) continue;
            m.memory->publishForDevice();
        }
    }
};
} // namespace

int main() {
    MockVm vm;
    Memory ro{false, false, 272 * 1024};
    Memory rw{false, false, 16 * 1024 * 1024};
    Memory back{false, false, 16 * 1024 * 1024};
    Memory userOwned{false, false, 64 * 1024};
    Memory userImport{true, false, 1024 * 1024};
    Memory highImport{true, false, 1024 * 1024};

    const uint64_t hRo = vm.map(&ro, gkproof::isolatedEnd + 0x4000);
    const uint64_t hRw = vm.map(&rw, gkproof::isolatedEnd + 0x50000);
    const uint64_t hBack = vm.map(&back, gkproof::isolatedEnd + 0x1060000);
    const uint64_t hUser = vm.map(&userOwned, gkproof::frameBase);
    const uint64_t hImp = vm.map(&userImport, gkproof::frameBase + 0x100000);
    const uint64_t hHighImp = vm.map(&highImport, gkproof::isolatedEnd + 0x3000000);

    // Reject zero, unknown, user-aperture, imported, detached, or poisoned targets.
    assert(!vm.markKernelManaged(0));
    assert(!vm.markKernelManaged(999));
    assert(!vm.markKernelManaged(hUser));
    assert(!vm.markKernelManaged(hImp));
    assert(!vm.markKernelManaged(hHighImp));
    vm.attached_ = false;
    assert(!vm.markKernelManaged(hRo));
    vm.attached_ = true;
    vm.poisoned_ = true;
    assert(!vm.markKernelManaged(hRo));
    vm.poisoned_ = false;

    // Accept kernel-private presenter buffers above isolatedEnd.
    assert(vm.markKernelManaged(hRo));
    assert(vm.markKernelManaged(hRw));
    assert(vm.markKernelManaged(hBack));

    vm.publishMapped();
    assert(ro.publishCalls == 0);
    assert(rw.publishCalls == 0);
    assert(back.publishCalls == 0);
    assert(userOwned.publishCalls == 1);
    assert(userImport.publishCalls == 1);
    assert(highImport.publishCalls == 1);

    // Slot reuse must reset kernelManaged=false.
    vm.unmap(hRo);
    Memory reused{false, false, 4096};
    const uint64_t hReused = vm.map(&reused, gkproof::isolatedEnd + 0x4000);
    assert(hReused != hRo);
    vm.publishMapped();
    assert(reused.publishCalls == 1);
    assert(rw.publishCalls == 0 && back.publishCalls == 0);
    return 0;
}
