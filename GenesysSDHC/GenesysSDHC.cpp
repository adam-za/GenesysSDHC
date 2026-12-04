// SPDX-License-Identifier: BSD-3-Clause
#include "GenesysSDHC.hpp"
#include "Diagnostics.hpp"
#include "SDIdentification.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/OSByteOrder.h>
#include <pexpert/pexpert.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorage.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/clock.h>
#include <kern/kern_types.h>
#include <mach/mach_time.h>

OSDefineMetaClassAndStructors(GenesysSDHC, IOService);

bool GenesysSDHC::start(IOService *provider) {
    auto *pci = OSDynamicCast(IOPCIDevice, provider);
    if (pci == nullptr || !GenesysDiagnostics::matches(
            pci->configRead16(kIOPCIConfigVendorID),
            pci->configRead16(kIOPCIConfigDeviceID))) {
        return false;
    }

    if (!super::start(provider)) {
        return false;
    }

    setProperty("GenesysSDHCMode", "DiagnosticsOnly");
    _deviceID = pci->configRead16(kIOPCIConfigDeviceID);
    _experimental = !GenesysDiagnostics::validatedController(_deviceID);
    char identity[16]; snprintf(identity, sizeof(identity), "17a0:%04x", static_cast<unsigned>(_deviceID));
    setProperty("GenesysSDHCPCIIdentity", identity);
    setProperty("GenesysSDHCControllerValidated", !_experimental);
    setProperty("model", controllerModel());
    setProperty("vendor", "Genesys Logic");
    // Truthful metadata for PCI enumeration; no Apple device impersonation.
    if (pci->getProperty("model") == nullptr)
        pci->setProperty("model", controllerModel());
    IOLog("GenesysSDHC: %s attached\n", controllerModel());
    captureDiagnostics(pci);
    int identify = 0;
    bool forceReadOnly = PE_parse_boot_argn("-greadonly", &identify, sizeof(identify));
    bool permitUntested = PE_parse_boot_argn("-guntested", &identify, sizeof(identify));
    const bool experimentalFeatures = PE_parse_boot_argn("-gexperimental", &identify, sizeof(identify));
    bool diagnosticsOnly = false, identificationOnly = false;
    _dmaRequested = _admaRequested = _uhsRequested = _highSpeedRequested = experimentalFeatures;
    _lifecycle = true;
#if DEBUG
    // Detailed controls are deliberately compiled out of RELEASE builds.
    auto arg = [&identify](const char *name) { return PE_parse_boot_argn(name, &identify, sizeof(identify)); };
    forceReadOnly = forceReadOnly || arg("-genesysreadonly");
    permitUntested = permitUntested || arg("-genesysexperimental");
    diagnosticsOnly = arg("-genesysdiagnostics");
    identificationOnly = arg("-genesysidentify");
    _fastRequested = !arg("-genesyslegacy");
    _wideRequested = !arg("-genesys1bit");
    _multiRequested = !arg("-genesyssingle");
    _dmaRequested = (_dmaRequested || arg("-genesysdma") || arg("-genesysadma")) && !arg("-genesysnodma");
    _lifecycle = !arg("-genesysnolifecycle");
    _highSpeedRequested = (_highSpeedRequested || arg("-genesyshighspeed")) && !arg("-genesysnohs");
    _uhsRequested = (_uhsRequested || arg("-genesysuhs")) && !arg("-genesysnouhs");
    _admaRequested = (_admaRequested || arg("-genesysadma")) && !arg("-genesysnoadma");
    if (!_fastRequested) { _highSpeedRequested = false; _uhsRequested = false; }
#endif
    _admaRequested = _admaRequested && _dmaRequested && _multiRequested;
    _uhsRequested = _uhsRequested && _wideRequested;
    const bool storageEnabled = (!_experimental || permitUntested) && !diagnosticsOnly && !identificationOnly;
    _allowWrites = GenesysDiagnostics::writesAllowed(_deviceID, permitUntested, true, forceReadOnly);
    _controller = pci;
    if (storageEnabled) {
        _readLock = IOLockAlloc();
        if (!_readLock) { super::stop(provider); return false; }
        if (_admaRequested) _scratchBlocks = SDIdentification::MaxADMABlocks;
        _transferBuffer = static_cast<uint8_t *>(IOMalloc(_scratchBlocks * 512));
        _verifyBuffer = static_cast<uint8_t *>(IOMalloc(_scratchBlocks * 512));
        if ((!_transferBuffer || !_verifyBuffer) && _admaRequested) {
            if (_transferBuffer) IOFree(_transferBuffer, _scratchBlocks * 512);
            if (_verifyBuffer) IOFree(_verifyBuffer, _scratchBlocks * 512);
            _scratchBlocks = SDIdentification::MaxBlocksPerTransfer;
            _transferBuffer = static_cast<uint8_t *>(IOMalloc(_scratchBlocks * 512));
            _verifyBuffer = static_cast<uint8_t *>(IOMalloc(_scratchBlocks * 512));
        }
        setProperty("GenesysSDHCDMAStatus", "PIOFallback");
        if (_admaRequested) setupADMA();
        if (_dmaRequested && _multiRequested) setupDMA();
    }
    if (storageEnabled) {
        setProperty("GenesysSDHCMode", _allowWrites ? "ReadWrite" : "ReadOnly");
        identifyCard(pci, true);
    } else {
        _lifecycle = false;
        if (identificationOnly && !diagnosticsOnly && (!_experimental || permitUntested)) {
            setProperty("GenesysSDHCMode", "IdentificationOnly");
            identifyCard(pci, false);
        }
    }
    if (_lifecycle) {
        _lifecycleLock = IOLockAlloc();
        _pollLoop = IOWorkLoop::workLoop();
        _timer = IOTimerEventSource::timerEventSource(this, pollAction);
        if (!_lifecycleLock || !_pollLoop || !_timer || _pollLoop->addEventSource(_timer) != kIOReturnSuccess) {
            if (_timer) _timer->release(); _timer = nullptr;
            if (_pollLoop) _pollLoop->release(); _pollLoop = nullptr;
            if (_lifecycleLock) IOLockFree(_lifecycleLock); _lifecycleLock = nullptr;
            _lifecycle = false;
            setProperty("GenesysSDHCLifecycleStatus", "TimerUnavailable");
        } else {
            static IOPMPowerState states[] = {
                {kIOPMPowerStateVersion1,0,0,0,0,0,0,0,0,0,0,0},
                {kIOPMPowerStateVersion1,kIOPMDeviceUsable,kIOPMPowerOn,kIOPMPowerOn,0,0,0,0,0,0,0,0}
            };
            PMinit(); provider->joinPMtree(this); registerPowerDriver(this, states, 2);
            changePowerStateTo(1);
            _timer->setTimeoutMS(1000);
            setProperty("GenesysSDHCLifecycleStatus", "Polling");
        }
    }

    // This publishes diagnostics on the service, not a storage or user-client nub.
    registerService();
    return true;
}

void GenesysSDHC::captureDiagnostics(IOPCIDevice *pci) {
    using namespace GenesysDiagnostics;

    setProperty("GenesysSDHCMMIOReadable", false);
    const UInt16 command = pci->configRead16(kIOPCIConfigCommand);
    const UInt32 bar0 = pci->configRead32(kIOPCIConfigBaseAddress0);
    setProperty("GenesysSDHCPCICommand", command, 16);
    setProperty("GenesysSDHCBAR0", bar0, 32);
    setProperty("GenesysSDHCRevision", pci->configRead8(kIOPCIConfigRevisionID), 8);

    // Do not enable memory decoding or wake the controller. Leave the current
    // PCI command/power state and every controller register unchanged.
    if (!pciMemoryEnabled(command)) {
        setProperty("GenesysSDHCStatus", "MemoryDecodeDisabled");
        IOLog("GenesysSDHC: memory decoding disabled; skipping MMIO\n");
        return;
    }
    if (!usableMemoryBar(bar0)) {
        setProperty("GenesysSDHCStatus", "InvalidBAR0");
        IOLog("GenesysSDHC: BAR0 is not usable MMIO\n");
        return;
    }

    UInt8 powerCapability = 0;
    if (pci->findPCICapability(kIOPCIPowerManagementCapability, &powerCapability) == 0 ||
        !validPowerCapabilityOffset(powerCapability)) {
        setProperty("GenesysSDHCStatus", "PowerStateUnknown");
        IOLog("GenesysSDHC: no valid PCI power capability; skipping MMIO\n");
        return;
    }
    const UInt16 pmcsr = pci->configRead16(powerCapability + PowerControlStatusOffset);
    setProperty("GenesysSDHCPCIPowerControlStatus", pmcsr, 16);
    if (!pciPowerD0(pmcsr)) {
        setProperty("GenesysSDHCStatus", "ControllerNotInD0");
        IOLog("GenesysSDHC: controller not in D0; skipping MMIO\n");
        return;
    }

    IOMemoryMap *map = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0,
                                                      kIOMapReadOnly | kIOMapInhibitCache);
    if (map == nullptr) {
        setProperty("GenesysSDHCStatus", "BAR0MappingFailed");
        IOLog("GenesysSDHC: BAR0 mapping failed\n");
        return;
    }

    const auto address = map->getVirtualAddress();
    setProperty("GenesysSDHCBARLength", map->getLength(), 64);
    if (address == 0 || map->getLength() < RequiredBarLength) {
        setProperty("GenesysSDHCStatus", "BAR0TooSmallOrUnavailable");
        map->release();
        IOLog("GenesysSDHC: BAR0 does not cover SDHCI registers\n");
        return;
    }

    // SDHCI standard status and capability registers only. Never read the data
    // port, acknowledge interrupts, issue commands or write a register here.
    const volatile void *registers = reinterpret_cast<const volatile void *>(address);
    const UInt16 version = OSReadLittleInt16(registers, HostVersionOffset);
    const UInt32 state = OSReadLittleInt32(registers, PresentStateOffset);
    const UInt32 caps = OSReadLittleInt32(registers, CapabilitiesOffset);
    const UInt32 caps2 = OSReadLittleInt32(registers, Capabilities2Offset);
    map->release();

    if (!validSnapshot(version, state, caps, caps2)) {
        setProperty("GenesysSDHCStatus", "InvalidRegisterSnapshot");
        IOLog("GenesysSDHC: controller returned an invalid register snapshot\n");
        return;
    }

    setProperty("GenesysSDHCMMIOReadable", true);
    setProperty("GenesysSDHCStatus", "SnapshotCaptured");
    setProperty("GenesysSDHCHostVersion", version, 16);
    setProperty("GenesysSDHCSpecificationVersion", specificationVersion(version), 8);
    setProperty("GenesysSDHCPresentState", state, 32);
    setProperty("GenesysSDHCCapabilities", caps, 32);
    setProperty("GenesysSDHCCapabilities2", caps2, 32);
    setProperty("GenesysSDHCCardInsertedAtAttach", cardInserted(state));
    setProperty("GenesysSDHCCardStableAtAttach", cardStable(state));
    IOLog("GenesysSDHC: host=%04x state=%08x caps=%08x caps2=%08x inserted=%u stable=%u\n",
          static_cast<unsigned>(version), state, caps, caps2,
          static_cast<unsigned>(cardInserted(state)), static_cast<unsigned>(cardStable(state)));
}

void GenesysSDHC::stop(IOService *provider) {
    if (_lifecycle) PMstop();
    if (_timer) { _timer->cancelTimeout(); _pollLoop->removeEventSource(_timer); _timer->release(); _timer = nullptr; }
    if (_pollLoop) { _pollLoop->release(); _pollLoop = nullptr; }
    shutdownReadOnly();
    if (_storage) {
        _storage->terminate(kIOServiceRequired);
        _storage->release();
        _storage = nullptr;
    }
    IOLog("GenesysSDHC: detached\n");
    super::stop(provider);
}

void GenesysSDHC::free() {
    if (_admaCommand) { _admaCommand->clearMemoryDescriptor(); _admaCommand->release(); }
    if (_admaTable) _admaTable->release();
    if (_dmaCommand) { _dmaCommand->clearMemoryDescriptor(); _dmaCommand->release(); }
    if (_dmaBuffer) _dmaBuffer->release();
    if (_transferBuffer) IOFree(_transferBuffer, _scratchBlocks * 512);
    if (_verifyBuffer) IOFree(_verifyBuffer, _scratchBlocks * 512);
    if (_readLock) IOLockFree(_readLock);
    if (_lifecycleLock) IOLockFree(_lifecycleLock);
    super::free();
}

