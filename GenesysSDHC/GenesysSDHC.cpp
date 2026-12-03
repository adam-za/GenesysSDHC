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
    const bool requestedWrite = PE_parse_boot_argn("-genesyswrite", &identify, sizeof(identify));
    const bool forceReadOnly = PE_parse_boot_argn("-genesysreadonly", &identify, sizeof(identify));
    const bool permitExperimental = PE_parse_boot_argn("-genesysexperimental", &identify, sizeof(identify));
    _allowWrites = GenesysDiagnostics::writesAllowed(_deviceID, permitExperimental, requestedWrite, forceReadOnly);
    const bool readOnly = (requestedWrite || forceReadOnly) && (!_experimental || permitExperimental);
    _controller = pci;
    if (readOnly) {
        _readLock = IOLockAlloc();
        if (!_readLock) { super::stop(provider); return false; }
        _transferBuffer = static_cast<uint8_t *>(IOMalloc(SDIdentification::MaxBlocksPerTransfer * 512));
        _verifyBuffer = static_cast<uint8_t *>(IOMalloc(SDIdentification::MaxBlocksPerTransfer * 512));
        _lifecycle = PE_parse_boot_argn("-genesyslifecycle", &identify, sizeof(identify));
        if (PE_parse_boot_argn("-genesysdma", &identify, sizeof(identify))) setupDMA();
    }
    if (readOnly || ((!_experimental || permitExperimental) && PE_parse_boot_argn("-genesysidentify", &identify, sizeof(identify)))) {
        setProperty("GenesysSDHCMode", _allowWrites ? "ExperimentalWriteRequested" : readOnly ? "ReadOnly" : "IdentificationOnly");
        identifyCard(pci, readOnly);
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
    if (_dmaCommand) { _dmaCommand->clearMemoryDescriptor(); _dmaCommand->release(); }
    if (_dmaBuffer) _dmaBuffer->release();
    if (_transferBuffer) IOFree(_transferBuffer, SDIdentification::MaxBlocksPerTransfer * 512);
    if (_verifyBuffer) IOFree(_verifyBuffer, SDIdentification::MaxBlocksPerTransfer * 512);
    if (_readLock) IOLockFree(_readLock);
    if (_lifecycleLock) IOLockFree(_lifecycleLock);
    super::free();
}

