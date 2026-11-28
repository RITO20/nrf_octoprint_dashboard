# OctoDash: nRF52840 OctoPrint Dashboard

A small 1.8" TFT status display for an OctoPrint 3D printer. A **Seeed XIAO nRF52840** drives an **ST7735 (128×160)** screen, and a Python bridge on the OctoPrint Raspberry Pi sends it the printer status over **USB serial**. No Wi-Fi or BLE is needed.

It shows print progress, time left, ETA, elapsed time, filament, and the **G-code thumbnail** of the current and the last job.

![OctoDash mounted on the printer](docs/images/on-printer.jpg)

<p align="center">
  <img src="docs/images/display-printing.jpg" alt="Printing screen: percent, time left, ETA, file name, progress bar and elapsed time" width="45%">
  &nbsp;
  <img src="docs/images/wiring.jpg" alt="XIAO nRF52840 wired to the ST7735 display, powered over USB-C" width="42%">
</p>
<p align="center"><em>Left: the Printing screen. Right: the XIAO nRF52840 wired to the display, powered over USB-C from the Pi.</em></p>

## Screens

| Screen | When | Shows |
|---|---|---|
| **Boot** | Before the Pi has sent anything | "Waiting for host" plus animated dots |
| **Ready** | Printer idle | Big clock, date, last job (thumbnail, name, Done / Cancel time) |
| **Loaded** | File selected, not started | Thumbnail, estimated time, filament, material |
| **Printing** | Printing | Thumbnail, %, time left, ETA, file name, progress bar, elapsed, filament |
| **Paused** | Paused | Same as Printing in orange, with how long it has been paused |
| **Complete** | Print finished (shown for 15 min) | Thumbnail, total time, finish time |
| **Cancelled** | Print cancelled (shown for 15 min) | Dimmed thumbnail, run time, stop time, % reached |
| **No host** | No data for 10 s | Warning and seconds since the last message |

Frames are drawn into an off-screen 40 KB canvas and pushed in one go, so the screen doesn't flicker.

## Hardware

- Seeed Studio XIAO nRF52840 (or XIAO nRF52840 Sense)
- 1.8" ST7735 SPI TFT, 128×160 (black-tab variant)
- USB-C cable to the OctoPrint Raspberry Pi

### Wiring

| TFT | XIAO |
|---|---|
| SCK | D8 |
| SDA / MOSI | D10 |
| CS | D2 |
| DC / A0 | D3 |
| RST | D4 |
| LED (backlight) | 3V3, or D5 through an NPN transistor |
| VCC | 3V3 |
| GND | GND |

If the colors or the edges look wrong, change `TAB_VARIANT` in `src/serial_link.cpp` to `INITR_GREENTAB` or `INITR_REDTAB`.

## Repository layout

```
platformio.ini            two build environments (see below)
src/serial_link.cpp       dashboard firmware
src/main.cpp              standalone display test (colors / border / text / shapes)
src/fonts.h               generated bitmap fonts for the large numbers
tools/octoprint_bridge.py runs on the Pi: OctoPrint REST API -> USB serial
tools/make_fonts.py       regenerates src/fonts.h
docs/images/              photos used in this README
```

## 1. Flash the firmware

