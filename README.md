# 💾 GenesysSDHC

A macOS kernel extension bringing Genesys Logic PCIe SD card readers to Intel Hackintosh systems.

[![Latest release](https://img.shields.io/github/v/release/adam-za/GenesysSDHC?include_prereleases&style=flat-square)](https://github.com/adam-za/GenesysSDHC/releases)
[![Downloads](https://img.shields.io/github/downloads/adam-za/GenesysSDHC/total?style=flat-square)](https://github.com/adam-za/GenesysSDHC/releases)
[![Stars](https://img.shields.io/github/stars/adam-za/GenesysSDHC?style=flat-square)](https://github.com/adam-za/GenesysSDHC/stargazers)
[![Open issues](https://img.shields.io/github/issues/adam-za/GenesysSDHC?style=flat-square)](https://github.com/adam-za/GenesysSDHC/issues)
[![macOS](https://img.shields.io/badge/macOS-12%2B%20%7C%20Intel-blue?style=flat-square&logo=apple)](#-tested-devices)
[![License](https://img.shields.io/badge/license-BSD--3--Clause-blue?style=flat-square)](LICENSE.txt)

**Current version: 0.7.1 · Active development**

[📦 Downloads](https://github.com/adam-za/GenesysSDHC/releases) · [🐛 Report an issue](https://github.com/adam-za/GenesysSDHC/issues) · [📋 Changelog](CHANGELOG.md)

![GenesysSDHC in macOS Disk Utility](docs/screenshots/diskutil.png)

## 📊 Project tracker

| Feature | Status |
|---|---|
| SDHC / SDXC identification | ✅ Verified |
| Reading and writing files | ✅ Verified |
| 25 MHz clock and 4-bit bus | ✅ Verified |
| Multi-block PIO | ✅ Verified |
| Card ejection and reinsertion | ✅ Verified |
| Sleep/wake recovery | ✅ Verified on 0.7.0; 0.7.1 retest pending |
| SDMA acceleration | ✅ Verified on 0.7.0; larger transfers in 0.7.1 await testing |
| 50 MHz high-speed mode | 🧪 Implemented in 0.7.1; hardware testing pending |
| DMA write read-back verification | 🧪 Implemented in 0.7.1; hardware testing pending |
| GL9755 and GL9767 support | 🧪 Experimental; hardware testing pending |
| Controller metadata reporting | ✅ Verified with optional companion |
| Dedicated System Information Card Reader pane | ⏳ Not supported |

Verification above refers to the GL9750 unless otherwise noted. Follow [GitHub Issues](https://github.com/adam-za/GenesysSDHC/issues) for bug reports and feedback.

## 💻 Tested devices

| Device | Card reader | PCI ID | macOS | Compatibility |
|---|---|---|---|---|
| Lenovo ThinkPad T14 Gen 2i | Genesys Logic GL9750 | `17A0:9750` | Sequoia 15.8.3 (Intel) | Read/write, reinsertion, SDMA and sleep/wake verified through 0.7.0; 0.7.1 performance retest pending |

### Experimental controllers (not hardware-tested)

| Controller | PCI ID | Status |
|---|---|---|
| GL9755 | `17A0:9755` | Experimental full feature path; untested |
| GL9767 | `17A0:9767` | Experimental full SDHC/SDXC feature path; untested, no SD Express |

> [!NOTE]
> GL9755 and GL9767 support is experimental, including read/write access. If you're trying an untested controller or new feature, use a backup EFI and an SD card with backed-up data.

Other Genesys models and macOS releases have not been validated. This driver does not support Realtek controllers or eMMC-only devices.

## 📦 Installation

1. Download the compiled `GenesysSDHC.kext` from the [GitHub Releases](https://github.com/adam-za/GenesysSDHC/releases) page and extract the archive if applicable.
2. Copy the kext to `EFI/OC/Kexts` in a backup OpenCore EFI.
3. Add it to `Kernel → Add` using ProperTree's OC Snapshot and validate your configuration.
4. Add the desired boot arguments below, then boot from the test EFI.

No additional ACPI patches or PCI device spoofing were required for the tested GL9750.

## ⚙️ Boot arguments

| Argument | Behavior |
|---|---|
| `-genesysreadonly` | Read-only storage |
| `-genesysfast` | Verified 25 MHz clock |
| `-genesyshighspeed` | Request SD high-speed mode up to 50 MHz (card and controller support required) |
| `-genesys4bit` | Verified four-bit bus |
| `-genesysmulti` | Experimental multi-block PIO |
| `-genesysdma` | SDMA acceleration, up to 256 KiB per transfer; requires `-genesysmulti`, falls back to PIO when safe |
| `-genesyslifecycle` | Experimental reinsertion and wake reinitialization |
| `-genesyswrite` | Experimental read/write storage (25 MHz implied) |
| `-genesysidentify` | Identification only, no storage |
| `-genesysexperimental` | Enable storage features on untested controllers |

**Recommended full-feature configuration (GL9750):**

```text
-genesyswrite -genesysfast -genesys4bit -genesysmulti -genesyslifecycle -genesysdma -genesyshighspeed
```

This enables reading, writing, four-bit bus, multi-block transfers, lifecycle recovery, DMA and high-speed mode where supported. For initial testing, replace `-genesyswrite` with `-genesysreadonly` and omit `-genesyshighspeed` to keep the verified 25 MHz configuration. Read-only takes precedence if both storage flags are present.

For GL9755 or GL9767, start with `-genesysreadonly -genesysexperimental` and enable additional features individually. The experimental flag is required for storage access on these controllers.

Without a storage or identification argument the driver only publishes controller diagnostics.

## ℹ️ Current limitations

- Sleep/wake mount preservation and SDMA were verified in 0.7.0. The 0.7.1 performance changes await hardware testing.
- DMA is opt-in and is enabled only after a comparison with PIO reads. Writes are verified by a separate read-back transfer (DMA when active, PIO otherwise); an uncertain write is never automatically replayed. Check `GenesysSDHCDMAStatus`, `GenesysSDHCMaxTransferBlocks` and `GenesysSDHCHighSpeedStatus` in IORegistry.
- macOS recognizes storage through IOStorageFamily and displays truthful controller metadata. The dedicated System Information **Card Reader** category is not implemented; use Storage/PCI or `sh tools/card-info.sh` for diagnostics.
- SDHC/SDXC only; no SD Express or UHS tuning. DMA uses standard SDMA, not ADMA.

## 🧩 Optional System Profiler integration

[GenesysSDHCCompanion](https://github.com/adam-za/GenesysSDHCCompanion) is an optional Lilu plugin for accurate controller model and PCI metadata. Download the compiled kext from its [Releases page](https://github.com/adam-za/GenesysSDHCCompanion/releases). It is not required for storage operation. Apple's dedicated Card Reader category is not supported.

## 🔧 Troubleshooting and building

```sh
kmutil showloaded | grep -i GenesysSDHC
ioreg -r -c GenesysSDHC -l -w0
diskutil list
```

If you encounter a problem, include your macOS version, controller PCI ID, kext version and relevant diagnostics in a [GitHub issue](https://github.com/adam-za/GenesysSDHC/issues).

See the [changelog](CHANGELOG.md) and [source build instructions](docs/BUILDING.md).

## 📄 License and disclaimer

Licensed under BSD-3-Clause; see [LICENSE.txt](LICENSE.txt). Developed with assistance from **[ChatGPT Codex](https://github.com/openai/codex)**. The project is under active development and provided as-is, without warranty.

## 🙏 Credits

- [adam-za](https://github.com/adam-za) — project and hardware testing.
- [Goldfish64](https://github.com/Goldfish64) and [Acidanthera](https://github.com/acidanthera) — [EmeraldSDHC](https://github.com/acidanthera/EmeraldSDHC) and [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK).
- VoodooLabs, [coolstar](https://github.com/coolstar) and [chuckhacker](https://github.com/chuckhacker) — [VoodooSDHCI](https://github.com/coolstar/VoodooSDHCI) and its [fork](https://github.com/chuckhacker/VoodooSDHCI).
- Genesys Logic and the [Linux kernel contributors](https://github.com/torvalds/linux/graphs/contributors) — [Linux SDHCI reference](https://github.com/torvalds/linux/blob/master/drivers/mmc/host/sdhci-pci-gli.c).
- [FireWolf](https://github.com/0xFireWolf) and contributors — [RealtekCardReader](https://github.com/0xFireWolf/RealtekCardReader) and [RealtekCardReaderFriend](https://github.com/0xFireWolf/RealtekCardReaderFriend).
- [SD Association](https://www.sdcard.org/) — SD card and host controller specifications.
- [Apple](https://www.apple.com/) — for macOS and [IOKit/XNU](https://github.com/apple-oss-distributions/xnu). See [Apple Open Source](https://github.com/apple-oss-distributions).

These acknowledgements do not imply sponsorship or endorsement.
