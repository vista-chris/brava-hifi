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
| `MODE_RADIO` | internet radio (**AAC / AAC+** over HTTP) → I2S → DSP, its own master volume |
| `MODE_UPDATE` | WiFi is brought up **only here**, for OTA flashing |

The INPUT key cycles **Bluetooth → RADIO → AUX → Bluetooth**.

The classic ESP32 has a single radio, so WiFi and Bluetooth never share it: WiFi is
switched on when RADIO or UPDATE mode is entered and switched off again on exit.
Both use the credentials in `ota_config.h`.

### Signal path

```
phone / tablet ──A2DP────▶┐
                          ├─▶ ESP32 ──I2S──▶ ADAU1401 ──▶ 5-channel amplifier
internet radio ──HTTP/AAC▶┘                      ▲
                                                 │
                               IR remote ────────┘  master · LR · surround · center · sub
```

## Internet radio

`MODE_RADIO` streams **AAC / AAC+** over plain HTTP with **ESP8266Audio** (Helix AAC
decoder, SBR included) and writes the PCM into the same `ESP_I2S` instance the A2DP sink
uses, so the DSP and the amplifier see exactly the same signal path as Bluetooth. The
decoder runs on the main loop task.

> **This build links the AAC decoder only.** MP3 stations cannot play — see *Why AAC only*
> below before adding one.

Stations are a table at the top of the sketch: `name` (serial log), `code` (the four
characters the panel shows, since it cannot render a name), `url`, and `info` — the codec
and stream bitrate, which the info banner and the serial `info` command report. The index is
stored in NVS, so the unit comes back on the station it was left on.

