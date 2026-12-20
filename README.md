# APC UPS → ESP32-S3 monitor

A small ESP32-S3 gadget that plugs into the USB port of an **APC Back-UPS BX1600MI-AZ**, joins your WiFi, and:

- shows battery %, estimated runtime and "on mains / on battery" on a status page (settings live on a separate page behind a gear icon)
- does something when the power goes out, comes back, or the battery gets low:
  call a **webhook**, publish to **MQTT**, and/or switch a **relay** (any combination, set in the web page)
- can be **updated over WiFi** from the web page (no cable after the first flash)

Current version: **1.0.1**. Downloads: <https://github.com/jc21/esp32-apc-ups>

> **Status:** tested on a real BX1600MI-AZ with MQTT: the UPS is detected, battery %, runtime and mains status are read,
> and `on_battery` / `mains_restored` events arrive when the mains plug is pulled and restored.
> The webhook and relay actions are built but not yet tested on hardware.

![Web interface](screenshots/dashboard.png)

![Settings](screenshots/settings.png)

> **⚠ One small soldering job is required.** The DevKitC-1's `USB` port doesn't power the UPS cable, and the UPS stays
> completely silent without 5 V. You must close the **`USB-OTG` solder bridge** on the back of the board (details in step 1),
> or use a powered OTG adapter instead.

---

## 1. What to buy

| Part | Exactly what | Notes |
|---|---|---|
| UPS | **APC Back-UPS BX1600MI-AZ** | It has a square **USB-B** data port on the back. Other APC Back-UPS models with a USB data port probably work (they use the same USB "HID power device" protocol) but only this one is what the project targets. |
| Board | **ESP32-S3-DevKitC-1** (Espressif), any memory variant (N8R2, N16R8 …) | It must be an **S3** (or S2). The classic ESP32, C3 and C6 **cannot** talk to a UPS: they have no USB host. It must have **two USB-C ports** labelled `UART` (some boards print `COM`) and `USB`. Single-port S3 boards make debugging painful; avoid them. Clones are fine if they have the same two ports. |
| Cable 1 | **USB-A → USB-B** printer-style cable | Comes in the UPS box. Goes UPS ⇄ adapter below. |
| Adapter | **USB-C male → USB-A female** "OTG" adapter (data-capable, not charge-only) | Plugs into the board's **`USB`** port; the Cable 1 plugs into it. |
| Cable 2 | **USB-C → USB-A (or C)** *data* cable | Mac ⇄ board's **`UART`** port, for flashing. Many cheap cables are charge-only: if the Mac doesn't see the board, swap cable. |
| Charger | Any 5 V USB phone charger + cable | Powers the board **from the UPS** so it keeps running in an outage. |
| Soldering iron + solder | Basic one is fine | For the one-off `USB-OTG` bridge below. Skip if you use the powered-adapter alternative. |
| *(optional)* Relay | 5 V relay module with **3.3 V-compatible input**, opto-isolated | Only if you want a relay action. See the safety note in step 8. |