namespace {
// Standard SDHCI command interface. GL9750-specific UHS configuration is
// confined to the opt-in path and restored with card clock and power off.
class IdentificationHost {
    volatile void *regs;
    static constexpr uint16_t HostVersion4Mode = 0x1000;
    static constexpr uint32_t PLLClockFields = 0x9f00f3ffU;
    static constexpr uint32_t PLLTuningFields = 0x00f00000U;

    // The Linux GL9750 ops extract subword values from aligned MMIO reads.
    uint16_t gl9750Read16(unsigned offset) const {
        return static_cast<uint16_t>(r32(offset & ~3U) >> ((offset & 2U) * 8));
    }

    bool waitForInternalClock() const {
        const auto deadline = deadlineMS(150);
        for (unsigned i = 0; mach_absolute_time() < deadline; ++i) {
            const auto clock = gl9750Read16(0x2c);
            if (clock == 0xffff || !present() || (r32(0x30) & 0xc0)) return false;
            if (clock & 2) return true;
            pollDelay(i);
        }
        return false;
    }

public:
    uint32_t lastInterrupt = 0;
    uint8_t lastCommand = 0;
    explicit IdentificationHost(volatile void *r) : regs(r) {}
    uint8_t r8(unsigned o) const { return *reinterpret_cast<volatile uint8_t *>(reinterpret_cast<uintptr_t>(regs) + o); }
    uint16_t r16(unsigned o) const { return OSReadLittleInt16(regs, o); }
    uint32_t r32(unsigned o) const { return OSReadLittleInt32(regs, o); }
    void w8(unsigned o, uint8_t v) { *reinterpret_cast<volatile uint8_t *>(reinterpret_cast<uintptr_t>(regs) + o) = v; }
    void w16(unsigned o, uint16_t v) { OSWriteLittleInt16(regs, o, v); }
    void w32(unsigned o, uint32_t v) { OSWriteLittleInt32(regs, o, v); }
    bool present() const { const auto s = r32(0x24); return s != 0xffffffff && (s & 0x30000) == 0x30000; }
    bool unchanged() const { return present() && !(r32(0x30) & 0xc0) && (r8(0x29) & 1) && (r16(0x2c) & 4); }
    // A short bounded spin avoids scheduler latency for quick PIO responses.
    static void pollDelay(unsigned i) { if (i < 12) IODelay(25); else IOSleep(1); }
    static uint64_t deadlineMS(uint32_t ms) {
        uint64_t deadline; clock_interval_to_deadline(ms, 1000000, &deadline); return deadline;
    }
    bool changeClock(uint16_t divisor) {
        if (divisor == 0xffff || !unchanged() || (r32(0x24) & 3)) return false;
        w16(0x2c, 0);
        w16(0x2c, divisor | 1);
        for (unsigned i = 0; i < 100; ++i) {
            if (!present() || (r32(0x30) & 0xc0)) return false;
            if (r16(0x2c) & 2) { w16(0x2c, divisor | 5); return true; }
            IOSleep(1);
        }
        return false;
    }
    bool resetLines(uint8_t mask) {
        w8(0x2f, mask);
        for (unsigned i = 0; i < 100; ++i) {
            if (!(r8(0x2f) & mask)) return true;
            IOSleep(1);
        }
        return false;
    }
    bool resetCommand() { return resetLines(2); }
    // Response flags: none=0, 136-bit=1, 48-bit=2, CRC=8, index=16.
    bool command(uint8_t index, uint32_t argument, uint16_t flags) {
        lastCommand = index;
        lastInterrupt = 0;
        const auto deadline = deadlineMS(500);
        for (unsigned i = 0; i < 100; ++i) {
            if (mach_absolute_time() >= deadline || !present()) return false;
            if ((r32(0x24) & 3) == 0) break;
            if (i == 99) return false;
            pollDelay(i);
        }
        w32(0x30, 0xffff0001U);
        w32(0x08, argument);
        w16(0x0e, uint16_t((index << 8) | flags));
        for (unsigned i = 0; i < 100; ++i) {
            if (mach_absolute_time() >= deadline || !present()) return false;
            lastInterrupt = r32(0x30);
            if (lastInterrupt & 0xffff8000U) { w32(0x30, lastInterrupt & 0xffff8001U); return false; }
            if (lastInterrupt & 1) { w32(0x30, 1); return true; }
            pollDelay(i);
        }
        return false;
    }
    SDIdentification::Response longResponse() const {
        SDIdentification::Response result{};
        for (unsigned i = 0; i < 4; ++i) {
            const unsigned offset = 0x1c - i * 4;
            result.word[i] = r32(offset) << 8;
            if (i != 3) result.word[i] |= r8(offset - 1);
        }
        return result;
    }
    bool readSector(uint32_t lba, uint8_t *bytes) {
        if (!unchanged()) return false;
        const auto deadline = deadlineMS(1000);
        w32(0x30, 0xffff0023U); // clear command/data completion, not card change events
        w16(0x04, 512);
        w16(0x06, 1);
        w16(0x0c, 0x10); // single-block read, PIO, no DMA
        if (!command(17, lba, 0x3a) || (r32(0x10) & 0xffffe008U)) return false;
        bool ready = false;
        for (unsigned i = 0; i < 250; ++i) {
            if (mach_absolute_time() >= deadline || !unchanged() || (r32(0x30) & 0xffff8000U)) return false;
            if ((r32(0x30) & 0x20) && (r32(0x24) & (1U << 11))) { ready = true; break; }
            pollDelay(i);
        }
        if (!ready) return false;
        w32(0x30, 0x20);
        for (unsigned i = 0; i < 128; ++i) {
            const uint32_t value = r32(0x20);
            for (unsigned b = 0; b < 4; ++b) bytes[i * 4 + b] = uint8_t(value >> (8 * b));
        }
        for (unsigned i = 0; i < 250; ++i) {
            if (mach_absolute_time() >= deadline || !unchanged() || (r32(0x30) & 0xffff8000U)) return false;
            if (r32(0x30) & 2) { w32(0x30, 2); return true; }
            pollDelay(i);
        }
        return false;
    }
    // CMD6 transfers a 64-byte switch-function status block, not a sector.
    bool switchFunction(bool select, uint8_t *status, uint8_t function = 1) {
        if (function > 4 && (select || function != 0xf)) return false;
        if (!unchanged()) return false;
        const auto deadline = deadlineMS(1000);
        w32(0x30, 0xffff0023U);
        w16(0x04, 64); w16(0x06, 1); w16(0x0c, 0x10);
        if (!command(6, (select ? 0x80fffff0U : 0x00fffff0U) | function, 0x3a) || (r32(0x10) & 0xffffe008U)) return false;
        bool ready = false;
        for (unsigned i = 0; i < 250; ++i) {
            if (mach_absolute_time() >= deadline || !unchanged() || (r32(0x30) & 0xffff8000U)) return false;
            if ((r32(0x30) & 0x20) && (r32(0x24) & (1U << 11))) { ready = true; break; }
            pollDelay(i);
        }
        if (!ready) return false;
        w32(0x30, 0x20);
        for (unsigned i = 0; i < 16; ++i) {
            const auto value = r32(0x20);
            for (unsigned b = 0; b < 4; ++b) status[i * 4 + b] = uint8_t(value >> (b * 8));
        }
        for (unsigned i = 0; i < 250; ++i) {
            if (mach_absolute_time() >= deadline || !unchanged() || (r32(0x30) & 0xffff8000U)) return false;
            if (r32(0x30) & 2) { w32(0x30, 2); return true; }
            pollDelay(i);
        }
        return false;
    }
    bool switchVoltage18() {
        if (!command(11, 0, 0x1a) || (r32(0x10) & 0xffffe008U)) return false;
        bool low = false;
        for (unsigned i = 0; i < 100; ++i) {
            if (!present()) return false;
            if (!(r32(0x24) & 0x00f00000U)) { low = true; break; }
            IODelay(100);
        }
        if (!low) return false;
        const auto clock = r16(0x2c);
        w16(0x2c, clock & ~4U);
        w16(0x3e, r16(0x3e) | 8);
        // Genesys voltage stabilization requires a longer delay than base SDHCI.
        IOSleep(100);
        if (!present() || !(r16(0x3e) & 8)) return false;
        w16(0x2c, clock);
        IOSleep(2);
        return present() && (r32(0x24) & 0x00f00000U) == 0x00f00000U;
    }
    bool saveGL9750(uint32_t *saved) {
        const auto gate = r32(0x800);
        if (gate == 0xffffffffU) return false;
        w32(0x800, gate | 1);
        const auto open = r32(0x800);
        const unsigned offsets[] = {0x864,0x86c,0x860,0x874,0x878,0x540,0x544,0x510};
        bool valid = true;
        for (unsigned i = 0; i < 8; ++i) {
            saved[i] = r32(offsets[i]);
            if (saved[i] == 0xffffffffU) valid = false;
        }
        w32(0x800, gate);
        return valid && SDIdentification::vendorClockReadable(open, saved[0], saved[1]) && r32(0x800) == gate;
    }
    bool restoreGL9750(const uint32_t *saved) {
        // Vendor registers may be inaccessible with the internal clock gated.
        // Enable the internal clock only; the SD output and card power stay off.
        if (gl9750Read16(0x2c) == 0xffff || (gl9750Read16(0x2c) & 4) || (r8(0x29) & 1)) return false;
        w16(0x2c, 1);
        bool stable = false;
        for (unsigned i = 0; i < 100; ++i) {
            const auto clock = gl9750Read16(0x2c);
            if (clock == 0xffff) break;
            if (clock & 2) { stable = true; break; }
            IOSleep(1);
        }
        const auto gate = r32(0x800);
        if (!stable || gate == 0xffffffffU) { w16(0x2c, 0); return false; }
        w32(0x800, gate | 1);
        if ((r32(0x800) & 1) == 0 || r32(0x800) == 0xffffffffU) {
            w32(0x800, gate); w16(0x2c, 0); return false;
        }
        w32(0x86c, saved[1]); w32(0x864, saved[0]); w32(0x860, saved[2]);
        w32(0x874, saved[3]); w32(0x878, saved[4]);
        w32(0x540, saved[5] | 16); w32(0x544, saved[6]); w32(0x540, saved[5]);
        w32(0x510, saved[7]);
        const auto restoredPLL = r32(0x864);
        const auto restoredSSC = r32(0x86c);
        w32(0x800, gate);
        const bool gateRestored = r32(0x800) == gate;
        w16(0x2c, 0);
        constexpr uint32_t pllMask = PLLClockFields | PLLTuningFields;
        return gateRestored && restoredPLL != 0xffffffffU && (restoredPLL & pllMask) == (saved[0] & pllMask) &&
            restoredSSC != 0xffffffffU && (restoredSSC >> 16) == (saved[1] >> 16);
    }
    bool configureGL9750DMA() {
        const auto gate = r32(0x800);
        if (gate == 0xffffffffU) return false;
        w32(0x800, gate | 1);
        if ((r32(0x800) & 1) == 0 || r32(0x800) == 0xffffffffU) { w32(0x800, gate); return false; }
        const auto burst = r32(0x510);
        if (burst == 0xffffffffU) { w32(0x800, gate); return false; }
        w32(0x510, burst & ~(3U << 16));
        const auto verified = r32(0x510);
        w32(0x800, gate);
        return verified != 0xffffffffU && !(verified & (3U << 16)) && r32(0x800) == gate;
    }
    // Returns the failing step, or nullptr once the card clock is enabled.
    const char *configureGL9750Clock(uint8_t mode, bool &vendorModified, uint16_t divisor = 0) {
        vendorModified = false;
        if (!unchanged() || (r32(0x24) & 3)) return "HostClockPreconditionFailed";
        const auto gate = r32(0x800);
        const auto version = gl9750Read16(0xfe);
        if (gate == 0xffffffffU || version == 0xffff) return "ClockRegisterReadFailed";

        // Stop the card's clock, but retain the internal register clock to
        // access the vendor bank. Verify its write gate before touching PLL.
        w16(0x2c, gl9750Read16(0x2c) & ~4U);
        w32(0x800, gate | 1);
        const auto pll = r32(0x864), ssc = r32(0x86c), misc = r32(0x878);
        if (!SDIdentification::vendorClockReadable(r32(0x800), pll, ssc) || misc == 0xffffffffU) {
            w32(0x800, gate); return "VendorGateUnavailable";
        }
        vendorModified = true;
        w32(0x864, pll & ~0x80008000U);
        w32(0x800, gate);

        // Linux enables v4 mode on the GL9750. For SDHCI 4.10 and later
        // that mode requires an additional standard PLL clock enable step.
        const bool useV4 = (version & 0xff) >= 4;
        const uint16_t timing = (mode ? mode | 8U : 0) | (useV4 ? HostVersion4Mode : 0);
        w8(0x28, static_cast<uint8_t>(r32(0x28)) | 4);
        w16(0x3e, (gl9750Read16(0x3e) & ~(0x20cfU | HostVersion4Mode)) | timing);
        if (!(r32(0x28) & 4) || (gl9750Read16(0x3e) & (HostVersion4Mode | 0xfU)) != timing)
            return "HostTimingReadbackFailed";

        // Use the GL9750's Linux divider and SSC settings for 205, 100 and 50 MHz.
        const bool sdr104 = mode == 3;
        const uint32_t sscEnable = (misc & (1U << 26)) ? 0 : (1U << 31);
        const uint32_t sscStep = (sdr104 ? 0xfU : 0xeU) << 24;
        const uint32_t sscValue = (ssc & 0xffffU) | (sdr104 ? 0x5a1d0000U : 0x51ec0000U);
        const uint32_t pllValue = (pll & ~PLLClockFields) | sscEnable | sscStep | 0x8000U |
            (sdr104 ? 0x0246U : mode == 2 ? 0x1244U : 0x3244U);
        w32(0x800, gate | 1);
        if ((r32(0x800) & 1) == 0 || r32(0x800) == 0xffffffffU) { w32(0x800, gate); return "VendorGateUnavailable"; }
        w32(0x86c, sscValue);
        w32(0x864, pllValue);
        IOSleep(2);
        const bool pllVerified = (r32(0x864) & PLLClockFields) == (pllValue & PLLClockFields) &&
            (r32(0x86c) >> 16) == (sscValue >> 16);
        w32(0x800, gate);
        if (!pllVerified || r32(0x800) != gate) return "VendorPLLReadbackFailed";

        w16(0x2c, 0);
        uint16_t clock = divisor | 1; // Internal Clock Enable.
        w16(0x2c, clock);
        if (!waitForInternalClock()) return "InternalClockUnstable";
        if (useV4) {
            clock |= 8; // PLL Enable.
            w16(0x2c, clock);
            if (!waitForInternalClock()) return "PLLClockUnstable";
        }
        w16(0x2c, clock | 4); // SD Clock Enable.
        const auto enabled = gl9750Read16(0x2c);
        return enabled != 0xffff && (enabled & 0xffcfU) == (clock | 6) && unchanged() ?
            nullptr : "CardClockEnableFailed";
    }
    bool tuneGL9750() {
        if (!unchanged() || !(r16(0x3e) & 8)) return false;
        const auto gate = r32(0x800);
        if (gate == 0xffffffffU) return false;
        // Read-modify-write only the GL9750 tuning fields; retain other bits.
        w32(0x800, gate | 1);
        if (!SDIdentification::vendorClockReadable(r32(0x800), r32(0x864), r32(0x86c))) {
            w32(0x800, gate); return false;
        }
        w32(0x510, r32(0x510) & ~(3U << 16));
        w32(0x860, (r32(0x860) & ~0xff000fffU) | 0x8c000fffU);
        w32(0x874, r32(0x874) | 0xc0);
        w32(0x864, (r32(0x864) & ~0x00f00000U) | 0x00800000U);
        const uint32_t misc = (r32(0x878) & ~0x7cU) | 0x50U;
        w32(0x878, misc);
        const uint32_t control = (r32(0x540) & ~0x00190010U) | 0x00110000U;
        w32(0x540, control | 16); w32(0x544, (r32(0x544) & ~7U) | 1); w32(0x540, control);
        w32(0x800, gate);
        const auto savedInterrupts = r32(0x34);
        w32(0x34, savedInterrupts | 0x20);
        bool tuned = false;
        const auto tuningDeadline = deadlineMS(1200);
        for (unsigned phase = 0; phase < 2 && !tuned && mach_absolute_time() < tuningDeadline; ++phase) {
            if (!unchanged()) break;
            w32(0x800, gate | 1); w32(0x878, misc | (phase ? 8U : 0U)); w32(0x800, gate);
            w16(0x3e, (r16(0x3e) & ~0x80U) | 0x40);
            for (unsigned attempt = 0; attempt < 40 && mach_absolute_time() < tuningDeadline; ++attempt) {
                if (!unchanged() || (r32(0x24) & 3)) break;
                w32(0x30, 0xffff003bU);
                w16(0x04, 64); w16(0x06, 1); w16(0x0c, 0x10);
                lastCommand = 19;
                lastInterrupt = 0;
                w32(0x08, 0); w16(0x0e, (19U << 8) | 0x3a);
                bool ready = false;
                const auto deadline = deadlineMS(50);
                for (unsigned poll = 0; poll < 100 && mach_absolute_time() < deadline; ++poll) {
                    const auto irq = r32(0x30);
                    lastInterrupt = irq;
                    if (!unchanged() || (irq & 0xffff8000U)) break;
                    if (irq & 0x20) { ready = true; break; }
                    pollDelay(poll);
                }
                if (!ready) break;
                w32(0x30, 0x20);
                const auto timing = r16(0x3e);
                if (!(timing & 0x40)) { tuned = (timing & 0x80) != 0; break; }
            }
            if (!tuned) { w16(0x3e, r16(0x3e) & ~0xc0U); resetLines(6); }
        }
        w32(0x30, 0x1000); // clear retune event only
        w32(0x34, savedInterrupts);
        return tuned;
    }
    bool writeSector(uint32_t lba, const uint8_t *bytes, uint32_t rca) {
        if (!unchanged() || !(r32(0x24) & (1U << 19))) return false;
        const auto deadline = deadlineMS(1500);
        w32(0x30, 0xffff0013U);
        w16(0x04, 512); w16(0x06, 1); w16(0x0c, 0);
        if (!command(24, lba, 0x3a) || (r32(0x10) & 0xffffe008U)) return false;
        bool ready = false;
        for (unsigned i = 0; i < 250; ++i) {
            if (mach_absolute_time() >= deadline || !unchanged() || (r32(0x30) & 0xffff8000U)) return false;
            if ((r32(0x30) & 0x10) && (r32(0x24) & (1U << 10))) { ready = true; break; }
            pollDelay(i);
        }
        if (!ready) return false;
        w32(0x30, 0x10);
        for (unsigned i = 0; i < 128; ++i) {
            uint32_t v = 0;
            for (unsigned b = 0; b < 4; ++b) v |= uint32_t(bytes[i*4+b]) << (8*b);
            w32(0x20, v);
        }
        for (unsigned i = 0; i < 1000; ++i) {
            if (mach_absolute_time() >= deadline || !unchanged() || (r32(0x30) & 0xffff8000U)) return false;
            if (r32(0x30) & 2) {
                w32(0x30, 2);
                return command(13, rca, 0x1a) && (r32(0x10) & 0xffffe108U) == 0x100 &&
                       ((r32(0x10) >> 9) & 0xf) == 4;
            }
            pollDelay(i);
        }
        return false;
    }
    // Multi-block PIO with controller-managed CMD12, bounded to 128 sectors.
    // No retry on an incomplete transfer: the caller invalidates the session.
    bool transferMulti(uint32_t lba, uint16_t count, uint8_t *bytes, bool write, uint32_t rca) {
        if (count < 2 || count > SDIdentification::MaxPIOBlocks || !bytes || !unchanged() ||
            (write && !(r32(0x24) & (1U << 19)))) return false;
        uint64_t deadline; clock_interval_to_deadline(2000, 1000000, &deadline);
        w32(0x30, 0xffff0033U);
        w16(0x04, 512); w16(0x06, count);
        w16(0x0c, write ? 0x26 : 0x36); // multi, block count, auto CMD12, direction
        if (!command(write ? 25 : 18, lba, 0x3a) || (r32(0x10) & 0xffffe008U)) return false;
        const uint32_t event = write ? 0x10 : 0x20;
        const uint32_t state = write ? (1U << 10) : (1U << 11);
        for (unsigned block = 0; block < count; ++block) {
            bool ready = false;
            for (unsigned i = 0; i < 1000; ++i) {
                if (mach_absolute_time() >= deadline || !unchanged() || (r32(0x30) & 0xffff8000U)) return false;
                if ((r32(0x30) & event) && (r32(0x24) & state)) { ready = true; break; }
                pollDelay(i);
            }
            if (!ready) return false;
            w32(0x30, event);
            auto *sector = bytes + block * 512;
            for (unsigned i = 0; i < 128; ++i) {
                if (write) {
                    uint32_t value = 0;
                    for (unsigned b = 0; b < 4; ++b) value |= uint32_t(sector[i*4+b]) << (8*b);
                    w32(0x20, value);
                } else {
                    const uint32_t value = r32(0x20);
                    for (unsigned b = 0; b < 4; ++b) sector[i*4+b] = uint8_t(value >> (8*b));
                }
            }
        }
        for (unsigned i = 0; i < 1000; ++i) {
            if (mach_absolute_time() >= deadline || !unchanged() || (r32(0x30) & 0xffff8000U)) return false;
            if (r32(0x30) & 2) {
                w32(0x30, 2);
                return command(13, rca, 0x1a) && (r32(0x10) & 0xffffe108U) == 0x100 &&
                       ((r32(0x10) >> 9) & 0xf) == 4;
            }
            pollDelay(i);
        }
        return false;
    }
    bool transferPIO(uint32_t lba, uint16_t count, uint8_t *bytes, bool write, uint32_t rca) {
        // A DMA-sized request may remain outstanding after fallback. Split it
        // into previously validated PIO-sized chunks without changing the nub.
        uint16_t done = 0;
        const auto deadline = deadlineMS(5000);
        while (done < count) {
            if (mach_absolute_time() >= deadline) return false;
            uint16_t remaining = count - done;
            uint16_t chunk = remaining > SDIdentification::MaxPIOBlocks ? SDIdentification::MaxPIOBlocks : remaining;
            auto *data = bytes + done * 512;
            const bool ok = chunk == 1 ? (write ? writeSector(lba + done, data, rca) : readSector(lba + done, data)) :
                transferMulti(lba + done, chunk, data, write, rca);
            if (!ok) return false;
            done += chunk;
        }
        return true;
    }
    bool transferSDMA(uint32_t lba, uint16_t count, uint32_t address, bool write, uint32_t rca, uint32_t table = 0) {
        if (!count || !(table ? SDIdentification::validADMAWindow(address, uint64_t(count) * 512) :
            SDIdentification::validSDMAWindow(address, uint64_t(count) * 512)) || !unchanged() ||
            (write && !(r32(0x24) & (1U << 19)))) return false;
        const auto deadline = deadlineMS(write ? 5000 : 3000);
        w8(0x28, (r8(0x28) & ~0x18U) | (table ? 0x10 : 0));
        w32(0x30, 0xffff003bU);
        // In SDHCI v4 mode, SDMA uses the same system address register as ADMA.
        if (table) w32(0x58, table);
        else w32((r16(0x3e) & HostVersion4Mode) ? 0x58 : 0x00, address);
        w16(0x04, table ? 512 : 0x7200); // SDMA uses a 512 KiB boundary
        w16(0x06, count);
        w16(0x0c, (count > 1 ? 0x27 : 0x03) | (write ? 0 : 0x10));
        if (!command(write ? (count > 1 ? 25 : 24) : (count > 1 ? 18 : 17), lba, 0x3a) ||
            (r32(0x10) & 0xffffe008U)) return false;
        for (unsigned i = 0; i < 5000; ++i) {
            if (mach_absolute_time() >= deadline || !unchanged()) return false;
            const auto irq = r32(0x30);
            if (irq & 0xffff8000U) return false;
            if (irq & 2) {
                w32(0x30, 2 | (irq & 8));
                // Some cards remain busy programming after transfer completion.
                for (unsigned retry = 0; retry < 100 && mach_absolute_time() < deadline; ++retry) {
                    if (!command(13, rca, 0x1a)) return false;
                    const auto response = r32(0x10);
                    if (response & 0xffffe008U) return false;
                    if ((response & 0x100) && ((response >> 9) & 0xf) == 4) return true;
                    if (!write || ((response >> 9) & 0xf) != 7) return false;
                    IOSleep(1);
                }
                return false;
            }
            if (irq & 8) return false; // the validated buffer cannot cross a boundary
            // Keep short completions off the scheduler; longer card busy periods sleep.
            if (i < 80) IODelay(25); else IOSleep(1);
        }
        return false;
    }
};
}