| # | Code | Station | Stream | Genre |
|---|---|---|---|---|
| 1 | `CTZN` | Citizen 106.7 | 130k AAC-LC, 48 kHz | news, talk |
| 2 | `KISS` | Kiss 100 | 64k AAC-LC, 44.1 kHz | pop, hits |
| 3 | `JAMB` | Radio Jambo | 65k AAC-LC, 44.1 kHz | Swahili |
| 4 | `HYBZ` | Homeboyz 103.5 | 65k AAC-LC, 44.1 kHz | urban |
| 5 | `HOT` | Hot 96 | 50k AAC-LC, 48 kHz | urban |
| 6 | `KAME` | Kameme FM | 128k AAC-LC, 48 kHz | Kikuyu |
| 7 | `MILE` | Milele FM | 128k AAC-LC, 48 kHz | Swahili |
| 8 | `INOO` | Inooro FM | 66k AAC-LC, 48 kHz | Kikuyu |
| 9 | `RAMO` | Ramogi FM | 67k AAC-LC, 48 kHz | Luo |
| 10 | `MUSY` | Musyi FM | 68k AAC-LC, 48 kHz | Kamba |
| 11 | `MULE` | Mulembe FM | 66k AAC-LC, 48 kHz | Luhya |
| 12 | `WIMW` | Wimwaro FM | 67k AAC-LC, 48 kHz | Kikuyu |
| 13 | `CHAM` | Chamgei FM | 67k AAC-LC, 48 kHz | Kalenjin |
| 14 | `MAYI` | Mayian FM | 128k AAC-LC, 48 kHz | Maasai |
| 15 | `EAST` | East FM | 64k AAC-LC, 44.1 kHz | Asian, Nairobi |
| 16 | `BAHA` | Bahari FM | 49k AAC+ (SBR), 48 kHz | Coast |
| 17 | `LBC` | LBC News UK | 48k AAC+ (SBR), 44.1 kHz | news |
| 18 | `SMTH` | Smooth London | 48k AAC+ (SBR), 44.1 kHz | easy listening |
| 19 | `CXT` | Capital Xtra | 48k AAC+ (SBR), 44.1 kHz | hip-hop, dance |
| 20 | `Z100` | Z100 (WHTZ), New York | 48k AAC+ (SBR), 48 kHz | pop, hits |
| 21 | `KIIS` | KIIS-FM 102.7, Los Angeles | 48k AAC+ (SBR), 48 kHz | pop, hits |
| 22 | `KBIG` | 104.3 MYfm, Los Angeles | 48k AAC+ (SBR), 48 kHz | hot AC |
| 23 | `LITE` | 106.7 Lite FM (WLTW), New York | 48k AAC+ (SBR), 48 kHz | easy listening |
| 24 | `KFI` | KFI AM 640, Los Angeles | 47k AAC+ (SBR), 48 kHz | news, talk |
| 25 | `CAPL` | Capital London | 48k AAC+ (SBR), 44.1 kHz | pop, hits |
| 26 | `HRT` | Heart London | 48k AAC+ (SBR), 44.1 kHz | pop |
| 27 | `CLAS` | [Classic FM](https://www.classicfm.com/) | 48k AAC+ (SBR), 44.1 kHz | classical |
| 28 | `RADX` | Radio X London | 48k AAC+ (SBR), 44.1 kHz | rock, talk |

The bitrates and codecs were measured from the streams themselves (ADTS profile and core
sample rate, cross-checked against each server's `ice-audio-info`), not taken from the
stations' publicity. Stations 1-15 are **AAC-LC** with a 44.1/48 kHz core; stations 16-28
are **HE-AAC** — their ADTS core is 22.05/24 kHz and SBR doubles it, which is what the
patched decoder below is for. All 28 are plain `http://` and 47-130 kbps, so every one of
them fits the 16 KB stream buffer with room to spare.

**Checked and not possible** (2026-10-04) — all of them need TLS and/or HLS, neither of
which `AudioFileSourceICYStream` can do:

| Station | Why |
|---|---|
| BBC Radio 1, 2, 4, BBC London | `http://` redirects to `bbc.co.uk` over HTTPS; the feeds themselves are HLS |
| KISS London, Magic 105.4 | Bauer: every plain-HTTP mount 404s, the rest is HTTPS |
| Rinse FM | `http://rinse.fm/stream` answers 308 → HTTPS |
| WFAN, 1010 WINS / WINS-FM | Audacy has withdrawn direct streams (503/404 from the amperwave endpoints) |
| Capital XTRA | already in the table as `CXT` (row 19) |
| NRG Radio Kenya | no plain-HTTP mount found; its public players are HTTPS-only |

Two more groups are deliberately **not** in the table, both verified working at the network
level: the Radio France 192 kbps feeds and Radio Paradise's 320 kbps AAC. They are plain
AAC-LC (no SBR), but they carry 24-40 KB/s, so the 16 KB stream buffer goes dry, the
decoder stops and the sketch reconnects in a loop. Retrying them needs a bigger buffer
than this board's heap can spare.

The numbers are the panel's actual positions — one NEXT press per number, and PREV from
station 1 wraps to the last one.

A commented block of **verified AAC spares** (Caracol Radio Colombia, Kossuth Rádió,
Czech Country Radio, Europa FM Romania, Radio Record Russian Mix) sits directly under the
table — move a line up into `RADIO_STATIONS[]` to enable it.

**Why AAC only.** The firmware links one decoder, and on a 4 MB module with OTA
(`min_spiffs`, 1.9 MB app) it cannot link two. Measured with real trial builds of this
sketch (2026-10-03, `esp32:esp32:esp32`):

| Decoder(s) linked | Image | Result |
|---|---|---|
| libmad MP3 only (the previous build) | 1,944,110 B (98%) | fits, 21,970 B spare |
| libmad MP3 + Helix AAC | 2,032,474 B (103%) | **66,394 B over** |
| **Helix AAC only (this build)** | **1,925,402 B (97%)** | **fits, 40,678 B spare** |
| Helix MP3 + Helix AAC | 1,982,878 B (100%) | 16,798 B over |

Helix AAC is ~18 KB *smaller* than libmad, so dropping MP3 frees room rather than needing
it. The cost is that **the 42-station MP3 list is gone**: SomaFM, the Radio France MP3
feeds, NPO, the UK Global MP3 feeds, the Kenyan MP3 stations (KBC, Nation FM, Classic 105,
Capital FM, X FM, Radio Maisha, Ghetto Radio, Juja FM, Radio Kaya, Radio Waumini, Heaven
FM, Rasstyle), KEXP, Radio Paradise MP3 and the rest. Their names, codes and URLs are
archived in `CODE_REVIEW.md`; restoring them means linking libmad again — i.e. either
giving up OTA (`huge_app`, 3 MB app) or moving to a 16 MB module
(`app3M_fat9M_16MB`, 3 MB app **and** OTA).

**Two stations stay impossible even now:** **BBC Radio 1Xtra** and **Air1 (K216EM)** are
HTTPS + HLS only, so no codec choice helps — they need a TLS-capable source and an HLS
demuxer. Bauer's UK "Hits Radio" network is the same story.

- **Adding a station:** keep the `code` to four characters or fewer, then verify the URL
  with a plain `http://` GET before trusting it:
  `curl -A WinampMPEG/5.09 -sS -D - -o NUL <url>` must answer `200` with
  `Content-Type: audio/aac` or `audio/aacp`. An **MP3 URL will never play in this
  build** — there is no MP3 decoder in the image. **The user-agent matters for some
  hosts:** SomaFM answers `403` to curl's own UA, so a bare `curl -I` reports a false
  failure. A station that never opens shows `noSt` on the panel instead of blinking
  forever.
- **AAC-LC and HE-AAC / AAC+ both work.** The Helix decoder includes SBR, and the sketch
  takes the stream's *output* sample rate from the decoder, so a 64 kbps AAC+ station
  plays full-band at 44.1 kHz rather than half-rate.
- **http:// only.** `AudioFileSourceICYStream` does not do TLS, so an `https://` URL
  cannot be opened. It *does* follow `http://` redirects, which is why some stations
  that hand out a redirect still work.
- **Controls:** NEXT/PREV change station on a tap, or **browse the table** when held —
  holding walks through the four-letter codes without opening anything, and the station under
  the code is only connected once the key has been quiet for 0.7 s. So hunting for a working
  station costs no connections and no heap churn, and the previous stream keeps playing while
  you look. PLAY/PAUSE shows the **stream info banner** (station code, codec/bitrate, live
  sample rate), the radio counterpart of the Bluetooth codec readout; volume, mute, channel
  mode and the sound modes behave as they do for the other sources. Each source keeps its own
  master volume.
- **Panel:** switching to the radio source scrolls **RADIO** once, then the station code
  blinks while WiFi and the stream come up, `noFi` if the network never answers (retried
  every 15 s), `noSt` if this station refused to open three times in a row, and the usual
  volume/`dB` display once audio flows.
- **Buffering:** a 16 KB `AudioFileSourceBuffer` (~2 s at 64 kbps AAC+, ~0.5 s at
  320 kbps) sits in front of the decoder, and `RADIO_OUT_FRAMES` PCM frames are written to
  the I2S per pass. The size is deliberately modest: the Helix decoder claims its SBR
  state (`sizeof(PSInfoSBR)` = **50,788 bytes, one contiguous block**) in its constructor,
  so the sketch builds the decoder *before* this buffer — with a 32 KB buffer first, the
  largest free block fell below 50,788 and the decoder came back NULL. If you hear clicks,
  raise `RADIO_OUT_FRAMES` (256 → 512/1024) first, not the buffer.
- **Any switch into Bluetooth after Radio reboots, deliberately.** Entering radio hands the
  Bluetooth controller memory back with `a2dp_sink->end(true)` because the AAC decoder needs
  it, and that release cannot be undone at runtime — so **any** later switch into Bluetooth,
  including one made from AUX, saves settings and restarts the board. A reboot is the only way
  to get that memory back. That is why the source cycle is **Bluetooth → RADIO → AUX →
  Bluetooth**: leaving radio lands on AUX, which needs no Bluetooth memory. Set
  `RADIO_RELEASE_BT_MEMORY` to **0** to keep the memory instead — mode changes then never
  restart, but the decoder's ~83 KB usually no longer fits and stations report `noSt`.
- **RAM is the real constraint here.** The Helix decoder allocates ~83 KB in its constructor
  (`PSInfoBase` ~26 KB of coefficient/SBR-work/overlap arrays, `PSInfoSBR` **50,788 bytes in
  one block**, the generator's 1.6 KB + 4 KB buffers), plus the 16 KB stream buffer. On this
  4 MB ESP32 that leaves ~20 KB for the WiFi stack while a station plays, which is why audio
  can break up and why the board can reset. Note that `ESP.getMaxAllocHeap()` /
  `ESP.getFreeHeap()` report `MALLOC_CAP_INTERNAL`, which counts 32-bit-only IRAM that
  `malloc` cannot use — so a healthy-looking "max block" in the log does not mean the
  decoder's block can be allocated. A PSRAM (ESP32-WROVER) module or reverting to the MP3
  decoder are the two ways out; see B26/B27 in `CODE_REVIEW.md`.
- **Patched library (keep this):** the installed `ESP8266Audio` 2.4.1 copy carries three
  fixes, all still missing from upstream master. **Updating the library silently reverts
  them**, so re-apply `patches/ESP8266Audio-2.4.1-brava-fixes.patch` afterwards (the file
  explains how, and how to check with a reverse `git apply --check`):
  1. **AAC+ output buffer** — `AudioGeneratorAAC.{h,cpp}` allocated 1024 × 2 int16 for PCM
     while Helix writes `nChans * 1024 * (sbrEnabled ? 2 : 1)` samples, i.e. 8192 bytes for a
     stereo HE-AAC frame. Every such frame wrote 4 KB past the end of a 4096-byte block:
     heap corruption, audible as unstable audio and then resets. Now sized 2048 × 2 on
     non-ESP8266 targets, exactly as upstream master does. See B28.
  2. **Null stream guard** — `AudioFileSourceICYStream.cpp` / `AudioFileSourceHTTPStream.cpp`
     dereferenced `HTTPClient::getStreamPtr()`, which returns `nullptr` once a station drops
     the socket, panicking the loop task (`LoadProhibited`) instead of reconnecting. See B24.
  3. **Bounded open timeout** — both sources now set `http.setConnectTimeout(2500)`. `open()`
     runs on the loop task, so the default 5 s stalled the panel animation and the remote for
     seconds whenever a station was slow or unreachable. See B29.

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

## Recovery

The DSP bus and the I2S clock are both watched, and each has a repair path that runs at most
every few seconds so a glitch cannot turn into a loop:

- **I2C / DSP.** Every `ERROR_CHECK_INTERVAL` the sketch checks that `0x34` ACKs. If it does
  not, `recoverI2C()` tears `Wire` down, bit-bangs nine clocks to free a slave holding SDA
  low, re-initialises the bus and re-checks; on success it re-pushes the whole DSP state
  (master volume plus the sound-mode mux and trims) rather than assuming the ADAU1401 kept it.
- **What is deliberately *not* done.** The ACK only proves the chip is *alive*: a brownout can
  clear the ADAU1401's parameter RAM while its I2C still answers, and this driver only ever
  writes parameters, so there is no register to read back and compare. A periodic re-push of
  the state was tried and **removed** — re-writing the mux/gain parameters audibly clicks on
  this hardware. The state is therefore re-pushed only when it is genuinely lost: after a real
  bus failure (`recoverI2C()` → `restoreDSPState()`), at boot, and on an explicit mode change.
  True verification would need a readable register exported by the SigmaStudio design.
- **I2S.** `recoverI2S()` re-initialises the peripheral after a 200 ms settle, at most every
  `RETRY_INTERVAL`, and after `MAX_RETRIES` backs off for `RECOVERY_REARM_INTERVAL` instead of
  hammering it.

Both paths bump a retry counter, and the serial `info` command reports them, so a slow
degradation is visible before it becomes audible.

## IR remote

The sketch uses the NEC protocol (remote address `0x40`) and accepts several
alternate codes for the volume keys so that more than one remote works.

| Function | Command |
|---|---|
| Power | `0x12` |
| Mute | `0x10` |
| Volume up | `0x1A`, `0x19` |
| Volume down | `0x1E`, `0x1D` |
| Play / pause | `0x0A` (radio: stream info banner) |
| Next | `0x47` (radio: next station; hold to browse) |
| Previous | `0x46` (radio: previous station; hold to browse) |
| Input switch | `0x14` (cycles BT → RADIO → AUX) |
| Sound mode | `0x52` |
| Channel select | `0x5E` |
| Brightness | `0x5B` |
| Update (OTA) | `0x40` |

### Serial console

115200 baud on the USB port; commands are one line each.

| Command | Effect |
|---|---|
| `name` | print the Bluetooth device name |
| `name <text>` | set and persist a new one |
| `forget` | drop the remembered phone |
| `info` | name, uptime, heap, remembered peer, Bluetooth codec/rate — and the radio state |

`info` is the quickest way to see why a station is not playing. The radio and DSP lines look
like:

```
radio: streaming stn=20/28 Z100 AAC+ 48K fails=0 rate=48000 wifi=3 rssi=-52 ip=192.168.1.179
dsp: i2c=ok i2s=ok i2cRetries=0 i2sRetries=0
```

`noFi` in the state means the link is down, a climbing `fails=` means that station is
refusing to open, and `rate=` is what the decoder actually settled on (an AAC+ stream shows
its SBR-doubled rate). On the DSP line, the retry counters only move when the recovery paths
under *Recovery* actually fire — they should stay at 0 in normal use.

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
match the SigmaStudio program exported to the DSP. **The sound-mode mux address is
disputed:** this list says `0x00C4` while the sketch writes `0x00BA` — confirm both
against the current export before trusting the mode multiplexer (see *Known issues*).

## Building

Requires the Arduino IDE 2.x (or `arduino-cli`) with the **ESP32 core 3.x**.

> **Partition scheme:** this firmware does **not** fit the default 1.2 MB app
> partition. Select **`min_spiffs`** (1.9 MB app with OTA). The current AAC-only build
> uses `1,925,402` bytes (**97%**, ~40 KB spare); linking the AAC decoder instead of
> libmad is what bought that room. Check the reported size before adding libraries or
> features.

Libraries:

- [ESP32-A2DP](https://github.com/pschatzmann/ESP32-A2DP) (`BluetoothA2DPSink.h`)
- [ESP8266Audio](https://github.com/earlephilhower/ESP8266Audio) (`AudioGeneratorAAC.h`,
  `AudioFileSourceICYStream.h`) — internet radio only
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

Two smaller items are also open there: the sound-mode **preset trims** are not visible
to the channel-mode display (a pinned channel shows your own value until the next preset
restore), and the sound-mode **mux address** in the code (`0x00BA`) disagrees with the
address documented in this README's DSP paragraph — confirm it against the exported
SigmaStudio design before trusting the mode multiplexer.

## License

No license file is committed yet. Add one before accepting outside contributions.