### Hardware mod: required (verified)
The board's `USB` port does **not** supply 5 V to the UPS by default, and the UPS stays silent without it (nothing appears in the log).
Fix it one of two ways:
- **Close the `USB-OTG` solder bridge** on the back of the DevKitC-1 (see Espressif's DevKitC-1 user guide for the pad location). This routes 5 V from the `COM`/`UART` port to the `USB` port. **This is what was done and tested** on the author's board. Power the board via the `COM`/`UART` port afterwards.

![Back of the board: the USB-OTG pad bridged with a blob of solder, COM and USB ports at the bottom](screenshots/usb-otg-bridge.jpg)

*The bridged pad is the small one labelled `USB-OTG`, just above the `USB` port. This board is a DevKitC-1-style clone (printed "ESP32-S3 2025-V1.4") with the ports labelled `COM` and `USB`.*

- **No soldering:** use a USB-C OTG adapter that has a second USB-C charging input, powered from a phone charger. *(Untested.)*

## 2. Wiring

```
 UPS (USB-B port) ──USB-A→B cable──► [USB-C→A-female adapter] ──► board port "USB"
 UPS (battery-backed outlet) ──► phone charger ──USB-C cable──► board port "UART"
```

![The finished unit in a small case, mounted on the side of the UPS, with the UPS USB cable and a power cable attached](screenshots/installed.jpg)

- Without the `USB-OTG` bridge (step 1) nothing will appear in the log when you plug the UPS in. That is the symptom of missing 5 V.
- Use a **battery-backed** outlet on the UPS (not a surge-only one) for the charger, otherwise the board dies when the power does.
- Only one thing can read the UPS's USB port at a time: if another computer is running NUT, PowerChute, etc. on it, unplug that first.

## 3. Install the software (Mac, one time)

You need [Homebrew](https://brew.sh). Then in Terminal:

```bash
brew install cmake ninja dfu-util python@3.12 git
mkdir -p ~/esp && cd ~/esp
git clone -b v5.4.2 --depth 1 --shallow-submodules --recursive https://github.com/espressif/esp-idf.git
cd esp-idf
PATH=/opt/homebrew/opt/python@3.12/libexec/bin:$PATH ./install.sh esp32s3
```

That downloads ESP-IDF (Espressif's toolkit) and takes a while. Python **3.12** matters: ESP-IDF's tools break on the newest Pythons.
Windows/Linux: follow Espressif's [getting started guide](https://docs.espressif.com/projects/esp-idf/en/v5.4.2/esp32s3/get-started/) instead, then continue at step 4.

## 4. Build

Every new Terminal window, first run:

```bash
export PATH=/opt/homebrew/opt/python@3.12/libexec/bin:$PATH
. ~/esp/esp-idf/export.sh
```

Then, in this project folder:

```bash
idf.py set-target esp32s3     # first time only
idf.py build
```

The first build downloads one extra library (the USB HID driver) and takes a few minutes.

## 5. Flash

1. Plug the board's **`UART`** port into the Mac.
2. Find its name: `ls /dev/cu.usbserial* /dev/cu.usbmodem*` (on the author's board it appeared as `/dev/cu.usbmodemXXXX`)
3. Flash and open the log (replace the port):

```bash
idf.py -p /dev/cu.usbserial-XXXX flash monitor
```

This writes the bootloader, the two-slot (OTA) partition table and the app. Your saved settings are kept. It is the only time you need the cable for firmware: later updates can go over WiFi (see **Updating the firmware over WiFi**).

Quit the log viewer with `Ctrl-]`. If flashing fails to connect: hold **BOOT**, tap **RESET**, release BOOT, retry.

## 6. First-time setup (WiFi + actions)

1. With no WiFi saved, the board creates a network **`APC-UPS-Setup`** (password `apc-ups-setup`). Join it from your phone/laptop.
2. Open **http://192.168.4.1**. Log in as `admin` / `admin`. You land on the status page: click the **gear icon** (top right) to open **Settings** (`/settings`).
3. Enter your WiFi name and password. Fill in any actions you want (below). Set a new web password. **Save**: the board reboots and joins your WiFi.
4. The log shows `got ip 192.168.x.x`. Open that address (or `http://apc-ups`) any time. If WiFi fails 5 times, the setup network comes back.

### Actions: all optional, any combination
Events: `on_battery`, `mains_restored`, `low_battery` (plus `test`, from the **Send test event** button).
The MQTT card also has **Send test MQTT message**, which publishes `<topic>/test` without needing the UPS and tells you if the broker connection is down. Save & reboot first after changing broker settings.

- **Webhook**: URL gets an HTTP POST of `{"event","usb","battery_pct","runtime_s","runtime_m","on_battery","low_battery","charging"}`.
  Works directly with Home Assistant webhook automations, Node-RED, n8n, etc. Services that want their own format (Slack, Discord) need a small adapter in between.
- **MQTT**: broker like `mqtt://192.168.1.10:1883`. Publishes each event to `<topic>/event` and keeps `<topic>/state` (retained) updated every 30 s and on every event. The payload is the same JSON as the webhook: `{"event":"on_battery","usb":true,"battery_pct":100,"runtime_s":3013,"runtime_m":50,"on_battery":true,"low_battery":false,"charging":false}`. `runtime_m` is `floor(runtime_s / 60)`.
- **Relay**: pick a GPIO (e.g. `4`; the page rejects pins the board needs for itself). The pin is switched on while on battery and off again when mains returns. Wire the relay module's `IN`→that GPIO, `VCC`→`5V`, `GND`→`GND`.

## Updating the firmware over WiFi (OTA)
After the **one-time USB flash** of this version (it installs the two-slot partition layout; your saved settings are kept), you never need the cable again:

1. Get the firmware: either download a release `.bin` from <https://github.com/jc21/esp32-apc-ups> (the Settings page links there too), or build it yourself with `idf.py build`. The file is `build/apc_ups_monitor.bin`. Use that file only, not `bootloader.bin` or `partition-table.bin`.
2. Open **Settings → Firmware update**, choose the `.bin`, press **Upload & reboot**. A progress bar runs; the page returns to the status screen when the board is back (about 10 s).
   Or from a terminal:
   ```bash
   curl -u admin:YOURPASSWORD --data-binary @build/apc_ups_monitor.bin http://192.168.0.16/api/ota
   ```
3. The status page's **Firmware** tile and the **Firmware update** card show the running version (and build time), so you can confirm the new image is live. Versions come from `PROJECT_VER` in the top-level `CMakeLists.txt`.

**Safety net:** a new image must run for about 20 seconds without crashing to be accepted. If it crashes or reboots before that, the bootloader automatically goes back to the previous firmware.
Only `.bin` files built for the ESP32-S3 are accepted, but images are **not signed**: anyone with the web password can flash the device, so keep it on your home network.

## HTTP status API
`GET http://<device-ip>/api/status` returns JSON. It uses the same login as the web page (HTTP basic auth, user `admin`, your web password); without it you get `401`.

```bash
curl -u admin:YOURPASSWORD http://192.168.0.16/api/status
```
```json
{"usb":true,"battery_pct":100,"runtime_s":3014,"runtime_m":50,"on_battery":false,"low_battery":false,"charging":false,
 "ip":"192.168.0.16","version":"1.0.1","fw":"1.0.1 (Dec 20 2026 21:04:00)","uptime_s":1234,"wifi_rssi":-58,"mqtt_connected":true}
```
`battery_pct`, `runtime_s`, `runtime_m` (whole minutes, `floor(runtime_s / 60)`) and `charging` are omitted if the UPS didn't report them. `usb:false` means the UPS isn't connected. `mqtt_connected` appears only when an MQTT broker is configured.

### All pages and endpoints
All require the same login (HTTP basic auth, user `admin`).

| Path | Method | What |
|---|---|---|
| `/` | GET | Status page |
| `/settings` | GET | Settings page (WiFi, actions, web password, firmware update) |
| `/api/status` | GET | Status JSON (above) |
| `/api/config` | GET / POST | Read / write settings (secrets are never returned; blank secret on POST = keep). A POST reboots the device |
| `/api/test` | POST | Fire a `test` event (MQTT + webhook) |
| `/api/test_mqtt` | POST | Publish `<topic>/test`; returns whether the broker is connected |
| `/api/ota` | POST | Raw `.bin` body: flash new firmware and reboot |

## 7. First check with the real UPS

1. Plug in the UPS (adapter on the board's `USB` port) and watch the log (`idf.py -p PORT monitor`). You should see a hex dump of the
   **HID report descriptor** followed by lines like:
   ```
   usage 0x66: id=0x.. type=3 ...   (battery %)
   usage 0xD0: ...                  (AC present)
   usage 0x45: ...                  (discharging)
   ```
2. Open the web page: it should show **Mains OK**, a battery % and minutes of runtime.
3. **The real test**: pull the UPS's mains plug from the wall. Within ~3 seconds the page flips to **ON BATTERY** and your actions fire. Plug it back in for `mains_restored`.
   (Pulling the plug is safe: that is what the UPS is for. Just don't do it with a critical load on it.)

### Troubleshooting
| Symptom | Try |
|---|---|
| Page says "UPS not connected (USB)" and the log shows nothing about HID | Check the adapter is in the **`USB`** port (not `UART`), cable 1 is firmly in the UPS's USB-B port, and the adapter isn't charge-only. Check the 5 V fix from step 1 (solder bridge or powered adapter) is done. |
| Descriptor prints but no `usage 0x..` lines | Copy the log from `HID report descriptor` onwards and open an issue / send it over: the parser needs adjusting for your unit. |
| Battery % shows but never flips to ON BATTERY | `usage 0xD0` or `0x45` is missing from the log: same as above. |
| Firmware upload says "upload failed or not a firmware image" / "image rejected" | You need `build/apc_ups_monitor.bin` built for the ESP32-S3 (not the bootloader or partition-table file). If the board crashes right after an update it rolls back to the previous version by itself. |
| Mac doesn't see the board | Use a different USB-C data cable; use the `UART` port. |
| Can't reach the page | Use the IP from the log; make sure your phone/laptop is on the same WiFi. |
| Forgot the web password | Re-flash with `idf.py -p PORT erase-flash flash` (wipes all settings). |

## 8. Safety
- The relay output is a 3.3 V logic signal. **Do not wire mains voltage yourself** unless you are qualified to; use a certified, enclosed
  relay/power-switch product and keep mains wiring away from the bare dev board.
- The web login is plain HTTP with a simple password. Keep the device on your home LAN; don't expose it to the internet.

## For developers
Project notes and design decisions: [AGENTS.md](AGENTS.md). Host test of the descriptor parser (no hardware or ESP-IDF needed):
`cc test/test_hidparse.c -o /tmp/t && /tmp/t`
