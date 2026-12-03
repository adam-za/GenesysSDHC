// SPDX-License-Identifier: BSD-3-Clause
// Read-only GL9750 PCI and standard SDHCI register definitions.
#pragma once

#include <stdint.h>

namespace GenesysDiagnostics {

constexpr uint16_t Vendor = 0x17A0;
constexpr uint16_t Device = 0x9750;
constexpr uint16_t GL9755 = 0x9755;
constexpr uint16_t GL9767 = 0x9767;
constexpr uint16_t MemorySpaceEnable = 0x0002;
constexpr uint8_t PowerControlStatusOffset = 4;
constexpr uint32_t PresentStateOffset = 0x24;
constexpr uint32_t CapabilitiesOffset = 0x40;
constexpr uint32_t Capabilities2Offset = 0x44;
constexpr uint32_t HostVersionOffset = 0xFE;
constexpr uint32_t RequiredBarLength = 0x100;
constexpr uint32_t CardInserted = 1U << 16;
constexpr uint32_t CardStateStable = 1U << 17;

constexpr bool matches(uint16_t vendor, uint16_t device) {
    return vendor == Vendor && (device == Device || device == GL9755 || device == GL9767);
}
constexpr bool validatedController(uint16_t device) { return device == Device; }
constexpr bool controllerFeaturesAllowed(uint16_t device, bool experimentalOptIn) {
    return matches(Vendor, device) && (validatedController(device) || experimentalOptIn);
}
constexpr bool writesAllowed(uint16_t device, bool experimentalOptIn, bool requestedWrite, bool forceReadOnly) {
    return controllerFeaturesAllowed(device, experimentalOptIn) && requestedWrite && !forceReadOnly;
}
constexpr const char *modelName(uint16_t device) {
    return device == Device ? "Genesys Logic GL9750 SD Card Reader" :
           device == GL9755 ? "Genesys Logic GL9755 SD Card Reader" :
           device == GL9767 ? "Genesys Logic GL9767 SD Card Reader" : "Unknown Genesys controller";
}
enum class CardPresence : uint8_t { Unknown, Absent, Present };
constexpr CardPresence decodePresence(uint32_t state) {
    return state == 0xffffffff || !(state & CardStateStable) ? CardPresence::Unknown :
           (state & CardInserted) ? CardPresence::Present : CardPresence::Absent;
}

constexpr bool pciMemoryEnabled(uint16_t command) {
    return command != 0xFFFF && (command & MemorySpaceEnable) != 0;
}

constexpr bool validPowerCapabilityOffset(uint8_t offset) {
    return offset >= 0x40 && offset <= 0xF8 && (offset & 3U) == 0;
}

constexpr bool pciPowerD0(uint16_t pmcsr) {
    return pmcsr != 0xFFFF && (pmcsr & 0x3U) == 0;
}

constexpr bool usableMemoryBar(uint32_t bar) {
    const uint32_t memoryType = (bar >> 1) & 0x3U;
    return bar != 0 && bar != 0xFFFFFFFF && (bar & 1U) == 0 &&
           (memoryType == 0 || memoryType == 2);
}

constexpr bool validSnapshot(uint16_t version, uint32_t state, uint32_t capabilities, uint32_t capabilities2) {
    return version != 0xFFFF && state != 0xFFFFFFFF && capabilities != 0xFFFFFFFF &&
           capabilities2 != 0xFFFFFFFF;
}

constexpr bool cardInserted(uint32_t state) { return (state & CardInserted) != 0; }
constexpr bool cardStable(uint32_t state) { return (state & CardStateStable) != 0; }
constexpr uint8_t specificationVersion(uint16_t hostVersion) {
    return static_cast<uint8_t>(hostVersion & 0xFF);
}

} // namespace GenesysDiagnostics
