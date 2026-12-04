// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>

namespace SDIdentification {
constexpr uint64_t MaxBlocksPerTransfer = 512;
constexpr uint64_t MaxADMABlocks = 2048;
constexpr uint64_t MaxPIOBlocks = 128;
constexpr bool validReadRange(uint64_t block, uint64_t count, uint64_t total, uint64_t bufferSize) {
    return count > 0 && count <= MaxADMABlocks && block < total && count <= total - block &&
        total <= 0x100000000ULL && bufferSize >= count * 512;
}
// 136-bit responses are represented in MSB-first order, with CRC bits zero.
struct Response { uint32_t word[4] = {}; };
constexpr bool sameCard(const Response &a, const Response &b) {
    return a.word[0] == b.word[0] && a.word[1] == b.word[1] &&
           a.word[2] == b.word[2] && a.word[3] == b.word[3];
}
constexpr bool validSDMAWindow(uint64_t address, uint64_t length) {
    return address && !(address & 3) && length && length <= MaxBlocksPerTransfer * 512 &&
        address <= 0xffffffffULL && length <= 0xffffffffULL - address &&
        (address & 0x7ffff) + length < 0x80000;
}
// Limit a contiguous mapped segment to one SDMA boundary, preserving the
// controller's end-of-transfer interrupt behavior at the boundary itself.
constexpr uint64_t sdmaWindowBlocks(uint64_t address, uint64_t length) {
    if (!address || (address & 3) || address > 0xffffffffULL) return 0;
    uint64_t usable = 0x7ffff - (address & 0x7ffff);
    if (usable > 0xffffffffULL - address) usable = 0xffffffffULL - address;
    if (usable > length) usable = length;
    if (usable > MaxBlocksPerTransfer * 512) usable = MaxBlocksPerTransfer * 512;
    return usable / 512;
}
constexpr bool highSpeedSupported(const uint8_t *status) { return (status[13] & 2) && !(status[29] & 2); }
constexpr bool highSpeedSelected(const uint8_t *status) { return (status[16] & 0xf) == 1; }
// A zeroed vendor clock bank is ambiguous even when ordinary SDHCI works.
// Do not negotiate a voltage/timing that depends on inaccessible registers.
constexpr bool vendorClockReadable(uint32_t gate, uint32_t pll, uint32_t ssc) {
    return gate != 0xffffffffU && (gate & 1) && pll != 0xffffffffU && ssc != 0xffffffffU && (pll || ssc);
}
constexpr bool speedFunctionSupported(const uint8_t *status, uint8_t function) {
    return function < 8 && (status[13] & (1U << function)) && !(status[29] & (1U << function));
}
enum class TimingAttempt : uint8_t { Conventional, SDR50, BestUHS, Done };
enum class AttemptResult : uint8_t { Finished, PreflightFailed, RetrySDR50, RetryConventional };
constexpr TimingAttempt nextTimingAttempt(TimingAttempt current, AttemptResult result) {
    if (result == AttemptResult::RetrySDR50 && current == TimingAttempt::BestUHS)
        return TimingAttempt::SDR50;
    if ((result == AttemptResult::RetryConventional &&
         (current == TimingAttempt::BestUHS || current == TimingAttempt::SDR50)) ||
        (result == AttemptResult::PreflightFailed && current == TimingAttempt::SDR50))
        return TimingAttempt::Conventional;
    return TimingAttempt::Done;
}
constexpr uint8_t selectUHSSpeed(uint32_t caps2, const uint8_t *status, unsigned ceiling) {
    // GL9750 has a documented broken DDR50 quirk. Never choose it merely from advertised bits.
    return ceiling >= 2 && (caps2 & 2) && speedFunctionSupported(status, 3) ? 3 :
           ceiling >= 1 && (caps2 & 1) && speedFunctionSupported(status, 2) ? 2 : 0;
}
constexpr bool validADMAWindow(uint64_t address, uint64_t length) {
    return address && !(address & 3) && length && length <= MaxADMABlocks * 512 &&
        address <= 0xffffffffULL && length - 1 <= 0xffffffffULL - address;
}
constexpr uint32_t ADMAMaxSegment = 65536;
constexpr uint32_t ADMAMaxDescriptors = MaxADMABlocks * 512 / ADMAMaxSegment;
struct ADMA32Descriptor { uint16_t attributes, length; uint32_t address; };
static_assert(sizeof(ADMA32Descriptor) == 8, "ADMA2 32-bit descriptor layout");
constexpr unsigned admaDescriptorCount(uint64_t bytes) {
    return bytes && bytes <= MaxADMABlocks * 512 ? unsigned((bytes + ADMAMaxSegment - 1) / ADMAMaxSegment) : 0;
}
constexpr bool makeADMA32(uint64_t address, uint64_t bytes, ADMA32Descriptor *table, unsigned slots) {
    const unsigned count = admaDescriptorCount(bytes);
    if (!table || !count || count > slots || !validADMAWindow(address, bytes)) return false;
    for (unsigned i = 0; i < slots; ++i) table[i] = {};
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t length = bytes > ADMAMaxSegment ? ADMAMaxSegment : uint32_t(bytes);
        table[i] = {uint16_t(0x21 | (i + 1 == count ? 2 : 0)), uint16_t(length == ADMAMaxSegment ? 0 : length), uint32_t(address)};
        address += length; bytes -= length;
    }
    return true;
}
constexpr uint32_t field(const Response &r, unsigned high, unsigned low) {
    if (high > 127 || low > high || high - low >= 32) return 0;
    uint32_t out = 0;
    for (unsigned bit = high + 1; bit > low; --bit) {
        const unsigned index = bit - 1;
        out = (out << 1) | ((r.word[3 - index / 32] >> (index % 32)) & 1U);
    }
    return out;
}
constexpr uint64_t capacity(const Response &csd) {
    const uint32_t structure = field(csd, 127, 126);
    if (structure == 1) return (uint64_t(field(csd, 69, 48)) + 1) * 512 * 1024;
    if (structure == 0) {
        const uint32_t readLength = field(csd, 83, 80);
        if (readLength < 9 || readLength > 11) return 0;
        return (uint64_t(field(csd, 73, 62)) + 1) << (field(csd, 49, 47) + 2 + readLength);
    }
    return 0; // Unsupported CSD structure (including SDUC).
}
constexpr uint16_t clockDivider(uint32_t baseHz, uint32_t targetHz) {
    if (!baseHz || !targetHz) return 0xffff;
    if (baseHz <= targetHz) return 0;
    const uint64_t div = (uint64_t(baseHz) + 2ULL * targetHz - 1) / (2ULL * targetHz);
    if (div > 1023) return 0xffff;
    return uint16_t(((div & 0xff) << 8) | ((div & 0x300) >> 2));
}
constexpr uint32_t clockFrequency(uint32_t baseHz, uint16_t encoded) {
    if (encoded == 0xffff) return 0;
    const uint32_t div = ((encoded >> 8) & 0xff) | ((encoded & 0xc0) << 2);
    return div ? baseHz / (2U * div) : baseHz;
}
} // namespace SDIdentification