void GenesysSDHC::setupDMA() {
    const UInt64 candidates[] = {SDIdentification::MaxADMABlocks, SDIdentification::MaxBlocksPerTransfer, SDIdentification::MaxPIOBlocks};
    for (auto blocks : candidates) {
        if (blocks > _scratchBlocks || (blocks > SDIdentification::MaxBlocksPerTransfer && !_admaAddress)) continue;
        const UInt64 size = blocks * 512;
        _dmaBuffer = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryPhysicallyContiguous, size, 4096);
        if (!_dmaBuffer) continue;
        _dmaCommand = IODMACommand::withSpecification(kIODMACommandOutputHost64, 32, size, IODMACommand::kMapped, size, 4);
        if (_dmaCommand && _dmaCommand->setMemoryDescriptor(_dmaBuffer) == kIOReturnSuccess) {
            IODMACommand::Segment64 segment{};
            UInt64 offset = 0; UInt32 segments = 1;
            if (_dmaCommand->gen64IOVMSegments(&offset, &segment, &segments) == kIOReturnSuccess && segments == 1) {
                const auto available = SDIdentification::sdmaWindowBlocks(segment.fIOVMAddr, segment.fLength < size ? segment.fLength : size);
                const auto adma = _admaAddress && segment.fLength >= size && SDIdentification::validADMAWindow(segment.fIOVMAddr, size) ? blocks : 0;
                if (available >= SDIdentification::MaxPIOBlocks || adma) {
                    _sdmaBlocks = static_cast<UInt16>(available >= SDIdentification::MaxPIOBlocks ? available : 0);
                    _admaBlocks = static_cast<UInt16>(adma);
                    _dmaBlocks = _sdmaBlocks;
                    _dmaAddress = static_cast<UInt32>(segment.fIOVMAddr);
                    setProperty("GenesysSDHCDMAMaxBlocks", _dmaBlocks, 16);
                    setProperty("GenesysSDHCDMAStatus", "BufferReady");
                    return;
                }
            }
        }
        if (_dmaCommand) { _dmaCommand->clearMemoryDescriptor(); _dmaCommand->release(); _dmaCommand = nullptr; }
        _dmaBuffer->release(); _dmaBuffer = nullptr;
    }
}

