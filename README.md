# BRAVA HiFi — ESP32-S31 port

A Bluetooth / AirPlay / internet-radio receiver that feeds an **ADAU1401 SigmaDSP**
and a 5-channel power amplifier, driven from an **NEC infrared remote**, with a
4-digit 14-segment status panel and on-demand over-the-air firmware updates.

The unit advertises as **`BRAVA-Audio`** over Bluetooth and over AirPlay.

This branch (`s31`) is the **ESP-IDF rewrite** of the original Arduino sketch. The
sketch lives on `main`; this port keeps the product behaviour and replaces every
Arduino library with a native ESP-IDF module — same panel, same remote, same DSP
addresses, same stored settings layout.

## At a glance

| | |
|---|---|
| MCU | ESP32-S31-Function-CoreBoard-1 — ESP-IDF **v6.1**, target `esp32s31` |
| Memory | 16 MB flash, 16 MB octal PSRAM @ 250 MHz, 320 MHz CPU |
| Audio DSP | Analog Devices **ADAU1401** SigmaDSP, I2C `0x34` |
| Panel | **HT16K33** 4-digit 14-segment backpack, I2C `0x70`, own bus |
| Input | **NEC** IR receiver on RMT |
| Bluetooth | Bluedroid A2DP sink (SBC) + AVRCP metadata and transport |
| Network | Wi-Fi, AirPlay 1 (RAOP), ICY/HTTP radio, HTTP OTA + status API |
| Storage | NVS — settings, pairing, station (24 KB partition) |

## What this port changes

* **21 modules** in `main/`, one per subsystem, instead of a single `.ino` file.
  The sketch's `loop()` becomes a main loop plus one task per blocking source
  (Bluetooth, radio, AirPlay, HTTP).
* **No Arduino core.** I2C, I2S, RMT, NVS, Wi-Fi, mDNS, HTTP, OTA and the console
  are ESP-IDF drivers; `Preferences` becomes NVS with the same key names,
  defaults and ranges.
* **AirPlay 1 is new** (there was no network audio besides the radio). See
  [NETWORK-AUDIO.md](NETWORK-AUDIO.md).
* **MP3 is back.** The 16 MB module gives two 3 MB OTA slots, so the Helix AAC
  decoder (with SBR) and the Helix MP3 decoder are linked together — the Arduino
  build could only afford one at a time.
* **The web API is new**: `/status`, `/stations`, `/volume`, `/source`,
  `/station` on the same `esp_http_server` that serves OTA.

## Signal path

```
phone / tablet ----A2DP-----+
iPhone / Mac ------AirPlay--+--> ESP32-S31 --I2S--> ADAU1401 --> 5-ch amplifier
internet radio ----HTTP-----+
```

The IR remote drives the whole chain: source, volume, mute, sound mode, channel
trims and brightness.

I2S is STD mode, 16-bit stereo, ESP32 as master, reclocked between 44.1 kHz and
48 kHz when the source changes rate. The DSP masters volume, mute, sound modes and
the four channel trims; the panel and the remote are the only UI.

### Pin map

The S31 board breaks out only GPIO 0–4, 20–25, 35–49 and 58–61; 20–25 are the SDIO
bus of the flash/PSRAM. The whole map therefore lives in 0–4 and 35–49
(`main/brava_pins.h`):

| Function | Arduino ESP32 | ESP32-S31 |
|---|---|---|
| DSP I2C SDA / SCL | 21 / 22 | **2 / 3** |
| Display I2C SDA / SCL | 4 / 16 | **35 / 36** |
| I2S BCLK / WS / DOUT | 27 / 25 / 26 | **37 / 38 / 39** |
| IR receiver | 17 | **42** |
| Amplifier standby | 13 | **43** |
| DSP write-protect | 14 | **44** |

Two I2C controllers are kept on purpose: the display bus must keep working while
the DSP bus is being recovered.

## Operating modes

| Mode | Panel | Behaviour |
|---|---|---|
| `BLUETOOTH` | `BLUE` | A2DP sink → I2S → DSP; AVRCP transport and track titles |
| `RADIO` | `RADIO` | internet radio (AAC-LC / AAC+ / MP3) → I2S → DSP |
| `AIRPLAY` | `ARPL` | AirPlay 1 receiver → I2S → DSP |
| `AUX` | `AUX` | analogue input, own master volume |
| `UPDATE` | `UPDT` | Wi-Fi + HTTP server for OTA and the web API |

The INPUT key cycles **BT → RADIO → AIRPLAY → AUX → BT**. Each source has its own
persisted master volume, so switching back restores the level it had.

