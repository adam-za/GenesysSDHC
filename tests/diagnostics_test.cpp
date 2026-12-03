#include "../GenesysSDHC/Diagnostics.hpp"
#include "../GenesysSDHC/SDIdentification.hpp"

static_assert(SDIdentification::clockFrequency(50000000, SDIdentification::clockDivider(50000000, 25000000)) == 25000000, "25 MHz clock");
static_assert(SDIdentification::clockFrequency(50000000, 0x3f00) == 396825, "identification clock");

static_assert(SDIdentification::validReadRange(0, 32, 1024, 16384), "bounded read");
static_assert(!SDIdentification::validReadRange(1023, 2, 1024, 1024), "end overrun");
static_assert(SDIdentification::validReadRange(0, 128, 1024, 65536), "larger transfer");
static_assert(SDIdentification::validReadRange(0, 512, 1024, 262144), "256 KiB transfer");
static_assert(!SDIdentification::validReadRange(0, 513, 1024, 262656), "request cap");
static_assert(!SDIdentification::validReadRange(0, 2, 1024, 512), "short buffer");
static_assert(!SDIdentification::validReadRange(UINT64_MAX, 1, 1024, 512), "overflow guard");
static_assert(SDIdentification::sameCard({{1,2,3,4}}, {{1,2,3,4}}), "same CID");
static_assert(!SDIdentification::sameCard({{1,2,3,4}}, {{1,2,3,5}}), "changed CID");
static_assert(SDIdentification::validSDMAWindow(0x100000, 65536), "valid DMA window");
static_assert(!SDIdentification::validSDMAWindow(0x17f000, 65536), "boundary crossing");
static_assert(!SDIdentification::validSDMAWindow(0x100000000ULL, 512), "32-bit address limit");
static_assert(!SDIdentification::validSDMAWindow(0x100001, 512), "address alignment");
static_assert(SDIdentification::validSDMAWindow(0x100000, 262144), "256 KiB DMA");
static_assert(!SDIdentification::validSDMAWindow(0x100000, 262145), "transfer size limit");
static_assert(SDIdentification::sdmaWindowBlocks(0x100000, 262144) == 512, "full mapped window");
static_assert(SDIdentification::sdmaWindowBlocks(0x17f000, 65536) == 7, "partial boundary window");
static_assert(SDIdentification::sdmaWindowBlocks(0x100001, 262144) == 0, "unaligned DMA window");
static_assert(SDIdentification::sdmaWindowBlocks(0x100000, 65536) == 128, "smaller allocation fallback");
constexpr uint8_t switchStatus[64] = {0,0,0,0,0,0,0,0,0,0,0,0,0,2,0,0,1};
static_assert(SDIdentification::highSpeedSupported(switchStatus) && SDIdentification::highSpeedSelected(switchStatus), "SD high speed supported and selected");

static_assert(SDIdentification::clockDivider(50000000, 400000) == 0x3f00, "50 MHz identification divisor");
static_assert(SDIdentification::clockFrequency(50000000, SDIdentification::clockDivider(50000000, 50000000)) == 50000000, "50 MHz high speed clock");
static_assert(SDIdentification::clockDivider(0, 400000) == 0xffff, "Unknown base clock");
static_assert(SDIdentification::capacity({{0x40000000, 0, 0xffff0000, 0}}) == 34359738368ULL, "32 GiB SDHC CSD");
static_assert(SDIdentification::capacity({{0x80000000, 0, 0, 0}}) == 0, "Unsupported CSD");

using namespace GenesysDiagnostics;

static_assert(matches(0x17A0, 0x9750), "GL9750 must match");
static_assert(matches(0x17A0, 0x9755) && !validatedController(0x9755), "GL9755 experimental");
static_assert(matches(0x17A0, 0x9767) && !validatedController(0x9767), "GL9767 experimental");
static_assert(!writesAllowed(0x9755, false, true, false), "unvalidated requires explicit opt-in");
static_assert(writesAllowed(0x9755, true, true, false), "explicit experimental write request");
static_assert(writesAllowed(0x9767, true, true, false), "explicit experimental write request");
static_assert(!writesAllowed(0x9767, true, true, true), "read-only overrides write");
static_assert(!writesAllowed(0x9763, true, true, false), "unsupported controller cannot write");
static_assert(!matches(0x17A0, 0x9763), "eMMC controller excluded");
static_assert(decodePresence(0xffffffff) == CardPresence::Unknown, "unavailable is not removal");
static_assert(decodePresence(0x10000) == CardPresence::Unknown, "unstable is not removal");
static_assert(decodePresence(0x20000) == CardPresence::Absent, "stable absence");
static_assert(!matches(0x10EC, 0x9750), "Realtek is not supported");
static_assert(pciMemoryEnabled(0x0002), "Memory decode enabled");
static_assert(!pciMemoryEnabled(0x0004), "DMA alone is not memory decode");
static_assert(!pciMemoryEnabled(0xFFFF), "Inaccessible PCI config");
static_assert(validPowerCapabilityOffset(0xA0), "Ordinary PM capability");
static_assert(!validPowerCapabilityOffset(0x00), "Invalid PM capability");
static_assert(!validPowerCapabilityOffset(0xFC), "PMCSR would cross config boundary");
static_assert(!validPowerCapabilityOffset(0xA1), "Malformed capability alignment");
static_assert(pciPowerD0(0x0100), "D0 with unrelated PMCSR bits");
static_assert(!pciPowerD0(0x0003), "D3 must not be mapped");
static_assert(!pciPowerD0(0xFFFF), "Inaccessible power state");
static_assert(usableMemoryBar(0xBC200000), "32-bit MMIO BAR");
static_assert(usableMemoryBar(0xBC200004), "64-bit MMIO BAR");
static_assert(!usableMemoryBar(0x00000000), "Unassigned BAR");
static_assert(!usableMemoryBar(0xFFFFFFFF), "Inaccessible BAR");
static_assert(!usableMemoryBar(0xBC200001), "I/O space BAR");
static_assert(!usableMemoryBar(0xBC200006), "Reserved memory BAR type");
static_assert(validSnapshot(0x0302, 0x00030000, 0x01234567, 0), "Readable registers");
static_assert(!validSnapshot(0xFFFF, 0x00000000, 0x00000000, 0), "Invalid version");
static_assert(!validSnapshot(0x0302, 0xFFFFFFFF, 0, 0), "Invalid present state");
static_assert(!validSnapshot(0x0302, 0, 0xFFFFFFFF, 0), "Invalid capabilities");
static_assert(!validSnapshot(0x0302, 0, 0, 0xFFFFFFFF), "Invalid capabilities2");
static_assert(cardInserted(0x00010000) && !cardStable(0x00010000), "Unstable insertion");
static_assert(!cardInserted(0x00020000) && cardStable(0x00020000), "Stable empty slot");
static_assert(cardInserted(0x00030000) && cardStable(0x00030000), "Stable occupied slot");
static_assert(specificationVersion(0xAB02) == 2, "SDHCI version is the low byte");

int main() { return 0; }