void GenesysSDHC::setupADMA() {
    constexpr UInt64 size = sizeof(SDIdentification::ADMA32Descriptor) * SDIdentification::ADMAMaxDescriptors;
    _admaTable = IOBufferMemoryDescriptor::withOptions(kIODirectionOut | kIOMemoryPhysicallyContiguous, size, 4096);
    if (!_admaTable) return;
    _admaCommand = IODMACommand::withSpecification(kIODMACommandOutputHost64, 32, size, IODMACommand::kMapped, size, 4);
    if (!_admaCommand || _admaCommand->setMemoryDescriptor(_admaTable) != kIOReturnSuccess) return;
    IODMACommand::Segment64 segment{};
    UInt64 offset = 0; UInt32 segments = 1;
    if (_admaCommand->gen64IOVMSegments(&offset, &segment, &segments) != kIOReturnSuccess || segments != 1 ||
        segment.fLength < size || !SDIdentification::validADMAWindow(segment.fIOVMAddr, size)) return;
    _admaAddress = static_cast<UInt32>(segment.fIOVMAddr);
}

static bool pciReady(IOPCIDevice *pci);

bool GenesysSDHC::transferDMA(IOPCIDevice *pci, volatile void *registers, UInt32 block, UInt16 count, uint8_t *bytes, bool write, UInt32 rca, const uint8_t *expected) {
    if (!_dmaAddress || !pci || !bytes || !count || !_dmaBlocks || count > _scratchBlocks) return false;
    if (count > _dmaBlocks) {
        const auto deadline = IdentificationHost::deadlineMS(5000);
        for (UInt16 done = 0; done < count;) {
            if (mach_absolute_time() >= deadline) return false;
            const UInt16 remaining = count - done;
            const UInt16 chunk = remaining > _dmaBlocks ? _dmaBlocks : remaining;
            if (!transferDMA(pci, registers, block + done, chunk, bytes + done * 512, write, rca,
                expected ? expected + done * 512 : nullptr)) return false;
            done += chunk;
        }
        return true;
    }
    IdentificationHost host(registers);
    if (!pciReady(pci) || !host.unchanged() || (host.r32(0x24) & 3) ||
        !(host.r32(0x40) & (_admaEnabled ? (1U << 19) : (1U << 22)))) return false;
    const size_t size = count * 512;
    auto *bounce = _dmaBuffer->getBytesNoCopy();
    if (!bounce) return false;
    if (write) memcpy(bounce, bytes, size);
    else if (expected) {
        // Poison the entire verification window so missing DMA writes cannot
        // accidentally compare equal to the just-written data.
        auto *target = static_cast<uint8_t *>(bounce);
        for (size_t i = 0; i < size; ++i) target[i] = static_cast<uint8_t>(~expected[i]);
    } else memset(bounce, 0, size);
    if (_dmaCommand->synchronize(kIODirectionOut) != kIOReturnSuccess) return false;
    if (_admaEnabled) {
        if (!_admaAddress || !_admaTable || !_admaCommand ||
            !SDIdentification::makeADMA32(_dmaAddress, size, static_cast<SDIdentification::ADMA32Descriptor *>(_admaTable->getBytesNoCopy()), SDIdentification::ADMAMaxDescriptors) ||
            _admaCommand->synchronize(kIODirectionOut) != kIOReturnSuccess) return false;
    }
    pci->setBusMasterEnable(true);
    bool ok = pciReady(pci) && (pci->configRead16(kIOPCIConfigCommand) & kIOPCICommandBusMaster) &&
        host.transferSDMA(block, count, _dmaAddress, write, rca, _admaEnabled ? _admaAddress : 0);
    // Stop the DMA engine before exposing the buffer or allowing another transfer.
    pci->setBusMasterEnable(false);
    if (pci->configRead16(kIOPCIConfigCommand) & kIOPCICommandBusMaster) ok = false;
    if (!ok) {
        // Require a confirmed idle controller before any retry.
        const bool recovered = pciReady(pci) &&
            !(pci->configRead16(kIOPCIConfigCommand) & kIOPCICommandBusMaster) &&
            host.resetLines(6) && pciReady(pci) && !(host.r32(0x24) & 3) &&
            (_deviceID != GenesysDiagnostics::Device || host.configureGL9750DMA());
        if (!recovered) {
            __atomic_store_n(&_dmaRecoveryFailed, true, __ATOMIC_RELEASE);
            setProperty("GenesysSDHCDMAStatus", "RecoveryFailed");
        }
    }
    if (ok && !write) {
        ok = _dmaCommand->synchronize(kIODirectionIn) == kIOReturnSuccess;
        if (ok) memcpy(bytes, bounce, size);
    }
    return ok;
}

class GenesysReadOnlyStorage final : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(GenesysReadOnlyStorage);
    GenesysSDHC *owner = nullptr;
    bool lastPresent = false;
    UInt64 mediaGeneration = 0, capacityBlocks = 0;
