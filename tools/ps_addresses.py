# /// script
# requires-python = ">=3.9"
# dependencies = ["hidapi"]
# ///
# SPDX-License-Identifier: MIT
# Report IDs and offsets from FreeTHX/pywakepsx-on-bt (MIT). See THIRD_PARTY_LICENSES.
"""Print the Bluetooth addresses a PlayStation slot needs.

Plug a DualShock 4 / DualSense / DualSense Edge into this computer with a USB
data cable. The controller must already be paired with the console. Then run:

    uv run tools/ps_addresses.py

It reads the controller's own address and the address of the console it is
paired to (the same USB feature reports FreeTHX/pywakepsx-on-bt uses).
"""

import sys

import hid

SONY = 0x054C
# product id -> (name, feature report id, length)
CONTROLLERS = {
    0x05C4: ("DualShock 4", 0x12, 16),
    0x09CC: ("DualShock 4 v2", 0x12, 16),
    0x0CE6: ("DualSense", 0x09, 20),
    0x0DF2: ("DualSense Edge", 0x09, 20),
}


def fmt(b):
    return ":".join(f"{x:02X}" for x in reversed(b))  # stored little-endian


found = False
for info in hid.enumerate(SONY):
    pid = info["product_id"]
    if pid not in CONTROLLERS:
        continue
    name, report_id, length = CONTROLLERS[pid]
    found = True
    dev = hid.device()
    try:
        dev.open_path(info["path"])
        data = dev.get_feature_report(report_id, length)
    except OSError as e:
        print(f"{name}: could not read ({e}). Is it connected by USB, not Bluetooth?")
        continue
    finally:
        dev.close()
    if len(data) < 16:
        print(f"{name}: short report ({len(data)} bytes) - connect it by USB, not Bluetooth")
        continue
    print(f"{name}")
    print(f"  controller address: {fmt(data[1:7])}")
    print(f"  console address:    {fmt(data[10:16])}")

if not found:
    print("No DualShock 4 / DualSense found over USB. (DualShock 3 / PS3 is not supported by this script.)")
    sys.exit(1)
