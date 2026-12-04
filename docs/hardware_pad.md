---
title: Controller board
parent: Hardware and setup
nav_order: 5
---

# Controller board

The controller board is an ESP32-S3 that a Switch takes as a wired controller on its USB-C port,
or a classic ESP32 that pairs with it as a Pro Controller over Bluetooth Classic. The host presses
the console's buttons and loads macros the board plays on its own clock. Firmware `firmware/pad`, host side `pokeldn.pad`, app page [The controller](gui.md#the-controller),
command line `tools/switch/pad.py`.

## Which boards

| chip | controller | why |
|---|---|---|
| ESP32-S3 | wired, over USB | its USB-OTG block can be any USB device |
| classic ESP32 | wireless Pro Controller, Bluetooth Classic; the host on its USB-to-serial port | no USB device of its own; it has Bluetooth Classic, the Pro Controller's transport |
| ESP32-C3, ESP32-C6 | none | USB Serial/JTAG is fixed-function, and their Bluetooth is LE only |

## The USB side

The board enumerates as a HORI Pokken controller, `0f0d:0092`, one HID interface with an
interrupt IN and an interrupt OUT endpoint. A Switch accepts this ID as a plain HID gamepad with
no Pro Controller handshake; a retail Switch Lite on firmware 23.0.1 takes it from the HOME menu with
no setting changed.

The input report is 8 bytes, sent every millisecond the host is ready for one:

| offset | size | field |
|---|---|---|
| 0 | 2 | buttons, little-endian |
| 2 | 1 | hat: 0 up, then clockwise to 7 up-left; 8 centre |
| 3 | 4 | LX, LY, RX, RY; 128 centre, 0 left or up |
| 7 | 1 | vendor byte; the firmware puts its Bluetooth state there |

| bit | button | bit | button |
|---|---|---|---|
| 0x0001 | Y | 0x0100 | Minus |
| 0x0002 | B | 0x0200 | Plus |
| 0x0004 | A | 0x0400 | left stick click |
| 0x0008 | X | 0x0800 | right stick click |
| 0x0010 | L | 0x1000 | HOME |
| 0x0020 | R | 0x2000 | Capture |
| 0x0040 | ZL | | |
| 0x0080 | ZR | | |

Vendor byte: 1 synced, 2 advertising, 3 connected; `0x80 | step` when that step failed.

## Cabling

A USB-C to USB-C cable from the board to the console. The console is the power source and the USB
host; the board draws its power from it. The XIAO ESP32S3's LED (GPIO21) lights while the host has
configured the device.

A Switch Lite on a Mac's USB-A port, with "Copy to a Computer via USB Connection" open, enumerates as
`057e:201d`: one MTP interface, a read-only "Album" storage, ten read-only operations
(`0x1001`-`0x100a`).

## The Bluetooth side

The board advertises as `POKELDN-PAD` with one service, `7a1e0001-5d2c-4c3e-9f4b-504f4b454c44`:

| characteristic | access | content |
|---|---|---|
| `...0002` | write, write without response | the 8-byte input report, sent as is; ignored while a macro plays |
| `...0003` | read | status, below |
| `...0004` | write | a command, below |

Status, little-endian: mounted u8, report writes u32, playing u8, loops done u32, entry index u16,
entry count u16, the firmware version as text, then NUL, the reset reason u8 (`esp_reset_reason`),
the stage the previous boot reached u8 and boots since power-on u16. Firmware before 1.0.0 sends the
first five bytes only.

| command | body | effect |
|---|---|---|
| `0x10` load | count u16, loop start u16, loops u32 | stops a macro and sizes the program; loops 0 plays until stopped |
| `0x11` data | first entry u16, then entries | each entry is a report and a hold u16 in ms, 10 bytes |
| `0x12` play | | starts the program |
| `0x13` stop | | stops it and releases every button |
| `0xB0` download | | restarts the chip into the ROM loader |

The program holds 8192 entries. Entries before the loop start play once and the rest repeat.
The player uses absolute deadlines on the 1 kHz tick. STOP interrupts the current hold,
discards pending classic radio reports and requests a neutral report before acknowledging the
command. A classic radio queue failure or disconnect stops the macro.

Trap: through bleak on macOS a write without response is lost when CoreBluetooth's queue is full, and
bleak never reads `canSendWriteWithoutResponse` (67 of 300 back-to-back reports arrive).
`pokeldn.pad.link` waits for that flag before each report write (2.4 ms a report, none lost) and
writes with a response, 60 ms each, where the flag does not exist or stays false for a second.

On the S3, a disconnect returns the report to neutral while an onboard macro can keep running.

## The serial side

The classic ESP32 stays on the computer's USB: UART0 at 921600 baud carries frames both ways
(`firmware/pad/main/uart_link.c`, `pokeldn/pad/serial_link.py`), and console output is off. With the
console off nothing routes UART0 to GPIO1 and GPIO3, so the firmware sets the pins itself; without it
the board answers nothing.

    A5 5A | length u16 (type and payload) | type u8 | payload | sum of type and payload mod 256