public:
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE {
        owner = OSDynamicCast(GenesysSDHC, provider);
        if (!owner || !IOBlockStorageDevice::start(provider)) return false;
        mediaGeneration = owner->generation(); capacityBlocks = owner->totalBlocks();
        const UInt64 maxBlocks = owner->maxTransferBlocks();
        setProperty(kIOMaximumBlockCountReadKey, maxBlocks, 64);
        setProperty(kIOMaximumByteCountReadKey, maxBlocks * 512, 64);
        setProperty(kIOMaximumBlockCountWriteKey, maxBlocks, 64);
        setProperty(kIOMaximumByteCountWriteKey, maxBlocks * 512, 64);
        OSDictionary *p = OSDictionary::withCapacity(2);
        OSString *type = OSString::withCString(kIOPropertyPhysicalInterconnectTypeSecureDigital);
        OSString *location = OSString::withCString(kIOPropertyInternalKey);
        if (p && type && location) {
            p->setObject(kIOPropertyPhysicalInterconnectTypeKey, type);
            p->setObject(kIOPropertyPhysicalInterconnectLocationKey, location);
            setProperty(kIOPropertyProtocolCharacteristicsKey, p);
        }
        if (p) p->release(); if (type) type->release(); if (location) location->release();
        OSDictionary *d = OSDictionary::withCapacity(2);
        OSString *vendor = OSString::withCString("Genesys Logic");
        OSString *product = OSString::withCString(owner->controllerModel());
        if (d && vendor && product) {
            d->setObject(kIOPropertyVendorNameKey, vendor);
            d->setObject(kIOPropertyProductNameKey, product);
            setProperty(kIOPropertyDeviceCharacteristicsKey, d);
        }
        if (d) d->release(); if (vendor) vendor->release(); if (product) product->release();
        lastPresent = false;
        return true;
    }
    IOReturn doEjectMedia() APPLE_KEXT_OVERRIDE { owner->ejectReadOnlyMedia(mediaGeneration); return kIOReturnSuccess; }
    IOReturn doFormatMedia(UInt64) APPLE_KEXT_OVERRIDE { return kIOReturnNotWritable; }
    UInt32 doGetFormatCapacities(UInt64 *c, UInt32 n) const APPLE_KEXT_OVERRIDE {
        if (c && n) c[0] = capacityBlocks * 512;
        return 1;
    }
    char *getVendorString() APPLE_KEXT_OVERRIDE { return const_cast<char *>("Genesys Logic"); }
    char *getProductString() APPLE_KEXT_OVERRIDE { return const_cast<char *>("SD Card"); }
    char *getRevisionString() APPLE_KEXT_OVERRIDE { return const_cast<char *>("0.8.5"); }
    char *getAdditionalDeviceInfoString() APPLE_KEXT_OVERRIDE { return const_cast<char *>("SDHC/SDXC"); }
    IOReturn doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions) APPLE_KEXT_OVERRIDE {
        // All successful writes are completed on the card and read back before acknowledgement.
        return owner->mediaAvailable(mediaGeneration) ? kIOReturnSuccess : kIOReturnNotReady;
    }
    IOReturn reportBlockSize(UInt64 *s) APPLE_KEXT_OVERRIDE { *s = 512; return kIOReturnSuccess; }
    IOReturn reportMaxValidBlock(UInt64 *b) APPLE_KEXT_OVERRIDE { *b = capacityBlocks - 1; return kIOReturnSuccess; }
    IOReturn reportEjectability(bool *v) APPLE_KEXT_OVERRIDE { *v = true; return kIOReturnSuccess; }
    IOReturn reportRemovability(bool *v) APPLE_KEXT_OVERRIDE { *v = true; return kIOReturnSuccess; }
    IOReturn reportWriteProtection(bool *v) APPLE_KEXT_OVERRIDE { *v = !owner->mediaWritable(mediaGeneration); return kIOReturnSuccess; }
    IOReturn reportMediaState(bool *v, bool *changed = nullptr) APPLE_KEXT_OVERRIDE {
        *v = owner->mediaAvailable(mediaGeneration);
        if (changed) *changed = (*v != lastPresent);
        lastPresent = *v;
        return kIOReturnSuccess;
    }
    IOReturn reportPollRequirements(bool *required, bool *expensive) APPLE_KEXT_OVERRIDE { *required = true; *expensive = false; return kIOReturnSuccess; }
    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                              IOStorageAttributes *, IOStorageCompletion *completion) APPLE_KEXT_OVERRIDE {
        if (!buffer) return kIOReturnBadArgument;
        const bool read = buffer->getDirection() == kIODirectionIn;
        if (!read && (buffer->getDirection() != kIODirectionOut || !owner->mediaWritable(mediaGeneration))) return kIOReturnNotWritable;
        if (!completion) return kIOReturnBadArgument;
        UInt64 actual = 0;
        IOReturn result = read ? owner->readBlocks(buffer, block, count, actual, mediaGeneration) : owner->writeBlocks(buffer, block, count, actual, mediaGeneration);
        IOStorage::complete(completion, result, actual);
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(GenesysReadOnlyStorage, IOBlockStorageDevice);

void GenesysSDHC::identifyCard(IOPCIDevice *pci, bool readOnly, bool resume) {
    using namespace SDIdentification;
    auto timing = TimingAttempt::BestUHS;
    while (timing != TimingAttempt::Done) {
        auto result = identifyCardAtTiming(pci, readOnly, resume, timing);
        if (timing == TimingAttempt::Conventional) {
            // PCI/BAR access can lag the power cycle. Retry only checks that
            // failed before touching the controller.
            for (unsigned retry = 0; result == AttemptResult::PreflightFailed && retry < 2; ++retry) {
                IOSleep(100);
                result = identifyCardAtTiming(pci, readOnly, resume, timing);
            }
        }
        const auto nextTiming = nextTimingAttempt(timing, result);
        if (nextTiming == TimingAttempt::Done) {
            if (result == AttemptResult::PreflightFailed && timing == TimingAttempt::Conventional)
                setProperty("GenesysSDHCUHSFallbackStatus", "ConventionalPreflightFailed");
            return;
        }
        if (result == AttemptResult::PreflightFailed) {
            if (auto *status = getProperty("GenesysSDHCIdentificationStatus"))
                setProperty("GenesysSDHCUHSRetryPreflightFailure", status);
        }
        timing = nextTiming;
        setProperty("GenesysSDHCUHSFallbackStatus", timing == TimingAttempt::SDR50 ? "RetrySDR50" : "RetryConventional");
        // As in the Realtek macOS host stack, leave a power-off interval
        // before reidentifying the card from the beginning.
        IOSleep(100);
    }
}

SDIdentification::AttemptResult GenesysSDHC::identifyCardAtTiming(IOPCIDevice *pci, bool readOnly, bool resume,
                                                                   SDIdentification::TimingAttempt timing) {
    using namespace GenesysDiagnostics;
    using SDIdentification::AttemptResult;
    using SDIdentification::TimingAttempt;
    if (__atomic_load_n(&_dmaRecoveryFailed, __ATOMIC_ACQUIRE)) return AttemptResult::Finished;
    if (resume) {
        IOLockLock(_readLock);
        const bool resumePending = _resumePending && !_explicitEject;
        IOLockUnlock(_readLock);
        if (!resumePending) return AttemptResult::Finished;
    }
    const auto preflightFailed = [this](const char *reason) {
        setProperty("GenesysSDHCIdentificationStatus", reason);
        return AttemptResult::PreflightFailed;
    };
    const UInt16 command = pci->configRead16(kIOPCIConfigCommand);
    if (!pciMemoryEnabled(command))
        return preflightFailed(command == 0xffff ? "PCIConfigUnavailable" : "MemoryDecodeDisabled");
    UInt8 pm = 0;
    if (!pci->findPCICapability(kIOPCIPowerManagementCapability, &pm) ||
        !validPowerCapabilityOffset(pm)) return preflightFailed("PowerStateUnknown");
    const UInt16 power = pci->configRead16(pm + PowerControlStatusOffset);
    if (!pciPowerD0(power))
        return preflightFailed(power == 0xffff ? "PCIConfigUnavailable" : "ControllerNotInD0");
    if (!usableMemoryBar(pci->configRead32(kIOPCIConfigBaseAddress0))) return preflightFailed("InvalidBAR0");
    IOMemoryMap *map = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapInhibitCache);
    if (!map) return preflightFailed("BAR0MappingFailed");
    if (!map->getVirtualAddress() || map->getLength() < RequiredBarLength) {
        map->release();
        return preflightFailed("BAR0TooSmallOrUnavailable");
    }
    IdentificationHost host(reinterpret_cast<volatile void *>(map->getVirtualAddress()));
    const auto presentState = host.r32(0x24);
    if (decodePresence(presentState) != CardPresence::Present) {
        map->release();
        return preflightFailed(presentState == 0xffffffffU ? "HostRegistersUnavailable" : "NoStableCard");
    }
    const auto caps = host.r32(0x40);
    const auto caps2 = host.r32(0x44);
    const auto version = host.r16(0xfe);
    const UInt32 baseHz = ((caps >> 8) & 0xff) * 1000000U;
    const auto divisor = SDIdentification::clockDivider(baseHz, 400000);
    setProperty("GenesysSDHCReinitPresentState", host.r32(0x24), 32);
    setProperty("GenesysSDHCReinitCapabilities", caps, 32);
    setProperty("GenesysSDHCReinitHostVersion", version, 16);
    // Stage 2 supports standard 3.3 V, legacy signalling and SDHCI >= 3.
    if (caps == 0xffffffff || version == 0xffff || (version & 0xff) < 2 ||
        !(caps & (1U << 24)) || divisor == 0xffff) {
        setProperty("GenesysSDHCIdentificationStatus", "UnsupportedHostState");
        map->release(); return AttemptResult::Finished;
    }
    // Own only this controller while identifying; no interrupts are delivered.
    const uint32_t oldStatusEnable = host.r32(0x34), oldSignalEnable = host.r32(0x38);
    host.w32(0x38, 0);
    host.w32(0x34, readOnly ? 0xffff10fbU : 0xffff0001U);
    host.w16(0x2c, 0);
    host.w8(0x29, 0);
    IOSleep(20);
    if (_glSavedValid) {
        if (!host.restoreGL9750(_glSaved)) {
            setProperty("GenesysSDHCIdentificationStatus", "VendorRestoreFailed");
            host.w32(0x34, oldStatusEnable); host.w32(0x38, oldSignalEnable);
            map->release(); return AttemptResult::Finished;
        }
        _glSavedValid = false;
    }
    // Ejection/reinsertion can leave command/data inhibit bits set. Reset
    // these circuits only, not the entire GL9750 or vendor configuration.
    if (!host.resetLines(6) || (host.r32(0x24) & 3)) {
        setProperty("GenesysSDHCIdentificationStatus", "HostInhibitResetFailed");
        setProperty("GenesysSDHCReinitAfterReset", host.r32(0x24), 32);
        host.w32(0x34, oldStatusEnable); host.w32(0x38, oldSignalEnable);
        map->release(); return AttemptResult::Finished;
    }
    setProperty("GenesysSDHCReinitAfterReset", host.r32(0x24), 32);
    host.w8(0x28, 0); // 1-bit, no high-speed or DMA mode.
    host.w16(0x3e, 0); // legacy signalling, 3.3 V.
    host.w8(0x2e, 0x0e);
    const char *status = "ClockFailed";
    UInt64 capacityBytes = 0;
    UInt32 cardRCA = 0;
    SDIdentification::Response cardCID {};
    bool highCapacity = false;
    bool cardWriteProtected = true;
    bool conventionalFallback = timing == TimingAttempt::Conventional;
    const unsigned uhsCeiling = timing == TimingAttempt::BestUHS ? 2 : 1;
    bool requestUHS = readOnly && _uhsRequested && !conventionalFallback && _deviceID == GenesysDiagnostics::Device &&
        map->getLength() >= 0x880 && (caps & (1U << 26)) && (caps2 & 3) && caps2 != 0xffffffffU;
    bool vendorAccess = _deviceID != GenesysDiagnostics::Device;
    bool uhsAttempted = false, uhsVoltage = false;
    uint8_t uhsMode = 0;
    setProperty("GenesysSDHCUHSStatus", requestUHS ? "Negotiating" : _uhsRequested ? "LegacyFallback" : "Disabled");
    host.w8(0x29, 0x0e); // 3.3 V selection, power off.
    host.w8(0x29, 0x0f); // power on.
    IOSleep(20);
    host.w16(0x2c, divisor | 1);
    bool stable = false;
    for (unsigned i = 0; i < 100; ++i) {
        if (host.r16(0x2c) & 2) { stable = true; break; }
        IOSleep(1);
    }
    if (stable) {
        host.w16(0x2c, divisor | 5);
        IOSleep(10); // At least 74 initial clocks.
        if (_deviceID == GenesysDiagnostics::Device && (_uhsRequested || _highSpeedRequested || _dmaRequested)) {
            // Before ACMD41/S18R or DMA, validate vendor access while the
            // controller is still operating at the conventional clock.
            UInt32 probe[8] = {};
            vendorAccess = map->getLength() >= 0x880 && host.saveGL9750(probe);
            setProperty("GenesysSDHCVendorAccessStatus", vendorAccess ? "Verified" : "Unavailable");
            setProperty("GenesysSDHCVendorPLLBefore", probe[0], 32);
            setProperty("GenesysSDHCVendorSSCBefore", probe[1], 32);
            if (!vendorAccess) {
                requestUHS = false;
                conventionalFallback = true;
                setProperty("GenesysSDHCUHSStatus", "VendorAccessUnavailable");
                setProperty("GenesysSDHCUHSFallbackStatus", "ConventionalPIO");
                setProperty("GenesysSDHCDMAStatus", "VendorAccessUnavailable");
            }
        }
        status = "CMD0Failed";
        if (host.command(0, 0, 0)) {
            status = "CMD8Failed";
            // This first pass intentionally supports SD v2+ cards only.
            if (host.command(8, 0x1aa, 0x1a) && (host.r32(0x10) & 0xfff) == 0x1aa) {
                status = "ACMD41NotReady";
                uint32_t ocr = 0;
                for (unsigned attempt = 0; attempt < 30; ++attempt) {
                    if (!host.command(55, 0, 0x1a) || !host.command(41, 0x40ff8000U | (requestUHS ? (1U << 24) : 0), 2)) break;
                    ocr = host.r32(0x10);
                    if (ocr & 0x80000000U) break;
                    IOSleep(30);
                }
                setProperty("GenesysSDHCOCR", ocr, 32);
                if (requestUHS && !(ocr & 0x80000000U)) uhsAttempted = true;
                if (requestUHS && (ocr & 0x81000000U) == 0x81000000U) {
                    uhsAttempted = true;
                    uhsVoltage = host.switchVoltage18();
                    setProperty("GenesysSDHCUHSStatus", uhsVoltage ? "Voltage18Verified" : "VoltageSwitchFailed");
                } else if (requestUHS) setProperty("GenesysSDHCUHSStatus", "CardUnsupported");
                if ((ocr & 0x80000000U) && (!uhsAttempted || uhsVoltage)) {
                    highCapacity = (ocr & 0x40000000U) != 0;
                    status = "CMD2Failed";
                    if (host.command(2, 0, 9)) {
                        const auto cid = host.longResponse();
                        cardCID = cid;
                        setProperty("GenesysSDHCCardManufacturerID", SDIdentification::field(cid, 127, 120), 8);
                        char product[6] = {};
                        for (unsigned i = 0; i < 5; ++i) {
                            const auto ch = SDIdentification::field(cid, 103 - i * 8, 96 - i * 8);
                            product[i] = ch >= 32 && ch <= 126 ? char(ch) : '?';
                        }
                        setProperty("GenesysSDHCCardProductName", product);
                        status = "CMD3Failed";
                        if (host.command(3, 0, 0x1a)) {
                            const uint32_t rca = host.r32(0x10) & 0xffff0000U;
                            cardRCA = rca;
                            status = "CMD9Failed";
                            if (rca && host.command(9, rca, 9)) {
                                const auto csd = host.longResponse();
                                cardWriteProtected = SDIdentification::field(csd, 13, 12) != 0;
                                const auto bytes = SDIdentification::capacity(csd);
                                setProperty("GenesysSDHCCardCSDStructure", SDIdentification::field(csd, 127, 126), 8);
                                if (bytes) {
                                    capacityBytes = bytes;
                                    setProperty("GenesysSDHCCardCapacityBytes", bytes, 64);
                                    status = "CardIdentified";
                                } else status = "UnsupportedCSD";
                            }
                        }
                    }
                }
            }
        }
    }
    setProperty("GenesysSDHCIdentificationStatus", status);
    if (readOnly && capacityBytes && highCapacity && cardRCA && capacityBytes / 512 <= 0x100000000ULL &&
        (timing != TimingAttempt::SDR50 || uhsVoltage)) {
        setProperty("GenesysSDHCReadOnlyStatus", "SelectionFailed");
        // Clear earlier attach events; subsequent events permanently invalidate media.
        host.w32(0x30, 0xc0);
        if (host.command(7, cardRCA, 0x1b) && !(host.r32(0x10) & 0xffffe008U)) {
            if (host.command(13, cardRCA, 0x1a) &&
                (host.r32(0x10) & 0xffffe108U) == 0x100 && ((host.r32(0x10) >> 9) & 0xf) == 4) {
                uint8_t first[512], second[512];
                setProperty("GenesysSDHCReadOnlyStatus", "SectorReadFailed");
                if (host.readSector(0, first) && host.readSector(0, second) && !memcmp(first, second, 512)) {
                    const bool requestedWrite = _allowWrites;
                    const bool requestedHighSpeed = _highSpeedRequested && !conventionalFallback;
                    const bool testFast = _fastRequested || requestedHighSpeed || uhsVoltage;
                    bool speedVerified = !testFast;
                    uint16_t activeDivisor = divisor;
                    if (testFast) {
                        setProperty("GenesysSDHCSpeedStatus", "FastClockVerificationFailed");
                        const uint16_t fastDivisor = SDIdentification::clockDivider(baseHz, 25000000);
                        if (host.changeClock(fastDivisor) && host.readSector(0, second) &&
                            !memcmp(first, second, 512) && host.readSector(0, second) &&
                            !memcmp(first, second, 512)) {
                            speedVerified = true;
                            activeDivisor = fastDivisor;
                            setProperty("GenesysSDHCSpeedStatus", "FastClockVerified");
                        }
                    } else setProperty("GenesysSDHCSpeedStatus", "LegacyClock");
                    // Optional 4-bit SD bus at default-speed signalling. Validate
                    // against the original one-bit reference before publishing.
                    if (speedVerified && _wideRequested) {
                        setProperty("GenesysSDHCBusWidthStatus", "VerificationFailed");
                        speedVerified = false;
                        if (host.command(55, cardRCA, 0x1a) && (host.r32(0x10) & 0x20) &&
                            !(host.r32(0x10) & 0xffffe008U) && host.command(6, 2, 0x1a) &&
                            !(host.r32(0x10) & 0xffffe008U)) {
                            host.w8(0x28, host.r8(0x28) | 2);
                            if (host.readSector(0, second) && !memcmp(first, second, 512) &&
                                host.readSector(0, second) && !memcmp(first, second, 512)) {
                                speedVerified = true;
                                setProperty("GenesysSDHCBusWidthStatus", "Verified4Bit");
                                setProperty("GenesysSDHCBusWidth", 4, 8);
                            }
                        }
                    } else setProperty("GenesysSDHCBusWidth", 1, 8);
                    setProperty("GenesysSDHCHighSpeedStatus", "DefaultSpeed");
                    if (speedVerified && uhsVoltage) {
                        uint8_t switchStatus[64] = {};
                        const char *uhsStage = "CMD6CheckFailed";
                        if (host.switchFunction(false, switchStatus, 0xf)) {
                            setProperty("GenesysSDHCUHSCardFunctions", switchStatus[13], 8);
                            setProperty("GenesysSDHCUHSBusyFunctions", switchStatus[29], 8);
                            uhsMode = SDIdentification::selectUHSSpeed(caps2, switchStatus, uhsCeiling);
                            uhsStage = uhsMode ? "CMD6SelectFailed" : "NoSupportedMode";
                        }
                        setProperty("GenesysSDHCUHSRequestedMode", uhsMode, 8);
                        speedVerified = uhsMode && host.switchFunction(true, switchStatus, uhsMode);
                        if (speedVerified) {
                            const auto selectedMode = switchStatus[16] & 0xf;
                            setProperty("GenesysSDHCUHSSelectedMode", selectedMode, 8);
                            uhsStage = "CardModeMismatch";
                            speedVerified = selectedMode == uhsMode;
                        }
                        if (speedVerified) {
                            uhsStage = "VendorRegisterReadFailed";
                            speedVerified = host.saveGL9750(_glSaved);
                        }
                        if (speedVerified) {
                            _glSavedValid = true;
                            uhsStage = "HostTimingFailed";
                            bool vendorModified = false;
                            const auto *clockFailure = host.configureGL9750Clock(uhsMode, vendorModified);
                            // Do not attempt to restore PLL registers that were never touched.
                            if (!vendorModified) _glSavedValid = false;
                            if (clockFailure) {
                                setProperty("GenesysSDHCUHSClockFailure", clockFailure);
                                setProperty("GenesysSDHCUHSFailureHostControl", host.r32(0x28) & 0xffU, 8);
                                setProperty("GenesysSDHCUHSFailureClockControl", host.r32(0x2c) & 0xffffU, 16);
                                setProperty("GenesysSDHCUHSFailureVendorPLL", host.r32(0x864), 32);
                                setProperty("GenesysSDHCUHSFailureVendorSSC", host.r32(0x86c), 32);
                            }
                            speedVerified = clockFailure == nullptr;
                            if (speedVerified && (uhsMode == 3 || (caps2 & (1U << 13)))) {
                                uhsStage = "TuningFailed";
                                speedVerified = host.tuneGL9750();
                            }
                            if (speedVerified) {
                                uhsStage = "SectorVerificationFailed";
                                speedVerified = host.readSector(0, second) && !memcmp(first, second, 512) &&
                                    host.readSector(0, second) && !memcmp(first, second, 512);
                            }
                        }
                        if (!speedVerified) {
                            setProperty("GenesysSDHCUHSLastFailure", uhsStage);
                            setProperty("GenesysSDHCUHSFailureInterrupt", host.r32(0x30), 32);
                            setProperty("GenesysSDHCUHSFailureHostControl2", host.r32(0x3c) >> 16, 16);
                            IOLog("GenesysSDHC: UHS-I mode %u: %s\n", static_cast<unsigned>(uhsMode), uhsStage);
                        }
                        setProperty("GenesysSDHCUHSStatus", speedVerified ? (uhsMode == 3 ? "VerifiedSDR104" : "VerifiedSDR50") : "UHSVerificationFailed");
                    } else if (speedVerified && requestedHighSpeed && (caps & (1U << 21)) && baseHz > 25000000) {
                        uint8_t switchStatus[64] = {};
                        // Check the SD card's function support at the current safe clock before switching.
                        if (!host.switchFunction(false, switchStatus)) {
                            speedVerified = host.resetLines(6) && host.readSector(0, second) && !memcmp(first, second, 512);
                            setProperty("GenesysSDHCHighSpeedStatus", "CheckFailed");
                        } else if (!SDIdentification::highSpeedSupported(switchStatus)) {
                            setProperty("GenesysSDHCHighSpeedStatus", "CardUnsupportedOrBusy");
                        } else if (!host.switchFunction(true, switchStatus) || !SDIdentification::highSpeedSelected(switchStatus)) {
                            // A failed switch can leave the card timing uncertain; do not publish it.
                            speedVerified = false;
                            setProperty("GenesysSDHCHighSpeedStatus", "SwitchFailed");
                        } else {
                            const auto highDivisor = SDIdentification::clockDivider(baseHz, 50000000);
                            // Conventional 50 MHz uses the standard divider, as
                            // in the previously working 0.7.1 configuration.
                            host.w8(0x28, host.r8(0x28) | 4);
                            const bool clockChanged = (host.r8(0x28) & 4) && host.changeClock(highDivisor);
                            speedVerified = clockChanged &&
                                host.readSector(0, second) && !memcmp(first, second, 512) &&
                                host.readSector(0, second) && !memcmp(first, second, 512);
                            if (speedVerified) activeDivisor = highDivisor;
                            setProperty("GenesysSDHCHighSpeedStatus", speedVerified ? "VerifiedHighSpeed" : "VerificationFailed");
                        }
                    } else if (requestedHighSpeed) setProperty("GenesysSDHCHighSpeedStatus", "HostUnsupported");
                    setProperty("GenesysSDHCClockHz", speedVerified && uhsMode ? (uhsMode == 3 ? 205000000U : 100000000U) : SDIdentification::clockFrequency(baseHz, activeDivisor), 32);
                    setProperty("GenesysSDHCSignalVoltageMv", uhsVoltage ? 1800U : 3300U, 32);
                    const bool multiRequested = _multiRequested && _transferBuffer && _verifyBuffer;
                    bool multiVerified = false;
                    if (speedVerified && multiRequested && capacityBytes >= 1024) {
                        uint8_t expected[1024], measured[1024];
                        memcpy(expected, first, 512);
                        setProperty("GenesysSDHCMultiStatus", "VerificationFailed");
                        if (host.readSector(1, expected + 512) && host.transferMulti(0, 2, measured, false, cardRCA) &&
                            !memcmp(expected, measured, sizeof(expected))) {
                            multiVerified = true;
                            setProperty("GenesysSDHCMultiStatus", "Verified");
                        } else {
                            speedVerified = conventionalFallback && host.resetLines(6) &&
                                !(host.r32(0x24) & 3) && host.readSector(0, second) && !memcmp(first, second, 512);
                            if (speedVerified) setProperty("GenesysSDHCMultiStatus", "SingleBlockFallback");
                        }
                    } else setProperty("GenesysSDHCMultiStatus", "SingleBlock");
                    bool dmaVerified = false;
                    _admaEnabled = false;
                    if (speedVerified && multiVerified && _dmaAddress && vendorAccess) {
                        // Try ADMA2 first, then SDMA only after a verified idle PIO path.
                        for (unsigned attempt = conventionalFallback ? 1 : 0; attempt < 2 && !dmaVerified && speedVerified; ++attempt) {
                            const bool adma = attempt == 0;
                            if (adma ? (!_admaBlocks || !(caps & (1U << 19))) : (!_sdmaBlocks || !(caps & (1U << 22)))) continue;
                            if (_deviceID == GenesysDiagnostics::Device) {
                                if (map->getLength() < 0x880) break;
                                if (!_glSavedValid) _glSavedValid = host.saveGL9750(_glSaved);
                                if (!_glSavedValid || !host.configureGL9750DMA()) break;
                            }
                            _admaEnabled = adma;
                            _dmaBlocks = adma ? _admaBlocks : _sdmaBlocks;
                            const UInt16 testBlocks = adma && _dmaBlocks > 128 && capacityBytes >= 130 * 512 ? 130 : 2;
                            const size_t length = testBlocks * 512;
                            if (!host.transferPIO(0, testBlocks, _transferBuffer, false, cardRCA)) { speedVerified = false; break; }
                            dmaVerified = transferDMA(pci, reinterpret_cast<volatile void *>(map->getVirtualAddress()),
                                0, testBlocks, _verifyBuffer, false, cardRCA, _transferBuffer) && !memcmp(_transferBuffer, _verifyBuffer, length);
                            if (!dmaVerified) {
                                if (adma) _admaBlocks = 0;
                                speedVerified = !__atomic_load_n(&_dmaRecoveryFailed, __ATOMIC_ACQUIRE) &&
                                    !(pci->configRead16(kIOPCIConfigCommand) & kIOPCICommandBusMaster) &&
                                    host.readSector(0, second) && !memcmp(first, second, 512);
                                _admaEnabled = false;
                            }
                        }
                        if (!__atomic_load_n(&_dmaRecoveryFailed, __ATOMIC_ACQUIRE))
                            setProperty("GenesysSDHCDMAStatus", dmaVerified ? (_admaEnabled ? "VerifiedADMA2" : "VerifiedSDMA") : "PIOFallback");
                        if (dmaVerified) setProperty("GenesysSDHCDMAMaxBlocks", _dmaBlocks, 16);
                    } else if (_dmaBuffer && vendorAccess) setProperty("GenesysSDHCDMAStatus", "PIOFallback");
                    if (!speedVerified) {
                        setProperty("GenesysSDHCReadOnlyStatus", "FastClockVerificationFailed");
                    } else {
                    setProperty("GenesysSDHCReadOnlyStatus", "PublishFailed");
                    if (_readLock) {
                        IOLockLock(_readLock);
                        const bool writable = requestedWrite && !cardWriteProtected && (host.r32(0x24) & (1U << 19));
                        if (resume) {
                            if (_resumePending && _mediaValid && !_explicitEject &&
                                SDIdentification::sameCard(cardCID, _cardCID) &&
                                _blocks == capacityBytes / 512 && _writeEnabled == writable &&
                                _multiEnabled == multiVerified) {
                                if (_readMap) _readMap->release();
                                _readMap = map; _readPCI = pci; _cardRCA = cardRCA;
                                _dmaEnabled = dmaVerified;
                                _uhsActive = uhsMode != 0; _uhsMode = uhsMode;
                                _retuneDeadline = IdentificationHost::deadlineMS(8000);
                                _resumePending = false;
                                IOLockWakeup(_readLock, &_resumePending, false);
                                setProperty("GenesysSDHCReadOnlyStatus", "StoragePublished");
                                if (conventionalFallback || timing != TimingAttempt::BestUHS)
                                    setProperty("GenesysSDHCUHSFallbackStatus", uhsMode ? "VerifiedSDR50" : dmaVerified ? "VerifiedSDMA" : "VerifiedPIO");
                                setProperty("GenesysSDHCLifecycleStatus", "WakeMediaRestored");
                                setProperty("GenesysSDHCWakeStatus", "Restored");
                                IOLockUnlock(_readLock);
                                return AttemptResult::Finished;
                            }
                            _resumePending = false; _mediaValid = false;
                            IOLockWakeup(_readLock, &_resumePending, false);
                            _waitForRemoval = _explicitEject;
                            IOLockUnlock(_readLock);
                            setProperty("GenesysSDHCLifecycleStatus", "WakeMediaChanged");
                            setProperty("GenesysSDHCWakeStatus", "CardChangedOrEjected");
                        } else {
                        ++_generation;
                        _cardCID = cardCID;
                        _readMap = map; _readPCI = pci; _blocks = capacityBytes / 512;
                        _savedStatusEnable = oldStatusEnable; _savedSignalEnable = oldSignalEnable;
                        _mediaValid = true;
                        _waitForRemoval = true;
                        _cardRCA = cardRCA;
                        _multiEnabled = multiVerified;
                        _dmaEnabled = dmaVerified;
                        _uhsActive = uhsMode != 0; _uhsMode = uhsMode;
                        _retuneDeadline = IdentificationHost::deadlineMS(8000);
                        _maxBlocks = dmaVerified ? _dmaBlocks : multiVerified ? SDIdentification::MaxPIOBlocks : 32;
                        setProperty("GenesysSDHCMaxTransferBlocks", _maxBlocks, 64);
                        _writeEnabled = writable;
                        setProperty("GenesysSDHCWriteEnabled", _writeEnabled);
                        IOLockUnlock(_readLock);
                        auto *child = new GenesysReadOnlyStorage;
                        if (child && child->init(nullptr)) {
                            if (child->attach(this)) {
                                if (child->start(this)) {
                                    _storage = child;
                                    setProperty("GenesysSDHCReadOnlyStatus", "StoragePublished");
                                    if (conventionalFallback || timing != TimingAttempt::BestUHS)
                                        setProperty("GenesysSDHCUHSFallbackStatus", uhsMode ? "VerifiedSDR50" : dmaVerified ? "VerifiedSDMA" : "VerifiedPIO");
                                    setProperty("GenesysSDHCLastCommand", host.lastCommand, 8);
                                    setProperty("GenesysSDHCLastInterrupt", host.lastInterrupt, 32);
                                    setProperty("GenesysSDHCSectorZeroVerified", true);
                                    child->registerService();
                                    return AttemptResult::Finished; // Keep power and mapping for media I/O.
                                }
                                child->detach(this);
                            }
                        }
                        if (child) child->release();
                        IOLockLock(_readLock);
                        _readMap = nullptr; _readPCI = nullptr; _mediaValid = false; _blocks = 0; _writeEnabled = false;
                        IOLockUnlock(_readLock);
                        }
                    }
                    }
                }
            }
        }
    } else if (readOnly) setProperty("GenesysSDHCReadOnlyStatus", "UnsupportedOrUnidentifiedCard");
    setProperty("GenesysSDHCLastCommand", host.lastCommand, 8);
    setProperty("GenesysSDHCLastInterrupt", host.lastInterrupt, 32);
    // Always stop clocks and card power, even on a failed command. No disk exposed.
    const bool linesIdle = host.resetLines(6) && !(host.r32(0x24) & 3);
    host.w16(0x2c, 0);
    host.w8(0x29, 0);
    host.w16(0x3e, 0);
    if (_glSavedValid && host.restoreGL9750(_glSaved)) _glSavedValid = false;
    const bool failedUHS = uhsAttempted || timing == TimingAttempt::SDR50;
    if (failedUHS && (!linesIdle || _glSavedValid))
        setProperty("GenesysSDHCUHSFallbackStatus", linesIdle ? "VendorRestoreFailed" : "HostResetFailed");
    host.w32(0x30, 0xffff0001U);
    host.w32(0x34, oldStatusEnable);
    host.w32(0x38, oldSignalEnable);
    map->release();
    IOLog("GenesysSDHC: identification %s\n", status);
    // Timing or voltage failure requires a complete power cycle before trying
    // another mode. Never reuse a changed/ejected card's mounted generation.
    if (failedUHS && linesIdle && !_glSavedValid &&
        !__atomic_load_n(&_dmaRecoveryFailed, __ATOMIC_ACQUIRE)) {
        return uhsVoltage && uhsMode == 3 ? AttemptResult::RetrySDR50 : AttemptResult::RetryConventional;
    }
    return AttemptResult::Finished;
}

