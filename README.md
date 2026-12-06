# Wake-on-Pad

*Like Wake-on-LAN, but through the controller.*

A home automation bridge for a **Nintendo Switch 2** and a **PlayStation** (PS3/PS4/PS5).
One ESP32 wakes either console by speaking as its controller, and reports whether the
PlayStation is on. Drive it from Homey, Home Assistant, an iOS Shortcut or any HTTP client,
or from its own web page and BOOT button. No hub is required.

**Why one device?** I have a Switch 2 and a PS5 under the same TV. There were good projects
for waking each, but each needed its own ESP32 and its own setup. Wake-on-Pad puts both in
one box, with one set of URLs for the house to call.

It merges two projects into a single ESPHome component that drives the ESP32 Bluetooth
controller directly (VHCI, no Bluedroid/NimBLE), so it can switch between Switch and
PlayStation wakes at runtime without rebooting:

| Console | How | Pretends to be |
|---|---|---|
| Switch 2 | BLE advertisement carrying the captured Joy-Con 2 `0x81` wake packet | Your Joy-Con 2 |
| PlayStation (Bluetooth) | Classic BT *Create Connection* to the console | Your paired DualShock/DualSense |
| PlayStation (Network) | Remote Play DDP `WAKEUP` over UDP (9302 PS5 / 987 PS4) | A Remote Play client |

The radio is only powered while a wake or capture runs.

## Hardware

Original **ESP32** only (WROOM-32 / WROVER, e.g. DevKitC). S2/S3/C3/C6 have no Classic BT.
Place it within Bluetooth range of the consoles.

- BOOT button: click = wake Switch, double click = wake PlayStation
- LED (GPIO2): on while waking or capturing

## Install

**From your browser (easiest):** open **https://indieisaconcept.github.io/wake-on-pad/** in
Chrome or Edge on a computer, plug in the ESP32, and press **Install**. It asks for your Wi-Fi
at the end. That page is built from `main` by `.github/workflows/installer.yml`.

**From source:** Needs the ESPHome CLI (`pipx install esphome`).

```bash
esphome run wake-on-pad.yaml          # first time over USB, later updates over Wi-Fi
```

With no Wi-Fi saved, the device opens a **Wake-on-Pad Setup** hotspot. Join it from your
phone and pick your network. The device then serves its own page at
`http://wake-on-pad.local`. (Building a second unit? Change `name:` first.)

### Changing Wi-Fi

- **From the device page:** *Device > Change Wi-Fi* forgets the network and restarts. Within
  about a minute the **Wake-on-Pad Setup** hotspot appears; join it and pick the new network.
- **Over USB:** open the installer page, press **Install**, and choose **Change Wi-Fi**.
- **Automatically:** if the saved network is unreachable for about a minute, the hotspot starts.

## Set up

### Switch 2
1. Put the Switch to sleep and detach a Joy-Con 2.
2. Press **Set up Joy-Con** (it also listens for 2 minutes after the first boot).
3. Press HOME on the Joy-Con near the ESP32. **Joy-Con** changes to `Saved (…)` by itself.
4. Reattach the Joy-Con, then try **Wake Switch**.

If the Switch sometimes needs a second press, raise **Broadcast time** (default 2 s) in
the same section.

### PlayStation
In *PlayStation setup*, pick the **wake method** and **model**, then fill in the fields
marked for that method:

- **Bluetooth**: the *controller address* (a controller paired to that console) and the
  *console address*. Plug the controller into your computer by USB and run
  `uv run tools/ps_addresses.py` to print both (DualShock 4 / DualSense / Edge).
- **Network**: the console's *IP address* (reserve it in your router) and your Remote Play
  *user credential*. On the console enable *Settings > System > Power Saving > Features
  Available in Rest Mode > Stay Connected to the Internet* and *Enable Turning On PS5 from
  Network*. To get the credential once, with the console **awake**:

  ```bash
  npx playactor login --ip 192.168.1.50     # Node 22+; sign in to PSN, paste the redirect URL,
                                            # then enter the PIN from Settings > System >
                                            # Remote Play > Link Device
  grep user-credential ~/.config/playactor/credentials.json
  ```

  Paste that value (a long decimal number) into the slot's *Remote Play credential*. The
  packet matches playactor and pyremoteplay (`WAKEUP`, UDP 9302 PS5 / 987 PS4).
- **Both**: sends the network wake, then Bluetooth.

Two PlayStations? Copy the `playstation:` block under `packages:` in `wake-on-pad.yaml`
(instructions are next to it).

## Triggering a wake

- The device's web page.
- The BOOT button.
- Any HTTP client, with short URLs:

  ```bash
  curl -d '' http://wake-on-pad.local/wake/switch
  curl -d '' http://wake-on-pad.local/wake/playstation
  curl http://wake-on-pad.local/status
  ```

  Wake URLs need a POST with a Content-Length (`-d ''` in curl), so link previews can't wake
  a console by accident. That works from
  an iOS Shortcut ("Get contents of URL", method POST), a Stream Deck or a script. Rename
  or add URLs under `routes:` in `wake-on-pad.yaml`; each names its `button` and its
  `console` (`switch` or `playstation`).

