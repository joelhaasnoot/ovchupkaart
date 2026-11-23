# OVchupkaart

A novelty OV validator for the ESP32 "Cheap Yellow Display" (ESP32-2432S028R).
Each tap on the screen shows a random check-in response, copied from the
Thales validator screens in the driver leaflet in this folder
(`ARRIVA-3xFOLDER-OV-PAY-A4-THALES-B-JAN-2025-DIG.pdf`). The beep and LED
match each response.

## Behaviour

| Event | What happens |
|---|---|
| Boot | Blue idle screen: **In-/uitchecken** + stop name, clock top-right |
| Tap | Random response screen (never the same one twice in a row) + beeps + LED |
| Tap during a response | Immediately another random response |
| 4 s without touch | Back to idle, and the "bus" moves on to the next stop |
| Hold 2.5 s | Toggle idle style: blue ↔ black with ✓ OV-chipkaart, Barcode / ✗ Betaalpas bar |

Beeps follow the leaflet: **1×** check-in / OK, **2×** check-uit, **3×** fout.
The RGB LED stands in for the scanner ring: green on success, red otherwise.

## Screens

| Tone | Title | Subtitle / lines | Beeps |
|---|---|---|---|
| White ✓ | IN | Betaalpas | 1 |
| White ✓ | UIT | Betaalpas | 2 |
| White ✓ | OK | Creditcard | 1 |
| Yellow ⚠ | Probeer opnieuw | Try again | 3 |
| Red ✗ | Betaal anders | Kaart niet geschikt | 3 |
| White ✓ | OK | Ticket · Toegang OK | 1 |
| Red ✗ | Betaal anders | Barcode niet geldig · Access denied · Barcode not valid | 3 |
| White ✓ | IN | OV-chipkaart · Reizen op saldo | 1 |
| White ✓ | UIT | OV-chipkaart · Rit € x,xx · Saldo € y,yy (random) | 2 |
| Yellow ⚠ | U bent al ingecheckt | You have already checked in | 3 |
| Yellow ⚠ | U bent al uitgecheckt | You have already checked out | 3 |
| Red ✗ | Saldo te laag | Insufficient balance | 3 |
| Red ✗ | Kaart geblokkeerd | Card blocked | 3 |
| Red ✗ | Kaart verlopen | Card expired | 3 |
| White ✓ | Welkom bij NS | (NS single-use chip ticket; not from the leaflet) | 1 |

Add or change screens in the `RESPONSES` table in `src/screens.cpp`, and
stops in `STOPS` in `src/main.cpp`.

## Layout (landscape 320×240)

```
┌──────────────────────────────────── 13:39 ┐
├───────────────────────────────────────────┤  rule at y=22
│  (icon)  TITLE              (FreeSansBold 18pt, or 12pt wrapped)
│          Subtitle           (FreeSansBold 9pt)
│
│  Extra line 1               (FreeSansBold 9pt, from y≈132)
│  Extra line 2
└───────────────────────────────────────────┘
```

## Hardware

| Function | GPIO |
|---|---|
| TFT ILI9341 (HSPI) | SCLK 14, MOSI 13, MISO 12, CS 15, DC 2, BL 21 |
| Touch XPT2046 (VSPI) | CLK 25, MOSI 32, MISO 39, CS 33, IRQ 36 |
| RGB LED (active low) | R 4, G 16, B 17 |
| Speaker connector | 26 (needs a small 8 Ω speaker on the 2-pin JST) |

There is no RTC, so the clock starts at the firmware's build time.

### NFC reader (optional): PN532

Set the PN532 module to **I2C mode** (on the common red V3 board: switch 1 **ON**,
switch 2 **OFF**) and wire it to the CYD's 4-pin **CN1** connector:

| PN532 | CYD CN1 |
|---|---|
| VCC | 3.3V |
| GND | GND |
| SDA | IO27 |
| SCL | IO22 |