Build with [PlatformIO](https://platformio.org/). It uses maxgerhardt's `platform-nordicnrf52` fork, because the official platform doesn't include the Seeed nRF52 core.

```bash
pio run -e serial_link -t upload        # the dashboard (default env)
pio run -e xiao_nrf52840 -t upload      # optional: display wiring test
```

If the upload doesn't start, double-tap the XIAO's reset button to enter the bootloader.

## 2. Set up the Raspberry Pi bridge

On the OctoPrint Pi:

```bash
sudo apt install python3-serial python3-pil     # pyserial + Pillow (thumbnails)
```

In OctoPrint, go to **Settings → Application Keys** and generate an API key. Then copy the script over from your PC:

```bash
scp tools/octoprint_bridge.py <user>@<pi-ip>:~/octoprint_bridge.py
```

Try it out:

```bash
python3 ~/octoprint_bridge.py --fake                     # fake data cycles through every screen
OCTOPRINT_API_KEY=xxxx python3 ~/octoprint_bridge.py     # real data
```

The XIAO is found automatically under `/dev/serial/by-id/`, so the bridge doesn't connect to the printer's own serial port by mistake. To pick a port yourself, use `--port`.

### Options

| Flag | Default | Purpose |
|---|---|---|
| `--url` | `http://localhost` (or `$OCTOPRINT_URL`) | OctoPrint base URL |
| `--key` | `$OCTOPRINT_API_KEY` | OctoPrint API key |
| `--port` | auto | Serial port of the XIAO |
| `--interval` | `2.0` | Seconds between updates |
| `--done-minutes` | `15` | How long Complete / Cancelled stays on screen |
| `--fake` | | Demo mode, no OctoPrint needed |
| `--thumb-test [PATH]` | | Diagnose thumbnail loading for the selected file, then exit |

### Run on boot (systemd)

`/etc/systemd/system/octodash.service`:

```ini
[Unit]
Description=OctoDash USB display for OctoPrint
After=network-online.target octoprint.service

[Service]
User=pi
Environment=OCTOPRINT_API_KEY=xxxx
ExecStart=/usr/bin/python3 -u /home/pi/octoprint_bridge.py
Restart=always
RestartSec=5

[Install]
WantedBy=multi-user.target
```

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now octodash.service
journalctl -u octodash.service -f
```

## Thumbnails

The bridge gets each job's preview image in one of two ways:

1. From the **Slicer Thumbnails** OctoPrint plugin, if it's installed.
2. Otherwise, by reading the preview embedded in the G-code header. This works with PrusaSlicer, OrcaSlicer, Cura and others, as long as G-code thumbnails are turned on in the slicer.

The image is scaled to 80×80 (current job) or 56×56 (last job), converted to RGB565, and sent only when the display doesn't already have it. Files on the printer's SD card can't be downloaded through OctoPrint, so they show a cube placeholder instead.

If a thumbnail doesn't show up, run:

```bash
OCTOPRINT_API_KEY=xxxx python3 ~/octoprint_bridge.py --thumb-test
```

## Serial protocol

The Pi sends one line per message, ending in `\n`, at 115200 baud (USB CDC):

```
PING                              -> PONG
S|key=value|key=value...          -> OK   or   OK need=<slots>
T|<slot>|<id>|<w>|<h> + w*h*2 raw bytes (RGB565 LE)  -> TOK / TERR
```

Status keys (all optional): `scr` (`idle|loaded|print|pause|done|cancel`), `state`, `prog`, `file`, `el`, `left`, `tt`, `pz`, `tot`, `at`, `eta`, `mat`, `fil`, `tm`, `dt`, `lj`, `lt`, `lk`, and `ta`/`tb` (thumbnail IDs). When the display replies `OK need=a`, the bridge sends that thumbnail with a `T|` transfer. `src/serial_link.cpp` has the full description at the top of the file.

The bridge runs its own countdown clock, because OctoPrint only updates `printTimeLeft` when the file position moves, so it freezes while the printer is heating.

## Troubleshooting

| Symptom | Fix |
|---|---|
| `No PONG` | The `serial_link` firmware isn't flashed, or the wrong port was picked (use `--port`) |
| `thumbnail ... -> 'TERR'` | The bridge and firmware versions don't match (wrong thumbnail size). Update `octoprint_bridge.py` on the Pi |
| No ETA or empty progress bar | Old bridge on the Pi. Copy the current `tools/octoprint_bridge.py` over |
| Cube instead of a thumbnail | Install `python3-pil`, turn on slicer thumbnails, or run `--thumb-test` |
| "NO HOST" screen | The bridge stopped. Check `journalctl -u octodash.service` |

## Regenerating fonts

The large numbers use Noto Sans Mono Bold (SIL OFL) rendered to 1-bit Adafruit GFX fonts:

```bash
python3 tools/make_fonts.py [path/to/MonoBold.ttf]
```

## License

[MIT](LICENSE)
