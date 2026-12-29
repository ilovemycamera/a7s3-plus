#!/bin/bash
# Builds an anonymous ad-hoc signed macOS Universal (arm64 + x86_64) .pkg installer
# for the Sony 12-bit SRAW Premiere Pro & After Effects Suite v1.5.1 (macOS 13.0+):
#   1) /Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore/SRAWImporter.bundle
#   2) /Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore/SRAWSourceSettings.plugin
#      (Dockable Effect Controls -> Source tab: ISO, Eyedropper Kelvin/Tint WB, EV, S-Cinetone/S-Log3/Rec.709, 3D LUT)
#   3) /Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore/SRAWControls.plugin
#      (Video Effects -> Sony SRAW -> Sony SRAW Controls: 32-bit float timeline grading effect)
#
# By default, produces a 100% certificate-free ad-hoc installer in:
#   premiere/installer/SRAWImporter-1.5.1-macOS-Universal-adhoc.pkg
#   premiere/installer/install_macos.command
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

VERSION="1.5.1"
IMPORTER_ID="org.a7s3plus.premiere.SRAWImporter"
SRCFX_ID="org.a7s3plus.premiere.SRAWSourceSettings"
CTRLFX_ID="org.a7s3plus.premiere.SRAWControls"
PKG_ID="org.a7s3plus.premiere.SRAWImporter.pkg"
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

echo "==> Building Universal SRAWImporter ${VERSION} suite & running ASan/Metal/Premiere ABI self-tests"
python3 "$SCRIPT_DIR/build_premiere_plugin.py" --out "$STAGE_DIR/compile"

IMP_BUNDLE="$STAGE_DIR/compile/SRAWImporter.bundle"
SRCFX_BUNDLE="$STAGE_DIR/compile/SRAWSourceSettings.plugin"
CTRLFX_BUNDLE="$STAGE_DIR/compile/SRAWControls.plugin"
TOOL_BIN="$STAGE_DIR/compile/sraw_tool"

echo "==> Preflight-checking Universal Mach-O binaries (arch, minOS, system dylibs only)"
verify_macho_universal "$IMP_BUNDLE/Contents/MacOS/SRAWImporter"
verify_macho_universal "$SRCFX_BUNDLE/Contents/MacOS/SRAWSourceSettings"
verify_macho_universal "$CTRLFX_BUNDLE/Contents/MacOS/SRAWControls"
verify_macho_universal "$TOOL_BIN"

xattr -cr "$IMP_BUNDLE" "$SRCFX_BUNDLE" "$CTRLFX_BUNDLE" 2>/dev/null || true
sign_one() {
    local bpath="$1"
    local ename="$2"
    local bid="$3"
    if [ "$SIGN_APP_IDENTITY" = "-" ]; then
        codesign --force --sign - --identifier "$bid" "$bpath/Contents/MacOS/$ename"
        codesign --force --sign - --identifier "$bid" "$bpath"
    else
        codesign --force --sign "$SIGN_APP_IDENTITY" --timestamp --options runtime "$bpath/Contents/MacOS/$ename"
        codesign --force --sign "$SIGN_APP_IDENTITY" --timestamp --options runtime "$bpath"
    fi
    codesign --verify --deep --strict --verbose=2 "$bpath"
}

sign_one "$IMP_BUNDLE" "SRAWImporter" "$IMPORTER_ID"
sign_one "$SRCFX_BUNDLE" "SRAWSourceSettings" "$SRCFX_ID"
sign_one "$CTRLFX_BUNDLE" "SRAWControls" "$CTRLFX_ID"

echo "==> Smoke-testing Universal SRAWImporter.bundle on RDC7 LTv3 + RDC5 LTv2 + RDC4 LT + RDC6 HQ"
"$TOOL_BIN" --self-test
"$TOOL_BIN" --make-test-lt "$STAGE_DIR/verify_lt.sraw" 6 4288 2848
"$TOOL_BIN" --test-plugin "$IMP_BUNDLE/Contents/MacOS/SRAWImporter" "$STAGE_DIR/verify_lt.sraw"

echo "==> Staging .pkg payload and postinstall verification scripts"
PKGROOT="$STAGE_DIR/pkgroot"
SCRIPTS="$STAGE_DIR/scripts"
RESOURCES="$STAGE_DIR/resources"
DEST_REL="Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore"
mkdir -p "$PKGROOT/$DEST_REL" "$SCRIPTS" "$RESOURCES"

ditto "$IMP_BUNDLE" "$PKGROOT/$DEST_REL/SRAWImporter.bundle"
ditto "$SRCFX_BUNDLE" "$PKGROOT/$DEST_REL/SRAWSourceSettings.plugin"
ditto "$CTRLFX_BUNDLE" "$PKGROOT/$DEST_REL/SRAWControls.plugin"

(
    cd "$PKGROOT/$DEST_REL"
    find SRAWImporter.bundle SRAWSourceSettings.plugin SRAWControls.plugin -type f | LC_ALL=C sort | while IFS= read -r rel; do
        shasum -a 256 "$rel"
    done
) > "$SCRIPTS/plugins.sha256"

