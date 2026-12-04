#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Truthful user-space report; no system reporter modification.
set -eu
echo 'GenesysSDHC controller and card:'
ioreg -r -c GenesysSDHC -l -w0 | grep -E 'GenesysSDHC(PCIIdentity|CardProductName|CardCapacityBytes|CardManufacturerID|ClockHz|BusWidth|MultiStatus|LifecycleStatus|WakeStatus|WriteEnabled|ReadOnlyStatus|IdentificationStatus|UHSStatus|UHSLastFailure|UHSFallbackStatus|VendorAccessStatus|HighSpeedStatus|SignalVoltageMv|RetuneStatus|DMAStatus|MaxTransferBlocks)|"model"|"BSD Name"|"Writable"|"Statistics"' || true
echo
echo 'macOS storage devices:'
diskutil list
