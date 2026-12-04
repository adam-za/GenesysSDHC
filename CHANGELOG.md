# Changelog

Notable project changes are recorded here. Detailed development notes and hardware testing logs remain in the local project journal outside the Git repository.

## 0.8.5 — GL9750 vendor-access validation and safe fallback

- Verify the vendor register bank and write gate at the conventional clock before negotiating UHS-I or enabling DMA; fall back to 25 MHz PIO if access is unavailable.
- Keep the internal register clock enabled during vendor clock programming and register restoration, with SD card output disabled. Verify register readback before proceeding.
- Use standard SDHCI clock selection for conventional 50 MHz operation. Do not attempt to restore vendor PLL state when no PLL write occurred.
- Verified GL9750 on ThinkPad T14 Gen 2i: SDR104 at 205 MHz, 1.8 V, ADMA2 with up to 1 MiB transfers, file I/O, retuning and mounted-media sleep/wake recovery. Extended stability testing continues.

## 0.8.4 — GL9750 UHS-I clock and recovery

- Follow the Linux GL9750 PLL and spread-spectrum settings, including the SDHCI v4 clock-enable sequence and v4 SDMA register selection.
- Record the failing clock step and register readbacks. A failed SDR50 preflight can proceed to a bounded 3.3 V, 25 MHz retry using verified SDMA or PIO.

## 0.8.3 — Controller shutdown and clock sequencing

- Quiesce the controller on restart and power-off through IOKit's shutdown callback. Block media polling and wake recovery from reinitializing it after shutdown begins.
- Stop the SD clock before changing the GL9750 PLL and verify that saved PLL tuning bits are restored during cleanup.

## 0.8.2 — UHS-I diagnostics

- Report the UHS-I failure stage, CMD6 mode information, host status, and fallback decision through IORegistry.
- Disable the GL9750 PLL and spread-spectrum clock before reprogramming the timing, following the Linux driver’s sequencing. Use the GL9750-specific 50 MHz PLL setting for conventional high-speed operation.
- Probe CMD6 capabilities without requesting a speed function. Require a successful host reset and confirmed idle lines before retrying at a lower speed.
- After a failed UHS-I attempt, retry at 3.3 V with conventional timing. Use SDMA if enabled and verified, or publish through verified PIO.

## 0.8.1 — GL9750 DMA stability

- Default to PIO and make DMA opt-in.
- Apply and verify the GL9750 corruption workaround before SDMA as well as ADMA2.
- Block I/O retries and card reinitialization after an unconfirmed DMA reset.

## 0.8.0 — UHS-I and ADMA2

- Add experimental GL9750 UHS-I SDR104 and SDR50 negotiation, 1.8 V signalling, controller-specific clock setup, bounded tuning and retuning, and power-cycle fallback. DDR50 is excluded due to the GL9750's documented quirk.
- Add experimental ADMA2 with mapped descriptors and up to 1 MiB transfers; retain SDMA and PIO fallback, bounded transfer completion and read-back verification.
- Enable conventional read/write storage and lifecycle handling by default on tested controllers. Simplify release boot arguments to `-gexperimental`, `-greadonly`, and `-guntested`; retain granular controls in DEBUG builds.
- Hardware validation of the new modes is pending.

## 0.7.1 — Transfer performance

- Increase SDMA requests to up to 256 KiB, subject to the mapped buffer and boundary limits, with smaller PIO fallback chunks.
- Replace PIO verification of DMA writes with a separate DMA read-back and byte comparison; retain PIO verification when DMA is unavailable.
- Add opt-in SD high-speed mode up to 50 MHz, with card capability checks and reference-sector verification. Reduce short DMA polling delays.
- Retain the 0.7.0 sleep/wake design. The 50 MHz mode and SDMA were subsequently verified; graphics instability was reported with DMA enabled.

## 0.7.0 — Sleep/wake recovery and experimental DMA

