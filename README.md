# 💾 GenesysSDHC

A macOS kernel extension bringing Genesys Logic PCIe SD card readers to Intel Hackintosh systems.

[![Latest release](https://img.shields.io/github/v/release/adam-za/GenesysSDHC?include_prereleases&style=flat-square)](https://github.com/adam-za/GenesysSDHC/releases)
[![Downloads](https://img.shields.io/github/downloads/adam-za/GenesysSDHC/total?style=flat-square)](https://github.com/adam-za/GenesysSDHC/releases)
[![Stars](https://img.shields.io/github/stars/adam-za/GenesysSDHC?style=flat-square)](https://github.com/adam-za/GenesysSDHC/stargazers)
[![Open issues](https://img.shields.io/github/issues/adam-za/GenesysSDHC?style=flat-square)](https://github.com/adam-za/GenesysSDHC/issues)
[![macOS](https://img.shields.io/badge/macOS-12%2B%20%7C%20Intel-blue?style=flat-square&logo=apple)](#-tested-devices)
[![License](https://img.shields.io/badge/license-BSD--3--Clause-blue?style=flat-square)](LICENSE.txt)

**Current version: 0.8.5 · Active development**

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
| Sleep/wake recovery | ✅ Verified with SDR104 and ADMA2 in 0.8.5 |
| SDMA acceleration | ✅ Functional; stability testing continues |
| 50 MHz high-speed mode | ✅ Verified on 0.7.1 |
| DMA write read-back verification | ✅ Working on GL9750 |
| UHS-I SDR104 (205 MHz) | ✅ Verified in 0.8.5 |
| UHS-I SDR50 | 🧪 Implemented; hardware testing pending |
| UHS-I retuning | ✅ Verified in 0.8.5 |
| ADMA2 / up to 1 MiB transfers | ✅ Verified in 0.8.5 |
| GL9755 and GL9767 support | 🧪 Experimental; hardware testing pending |
| Controller metadata reporting | ✅ Verified with optional companion |
| Dedicated System Information Card Reader pane | ⏳ Not supported |

Verification above refers to the GL9750 unless otherwise noted. Follow [GitHub Issues](https://github.com/adam-za/GenesysSDHC/issues) for bug reports and feedback.

Upcoming improvements include interrupt-driven I/O, PCIe power management and reduced transfer overhead. These are not yet implemented.

## 💻 Tested devices

| Device | Card reader | PCI ID | macOS | Compatibility |
|---|---|---|---|---|
| Lenovo ThinkPad T14 Gen 2i | Genesys Logic GL9750 | `17A0:9750` | Sequoia 15.8.3 (Intel) | ✅ Read/write, hotplug, SDR104, ADMA2, retuning and sleep/wake verified; extended stability testing ongoing |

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

The RELEASE kext requires **no boot arguments** on the GL9750. Read/write, 25 MHz, four-bit PIO transfers and sleep/wake recovery are enabled automatically.

| Argument | Behavior |
|---|---|
| `-gexperimental` | Enable experimental UHS-I, 50 MHz high-speed fallback and DMA (ADMA2 with SDMA fallback) |
| `-greadonly` | Mount cards read-only |
| `-guntested` | Enable storage on untested GL9755 and GL9767 controllers |

**Recommended full-feature configuration (GL9750):**

```text
-gexperimental
```

For an SDMA-only test, use the DEBUG build with `-genesysdma -greadonly`. For a first UHS-I and ADMA2 test, combine `-gexperimental -greadonly`. For untested controllers, add `-guntested`. Remove the old `-genesys...` flags when upgrading, and explicitly use `-greadonly` if you previously mounted read-only.

<details>
<summary>DEBUG-only troubleshooting flags</summary>

The DEBUG kext also accepts the three standard flags and provides granular controls. Disabling flags take precedence over experimental enablement.

| Argument | Behavior |
|---|---|
| `-genesysdiagnostics` | Controller diagnostics only |
| `-genesysidentify` | Card identification without storage publication |
| `-genesysreadonly` | Legacy alias for `-greadonly` |
| `-genesysexperimental` | Legacy alias for `-guntested` |
| `-genesyshighspeed` / `-genesysnohs` | Enable / disable 50 MHz high-speed mode |
| `-genesysuhs` / `-genesysnouhs` | Enable / disable UHS-I |
| `-genesysadma` / `-genesysnoadma` | Enable / disable ADMA2 |
| `-genesyslegacy` | Keep the identification clock and disable high-speed modes |
| `-genesys1bit` | Use a one-bit bus (disables UHS-I) |
| `-genesyssingle` | Disable multi-block and DMA transfers |
| `-genesysdma` / `-genesysnodma` | Enable DMA or force PIO |
| `-genesysnolifecycle` | Disable hotplug and sleep/wake handling |

</details>

## ℹ️ Current limitations

- SDR104, ADMA2 and wake mount preservation are hardware-verified in 0.8.5 on the GL9750. Accelerated modes remain opt-in while long-term stability is assessed.
- DMA is enabled only after comparison with PIO reads. Writes are verified by a separate read-back transfer; an uncertain write is never automatically replayed. ADMA2 can fall back to SDMA or PIO when safe.
- UHS-I is currently experimental on GL9750 only. The driver checks vendor register access before attempting SDR104 or SDR50. If the vendor clock bank is unavailable, it keeps conventional 25 MHz and PIO operation. Other failures require verified recovery before retrying at a lower speed. DDR50 is excluded on GL9750 due to a documented controller quirk.
- On some warm restarts the GL9750 may not enumerate on PCIe. If the driver is loaded but the reader is absent, shut down fully and power on again. Remove `-gexperimental` if accelerated operation causes instability.
- Interrupt-driven transfers, PCIe low-power optimizations and SD erase/discard are not yet supported.
- macOS recognizes storage through IOStorageFamily and displays truthful controller metadata. The dedicated System Information **Card Reader** category is not implemented; use Storage/PCI or `sh tools/card-info.sh` for diagnostics.
- SDHC/SDXC only; no SD Express or UHS-II.

## 🧩 Optional System Profiler integration

[GenesysSDHCCompanion](https://github.com/adam-za/GenesysSDHCCompanion) is an optional Lilu plugin for accurate controller model and PCI metadata. Download the compiled kext from its [Releases page](https://github.com/adam-za/GenesysSDHCCompanion/releases). It is not required for storage operation. Apple's dedicated Card Reader category is not supported.

## 🔧 Troubleshooting

```sh
kmutil showloaded | grep -i GenesysSDHC
ioreg -r -c GenesysSDHC -l -w0
diskutil list
```

If you encounter a problem, include your macOS version, controller PCI ID, kext version and relevant diagnostics in a [GitHub issue](https://github.com/adam-za/GenesysSDHC/issues).

See the [changelog](CHANGELOG.md). To see the selected timing, transfer and lifecycle state, run:

```sh
ioreg -r -c GenesysSDHC -l -w0 | grep -iE 'UHSStatus|DMAStatus|ClockHz|MaxTransferBlocks|RetuneStatus|WakeStatus|Statistics'
```

On the tested GL9750 with `-gexperimental`, `VerifiedSDR104`, `VerifiedADMA2` and `Restored` after wake confirm the accelerated mode and successful recovery. If the service is absent from IORegistry despite the kext being loaded, check PCIe enumeration before troubleshooting SD card commands.

## 🛠️ Building from source

Install full Xcode (not just Command Line Tools), open it once to complete its setup, then run:

```sh
git clone https://github.com/adam-za/GenesysSDHC.git
cd GenesysSDHC
git clone https://github.com/acidanthera/MacKernelSDK.git
git -C MacKernelSDK checkout --detach 3f750085caa17ec3a7880f11c11bf4f48cd6a164
sh tools/build.sh
```

The script runs host-side checks, builds both DEBUG and RELEASE for Intel macOS, and packages each kext with its matching dSYM as `GenesysSDHC-<version>-DEBUG.zip` and `GenesysSDHC-<version>-RELEASE.zip` in the parent directory. Temporary build files are cleaned automatically. See [detailed build instructions](docs/BUILDING.md).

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
