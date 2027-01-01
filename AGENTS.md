# AGENTS.md

Guidance for AI coding agents working in this repository. Humans: see [CONTRIBUTING.md](CONTRIBUTING.md), which also applies to agents.

## What this is

ESP-IDF firmware that turns an ESP32-S3 board into a USB flash drive for embroidery machines, filled over Wi-Fi. The board shows up to the machine as an ordinary USB drive (TinyUSB MSC on the native USB pins) and serves a small HTTP API plus a web page on the home network. See the README for the user-facing picture.

## Layout

| Path | Responsibility |
| --- | --- |
| `main/main.c` | Startup order and the BOOT button (tap: pairing window, hold 5 s: forget Wi-Fi) |
| `main/storage.c` | The FAT volume (internal flash via wear levelling, or a TF card), handing the drive between the machine and the firmware, the USB reconnect after a change |
| `main/flash_coalesce.c`, `main/flash_wrap.c` | Collects 512-byte writes into 4096-byte flash pages; the core is plain C, the wrapper replaces `wl_read`, `wl_write` and `wl_erase_range` |
| `main/replace_guard.c`, `main/replace_recover.c` | Puts the drive right after a power cut while a file was replacing another: the note in NVS, and the recovery itself (plain FatFs) |
| `main/usb_msc.c` | The USB drive's read, write and flush behaviour, replacing parts of esp_tinyusb and TinyUSB |
| `main/sd_card.c`, `main/card_fs.c` | TF card start-up, shutdown and formatting; telling what is on a card that can't be read |
| `main/fat_check.c`, `main/drive_clean.c` | Clears the "not closed cleanly" mark Windows leaves on a drive, but only after checking that the drive has no errors; the checker is plain C, the other file does the I/O and keeps a power-cut copy in NVS |
| `main/dev_routes.c` | Development only (`EC_DEV_DOWNLOAD_ROUTE`, off by default): flashing without the button, heap, raw sectors, card and Wi-Fi tests over HTTP |
| `main/http_api.c` | The HTTP server, access code, pairing window, CORS, every `/api/*` and `/files` route, and serving `index.html` |
| `main/wifi_prov.c` | Wi-Fi station and setup access point, captive portal, `/setup`, `/api/scan`, `/api/wifi`, hostname and mDNS, NVS storage of credentials and hostname |
| `main/status_led.c` | The single status LED (WS2812, APA102 or none) |
| `main/display.c` | The screen task (T-Dongle-S3): what is shown when, the slideshow, dimming, the saved rotation and settings, drawing the web page's previews |
| `main/show.c` | The slideshow's settings: defaults, their form in the web API, which designs they pick (plain C) |
| `main/screens.c` | Draws each screen from a plain model, in a landscape (160x80) and a portrait (80x160) layout |
| `main/gfx.c`, `main/font_nunito.c`, `main/icons.c` | Drawing into a strip buffer; the generated Nunito font and icons (don't edit by hand) |
| `main/lcd_panel.c` | ST7735 setup, pixel transfer and backlight |
| `main/catalog.c` | The list of designs and their cached previews in the `thumbs` partition, and the user's picture for the screen |
| `main/design_preview.c` | Reads PES, PEC, JEF, DST and EXP files and renders a preview |
| `main/device_info.c` | The read-only `DEVICE-INFO.TXT` on the drive with the device's address, name and firmware, rewritten only when they change |
| `main/board.h` | Per-board pins and features, picked by `CONFIG_BOARD_*` |
| `main/Kconfig.projbuild` | Board choice and the `EC_*` options (names, setup SSID, Wi-Fi power cap, screen) |
| `main/web/index.html` | The device's web page, embedded in the firmware |
| `main/web/setup.html` | The Wi-Fi setup page, embedded in the firmware |
| `tools/manager.html` | Standalone manager page, opened from disk, talks to devices over CORS |
| `tools/make_font.py` | Generates `main/font_nunito.c` from the Nunito TTF |
| `tools/make_icons.py` | Generates `main/icons.c` and `icons.h`: the screen's icons and the logo |
| `boards/*.defaults` | sdkconfig overlays per board, layered on `sdkconfig.defaults` |
| `tests/` | Tests that run on a PC; each file says at its top how to run it |
| `partitions_4mb.csv`, `partitions_16mb.csv` | Partition tables: app (limit 0x180000 on all boards) and the FAT `storage` partition; the 16 MB table also has `thumbs` for design previews |
| `docs/` | Images used by the README |

## Build

ESP-IDF 5.4 (tested with 5.4.2). Every board builds into its own folder:

```sh
idf.py -B build-s3_zero -D SDKCONFIG=build-s3_zero/sdkconfig \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/s3_zero.defaults" build
```

Swap `s3_zero` for `t_dongle_s3` or `generic_headless`. A change to shared code must build for all three. `build-*/`, `sdkconfig`, `managed_components/` and `dependencies.lock` are ignored: never commit them.

On Windows, run `idf.py` from PowerShell or cmd with the ESP-IDF environment loaded, not from Git Bash (ESP-IDF refuses MSys).

Flashing needs download mode, which only a person can do: hold BOOT while plugging in, or hold BOOT, tap RESET, release BOOT. The native USB port is the drive, so there is no serial port in normal use; logs come out on UART0 (GPIO43, 115200). `boards/usb_log.defaults` adds a USB serial port for debugging, but some machines reject that composite device. `idf.py flash` writes the bootloader, partition table and app; the `storage` partition with the user's designs survives (unless you change the partition table).

## Wrapped functions

`main/CMakeLists.txt` passes `-Wl,--wrap=` for `wl_read`, `wl_write`, `wl_erase_range`, `tud_msc_read10_cb`, `tud_msc_write10_cb`, `tud_msc_scsi_cb` and `usbd_edpt_xfer`, so that calls made by FatFs, esp_tinyusb and TinyUSB reach our code. Don't edit `managed_components/`. After updating ESP-IDF or esp_tinyusb, check in the disassembly that the calls still go to `__wrap_*`, and that TinyUSB still sends the 13-byte status (CSW) through `usbd_edpt_xfer`.

- **Order.** Writes reach flash in the order they were issued; the buffer holds one contiguous run within one page. Don't turn it into a cache that reorders, and never read, change and write back a whole page: a power cut would take the neighbouring sectors with it.
- **Clean mark.** `drive_clean()` may only run while the drive is neither mounted here nor attached to a USB host. It never repairs anything: a drive with errors keeps its mark, so the computer still offers to fix it.
- **Busy is not broken.** While the firmware has the drive mounted, USB reads and writes must answer "not present", never a medium error: Windows logs that as a bad block.
- **Flush.** Nothing may stay only in RAM after an operation has ended. Call `storage_flush()` (or `flash_wrap_flush()` inside storage) after anything that writes, before unmounting and before reading back to verify, and pass its error on.
- **USB writes are synchronous** and report failure to the host. Don't return partial counts from the write callback: this TinyUSB version then writes to the wrong sectors.
- **Wear levelling.** ESP-IDF 5.4 `wl_write`/`wl_read` translate only the start address, so a call must not cross a 4096-byte page boundary unless it is aligned to it.
- **Cards** are only formatted on the user's explicit request (`confirm=erase-card`), and only when they can't be read.

## Rules that matter here

- **Never risk the user's files.** Uploads are received completely into RAM (PSRAM where present), then written to a temporary file, read back, verified and renamed. A dropped upload must never touch the drive. Do not weaken this path, and keep the "no automatic format after first setup" rule.
- **The drive has one owner at a time.** Any file access from the firmware goes through `storage_begin_local()` / `storage_end_local()`, which take the drive away from the machine and give it back with one USB reconnect.
- **The display never takes the drive while a USB host is attached.** Previews are read before USB starts, while the firmware already holds the drive for a change, or when no host is attached. They live in the `thumbs` partition, never on the user's drive.
- **`gfx`, `screens`, `show`, `design_preview`, `flash_coalesce` and `replace_recover` stay free of ESP-IDF includes**, so they can be tested on a PC.
- **The web pages ship inside the firmware.** They are single self-contained files: inline CSS, JS and SVG, no external fonts, scripts, images or CDNs. The setup page runs on a network with no internet. Keep them small, and test both light and dark themes and a phone-sized screen.
- **The API is a contract.** ZigZag Studio's local connection and `tools/manager.html` call it. Don't change or remove a route, field or status code without updating every caller, and document any API change in the README's HTTP API table in the same change.
- **Access code on everything that reads or changes files.** New routes that touch storage or settings require `X-Access-Code` and answer `401` without it. Only the pages themselves, `/api/status`, CORS preflights and the setup routes are open.
- **Board differences live in `board.h`, Kconfig and `boards/`.** Don't scatter `#if CONFIG_BOARD_*` through the code when a `BOARD_*` macro would do.
- **Wording.** User-facing text says "device", not "stick" (the README still uses "stick" in places; don't mass-rename it unasked).
- **Comments** explain why, not what. Match the existing C style: 4-space indent, `snake_case`, module prefixes (`storage_`, `wifi_prov_`, `http_api_`, `status_led_`), `ESP_LOG*` with a file-level `TAG`.
- **Machines and their folders.** The list of machines and folder rules lives in `MACHINES` in `main/web/index.html`; the device only stores the id, so ids must stay stable, and a rule needs a source (linked in the README) before it may say "can't".

## Checking your work

The only automated test is `tests/replace_guard_test.c`, the power-cut test of replacing a file; run it after changing how files are replaced, or ESP-IDF. Before calling something done:

1. Build every board the change can affect, and report the app size against the 0x180000 partition.
2. For web page changes, open the page against a real device or a local mock of the API, and check light, dark and a narrow window.
3. Say plainly what you tested on hardware and what you didn't. The Waveshare ESP32-S3-Zero has been tested end to end. On the T-Dongle-S3 a contributor confirmed the board, Wi-Fi setup, uploads, deletes and the SD slot (SD pins verified); its LCD support is new and still being tested on hardware.

Commit and pull request conventions are in [CONTRIBUTING.md](CONTRIBUTING.md).
