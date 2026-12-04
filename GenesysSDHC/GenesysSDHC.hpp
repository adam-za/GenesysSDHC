// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include "Diagnostics.hpp"
#include "SDIdentification.hpp"

// Exact hardware attachment; SD identification is an opt-in engineering test.
class GenesysSDHC final : public IOService {
    OSDeclareDefaultStructors(GenesysSDHC);
    using super = IOService;

public:
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;
    void systemWillShutdown(IOOptionBits specifier) APPLE_KEXT_OVERRIDE;
    IOReturn setPowerState(unsigned long state, IOService *device) APPLE_KEXT_OVERRIDE;
    bool mediaAvailable(UInt64 generation);
    UInt64 totalBlocks() const { return _blocks; }
    UInt64 generation() const { return _generation; }
    UInt64 maxTransferBlocks() const { return _maxBlocks; }
    const char *controllerModel() const { return GenesysDiagnostics::modelName(_deviceID); }
    IOReturn readBlocks(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, UInt64 &actual, UInt64 generation);
    IOReturn writeBlocks(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, UInt64 &actual, UInt64 generation);
    bool mediaWritable(UInt64 generation);
    void ejectReadOnlyMedia(UInt64 generation);

private:
    void captureDiagnostics(IOPCIDevice *device);
    void identifyCard(IOPCIDevice *device, bool readOnly, bool resume = false);
    SDIdentification::AttemptResult identifyCardAtTiming(IOPCIDevice *device, bool readOnly, bool resume,
                                                         SDIdentification::TimingAttempt timing);
    void shutdownReadOnly();
    static void pollAction(OSObject *owner, IOTimerEventSource *timer);
    void pollMedia();
    void setupDMA();
    void setupADMA();
    bool retuneIfNeeded(); // _readLock held
    bool waitForResume(); // _readLock held; never wait while actually asleep
    bool transferDMA(IOPCIDevice *pci, volatile void *registers, UInt32 block, UInt16 count, uint8_t *bytes, bool write, UInt32 rca, const uint8_t *expected = nullptr);
    GenesysDiagnostics::CardPresence physicalCardPresence();
    IOWorkLoop *_pollLoop = nullptr;
    IOTimerEventSource *_timer = nullptr;
    IOPCIDevice *_controller = nullptr;
    bool _lifecycle = false, _sleeping = false, _waitForRemoval = false;
    bool _shuttingDown = false;
    bool _explicitEject = false;
    bool _resumePending = false;
    SDIdentification::Response _cardCID {};
    bool _allowWrites = false, _experimental = false;
    UInt16 _deviceID = 0;
    UInt8 _reinitAttempts = 0;
    UInt64 _generation = 0;
    IOMemoryMap *_readMap = nullptr;
    IOPCIDevice *_readPCI = nullptr;
    IOService *_storage = nullptr;
    IOLock *_readLock = nullptr;
    IOLock *_lifecycleLock = nullptr;
    uint8_t *_transferBuffer = nullptr, *_verifyBuffer = nullptr;
    UInt64 _scratchBlocks = SDIdentification::MaxBlocksPerTransfer;
    UInt64 _blocks = 0;
    bool _mediaValid = false;
    bool _writeEnabled = false;
    bool _multiEnabled = false;
    bool _dmaEnabled = false;
    bool _dmaRecoveryFailed = false;
    bool _admaRequested = false, _admaEnabled = false;
    bool _uhsRequested = false, _uhsActive = false;
    bool _fastRequested = true, _wideRequested = true, _multiRequested = true;
    bool _dmaRequested = false, _highSpeedRequested = false;
    UInt8 _uhsMode = 0;
    UInt64 _retuneDeadline = 0;
    bool _glSavedValid = false;
    UInt32 _glSaved[8] = {};
    UInt64 _maxBlocks = 32;
    UInt16 _dmaBlocks = 0, _sdmaBlocks = 0, _admaBlocks = 0;
    IOBufferMemoryDescriptor *_dmaBuffer = nullptr;
    IODMACommand *_dmaCommand = nullptr;
    UInt32 _dmaAddress = 0;
    IOBufferMemoryDescriptor *_admaTable = nullptr;
    IODMACommand *_admaCommand = nullptr;
    UInt32 _admaAddress = 0;
    UInt32 _cardRCA = 0;
    UInt32 _savedStatusEnable = 0, _savedSignalEnable = 0;
};
