# AGENTS.md

ESP32-S3 firmware (ESP-IDF 5.4, C) that reads an APC BX1600MI-AZ UPS over USB HID and runs
webhook / MQTT / GPIO-relay actions on power events. Config is done in an embedded web page.
Target board: ESP32-S3-DevKitC-1 N16R8. See README.md for user-facing setup.

## Build / test
```
. ~/esp/esp-idf/export.sh          # per shell; IDF 5.4.2 lives in ~/esp/esp-idf
idf.py set-target esp32s3          # once (generates sdkconfig, which is gitignored)
idf.py build
cc -Wall test/test_hidparse.c -o /tmp/t && /tmp/t     # host test of the HID parser, no IDF needed
```
- IDF's python env needs **Python 3.12** (system python was 3.15, too new): put
  `/opt/homebrew/opt/python@3.12/libexec/bin` first on PATH before `install.sh` / `export.sh`.
- Not yet verified on hardware: nothing has talked to a real UPS. Treat USB behaviour as unproven.

## Layout
- `main/main.c` - everything: NVS JSON config, WiFi (STA + fallback setup AP), web server, actions, USB polling.
- `main/hidparse.h` - header-only HID report-descriptor walker + bit extractor. Kept free of IDF includes so the host test can compile it.
- `main/index.html` - web UI, embedded via `EMBED_TXTFILES` (symbols `_binary_index_html_start/end`).
- `test/test_hidparse.c` - the only test; synthetic descriptor, asserts field offsets.

## Design decisions
- **No hardcoded APC report IDs.** The descriptor is parsed at connect time to locate Battery-System (page 0x85)
  usages: 0x66 charge %, 0x68 runtime s, 0xD0 AC present, 0x44 charging, 0x45 discharging, 0x42 below-cap-limit.
  The log prints the raw descriptor + found fields so mismatches can be debugged from a paste.
- **Polling, not interrupt reports**: `hid_class_request_get_report` once a second per distinct (type, id). Simple; the HID
  interface is never `start`ed.
- **Events** are debounced (2 consecutive polls). `on_battery` = `AC present == 0` or `discharging == 1`.
  Boot while already on battery fires no event (baseline only; relay is still set).
- **Config changes reboot the device** (no live re-apply of WiFi/MQTT/relay). Secrets are never returned by `GET /api/config`;
  a blank secret in a POST means "keep existing".
- Actions run in a separate task fed by a queue so a slow webhook can't stall polling.
- Relay GPIO validation (`gpio_ok`) rejects USB (19/20), flash/PSRAM (26-37), strapping (0,3,45,46) and nonexistent (22-25) pins.

## Gotchas learned
- `espressif/usb_host_hid` (resolved to 1.x by the component manager) has **no** `hid_class_request_get_report_descriptor`;
  use `hid_host_get_report_descriptor(handle, &len)` (pointer owned by the driver, valid until close).
  `hid_class_request_get_report(handle, type, id, buf, &len)` takes in/out length; type 1=input, 3=feature.
- HID Feature item flags: bit0 = Constant. A descriptor using `0xA3` is padding, `0xA2` is data - a wrong flag in a test
  silently yields zero fields.
- ESP-IDF headers needed for the build: `mbedtls/base64.h`, `esp_crt_bundle.h` (mbedtls component), `usb/hid_host.h`.
  Components are listed in `main/CMakeLists.txt` `PRIV_REQUIRES`.
- Numbered GET_REPORT responses are prefixed with the report ID byte; `poll_ups` strips it if it matches.
- The known harmless build warning: missing `user_ctx` initializer in the `httpd_uri_t` table.

## Open items
- First hardware run: confirm the descriptor log shows 0x66 / 0xD0 / 0x45 and that GET_REPORT works on both
  feature and input types for the BX1600MI-AZ.
- Webhook is single-attempt (no retry/backoff). No LWT on MQTT. No OTA (single-app large partition table).
- If the UPS needs VBUS from the board, close the DevKitC-1 USB-OTG jumper.
