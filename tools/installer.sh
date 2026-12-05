#!/usr/bin/env bash
# Build the firmware and serve the browser installer at http://localhost:8000
# (Chrome allows Web Serial on localhost without HTTPS).
#
#   tools/installer.sh            build + serve
#   tools/installer.sh --no-serve build the site into ./site only
set -euo pipefail
cd "$(dirname "$0")/.."

esphome compile wake-on-pad.yaml

version=$(sed -n 's/^ *version: "\(.*\)"/\1/p' wake-on-pad.yaml | head -1)
rm -rf site && mkdir -p site
cp docs/index.html site/
cp .esphome/build/wake-on-pad/build/firmware.factory.bin site/wake-on-pad.factory.bin

cat > site/manifest.json <<JSON
{
  "name": "Wake-on-Pad",
  "version": "${version}",
  "new_install_prompt_erase": true,
  "builds": [
    {
      "chipFamily": "ESP32",
      "improv": true,
      "parts": [{ "path": "wake-on-pad.factory.bin", "offset": 0 }]
    }
  ]
}
JSON

echo "Site in ./site (firmware ${version})"
[[ "${1:-}" == "--no-serve" ]] && exit 0
echo "Open http://localhost:8000 in Chrome. Ctrl-C to stop."
python3 -m http.server 8000 --bind 127.0.0.1 --directory site
