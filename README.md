<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/logo/logo-dark.svg">
  <img src="docs/logo/logo-light.svg" alt="Embroidery Connect logo" width="96">
</picture>

# Embroidery Connect

**A Wi-Fi USB stick for embroidery machines, on a cheap ESP32-S3 board.**

![License: MIT](https://img.shields.io/badge/license-MIT-green)
![ESP-IDF 5.4](https://img.shields.io/badge/ESP--IDF-5.4-blue)
![ESP32-S3](https://img.shields.io/badge/chip-ESP32--S3-orange)

[![Support on Ko-fi](https://img.shields.io/badge/Ko--fi-Support%20the%20project-FF5E5B?logo=ko-fi&logoColor=white)](https://ko-fi.com/deantonious)

</div>

Plug the board into the machine's USB port and it shows up as an ordinary flash drive. Send designs to it over Wi-Fi from a phone or computer, and the machine finds them in its USB menu.

> Independent personal project. It is not affiliated with ZigZag or zigzag.diy, doesn't use their cloud and contains no code from them.

## Contents

- [What it does](#what-it-does)
- [How a send works](#how-a-send-works)
- [Hardware](#hardware)
- [Roadmap](#roadmap)
- [Tested machines](#tested-machines)
- [Which folder does my machine read?](#which-folder-does-my-machine-read)
- [Build and flash](#build-and-flash)
- [Setup](#setup)
- [Access code and pairing](#access-code-and-pairing)
- [Folders](#folders)
- [Connect it to ZigZag Studio](#connect-it-to-zigzag-studio)
- [Manager page](#manager-page)
- [Status light](#status-light)
- [Screen](#screen)
- [TF card](#tf-card)
- [Transfer speed](#transfer-speed)
- [Reliability](#reliability)
- [HTTP API](#http-api)
- [Sending a design](#sending-a-design)
- [Troubleshooting](#troubleshooting)
- [Support](#-support)
- [License](#license)

## What it does

- 💾 **Looks like a normal USB drive.** No special support is needed on the machine.
- 📶 **Sends over Wi-Fi.** A small HTTP API protected by an access code, reachable at `embroidery-connect.local`, or a name of your choice when you have several (rename it from the Address card on its page).
- 🛡️ **Safe writes.** Each file is received completely into RAM, written, read back and verified before the machine gets the drive back.
- 🔄 **The machine always sees new files.** After a change the stick replugs itself so the machine rescans.
- 📱 **Easy setup.** A captive-portal Wi-Fi network (**Embroidery Connect Setup**) walks you through joining your network.
- 💡 **Status light.** One RGB LED shows what the stick is doing.
- 📟 **Screen.** On the T-Dongle-S3, the LCD shows the status, access code, send progress and design previews. See [Screen](#screen).
- 🧭 **Knows where your machine looks.** Pick your machine on the web page and it warns you about designs in folders the machine may not open, and offers to move them. See [Which folder does my machine read?](#which-folder-does-my-machine-read)
- 📄 **Settings on the drive.** A read-only `DEVICE-INFO.TXT` at the top of the drive shows the device's web address, IP address, name, Wi-Fi network, board and firmware version, so a PC can find it without the network. It is rewritten only when one of those changes while the device is online, and put back at power-on, before the machine sees the drive, if it was deleted. It is left out of the web page's design list and the HTTP API.
- 🗂️ **Folders.** Make, rename and delete folders from the web page, and pick the folder that designs from other apps go to (**Incoming folder** at the bottom of the page). See [Folders](#folders).
- 🖥️ **Manager page.** One HTML file to pair sticks, send designs and manage their files. See [Manager page](#manager-page).
- 🧵 **Works with ZigZag Studio's "local connection".** Available on a ZigZag fork for now (see [Connect it to ZigZag Studio](#connect-it-to-zigzag-studio)). Without it, export the file and upload it with the web page or `curl`.

## How a send works

```mermaid
sequenceDiagram
    participant App
    participant Stick as Stick (ESP32-S3)
    participant Drive
    participant Machine
    App->>Stick: POST /files (access code)
    Stick->>Stick: Receive the whole file into RAM
    Stick->>Machine: Take the drive away
    Stick->>Drive: Write temp file, rename
    Stick->>Drive: Read back and verify
    Stick-->>App: 201 Created
    Note over Stick: Idle about 0.8 s (more changes reuse the same hand-off)
    Stick->>Machine: USB reconnect
    Machine->>Drive: Rescan, new file appears
```

If the upload drops half way, the drive was never touched.

## Hardware

The board must use the ESP32-S3's native USB pins (GPIO19/20) for its USB plug. The S3-Zero has USB-C, so it needs a C-to-A adapter to plug into a machine.

| Board | Display | Status | Notes |
| --- | --- | --- | --- |
| [Waveshare ESP32-S3-Zero](https://docs.waveshare.com/ESP32-S3-Zero) | none | ✅ Tested | 4 MB flash, 2 MB PSRAM, WS2812 RGB LED on GPIO21, BOOT button. About 2.4 MB internal FAT16 drive. Tested end-to-end with a real embroidery machine: drive detection, sends, re-scan after reconnect, deletes. Build defaults: `boards/s3_zero.defaults`. |
| LilyGO T-Dongle-S3 | 0.96" 160x80 ST7735 LCD (non-touch), see [Screen](#screen) | ✅ Tested (screen still being tested) | APA102 LED on GPIO40/39, TF card slot (falls back to about 12 MB internal flash). A contributor confirmed the board, Wi-Fi setup, uploads, deletes and the SD slot on a bernette b79 (issue #1). The LCD support is new and still being tested on hardware. Build defaults: `boards/t_dongle_s3.defaults`. |
| Generic headless ESP32-S3 | none | 🧪 Builds, untested | 4 MB flash, about 2.4 MB internal drive, optional WS2812 on a GPIO you pick (`EC_GENERIC_LED_GPIO`). Build defaults: `boards/generic_headless.defaults`. |
| Waveshare ESP32-S3-LCD-1.47 | 1.47" ST7789, non-touch | 🗺️ Planned | TF slot, RGB LED |
| Waveshare ESP32-S3-GEEK | 1.14" LCD, non-touch | 🗺️ Planned | USB-A plug, TF slot |
| M5Stack AtomS3 | 0.85" LCD, non-touch | 🗺️ Planned | Button |
| M5Stack AtomS3U | none | 🗺️ Planned | USB-A plug, RGB LED |
| ESP32-S3-DevKitC-1 | none | 🗺️ Planned | Headless |
| ESP32-S2 boards (e.g. LOLIN S2 Mini) | none | 🗺️ Planned, stretch | Native USB, but most have no PSRAM, so large files would need a streaming path |

Legend: ✅ tested on hardware, 🧪 builds but nobody has run it on the board, 🗺️ planned. Tried one of the untested boards? Please open an issue.

## Roadmap

**Hardware testing**

- [x] Waveshare ESP32-S3-Zero
- [x] LilyGO T-Dongle-S3 (including verifying the SD pins)
- [ ] Generic headless ESP32-S3
- [ ] Boards with non-touch displays: Waveshare ESP32-S3-LCD-1.47, Waveshare ESP32-S3-GEEK, M5Stack AtomS3
- [ ] Headless: M5Stack AtomS3U, ESP32-S3-DevKitC-1
- [ ] ESP32-S2 boards (stretch)

**Displays (non-touch)**

- [x] Show status, IP address, hostname and the pairing code on screen
- [x] Show a QR code for the setup Wi-Fi
- [x] Show send progress
- [ ] A display abstraction, so each board only declares its panel
- [x] Use the T-Dongle-S3's LCD

**Firmware**

- [x] Wi-Fi setup portal
- [x] Access code and button-triggered pairing window
- [x] Receive first, then write with read-back verification
- [x] One USB reconnect per burst of changes
- [x] No automatic format after first setup
- [x] Status light
- [ ] SNTP, so file dates aren't 1980 (there is no clock today)
- [ ] OTA updates over Wi-Fi
- [x] Verify the T-Dongle-S3 SD pins
- [ ] Batches and larger-than-RAM uploads without holding the drive for the whole transfer
- [ ] A machine compatibility list

**App integration**

- [ ] ZigZag Studio "local connection" (in progress)
- [ ] mDNS discovery in the app

## Tested machines

| Machine | Result | Notes |
| --- | --- | --- |
| Brother Innov-is 750E | ✅ Works | Waveshare ESP32-S3-Zero. Drive detection, sends from ZigZag Studio and the manager page, rescan after the stick reconnects, deletes. |
| bernette b79 | ✅ Works | LilyGO T-Dongle-S3. Confirmed by a contributor: the board, Wi-Fi setup, uploads, deletes and the SD slot (issue #1). |
| Brother Stellaire XJ1, XJ2 | ✅ Works | LilyGO T-Dongle-S3. Confirmed working by a contributor. |
| (add yours) | | |

Got it working, or not, on your machine? Please open an issue with the machine model, the board and what you saw. Every report helps the compatibility list.

## Build and flash

You need ESP-IDF 5.4 (tested with 5.4.2).

```sh
idf.py -B build-s3zero -D SDKCONFIG=build-s3zero/sdkconfig \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/s3_zero.defaults" build
```

To flash, hold **BOOT** while plugging the board into your computer, then run `idf.py -B build-s3zero -p COMx flash`. Unplug it and plug it back in to run.

**Updating a T-Dongle-S3:** its partition table changed (design previews get their own area), so do a full `idf.py flash`. Designs in internal storage are kept.

The native USB port is used for the flash drive, so logs come out on UART0 (TX GPIO43) at 115200 baud.

Use `boards/t_dongle_s3.defaults` or `boards/generic_headless.defaults` for the other boards. Names, the setup SSID and the Wi-Fi power cap are under **Embroidery Connect** in `idf.py menuconfig`.

## Setup

1. Plug the stick in. The light blinks blue slowly.
2. On your phone, join **Embroidery Connect Setup**, or scan this code with the camera:

   <img src="docs/setup-qr.svg" alt="QR code that joins the Embroidery Connect Setup Wi-Fi network" width="200">

   It encodes `WIFI:S:Embroidery Connect Setup;T:nopass;;`. Print [docs/setup-qr.png](docs/setup-qr.png) as a sticker for the stick. If you changed `EC_SETUP_SSID`, make your own code with that name.
3. The setup page opens by itself. If it doesn't, visit `http://192.168.4.1`. Choose your 2.4 GHz network.
4. The stick restarts and joins your network. The light turns green (see [Status light](#status-light)).
5. Note the 8-digit access code shown on the setup page and on the Saved page. Then open `http://embroidery-connect.local` and enter it. If you lose it, see [Access code and pairing](#access-code-and-pairing).

Hold **BOOT** for 5 seconds (white blinking, then solid red) to forget Wi-Fi and go back to setup.

## Access code and pairing

Sending files needs an 8-digit access code. It is shown on the setup page and on the Saved page, so note it then. A T-Dongle-S3 also shows it on its [screen](#screen).

If you lost it, press **BOOT** once (a tap under 2 seconds) while the stick is on your Wi-Fi. The light pulses purple for 120 seconds, and pressing again extends the window. Open `http://embroidery-connect.local` in that time and the code fills in by itself; the page also lists it under "Access code" so you can copy it into ZigZag. The window closes shortly after a client sends the correct code.

The web page asks for the code the first time a browser opens it:

<img src="https://github.com/user-attachments/assets/1e93b72d-250d-44d0-b464-da30bcc1d829" width="560" alt="The web page asking to press the device's button or type the 8-digit access code">

Holding 2 seconds starts a white blink; release before 5 seconds to cancel. Holding 5 seconds forgets Wi-Fi.

## Which folder does my machine read?

Embroidery machines only look for designs in certain folders. Click **Machine** at the bottom of the web page and pick yours: the page then marks designs it may not find, offers to move them and sends new ones to the right place.

<img src="https://github.com/user-attachments/assets/c619dd11-f4b3-45ed-8454-af92d992d6d8" width="720" alt="The web page warning that a Brother can't find 4 designs, with Show and Move them buttons and a red mark on each design">

| Pick your machine | Get warned before moving a design |
| --- | --- |
| <img src="https://github.com/user-attachments/assets/86b5ca8a-3e88-4fcd-bf95-84f85b6ca6cd" width="360" alt="The Machine dialog with Innov-is 750E, NV1250D chosen and its folder rule"> | <img src="https://github.com/user-attachments/assets/11766ce0-073b-45f8-969e-cdf7eb276a9a" width="360" alt="The Move to dialog warning that the Brother can't find the design in the Flowers folder"> |

The ⓘ button in the **Move to…** dialog shows your machine's rule. Nothing moves by itself, and a warning never stops you.

| Machines | Where designs go | How sure |
| --- | --- | --- |
| Brother Innov-is 750E, NV1250D | Top level only | [Maker's manual](https://www.manualslib.com/manual/22122/Brother-Nv1250d.html?page=180) |
| Brother SB7050E | Top level or one folder deep; at most 200 designs and folders | [Maker's manual](https://www.manualsdir.com/manuals/376980/brother-sb7050e.html?page=73) |
| Brother PE535, PE550D, SE600, SE625, SE630, SE700, SE725 | Top level or one folder deep | [Maker's support page](https://support.brother.com/g/b/faqend.aspx?c=us&lang=en&prod=hf_pe535eus&faqid=faqh00101509_000) |
| Brother Innov-is NS1750D, NS1850D, LB5000, LB5500, LB7000 | Top level or one folder deep | [Maker's support page](https://support.brother.com/g/b/faqend.aspx?c=us&lang=en&prod=hf_pe535eus&faqid=faqh00101509_000) |
| Brother NV1200, NQ1600E, BP2100 | Top level or one folder deep | [Maker's manual](https://www.manualslib.com/manual/22121/Brother-Nv1200.html?page=176) |
| Brother NV6000D, PR-620, PR650e | Folders, also folders inside folders | Maker's manuals: [PR-620](https://www.manualslib.com/manual/22136/Brother-Pr-620.html?page=134), [PR650e](https://www.manualslib.com/manual/976950/Brother-Pr650e.html?page=162), [NV6000D](https://www.manualslib.com/manual/22124/Brother-Nv6000d.html?page=267) |
| Brother Innov-is I, Ie, NV6700D, XV8500D | Folders, also folders inside folders | Maker's manuals: [I](https://download.brother.com/welcome/doch000432/nv6000nv1ug04en.pdf#page=267), [Ie, NV6700D](https://www.manualslib.com/manual/671339/Brother-882-W04.html?page=257), [XV8500D](https://download.brother.com/welcome/doch100153/inovxv_om02en.pdf#page=223) |
| Brother Luminaire XP1, XP2, XP3 | Folders, also folders inside folders | Maker's manuals: [XP1](https://download.brother.com/welcome/doch101447/xp1_omemb_04_en.pdf#page=120), [XP2](https://download.brother.com/welcome/doch102013/xp2_omemb02usca_en.pdf#page=120), [XP3](https://download.brother.com/welcome/doch102491/xp3_omemb01usca_en.pdf#page=109) |
| Brother Stellaire XJ1, XJ2, XE1, XE2 | Folders, also folders inside folders | An owner confirmed folders inside folders; the maker's manuals only mention folders: [XJ1](https://download.brother.com/welcome/doch101717/882w70_om01en.pdf#page=152), [XJ2](https://download.brother.com/welcome/doch102769/882w73_om01en.pdf#page=156), [XE1](https://download.brother.com/welcome/doch101722/882w80_w82_om02en.pdf#page=82), [XE2](https://download.brother.com/welcome/doch102775/882w83_w85_om01en.pdf#page=84) |
| Brother Aveneer EV1 | Folders, also folders inside folders | The [maker's manual](https://download.brother.com/welcome/doch103008/ev1om05usas_en.pdf#page=170) mentions folders; folders inside folders are assumed from the Stellaire |
| Janome MC200E, MC230E, MC12000, MB-4, MB-4S | A folder inside `EMB`, such as `EMB/Embf` | Maker's instructions: [MC230E](https://janome.com/wp-content/uploads/2024/10/formatting-your-usb-stick-for-first-time-use-mc230e.pdf), [MC12000](https://janome.com/wp-content/uploads/2024/10/formatting-your-usb-stick-for-first-time-use-mc12k.pdf), [MB-4](https://janome.com/wp-content/uploads/2024/10/formatting-your-usb-stick-for-first-time-use-mb-4.pdf) |
| Janome MC400E, MC500E | Top level, or a folder inside `EMB` | [Maker's instructions](https://janome.com/wp-content/uploads/2024/10/formatting-your-usb-stick-for-first-time-use-500e.pdf) |
| Janome MC15000, Skyline S9 | `EMB/Embf` or the top level | Maker's instructions: [MC15000](https://janome.com/wp-content/uploads/2024/10/formatting-your-usb-stick-for-first-time-use-mc15k.pdf), [Skyline S9](https://janome.com/wp-content/uploads/2024/10/formatting-your-usb-stick-for-first-time-use-skys9.pdf) |
| Other Janome, Elna | `EMB/Embf` | Advice only ([Janome Australia](https://janome.com.au/saving-files-for-janome-embroidery-machines/)) |
| Other Brother, Baby Lock, BERNINA, bernette, Husqvarna Viking, Pfaff, Singer, Ricoma, Tajima, Barudan, Melco | Top level | Advice only: no rule from the maker was found |

If your machine behaves differently, or you know the rule for one marked "advice only", please open an issue with the model and what you saw. This is a guide, not a promise: check your machine's manual. The project is not affiliated with any of these makers.

## Folders

<img src="https://github.com/user-attachments/assets/bff3e087-550a-4ebb-86ec-a098cdc06a2e" width="560" alt="The design list with the Flowers folder marked Incoming and an empty Halloween folder with a delete button">

- **Make a folder** with the folder button beside the search. Drag designs onto a folder, or select them and click **Move to…**.
- **Rename a folder** with its pencil button.
- **Delete a folder** with its trash button. The page always asks first, and says how many designs are in it. The device keeps the folder if it holds more than the page showed, for example a design added in the meantime.
- **Incoming folder**, at the bottom of the page, sets where designs from other apps go when the app names no folder. It has an **Incoming** badge in the list. Uploads from the web page go where **Send to** says instead.

| New folder | Incoming folder |
| --- | --- |
| <img src="https://github.com/user-attachments/assets/27eaf61b-14e7-4c49-8814-600d087ffc7e" width="360" alt="The New folder dialog with a name, the folder it goes inside and a warning about the machine"> | <img src="https://github.com/user-attachments/assets/37fa8d49-15e2-43f9-95fe-92b936d55b57" width="360" alt="The dialog that sets the folder for incoming designs, with a warning about the machine"> |

Both warn you when your machine can't find designs there.

## Connect it to ZigZag Studio

ZigZag Studio's "local connection" sends designs straight to the stick over your network, with no account. It is on the [`local-stick` branch](https://github.com/deantonious/zigzag/tree/local-stick) of a ZigZag fork and not in a ZigZag release yet.

1. Choose your machine, open **Send to Machine**, and click **Use a local connection**.

   <img src="https://github.com/user-attachments/assets/2e921921-d402-418b-b09d-3a3a63cddb2a" width="420" alt="Send to Machine with the Use a local connection link">

2. On the **Wi-Fi** step, click **Next** if the stick is already on your Wi-Fi. If not, do [Setup](#setup) first.

   <img src="https://github.com/user-attachments/assets/bfb4a448-5c14-4920-8d96-52fcf5e5e108" width="420" alt="The Wi-Fi step of Local connection">

3. On the **Address** step, type the stick's IP address (find it in your router's list of devices) or `embroidery-connect.local`, then click **Next**.

   <img src="https://github.com/user-attachments/assets/0b88899a-19b1-41b8-b5f6-48fb759cdb86" width="420" alt="The Address step with 192.168.1.50 typed">

4. On the **Pair device** step, tap **BOOT** once. The light pulses purple and Studio picks up the code by itself.

   <img src="https://github.com/user-attachments/assets/ae662e3b-88b8-43e8-952a-21f29b08c148" width="420" alt="The Pair device step waiting for the button">

   Or click **Enter the access code instead**, type the 8-digit code and click **Pair**.

   <img src="https://github.com/user-attachments/assets/79f0b4b1-5e71-4c6e-88f9-2b8d659e24cc" width="420" alt="Typing the access code instead">

5. The stick now appears as **Local stick · Embroidery Connect** in Send to Machine. A green dot on its icon means the machine is attached (amber: no USB host, grey: offline; hover for the words). Click **Send**. The light goes yellow, orange, then cyan, and flashes green three times when the design is on the machine.

   <img src="https://github.com/user-attachments/assets/44a7b908-fd4f-4e7d-bc82-ad7cc0f3ca4e" width="420" alt="Send to Machine with the Local stick row ready">

   <img src="https://github.com/user-attachments/assets/979ca381-8d2b-4db2-978c-17abab19ee47" width="420" alt="The same row after the design was sent">

6. To rename a stick, assign it to another machine, list or delete its files (**Files…**), or remove it (**Remove…**), open **Settings**, then **Local Connection**. Listing files briefly removes the drive from the machine.

   <img src="https://github.com/user-attachments/assets/bd4440f5-1f07-4042-9f18-11467308cff6" width="420" alt="The Local Connection page in Settings">

The incoming folder doesn't apply to `.jef` files sent from Studio: Studio puts them in `EMB/Embf` itself.

## Manager page

[`tools/manager.html`](tools/manager.html) is a small app in a single file for sending designs to one or more sticks and managing their files, without ZigZag Studio. Download it and double-click it: no install, no internet, no account. It needs firmware from this repo with CORS support (see below).

1. **Add a stick.** Click **Add stick**, type its address (`192.168.1.50` or `embroidery-connect.local`) and click **Check**. Then click **Pair with the stick's button** and tap **BOOT** once (the light pulses purple), or type the 8-digit access code.

   <img src="https://github.com/user-attachments/assets/90eee68f-4135-49f0-8f5d-0350846f2cb5" width="560" alt="Adding a stick: found, waiting for the button press">

2. **Send designs.** Pick the stick under **Send to**, then drop files on the box or click it to choose. Each file shows its progress and where it went: `.jef` files go to `EMB/Embf/`, others to the root (or to the incoming folder, if you set one), and a name already on the stick gets `-2`, `-3`... The stick card shows whether it is online and whether a machine is attached.

   <img src="https://github.com/user-attachments/assets/72426be2-91da-44d4-9166-1749c14814b1" width="560" alt="Three designs sent, one renamed to tulip-2.pes">

3. **Manage files.** **Files…** lists what is on the stick with sizes and free space. Tick files and click **Delete selected**.

   <img src="https://github.com/user-attachments/assets/0734530d-864b-4eeb-bcb1-50b30a3fdee8" width="560" alt="The files on a stick, one selected for deletion">

Sticks and their access codes are saved in your browser's local storage on that computer. **Remove** forgets a stick.

The stick answers cross-origin requests (CORS) so a page opened from disk can reach it. That is why `/api/status` leaves the access code out when the request comes from another website. A page opened from disk still gets it while the 2-minute pairing window is open, and so can a website that hides where it is from (from a sandboxed frame). The window only opens after a physical press of the BOOT button and closes after 2 minutes or the first use of the code.

Hosting the page on an HTTPS site won't work, because browsers block HTTPS pages from reaching plain-HTTP devices on your network. Open it from disk. Your browser may ask permission to access devices on your local network; allow it.

## Status light

One RGB light, so each state has its own colour and pattern. When several apply, the first row that matches wins.

| Pattern | Light | Meaning |
| --- | --- | --- |
| <img src="docs/led/storage-error.svg" alt="solid red"> | Solid red | Storage error: the drive could not be read and was left untouched (see [Reliability](#reliability)) |
| <img src="docs/led/forget-wifi.svg" alt="white fast blink, then solid red"> | White fast blink while BOOT is held (after 2 s), then solid red at 5 s | Forgetting Wi-Fi |
| <img src="docs/led/writing.svg" alt="solid orange"> | Solid orange | Writing: the drive is away from the machine |
| <img src="docs/led/handback.svg" alt="solid cyan"> | Solid cyan | Handing the drive back to the machine (USB reconnect) |
| <img src="docs/led/receiving.svg" alt="yellow fast blink"> | Yellow fast blink (4 per second) | Receiving a file over Wi-Fi |
| <img src="docs/led/saved.svg" alt="three green flashes"> | Three quick green flashes | File saved (checked by reading it back) |
| <img src="docs/led/failed.svg" alt="three red flashes"> | Three quick red flashes | Send failed |
| <img src="docs/led/pairing.svg" alt="purple pulse"> | Purple pulse (1.5 s) | Pairing window open; the access code is available |
| <img src="docs/led/setup.svg" alt="blue slow blink"> | Blue slow blink (1 s on, 1 s off) | Setup network is open |
| <img src="docs/led/connecting.svg" alt="blue fast blink"> | Blue fast blink | Joining Wi-Fi |
| <img src="docs/led/wifi-failed.svg" alt="red slow blink"> | Red slow blink | Wi-Fi failed (wrong password or network not found) |
| <img src="docs/led/online-machine.svg" alt="dim solid green"> | Dim solid green | Online, machine attached |
| <img src="docs/led/online-no-machine.svg" alt="green slow pulse"> | Green slow pulse (3 s) | Online, no machine attached |
| <img src="docs/led/boot.svg" alt="dim solid white"> | Dim solid white | Booting |

Each strip shows about 4 seconds of the light, left to right; gaps are the light off.

The flashes wait until writing and the USB reconnect are over, so they appear once the machine can see the file. A board without a light skips all of this.

## Screen

LilyGO T-Dongle-S3 only: its 160x80 LCD shows what the device is doing. When several apply, the first row that matches wins.

| | | |
| :---: | :---: | :---: |
| <img src="https://github.com/user-attachments/assets/70c907d0-3a77-45c3-aca4-f1c90afb9e82" width="240" alt="Screen showing the access code 1234 5678 on eight tiles, with embroidery-connect.local and the IP address"><br>Access code | <img src="https://github.com/user-attachments/assets/554e8c37-23b3-4966-9247-48b84b36d361" width="240" alt="Screen showing a ring at 24 percent used beside 24.2 GB free, 14 designs and a connected machine"><br>Storage | <img src="https://github.com/user-attachments/assets/7b9bde86-80cb-4fae-9ab7-c1cfd37e8a2a" width="240" alt="Screen showing the preview of a flower design with its size, stitch count, thread colors and position"><br>Design |
| <img src="https://github.com/user-attachments/assets/30f0a307-60d6-4fa6-89c6-886ba692dd62" width="240" alt="Screen showing the setup Wi-Fi QR code, the network name and the access code"><br>Wi-Fi setup | <img src="https://github.com/user-attachments/assets/4c88fe46-513d-4d97-99ee-9af390ed2e04" width="240" alt="Screen showing a file arriving with a progress bar at 63 percent"><br>Receiving | <img src="https://github.com/user-attachments/assets/917d624e-75a9-4f39-86cc-16e8949122cf" width="240" alt="Screen showing a check mark and Saved"><br>Saved |
| <img src="https://github.com/user-attachments/assets/2abf7a28-6879-474d-87c2-d7901e5003e5" width="240" alt="Screen showing the access code during the pairing window with the seconds left"><br>Pairing |  |  |

The same screens have their own layout for a device that sits vertically:

| | | | |
| :---: | :---: | :---: | :---: |
| <img src="https://github.com/user-attachments/assets/917c66e2-9f42-420f-8041-2399cbab6dbe" width="134" alt="Vertical screen with the access code in two rows of four tiles above the name and IP address"><br>Access code | <img src="https://github.com/user-attachments/assets/da8d4487-d6d5-4e9c-b66a-1a71408f2911" width="134" alt="Vertical screen with the storage ring above the free space"><br>Storage | <img src="https://github.com/user-attachments/assets/b71c2a93-90c5-4a71-9e88-17a5f00c0e07" width="134" alt="Vertical screen with a flower design preview above its name, size, stitch count and colors"><br>Design | <img src="https://github.com/user-attachments/assets/0dbfac22-3f45-496f-9edb-f4f0766b3868" width="134" alt="Vertical screen with the setup Wi-Fi QR code above the network name and access code"><br>Wi-Fi setup |

These pictures are rendered from the firmware's drawing code with made-up data, not photos of a device.

### Customizing the screen

Open the device's web page and press **Customize screen** at the bottom. A preview, drawn by the device itself, shows what you get before you save. The device remembers it all across restarts and Forget Wi-Fi.

Between transfers the screen goes through these pages. Tick the ones you want and put them in order:

| Page | Shows | At first |
| --- | --- | --- |
| Access code | The code, the `.local` name and the IP address | on |
| Storage and machine | Free space, number of designs, whether a machine is connected | on |
| Designs | A preview with the name, size, stitches and thread colors | on |
| Web page | A QR code that opens the device's web page | off |
| Wi-Fi | How strong the signal is, the network's name, the `.local` name and the IP address | off |
| Your text | Up to 40 characters on a colored patch, such as a name for the device | off |
| Your picture | A picture that fills the screen, cropped to fit | off |

For **Designs** you choose where they come from (the whole drive, only the top level, or one folder with or without the folders inside it), which ones (all, 3 each time the page comes round, or only the newest 1, 3, 5 or 10), the order, and what stands next to the picture. "Newest" goes by when the device first saw a design, as it has no clock; a design you move or rename counts as new.

A page with nothing to show, such as an empty folder, is skipped. You can also set how long each page stays and when the screen dims.

Your picture is kept in the device's own memory, not on the drive. While there is one, there is room for 5 fewer design previews.

To suit the way the device sits in your USB port, pick one of four ways:

| Choice | Rotation | USB plug |
| --- | --- | --- |
| Horizontal (default) | 0 | right |
| Vertical | 90 | top |
| Horizontal, flipped | 180 | left |
| Vertical, flipped | 270 | bottom |

When it shows what:

| When | Screen |
| --- | --- |
| Starting up | The logo, **Embroidery Connect**, "Starting…" |
| The drive can't be read | **Storage error**, or what is wrong with the card, such as **Card is exFAT / Use FAT32** |
| BOOT held for 2 s, then 5 s | **Keep holding to forget Wi-Fi**, then **Forgetting Wi-Fi** |
| A file is arriving | **Receiving** with the name and a progress bar, then **Saving…** (when the file was buffered in memory), then **Saved** or **Failed** for 3 s |
| Pairing window open (on your Wi-Fi) | The access code and the seconds left |
| Setup network is open | A QR code that joins it, the network name and the access code |
| Joining Wi-Fi | **Joining Wi-Fi**, or **Wi-Fi failed** with the reason |
| Otherwise | The slideshow |

The slideshow is what you chose under [Customizing the screen](#customizing-the-screen). Unless you changed it, it goes round: the access code (with the `.local` name and IP address), then storage (free space, number of designs, whether a machine is connected), then up to three designs. Each later round shows the next designs. A design you have just sent is shown first. A design screen has a preview, the file name, the size in mm, stitches, a dot for each thread color and its position, such as 2/14; if the file can't be read, it shows the file type, "Can't preview" and the file size instead. Slideshow pages slide from one to the next, and a thin bar along the bottom fills up until the next one comes.

> **Unless you turn that page off, the access code is always in the rotation.** Anyone who can see the screen and is on the same Wi-Fi could send or delete files. With the page off, a press of BOOT still shows the code for 2 minutes.

The setup QR code is small. The network name is next to it in case a phone can't scan it.

The screen dims after 5 minutes without activity, unless you chose another time. Pressing BOOT, a transfer, a change of screen (other than the slideshow moving on) or a machine connecting or disconnecting wakes it. It stays bright during setup and pairing.

### Design previews

The screen previews PES, PEC, JEF, DST and EXP files, for up to 128 designs. JEF, DST and EXP colors are stand-ins.

Previews are made at power-on, before the machine sees the drive, and after each send (also after a delete or rescan), never while a machine is using the drive. On a start with many new designs the drive can appear up to about 5 s later. Designs left over are done after later sends, or while no USB host is attached. Designs copied onto the drive over USB from a PC appear after the next send or replug.

### Options

Under **Embroidery Connect** in `idf.py menuconfig`:

| Option | Default | Does |
| --- | --- | --- |
| `EC_DISPLAY_ROTATION_CHOICE` | 0 | Screen rotation (0, 90, 180 or 270 degrees clockwise) until one is picked on the web page |
| `EC_DISPLAY_SLIDE_S` | 5 | Seconds per slide (2 to 60) until it is set on the web page |
| `EC_DISPLAY_DIM_AFTER_S` | 300 | Idle seconds before the screen dims to 10 % (0 = never) until it is set on the web page |

## TF card

Boards with a card slot (today the T-Dongle-S3) use the card as the drive when one is in the slot at power-on, and the internal storage otherwise. Insert or remove a card only with the device unplugged.

The card has to be **FAT32** or FAT16, which is also what embroidery machines read. Cards of 64 GB and more are usually sold formatted as **exFAT**, which the device can't read. NTFS and GPT-partitioned cards can't be read either.

A card that can't be read is never touched. The screen says what is wrong, `/api/status` reports it, and the web page offers two ways out:

- Format it as FAT32 on a computer. This is the way if anything on the card is still needed: copy it off first.
- Press **Format card…** on the web page and type `ERASE`. **Everything on the card is erased.** It becomes FAT32 (FAT16 up to 512 MB) in one partition. A big card can take a few minutes; keep the device plugged in until it is done.

A card that can be read is never formatted by the device, and nothing is formatted without being asked for. A card with read errors is not offered for formatting.

At power-on the device tries a card several times, also at a lower speed and with one data line. An empty slot costs under half a second; a card that does not answer can delay the start by about 10 seconds. If the card still does not respond, the internal storage is used and the web page and the screen say so: **unplug the device and plug it in again**.

## Transfer speed

- **Internal storage** is flash memory that is erased 4 KB at a time. The firmware collects the small writes of the file system and of the machine into whole 4 KB pieces before they go to flash, which needs far fewer erases. Nothing stays only in memory once a command from the computer or a request over Wi-Fi has been answered.
- **Wi-Fi** power saving is off while the device is being used over HTTP, and back on about 10 seconds after the last request, so that an idle device draws little from the machine's USB port.
- **USB** on the ESP32-S3 is full speed, about 1 MB/s at the very most, with or without a card.

## Reliability

- **Receive first, then write.** The whole upload is held in memory (PSRAM on the S3-Zero) and only when it has arrived completely is the drive taken from the machine. A dropped connection never touches the drive. If a file is too big for memory (a T-Dongle without PSRAM and a large file), it is streamed to the drive instead.
- **Read-back check.** The saved file is read back and compared before `201` is returned. A mismatch restores the previous copy and returns `500`.
- **One USB reconnect per burst.** After a change the drive stays with the stick for about 0.8 s; more changes in that time (several uploads or deletes in a row) reuse it. Then the stick unplugs and replugs itself once, so the machine rescans.
- **Power cut while replacing.** Before an upload or a move replaces a file, the device notes which one. If power is lost in the middle, the next start finishes the job before the machine sees the drive: the name holds the complete old or new design, and a move that didn't happen leaves both files.
- **Downloads.** A file that fits in memory is read first and the drive goes back to the machine before it is sent; a bigger one is sent while the device still holds the drive.
- **Power cuts.** A file is not reported as saved before it is in flash or on the card. As on any FAT drive, pulling the plug in the middle of a write can still damage what is being written, including the folder or file table that lists the files. Don't unplug while the light says writing, and keep copies of your designs on a computer.
- **No automatic format after first setup.** A blank stick formats itself once. After that, a volume that fails to mount is left alone: Wi-Fi and the web page keep running, the light is solid red, uploads return `503`, and `storageOk` is `false`. The web page then shows a **Format drive** button (also when the drive is FAT12), which calls `POST /api/format`.
- **Power.** Wi-Fi transmit power is capped at 15 dBm (`EC_WIFI_MAX_TX_QDBM`) to ease the load on weak USB ports. `uptime` and `reset` in `/api/status` tell you whether a "disconnect" was really a restart (`brownout`, `panic`, `watchdog`).

## HTTP API

Routes that need the access code expect it in the `X-Access-Code` header and answer `401` without it. After 10 wrong codes in a row from one address, that address gets `429` with a `Retry-After` header for a minute, whatever code it sends; then it has 10 more tries.

Responses carry CORS headers (`Access-Control-Allow-Origin` echoes the request's `Origin`), and `/api/*` and `/files` answer `OPTIONS` preflights with `204`, including Chrome's private-network preflight. This lets a page from another origin, such as [the manager page](#manager-page) opened from disk, call the API.

| Route | Auth | Purpose | Main responses |
| --- | --- | --- | --- |
| `GET /` | no | The web page, sent gzip-compressed with an `ETag`; `304` when `If-None-Match` has it. During setup it redirects to `/setup` | 200, 302, 304 |
| `GET /api/status` | no | Board, storage, network and reset info | 200 |
| `GET /api/files` | yes | List files and free space (up to 500 entries, 3 levels deep), plus `folders` (up to 200, empty ones too, 3 levels deep) and `incoming` (the folder set with `/api/incoming`, empty when not set). `truncated` is `true` when either list was cut | 200, 500, 503 |
| `GET /files?path=...` | yes | Download a file (used by the web page's design previews) | 200, 400, 401, 404, 429, 503, 500 |
| `POST /files?path=...` | yes | Upload a file; add `&replace=1` to overwrite. A path with no folder goes into the incoming folder when one is set, unless you add `&exact=1`. Answers `{"path":"...","size":n}` with the path the file was stored at | 201, 400, 401, 408, 409, 411, 413, 429, 503, 507, 500 |
| `DELETE /files?path=...` | yes | Delete a file | 204, 400, 401, 404, 429, 503, 500 |
| `POST /api/move?from=...&to=...` | yes | Move or rename a file or folder; folders missing from `to` are created. Answers 409 if `to` exists; add `&replace=1` to replace an existing file (never a folder). Answers `{"path":"..."}` | 200, 400, 401, 404, 409, 429, 503, 500 |
| `POST /api/folder?path=` | yes | Make a folder, and any folders missing above it (at most 3 deep). Answers `{"path":"..."}` | 201, 400, 401, 409, 429, 503, 500 |
| `DELETE /api/folder?path=` | yes | Delete an empty folder (409 if it isn't). Add `&files=n` to delete a folder with everything in it, subfolders and hidden files too: `n` is the number of files `/api/files` lists inside it, and the answer is 409 with nothing deleted if the folder holds any other number | 204, 400, 401, 404, 409, 429, 503, 500 |
| `POST /api/incoming?folder=` | yes | Set the folder for uploads that name none: at most 3 deep and 60 bytes; an empty value clears it. It needn't exist yet, and follows a move or rename of it. Kept across restarts and Forget Wi-Fi. Answers `{"incoming":"..."}` | 200, 400, 401, 429, 500 |
| `POST /api/rescan` | yes | Make the machine rescan (USB reconnect) | 204, 401, 429, 503 |
| `POST /api/format?confirm=yes` | yes | Erase and re-create the internal drive (not for a TF card) | 200, 400, 401, 429, 500 |
| `POST /api/format?confirm=erase-card` | yes | Erase an **unreadable** TF card and format it as FAT32 (FAT16 for small cards). Refused for a readable card or one with read errors. Can take minutes | 200, 400, 401, 429, 500 |
| `POST /api/forget-wifi` | yes | Forget Wi-Fi and restart into setup | 202, 401, 429 |
| `POST /api/hostname?name=` | yes | Rename the device (`<name>.local`); an empty name restores the default. Kept across restarts and Forget Wi-Fi | 200, 400, 401, 429 |
| `POST /api/machine?id=` | yes | Remember which machine the device is plugged into: up to 32 characters of `a-z`, `0-9` and `-`; an empty id clears it. The device only stores the id (the web page knows the machines). Answers `{"machine":"..."}`. Kept across restarts and Forget Wi-Fi | 200, 400, 401, 429, 500 |
| `GET /api/display` | yes | What the screen shows: the settings below, `picture` (`true` if there is one) and `designs` (paths with a preview, newest first) | 200, 401, 404 (no screen), 429 |
| `POST /api/display?rotation=` | yes | Change one or more screen settings, in the address or as a form in the body; see below. `rotation` is `0`, `90`, `180` or `270` degrees clockwise. Kept across restarts and Forget Wi-Fi | 200 (the settings), 400, 401, 404 (no screen), 429, 500 |
| `POST /api/display/preview` | yes | Draw one page without saving: `page` and `upright` (`0` or `1`), for a design also `design` (its path), `position` and `total`, and any settings to try. Answers 25,600 bytes: RGB565 pixels in little endian, 160x80, or 80x160 when upright | 200, 400, 401, 404 (no screen or design), 429, 500 |
| `GET /api/display/thumb?path=` | yes | A design's preview from the device's memory, 72x72 RGB565 in little endian. Doesn't take the drive from the machine. With `&size=<bytes>`, answers 404 unless the preview was made from a file of that size | 200, 400, 401, 404, 429 |
| `POST /api/display/picture` | yes | The picture for the `picture` page: 51,200 bytes of RGB565 in little endian, 160x80 and then 80x160. A failed upload leaves no picture | 204, 400, 401, 404 (no screen), 429, 500 |
| `DELETE /api/display/picture` | yes | Remove the picture | 204, 401, 404 (no screen), 429, 500 |

The screen settings of `/api/display`:

| Setting | Value |
| --- | --- |
| `pages` | `code`, `storage`, `design`, `address`, `wifi`, `label` and `picture` in the order shown, separated by commas, with a `-` in front of a page that is off. Pages left out are off |
| `from`, `inside` | The designs' folder: `*` for the whole drive, empty for the top level, or a path; `1` to include the folders inside it |
| `newest` | How many of the newest designs to show, all of them every round. `0` for all designs, 3 a round |
| `order` | `new` (newest first), `name` or `shuffle` |
| `fresh` | `1` to show a design as soon as it is sent |
| `details` | What stands next to a design: any of `name`, `size`, `stitches` and `colors`, separated by commas |
| `text`, `color` | The label: up to 40 characters, and `teal`, `amber`, `pink`, `purple` or `white` |
| `slide`, `dim` | Seconds per page (2 to 3600), and idle seconds before the screen dims (`0` for never) |

`GET /api/status` returns `board`, `storage`, `storageOk`, `fs` (`FAT12`, `FAT16`, `FAT32`, `exFAT` or `unknown`), `formatRecommended` (`true` when the internal drive is FAT12), `ip`, `name`, `hostname`, `machine` (the id set with `/api/machine`, empty when not set), `usbHost`, `busy` (the drive is away from the machine, including the short wait and reconnect after a change), `uptime` (seconds), `reset` (why the stick last started: `power-on`, `brownout`, `panic`, `watchdog`, `software` or `other`), `net` (`setup`, `connecting` or `online`) and `pairing` (`true` while the pairing window is open). `code` is included only while `pairing` is `true` or the setup network is up, and not for a request whose `Origin` is an `http` or `https` address other than the device's own. `wifiError` appears after a failed join. `rotation` (the screen's, in degrees) appears only on boards with a screen.

`card` appears only on boards with a card slot: `state` is `none` (no card), `ready` (in use), `unreadable` (in the slot, but its file system can't be read) or `error` (a card seems to be there but does not respond; `storage` is then `Flash`). With `ready` and `unreadable` there is `size` in bytes, and `fs`: `FAT32`, `FAT16`, `FAT12`, `exFAT`, `NTFS`, `GPT`, `damaged FAT`, `no file system` or `read error`.

## Sending a design

```sh
curl -H "X-Access-Code: 12345678" --data-binary @poppy.jef \
  "http://embroidery-connect.local/files?path=EMB/Embf/poppy.jef"
```

If you set an incoming folder on the web page, a path with no folder such as `path=poppy.pes` is stored there; a path that has a folder is always kept as it is.

| Rule | What happens otherwise |
| --- | --- |
| A path has at most 95 bytes and 3 folders | 400 |
| A `Content-Length` header is required | 411 |
| A file is at most 8 MiB | 413 |
| The upload must arrive completely | 400 (408 on a stall) |
| The storage must be healthy | 503 |
| An existing name is kept unless you add `&replace=1` | 409 |
| There must be room for the file plus 16 KiB | 507 |

Uploads are written to a temporary file, read back and renamed, so a dropped connection never leaves half a design behind.

While a file is listed, written or deleted, the drive is briefly taken away from the machine. Keep the machine idle while you send. After a change the stick replugs itself once so the machine rescans; some machines still only notice new files after you leave and reopen their USB menu.

## Troubleshooting

- **Can't flash.** Enter download mode: hold **BOOT**, tap **RESET**, then release **BOOT**.
- **Machine rejects the stick, but logs are needed.** The `boards/usb_log.defaults` debug build adds a USB serial (CDC) port next to the drive. Some machines reject such composite devices, so use the normal build on the machine.
- **Won't join Wi-Fi.** Only 2.4 GHz networks work. A red slow blink means the password was wrong or the network wasn't found.
- **Stick seemed to disconnect.** Check `reset` and `uptime` in `/api/status`: `brownout` points at a weak USB port, `panic` or `watchdog` at a firmware problem.
- **Machine shows an empty file list, but the files are there on a PC.** The drive is probably FAT12, which some machines can't read. Sticks set up by early firmware could have been formatted that way. Check `fs` in `/api/status` (the stick's page also shows a warning), copy your designs off, use **Format drive** on the stick's page (FAT16, 512-byte clusters), then copy them back.
- **Can't find the device on the network.** Plug it into a PC and open `DEVICE-INFO.TXT` on the drive: it shows the address the device last had.
- **The files on a card are missing, others show instead.** The card did not respond and the internal storage is in use. Unplug the device and plug it in again. `card.state` in `/api/status` is then `error`.
- **Lost the access code.** Tap **BOOT** and open `http://embroidery-connect.local` within 120 seconds. A T-Dongle-S3 shows it on its screen.

## ☕ Support

This firmware is free and always will be. If it saved you a trip to the machine with a USB stick, you can support its development on Ko-fi. Thank you!

[![Support on Ko-fi](https://img.shields.io/badge/Ko--fi-Support%20the%20project-FF5E5B?logo=ko-fi&logoColor=white)](https://ko-fi.com/deantonious)

## License

MIT. See [LICENSE](LICENSE).

The screen uses the Nunito font by The Nunito Project Authors, under the SIL Open Font License 1.1; the notice is in [`main/font_nunito.c`](main/font_nunito.c).
