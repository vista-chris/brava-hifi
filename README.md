# BRAVA HiFi

An ESP32 Bluetooth A2DP receiver that feeds an **ADAU1401 SigmaDSP** and a 5-channel
power amplifier, driven from an **infrared remote**, with a 4-digit 14-segment
status panel and on-demand over-the-air firmware updates.

The Bluetooth device advertises as **`BRAVA-Audio`**.

## What it does

| Subsystem | Part | Notes |
|---|---|---|
| MCU | ESP32 | `esp32:esp32:esp32` |
| Audio DSP | Analog Devices **ADAU1401** SigmaDSP | I2C `0x34`, 28-bit core, 2 ADCs / 4 DACs |
| Display | **HT16K33** 4-digit 14-segment backpack | I2C `0x70`, own bus |
| Input | **NEC** IR receiver | debounced for reliable volume repeat |
| Storage | NVS via `Preferences` | volumes, mode, brightness, BT name, paired device |

### Operating modes

| Mode | Behaviour |
|---|---|
| `MODE_BLUETOOTH` | A2DP sink → I2S → DSP → amplifier |
| `MODE_AUX` | analogue input, separate master volume |
| `MODE_UPDATE` | WiFi is brought up **only here**, for OTA flashing |

WiFi and Bluetooth never share the radio in normal operation: WiFi is switched on
when UPDATE mode is entered and switched off again on exit.

### Signal path

```
phone / tablet ──A2DP──▶ ESP32 ──I2S──▶ ADAU1401 ──▶ 5-channel amplifier
                                          ▲
                        IR remote ────────┘  master · LR · surround · center · sub
```

## Sound modes

Seven presets are applied to the DSP by writing a multiplexer index and per-channel
trims into parameter RAM. `User` means that channel keeps whatever volume the user
set; any other number is a fixed trim.

| # | Mode | Front | Surround | Center | Sub |
|---|---|---|---|---|---|
| 0 | `HIFI` | user | user | user | user |
| 1 | `DTS` | user | user | user | user |
| 2 | `MUSIC` | user | user | 50 | user |
| 3 | `SURROUND` | 50 | user | user | user |
| 4 | `PARTY` | user | 50 | user | user |
| 5 | `MOVIE` | 60 | 60 | 60 | 50 |
| 6 | `VOCAL` | user | 50 | user | user |

Master, per-channel volumes, brightness, sound mode and power state are persisted to
NVS and restored on boot.

## IR remote

The sketch uses the NEC protocol (remote address `0x40`) and accepts several
alternate codes for the volume keys so that more than one remote works.

| Function | Command |
|---|---|
| Power | `0x12` |
| Mute | `0x10` |
| Volume up | `0x1A`, `0x19` |
| Volume down | `0x1E`, `0x1D` |
| Play / pause | `0x0A` |
| Next | `0x47` |
| Previous | `0x46` |
| Input switch | `0x14` |
| Sound mode | `0x52` |
| Channel select | `0x5E` |
| Brightness | `0x5B` |
| Update (OTA) | `0x40` |

## Pin map

| Signal | GPIO |
|---|---|
| DSP / display I2C SDA (`Wire`) | 21 |
| DSP / display I2C SCL (`Wire`) | 22 |
| HT16K33 SDA (`Wire1`) | 4 |
| HT16K33 SCL (`Wire1`) | 16 |
| I2S SCK | 27 |
| I2S WS | 25 |
| I2S SDOUT | 26 |
| IR receiver | 17 |
| Amplifier standby | 13 |
| DSP write-protect | 14 |

Pin assignments and DSP parameter addresses live in the "Pin Definitions" and
"I2C & DSP Definitions" blocks at the top of `brava-hifi.ino`. The parameter-RAM
addresses (`0x0000` master, `0x0001` sub, `0x0002` center, `0x0003` surround,
`0x0004` front pair, `0x00C4` sound-mode mux) are **design-specific**: they must
match the SigmaStudio program exported to the DSP.

## Building

Requires the Arduino IDE 2.x (or `arduino-cli`) with the **ESP32 core 3.x**.

> **Partition scheme:** this firmware does **not** fit the default 1.2 MB app
> partition. Select **`min_spiffs`** (1.9 MB app with OTA), which leaves roughly
> 190 KB of headroom.

Libraries:

- [ESP32-A2DP](https://github.com/pschatzmann/ESP32-A2DP) (`BluetoothA2DPSink.h`)
- [IRremote](https://github.com/Arduino-IRremote/Arduino-IRremote)
- [Adafruit LED Backpack](https://github.com/adafruit/Adafruit_LED_Backpack_Library)
- [Adafruit GFX](https://github.com/adafruit/Adafruit-GFX-Library)

`ESP_I2S`, `ArduinoOTA`, `Preferences`, `WiFi` and `Wire` ship with the ESP32 core.

### OTA credentials

`ota_config.h` is **gitignored** and holds your WiFi credentials. Create it from the
committed template:

```powershell
copy ota_config.example.h ota_config.h
# then edit ota_config.h and fill in your SSID and password
```

Without it the sketch will not compile, because `brava-hifi.ino` includes it.

## Over-the-air updates

1. Press the UPDATE key on the remote and confirm the `CONF` prompt on the panel.
2. The panel shows `noFi` if the network does not answer within
   `OTA_WIFI_TIMEOUT_MS` (8 s), after which OTA stays unavailable until you press
   UPDATE again.
3. In the Arduino IDE the board appears as a network port under `brava-audio`.
4. On exit, WiFi is switched off and Bluetooth audio resumes.

## Repository layout

```
brava-hifi.ino          main sketch (single file)
ota_config.example.h    credentials template - copy to ota_config.h
ota_config.h            your credentials (gitignored, never committed)
CODE_REVIEW.md          engineering review: fixed bugs, known issues, backlog
tools/                  Python verification helper scripts
brava-hifi.code-workspace
```

## Known issues and roadmap

`CODE_REVIEW.md` tracks the outstanding work. The notable open item is **B1**: the
volume ramp still hard-jumps from silence to the target instead of ramping the DSP.
Longer-term improvements listed there include splitting the sketch into modules,
modelling the sound modes as data, and adding PlatformIO with native unit tests
and CI.

## License

No license file is committed yet. Add one before accepting outside contributions.
