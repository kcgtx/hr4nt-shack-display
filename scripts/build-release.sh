#!/usr/bin/env bash
# Builds the firmware and the release files into dist/.
# Usage: scripts/build-release.sh   (needs arduino-cli with the libraries in README.md)
set -euo pipefail
cd "$(dirname "$0")/.."
VER=$(grep -oP 'FW_VERSION = "\K[0-9.]+' firmware/HamDisplay/HamDisplay.ino)
ARDUINO_CLI=${ARDUINO_CLI:-arduino-cli}
rm -rf build dist && mkdir -p dist
"$ARDUINO_CLI" compile --fqbn esp32:esp32:esp32:PartitionScheme=min_spiffs --output-dir build firmware/HamDisplay
cp build/HamDisplay.ino.bin dist/HR4NT-ShackDisplay-update.bin
python3 -c "import sys;d=open('build/HamDisplay.ino.merged.bin','rb').read().rstrip(b'\xff');open('dist/HR4NT-ShackDisplay-$VER-full.bin','wb').write(d)"
printf '%s\n' "$VER" > dist/version.txt
# the browser installer page serves the full image from docs/
mkdir -p docs/firmware
# separate pieces, so a reinstall without erasing keeps the owner's Wi-Fi and settings
rm -f docs/firmware/*.bin
cp build/HamDisplay.ino.bootloader.bin docs/firmware/bootloader.bin
cp build/HamDisplay.ino.partitions.bin docs/firmware/partitions.bin
cp "$HOME/.arduino15/packages/esp32/hardware/esp32/3.0.7/tools/partitions/boot_app0.bin" docs/firmware/boot_app0.bin
cp build/HamDisplay.ino.bin docs/firmware/HR4NT-ShackDisplay-app.bin
python3 -c "import json;p='docs/manifest.json';m=json.load(open(p));m['version']='$VER';json.dump(m,open(p,'w'),indent=2);open(p,'a').write('\\n')"
echo "Built $VER:"; ls -l dist
