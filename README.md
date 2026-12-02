# ESP32-S3 9-Key USB Macropad

A 3x3 macropad that shows up as a USB keyboard + media-key device. Each key can be reassigned from a web page (shortcuts, media keys, text macros). Wi-Fi is used only for configuration and firmware updates, not for typing.

Files in this folder:

| File | Purpose |
|---|---|
| `macropad.ino` | The firmware (single file) |
| `platformio.ini` | Build configuration (used by the GitHub auto-build, optional locally) |
| `.github/workflows/build.yml` | GitHub Action that compiles the firmware in the cloud (section 8) |
| `.gitignore` | Keeps build folders out of the GitHub repo |
| `README.md` | This guide |

---

## 1. Parts

- 1x ESP32-S3 board with native USB (e.g. ESP32-S3 SuperMini), 4 MB flash
- 9x Cherry MX-style switches (hot-swap sockets or soldered)
- 1x 0.96" I2C OLED, 128x64, SSD1315 (works as SSD1306), 4 pins: GND, VCC, SCL, SDA
- Wire, soldering tools, USB-C data cable (not a charge-only cable)
- Optional: keycaps, case/plate

No diodes and no key matrix are needed. Every switch has its own GPIO pin.

---

## 2. Wiring

### Switches (9x)

Each switch has two contacts. Wire **one contact to the GPIO pin** and **the other contact to GND**. Polarity does not matter. All the GND sides can be daisy-chained to one GND wire.

Keys are numbered like a numpad: **Key 1 is bottom-left, Key 9 is top-right**.

```
Layout (looking at the pad from above):

  [Key 7] [Key 8] [Key 9]
  [Key 4] [Key 5] [Key 6]
  [Key 1] [Key 2] [Key 3]
```

Default pin map (editable at the top of `macropad.ino`):

| Key | Position | GPIO |
|---|---|---|
| Key 1 | bottom-left | 10 |
| Key 2 | bottom-middle | 11 |
| Key 3 | bottom-right | 12 |
| Key 4 | middle-left | 7 |
| Key 5 | center | 6 |
| Key 6 | middle-right | 5 |
| Key 7 | top-left | 1 |
| Key 8 | top-middle | 2 |
| Key 9 | top-right | 4 |

If you already wired the earlier version (GPIO 1, 2, 4 on the top row down to 10, 11, 12 on the bottom row), nothing needs rewiring. Only the numbering changed. Key 4 and Key 6 were swapped in version 1.1.1 (the physical middle-left switch is Key 4 on GPIO 7, the middle-right is Key 6 on GPIO 5).

The firmware enables the internal pull-ups (`INPUT_PULLUP`), so **no external resistors** are needed. A pressed key reads LOW.

### OLED

| OLED pin | ESP32-S3 |
|---|---|
| GND | GND |
| VCC | 3V3 (**not 5V** unless your module says it is 5V tolerant) |
| SDA | GPIO 8 |
| SCL | GPIO 9 |

The default I2C address is `0x3C`. If the screen stays blank, see Troubleshooting.

### Pins to avoid when changing the map

- GPIO 19 and 20: native USB (D- / D+), needed for the keyboard
- GPIO 0, 3, 45, 46: boot/strapping pins
- Check that the GPIOs you choose are actually broken out on your specific board

If you change pins, edit only these lines at the top of `macropad.ino`:

```cpp
static const uint8_t KEY_PINS[9] = {1, 2, 4, 5, 6, 7, 10, 11, 12};
static const uint8_t PIN_SDA = 8;
static const uint8_t PIN_SCL = 9;
```

---

## 3. Software setup (Arduino IDE)

1. Install Arduino IDE 2.x.
2. Open **File > Preferences** and add this to "Additional boards manager URLs":
   `https://espressif.github.io/arduino-esp32/package_esp32_index.json`
3. **Tools > Board > Boards Manager**, search `esp32`, install **esp32 by Espressif Systems** (version 2.0.14 or newer, 3.x is fine).
4. Install libraries via **Tools > Manage Libraries**:
   - `Adafruit SSD1306`
   - `Adafruit GFX Library`
   - `Adafruit BusIO` (usually installed automatically)
   - `NimBLE-Arduino` by h2zero (version 2.x), for Bluetooth