| type | direction | payload |
|---|---|---|
| `0x01` | to the board | the 8-byte report with optional session guard; answered by `0x81` |
| `0x02` | to the board | none; answered by `0x82` with the status record |
| `0x03` | to the board | a command, as on the control characteristic; answered by `0x81` |
| `0x81` | to the host | result i8: 0, -1 bad length, -2 refused |
| `0x82` | to the host | the status record; mounted means the Switch set the player lights |

The classic board appends the following 12 bytes after the four boot diagnostics that follow
the version's NUL. Multi-byte integers are little-endian.

| Offset | Field |
|---|---|
| 0–2 | `42 52 01`, signature and layout version |
| 3 | Phase 0 starting, 1 discoverable or backing off, 2 paging, 3 HID handshake, 4 neutral pending, 5 ready, 6 recovering |
| 4 | Last fault 0 none, 1 connect failed, 2 handshake deadline, 3 queue full, 4 queue age exceeded, 5 HID send failed or timed out, 6 link lost |
| 5 | Flags with bit 0 ready and bit 1 indicating the input queue and safety release have drained |
| 6–7 | HID session, increments on open and loss |
| 8–11 | Fault generation, increments with each fault |

Firmware 1.3.0-br4 adds `48 44 01 00` after the BR prefix, followed by five u32 counters:
Right presses, Right releases, Left presses, Left releases and HID submission failures.
The first four count transitions in successful HID 0x30 completions since boot. A lost link
does not count as a release. These counters measure the board's Bluetooth stack, before the
receiver or game processes the report.

The guarded REPORT adds the session u16 and fault generation u32 to the existing eight-byte
payload. The board accepts it only for a ready session with matching values. An eight-byte
neutral can be used for legacy probing or release. A successful REPORT acknowledges input
admission. At script completion, wait for the drained flag. During playback, compare the boot
counter, session and fault generation.

The host opens the port with DTR and RTS low. A DevKit's CP2102 still restarts the board when the
port opens on macOS, and a request sent during the boot is lost; the host repeats the status request
for up to 3 s. The service tries each USB serial port that is not an S3's native USB before it scans
for Bluetooth LE. Hold the port with one process: every new open restarts the board and drops its
Bluetooth link.

## The Bluetooth Classic side

`firmware/pad/main/bt_esp32.c` registers a Bluedroid HID device: the 170-byte Pro Controller report
descriptor, service "Wireless Gamepad", provider "Nintendo", subclass 0x08, class of device
0x002508, name "Pro Controller", SSP with no input and no output, modem sleep off. It answers the
0x01 subcommands by ID: 0x02 device info (firmware 4.00, type 0x03, its Bluetooth address), 0x10 SPI
reads, 0x03 report mode, 0x04 trigger times, 0x21 MCU configuration, a plain ACK for the rest; 0x30
(player lights) marks the controller as taken. A reply goes out ahead of any 0x30.

The classic pad retains up to 32 distinct input states in arrival order from the serial link and
macro player. Distinct reports keep their arrival spacing after delivery, up to the 500 ms
queue age limit. Holds of 50 ms or less allow 5 ms of scheduling slack and use a 15 ms
minimum dwell. Bluedroid completion advances the queue. The receiver and game have
their own sampling clocks. A full queue, a report past its 500 ms delivery budget, or prolonged
radio failure invalidates queued input and requests a neutral release. STOP acknowledges
once the priority release has been queued. An unchanged controller sends a heartbeat every
100 ms. Subcommand replies carry the last completed state. After opening HID, the board waits
1 s before sending neutral heartbeats and becomes ready only after a neutral report completes
following the player-light reply. A GAP low-power event suppresses idle heartbeats for
250 ms. New input states can still be submitted immediately, with a 45 ms backoff on refusal.

The Switch's handshake, in order: 0x02, 0x08, 0x10 at 0x6000 and 0x6050, 0x03 (0x30), 0x04, 0x10 at
0x6080, 0x6098, 0x8010, 0x603D, 0x6020, 0x40, 0x30 (0), 0x48, 0x21, 0x30 (player 1).

GPIO2 on the external classic ESP32 blinks slowly while waiting for a receiver, quickly during
the HID handshake, and stays lit after receiving the player-light command, as in 1.3.0. A previously paired
pad retries one page at a time with discovery windows of 450 ms to 3 s between attempts. Press
BOOT briefly to advance the next retry while discoverable. A single existing Classic bond can
be restored on upgrade. The pad remembers the last receiver to complete the handshake and
neutral report, and keeps pairing across normal disconnects. The HID virtual-cable host is
paged at boot. A host restored from a GAP bond gets an initial 450 ms discovery window. If an
open HID link stalls in the handshake, the board disconnects and resumes discovery.
An offline peer or an ACL still awaiting HID leaves the serial link available while paging
backs off. If an established HID link cannot close or a previous report is still awaiting a
callback, the board recycles the HID service and keeps both the serial port and its bond.

