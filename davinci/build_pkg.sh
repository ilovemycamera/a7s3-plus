#!/bin/bash
# Builds an anonymous ad-hoc signed macOS Universal (arm64 + x86_64) .pkg installer
# for DaVinci Resolve (Free & Studio, macOS 13.0+):
#   1) /Library/OFX/Plugins/SRAWStudio.ofx.bundle
#      ("Sony 12-bit SRAW Reader" Apple Metal GPU OpenFX Generator & Color Node)
#   2) /Library/Application Support/Blackmagic Design/DaVinci Resolve/Workflow Integration Plugins/Sony SRAW Importer.py
#   3) /Library/Application Support/Blackmagic Design/DaVinci Resolve/Workflow Integration Plugins/SRAWStudio/sraw_resolve_tool
#
# Uses DaVinci Resolve's pre-installed Developer/OpenFX SDK headers (zero external downloads).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

VERSION="1.5.1"
BUNDLE_ID="org.a7s3plus.resolve.SRAWStudio"
PKG_ID="org.a7s3plus.resolve.SRAWStudio.pkg"
MIN_MACOS="${MIN_MACOS:-13.0}"

SIGN_APP_IDENTITY="${SIGN_APP_IDENTITY:--}"
SIGN_INSTALLER_IDENTITY="${SIGN_INSTALLER_IDENTITY:-}"
NOTARY_PROFILE="${NOTARY_PROFILE:-}"

if [ "$SIGN_APP_IDENTITY" = "-" ]; then
    OUT_DIR="${OUT_DIR:-$SCRIPT_DIR/installer}"
    PKG_BASENAME="SRAWStudio-Resolve-${VERSION}-macOS-Universal-adhoc.pkg"
else
    OUT_DIR="${OUT_DIR:-$SCRIPT_DIR/dist}"
    PKG_BASENAME="SRAWStudio-Resolve-${VERSION}-macOS-Universal.pkg"
fi

STAGE_DIR="${STAGE_DIR:-$SCRIPT_DIR/build/pkg-stage-${VERSION}}"
FINAL_PKG="$OUT_DIR/$PKG_BASENAME"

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
        minos="$(otool -arch "$arch" -l "$bin" | awk '/cmd LC_BUILD_VERSION/{f=1} f && /minos / && !p{print $2; p=1}')"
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

rm -rf "$STAGE_DIR"
mkdir -p "$STAGE_DIR" "$OUT_DIR"

echo "==> Building Universal SRAWStudio.ofx.bundle + sraw_resolve_tool & running ASan/Metal/OpenFX self-tests"
python3 "$SCRIPT_DIR/build_davinci_plugin.py" --out "$STAGE_DIR/compile"

OFX_BUNDLE="$STAGE_DIR/compile/SRAWStudio.ofx.bundle"
TOOL_BIN="$STAGE_DIR/compile/sraw_resolve_tool"

echo "==> Preflight-checking Universal Mach-O binaries (arch, minOS, system frameworks only)"
verify_macho_universal "$OFX_BUNDLE/Contents/MacOS/SRAWStudio.ofx"
verify_macho_universal "$TOOL_BIN"

xattr -cr "$OFX_BUNDLE" "$TOOL_BIN" 2>/dev/null || true
if [ "$SIGN_APP_IDENTITY" = "-" ]; then
    codesign --force --sign - --identifier "$BUNDLE_ID" "$OFX_BUNDLE/Contents/MacOS/SRAWStudio.ofx"
    codesign --force --sign - --identifier "$BUNDLE_ID" "$OFX_BUNDLE"
    codesign --force --sign - --identifier "${BUNDLE_ID}.tool" "$TOOL_BIN"
else
    codesign --force --sign "$SIGN_APP_IDENTITY" --timestamp --options runtime "$OFX_BUNDLE/Contents/MacOS/SRAWStudio.ofx"
    codesign --force --sign "$SIGN_APP_IDENTITY" --timestamp --options runtime "$OFX_BUNDLE"
    codesign --force --sign "$SIGN_APP_IDENTITY" --timestamp --options runtime "$TOOL_BIN"
fi
codesign --verify --deep --strict --verbose=2 "$OFX_BUNDLE"
codesign --verify --strict --verbose=2 "$TOOL_BIN"

echo "==> Staging DaVinci Resolve .pkg payload"
PKGROOT="$STAGE_DIR/pkgroot"
SCRIPTS="$STAGE_DIR/scripts"
RESOURCES="$STAGE_DIR/resources"
OFX_REL="Library/OFX/Plugins"
WF_REL="Library/Application Support/Blackmagic Design/DaVinci Resolve/Workflow Integration Plugins"

mkdir -p "$PKGROOT/$OFX_REL" "$PKGROOT/$WF_REL/SRAWStudio" "$SCRIPTS" "$RESOURCES"

ditto "$OFX_BUNDLE" "$PKGROOT/$OFX_REL/SRAWStudio.ofx.bundle"
cp "$TOOL_BIN" "$PKGROOT/$WF_REL/SRAWStudio/sraw_resolve_tool"
chmod 0755 "$PKGROOT/$WF_REL/SRAWStudio/sraw_resolve_tool"
cp "$SCRIPT_DIR/Sony SRAW Importer.py" "$PKGROOT/$WF_REL/Sony SRAW Importer.py"
chmod 0755 "$PKGROOT/$WF_REL/Sony SRAW Importer.py"

