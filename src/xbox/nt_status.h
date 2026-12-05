#pragma once
#include <algorithm>
#include <iterator>
#include <cstdint>
#include <optional>

namespace xbox_native {
// RtlNtStatusToDosError for the statuses the native kernel services produce
// and the common file and memory statuses a title may pass through it. Each
// pair was read from RtlNtStatusToDosError on Windows 11 (build 26200). A
// status outside the table has no verified mapping on a host without ntdll.
inline std::optional<std::uint32_t> nt_status_to_dos_error(std::uint32_t status) {
    struct Entry { std::uint32_t status, error; };
    static constexpr Entry table[]{
        {0x00000000, 0}, {0x00000001, 731}, {0x00000102, 1460}, {0x00000103, 997}, {0x40000000, 698},
        {0x80000005, 234}, {0x80000006, 18}, {0x8000000F, 21},
        {0xC0000001, 31}, {0xC0000002, 1}, {0xC0000004, 24}, {0xC0000005, 998}, {0xC0000008, 6},
        {0xC000000D, 87}, {0xC000000F, 2}, {0xC0000010, 1}, {0xC0000011, 38}, {0xC0000012, 34},
        {0xC0000013, 21}, {0xC0000014, 1785}, {0xC0000017, 8}, {0xC0000018, 487}, {0xC000001E, 5},
        {0xC0000022, 5}, {0xC0000023, 122}, {0xC0000024, 6}, {0xC0000033, 123}, {0xC0000034, 2},
        {0xC0000035, 183}, {0xC0000037, 6}, {0xC0000039, 161}, {0xC000003A, 3}, {0xC000003B, 161},
        {0xC0000040, 8}, {0xC0000043, 32}, {0xC0000045, 87}, {0xC0000047, 298}, {0xC000004A, 156},
        {0xC0000056, 5}, {0xC000007F, 112}, {0xC0000098, 1006}, {0xC000009A, 1450}, {0xC00000A2, 19},
        {0xC00000AF, 1}, {0xC00000BA, 5}, {0xC00000BB, 50}, {0xC00000E5, 1359}, {0xC00000F0, 87},
        {0xC0000101, 145}, {0xC0000103, 267}, {0xC0000106, 206}, {0xC0000120, 995}, {0xC000014F, 1005},
        {0xC0000185, 1117}, {0xC0000225, 1168},
    };
    const auto found = std::ranges::lower_bound(table, status, {}, &Entry::status);
    if (found == std::end(table) || found->status != status) return {};
    return found->error;
}
}