- Preserve mounted media across suspend when card identity, capacity and write protection match on wake. Bounded recovery and I/O waits; do not report transient PCI unavailability as card removal.
- Add opt-in standard SDMA with a dedicated mapped buffer, checked address/size/boundary limits, PIO comparison during initialization, and safe PIO fallback on recoverable read failures. Uncertain writes fail without automatic replay; written data is verified independently via PIO.
- Improve power teardown ordering and stale media reporting. Retain compatibility with GenesysSDHCCompanion 0.1.0. Sleep/wake and SDMA subsequently verified on GL9750.

## 0.6.0 — Performance and lifecycle stability

- Increased verified multi-block PIO requests to 128 sectors and reused transfer/verification buffers.
- Added command and transfer deadlines, read-only precedence, generation-safe required termination and deferred lock destruction.
- Distinguish unavailable/unstable card state from physical removal; retry initialization up to three times, preserve intentional eject through sleep/wake, and clear stale media diagnostics.
- Added experimental GL9755 and GL9767 profiles. These devices default to diagnostics; explicit opt-in unlocks read/write and other experimental SDHC/SDXC features. Hardware compatibility is unverified and data loss is possible. No eMMC or SD Express support.
- DMA is deferred to 0.6.1. Hardware retest pending.

## 0.5.1 — Reinsertion recovery

- Reset command/data circuits during reinitialization and teardown instead of rejecting stale inhibit bits. Added raw host-state diagnostics.
- 0.5.0 multi-block reads/writes verified with no reported I/O errors; hotplug reinitialization previously failed at host preflight.

## 0.5.0 — Experimental multi-block and lifecycle

- Added opt-in CMD18/CMD25 multi-block PIO with auto CMD12 and independent single-block read comparison before publication. Multi-block writes are verified by read-back.
- Added opt-in polling for removal/insertion and power-state reinitialization on wake. Media generations prevent stale requests from targeting replacement cards.
- Added a user-space card information report and concise user README, tested device table, and ChatGPT Codex disclaimer. Dedicated Apple Card Reader reporting remains unavailable.
- 0.4.0 read/write operations verified on the ThinkPad T14 Gen 2i; new 0.5.0 features require hardware testing.

## 0.4.0 — Experimental performance and writes

- Added 25 MHz legacy-speed selection and optional four-bit bus width, each requiring reference-sector comparison before storage publication.
- Added short bounded polling to reduce scheduler latency in PIO transfers.
- Added opt-in experimental CMD24 PIO writes with CSD and physical write-protection checks and sector read-back verification; defaults remain read-only.
- Hotplug reinsertion, sleep/wake reinitialization, dedicated System Information Card Reader reporting and additional controller IDs remain pending.

## 0.3.0 — Experimental read-only storage

- Opt-in `-genesysreadonly` selects SDHC/SDXC media, verifies two matching sector-zero reads, then publishes a write-protected block device.
- Added bounded single-block PIO reads, range checks, serialized access, and read-only storage protocol metadata.
- Removal or I/O failure invalidates media until reboot; sleep/wake and reinsertion remain unsupported. Dedicated Card Reader System Information integration remains pending.

## 0.2.0 — Experimental identification

- Changed bundle identifier to `com.adamza.GenesysSDHC`.
- Added opt-in SD v2+ identification with bounded command polling, legacy clock, CID/CSD capacity reporting and no media transfers.
- Added truthful controller metadata and reusable SD response decoding.
- Xcode debug build and identification on a 256 GB SD card verified.

## 0.1.0 — Diagnostic attachment

### Added

- Created an independent GenesysSDHC Xcode target and PCI match `17A0:9750`.
- Implemented diagnostic-only attachment, PCI command/BAR validation and a bounded SDHCI register snapshot without card commands or writes.
- Added compile-time host tests for PCI matching, register gating and card-state decoding.
- Kept all upstream reference projects outside Git while retaining credits and licensing information.
- Documented the GL9750 target, initial macOS environment, development roadmap and hardware testing plan.

### Known limitations

- Only diagnostic attachment is implemented; SD card protocol and storage access are not available.
- Stage 1 attachment and register snapshot subsequently verified on hardware with an inserted card.
