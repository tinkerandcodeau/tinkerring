# TinkerRing

A 16-LED ring (any count from 8 to 48 via `num_leds`) that shows solar and grid flow, Amber prices, battery charge, weather and UV, a
timer, a clock and Home Assistant notifications. It runs ESPHome on an ESP32-C3 or ESP32-S3, and
works with or without Home Assistant. A Tinker & Code product.

## Repository

```
tinkerring-esp32c3.yaml      board file: ESP32-C3 Super Mini
tinkerring-esp32s3.yaml      board file: ESP32-S3 (Zero or DevKit)
common/tinkerring-core.yaml  everything shared: Wi-Fi setup, settings page, updates, modes
components/tinkerring/       C++ external component: data fetching + ring rendering
static/index.html            setup/installer page published to GitHub Pages
scripts/write_manifest.py    writes each chip's OTA / installer manifest
scripts/merge_manifests.py   joins the per-chip manifests for the web installer
requirements.txt             pinned ESPHome version for CI
.github/workflows/           CI build, and release -> GitHub Pages OTA manifests
docs/data-sources.md         API terms: what is safe to ship
```

## Displays

| Mode | What you see |
|---|---|
| Grid flow | Export: green arc filling clockwise from 12. Import: red arc filling anticlockwise. A bright pulse runs in the flow direction, faster at higher power. Full ring = *Full ring = kW*. A soft white dot means the house is balanced. |
| Solar | Amber arc for PV output. A white dot marks house load on the same scale, and it breathes when load is higher than solar. A small blue moon shows at night. |
| Battery | Arc for state of charge (red < 20 %, amber < 50 %, green). A bright pixel climbs while charging and falls while discharging. |
| Amber price | Arc for the current general price (full = *Full ring = cents per kWh*), coloured by Amber's descriptor. A negative price makes the whole ring breathe blue. A spike flashes red. A magenta blink at 6 o'clock means exporting costs money right now. |
| Price forecast | One LED per half-hour (16 LEDs = the next 8 h), coloured by descriptor. The LED for now pulses at 12 o'clock. |
| Weather | One LED per hour (16 LEDs = the next 16 h), coloured by temperature. Rainy hours (≥ 50 %) twinkle blue. |
| UV index | UV 0–12 fills the ring in WHO colours. It pulses at UV 3+ (time for sun protection). |
| Timer | A depleting arc. It turns amber in the last minute and red in the last 10 s, then flashes. A running timer always takes over the ring. |
| Clock | Amber hour, blue minute, purple sweeping second, and faint quarter marks. |

A slow red blink at 6 o'clock means "no fresh data for this mode". A blue comet means "joining
Wi-Fi". Purple breathing means "setup hotspot is on".

**Button** (BOOT, through the paperclip pinhole on top of the foot): click = next mode · double-click = timer start/pause · hold 2 s = dismiss / cancel timer · hold 10 s = forget Wi-Fi and restart into setup.

## Setup flow (buyer)

1. Power on. The ring breathes purple.
2. Connect it to Wi-Fi in one of three ways: the `TinkerRing-xxxxxx` hotspot (captive portal), Improv over Bluetooth (Home Assistant app), or Improv over USB from the setup page.
3. Open `http://tinkerring-xxxxxx.local` and enter the Amber token, solar source and inverter IP, postcode and time zone. Every setting is a `text`/`select`/`number` with `restore_value`, so it survives reboots and updates.
4. Home Assistant users get the same settings as entities, plus four actions: `set_power`, `set_weather`, `notify`, `start_timer`.

Example HA automation for Sungrow/GoodWe/any inverter:

```yaml
action: esphome.tinkerring_xxxxxx_set_power
data:
  grid_w: "{{ states('sensor.grid_power') | float(0) }}"     # + import, - export
  solar_w: "{{ states('sensor.pv_power') | float(0) }}"
  load_w: "{{ states('sensor.load_power') | float(0) }}"
  battery_w: "{{ states('sensor.battery_power') | float(0) }}" # + discharge, - charge
  battery_soc: "{{ states('sensor.battery_level') | float(-1) }}"
```

Trigger it on state change of `sensor.grid_power`, at most every 5 s.

## Firmware updates

* `esphome.project.version` comes from `firmware_version` in each board file.
* To release: bump `firmware_version` in both board files, commit, then publish a GitHub release tagged `v<version>`. `release.yml` builds both chips, attaches the binaries, and publishes `firmware/<name>/manifest.json` to GitHub Pages.
* Each unit's `update: http_request` entity polls its manifest every 6 h. With *Install updates automatically* on (the default), it installs within 6 h.
* Units fetch the manifest and firmware from GitHub Pages (`tinkerandcodeau.github.io/tinkerring`), not from the release's download links: those redirect to very long URLs that overflow the device's buffer. The binaries are still attached to each release.
* Repository setting needed once: Settings → Pages → Source = *GitHub Actions*.

## Building locally

```sh
pip install esphome
esphome -s component_source components run tinkerring-esp32c3.yaml
```

`-s component_source components` builds against your working copy instead of GitHub `main`.

## Hardware (per unit)

* WS2812B ring, 16 LEDs (8–48 supported: set `num_leds` in the board file)
* ESP32-C3 Super Mini (or an ESP32-S3: see `tinkerring-esp32s3.yaml`)
* 330 Ω resistor in the data line, at the board
* 100 µF 16 V electrolytic across 5V/GND at the board (stripe = GND)
* Wiring: GPIO10 (C3) / GPIO4 (S3) → 330 Ω → ring DIN; 5V → ring 5V; GND → ring GND
* Firmware caps LED current at `max_current_ma` (450 mA default), so any 1 A USB-C supply works.

The case is designed separately and is not part of this repository.
