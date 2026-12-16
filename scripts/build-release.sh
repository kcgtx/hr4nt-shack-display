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
echo "Built $VER:"; ls -l dist