5. Install the async web server libraries from GitHub (**Sketch > Include Library > Add .ZIP Library**, download each as a ZIP from the repo's "Code > Download ZIP"):
   - `mathieucarbou/AsyncTCP`
   - `mathieucarbou/ESPAsyncWebServer`

   Do not use the old `me-no-dev` versions with core 3.x. If you already installed them, remove them first from your Arduino `libraries` folder.
6. Put `macropad.ino` in a folder named exactly `macropad` (folder name and file name must match).

### Tools menu settings (all of these matter)

| Setting | Value |
|---|---|
| Board | **ESP32S3 Dev Module** |
| USB Mode | **USB-OTG (TinyUSB)** |
| USB CDC On Boot | Disabled |
| Upload Mode | UART0 / Hardware CDC |
| Partition Scheme | **Minimal SPIFFS (1.9MB APP with OTA/190KB SPIFFS)** |
| Flash Size | 4MB (match your board) |

If the board is wrong or USB Mode is wrong, the build stops with a message that tells you which one.

Bluetooth makes the firmware bigger, which is why the Minimal SPIFFS scheme is used (it still has two app slots for OTA). If you do not want Bluetooth, set `#define ENABLE_BLE 0` at the top of `macropad.ino`; then you do not need NimBLE-Arduino and the "Default 4MB with spiffs" scheme is fine.

---

## 4. First flash (by USB cable)

In TinyUSB mode the board cannot be auto-reset by the IDE, so enter the bootloader by hand:

1. Hold the **BOOT** button.
2. Tap **RESET** (or plug in the USB cable while holding BOOT).
3. Release **BOOT**. A new COM port appears.
4. Select that port in **Tools > Port** and click **Upload**.
5. When it finishes, press **RESET**. The board now appears to the PC as a keyboard, and the COM port disappears (this is normal).

After this first flash you can update over Wi-Fi (section 7) and will rarely need the cable again.

---

## 5. First boot: Wi-Fi setup

With no saved Wi-Fi, the pad starts its own access point:

1. The OLED shows **SETUP MODE** with the network name, password and IP.
2. On your phone or PC join Wi-Fi **`macropad`**, password **`macropad123`**.
3. The setup page opens automatically (captive portal). If not, open `http://192.168.4.1`.
4. Pick or type your home Wi-Fi name, enter the password, press **Save & connect**.
5. The pad reboots and connects. The OLED shows your network and its **IP address**.
6. Reconnect your phone or PC to your normal Wi-Fi.

Only 2.4 GHz Wi-Fi works with the ESP32-S3.

If connecting fails after 15 seconds, the pad falls back to the setup AP so you can re-enter the details.

---

## 6. Configuring the keys

Open the IP shown on the OLED in a browser (or `http://macropad.local`).

1. Tap one of the 9 keys in the grid.
2. Choose an **Action type**:
   - **Keyboard key / shortcut:** tick any modifiers (Left/Right Ctrl, Shift, Alt, Win/Cmd) and choose a key. You can use modifiers alone, or combos like Ctrl+Shift+Esc, Win+L, Ctrl+C.
   - **Media / consumer key:** Volume Up/Down, Mute, Play/Pause, Next/Previous Track, Stop, Calculator, Browser Home.
   - **Text macro:** types up to 40 characters when pressed (US keyboard layout).
   - **Unassigned.**
3. Press **Save**. It takes effect immediately and is stored permanently.

Available keys: A-Z, 0-9, F1-F24, Enter, Esc, Backspace, Tab, Space, Caps Lock, Insert, Delete, Home, End, Page Up/Down, arrows, Print Screen, Scroll Lock, Pause, Menu, the full numpad, and symbol keys.

The web grid matches the physical layout. Default bindings on a fresh pad are **F13 to F21** (Key 1 to Key 9). These keys exist in most software (OBS, AutoHotkey, Windows shortcuts) without clashing with anything.

The top bar of the page shows your connection, and the last pressed key is highlighted live.

---

### Bluetooth (BLE) mode

The pad always works over USB. In the **Output** card on the web page you can choose where keystrokes go:

| Setting | Behaviour |
|---|---|
| USB only | default |
| Bluetooth (BLE) only | keystrokes go to the paired Bluetooth host only |
| USB + Bluetooth | keystrokes go to both |

Pairing:

1. Open the web page, **Output**, choose Bluetooth or USB + Bluetooth, press **Apply**. The OLED header shows `BLE ..` while it waits.
2. On your PC or phone open Bluetooth settings and add a new device named **Macropad** ("Just Works" pairing, no PIN).
3. When connected the OLED shows `BLE ok`. The choice is saved and Bluetooth restarts automatically after every boot.

Notes:

- Bluetooth uses the same key bindings as USB (shortcuts, media keys, text macros).
- Text macros are slower over Bluetooth (about 25 ms per character).
- Only Bluetooth Low Energy is supported (the ESP32-S3 has no classic Bluetooth). That works with Windows 10/11, Android, iOS/iPadOS and macOS.
- If a host refuses to reconnect, press **Forget pairings** on the web page and also remove "Macropad" in the host's Bluetooth settings, then pair again.
- If you switch back to USB only, advertising stops. An already connected host may stay connected until the pad is restarted, but receives nothing.

---

## 7. Updating the firmware over Wi-Fi (OTA)

1. In Arduino IDE: **Sketch > Export Compiled Binary**.
2. Open the sketch folder (**Sketch > Show Sketch Folder**) and find `macropad.ino.bin` (the plain one, **not** `...bootloader.bin`, `...partitions.bin` or `...merged.bin`). It may be in a `build` subfolder.
3. Open the macropad web page, go to **Firmware update (OTA)**, choose that file, press **Upload & flash**.
4. The OLED shows progress. The pad reboots by itself and the page reloads.

Your keymap and Wi-Fi settings are kept across updates.

---

## 8. Updating without Arduino IDE or BOOT/RESET buttons

Any change to the firmware code has to be compiled once. That cannot happen on the pad itself, so the easiest way to avoid the Arduino IDE is to let GitHub compile it for you in the cloud (free) and let the pad download the result over Wi-Fi.

### One-time setup (about 10 minutes)

1. Create a free GitHub account and a new **public** repository (for example `macropad`). Public is required so the pad can download without logging in.
2. In the repository choose **Add file > Upload files** and upload these from this folder:
   - `macropad.ino`
   - `platformio.ini`
   - `.gitignore`
   - the `.github` folder (drag the whole folder in; if your browser does not show it, use **Add file > Create new file**, type `.github/workflows/build.yml` as the name and paste the file contents)
3. Click **Commit changes**. Open the **Actions** tab. The "Build firmware" run takes about 5 to 10 minutes the first time. Wait for the green check.
4. Open the **Releases** section of the repo. A release named "Latest firmware" now contains:
   - `macropad-firmware.bin` (use this for updates over Wi-Fi or the web upload)
   - `macropad-firmware.md5` (optional checksum)
   - `macropad-full.bin` (complete image for the first flash by cable, see below)
5. Your permanent update link is:
   `https://github.com/YOUR_USER/YOUR_REPO/releases/download/latest/macropad-firmware.bin`

### First time on the pad

The pad needs this version (1.1.0 or newer) installed once by the old way (Arduino IDE or cable). After that it can update itself.

Cable flashing without Arduino IDE, using the full image:
1. Download `macropad-full.bin` from the release.
2. If the pad already runs this firmware, use the web page: **Firmware update > C) Restart in USB flashing mode**. Otherwise hold BOOT, tap RESET, release BOOT.
3. In Chrome or Edge open https://espressif.github.io/esptool-js/ , connect to the new COM port, set flash address `0x0`, choose `macropad-full.bin` and press Program.
4. Press RESET (or re-plug USB).