namespace {
// Standard SDHCI command interface with bounded polling and no vendor writes.
class IdentificationHost {
    volatile void *regs;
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
    bool switchFunction(bool select, uint8_t *status) {
        if (!unchanged()) return false;
        const auto deadline = deadlineMS(1000);
        w32(0x30, 0xffff0023U);
        w16(0x04, 64); w16(0x06, 1); w16(0x0c, 0x10);
        if (!command(6, select ? 0x80fffff1U : 0x00fffff1U, 0x3a) || (r32(0x10) & 0xffffe008U)) return false;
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
    bool transferSDMA(uint32_t lba, uint16_t count, uint32_t address, bool write, uint32_t rca) {
        if (!count || !SDIdentification::validSDMAWindow(address, uint64_t(count) * 512) || !unchanged() ||
            (write && !(r32(0x24) & (1U << 19)))) return false;
        const auto deadline = deadlineMS(2000);
        w8(0x28, r8(0x28) & ~0x18U); // standard SDMA selection
        w32(0x30, 0xffff003bU);
        w32(0x00, address);
        w16(0x04, 0x7200); // 512 KiB SDMA boundary, 512-byte blocks
        w16(0x06, count);
        w16(0x0c, (count > 1 ? 0x27 : 0x03) | (write ? 0 : 0x10));
        if (!command(write ? (count > 1 ? 25 : 24) : (count > 1 ? 18 : 17), lba, 0x3a) ||
            (r32(0x10) & 0xffffe008U)) return false;
        for (unsigned i = 0; i < 2000; ++i) {
            if (mach_absolute_time() >= deadline || !unchanged()) return false;
            const auto irq = r32(0x30);
            if (irq & 0xffff8000U) return false;
            if (irq & 2) {
                w32(0x30, 2 | (irq & 8));
                return command(13, rca, 0x1a) && (r32(0x10) & 0xffffe108U) == 0x100 &&
                       ((r32(0x10) >> 9) & 0xf) == 4;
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
    setProperty("GenesysSDHCDMAStatus", "PIOFallback");
    const UInt64 candidates[] = {SDIdentification::MaxBlocksPerTransfer, SDIdentification::MaxPIOBlocks};
    for (auto blocks : candidates) {
        const UInt64 size = blocks * 512;
        _dmaBuffer = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryPhysicallyContiguous, size, 4096);
        if (!_dmaBuffer) continue;
        _dmaCommand = IODMACommand::withSpecification(kIODMACommandOutputHost64, 32, size, IODMACommand::kMapped, size, 4);
        if (_dmaCommand && _dmaCommand->setMemoryDescriptor(_dmaBuffer) == kIOReturnSuccess) {
            IODMACommand::Segment64 segment{};
            UInt64 offset = 0; UInt32 segments = 1;
            if (_dmaCommand->gen64IOVMSegments(&offset, &segment, &segments) == kIOReturnSuccess && segments == 1) {
                const auto available = SDIdentification::sdmaWindowBlocks(segment.fIOVMAddr, segment.fLength < size ? segment.fLength : size);
                if (available >= SDIdentification::MaxPIOBlocks) {
                    _dmaBlocks = static_cast<UInt16>(available);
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

static bool pciReady(IOPCIDevice *pci);

bool GenesysSDHC::transferDMA(IOPCIDevice *pci, volatile void *registers, UInt32 block, UInt16 count, uint8_t *bytes, bool write, UInt32 rca, const uint8_t *expected) {
    if (!_dmaAddress || !pci || !bytes || !count || count > _dmaBlocks) return false;
    IdentificationHost host(registers);
    if (!pciReady(pci) || !host.unchanged() || !(host.r32(0x40) & (1U << 22))) return false;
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
    pci->setBusMasterEnable(true);
    bool ok = pciReady(pci) && (pci->configRead16(kIOPCIConfigCommand) & kIOPCICommandBusMaster) &&
        host.transferSDMA(block, count, _dmaAddress, write, rca);
    // Stop the DMA engine before exposing the buffer or allowing another transfer.
    pci->setBusMasterEnable(false);
    if (pci->configRead16(kIOPCIConfigCommand) & kIOPCICommandBusMaster) ok = false;
    if (!ok && pciReady(pci)) host.resetLines(6);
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
    char *getRevisionString() APPLE_KEXT_OVERRIDE { return const_cast<char *>("0.7.1"); }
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
    using namespace GenesysDiagnostics;
    setProperty("GenesysSDHCIdentificationStatus", "PreflightFailed");
    if (!pciMemoryEnabled(pci->configRead16(kIOPCIConfigCommand))) return;
    UInt8 pm = 0;
    if (!pci->findPCICapability(kIOPCIPowerManagementCapability, &pm) ||
        !validPowerCapabilityOffset(pm) || !pciPowerD0(pci->configRead16(pm + PowerControlStatusOffset))) return;
    if (!usableMemoryBar(pci->configRead32(kIOPCIConfigBaseAddress0))) return;
    IOMemoryMap *map = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapInhibitCache);
    if (!map) return;
    if (!map->getVirtualAddress() || map->getLength() < RequiredBarLength) { map->release(); return; }
    IdentificationHost host(reinterpret_cast<volatile void *>(map->getVirtualAddress()));
    if (!host.present()) {
        setProperty("GenesysSDHCIdentificationStatus", "NoStableCard");
        map->release(); return;
    }
    const auto caps = host.r32(0x40);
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
        map->release(); return;
    }
    // Own only this controller while identifying; no interrupts are delivered.
    const uint32_t oldStatusEnable = host.r32(0x34), oldSignalEnable = host.r32(0x38);
    host.w32(0x38, 0);
    host.w32(0x34, readOnly ? 0xffff00fbU : 0xffff0001U);
    host.w16(0x2c, 0);
    host.w8(0x29, 0);
    IOSleep(20);
    // Ejection/reinsertion can leave command/data inhibit bits set. Reset
    // these circuits only, not the entire GL9750 or vendor configuration.
    if (!host.resetLines(6) || (host.r32(0x24) & 3)) {
        setProperty("GenesysSDHCIdentificationStatus", "HostInhibitResetFailed");
        setProperty("GenesysSDHCReinitAfterReset", host.r32(0x24), 32);
        host.w32(0x34, oldStatusEnable); host.w32(0x38, oldSignalEnable);
        map->release(); return;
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
        status = "CMD0Failed";
        if (host.command(0, 0, 0)) {
            status = "CMD8Failed";
            // This first pass intentionally supports SD v2+ cards only.
            if (host.command(8, 0x1aa, 0x1a) && (host.r32(0x10) & 0xfff) == 0x1aa) {
                status = "ACMD41NotReady";
                uint32_t ocr = 0;
                for (unsigned attempt = 0; attempt < 30; ++attempt) {
                    if (!host.command(55, 0, 0x1a) || !host.command(41, 0x40ff8000, 2)) break;
                    ocr = host.r32(0x10);
                    if (ocr & 0x80000000U) break;
                    IOSleep(30);
                }
                setProperty("GenesysSDHCOCR", ocr, 32);
                if (ocr & 0x80000000U) {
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
    if (readOnly && capacityBytes && highCapacity && cardRCA && capacityBytes / 512 <= 0x100000000ULL) {
        setProperty("GenesysSDHCReadOnlyStatus", "SelectionFailed");
        // Clear earlier attach events; subsequent events permanently invalidate media.
        host.w32(0x30, 0xc0);
        if (host.command(7, cardRCA, 0x1b) && !(host.r32(0x10) & 0xffffe008U)) {
            if (host.command(13, cardRCA, 0x1a) &&
                (host.r32(0x10) & 0xffffe108U) == 0x100 && ((host.r32(0x10) >> 9) & 0xf) == 4) {
                uint8_t first[512], second[512];
                setProperty("GenesysSDHCReadOnlyStatus", "SectorReadFailed");
                if (host.readSector(0, first) && host.readSector(0, second) && !memcmp(first, second, 512)) {
                    int fast = 0;
                    const bool requestedWrite = _allowWrites;
                    const bool requestedHighSpeed = PE_parse_boot_argn("-genesyshighspeed", &fast, sizeof(fast));
                    const bool testFast = requestedHighSpeed || requestedWrite || PE_parse_boot_argn("-genesysfast", &fast, sizeof(fast));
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
                    int wide = 0;
                    if (speedVerified && PE_parse_boot_argn("-genesys4bit", &wide, sizeof(wide))) {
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
                    if (speedVerified && requestedHighSpeed && (caps & (1U << 21)) && baseHz > 25000000) {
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
                            host.w8(0x28, host.r8(0x28) | 4);
                            const auto highDivisor = SDIdentification::clockDivider(baseHz, 50000000);
                            speedVerified = (host.r8(0x28) & 4) && host.changeClock(highDivisor) &&
                                host.readSector(0, second) && !memcmp(first, second, 512) &&
                                host.readSector(0, second) && !memcmp(first, second, 512);
                            if (speedVerified) activeDivisor = highDivisor;
                            setProperty("GenesysSDHCHighSpeedStatus", speedVerified ? "VerifiedHighSpeed" : "VerificationFailed");
                        }
                    } else if (requestedHighSpeed) setProperty("GenesysSDHCHighSpeedStatus", "HostUnsupported");
                    setProperty("GenesysSDHCClockHz", SDIdentification::clockFrequency(baseHz, activeDivisor), 32);
                    int multiFlag = 0;
                    const bool multiRequested = _transferBuffer && _verifyBuffer && PE_parse_boot_argn("-genesysmulti", &multiFlag, sizeof(multiFlag));
                    bool multiVerified = false;
                    if (speedVerified && multiRequested && capacityBytes >= 1024) {
                        uint8_t expected[1024], measured[1024];
                        memcpy(expected, first, 512);
                        setProperty("GenesysSDHCMultiStatus", "VerificationFailed");
                        if (host.readSector(1, expected + 512) && host.transferMulti(0, 2, measured, false, cardRCA) &&
                            !memcmp(expected, measured, sizeof(expected))) {
                            multiVerified = true;
                            setProperty("GenesysSDHCMultiStatus", "Verified");
                        } else speedVerified = false;
                    } else setProperty("GenesysSDHCMultiStatus", "SingleBlock");
                    bool dmaVerified = false;
                    if (speedVerified && multiVerified && _dmaAddress && (caps & (1U << 22))) {
                        uint8_t expected[1024], measured[1024];
                        memcpy(expected, first, 512);
                        if (host.readSector(1, expected + 512)) {
                            dmaVerified = transferDMA(pci, reinterpret_cast<volatile void *>(map->getVirtualAddress()),
                                0, 2, measured, false, cardRCA) && !memcmp(expected, measured, sizeof(expected));
                            if (!dmaVerified) {
                                // Do not publish until the PIO path works again after a DMA failure.
                                speedVerified = !(pci->configRead16(kIOPCIConfigCommand) & kIOPCICommandBusMaster) &&
                                    host.readSector(0, second) && !memcmp(first, second, 512);
                            }
                        } else speedVerified = false;
                        setProperty("GenesysSDHCDMAStatus", dmaVerified ? "VerifiedSDMA" : "PIOFallback");
                    } else if (_dmaBuffer) setProperty("GenesysSDHCDMAStatus", "PIOFallback");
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
                                _resumePending = false;
                                IOLockWakeup(_readLock, &_resumePending, false);
                                setProperty("GenesysSDHCReadOnlyStatus", "StoragePublished");
                                setProperty("GenesysSDHCLifecycleStatus", "WakeMediaRestored");
                                setProperty("GenesysSDHCWakeStatus", "Restored");
                                IOLockUnlock(_readLock);
                                return;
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
                                    setProperty("GenesysSDHCLastCommand", host.lastCommand, 8);
                                    setProperty("GenesysSDHCLastInterrupt", host.lastInterrupt, 32);
                                    setProperty("GenesysSDHCSectorZeroVerified", true);
                                    child->registerService();
                                    return; // Keep power, map and lock for read-only I/O.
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
    host.resetLines(6);
    host.w16(0x2c, 0);
    host.w8(0x29, 0);
    host.w32(0x30, 0xffff0001U);
    host.w32(0x34, oldStatusEnable);
    host.w32(0x38, oldSignalEnable);
    map->release();
    IOLog("GenesysSDHC: identification %s\n", status);
}

static bool pciReady(IOPCIDevice *pci) {
    if (!pci || !GenesysDiagnostics::pciMemoryEnabled(pci->configRead16(kIOPCIConfigCommand))) return false;
    UInt8 pm = 0;
    return pci->findPCICapability(kIOPCIPowerManagementCapability, &pm) &&
        GenesysDiagnostics::validPowerCapabilityOffset(pm) && GenesysDiagnostics::pciPowerD0(pci->configRead16(pm + 4));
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
                    _dmaEnabled = false; _dmaAddress = 0;
                    // Only retry reads after the controller is idle and bus mastering is off.
                    if (pciReady(_readPCI) && !(_readPCI->configRead16(kIOPCIConfigCommand) & kIOPCICommandBusMaster) &&
                        h.unchanged() && h.command(13, _cardRCA, 0x1a) && (h.r32(0x10) & 0xffffe108U) == 0x100 &&
                        ((h.r32(0x10) >> 9) & 0xf) == 4) {
                        ok = h.transferPIO(static_cast<uint32_t>(block), static_cast<uint16_t>(count), data, false, _cardRCA);
                    }
                    setProperty("GenesysSDHCDMAStatus", ok ? "PIOFallback" : "TransferFailed");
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
                    if (_dmaEnabled) { _dmaEnabled = false; _dmaAddress = 0; setProperty("GenesysSDHCDMAStatus", "TransferFailed"); }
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
    }
    IOLockUnlock(_readLock);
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
        h.resetLines(6);
        h.w32(0x34, _savedStatusEnable); h.w32(0x38, _savedSignalEnable);
    }
    if (_readMap) _readMap->release();
    _readMap = nullptr; _readPCI = nullptr;
    _blocks = 0; _writeEnabled = false;
    _dmaEnabled = false;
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
    if (_sleeping) { IOLockUnlock(_lifecycleLock); return; }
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
    IOLockLock(_readLock);
    if (state == 0) {
        _sleeping = true; _resumePending = _mediaValid && !_explicitEject;
        IOLockWakeup(_readLock, &_resumePending, false);
        if (_readMap && pciReady(_readPCI)) {
            IdentificationHost h(reinterpret_cast<volatile void *>(_readMap->getVirtualAddress()));
            if (_dmaAddress || _dmaCommand) _readPCI->setBusMasterEnable(false);
            h.w16(0x2c, 0); h.w8(0x29, 0);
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