The pins may be labelled TX/RX as well as SDA/SCL: TX is SDA and RX is SCL.
IRQ and RSTO stay unconnected. The switches are only read at power-up, so
unplug the USB after changing them.

At boot the serial log shows either `PN532 found, firmware …` or
`No PN532 found … retrying`. While no reader is found, the board looks again
every 5 s, so a reader can be connected while it's running.

The reader is driven with bit-banged I2C, not the ESP32's I2C peripheral.
While the PN532 is busy it holds the clock line low (clock stretching). The
ESP32's hardware gives up partway through a byte, and the PN532 then refuses
every command until it's power-cycled.

With a reader attached, tapping a card behaves like a validator. Touching the
screen still shows a random screen.

| Card | Result |
|---|---|
| OV-chipkaart (MIFARE Classic) | IN OV-chipkaart, then UIT OV-chipkaart with a pretend ride price and saldo |
| Expired OV-chipkaart | Kaart verlopen, with the real "Geldig tot" date read from the card |
| OV-chipkaart with less than € 4,00 saldo | Saldo te laag (each card starts with a random pretend saldo) |
| Bank card with a fixed UID | IN Betaalpas / UIT Betaalpas |
| Phone, or bank card with a random UID | OK Creditcard (it can't tell check-in from check-out) |
| Same card again within 4 s | U bent al ingecheckt / uitgecheckt |
| MIFARE Ultralight / NTAG (NS single-use ticket) | Welkom bij NS |
| Other cards (ID cards, DESFire, …) | Betaal anders: Kaart niet geschikt |
| Card pulled away mid-read | Probeer opnieuw |

A card resting on the reader counts as one tap. If a card drops out and
comes back within 2 s of last being seen (lifted slowly through the edge of
the field), that's still the same tap and nothing new is shown.

The OV-chipkaart's validity date is real, not simulated. Sector 0 of the
MIFARE Classic is readable with the all-zero key (public card metadata only —
the travel history stays locked), and block 1 holds a fixed header and a
14-bit expiry counted in days from 1997-01-01, the same fields NXP TagInfo
reads. An expired card shows **Kaart verlopen** with its "Geldig tot" date; a
card that can't be read shows **Probeer opnieuw**. No travel data, card
number, or balance is read. This is the method NXP TagInfo uses.

Payment cards are recognised by selecting the EMV payment directory
(`2PAY.SYS.DDF01`). To read the expiry date, the app then selects the first
payment application and starts a €0 transaction (Get Processing Options), the
same opening steps any contactless terminal or card-reader app uses — no money
moves and no cryptogram is requested. The record that holds the expiry date
also holds the card number: only the expiry date (tag `5F24`, or the date in
the track 2 data) is kept, the response buffers are wiped straight after, and
the card number is never logged or stored. An expired card shows **Kaart
verlopen**; other payment cards show the expiry as an `Expires MM/YYYY` line.
There is no clock, so "expired" is judged against the firmware's build date.

The last 16 cards (UID, checked in or not, pretend saldo) are saved to flash
(NVS) after every tap, so a card checked in before a reboot can check out
after it. Only the UID is stored; phones and random-UID bank cards aren't
stored at all.

### Serial commands

At 115200 baud, for testing without a reader:

| Command | Effect |
|---|---|
| `ov 04A1B2C3` | Fake an OV-chipkaart tap with that UID |
| `pay 04A1B2C3D4E5F6` | Fake a bank card tap (fixed UID) |
| `cards` | List the saved cards |
| `clear` | Forget all cards |

## Build & flash

There are two build targets, one per board variant. The pins are the same on
both.

| Board | Target |
|---|---|
| One USB port (micro-USB) | `cyd` |
| Two USB ports (USB-C + micro-USB) | `cyd2usb`: same as `cyd` with colour inversion on, otherwise every colour shows as its opposite (red as light blue, blue as yellow) |

```bash
pio run -e cyd -t upload
```

```bash
pio run -e cyd2usb -t upload
```

```bash
pio device monitor
```