cat > "$SCRIPTS/preinstall" <<'EOF'
#!/bin/bash
set -euo pipefail
DEST_DIR="/Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore"
mkdir -p "$DEST_DIR"
rm -rf "$DEST_DIR/SRAWImporter.bundle" \
       "$DEST_DIR/SRAWSourceSettings.plugin" \
       "$DEST_DIR/SRAWControls.plugin"
for dup in "$DEST_DIR"/*/SRAWImporter.bundle; do
    if [ -e "$dup" ]; then
        rm -rf "$dup" 2>/dev/null || true
    fi
done
exit 0
EOF
chmod 0755 "$SCRIPTS/preinstall"

cat > "$SCRIPTS/postinstall" <<'EOF'
#!/bin/bash
set -euo pipefail
DEST_DIR="/Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
for b in SRAWImporter.bundle SRAWSourceSettings.plugin SRAWControls.plugin; do
    chown -R root:wheel "$DEST_DIR/$b"
    chmod -R u+rwX,go+rX,go-w "$DEST_DIR/$b"
    xattr -dr com.apple.quarantine "$DEST_DIR/$b" 2>/dev/null || true
    /usr/bin/touch "$DEST_DIR/$b"
done
(
    cd "$DEST_DIR"
    /usr/bin/shasum -a 256 -c "$SCRIPT_DIR/plugins.sha256" >/dev/null
)
for b in SRAWImporter.bundle SRAWSourceSettings.plugin SRAWControls.plugin; do
    /usr/bin/codesign --verify --deep --strict "$DEST_DIR/$b"
done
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
		<string>Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore/SRAWSourceSettings.plugin</string>
	</dict>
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
		<string>Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore/SRAWControls.plugin</string>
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
<h1>a7s3-plus 12-bit SRAW Suite ${VERSION} for Adobe Premiere Pro &amp; After Effects</h1>
<p>Installs Universal (<code>arm64</code> + <code>x86_64</code>, ad-hoc signed) native 12-bit <code>.SRAW</code> (SRAW LT v3 <code>RDC7</code>, <code>RDC5</code>, <code>RDC4</code>, and SRAW HQ <code>RDC6</code>) editing &amp; grading plugins:</p>
<ul>
  <li><b>SRAWImporter.bundle</b>: Apple Metal GPU 32-bit float Malvar-He-Cutler 5&times;5 demosaicing, calibrated Sony IMX510 <b>S-Cinetone</b> / <b>S-Log3</b> / <b>Rec.709</b> color science, SMPTE Timecode, and synced 48 kHz audio (companion <code>.MP4</code> LPCM, <code>.WAV</code>, and embedded <code>AUD3</code>).</li>
  <li><b>SRAWSourceSettings.plugin</b>: Native dockable <b>Effect Controls &rarr; Source</b> tab for pre-debayer 12-bit RAW <b>ISO</b>, <b>1-Click Eyedropper White Balance (Kelvin &amp; Tint)</b>, <b>Exposure EV</b>, <b>Highlight Recovery</b>, <b>Contrast / Saturation</b>, <b>.cube 3D LUT</b>, and live RGB Waveform scope.</li>
  <li><b>SRAWControls.plugin</b>: Real-time 32-bit float timeline grading effect (<i>Effects &rarr; Video Effects &rarr; Sony SRAW &rarr; Sony SRAW Controls</i>).</li>
</ul>
<p>Destination: <code>/Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore/</code></p>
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
<h1>SRAWImporter ${VERSION} Suite Installed Successfully</h1>
<ol>
  <li>Restart <b>Adobe Premiere Pro</b> if it is currently open.</li>
  <li>Import any 12-bit <code>.SRAW</code> clip onto your timeline (companion <code>.MP4</code> / <code>.WAV</code> 48 kHz audio links automatically).</li>
  <li>Open the <b>Effect Controls</b> panel and click the <b>Source</b> tab at the top to adjust 12-bit RAW <b>ISO</b>, <b>White Balance Eyedropper / Kelvin / Tint</b>, <b>Exposure EV</b>, <b>Sony S-Cinetone / S-Log3</b>, and <b>.cube 3D LUTs</b> in real time!</li>
</ol>
</body>
</html>
EOF

DIST_XML="$STAGE_DIR/Distribution.xml"
cat > "$DIST_XML" <<EOF
<?xml version="1.0" encoding="utf-8" standalone="yes"?>
<installer-gui-script minSpecVersion="2">
    <title>a7s3-plus 12-bit SRAW Suite ${VERSION} - Adobe Premiere Pro</title>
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

rm -f "$OUT_DIR"/SRAWImporter-1.[234].*-macOS-Universal-adhoc.pkg* 2>/dev/null || true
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
echo "=== Installing a7s3-plus SRAWImporter ${VERSION} Suite (Universal macOS ad-hoc .pkg) ==="
xattr -dr com.apple.quarantine "\$PKG" 2>/dev/null || true
sudo /usr/sbin/installer -pkg "\$PKG" -target /
echo "=== Done! Restart Adobe Premiere Pro to use SRAWImporter ${VERSION} & Effect Controls Source Settings. ==="
EOF
    chmod 0755 "$HELPER"
fi

echo "==> Built Universal macOS Package: $FINAL_PKG"
echo "    SHA-256: $PKG_SHA"
echo "    Size:    $(du -h "$FINAL_PKG" | awk '{print $1}')"
