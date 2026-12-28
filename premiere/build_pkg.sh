#!/bin/bash
# Builds an anonymous ad-hoc signed macOS Universal (arm64 + x86_64) .pkg installer
# for SRAWImporter.bundle (macOS 13.0+, Adobe Premiere Pro, After Effects & Media Encoder).
#
# By default, produces a 100% certificate-free ad-hoc installer in:
#   premiere/installer/SRAWImporter-1.2.0-macOS-Universal-adhoc.pkg
#   premiere/installer/install_macos.command
#
# Installs system-wide to:
#   /Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore/SRAWImporter.bundle
#
# Optional environment overrides (for users building locally):
#   PR_SDK_HEADERS          Path to Adobe Premiere Pro C++ SDK Examples/Headers
#   MIN_MACOS=13.0          Minimum macOS deployment target
#   OUT_DIR                 Output directory (default: <repo>/premiere/installer)
#   SIGN_APP_IDENTITY       Optional codesign identity (default: "-" ad-hoc)
#   SIGN_INSTALLER_IDENTITY Optional productsign identity (default: ad-hoc unsigned pkg)
#   NOTARY_PROFILE          Optional notarytool Keychain profile
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

VERSION="1.2.0"
BUNDLE_ID="org.a7s3plus.premiere.SRAWImporter"
PKG_ID="org.a7s3plus.premiere.SRAWImporter.pkg"
BUNDLE_NAME="SRAWImporter.bundle"
MIN_MACOS="${MIN_MACOS:-13.0}"

SIGN_APP_IDENTITY="${SIGN_APP_IDENTITY:--}"
SIGN_INSTALLER_IDENTITY="${SIGN_INSTALLER_IDENTITY:-}"
NOTARY_PROFILE="${NOTARY_PROFILE:-}"

if [ "$SIGN_APP_IDENTITY" = "-" ]; then
    OUT_DIR="${OUT_DIR:-$SCRIPT_DIR/installer}"
    PKG_BASENAME="SRAWImporter-${VERSION}-macOS-Universal-adhoc.pkg"
else
    OUT_DIR="${OUT_DIR:-$SCRIPT_DIR/dist}"
    PKG_BASENAME="SRAWImporter-${VERSION}-macOS-Universal.pkg"
fi

STAGE_DIR="${STAGE_DIR:-$SCRIPT_DIR/build/pkg-stage-${VERSION}}"
FINAL_PKG="$OUT_DIR/$PKG_BASENAME"

resolve_pr_sdk_headers() {
    if [ -n "${PR_SDK_HEADERS:-}" ] && [ -f "$PR_SDK_HEADERS/PrSDKImport.h" ]; then
        (cd "$PR_SDK_HEADERS" && pwd)
        return 0
    fi
    local cand
    for cand in \
        "$SCRIPT_DIR/sdk/Headers" \
        "$SCRIPT_DIR/sdk/Examples/Headers"; do
        if [ -f "$cand/PrSDKImport.h" ]; then
            (cd "$cand" && pwd)
            return 0
        fi
    done

    local search_root found
    for search_root in "$HOME/Developer" "$HOME/Downloads" "$HOME/Documents"; do
        if [ -d "$search_root" ]; then
            found="$(find "$search_root" -maxdepth 8 -path "*Premiere Pro * C++ SDK/Examples/Headers/PrSDKImport.h" -print -quit 2>/dev/null || true)"
            if [ -n "$found" ]; then
                dirname "$found"
                return 0
            fi
        fi
    done

    echo "error: Adobe Premiere Pro C++ SDK Examples/Headers (PrSDKImport.h) not found." >&2
    echo "       Copy Examples/Headers into premiere/sdk/Headers or set PR_SDK_HEADERS=/path/to/Examples/Headers" >&2
    exit 1
}