static bool pciReady(IOPCIDevice *pci) {
    if (!pci || !GenesysDiagnostics::pciMemoryEnabled(pci->configRead16(kIOPCIConfigCommand))) return false;
    UInt8 pm = 0;
    return pci->findPCICapability(kIOPCIPowerManagementCapability, &pm) &&
        GenesysDiagnostics::validPowerCapabilityOffset(pm) && GenesysDiagnostics::pciPowerD0(pci->configRead16(pm + 4));
}

bool GenesysSDHC::retuneIfNeeded() {
    if (!_uhsActive || !_readMap || !pciReady(_readPCI)) return !_uhsActive;
    IdentificationHost host(reinterpret_cast<volatile void *>(_readMap->getVirtualAddress()));
    if (_uhsMode != 3 && !(host.r32(0x44) & (1U << 13))) return true;
    if (mach_absolute_time() < _retuneDeadline && !(host.r32(0x30) & 0x1000)) return true;
    // Serialize tuning with all I/O. Never retune during an active write.
    uint8_t first[512], second[512];
    const bool ok = host.tuneGL9750() && host.readSector(0, first) && host.readSector(0, second) && !memcmp(first, second, 512);
    setProperty("GenesysSDHCRetuneStatus", ok ? "Verified" : "Failed");
    _retuneDeadline = IdentificationHost::deadlineMS(8000);
    return ok;
}