cat > "$SCRIPTS/preinstall" <<'EOF'
#!/bin/bash
set -euo pipefail
mkdir -p "/Library/OFX/Plugins"
mkdir -p "/Library/Application Support/Blackmagic Design/DaVinci Resolve/Workflow Integration Plugins/SRAWStudio"
rm -rf "/Library/OFX/Plugins/SRAWStudio.ofx.bundle"
exit 0
EOF
chmod 0755 "$SCRIPTS/preinstall"

cat > "$SCRIPTS/postinstall" <<'EOF'
#!/bin/bash
set -euo pipefail
OFX_DEST="/Library/OFX/Plugins/SRAWStudio.ofx.bundle"
WF_DIR="/Library/Application Support/Blackmagic Design/DaVinci Resolve/Workflow Integration Plugins"
chown -R root:wheel "$OFX_DEST"
chmod -R u+rwX,go+rX,go-w "$OFX_DEST"
xattr -dr com.apple.quarantine "$OFX_DEST" "$WF_DIR/Sony SRAW Importer.py" "$WF_DIR/SRAWStudio" 2>/dev/null || true
chmod 0755 "$WF_DIR/Sony SRAW Importer.py" "$WF_DIR/SRAWStudio/sraw_resolve_tool"
/usr/bin/codesign --verify --deep --strict "$OFX_DEST"
/usr/bin/codesign --verify --strict "$WF_DIR/SRAWStudio/sraw_resolve_tool"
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
		<string>Library/OFX/Plugins/SRAWStudio.ofx.bundle</string>
	</dict>
</array>
</plist>
PLIST

COMP_PKG="$STAGE_DIR/SRAWStudio-Resolve-component.pkg"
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
<h1>a7s3-plus 12-bit SRAW Studio ${VERSION} for DaVinci Resolve</h1>
<p>Installs native Universal (<code>arm64</code> + <code>x86_64</code>, ad-hoc signed) Sony 12-bit <code>.SRAW</code> (SRAW LT v3 <code>RDC7</code>, <code>RDC5</code>, <code>RDC4</code>, and SRAW HQ <code>RDC6</code>) support for DaVinci Resolve &amp; DaVinci Resolve Studio:</p>
<ul>
  <li><b>SRAWStudio.ofx.bundle</b> (<code>/Library/OFX/Plugins</code>): Direct Apple Metal GPU 32-bit float OpenFX <b>Sony 12-bit SRAW Reader</b> (GPU Bayer unpack + 8-frame GPU LRU cache) with <b>DaVinci Wide Gamut / DaVinci Intermediate</b>, <b>Sony S-Log3 / S-Gamut3.Cine</b>, <b>ACEScct / AP1</b>, <b>Sony S-Cinetone</b>, ISO, Exposure EV, Kelvin/Tint WB, Highlight Recovery, and <code>.cube</code> 3D LUT support.</li>
  <li><b>Sony SRAW Importer</b> (<code>Workspace &rarr; Workflow Integrations</code>): Batch Media Pool &amp; Timeline importer (lossless 16-bit CinemaDNG 1.4 for Resolve's Camera RAW tab, zero-bloat synced 48 kHz Audio timelines, and Gyroflow <code>.gcsv</code> export).</li>
</ul>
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
<h1>SRAWStudio ${VERSION} for DaVinci Resolve Installed</h1>
<ol>
  <li>Restart <b>DaVinci Resolve</b> if it is currently open.</li>
  <li><b>Live Metal OpenFX Reader:</b> Open <i>Effects &rarr; OpenFX &rarr; Generators (or Filters) &rarr; a7s3-plus RAW &rarr; Sony 12-bit SRAW Reader</i> and browse to any <code>.SRAW</code> clip in the Inspector.</li>
  <li><b>Batch Media Pool + Audio Import:</b> Open <i>Workspace &rarr; Workflow Integrations &rarr; Sony SRAW Importer</i> to import <code>.SRAW</code> clips with synced 48 kHz Broadcast WAV audio, CinemaDNG Camera RAW, and Gyroflow <code>.gcsv</code> telemetry.</li>
</ol>
</body>
</html>
EOF

DIST_XML="$STAGE_DIR/Distribution.xml"
cat > "$DIST_XML" <<EOF
<?xml version="1.0" encoding="utf-8" standalone="yes"?>
<installer-gui-script minSpecVersion="2">
    <title>a7s3-plus 12-bit SRAW Studio ${VERSION} - DaVinci Resolve</title>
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
        <line choice="srawresolve"/>
    </choices-outline>
    <choice id="srawresolve" title="SRAWStudio ${VERSION} for DaVinci Resolve" visible="false">
        <pkg-ref id="${PKG_ID}"/>
    </choice>
    <pkg-ref id="${PKG_ID}" version="${VERSION}" auth="Root">#SRAWStudio-Resolve-component.pkg</pkg-ref>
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

rm -f "$OUT_DIR"/SRAWStudio-Resolve-1.[234].*-macOS-Universal-adhoc.pkg* 2>/dev/null || true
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
echo "=== Installing a7s3-plus SRAWStudio ${VERSION} for DaVinci Resolve (Universal macOS ad-hoc .pkg) ==="
xattr -dr com.apple.quarantine "\$PKG" 2>/dev/null || true
sudo /usr/sbin/installer -pkg "\$PKG" -target /
echo "=== Done! Restart DaVinci Resolve to use Sony 12-bit SRAW Reader (OpenFX) & Sony SRAW Importer. ==="
EOF
    chmod 0755 "$HELPER"
fi

echo "==> Built Universal DaVinci Resolve Package: $FINAL_PKG"
echo "    SHA-256: $PKG_SHA"
echo "    Size:    $(du -h "$FINAL_PKG" | awk '{print $1}')"