### Every later update

1. Replace `macropad.ino` in the repository (open the file, pencil icon, paste the new code, Commit). Whenever I give you a new version, this is all you do.
2. Wait for the green check in the Actions tab (a few minutes).
3. Open the pad's web page, **Firmware update > A)**, paste the link once, press **Save link**, then **Update now**. Progress shows on the page and on the OLED, then the pad reboots.

Your key bindings, Wi-Fi settings, Bluetooth pairings and output mode are kept across updates.

### Other update options on the web page

| Option | When to use it |
|---|---|
| A) Update from a link | Normal updates with the GitHub link |
| B) Upload a .bin file | You have a `macropad-firmware.bin` on your device (from GitHub or exported from Arduino IDE) |
| C) USB flashing mode | Cable flashing without pressing BOOT/RESET |
| Backup & restore | Save or load all key bindings (and the output mode) as a `.json` file; no compile needed |

Notes:

- The link download does not verify the server's certificate. Only use links you control. You can paste the checksum from `macropad-firmware.md5` into the MD5 field to verify the file.
- If an update fails or is interrupted, the pad keeps running the old firmware.
- Changes to key bindings and the output mode never need a new firmware; use the web page or Backup & restore.

---

## 9. Resetting Wi-Fi

Two ways:

- **Web page:** press **Reset Wi-Fi & start setup AP** at the bottom.
- **At boot:** hold **Key 1 + Key 9** (bottom-left + top-right) while plugging in or resetting the pad. The OLED shows "Wi-Fi reset!" and starts the setup AP.