There is a single 2.4 GHz radio: Wi-Fi is brought up only for `RADIO`, `AIRPLAY`
and `UPDATE`, and the Bluetooth stack is torn down while those modes own the radio
(and rebuilt on return to `BLUETOOTH`).

## Sources

### Bluetooth (A2DP sink)

`main/bt_audio.c`. Bluedroid Classic only (BR/EDR), SBC decoded by the stack and
handed to the I2S transmitter. AVRCP supplies play/pause/next/prev and the track
title. The last peer is remembered in NVS and reconnected with a 3 s first delay
and 15 s retries (20 attempts); a session that never connects or stays
disconnected is dropped after 5 minutes, a paused one after 15.

### Internet radio

`main/radio.c` + `main/radio_stations.c`. The stream is fetched over a plain TCP
socket — several stations answer `ICY 200 OK`, which a strict HTTP parser would
reject — and decoded by the vendored Helix decoders:

| Codec | Decoder | Notes |
|---|---|---|
| AAC-LC, AAC+ (SBR) | `components/helix_aac` | MPEG-2/4 LC, intensity stereo, M-S, TNS, PNS, SBR |
| MP3 (MPEG Layer III) | `components/helix_mp3` | fixed point |
| ALAC | `main/alac_dec.c` | AirPlay only |

**41 stations** are compiled in — Kenya (Radio Africa / Royal Media / Mediamax),
the UK (Global, BBC) and the US (iHeart, NPR, SomaFM) — each with a 4-character
panel code and a codec/bitrate string. The index is stored, so the unit returns to
the station it was left on.

Holding NEXT or PREV browses: each step previews the station code on the panel, and
the stream opens only once the key has been quiet for 700 ms, so spinning through
the list does not open a socket per step. The ICY `StreamTitle` scrolls across the
panel; a station that sends none shows nothing. `noFi` means Wi-Fi is down, `noSt`
means the stream did not open.

The TCP window is enlarged to 32 KB in `sdkconfig.defaults`: with the 4×MSS
default, a 192 kbps MP3 mount delivered only ~85 % of real time over this link and
starved the I2S.

### AirPlay 1 (RAOP)

`main/airplay.c` is a complete AirPlay 1 receiver: mDNS `_raop._tcp` advertisement,
RTSP on port 5000, RSA-OAEP key exchange and `Apple-Challenge` signing, AES-128-CBC
per RTP packet, UDP with a resend-request path (or interleaved TCP), and ALAC
44.1 kHz/16-bit stereo into a PSRAM ring drained by the playback task.

The full protocol notes, the parts that are deliberately not implemented, and the
verification status are in **[NETWORK-AUDIO.md](NETWORK-AUDIO.md)**.

### AUX

The analogue input on the amplifier; the DSP path is identical, only the master
volume is separate.

## Remote

The remote address is `0x40`; codes are unchanged from the Arduino build.

| Key | Code | Action |
|---|---|---|
| POWER | `0x12` | tap: standby on/off — hold > 2 s: sleep timer `SLno` / `SL30` / `SL60` / `SL90` |
| MUTE | `0x10` | toggle mute (`MUTE` on the panel) |
| VOL + | `0x1A` / `0x19` | master volume up, or the selected channel's trim |
| VOL − | `0x1E` / `0x1D` | master volume down, or the selected channel's trim |
| PLAY/PAUSE | `0x0A` | BT: AVRCP toggle — RADIO: station info banner — AIRPLAY: title |
| NEXT / PREV | `0x47` / `0x46` | BT: AVRCP skip — RADIO: hold-to-browse stations |
| INPUT | `0x14` | cycle the source |
| SOUND | `0x52` | cycle the 7 sound modes |
| CHANNEL | `0x5E` | cycle LR → SR → CE → SB, then exit after 5 s idle |
| BRIGHTNESS | `0x5B` | 0–7, persisted |
| UPDATE | `0x40` | press twice within 2.5 s (`CONF`) to enter UPDATE mode |

Volume is 0–60 steps, 1 dB per step, unity at 60. The dB value appears as soon as
the key moves; once the key has been quiet for a moment the unit plays the sketch's
slide-in (`-20d` then `20dB`). Holding the key keeps the number up without
re-running the animation.

## Panel

Four 14-segment digits. One module (`main/ui.c`) owns the display: callers set a
base string (normally the volume) and then request exactly one effect — transient,
scroll, blink, the channel intro or the volume slide-in — so a station code cannot
overwrite a boot scroll.

Codes in use: `BLUE` / `RADIO` / `ARPL` / `AUX` / `UPDT`, `noFi`, `noSt`, `buff`
(I2S underrun), `MUTE`, `CONF`, `SL30`, the station codes and the volume dB.