bool GenesysSDHC::waitForResume() {
    const auto deadline = IdentificationHost::deadlineMS(4000);
    while (_resumePending && !_sleeping) {
        if (mach_absolute_time() >= deadline || IOLockSleepDeadline(_readLock, &_resumePending, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) break;
    }
    return !_sleeping && !_resumePending;
}

bool GenesysSDHC::mediaAvailable(UInt64 generation) {
    if (!_readLock) return false;
    IOLockLock(_readLock);
    if (generation != _generation) { IOLockUnlock(_readLock); return false; }
    if (_mediaValid && !_sleeping && !_resumePending && pciReady(_readPCI)) {
        IdentificationHost h(reinterpret_cast<volatile void *>(_readMap->getVirtualAddress()));
        const auto presence = GenesysDiagnostics::decodePresence(h.r32(0x24));
        if (presence != GenesysDiagnostics::CardPresence::Unknown) _mediaValid = h.unchanged();
    }
    const bool valid = _mediaValid;
    IOLockUnlock(_readLock);
    return valid;
}

IOReturn GenesysSDHC::readBlocks(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, UInt64 &actual, UInt64 generation) {
    actual = 0;
    if (!_readLock || !buffer || buffer->getDirection() != kIODirectionIn) return kIOReturnBadArgument;
    const auto prepared = buffer->prepare(kIODirectionIn);
    if (prepared != kIOReturnSuccess) return prepared;
    IOLockLock(_readLock);
    IOReturn result = kIOReturnNotReady;
    if (!waitForResume()) { IOLockUnlock(_readLock); buffer->complete(kIODirectionIn); return kIOReturnBusy; }
    if (generation != _generation || count > maxTransferBlocks() || !SDIdentification::validReadRange(block, count, _blocks, buffer->getLength())) {
        IOLockUnlock(_readLock); buffer->complete(kIODirectionIn); return kIOReturnNotReady;
    }
    if (_mediaValid && pciReady(_readPCI)) {
        if (!retuneIfNeeded()) { _mediaValid = false; IOLockUnlock(_readLock); buffer->complete(kIODirectionIn); return kIOReturnIOError; }
        IdentificationHost h(reinterpret_cast<volatile void *>(_readMap->getVirtualAddress()));
        if (_dmaEnabled || (_multiEnabled && count > 1)) {
            const size_t n = static_cast<size_t>(count * 512);
            auto *data = _transferBuffer;
            result = kIOReturnNoMemory;
            if (data) {
                bool ok = _dmaEnabled ? transferDMA(_readPCI, reinterpret_cast<volatile void *>(_readMap->getVirtualAddress()),
                    static_cast<uint32_t>(block), static_cast<uint16_t>(count), data, false, _cardRCA) :
                    h.transferPIO(static_cast<uint32_t>(block), static_cast<uint16_t>(count), data, false, _cardRCA);
                if (!ok && _dmaEnabled) {
                    const bool wasADMA = _admaEnabled;
                    _admaEnabled = false;
                    if (wasADMA) _admaBlocks = 0;
                    // Only retry reads after the controller is idle and bus mastering is off.
                    if (!__atomic_load_n(&_dmaRecoveryFailed, __ATOMIC_ACQUIRE) &&
                        pciReady(_readPCI) && !(_readPCI->configRead16(kIOPCIConfigCommand) & kIOPCICommandBusMaster) &&
                        h.unchanged() && h.command(13, _cardRCA, 0x1a) && (h.r32(0x10) & 0xffffe108U) == 0x100 &&
                        ((h.r32(0x10) >> 9) & 0xf) == 4) {
                        if (wasADMA && _sdmaBlocks && (h.r32(0x40) & (1U << 22))) {
                            _dmaBlocks = _sdmaBlocks;
                            ok = transferDMA(_readPCI, reinterpret_cast<volatile void *>(_readMap->getVirtualAddress()),
                                static_cast<uint32_t>(block), static_cast<uint16_t>(count), data, false, _cardRCA);
                            if (ok) setProperty("GenesysSDHCDMAStatus", "SDMAFallback");
                        }
                        if (!ok && !__atomic_load_n(&_dmaRecoveryFailed, __ATOMIC_ACQUIRE) &&
                            pciReady(_readPCI) && !(_readPCI->configRead16(kIOPCIConfigCommand) & kIOPCICommandBusMaster) &&
                            h.unchanged() && h.command(13, _cardRCA, 0x1a) && (h.r32(0x10) & 0xffffe108U) == 0x100 &&
                            ((h.r32(0x10) >> 9) & 0xf) == 4) {
                            _dmaEnabled = false;
                            ok = h.transferPIO(static_cast<uint32_t>(block), static_cast<uint16_t>(count), data, false, _cardRCA);
                            if (ok) setProperty("GenesysSDHCDMAStatus", "PIOFallback");
                        }
                    }
                    if (!ok) {
                        _dmaEnabled = false;
                        _dmaAddress = 0;
                        if (!__atomic_load_n(&_dmaRecoveryFailed, __ATOMIC_ACQUIRE))
                            setProperty("GenesysSDHCDMAStatus", "TransferFailed");
                    }
                }
                if (!ok) {
                    _mediaValid = false; result = kIOReturnIOError;
                } else if (buffer->writeBytes(0, data, n) != n) result = kIOReturnVMError;
                else { actual = n; result = kIOReturnSuccess; }
            }
        } else {
        uint8_t sector[512];
        result = kIOReturnSuccess;
        const auto deadline = IdentificationHost::deadlineMS(2500);
        for (UInt64 i = 0; i < count; ++i) {
            if (mach_absolute_time() >= deadline || !pciReady(_readPCI) || !h.readSector(static_cast<uint32_t>(block+i), sector)) {
                _mediaValid = false; result = kIOReturnIOError; break;
            }
            if (buffer->writeBytes(actual, sector, 512) != 512) { result = kIOReturnVMError; break; }
            actual += 512;
        }
        }
    }
    IOLockUnlock(_readLock);
    buffer->complete(kIODirectionIn);
    return result;
}

bool GenesysSDHC::mediaWritable(UInt64 generation) {
    if (!_readLock) return false;
    IOLockLock(_readLock);
    bool writable = false;
    if (generation == _generation && _writeEnabled && _mediaValid && (_sleeping || _resumePending)) writable = true;
    else if (generation == _generation && _writeEnabled && _mediaValid && pciReady(_readPCI)) {
        IdentificationHost h(reinterpret_cast<volatile void *>(_readMap->getVirtualAddress()));
        writable = h.unchanged() && (h.r32(0x24) & (1U << 19));
    }
    IOLockUnlock(_readLock);
    return writable;
}

IOReturn GenesysSDHC::writeBlocks(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, UInt64 &actual, UInt64 generation) {
    actual = 0;
    if (!_readLock || !buffer || buffer->getDirection() != kIODirectionOut) return kIOReturnNotWritable;
    const auto prepared = buffer->prepare(kIODirectionOut);
    if (prepared != kIOReturnSuccess) return prepared;
    IOLockLock(_readLock);
    IOReturn result = kIOReturnNotReady;
    if (!waitForResume()) { IOLockUnlock(_readLock); buffer->complete(kIODirectionOut); return kIOReturnBusy; }
    if (generation != _generation || !_writeEnabled || count > maxTransferBlocks() || !SDIdentification::validReadRange(block, count, _blocks, buffer->getLength())) {
        IOLockUnlock(_readLock); buffer->complete(kIODirectionOut); return kIOReturnNotWritable;
    }
    if (_mediaValid && _writeEnabled && pciReady(_readPCI)) {
        if (!retuneIfNeeded()) { _mediaValid = false; IOLockUnlock(_readLock); buffer->complete(kIODirectionOut); return kIOReturnIOError; }
        IdentificationHost h(reinterpret_cast<volatile void *>(_readMap->getVirtualAddress()));
        if (_dmaEnabled || (_multiEnabled && count > 1)) {
            const size_t n = static_cast<size_t>(count * 512);
            auto *data = _transferBuffer;
            auto *verify = _verifyBuffer;
            result = kIOReturnNoMemory;
            if (data && verify) {
                if (buffer->readBytes(0, data, n) != n) result = kIOReturnVMError;
                else if (!(_dmaEnabled ? transferDMA(_readPCI, reinterpret_cast<volatile void *>(_readMap->getVirtualAddress()),
                            static_cast<uint32_t>(block), static_cast<uint16_t>(count), data, true, _cardRCA) :
                            h.transferPIO(static_cast<uint32_t>(block), static_cast<uint16_t>(count), data, true, _cardRCA)) ||
                         !(_dmaEnabled ? transferDMA(_readPCI, reinterpret_cast<volatile void *>(_readMap->getVirtualAddress()),
                            static_cast<uint32_t>(block), static_cast<uint16_t>(count), verify, false, _cardRCA, data) :
                            h.transferPIO(static_cast<uint32_t>(block), static_cast<uint16_t>(count), verify, false, _cardRCA)) ||
                         memcmp(data, verify, n)) {
                    if (_dmaEnabled) {
                        _dmaEnabled = false;
                        _admaEnabled = false;
                        _dmaAddress = 0;
                        if (!__atomic_load_n(&_dmaRecoveryFailed, __ATOMIC_ACQUIRE))
                            setProperty("GenesysSDHCDMAStatus", "TransferFailed");
                    }
                    _mediaValid = false; result = kIOReturnIOError;
                }
                else { actual = n; result = kIOReturnSuccess; }
            }
        } else {
        uint8_t sector[512], verify[512];
        result = kIOReturnSuccess;
        const auto deadline = IdentificationHost::deadlineMS(5000);
        for (UInt64 i = 0; i < count; ++i) {
            if (buffer->readBytes(actual, sector, 512) != 512) { result = kIOReturnVMError; break; }
            const auto lba = static_cast<uint32_t>(block+i);
            if (mach_absolute_time() >= deadline || !pciReady(_readPCI) || !h.writeSector(lba, sector, _cardRCA) ||
                !h.readSector(lba, verify) || memcmp(sector, verify, 512)) {
                _mediaValid = false; result = kIOReturnIOError; break;
            }
            actual += 512;
        }
        }
    }
    IOLockUnlock(_readLock);
    buffer->complete(kIODirectionOut);
    return result;
}

void GenesysSDHC::ejectReadOnlyMedia(UInt64 generation) {
    if (!_readLock) return;
    IOLockLock(_readLock);
    if (generation != _generation) { IOLockUnlock(_readLock); return; }
    const bool suspended = _sleeping || _resumePending;
    _mediaValid = false;
    _resumePending = false;
    IOLockWakeup(_readLock, &_resumePending, false);
    _explicitEject = true;
    if (!suspended && pciReady(_readPCI)) {
        IdentificationHost h(reinterpret_cast<volatile void *>(_readMap->getVirtualAddress()));
        h.w16(0x2c, 0); h.w8(0x29, 0);
        h.w16(0x3e, 0);
        if (_glSavedValid && h.restoreGL9750(_glSaved)) _glSavedValid = false;
    }
    IOLockUnlock(_readLock);
}

void GenesysSDHC::systemWillShutdown(IOOptionBits specifier) {
    if (_lifecycleLock) {
        IOLockLock(_lifecycleLock);
        _shuttingDown = true;
        shutdownReadOnly();
        IOLockUnlock(_lifecycleLock);
    }
    super::systemWillShutdown(specifier);
}

void GenesysSDHC::shutdownReadOnly() {
    if (!_readLock) return;
    IOLockLock(_readLock);
    _mediaValid = false;
    _resumePending = false;
    IOLockWakeup(_readLock, &_resumePending, false);
    ++_generation;
    if (!_sleeping && pciReady(_readPCI)) {
        IdentificationHost h(reinterpret_cast<volatile void *>(_readMap->getVirtualAddress()));
        if (_dmaAddress || _dmaCommand) _readPCI->setBusMasterEnable(false);
        h.w16(0x2c, 0); h.w8(0x29, 0);
        h.w16(0x3e, 0);
        if (_glSavedValid && h.restoreGL9750(_glSaved)) _glSavedValid = false;
        h.resetLines(6);
        h.w32(0x34, _savedStatusEnable); h.w32(0x38, _savedSignalEnable);
    }
    if (_readMap) _readMap->release();
    _readMap = nullptr; _readPCI = nullptr;
    _blocks = 0; _writeEnabled = false;
    _dmaEnabled = false;
    _admaEnabled = false;
    _uhsActive = false; _uhsMode = 0;
    setProperty("GenesysSDHCWriteEnabled", false);
    setProperty("GenesysSDHCReadOnlyStatus", "MediaUnavailable");
    removeProperty("GenesysSDHCCardCapacityBytes");
    removeProperty("GenesysSDHCCardProductName");
    removeProperty("GenesysSDHCCardManufacturerID");
    removeProperty("GenesysSDHCCardCSDStructure");
    removeProperty("GenesysSDHCOCR");
    setProperty("GenesysSDHCIdentificationStatus", "NoMedia");
    IOLockUnlock(_readLock);
}

void GenesysSDHC::pollAction(OSObject *owner, IOTimerEventSource *timer) {
    auto *self = OSDynamicCast(GenesysSDHC, owner);
    if (self) { self->pollMedia(); timer->setTimeoutMS(1000); }
}

GenesysDiagnostics::CardPresence GenesysSDHC::physicalCardPresence() {
    using GenesysDiagnostics::CardPresence;
    if (!pciReady(_controller)) return CardPresence::Unknown;
    auto *map = _controller->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapReadOnly | kIOMapInhibitCache);
    if (!map) return CardPresence::Unknown;
    auto present = CardPresence::Unknown;
    if (map->getVirtualAddress() && map->getLength() >= GenesysDiagnostics::RequiredBarLength) {
        IdentificationHost h(reinterpret_cast<volatile void *>(map->getVirtualAddress()));
        present = GenesysDiagnostics::decodePresence(h.r32(0x24));
    }
    map->release(); return present;
}

