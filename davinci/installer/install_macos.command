#!/bin/bash
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"
PKG="$DIR/SRAWStudio-Resolve-1.4.0-macOS-Universal-adhoc.pkg"
echo "=== Installing a7s3-plus SRAWStudio 1.4.0 for DaVinci Resolve (Universal macOS ad-hoc .pkg) ==="
xattr -dr com.apple.quarantine "$PKG" 2>/dev/null || true
sudo /usr/sbin/installer -pkg "$PKG" -target /
echo "=== Done! Restart DaVinci Resolve to use Sony 12-bit SRAW Reader (OpenFX) & Sony SRAW Importer. ==="
