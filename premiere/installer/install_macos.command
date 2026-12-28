#!/bin/bash
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"
PKG="$DIR/SRAWImporter-1.5.0-macOS-Universal-adhoc.pkg"
echo "=== Installing a7s3-plus SRAWImporter 1.5.0 Suite (Universal macOS ad-hoc .pkg) ==="
xattr -dr com.apple.quarantine "$PKG" 2>/dev/null || true
sudo /usr/sbin/installer -pkg "$PKG" -target /
echo "=== Done! Restart Adobe Premiere Pro to use SRAWImporter 1.5.0 & Effect Controls Source Settings. ==="