The panel blanks after 5 s without activity, but never while a banner owns it,
never while nothing is playing and never in UPDATE mode. Any key, a connection, a
station change or a new title wakes it; radio titles are rate-limited to one wake
per 20 s so a station cycling ad strings cannot keep it lit.

## Sound modes

`main/dsp.c`. Seven presets, applied as four channel trims followed by the routing
mux (never the reverse). `0xFF` means "use the user's trim for that channel".

| # | Panel | Name | Mux | Front | Surround | Center | Sub |
|---|---|---|---|---|---|---|---|
| 0 | `HIFI` | HIFI | 0 | user | user | user | user |
| 1 | `dTS` | DTS | 1 | user | user | user | user |
| 2 | `MUS` | MUSIC | 1 | user | user | 50 | user |
| 3 | `PRTY` | PARTY | 1 | user | 50 | user | 60 |
| 4 | `SURR` | SURROUND | 1 | 50 | 60 | 50 | 50 |
| 5 | `MOVI` | MOVIE | 1 | 60 | 60 | 60 | 50 |
| 6 | `VOCL` | VOCAL | 0 | user | 50 | 60 | 50 |

The shipped sketch writes parameter RAM directly (16-bit address + 32-bit
big-endian value); this port reproduces that known-good path rather than the
safeload sequence some documentation describes.

## Settings

`main/settings.c`. NVS keys, defaults and ranges are carried over from the sketch,
including the `cfgVer` migration, so a unit that was on the Arduino firmware keeps
its behaviour.

| Stored | Range / default |
|---|---|
| Master volume per source (BT, AUX, RADIO, AIRPLAY) | 0–60, unity at 60 |
| Channel trims (front, surround, center, sub) | 0–60 |
| Brightness | 0–7, default 4 |
| Source, sound mode, station, power state | persisted, restored at boot |
| Bluetooth name | ≤ 24 printable ASCII, default `BRAVA-Audio` |
| Remembered peer | 6-byte BDA in settings; the link key stays in Bluedroid's NVS |

Writes are debounced 2 s and only changed keys are rewritten — NVS wear is why the
sketch debounced it too.

## Network services

All of these need Wi-Fi credentials, which are **compile-time**:
`idf.py menuconfig` → **BRAVA HiFi** → `BRAVA_WIFI_SSID` / `BRAVA_WIFI_PASSWORD`.
The reproducible defaults are in `sdkconfig.defaults`; `sdkconfig` itself is
git-ignored because it holds the credentials.

### OTA

UPDATE mode starts an `esp_http_server` and the image is a plain POST:

```sh
curl --data-binary @build/brava_s31.bin http://<unit-ip>/update
```

The device verifies the image, switches the boot partition and reboots. Two 3 MB
OTA slots (`partitions.csv`) leave the running image as the fallback. Normal
playback opens no listening socket — the standalone option below is the exception.

### Web status / control API

Served by the same server, compiled in by default (`CONFIG_BRAVA_WEB_API`):

| Method | Path | Body / reply |
|---|---|---|
| GET | `/` | small control page |
| GET | `/status` | `{"mode":"RADIO","station":"KISS","volume":42,...}` |
| GET | `/stations` | the station table as JSON |
| POST | `/volume` | `{"volume":45}` or `{"delta":-1}` |
| POST | `/source` | `{"mode":"RADIO"}` — `BT`, `AUX`, `RADIO`, `AIRPLAY` |
| POST | `/station` | `{"index":5}` |

Handlers never touch the DSP, the panel or the settings: they enqueue a command
that `webapi_poll()` applies on the main task, so every mutation still happens in
the one context that owns that state.

The API is only reachable while UPDATE mode runs the server. Setting
`CONFIG_BRAVA_WEB_API_STANDALONE` keeps it up during playback too — off by default,
because it is a listening socket that was not there before, and `/update` is never
registered in that mode.

### mDNS

`main/mdns.c` is a small DNS-SD responder (ESP-IDF v6.1 moved mDNS out of the core
into the component registry). It advertises `_raop._tcp` with the AirPlay TXT
record, and the AirPlay instance is named `<MAC>@BRAVA-Audio`.

## Serial console

On UART0, alongside the normal `esp_log` output (values below are illustrative):

```
brava> help
commands: name | name <text> | forget | info

brava> info
name: BRAVA-Audio
uptime: 4312 s  heap: 148120 internal, 15921152 psram
bt: conn=1 stream=1 codec=SBC 48K rate=48000 peer=... retries=0
mode: 0 vol=42/40/48/45 muted=0 snd=SURROUND powered=1
radio: state=2 stn=KISS AAC-LC 64K rate=44100 title="..." wifi=up ip=192.168.1.42
airplay: state=off client=0 frames=0 errors=0 rate=0 title=""
dsp: ok  update: off (idle)
```