verify_macho_universal() {
    local bin="$1"
    local label
    label="$(basename "$bin")"
    local archs
    archs="$(lipo -archs "$bin")"
    if [ "$archs" != "x86_64 arm64" ] && [ "$archs" != "arm64 x86_64" ]; then
        echo "error: expected universal (arm64 + x86_64) in $label, got '$archs'" >&2
        exit 1
    fi

    for arch in arm64 x86_64; do
        local minos
        minos="$(otool -arch "$arch" -l "$bin" | awk '/cmd LC_BUILD_VERSION/{f=1} f && /minos /{print $2; exit}')"
        if [ -z "$minos" ]; then
            echo "error: missing LC_BUILD_VERSION minos for $arch in $label" >&2
            exit 1
        fi
        local major="${minos%%.*}"
        local req_major="${MIN_MACOS%%.*}"
        if [ "$major" -gt "$req_major" ]; then
            echo "error: $label ($arch) requires macOS $minos > target $MIN_MACOS" >&2
            exit 1
        fi

        while IFS= read -r dep; do
            [ -z "$dep" ] && continue
            case "$dep" in
                /System/Library/Frameworks/*|/usr/lib/*) ;;
                *)
                    echo "error: disallowed non-system dependency in $label ($arch): $dep" >&2
                    exit 1
                    ;;
            esac
        done < <(otool -arch "$arch" -L "$bin" | tail -n +2 | awk '{print $1}')
    done
}

PR_HEADERS="$(resolve_pr_sdk_headers)"
echo "==> Preparing SRAWImporter ${VERSION} Universal build (mode=$([ "$SIGN_APP_IDENTITY" = "-" ] && echo "ad-hoc" || echo "custom-sign"), minOS=${MIN_MACOS})"

PLUGIN="$STAGE_DIR/$BUNDLE_NAME"
rm -rf "$STAGE_DIR"
mkdir -p "$STAGE_DIR" "$OUT_DIR" \
         "$PLUGIN/Contents/MacOS" \
         "$PLUGIN/Contents/Resources"

SDKROOT="$(xcrun --sdk macosx --show-sdk-path)"
COMMON_FLAGS=(
    xcrun clang++ -std=c++17 -O3 -fobjc-arc
    -mmacosx-version-min="$MIN_MACOS"
    -isysroot "$SDKROOT"
    -Wall -Wextra -Wno-deprecated-declarations -Wno-unused-parameter -Wno-reorder-ctor
    "-ffile-prefix-map=$REPO_ROOT=."
    "-ffile-prefix-map=$PR_HEADERS=/prsdk"
    "-ffile-prefix-map=$STAGE_DIR=/stage"
    "-ffile-prefix-map=$HOME=/builder"
    -DPRMAC_ENV=1 -DMAC_ENV=1
    -I "$PR_HEADERS"
    -I "$SCRIPT_DIR"
    -framework CoreFoundation
    -framework CoreGraphics
    -framework Foundation
    -framework AppKit
    -framework Metal
)

echo "==> Compiling Universal (arm64 + x86_64) SRAWImporter.bundle"
"${COMMON_FLAGS[@]}" \
    -arch arm64 -arch x86_64 \
    -bundle -fvisibility=hidden \
    "$SCRIPT_DIR/sraw_importer.cpp" \
    "$SCRIPT_DIR/sraw_metal_ui.mm" \
    -o "$PLUGIN/Contents/MacOS/SRAWImporter"

strip -x "$PLUGIN/Contents/MacOS/SRAWImporter"
chmod 0755 "$PLUGIN/Contents/MacOS/SRAWImporter"
nm -arch arm64 -gU "$PLUGIN/Contents/MacOS/SRAWImporter" | grep -q "_xImportEntry"
nm -arch x86_64 -gU "$PLUGIN/Contents/MacOS/SRAWImporter" | grep -q "_xImportEntry"

echo "==> Compiling Universal sraw_tool verifier"
"${COMMON_FLAGS[@]}" \
    -DSRAW_CLI_TOOL=1 \
    -arch arm64 -arch x86_64 \
    "$SCRIPT_DIR/sraw_tool.cpp" \
    "$SCRIPT_DIR/sraw_metal_ui.mm" \
    -o "$STAGE_DIR/sraw_tool"

echo "==> Writing Info.plist, PkgInfo, and PiPL resource (Rez)"
cat > "$PLUGIN/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleDevelopmentRegion</key>
	<string>English</string>
	<key>CFBundleExecutable</key>
	<string>SRAWImporter</string>
	<key>CFBundleIdentifier</key>
	<string>${BUNDLE_ID}</string>
	<key>CFBundleInfoDictionaryVersion</key>
	<string>6.0</string>
	<key>CFBundleName</key>
	<string>SRAWImporter</string>
	<key>CFBundlePackageType</key>
	<string>BNDL</string>
	<key>CFBundleShortVersionString</key>
	<string>${VERSION}</string>
	<key>CFBundleSignature</key>
	<string>????</string>
	<key>CFBundleSupportedPlatforms</key>
	<array>
		<string>MacOSX</string>
	</array>
	<key>CFBundleVersion</key>
	<string>${VERSION}</string>
	<key>CSResourcesFileMapped</key>
	<true/>
	<key>LSMinimumSystemVersion</key>
	<string>${MIN_MACOS}</string>
</dict>
</plist>
EOF
printf 'BNDL????' > "$PLUGIN/Contents/PkgInfo"

cat > "$STAGE_DIR/SRAWImporter.r" <<'REZ'
type 'IMPT' {
    longint;
};
resource 'IMPT' (1000) {
    0x53524157 /* 'SRAW' */
};
REZ
xcrun Rez -useDF "$STAGE_DIR/SRAWImporter.r" -o "$PLUGIN/Contents/Resources/SRAWImporter.rsrc"