Your key bindings are not erased by a Wi-Fi reset.

---

## 10. Troubleshooting

**Compile error: `'USBHIDKeyboard' does not name a type`**
Wrong board or USB Mode. Use Board `ESP32S3 Dev Module` and USB Mode `USB-OTG (TinyUSB)`, then rebuild.

**Compile errors about `ESPAsyncWebServer` / `AsyncTCP`**
Install the `mathieucarbou` versions and remove any `me-no-dev` copies.

**PC does not see a keyboard**
- Use a data-capable USB cable.
- USB Mode must be `USB-OTG (TinyUSB)`.
- Re-flash after changing the setting, then press RESET.
- Plug into the board's native USB port (if your board has two ports, use the one marked USB, not UART).

**Cannot upload, no COM port**
Enter the bootloader manually (BOOT held, tap RESET, release BOOT), then upload.

**OLED is blank**
- Check wiring: SDA to GPIO 8, SCL to GPIO 9, VCC to 3V3.
- Some modules use address `0x3D`. Change `OLED_ADDR` at the top of the sketch.
- Make sure SDA/SCL are not swapped.

**A key does nothing or fires constantly**
- Check that one side of the switch goes to its GPIO and the other side to GND.
- Make sure the GPIO number in `KEY_PINS` matches the pin you wired.
- A key that fires constantly usually has its GPIO shorted to GND.

**Web page does not load**
- Make sure your phone/PC is on the same Wi-Fi as the pad (2.4 GHz network).
- Use the IP shown on the OLED. `macropad.local` does not work on some Android phones.

**OTA fails**
- Use the plain `macropad.ino.bin`, not the bootloader/partitions/merged files.
- Partition Scheme must be `Minimal SPIFFS` (or another scheme with two app slots) for the first flash. If you flashed with a "Huge APP" or "No OTA" scheme, re-flash by cable with the right scheme.
- Keep the page open and stay on Wi-Fi until it finishes.

**Text macro types wrong characters**
Macros assume a US keyboard layout on the PC. Other layouts map characters differently. For shortcuts, prefer the key + modifier action type.

**Bluetooth: pad not found in the Bluetooth list**
- Output must be set to Bluetooth or USB + Bluetooth (web page, Output card). The OLED header should say `BLE ..`.
- Make sure the firmware was built with `ENABLE_BLE 1` and the NimBLE-Arduino library is installed.
- Only one host can be connected at a time. Disconnect other devices that already paired with it.

**Bluetooth: paired but keys do nothing / host keeps reconnecting**
Press **Forget pairings** on the web page, remove "Macropad" from the host's Bluetooth list, and pair again.

**Build error "Sketch too big" / text section exceeds available space**
Select Partition Scheme `Minimal SPIFFS (1.9MB APP with OTA/190KB SPIFFS)`, or set `ENABLE_BLE` to 0.

**Compile errors mentioning `NimBLE...`**
Install NimBLE-Arduino 2.x (h2zero) from the Library Manager, and use a recent ESP32 core (3.x recommended).

**Update from link fails with "HTTP 404"**
The release does not exist yet or the repository is private. Check that the Actions run is green and that the link uses your real user and repository names.

**Update from link fails with "Rejected" or "File too big"**
The file is not a firmware image for this pad (use `macropad-firmware.bin`, not `macropad-full.bin`), or the MD5 you entered is wrong. Partition Scheme must have two app slots (Minimal SPIFFS).

**GitHub Action shows a red cross**
Open the failed run and read the log. Send me the first red error line.

**"Restart in USB flashing mode" does nothing useful**
Look for a new COM port in Windows Device Manager (it appears as USB JTAG/serial). If none appears, use the manual method: hold BOOT, tap RESET, release BOOT.

**Want a serial debug console**
Set USB CDC On Boot to `Enabled` and add `Serial.begin(115200)` yourself. Note that it makes the device a composite CDC + HID device.

---

## 11. Quick reference

| What | Value |
|---|---|
| Setup AP name / password | `macropad` / `macropad123` |
| Setup page | `http://192.168.4.1` |
| Normal web page | IP on the OLED, or `http://macropad.local` |
| Reset Wi-Fi at boot | hold Key 1 + Key 9 (bottom-left + top-right) |
| Default key bindings | F13 to F21 |
| Text macro limit | 40 characters |
| Output modes | USB / Bluetooth LE / both (web page, Output card) |
| Update link | `https://github.com/USER/REPO/releases/download/latest/macropad-firmware.bin` |
| Bluetooth device name | `Macropad` |
| OLED address | `0x3C` |
