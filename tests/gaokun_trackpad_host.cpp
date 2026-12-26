// SPDX-License-Identifier: BSD-2-Clause-Patent
// clang++ -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined \
//     tests/gaokun_trackpad_host.cpp -o /tmp/gaokun_trackpad_host
#include "../board/gaokun3/native/GaokunTrackpad.h"
#include <array>
#include <cassert>
#include <cstring>
#include <vector>

namespace {
using namespace gkpad;
using Snapshot = std::array<uint8_t, 29>;

void touch(Snapshot &raw, unsigned index, unsigned id, unsigned x, unsigned y, unsigned flags = 3) {
    auto *contact = raw.data() + 5 * index;
    contact[0] = uint8_t((id << 2) | flags);
    write16(contact + 1, x);
    write16(contact + 3, y);
}

unsigned phase(const Input &input, unsigned index = 0) {
    return input.bytes[15 + 9 * index] >> 5;
}

unsigned timestamp(const Input &input) {
    return (input.bytes[9] >> 3) | (input.bytes[10] << 5) | (input.bytes[11] << 13);
}

void featureReports() {
    Features features;
    uint8_t data[Features::capacity]{};
    const uint8_t select[] = {1, 0xdb};
    assert(features.write(1, select, sizeof select));
    assert(features.read(1, data) == 5 && data[1] == 0xdb && data[2] == 0);
    const unsigned length = read16(data + 3) + 1;
    assert(length == 74 && features.read(0xdb, data) == length);
    unsigned offset = 2;
    for (unsigned i = 0; i < 6; ++i) {
        assert(offset + 2 < length);
        const unsigned size = read16(data + offset);
        offset += 2;
        assert(size && offset + size <= length);
        uint8_t page[Features::capacity]{};
        assert(features.read(data[offset], page) == size);
        assert(!std::memcmp(page, data + offset, size));
        offset += size;
    }
    assert(offset == length);
    assert(features.read(0xd9, data) == 17);
    assert(read16(data + 1) == 11250 && read16(data + 5) == 5510);
    assert(int16_t(read16(data + 9)) == -1480 && read16(data + 13) == 1480);
    assert(read16(data + 11) == 4200 && read16(data + 15) == 5800);
    const uint8_t disable[] = {2, 0}, enable[] = {2, 1};
    assert(!features.write(1, disable, 2) && !features.write(2, disable, 1));
    assert(features.write(2, disable, 2) && features.read(2, data) == 2 && !data[1]);
    assert(features.write(2, enable, 2) && features.read(0, data) == 2 && data[1]);
}

void reorderedContacts() {
    for (unsigned count = 1; count <= slots; ++count) {
        Snapshot first{}, second{}, empty{};
        for (unsigned i = 0; i < count; ++i) {
            touch(first, i, 15 - i, 700 + 20 * i, 200);
            touch(second, count - 1 - i, 15 - i, 740 + 20 * i, 250);
        }
        Stream stream;
        std::vector<Input> events;
        auto send = [&](const Input &input) {
            events.push_back(input);
            return true;
        };
        stream.update(first.data(), 100, send);
        stream.update(second.data(), 100, send);
        stream.update(empty.data(), 120, send);
        stream.update(empty.data(), 121, send);
        assert(events.size() == 3 && !stream.delivered.count());
        assert(timestamp(events[0]) == 100 && timestamp(events[1]) == 101);
        for (const auto &event : events) {
            assert(event.length == 12 + 9 * count && event.bytes[8] == 0x31);
            assert(event.bytes[0] == 2 && !event.bytes[1] && !(event.bytes[9] & 7));
        }
        for (unsigned i = 0; i < count; ++i) {
            assert(phase(events[0], i) == 3 && phase(events[1], i) == 4 && phase(events[2], i) == 7);
            const auto *point = events[1].bytes + 12 + 9 * i;
            assert((point[8] & 15) == i + 1);
            assert((read16(point) & 0x1fff) == 20 * i);
            assert((read16(point + 1) >> 5) == 150);
            assert(!std::memcmp(point, events[2].bytes + 12 + 9 * i, 3));
        }
    }
}

void replaceAndResync() {
    Stream stream;
    std::vector<Input> events;
    auto send = [&](const Input &input) {
        events.push_back(input);
        return true;
    };
    Snapshot raw{}, replacement{}, empty{};
    touch(raw, 0, 1, 0, 800);
    touch(raw, 1, 1, 320, 20);      // duplicate ID
    touch(raw, 2, 2, 300, 456, 2); // palm
    touch(raw, 3, 3, 1481, 800);
    touch(raw, 4, 4, 1480, 801);
    stream.update(raw.data(), 1, send);
    assert(stream.delivered.count() == 1);
    touch(replacement, 1, 12, 1480, 0);
    replacement[28] = 1;
    stream.update(replacement.data(), 2, send);
    assert(events.size() == 3 && phase(events[1]) == 7 && phase(events[2]) == 3);
    assert(!events[1].bytes[1] && events[2].bytes[1] && (events[2].bytes[9] & 1));
    stream.update(empty.data(), 4, [](const Input &) { return false; });
    assert(stream.resync && stream.delivered.click);
    stream.update(raw.data(), 5, send);
    assert(!stream.resync && events.size() == 5);
    assert(phase(events[3]) == 7 && !events[3].bytes[1] && phase(events[4]) == 3);
}
}

int main() {
    featureReports();
    reorderedContacts();
    replaceAndResync();
}