echo "==> Preflight-checking Universal Mach-O binaries (arch, minOS, system dylibs only)"
verify_macho_universal "$PLUGIN/Contents/MacOS/SRAWImporter"
verify_macho_universal "$STAGE_DIR/sraw_tool"

xattr -cr "$PLUGIN" 2>/dev/null || true
if [ "$SIGN_APP_IDENTITY" = "-" ]; then
    echo "==> Applying certificate-free ad-hoc code signature to Universal SRAWImporter.bundle"
    codesign --force --sign - --identifier "$BUNDLE_ID" "$PLUGIN/Contents/MacOS/SRAWImporter"
    codesign --force --sign - --identifier "$BUNDLE_ID" "$PLUGIN"
else
    echo "==> Signing SRAWImporter.bundle with custom identity"
    codesign --force --sign "$SIGN_APP_IDENTITY" --timestamp --options runtime "$PLUGIN/Contents/MacOS/SRAWImporter"
    codesign --force --sign "$SIGN_APP_IDENTITY" --timestamp --options runtime "$PLUGIN"
fi
codesign --verify --deep --strict --verbose=2 "$PLUGIN"

echo "==> Smoke-testing Universal SRAWImporter.bundle (codec + 3D LUT + Metal GPU + Premiere ABI)"
"$STAGE_DIR/sraw_tool" --self-test
"$STAGE_DIR/sraw_tool" --make-test-lt "$STAGE_DIR/verify_lt.sraw" 6 4288 2848
"$STAGE_DIR/sraw_tool" --test-plugin "$PLUGIN/Contents/MacOS/SRAWImporter" "$STAGE_DIR/verify_lt.sraw"

if [ "$SIGN_APP_IDENTITY" != "-" ] && [ -n "$NOTARY_PROFILE" ]; then
    NOTARY_ZIP="$STAGE_DIR/SRAWImporter-${VERSION}-bundle-notary.zip"
    ditto -c -k --keepParent "$PLUGIN" "$NOTARY_ZIP"
    xcrun notarytool submit "$NOTARY_ZIP" --keychain-profile "$NOTARY_PROFILE" --wait
    xcrun stapler staple "$PLUGIN" || true
fi

echo "==> Staging .pkg payload and postinstall verification scripts"
PKGROOT="$STAGE_DIR/pkgroot"
SCRIPTS="$STAGE_DIR/scripts"
RESOURCES="$STAGE_DIR/resources"
DEST_REL="Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore"
mkdir -p "$PKGROOT/$DEST_REL" "$SCRIPTS" "$RESOURCES"

ditto "$PLUGIN" "$PKGROOT/$DEST_REL/$BUNDLE_NAME"

(
    cd "$PKGROOT/$DEST_REL/$BUNDLE_NAME"
    find . -type f | LC_ALL=C sort | while IFS= read -r rel; do
        shasum -a 256 "${rel#./}"
    done
) > "$SCRIPTS/plugin.sha256"