void GenesysSDHC::pollMedia() {
    using GenesysDiagnostics::CardPresence;
    IOLockLock(_lifecycleLock);
    if (_sleeping || _shuttingDown) { IOLockUnlock(_lifecycleLock); return; }
    const auto presence = physicalCardPresence();
    IOLockLock(_readLock);
    const bool resume = _resumePending;
    IOLockUnlock(_readLock);
    if (resume) {
        if (presence == CardPresence::Present) identifyCard(_controller, true, true);
        IOLockLock(_readLock);
        if (_resumePending && (++_reinitAttempts >= 3 || presence == CardPresence::Absent)) {
            _resumePending = false; _mediaValid = false;
            IOLockWakeup(_readLock, &_resumePending, false);
            _waitForRemoval = presence != CardPresence::Absent;
            setProperty("GenesysSDHCLifecycleStatus", "WakeRecoveryFailed");
            setProperty("GenesysSDHCWakeStatus", "RecoveryFailed");
        }
        const bool pending = _resumePending;
        IOLockUnlock(_readLock);
        if (pending) { IOLockUnlock(_lifecycleLock); return; }
    }
    if (presence == CardPresence::Absent) {
        _waitForRemoval = false; _reinitAttempts = 0;
        IOLockLock(_readLock); _explicitEject = false; IOLockUnlock(_readLock);
    }
    if (_storage && !mediaAvailable(_generation)) {
        // Invalidate the generation before notifying old clients. Do not wait
        // for a mounted filesystem to voluntarily close an absent device.
        auto *old = _storage;
        _storage = nullptr;
        shutdownReadOnly();
        setProperty("GenesysSDHCLifecycleStatus", "MediaRemoved");
        IOLockUnlock(_lifecycleLock);
        if (old->terminate(kIOServiceRequired)) old->release();
        else {
            IOLockLock(_lifecycleLock); _storage = old; IOLockUnlock(_lifecycleLock);
            setProperty("GenesysSDHCLifecycleStatus", "TerminationPending");
        }
        return;
    }
    if (!_storage && !_sleeping && presence == CardPresence::Present && !_waitForRemoval) {
        ++_reinitAttempts;
        identifyCard(_controller, true);
        setProperty("GenesysSDHCReinitAttempts", _reinitAttempts, 8);
        if (_storage) { _reinitAttempts = 0; setProperty("GenesysSDHCLifecycleStatus", "MediaReady"); }
        else if (_reinitAttempts >= 3) {
            _waitForRemoval = true;
            setProperty("GenesysSDHCLifecycleStatus", "ReinitializationFailed");
        } else setProperty("GenesysSDHCLifecycleStatus", "RetryPending");
    }
    IOLockUnlock(_lifecycleLock);
}

IOReturn GenesysSDHC::setPowerState(unsigned long state, IOService *) {
    if (!_readLock || !_lifecycleLock) return kIOPMAckImplied;
    IOLockLock(_lifecycleLock);
    if (_shuttingDown) {
        IOLockUnlock(_lifecycleLock);
        return kIOPMAckImplied;
    }
    IOLockLock(_readLock);
    if (state == 0) {
        _sleeping = true; _resumePending = _mediaValid && !_explicitEject;
        IOLockWakeup(_readLock, &_resumePending, false);
        if (_readMap && pciReady(_readPCI)) {
            IdentificationHost h(reinterpret_cast<volatile void *>(_readMap->getVirtualAddress()));
            if (_dmaAddress || _dmaCommand) _readPCI->setBusMasterEnable(false);
            h.w16(0x2c, 0); h.w8(0x29, 0);
            h.w16(0x3e, 0);
            if (_glSavedValid && h.restoreGL9750(_glSaved)) _glSavedValid = false;
        }
        setProperty("GenesysSDHCLifecycleStatus", "Sleeping");
        setProperty("GenesysSDHCWakeStatus", "Sleeping");
    } else if (_sleeping) {
        _sleeping = false; _waitForRemoval = _explicitEject || _resumePending; _reinitAttempts = 0;
        setProperty("GenesysSDHCLifecycleStatus", "WakeRescanPending");
        setProperty("GenesysSDHCWakeStatus", _resumePending ? "RescanPending" : "NoMountedMedia");
        if (_timer) _timer->setTimeoutMS(10);
    }
    IOLockUnlock(_readLock);
    IOLockUnlock(_lifecycleLock);
    return kIOPMAckImplied;
}
