// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include "gaokun_templates.h"

// Local diagnostic store. Callers own an exclusive lock for the whole operation.
class GkStore {
    int dir = -1;
    uint32_t uid = 0;
    uint8_t keys[64]{};

public:
    GkStore() = default;
    GkStore(const GkStore &) = delete;
    GkStore &operator=(const GkStore &) = delete;
    ~GkStore();
    bool start(uint32_t user, bool create);
    bool load(GkTemplate slots[GK_SLOTS]);
    bool add(unsigned slot, const GkTemplate &t);
    bool remove(unsigned slot);
};