cat > "$SCRIPTS/preinstall" <<EOF
#!/bin/bash
set -euo pipefail
DEST_DIR="/Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore"
mkdir -p "\$DEST_DIR"
rm -rf "\$DEST_DIR/${BUNDLE_NAME}"
exit 0
EOF
chmod 0755 "$SCRIPTS/preinstall"

cat > "$SCRIPTS/postinstall" <<EOF
#!/bin/bash
set -euo pipefail
PLUGIN_DEST="/Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore/${BUNDLE_NAME}"
SCRIPT_DIR="\$(cd "\$(dirname "\$0")" && pwd)"
chown -R root:wheel "\$PLUGIN_DEST"
chmod -R u+rwX,go+rX,go-w "\$PLUGIN_DEST"
xattr -dr com.apple.quarantine "\$PLUGIN_DEST" 2>/dev/null || true
/usr/bin/touch "\$PLUGIN_DEST"
(
    cd "\$PLUGIN_DEST"
    /usr/bin/shasum -a 256 -c "\$SCRIPT_DIR/plugin.sha256" >/dev/null
)
/usr/bin/codesign --verify --deep --strict "\$PLUGIN_DEST"
exit 0
EOF
chmod 0755 "$SCRIPTS/postinstall"

COMP_PLIST="$STAGE_DIR/component.plist"
cat > "$COMP_PLIST" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<array>
	<dict>
		<key>BundleHasStrictIdentifier</key>
		<false/>
		<key>BundleIsRelocatable</key>
		<false/>
		<key>BundleIsVersionChecked</key>
		<false/>
		<key>BundleOverwriteAction</key>
		<string>upgrade</string>
		<key>RootRelativeBundlePath</key>
		<string>Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore/SRAWImporter.bundle</string>
	</dict>
</array>
</plist>
PLIST

COMP_PKG="$STAGE_DIR/SRAWImporter-component.pkg"
pkgbuild \
    --root "$PKGROOT" \
    --component-plist "$COMP_PLIST" \
    --scripts "$SCRIPTS" \
    --identifier "$PKG_ID" \
    --version "$VERSION" \
    --min-os-version "$MIN_MACOS" \
    --compression latest \
    --install-location "/" \
    "$COMP_PKG"

