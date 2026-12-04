# Building GenesysSDHC

Most users should download a prebuilt kext from [GitHub Releases](https://github.com/adam-za/GenesysSDHC/releases). These instructions are optional for building GenesysSDHC from source for Intel macOS. Full Xcode is required; Command Line Tools alone are insufficient.

## 1. Prepare the build tools

Install a version of [Xcode](https://developer.apple.com/xcode/) compatible with the build Mac. Launch it once and complete first-run setup. If not selected, run:

```sh
sudo xcode-select --switch /Applications/Xcode.app/Contents/Developer
sudo xcodebuild -runFirstLaunch
xcodebuild -version
```

## 2. Open the Git repository

```sh
git clone https://github.com/adam-za/GenesysSDHC.git
cd GenesysSDHC
```

Obtain the kernel headers and libraries if `MacKernelSDK/` does not already exist:

```sh
git clone https://github.com/acidanthera/MacKernelSDK.git
git -C MacKernelSDK checkout --detach 3f750085caa17ec3a7880f11c11bf4f48cd6a164
```

Record the dependency revision for reproducibility:

```sh
git -C MacKernelSDK rev-parse HEAD
```

## 3. Build and package

From the repository root, run:

```sh
sh tools/build.sh
```

The script runs the host-side checks and builds both Debug and Release for Intel (`x86_64`). Each ZIP contains `GenesysSDHC.kext` and its matching `GenesysSDHC.kext.dSYM`. The files are saved in the parent directory of the repository, using the normal macOS kext release naming convention. For example:

```text
GenesysSDHC-0.8.5-DEBUG.zip
GenesysSDHC-0.8.5-RELEASE.zip
```

The version is taken from the built kext. The script validates the bundle, architecture, matching dSYM UUID and ZIP integrity, then removes its temporary source copy and build intermediates. Existing archives are not overwritten. To choose a different existing output directory outside the repository, set `OUTPUT_DIR=/path/to/folder`.

Use **RELEASE** for normal use and **DEBUG** for troubleshooting. Only the `.kext` belongs in the EFI; retain the `.dSYM` for symbolicated crash reports.

## 4. Test on a backed-up EFI

After a successful build, extract the desired ZIP and copy only the kext to `EFI/OC/Kexts` in a separate bootable test EFI, not the normal working EFI. Add it to `Kernel -> Add` using ProperTree's snapshot and validate with the version of `ocvalidate` corresponding to that OpenCore installation. The existing Realtek kexts are not needed for the GL9750; don't change unrelated ACPI settings or security settings for the test.

Boot from the test EFI and follow the usage and troubleshooting instructions in the [README](../README.md). If the test produces a boot issue, remove the kext from the test EFI or boot the original EFI.

For baseline testing, boot without Genesys arguments (or add `-greadonly`). To test the accelerated modes, use `-gexperimental` with a backed-up card. The DEBUG build supports granular isolation flags listed in the README. On GL9750, verify the selected UHS and DMA modes, zero storage errors and successful wake recovery before using new performance features with important data.