`name <text>` renames the Bluetooth device (persisted), `forget` drops the
remembered peer so the phone has to pair again.

## Build and flash

Requires **ESP-IDF v6.1** (`IDF_PATH` set). ESP-IDF is not installed by this repo.

```sh
idf.py set-target esp32s31
idf.py menuconfig        # BRAVA HiFi -> Wi-Fi SSID / password
idf.py build
idf.py -p COMx flash monitor
```

The application is about **1.5 MB** and fits comfortably in a 3 MB OTA slot. The
build is `-Os` on purpose: compiling Bluedroid with `-O2` makes GCC 15.2 emit
`-Wstringop-truncation` inside IDF's own headers, and IDF builds with `-Werror`.

## Partition table

| Name | Type | Offset | Size |
|---|---|---|---|
| `nvs` | data / nvs | `0x9000` | 24 KB |
| `otadata` | data / ota | `0xF000` | 8 KB |
| `phy_init` | data / phy | `0x11000` | 4 KB |
| `ota_0` | app | `0x20000` | 3 MB |
| `ota_1` | app | `0x320000` | 3 MB |
| `storage` | data / spiffs | `0x620000` | 9.875 MB |

## Repository layout

```
main/
  main.c            application: modes, keys, panel policy, main loop
  ui.c              panel ownership and the scroll/blink engine
  display.c         HT16K33 driver
  text.c, font14.c  14-segment glyphs and UTF-8 -> panel ASCII
  ir_nec.c          NEC remote on RMT
  dsp.c             ADAU1401 parameter writes
  audio_i2s.c       I2S transmitter, reclocking, underrun alarm
  bt_audio.c        Bluedroid A2DP sink + AVRCP
  radio.c           ICY/HTTP stream, task, metadata
  radio_stations.c  the station table
  aac_dec.c, mp3_dec.c   Helix glue
  airplay.c         RTSP/RTP/AES receiver
  alac_dec.c        ALAC decoder
  mdns.c            DNS-SD responder
  wifi.c            station mode, reconnect backoff
  ota.c             HTTP update server
  webapi.c          status/control endpoints
  settings.c        NVS-backed settings
  cli.c             serial console
components/
  helix_aac/        RealNetworks HE-AAC decoder (RPSL 1.0)
  helix_mp3/        RealNetworks MP3 decoder (RPSL 1.0)
tools/              host-side stream probes (see below)
```

## Tools

Four Python 3 probes used while bringing the radio up; they run on the host and
need only the standard library:

| Script | Purpose |
|---|---|
| `icy_filter_test.py` | replays `feed_raw()` from `radio.c` against a synthetic stream and byte-compares the audio |
| `icy_stream_probe.py` | fetches a real ICY stream, strips metadata, checks the remaining bytes chain as ADTS |
| `mp3_stream_probe.py` | the same frame-chain check for MP3 mounts |
| `mp3_rate_probe.py` | measures how much audio a server actually delivers per wall second |

## Limitations

* **AirPlay 1 only.** AirPlay 2 needs Apple's MFi authentication chip — a
  hardware/licensing matter. The sender's volume slider is parsed but ignored, and
  DACP remote control is not implemented, so PLAY shows the current track instead
  of pausing it.
* **Wi-Fi credentials are compile-time.** A SoftAP / captive-portal provisioning
  flow is the obvious next step.
* **One source at a time**, and Bluetooth and Wi-Fi never run together.
* The web API listens only in UPDATE mode unless `BRAVA_WEB_API_STANDALONE` is
  turned on.
* No cover art: a metadata body up to 32 KB is kept so title/artist/album beside
  the artwork still display; larger bodies are drained.

## Verification status

* `idf.py build` and `idf.py flash` complete for `esp32s31`; the image verifies and
  boots on the board.
* The DSP gain taper and the preset order follow the sketch's `gainTable[]` and
  `applySoundModeToDspChecked()` exactly.
* The ALAC decoder is a line-by-line port of the reference implementation.
* The mDNS/RTSP/RTP paths are compiled but have not been observed on a live
  network yet — first bring-up should watch the `airplay` log for `ANNOUNCE`,
  `SETUP`, `RECORD` and a rising `frames` count.

## Branches

* `main` — the original Arduino sketch (`brava-hifi.ino`), unchanged.
* `s31` — this ESP-IDF port.

The two histories are unrelated; they share the hardware, the DSP design and the
stored settings layout, not source code.
