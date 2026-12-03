#!/bin/sh
# Build both configurations and publish only the finished ZIPs outside the repo.
set -eu

product=GenesysSDHC
repo_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
output_dir=$(CDPATH= cd -- "${OUTPUT_DIR:-$repo_dir/..}" && pwd -P)
case "$output_dir/" in "$repo_dir/"*) echo "Output must be outside the repository." >&2; exit 1;; esac
[ -d "$repo_dir/MacKernelSDK/Headers" ] || { echo "MacKernelSDK is missing; see docs/BUILDING.md." >&2; exit 1; }

work_dir=$(mktemp -d "${TMPDIR:-/tmp}/$product.XXXXXXXX")
cleanup() {
    # Only remove this invocation's unique temporary directory.
    case "${work_dir##*/}" in "$product".????????) [ ! -L "$work_dir" ] && rm -rf -- "$work_dir";; esac
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

source_dir="$work_dir/source"
mkdir -p "$source_dir" "$work_dir/archives"
ditto "$repo_dir/$product.xcodeproj" "$source_dir/$product.xcodeproj"
ditto "$repo_dir/$product" "$source_dir/$product"
ln -s "$repo_dir/MacKernelSDK" "$source_dir/MacKernelSDK"

clang++ -std=c++14 -Wall -Wextra -Werror "$repo_dir/tests/diagnostics_test.cpp" -o "$work_dir/diagnostics-test"
"$work_dir/diagnostics-test"

version=
for configuration in Debug Release; do
    echo "Building $product ($configuration)..."
    product_dir="$work_dir/products/$configuration"
    mkdir -p "$product_dir"
    xcodebuild -project "$source_dir/$product.xcodeproj" -target "$product" \
        -configuration "$configuration" -arch x86_64 \
        SYMROOT="$work_dir/products" OBJROOT="$work_dir/intermediates" \
        DSTROOT="$work_dir/install" SHARED_PRECOMPS_DIR="$work_dir/precompiled" \
        CLANG_MODULE_CACHE_PATH="$work_dir/module-cache" \
        CONFIGURATION_BUILD_DIR="$product_dir" DWARF_DSYM_FOLDER_PATH="$product_dir" \
        DWARF_DSYM_FILE_NAME="$product.kext.dSYM" -quiet build

    kext="$product_dir/$product.kext"
    dsym="$product_dir/$product.kext.dSYM"
    executable="$kext/Contents/MacOS/$product"
    symbols="$dsym/Contents/Resources/DWARF/$product"
    [ -f "$executable" ] && [ -f "$symbols" ] || { echo "Missing kext or dSYM ($configuration)." >&2; exit 1; }
    plutil -lint "$kext/Contents/Info.plist"
    [ "$(/usr/libexec/PlistBuddy -c 'Print CFBundleIdentifier' "$kext/Contents/Info.plist")" = "com.adamza.$product" ]
    built_version=$(/usr/libexec/PlistBuddy -c 'Print CFBundleVersion' "$kext/Contents/Info.plist")
    case "$built_version" in ''|*[!0-9.]*) echo "Unexpected version: $built_version" >&2; exit 1;; esac
    [ -z "$version" ] || [ "$version" = "$built_version" ] || { echo "Configuration versions differ." >&2; exit 1; }
    version=$built_version
    lipo "$executable" -verify_arch x86_64
    kext_uuid=$(dwarfdump --uuid "$executable" | awk '/^UUID:/ {print $2, $3}')
    dsym_uuid=$(dwarfdump --uuid "$symbols" | awk '/^UUID:/ {print $2, $3}')
    [ -n "$kext_uuid" ] && [ "$kext_uuid" = "$dsym_uuid" ] || { echo "dSYM UUID mismatch ($configuration)." >&2; exit 1; }

    suffix=$(printf '%s' "$configuration" | tr '[:lower:]' '[:upper:]')
    archive="$work_dir/archives/$product-$version-$suffix.zip"
    (cd "$product_dir" && zip -q -r -y "$archive" "$product.kext" "$product.kext.dSYM")
    unzip -tq "$archive"
done

# Both archives must be valid before publishing either; preserve existing archives.
for suffix in DEBUG RELEASE; do
    destination="$output_dir/$product-$version-$suffix.zip"
    [ ! -e "$destination" ] && [ ! -L "$destination" ] || { echo "Already exists: $destination" >&2; exit 1; }
done
for suffix in DEBUG RELEASE; do
    archive="$product-$version-$suffix.zip"
    mv -n "$work_dir/archives/$archive" "$output_dir/$archive"
    [ ! -e "$work_dir/archives/$archive" ] || { echo "Archive already exists: $output_dir/$archive" >&2; exit 1; }
    printf 'Created %s\n' "$output_dir/$archive"
done