cat > "$RESOURCES/welcome.html" <<EOF
<!DOCTYPE html>
<html lang="en">
<head><meta charset="utf-8"><style>
body { font-family: -apple-system, BlinkMacSystemFont, "SF Pro Text", sans-serif; font-size: 13px; line-height: 1.5; color: #222; }
h1 { font-size: 18px; margin-bottom: 8px; }
ul { padding-left: 18px; }
code { background: #f2f2f4; padding: 1px 4px; border-radius: 3px; }
</style></head>
<body>
<h1>a7s3-plus 12-bit SRAW Importer ${VERSION} for Adobe Premiere Pro</h1>
<p>Installs <b>SRAWImporter.bundle</b> (Universal Apple Silicon &amp; Intel, ad-hoc signed) for native 12-bit <code>.SRAW</code> (SRAW LT &amp; SRAW HQ) timeline editing in Adobe Premiere Pro, After Effects, and Media Encoder:</p>
<ul>
  <li><b>Apple Metal GPU Compute</b> 32-bit float Malvar-He-Cutler demosaicing &amp; highlight recovery</li>
  <li><b>Interactive Source Settings</b> with 60 FPS Metal preview, RGB phosphor waveform scope, Exposure EV, Kelvin/Tint WB, and <code>.cube</code> 3D LUT loader</li>
  <li><b>Unlimited 48 kHz Stereo Audio</b> (embedded AUD3 stream &amp; Broadcast WAV) + SMPTE Timecode</li>
</ul>
<p>Destination: <code>/Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore/SRAWImporter.bundle</code></p>
</body>
</html>
EOF

cat > "$RESOURCES/conclusion.html" <<EOF
<!DOCTYPE html>
<html lang="en">
<head><meta charset="utf-8"><style>
body { font-family: -apple-system, BlinkMacSystemFont, "SF Pro Text", sans-serif; font-size: 13px; line-height: 1.5; color: #222; }
h1 { font-size: 18px; margin-bottom: 8px; }
ol { padding-left: 18px; }
code { background: #f2f2f4; padding: 1px 4px; border-radius: 3px; }
</style></head>
<body>
<h1>SRAWImporter ${VERSION} Installed Successfully</h1>
<ol>
  <li>Restart <b>Adobe Premiere Pro</b> if it is currently open.</li>
  <li>Import any 12-bit <code>.SRAW</code> clip directly onto your timeline.</li>
  <li>Right-click the clip and choose <b>Source Settings...</b> to adjust RAW Exposure, Kelvin/Tint, Highlight Recovery, S-Log3 / Rec.709, and <code>.cube</code> 3D LUTs with live Metal waveform scopes.</li>
</ol>
</body>
</html>
EOF

DIST_XML="$STAGE_DIR/Distribution.xml"
cat > "$DIST_XML" <<EOF
<?xml version="1.0" encoding="utf-8" standalone="yes"?>
<installer-gui-script minSpecVersion="2">
    <title>a7s3-plus 12-bit SRAW Importer ${VERSION} - Adobe Premiere Pro</title>
    <welcome file="welcome.html" mime-type="text/html"/>
    <conclusion file="conclusion.html" mime-type="text/html"/>
    <options customize="never" require-scripts="true" hostArchitectures="arm64,x86_64" rootVolumeOnly="true"/>
    <domains enable_anywhere="false" enable_currentUserHome="false" enable_localSystem="true"/>
    <volume-check>
        <allowed-os-versions>
            <os-version min="${MIN_MACOS}"/>
        </allowed-os-versions>
    </volume-check>
    <choices-outline>
        <line choice="srawimporter"/>
    </choices-outline>
    <choice id="srawimporter" title="SRAWImporter ${VERSION}" visible="false">
        <pkg-ref id="${PKG_ID}"/>
    </choice>
    <pkg-ref id="${PKG_ID}" version="${VERSION}" auth="Root">#SRAWImporter-component.pkg</pkg-ref>
</installer-gui-script>
EOF

if [ -n "$SIGN_INSTALLER_IDENTITY" ]; then
    UNSIGNED_PKG="$STAGE_DIR/${PKG_BASENAME%.pkg}-unsigned.pkg"
    productbuild \
        --distribution "$DIST_XML" \
        --package-path "$STAGE_DIR" \
        --resources "$RESOURCES" \
        "$UNSIGNED_PKG"
    productsign --sign "$SIGN_INSTALLER_IDENTITY" --timestamp "$UNSIGNED_PKG" "$FINAL_PKG"
    if [ -n "$NOTARY_PROFILE" ]; then
        xcrun notarytool submit "$FINAL_PKG" --keychain-profile "$NOTARY_PROFILE" --wait
        xcrun stapler staple "$FINAL_PKG"
    fi
else
    productbuild \
        --distribution "$DIST_XML" \
        --package-path "$STAGE_DIR" \
        --resources "$RESOURCES" \
        "$FINAL_PKG"
fi

xattr -cr "$FINAL_PKG" 2>/dev/null || true
PKG_SHA="$(shasum -a 256 "$FINAL_PKG" | awk '{print $1}')"
printf '%s  %s\n' "$PKG_SHA" "$PKG_BASENAME" > "${FINAL_PKG}.sha256"

if [ "$SIGN_APP_IDENTITY" = "-" ]; then
    HELPER="$OUT_DIR/install_macos.command"
    cat > "$HELPER" <<EOF
#!/bin/bash
set -euo pipefail
DIR="\$(cd "\$(dirname "\$0")" && pwd)"
PKG="\$DIR/${PKG_BASENAME}"
echo "=== Installing a7s3-plus SRAWImporter ${VERSION} (Universal macOS ad-hoc .pkg) ==="
xattr -dr com.apple.quarantine "\$PKG" 2>/dev/null || true
sudo /usr/sbin/installer -pkg "\$PKG" -target /
echo "=== Done! Restart Adobe Premiere Pro to use SRAWImporter ${VERSION}. ==="
EOF
    chmod 0755 "$HELPER"
fi

echo "==> Built Universal macOS Package: $FINAL_PKG"
echo "    SHA-256: $PKG_SHA"
echo "    Size:    $(du -h "$FINAL_PKG" | awk '{print $1}')"