On some Macs `wake-on-pad.local` takes ~5 s to look up (the system waits for an IPv6
answer). For instant shortcuts, reserve the device's IP in your router and use that instead.

The web page has no password. Add `auth:` under `web_server:` if your network is shared.

## Status

`GET /status` returns one entry per console (each wake URL), keyed by the URL's name:

```json
{
  "switch":      { "wake": "READY", "power": "UNKNOWN",   "url": "/wake/switch" },
  "playstation": { "wake": "READY", "power": "REST_MODE", "url": "/wake/playstation" }
}
```

- `wake`: what the **last wake attempt** did. It returns to `READY` 5 s after it finishes.
- `power`: whether the **console is on**.
- `url`: where to POST to wake it.

Values are fixed uppercase codes, so automations can compare them exactly. The device's web
page shows the same values as friendly text (`REST_MODE` is "Rest Mode").

### `wake`

| Code | Console | Meaning |
|---|---|---|
| `READY` | both | Nothing in progress |
| `WAKING` | Switch | Broadcasting the Joy-Con wake signal |
| `SENT` | Switch | Wake signal sent (the Switch doesn't confirm) |
| `CONNECTING` | PlayStation | Bluetooth wake in progress |
| `SUCCESS` | PlayStation | The console answered the Bluetooth wake |
| `NETWORK_SENT` | PlayStation | Network wake sent (the console doesn't confirm) |
| `ALREADY_ON` | PlayStation | Skipped: `power` was `ON` |
| `PAGE_TIMEOUT` | PlayStation | No Bluetooth answer: fully off, already on, or out of range |
| `NO_RESPONSE` | PlayStation | The Bluetooth radio didn't respond |
| `BUSY` | both | Another wake or the Joy-Con setup is using the radio |
| `NOT_SET_UP` | both | Setup incomplete (no Joy-Con saved, or missing addresses / IP / credential) |
| `BAD_PACKET` | Switch | The saved Joy-Con packet is invalid; set up the Joy-Con again |
| `INVALID_MAC`, `INVALID_IP`, `BAD_CREDENTIAL` | PlayStation | A setup field is malformed |
| `BT_ERROR`, `SPOOF_ERROR`, `INIT_ERROR`, `ENABLE_ERROR`, `VHCI_ERROR`, `TX_UNAVAILABLE`, `NETWORK_ERROR` | both | Radio or network fault; the device log has details |

### `power`

With the PlayStation's IP address set (PS4 / PS5), the device asks the console every 5 s
whether it is awake. That's the same Remote Play discovery query the PlayStation app uses,
and it doesn't wake anything.

| Code | Meaning |
|---|---|
| `ON` | Awake. A wake is skipped (`wake` shows `ALREADY_ON`). |
| `REST_MODE` | In Rest Mode with *Stay Connected to the Internet* turned on |
| `OFF` | No answer twice in a row: fully off, Rest Mode without network, or unreachable |
| `NOT_SET_UP` | No IP address set |
| `UNKNOWN` | Can't be checked: always for the Switch 2, and for a PS3 |

## Credits

- Switch 2 wake: [amdydesign/switch2-waker](https://github.com/amdydesign/switch2-waker) (MIT),
  building on research in [alexvnesta/switch2controller](https://github.com/alexvnesta/switch2controller).
- PlayStation Bluetooth wake: [FreeTHX/wakepsx-on-bt](https://github.com/FreeTHX/wakepsx-on-bt) and
  [FreeTHX/pywakepsx-on-bt](https://github.com/FreeTHX/pywakepsx-on-bt) (MIT).
- Remote Play wake format checked against [dhleong/playactor](https://github.com/dhleong/playactor)
  and [ktnrg45/pyremoteplay](https://github.com/ktnrg45/pyremoteplay).
- Built on [ESPHome](https://esphome.io) and [ESP Web Tools](https://esphome.github.io/esp-web-tools/).

## How this was made

Wake-on-Pad was built with [Claude Code](https://claude.com/claude-code), an AI coding
assistant, working from the two projects credited above. I directed the design, tested it on
my own hardware and reviewed the changes.

- Tested on hardware: Switch 2 wake and Joy-Con setup, on an ESP32-D0WD-V3 DevKit.
- Not yet tested on hardware: PlayStation wake (Bluetooth and Network).

Reports welcome, especially from PlayStation owners.

## License

MIT, see [LICENSE](LICENSE). Adapted code and its notices are listed in
[THIRD_PARTY_LICENSES](THIRD_PARTY_LICENSES). Firmware binaries built from this project
include ESPHome's GPLv3 runtime, so a distributed binary is covered by GPLv3.

Nintendo Switch, Joy-Con, PlayStation, DualShock and DualSense are trademarks of their
respective owners. This project is not affiliated with or endorsed by Nintendo or Sony.
It works by imitating a controller you already own and have paired; use it with your own
devices.
