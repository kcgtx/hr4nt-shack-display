# HR4NT Shack Dashboard

A touchscreen ham radio shack dashboard for the ESP32-2432S028R "Cheap Yellow Display," a board that costs about $21. A project of [Ham Radio for Non-Techies](https://hamradiofornontechies.com).

**Install it from your browser:** https://kcgtx.github.io/hr4nt-shack-display/ (Chrome or Edge on a computer, display plugged in by USB).

## First-time setup

1. Power the display. Scan the first QR code on the screen to join the Wi-Fi network **HR4NT-Dashboard-Setup**. Then scan the second one, or open **192.168.4.1** in your phone's browser. Tap **Configure WiFi** and pick your home network (2.4 GHz).
2. The display then shows a QR code. Scan it with your phone camera, or type the address shown under it. Your phone has to be on the same Wi-Fi as the display.
3. Enter your callsign, grid square, time zone, a name for your local clock, and your weather units. Tap **Save and restart**.

To change settings later, touch and hold the screen for 2 seconds, then let go. The QR code comes back. Tap the screen to close it.

## Updates

The display checks GitHub for a new version a few minutes after it starts and then about once an hour, at a random time for each display. With **Install new versions automatically** on (the default), it downloads and installs the update by itself. You can also check and install from the settings page. Downloads are verified over HTTPS. If a new version fails to start and run for a minute, the display goes back to the previous version on its own.

## Making a release

Each GitHub release must include these two files, with exactly these names:

- `version.txt`: the version number only, for example `1.4.1`
- `HR4NT-ShackDisplay-update.bin`: the app image from the build

Also attach `HR4NT-ShackDisplay-<version>-full.bin` for first-time installs. `scripts/build-release.sh` builds all three into `dist/` and also refreshes the browser installer in `docs/` (commit those changes with the release).

## What it shows

Ten touch pages. Tap or swipe left for the next page, swipe right for the previous one. After 3 minutes idle the display returns to page 1.

1. **Main:** UTC and local clocks, SFI, sunspot number, A and K index, X-ray class, and HF band conditions
2. **Space weather:** NOAA R/S/G scales, Bz, and a 6-hour X-ray graph
3. **Gray line map:** day/night terminator with your station marked
4. **Band predictions:** which bands should be open from you to seven regions now, and when that changes. A model driven by solar flux, the K index and the sun's position (the Propagation Forge model from hamradiofornontechies.com), labeled as predicted.
5. **POTA spots:** filter by band (80/40/20/15/10 m) and mode (SSB/CW/DATA), and scroll the list
6. **DX cluster:** live spots over telnet
7. **VHF conditions**
8. **Sun and moon:** rise, set, and position
9. **Weather:** from Open-Meteo
10. **Satellites:** next passes for ISS, SO-50, RS-44, AO-7, and IO-117

BOOT button: a short press cycles screen invert and rotation. Hold it for 5 seconds to clear the saved Wi-Fi.

## Hardware

- ESP32-2432S028R ("Cheap Yellow Display"), resistive touch, the "R" model
- Micro USB cable
- No SD card needed

Boards come with either an ILI9341 or an ST7789 screen chip. The firmware reads the chip's ID at startup and sets itself up for whichever one it finds (the settings page shows which). If the colors look inverted or the picture is upside down, a short press of the BOOT button cycles through the color and rotation options, and the choice is saved.

## Building from source

Arduino IDE or arduino-cli, with:

| Item | Version |
|---|---|
| ESP32 Arduino core | 3.0.7 |
| LovyanGFX | 1.2.0 |
| WiFiManager (tzapu) | 2.0.17 |
| ArduinoJson | 7.2.1 |
| Sgp4 (Hopperpop) | latest |

Board: **ESP32 Dev Module**. Partition scheme: **Minimal SPIFFS (1.9MB APP with OTA/190KB SPIFFS)**. Updates over Wi-Fi need this layout.

```
arduino-cli compile --fqbn esp32:esp32:esp32:PartitionScheme=min_spiffs firmware/HamDisplay
```

## Going easy on the data services

Every source this display uses is free, and several are run by volunteers. To keep them that way when thousands of displays are running:

| Source | How often |
|---|---|
| N0NBH solar data | once an hour |
| NOAA space weather | every 10 to 15 minutes |
| POTA spots | every 2 minutes while the POTA page is open, otherwise every 15 minutes |
| DX cluster | connected only while the DX page is in use, and for 10 minutes after |
| Open-Meteo weather | every 30 minutes |
| CelesTrak orbits | every 12 hours |

Each display adds a random delay to each of these, so displays never all ask at the same moment.

## Data sources

HamQSL (N0NBH) solar and band data, NOAA Space Weather Prediction Center, POTA API, DX cluster telnet nodes, CelesTrak orbital elements, and Open-Meteo. Each service's own terms apply.

## License

GPL-3.0. See [LICENSE](LICENSE).