`pro_report.c` maps the shared report onto the Pro Controller's bytes (dekuNukem
`bluetooth_hid_notes.md`): sticks 0x800 at rest, 0x700 either way, matching the factory calibration
it returns at 0x603D; blank flash (0xFF) for the serial number and user calibration.
`tests/test_pad_pro.py` compiles it on the host and checks every button bit and the calibration.

## Macros

A macro is a JSON file with the extension `.pokemacro` (`pokeldn.pad.macro`):

```json
{
  "format": "pokeldn-macro", "version": 1,
  "name": "Soft reset", "description": "", "author": "", "game": "",
  "press_ms": 100, "gap_ms": 150,
  "setup": [{"press": "HOME"}, {"wait": 1000}],
  "loop": [
    {"press": ["A", "B"], "ms": 500, "after": 2000, "note": "skip the intro"},
    {"repeat": 3, "steps": [{"press": "A"}]},
    {"press": [], "left": [0, 1], "ms": 300},
    {"wait": 5000}
  ],
  "loops": 0
}
```

| field | meaning |
|---|---|
| `press_ms`, `gap_ms` | how long a step holds its input, and the pause after it, when the step does not say |
| `setup` | steps run once |
| `loop` | steps repeated `loops` times; 0 repeats until stopped |
| a press step | `press`: a button name or a list held together (`A B X Y L R ZL ZR PLUS MINUS LSTICK RSTICK HOME CAPTURE UP DOWN LEFT RIGHT UPLEFT UPRIGHT DOWNLEFT DOWNRIGHT`); `left` and `right`: stick `[x, y]` from -1 to 1, up positive; `ms` hold; `after` pause; `note` |
| a wait step | `wait`: ms with every button released |
| a repeat step | `repeat`: 1 to 10000 times over `steps`, nested up to 8 deep |

The compiler expands repeats, joins neighbouring entries that hold the same report and splits holds
over 65535 ms. A macro that expands past 8192 entries is refused. `after: 0` between two equal presses
holds them as one. A file whose `version` is newer than the reader's is refused.

## The host side

`pokeldn.pad.service` holds the Bluetooth link and takes one JSON request per line on
`127.0.0.1:47800`: `status`, `connect`, `send`, `tap`, `play`, `stop`, `download`, `scan`,
`disconnect`. The app starts it as its own child; `tools/switch/pad.py` starts it in its own process
when none is running.

On macOS, when the board loses power with a link open (unplugged from the Switch), CoreBluetooth
can leave a read or a write pending with no error. The service answers every request within a limit
(`status` 5 s, `play` 120 s, `scan` 20 s, the rest 40 s, a connect included). Past it, the service
closes the link so the board advertises again, and replies with an error. The app's client stops
waiting after 150 s.

    ./.venv/bin/python tools/switch/pad.py A
    ./.venv/bin/python tools/switch/pad.py HOME wait:1 'RIGHT*3' A
    ./.venv/bin/python tools/switch/pad.py hold:B:2 stick:L:-1:0:0.5
    ./.venv/bin/python tools/switch/pad.py --play soft_reset.pokemacro
    ./.venv/bin/python tools/switch/pad.py --stop --status

macOS aborts a process that opens Bluetooth when its responsible app declares no
`NSBluetoothAlwaysUsageDescription`, which happens under a terminal embedded in another app.
`pad.py --make-app PATH` writes a small app that runs the service; `open` it once and allow
Bluetooth, and later `pad.py` calls and a source checkout's app use it.

## Flashing again

The pad owns the USB port, so esptool cannot reset it into the loader. The download command, the
Board page's installs and `pad.py --download` do it over Bluetooth; holding BOOT while
plugging the board in does it without firmware.

| trap | the firmware or host |
|---|---|
| `RTC_CNTL_USB_CONF` survives a reset; left on USB-OTG the loader is `303a:0009`, which esptool reaches half the time | stops NimBLE and TinyUSB, gives the PHY back to USB Serial/JTAG and sets `RTC_CNTL_FORCE_DOWNLOAD_BOOT`; the loader is then `303a:1001` |
| `esp_restart()` with Bluetooth and USB up can hang | not called that way |
| on macOS the first open of a fresh loader port reads nothing, and esptool keeps the port locked | `gui/board.py` waits 8 s, then connects without a reset |
| after a flash from a forced loader, a USB reset stays in the loader | `--after watchdog-reset` |

`python -m gui.board --kind pad|radio` flashes either firmware over the other; `--from-loader` flashes
a board the download command already put in the loader.

Trap: the USB loop's delay is zero ticks at FreeRTOS's default 100 Hz and starves NimBLE; the
firmware builds at 1000 Hz.

## Build

    . scripts/esp_env.sh
    cd firmware/pad && idf.py -B BUILD_DIR -D SDKCONFIG=SDKCONFIG_PATH build

TinyUSB comes from the component manager (`espressif/esp_tinyusb` 2.4.0). The release builds
`pokeldn-pad-s3.bin` beside the radio images.

## Unresolved

- Whether a Switch 2 pairs with the classic ESP32 firmware or takes the HORI ID is unmeasured; only a
  Switch Lite was measured.
