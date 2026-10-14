# Code Review — `bluetooth_dsp_ir__1_`

**Scope reviewed:** `bluetooth_dsp_ir__1_.ino` (3,310 lines), `ota_config.h`, workspace layout.
**Date:** review of the 2026‑10‑01 revision.
**Perspective:** correctness first (audio behaviour, state machine, recovery), then maintainability, then feature gaps.

**How to read this:** `B*` = bug to fix, `I*` = improvement, `F*` = new feature.
Priority = P0 (audible/wrong behaviour, fix now) · P1 (feature broken in normal use) · P2 (edge case / polish).
Effort = S (< 1 h) · M (half day) · L (multi-day).

> **Later reviews live in `VERIFICATION.md`.** This document covers the 2026‑10‑01 review and the
> work that followed it. A second review (2026‑10‑13, twenty numbered items) was dispositioned
> separately: see `VERIFICATION.md` for the item-by-item map, the build figures, and the two
> points where the later review's *recommended* fix would have made things worse. The map for the
> round documented here was archived as `VERIFICATION-2026-10-08.md`.

---

## Fix log — B2…B13 applied (B1 deliberately deferred)

All bugs **except B1** are fixed in the current `bluetooth_dsp_ir__1_.ino`. B1 was
excluded by request and is still open.

**Build verification** (arduino-cli from the Arduino IDE 2.x bundle, ESP32 core 3.3.12):

```
compile --fqbn esp32:esp32:esp32:PartitionScheme=min_spiffs
Sketch uses 1773114 bytes (90%) of program storage space. Maximum is 1966080 bytes.
Global variables use 70072 bytes (21%) of dynamic memory, leaving 257608 bytes.
0 errors; 0 warnings from the sketch itself
```

A second build with `--warnings all` produced the same size and only third-party
warnings — 3× ESP32-A2DP ("AudioTools library is not included first") and
"unused variable 'seid'" in `BluetoothA2DPSink.cpp`, plus 1× IRremote
("No definition for LED_BUILTIN found -> default LED feedback is disabled").
The full artifact set (`.elf`, `.ino.bin`, `.merged.bin`) was produced, so the
build genuinely completes; a non-zero shell status with `--warnings all` is just
PowerShell treating GCC's stderr warnings as an error.

Note the partition scheme: this stack does **not** fit the default 1.2 MB app
partition (it built at 135% of that), which is unrelated to these fixes — the
WiFi + BT + OTA libraries dominate. `min_spiffs` (1.9 MB APP with OTA) is the
smallest 4 MB scheme that both fits and keeps OTA working, and it leaves ~190 KB
of headroom. Verification also caught one real compile error in the new code
(`LATIN1_FOLD[64]` needed room for the string terminator → `[65]`), which is
exactly why the build step was worth running.

| ID | Fix |
|----|-----|
| B2 | New `SOUND_MODE_PRESETS[]` table (`PRESET_TRIM_USER` sentinel) + `applySoundModeToDsp()`; `restoreDSPState()` now re-applies the **active preset**, so I2C recovery / BT reconnect no longer silently reverts e.g. THEATER to the user trims. |
| B3 | `finishBoot()` calls `applySoundModeToDsp()`, so an IR key during the boot scroll can no longer leave the mode's EQ unapplied. |
| B4 | New `updateErrorDisplay()` driven unconditionally from `loop()`; on the fault edge it pre-empts animations, and when the fault clears it releases `DISP_ERROR` so the normal renderer resumes instead of freezing on the last error frame. |
| B5 | New `DISP_CONFIRM` UI state owns the panel for the 2.5 s window; `checkCommandDisplayTimeout()` releases it. The prompt is now visible while powered on. |
| B6 | `saveSettingsIfDirty()` persists `preUpdateMode` when in `MODE_UPDATE` instead of the transient value that `loadSettings()` rejects. |
| B7 | `isValidPrintableString()` (ASCII-only) replaced by `isPlausibleText()` + `sanitizeToAscii()`/`foldCodePoint()`: UTF-8 is folded to the panel repertoire (Latin-1/-Extended-A transliteration, typographic punctuation normalised, astral/emoji dropped, unmappable → `?`) while control bytes / malformed UTF-8 are still rejected. `toupper()` now takes `unsigned char`. |
| B8 | `i2cBusUnstick()` (up to 9 SCL pulses + manual STOP) runs before `Wire.begin()` in `recoverI2C()`; exhausting `MAX_RETRIES` now stamps a cooldown, and `checkAndRecoverErrors()` re-arms the counters after `RECOVERY_REARM_INTERVAL` (60 s) instead of giving up until a power cycle. |
| B9 | `cancelFadeOut()` used by UPDATE/OTA entry; `updateFadeOut()` aborts if the system was revived mid-fade; the BT timeout/connection block is gated on `!systemState.otaActive` so an OTA transfer can't be cut off by the auto power-off. |
| B10 | `sample_rate_callback()` only publishes to `std::atomic<uint32_t> pendingSampleRate`; `loop()` applies it on Core 1 with every other I2S/DSP access. |
| B11 | `configureTaskWatchdog()` (init → `esp_task_wdt_reconfigure()` on IDF ≥ 5.1, explicit `xTaskGetCurrentTaskHandle()`, status-checked subscribe) is now called **before** `initOTA()`, so the 8 s WiFi wait is actually supervised; the OTA error handler reuses it. |
| B12 | The duplicate 5 s deadline in `updateChannelBlink()` is gone (with its never-refreshed `channelBlinkStart` field); `checkChannelModeTimeout()` is the single owner and stops the blink before exiting. |
| B13 | The sound-mode display timeout no longer fires while `isSoundModeAnimating`, so SURROUND/THEATER keep their full hold instead of being painted over for ~300 ms. |

**Intentional behaviour changes to be aware of**

1. Non-HIFI presets now also write the **user's** volumes for channels they don't trim. Previously e.g. POP only wrote CENTER, leaving FRONT/SURROUND/SUB at whatever the *previous* preset had set — a second, quieter instance of the B2 desync.
2. Toggling the sound mode while muted/off now still writes the preset (mux + gains) to the DSP; it simply doesn't animate. This is what makes unmute/power-up play the right mode.
3. The UPDATE confirmation prompt now blocks the normal display for 2.5 s (that is the point of B5). Any other IR key still cancels it via `stopAllAnimations()`.
4. Channel mode keeps the same 5 s timeout, now from a single timestamp refreshed by user activity.
5. An I2C/I2S fault edge now calls `stopAllAnimations()`, so a fault that appears mid-marquee shows the blinking error instead of being overwritten by the scroll.
6. Metadata/peer names are folded to ASCII for display ("Café" → "CAFE"); the raw UTF-8 is still what the BT stack and `lastPeerName` comparison use internally (sanitized form).

**Comment cleanup (applied after the fixes)**

The sketch was carrying ~870 comment lines (≈17% of the file): changelog narration
(`Bug #N`, `Feature #N`, `Improvement X`), stories about how a bug used to behave,
`@brief` boilerplate that restated the function name, and whole-line comments that
restated the next statement. That is now **206 comment lines (−76%)**, 3,753 → 3,256
lines (137.6 KB → 104.4 KB), with the historical rationale living here in this document
instead of in the code.

Verification was mechanical, not eyeballed: comments were stripped from both revisions
with a string/char-literal-aware stripper and the surviving code compared —
**2,729 code lines before and after, byte-identical**, and the rebuild produced the same
binary (1,773,114 bytes / 70,072 bytes RAM), which comments cannot influence either way.
Kept deliberately: the 61 `gainTable[]` step annotations, the `LATIN1_FOLD` range
annotations, the 14-segment bit layout, Q5.23, hardware/I2C facts, the NEC 108 ms vs 80 ms
debounce rationale, the I2S reset settle time, cross-core/spinlock ownership, and the
"never persist MODE_UPDATE" constraint. All 35 `// --- Section ---` banners are intact.

Two one-line contracts were deliberately re-added after the trim, because both functions
have non-obvious return semantics that callers depend on: `foldCodePoint()` returning `'\0'`
as "drop this code point", and `sanitizeToAscii()` returning `false` for unusable text.
Those two additions are comment-only insertions above unchanged signatures, so the verified
build still stands.

> **Line numbers in this document refer to the reviewed (pre-fix) revision.** The file has
> since been fixed and comment-trimmed, so they no longer match; use the function names.

**Second comment trim (after the 2026‑10‑13 review).** The file had grown back to 1,336 comment
lines (21.7% — 6,162 lines total), largely because that review's fixes came with their own
explanations. It is now **441 comment lines (8.3% — 5,298 lines)**, a further −67%, with the
load-bearing comments deliberately kept: all 47 `// --- Section ---` banners, all 61 `gainTable[]`
step annotations, the 14-segment bit layout, the ADAU1401 0x34 strapping, Q5.23, the STB polarity,
the NEC 108 ms debounce, the SPSC ring's single-consumer rule with its release/acquire pairing, the
metadata spinlock/Core ownership notes, the rollback-mirror invariant, the `desiredMaster*`
"every steady-state writer must record here" rule, the `ORDER MATTERS` note in
`switchToUpdateMode()`, and the NVS-debounce/`flushSettings()` rule.

Verified the same way as the first trim, and this time the tool is checked in:
`tools/code_equal.py old.ino new.ino` strips comments (string-literal-aware) from both revisions
and compares the surviving code — it reports **4,401 code lines on both sides, byte-identical**,
so nothing but comments changed. The binary was rebuilt on both sides of the trim and hashed
identically, which is the same conclusion from the other direction.

**Found while trimming comments (not previously listed)**

- **`ADAU1466_I2C_ADDRESS` is internally inconsistent:** the macro is `0x34`, its comment
  said `ADDR0=GND, ADDR1=GND -> 0x38`, and `setup()` prints "ADAU1401 found". At least one
  of the three is wrong — worth confirming against your hardware, since a wrong address
  would make every DSP write fail. (The chip name in the log is also wrong: this is an
  ADAU1466, not an ADAU1401 — that part was already I17.)
- **Dead save/restore in `startChannelAnimation()`:** it saves and restores
  `displayState.channelModeActive` around `stopAllAnimations()`, but `stopAllAnimations()`
  never touches that field. Harmless, but it implies an invariant that does not exist.

---

## B14 — Bluetooth disconnects when playback starts (fixed)

**Symptom:** the phone connects, playback starts, and a few seconds later the link
drops. **Not the metadata** — the metadata callback is a symptom-adjacent stall risk
at worst (it used to do blocking `Serial` work on the Bluetooth side; that is now
moved to the main loop), but it cannot drop a link by itself.

**Root cause** (read out of the installed ESP32-A2DP 1.8.11 fork, not guessed):

1. The sketch constructs `BluetoothA2DPSink(Print&)`, so the sink's output is
   `BluetoothA2DPOutputPrint` (`BluetoothA2DPSink.h:183` → `out = &s_out`), whose
   `write()` returns the **real** result of `I2SClass::write()`
   (`BluetoothA2DPOutput.cpp:136`).
2. PCM is written from the Bluetooth stack's data callback:
   `audio_data_callback` → `write_audio` → `i2s_write_data` (`BluetoothA2DPSink.cpp:1420`),
   which loops `while (open > 0) { written = out->write(...); open -= written; }` with
   `A2DP_I2S_MAX_WRITE_DELAY_MS == 0` (`config.h:46`) and **no error handling**.
3. `I2SClass::write()` returns 0 when the TX channel is disabled
   (`ESP_I2S.cpp:1223`), and `I2SClass::configureTX()` **disables that channel**
   while it reconfigures the clock (`ESP_I2S.cpp:1051-1057`).
4. So: `sample_rate_callback` fires when the codec is configured — i.e. exactly at
   playback start — the sketch re-clocks I2S, a write lands in the disabled window
   and returns 0, `open` never decreases, and the loop **spins forever inside the
   Bluetooth task**. The ACL link is no longer serviced, and the phone's supervision
   timeout drops the connection. No reboot required, which is why the panel looks
   normal while the phone says "disconnected".
5. The old fallback made it worse: on `configureTX` failure the sketch called
   `i2s->end()`, deleting the channel under the BT task's feet.

**Why "when music starts" and not at connect:** the re-clock only happens when the
negotiated rate differs from `currentSampleRate`, which starts at 44100
(`DEFAULT_SAMPLE_RATE`). A 48 kHz source (most TVs, many phones) triggers it; a
44.1 kHz source early-returns and would not disconnect. That is a testable prediction.

**Fixes applied**

| # | Change |
|---|--------|
| 1 | `A2DPOutputAdapter` sits between the sink and the I2S: `write()` always reports the requested length (keeping the library's loop terminating) and counts short writes. This removes the wedge for *any* cause, not just this one. `BluetoothA2DPSink(a2dpOutput)` replaces `BluetoothA2DPSink(*i2s)`. |
| 2 | `updateSampleRate()` refuses to re-clock while `isA2dpStreamActive()` (audio state == STARTED) and parks the request in `pendingSampleRate` instead; `loop()` applies it as soon as playback stops. The channel is never disabled under a live stream. |
| 3 | The `i2s->end()`/`begin()` fallback is gone. If `configureTX` fails, the previous clock is restored and the old rate kept — a wrong pitch beats a dead link, and a half-configured channel cannot be recovered by `end()`/`begin()` anyway (`end()` bails out on the first error and `begin()` then refuses the still-allocated channel). |
| 4 | `avrc_metadata_callback()` no longer does `Serial`/`strlen` work on the library's app task; the title log and truncation note moved to the consumer in `loop()`. |
| 5 | Diagnostics: cumulative "short write(s) dropped" report (rate-limited to 1/s), and `#define BT_LIB_DEBUG_LOG 1` to surface the library's own logs (`audio state: Started`, `i2s_write failed`, ...) which are compiled out at the default log level. |

**Residual risk / next step if the disconnect survives this:** switch the sink to
`BluetoothA2DPSinkQueued`, which decouples the Bluetooth task from the I2S writer via
a ringbuffer and a dedicated `BtI2STask` — even a stalled I2S write then cannot touch
the BT task. The base class (used here) writes synchronously from the BT data
callback, which is what made a single failed write fatal.

---

## B15 — WiFi/OTA is now on demand, only while UPDATE mode is active (fixed)

**Reported:** after OTA was introduced, some devices would not connect at all and
links dropped after a while. Both are the signature of WiFi/Bluetooth radio
coexistence, and the old code was arranged as badly as possible for it:

- `initOTA()` ran from `setup()` **before** the BT stack was started, so Bluedroid
  came up on top of an already-active WiFi driver and the two arbitrated the radio
  for the whole session.
- A connected-but-idle station still consumes airtime (beacons/DTIM wake-ups), which
  eats A2DP link margin — "connects sometimes", "drops after some time".
- The 8 s blocking connect delayed audio start-up, and the `esp_task_wdt_reset()`
  calls inside that loop did nothing because the watchdog was armed afterwards.

**Change:** WiFi and the ArduinoOTA server exist only while UPDATE mode is active.

| # | Change |
|---|--------|
| 1 | `setup()` no longer connects WiFi. It only calls `setupOtaCallbacks()` (registering the OTA handlers) and arms the watchdog, so Bluetooth is both the only radio user and the first stack initialised. |
| 2 | `switchToUpdateMode()` calls `startOtaWifi()`: `WiFi.mode(WIFI_STA)` + `WiFi.begin()`, **non-blocking**, so the UI stays responsive. `updateOtaWifi()` (called from `loop()` via `updateOTA()`) promotes it to `ArduinoOTA.begin()` on connect, or gives up after `OTA_WIFI_TIMEOUT_MS` and switches the radio off. |
| 3 | `exitUpdateMode()` calls `stopOtaWifi()` (`ArduinoOTA.end()`, `WiFi.disconnect(true)`, `WiFi.mode(WIFI_OFF)`) **before** restarting the sink, so BT starts with the radio to itself. `stopOtaWifi()` no-ops if WiFi was never started. |
| 4 | `exitUpdateMode()` refuses to run while `otaTransferActive` is set, so pressing UPDATE mid-flash cannot tear down WiFi under a write in progress. |
| 5 | The OTA error handler now clears `otaActive`/`otaTransferActive` (and re-arms the watchdog) so a failed transfer leaves a device the user can exit from, instead of one stuck muted. |
| 6 | Panel feedback in UPDATE mode: **blinking** `UPDT` while connecting, **solid** `UPDT` once the OTA server is listening, `noFi` when the network never answered. `handleAllDisplays()` is no longer gated on `DISP_IDLE` for UPDATE mode, so this also works when the unit was in standby, where `stopAllAnimations()` leaves `DISP_STANDBY`. |
| 7 | `ota_config.h` comment updated: the timeout is now the on-demand connect window, not a boot-time wait. |

**Trade-off to be aware of:** OTA is now reachable only through UPDATE mode, which
needs a working IR remote and a running sketch. If a firmware ever crash-loops, WiFi
never comes up and recovery needs USB. If you want a safety net, a boot window
(WiFi on for the first N seconds after reset, then off) is a small addition to
`setup()` — say the word and I will add it behind a `#define`.

---

## Amplifier STB: never driven HIGH (applied)

Reported: the board's STB line is likely pulled up internally to a voltage that may
differ from 3.3 V, and the datasheet only guarantees "unconnected = normal". So the
pin is now only ever *pulled low* (standby) and otherwise released:

```cpp
void setAmpStandby(bool standby) {
  if (standby) { pinMode(AMP_STANDBY_PIN, OUTPUT); digitalWrite(AMP_STANDBY_PIN, LOW); }
  else         { pinMode(AMP_STANDBY_PIN, INPUT); }   // high-Z: external pull-up = normal
}
```

All eleven former `digitalWrite(AMP_STANDBY_PIN, …)` sites (boot, power-on, ramp
completion, soft stop, UPDATE entry/exit, OTA entry, standby restore) now go through
this helper; nothing else touches the pin, and `pinMode(INPUT)` applies no internal
pull-up, so the board's own rail is never fought. Note the consequence: the amp is
unmuted whenever the ESP32 is held in reset (the pin floats), exactly as before —
that window is unchanged by this edit.

## F12 + F13 (added), plus I1, I2, I3, I4, I5, I8, I10, I11, I16, I20

**F12 — codec + sample-rate readout on connect.** After the peer-name scroll (or its
timeout) the panel scrolls one compact banner, e.g. `SBC 48K`. `showCodecInfo()` uses
`get_audio_type()` + `sample_rate()`; unknown codecs print as `Cxx` so an unexpected
negotiation stays diagnosable, and an unknown rate as `??K`. The codec labels switch on
the protocol-stable codec IDs rather than IDF enum names, because `ESP_A2D_MCT_MAC`
does not exist in this core's IDF (only `ESP_A2D_MCT_SBC` is guaranteed). Bitrate is
not exposed by the library, so it is not shown.

**F13 — configurable name + pairing memory (both in NVS).**

- `btDeviceName[]` (default `DEVICE_NAME`, max `BT_NAME_MAX`) replaces the compile-time
  constant at all three `a2dp_sink->start()` call sites, persisted as `PREF_BT_NAME`.
- `rememberedPeer` + `haveRememberedPeer` persist the last connected BDA as
  `PREF_PEER_BDA`, recorded in `checkBluetoothConnection()` via
  `get_current_peer_address()`.
- While disconnected, bounded reconnect attempts are made to that device
  (`RECONNECT_FIRST_DELAY` 3 s, then every 15 s, max 20 ≈ the BT auto-off window).
  Verified in the library that `connect_to()` → `set_scan_mode_connectable_default()`
  only re-applies *connectable* plus the current discoverability, so a new phone can
  still pair while these attempts run.
- **The library's own pairing memory cannot be used here:** `BluetoothA2DPCommon::end()`
  calls `clean_last_connection()`, and this sketch calls `end()` on every AUX switch,
  power-off, UPDATE entry and OTA start — so its NVS copy would be erased each time.
  Hence the private record.
- A minimal serial console makes the name settable without a rebuild:
  `name`, `name <text>`, `forget`, `info` (the last also prints codec/rate/heap, which
  is how F12 was verified without a panel).

**Improvements:**

| ID | Change |
|----|--------|
| I1 | `updateDisplay()` clamps `length` to the remaining digits and rejects `pos >= DISPLAY_WIDTH`, so the `cachedSegments[4]` overflow can no longer be reached by a future caller. |
| I2 | `I2C_TIMEOUT` 1000 ms → 50 ms (a 400 kHz transfer is ~0.1 ms; the previous value allowed a 6 s stall in `restoreDSPState()`), and `Wire1` now gets the same timeout. |
| I3 | The bus-unstick half was already delivered with B8 (`i2cBusUnstick()`); the remaining half — a timeout on the display bus — is covered by I2 above. |
| I4 | `display.begin()`'s return value is now checked into `displayState.displayPresent`; when the HT16K33 does not answer, `updateDisplay()`/`setDisplayBrightness()` become no-ops instead of blocking on a missing device. |
| I5 | `IrReceiver.begin(..., DISABLE_LED_FEEDBACK)` — no LED_BUILTIN juggling (which on some boards would be GPIO13, the STB line). |
| I8 | Brightness default is 4 of 7 instead of 0, and clamped; a blank-flash device no longer boots at the dimmest setting. |
| I10 | `delay(1)` at the end of `loop()`. The loop no longer busy-spins at 100% CPU on Core 1; 1 ms is still far below the fastest timing requirement (15 ms ramp step). `idle_core_mask` deliberately stays 0 — watching the idle task would turn a long flash write into a reset. |
| I11 | Dead code removed: `BLUETOOTH_TIMEOUT`, `OTA_DISPLAY_HOLD_MS` (unused macros), `BT_BLINK_INTERVAL` (duplicate of `BLINK_INTERVAL`), `SEG_C_CUST`, the `adau1466_write_register()` alias, `getCurrentChannelIndex()`, `AVRC_ATTR_ARTIST`. |
| I16 | `#define DEBUG_SERIAL 0` with `DBG_PRINT/DBG_PRINTLN/DBG_PRINTF`: the per-key IR log, every volume step, per-toggle sound-mode and channel-mode logs are compiled out; errors, state changes, BT connect/reboot, OTA/WiFi progress stay. Set to 1 to bring the control-path trace back. |
| I20 | `setUiState()` is now the only writer of `uiState` (28 call sites converted), and each per-loop animator verifies ownership before painting: the ticker (`scrollOwnsDisplay()`), channel animation and intro (`DISP_CHANNEL_INTRO`), channel blink (`DISP_CHANNEL_ADJUST`), sound-mode slide (`DISP_SOUND_MODE`), volume-unit slide (`DISP_VOLUME`/`DISP_CHANNEL_ADJUST`), and `handleAllDisplays()` (idle, or UPDATE mode). A stale animation flag can no longer overwrite whoever legitimately owns the panel — the B4/B5/B13 bug class is now structurally prevented, not just patched. With `DEBUG_SERIAL 1` the funnel also logs every state transition. |

Build after the batch: 1,776,562 bytes (90%) of 1,966,080, 70,232 bytes RAM, 0 errors.

---

## Internet radio (MODE_RADIO): added, then debugged

**Current build:** `Sketch uses 1941010 bytes (98%) of 1966080` — **25,070 bytes of
headroom**, against the ~190 KB quoted earlier in this document (that figure predates the
radio; libmad plus the HTTP/ICY sources account for ~168 KB of it). `min_spiffs` is the
largest 4 MB scheme that still keeps OTA, so further growth means either a smaller
decoder or giving up OTA for `huge_app`.

The feature's shape is right: radio is modelled as a **source** (like AUX), not as
something running beside A2DP. Entering it ends the sink, hands the Bluetooth controller
memory back with `a2dp_sink->end(true)` and brings WiFi up; leaving it does the reverse —
the same pattern UPDATE mode uses, and the correct one on a single-radio ESP32. The
decoder runs on the main loop task and writes into the **same** `ESP_I2S` instance the
sink uses (`RadioI2SOutput`), so there is no I2S ownership handover, and the stream's
sample rate goes through `updateSampleRate()`.

### B16 — P0 · `RadioI2SOutput::ConsumeSample()` never refused a sample, which kept `loop()` inside the MP3 decoder (task-watchdog reboot) — fixed

Evidence chain, read out of the libraries rather than guessed:

| Step | Where |
|---|---|
| `AudioGeneratorMP3::loop()` decodes in `do { … } while (running && output->ConsumeSample(lastSample));` | `AudioGeneratorMP3.cpp:250`, `:285` |
| Every other exit is a stall/EOF/error (`Input() == MAD_FLOW_STOP`, `GetOneSample() == false`, `MAD_ERROR_BUFLEN` ×3) | `AudioGeneratorMP3.cpp:240-242`, `:254-255`, `:258-267`, `:277-281` |
| The library's own ESP32 output uses real backpressure | `AudioOutputI2S.cpp:261-266` (`return i2s_bytes_written;`) |
| `I2SClass` inherits `Stream::_timeout = 1000 ms`, passed straight to the blocking `i2s_channel_write()` | `Stream.h:62`, `ESP_I2S.cpp:1336` |

`ConsumeSample()` returned `true` unconditionally, so that `do/while` only ended when the
stream itself failed. `flush()` → `i2s->write()` blocks, and therefore *paces* decoding to
real time, so `updateRadio()` kept control for as long as data arrived: IR, the panel, the
ICY metadata path and the radio state machine were all starved, and `esp_task_wdt_reset()`
in `loop()` was never reached. The loop task is subscribed to the TWDT (10 s,
`trigger_panic = true`), so the board panicked and rebooted after roughly 10 s of
playback. Nothing in ESP8266Audio or ESP32-A2DP feeds the watchdog (checked: zero calls).

**Fix:** flush *before* storing, then refuse that one sample:

```cpp
if (fill >= RADIO_OUT_FRAMES * 2) {
  flush();       // still the blocking write that paces decoding to real time
  return false;  // this sample was NOT consumed: hand control back to loop()
}
buf[fill++] = sample[0];
buf[fill++] = sample[1];
return true;
```

The decoder re-offers the refused sample at `AudioGeneratorMP3.cpp:245`, so nothing is
lost or duplicated, and `loop()` now regains control every 256 frames (~5.8 ms at
44.1 kHz) — about 170 times a second. Two consequences worth remembering:

- If audio ever clicks, raise `RADIO_OUT_FRAMES` (256 → 512/1024): the yield now happens
  once per block, and the 10 s watchdog budget leaves plenty of room.
- Do **not** "fix" a short write with `i2s->setTimeout(0)`: the same `I2SClass` is written
  by `A2DPOutputAdapter`, where a 0-byte write is exactly the B14 wedge.

### B17 — P1 · A dead station URL was indistinguishable from "connecting" — fixed

The BBC placeholder (`http://stream.live.vc.bbcmedia.co.uk/bbc_world_service`) now answers
**HTTP 400**; it could never open, and the panel simply blinked `RAD` forever while the
retry loop spun. It was replaced with France Info
(`http://icecast.radiofrance.fr/franceinfo-midfi.mp3`), and all three entries were probed:
`200` + `audio/mpeg` + `icy-br: 128`. Notes for future edits: only `http://` works
(`AudioFileSourceICYStream` has no TLS, though it does follow `http://` redirects), and a
station answering `200` with a non-MP3 content type would still fail later in libmad. A
user-visible "station failed" indication after N failed opens is still worth adding.

### B18 — P2 · A parked sample rate could re-clock the I2S after the stream set its own — fixed

`sample_rate_callback()` parks a rate in `pendingSampleRate` while the A2DP sink is live,
and `loop()` applies it as soon as nothing is streaming. Switching from Bluetooth to radio
with such a request still parked applied the *old* rate after the MP3 stream had set its
own clock, leaving the I2S clock wrong for the session. `startRadio()` now clears
`pendingSampleRate`. (The WiFi connect takes seconds, so the window is small in practice —
robustness, not a live bug.)

### B19 — P1 · Boot completion was owned by the animation chain — fixed

`finishBoot()` was reachable only from the sound-mode animation or from the `BOOT_MAX_MS`
(9 s) fallback, and that fallback required `powerSeqState == POWER_SEQ_STARTING_RELAY`.
`updateVolumeRamp()` promotes `powerSeqState` to `POWER_SEQ_ON` when a ramp completes, and
a ramp can complete during the boot animation (a Bluetooth peer connecting, or MODE_SWITCH
reaching `restoreSourceAudioPath()`). Two effects:

1. Any key that aborted the boot scroll (MUTE, SOUND_MODE, CHANNEL_MODE, MODE_SWITCH, or
   any volume key on AUX/RADIO) stopped the scroll chain without advancing `bootPhase`, and
   the amplifier stayed in standby — total silence — until the 9 s fallback.
2. If a ramp completed first, the fallback was disarmed with `bootPhase` still
   `BOOT_PHASE_HELLO`, so `finishBoot()` never ran and the *next* completed scroll of any
   kind (CONNECT, peer name, codec banner, metadata) replayed HELLO → source label → sound
   mode → `finishBoot()` mid-session, with a spurious master mute and a second amp release.

**Fix:** the fallback is keyed on `bootPhase != BOOT_PHASE_NONE` (a mid-boot ramp can no
longer disarm it), and `handleIRCommands()` calls `finishBoot()` before handling the key,
so a keypress during boot completes the sequence instead of stalling it.

### B20 — P2 · The power-off `BYE` frame never cleared — fixed

`showBye()` and `powerOffSystem()` both leave `uiState` at `DISP_STANDBY`, but
`handleAllDisplays()` is gated on `DISP_IDLE` (or UPDATE mode), so `DISPLAY_OFF` →
`handlePowerOffDisplay()` and its `OFF_DISPLAY_DURATION` (2 s) were unreachable: `BYE`
stayed lit until the 10 s standby marquee replaced it, and `showOffDisplay` was never
cleared. `loop()` now calls `handlePowerOffDisplay()` directly (self-throttled to
`DISPLAY_REFRESH_INTERVAL`), and the standby marquee is suppressed while the BYE frame owns
the panel.

### B21 — P2 · The channel-mode 5 s deadline was not refreshed on the unmute path — fixed

`adjustVolume()`'s muted branch (unmute + a volume key in channel mode) wrote the gain and
the display but did not stamp `channelModeStart`; only the unmuted branch did. The ~2 s
volume-unit animation suppressed the timeout while it ran, so channel mode exited the
moment it ended instead of 5 s after the user's last adjustment.

### B24 — P0 · Panic (`LoadProhibited`) when a station drops the connection — ESP8266Audio null dereference, fixed in the library copy

**Reported from hardware:** station 1 played, showed its title, printed
`MP3:ERROR_BUFLEN 0` twice and then died with
`Guru Meditation Error: Core 1 panic'ed (LoadProhibited)`.

**Diagnosed from the panic dump** with `xtensa-esp32-elf-addr2line` against the ELF of
the flashed build:

```
PC 0x400e18d8: AudioFileSourceICYStream::readInternal(void*, unsigned long, bool)
               at .../ESP8266Audio/src/AudioFileSourceICYStream.cpp:131
A0 0x400e12e0: AudioFileSourceHTTPStream::readNonBlock(void*, unsigned long)
               at .../ESP8266Audio/src/AudioFileSourceHTTPStream.cpp:71
```

`0x400e18d8` is the loop-exit target of the "wait for data" block, and the surrounding
code is the virtual call `stream->available()` (`l32i a8, a6, 0` / `l32i a8, a8, 24` /
`callx8 a8`) — i.e. a vtable load through `stream`.

**Mechanism** (both sides read from source):

- ESP32 core 3.3.12, `HTTPClient::getStreamPtr()` (`HTTPClient.cpp:907-914`) returns
  **`nullptr`** as soon as `connected()` is false.
- ESP8266Audio 2.4.1 stores that pointer and dereferences it without a check:
  `AudioFileSourceICYStream.cpp:113-131` and `AudioFileSourceHTTPStream.cpp:98-116`
  (`while ((stream->available() < (int)len) …)` and `size_t avail = stream->available();`).
- So the first read after a station closes the socket faults. Station 1's endpoint is
  exactly the kind that does: `ice1.somafm.com` answers `Connection: Close` and
  load-balances between an **Icecast 2.4** and a **SHOUTcast 1.9.5** server (the latter
  also changes whether `icy-metaint` is advertised, which is why the same URL can behave
  differently between sessions). Nothing in the sketch is on this path.

**Fix applied to the installed library** (both `readInternal()` implementations):

```cpp
if (stream == nullptr) {
    cb.st(STATUS_DISCONNECTED, PSTR("Stream disconnected"));
    http.end();
    return 0;
}
```

Returning 0 makes `AudioGeneratorMP3::Input()` return `MAD_FLOW_STOP`, so `loop()` returns
false and the sketch's existing reconnect path reopens the station (~0.5 s) instead of
panicking.

**This is an upstream bug, not a stale local copy:** `AudioFileSourceICYStream.cpp` on
`earlephilhower/ESP8266Audio` master (checked 2026-10-03) has the same missing check.
Updating the library therefore **silently reverts this guard** — keep it (or carry a fork)
whenever ESP8266Audio is updated.

### Station list extended (42 entries) + panel identification (applied)

`RADIO_STATIONS[]` grew from 3 entries to **42** and gained a `code` field (≤ 4
characters, painted through `getSegment()`). The panel is four digits and cannot render a
name, and the old station-change display (`'ST'` + `'1' + (radioStation % 9)`) was already
wrong past nine stations, so:

- `stationCodeSegments()` / `showStationCode()` render the current station's code, and
  `radioChangeStation()` shows it through `showCommand()` (same 1.5 s hold as before).
- `DISPLAY_RADIO` blinks **the station code** while WiFi and the stream come up, instead
  of the generic `RAD`; `RAD` is still painted when radio mode is entered.
- `radioFailCount` + `RADIO_FAIL_LIMIT` (3): a station that refuses to open now shows
  `noSt` instead of blinking `RAD` forever. The counter resets on a station change, in
  `startRadio()` and on reaching `RADIO_STREAMING`.

**Every URL was verified** with a plain `http://` GET —
`curl -A WinampMPEG/5.09 -sS -D - -o NUL <url>` → `200` + `Content-Type: audio/mpeg`.
64 URLs were verified in total: 42 enabled, 17 in the commented spares block, and 5 that
were removed from the table by request (see the end of this section). SomaFM's
`bagel-128-mp3` is a 404 and was dropped. Two gotchas worth keeping:

- **The user-agent matters.** SomaFM answers **403 to curl's own UA** on a GET while
  answering 200 to `WinampMPEG/5.09` (and to the ESP32 HTTPClient UA), so a bare
  `curl -I` reports a false failure for every SomaFM entry. HEAD also succeeds where GET
  is refused, so a HEAD-only check proves nothing.
- SomaFM's `ice1` is a cluster: it answers as Icecast 2.4 or as SHOUTcast 1.9.5 depending
  on the node, with `Connection: Close`. That is the dropped socket behind B24 — now a
  reconnect rather than a panic.

Cost of the 39 added stations: +3,048 bytes of flash (1,941,062 → 1,944,110), leaving
21,970 bytes (~21.5 KB) of headroom on `min_spiffs`.

**Kenya (12 stations added, 2026-10-03).** `stream.zeno.fm`, `stream.radiojar.com` and
the StreamGuys host behind Radio Africa / Royal Media / Mediamax were searched and every
candidate was tested with the same GET. All twelve added entries answer `audio/mpeg`
**and advertise `icy-metaint`** (`16000` on Zeno's `surfernetwork` edge, `4096`/`1024` on
the StreamGuys host), so ICY titles work on them. Three findings worth keeping:

- **Zeno.fm / RadioJar answer `302`** to a tokenised plain-http target
  (`stream-282.surfernetwork.com/<id>?zt=…`, `n0a.radiojar.com/<id>?rj-tok=…`). The ICY
  source sets `HTTPC_FORCE_FOLLOW_REDIRECTS`, so the *stable* `stream.zeno.fm/<id>` URL is
  what is stored — never the token, which expires in ~60 s.
- **Kenya's biggest stations are AAC / AAC+**, which libmad cannot decode: Citizen 106.7
  (AAC 130k), Kiss 100 (AAC+ 63k), Radio Jambo (AAC+ 64k), Homeboyz 103.5 (AAC+ 64k),
  Hot 96 (AAC+ 50k), Kameme FM / Milele FM (AAC 128k), Inooro FM (AAC 66k), plus Ramogi,
  Musyi, Mulembe, Bahari (AAC+ 49k), Wimwaro, Chamgei, Mayian and East FM on the same
  host. They are recorded as comments in the sketch so nobody re-tests them by hand.
  Supporting them would mean `AudioGeneratorAAC` — AAC-LC only, while the 50-66 kbps
  streams are almost certainly HE-AAC, which that decoder does not handle — and it would
  consume a large part of the remaining 22 KB of flash.
- Only four of the tested StreamGuys paths served MP3 at all (Classic 105 192k,
  Capital FM 128k, X FM 128k, Radio Maisha 128k), and probing `-mp3`/`.mp3`/`_mp3` path
  variants found no hidden MP3 feed for the AAC-only stations.

**UK / US (8 stations added, 2026-10-03).** Eleven requested stations were resolved and
tested; eight were added. Every added URL answers `audio/mpeg` with `icy-metaint`, and
each identity was confirmed from the stream's own `icy-name`:

| Requested | Added as | URL | `icy-name` |
|---|---|---|---|
| Capital (London) | `CAPL` | `http://media-ice.musicradio.com/CapitalMP3` | Capital London |
| Capital Xtra | `CXT` | `http://media-the.musicradio.com/CapitalXTRALondonMP3` | Capital XTRA London |
| Smooth Radio (London) | `SMTH` | `http://media-ice.musicradio.com/SmoothLondonMP3` | Smooth London |
| Premier Christian Radio | `PREM` | `http://pcr.streamguys1.com/pcrnational-64k.mp3` | pcrnational-64k-mp3 |
| Bloomberg 99.1 | `BLMB` | `http://playerservices.streamtheworld.com/api/livestream-redirect/WBBRDC.mp3` | WBBRDC |
| Rainbow Radio | `RNBW` | `http://stream.zeno.fm/wv4tseqxk8quv` | Rainbow Radio 87.5 FM |
| UTC Radio | `UTC` | `http://stream.zeno.fm/jwci6c8jb5qtv` | UTC RADIO ON LINE |
| Hits Radio USA | `GHUS` | `http://stream.radiojar.com/6pz06e8nv4zuv` | (id only) |

Three could not be added, all for the same reason — HTTPS + HLS/AAC only, with the legacy
plain-http MP3 endpoints gone:

- **BBC Radio 1Xtra** — `http://stream.live.vc.bbcmedia.co.uk/bbc_1xtra` answers `302` to
  `https://www.bbc.co.uk`, and `bbcmedia.ic.llnwd.net` refuses the connection.
- **Air1 / K216EM** — `maestro.emfcdn.com/stream_for/air1/airable/mp3` redirects to an
  HTTPS `.m3u8`, the `aac` path to an HTTPS AAC+ 64k stream, and the legacy
  `emf.streamguys1.com/air1_mp3` is a 404.
- **On Top Radio** — could not be identified at all: absent from the community database,
  and the directory pages load their player through JavaScript with no exposed URL.

Bauer's UK "Hits Radio" network fails the same way (`stream-al.planetradio.co.uk/hits.mp3`
→ 500, `stream-mz…` → 404); the added "Greatest Hits Radio USA" is an unrelated station
with a similar name. The pattern is now conclusive: **every remaining gap is TLS / HLS /
AAC, not URL hunting** — closing them needs a TLS-capable source plus an AAC decoder.

**Five entries removed by request.** SomaFM's Underground 80s, Indie Pop Rocks, Left Coast
70s, Metal Detector and Boot Liquor were added, verified, then removed from the table by
the user; their streams still verify, so restoring one is a single line. This is also why
the README's station numbering was realigned to 42 on 2026-10-03: it had been numbered
against the 47-entry list, which no longer matched the panel's positions.

### Radio switched to AAC-only (2026-10-03, applied)

Decision: link **only the Helix AAC decoder**, drop libmad MP3, and keep OTA on
`min_spiffs`. Measured with real trial links of this sketch (`esp32:esp32:esp32`):

| Decoder(s) linked | Image | vs `min_spiffs` (1,966,080 B) |
|---|---|---|
| libmad MP3 only (the previous build) | 1,944,110 B (98%) | fits, 21,970 B spare |
| libmad MP3 + Helix AAC | 2,032,474 B (103%) | 66,394 B over |
| **Helix AAC only (shipped)** | **1,925,402 B (97%)** | **fits, 40,678 B spare** |
| Helix MP3 (`AudioGeneratorMP3a`) + Helix AAC | 1,982,878 B (100%) | 16,798 B over |
| ″ with `-flto` | — | link fails (the core ships precompiled archives) |
| ″ with `-Oz` | 1,982,878 B | identical to `-Os`; the core's own flags win |

Implied decoder costs: **libmad ≈ 106 KB**, **Helix MP3 ≈ 57 KB**, **Helix AAC (SBR + PS)
≈ 88 KB** — so AAC-only is ~18 KB *smaller* than the old MP3-only build.

**What changed in the sketch**

- `AudioGeneratorMP3` → `AudioGeneratorAAC` (include, pointer type, constructor); the
  decoder member is now `radioAac`. Nothing else in the radio path moved, because
  `AudioGeneratorAAC::loop()` uses the same `ConsumeSample()` backpressure contract the
  B16 fix depends on — it re-reads a refused sample from its own output buffer instead of
  losing it.
- `RADIO_STATIONS[]` replaced with 30 AAC / AAC+ entries (below); the MP3 list and its
  spares were removed from the sketch and archived here.
- Comments updated: decoder name, ~15 KB decoder heap instead of ~30 KB, buffer sizing.

**Stations now in the firmware** (every one verified `200` + `audio/aac|aacp` or
`Content-Type: audio/aac`, checked 2026-10-03):

| # | Code | Station | Bitrate | URL |
|---|---|---|---|---|
| 1 | `CTZN` | Citizen 106.7 | AAC 130k | `http://radiocitizen-atunwadigital.streamguys1.com/radiocitizen` |
| 2 | `KISS` | Kiss 100 | AAC+ 63k | `http://kiss100fm-atunwadigital.streamguys1.com/kiss100fm` |
| 3 | `JAMB` | Radio Jambo | AAC+ 64k | `http://radiojambo-atunwadigital.streamguys1.com/radiojambo` |
| 4 | `HYBZ` | Homeboyz 103.5 | AAC+ 64k | `http://homeboyzradio-atunwadigital.streamguys1.com/homeboyzradio` |
| 5 | `HOT` | Hot 96 | AAC+ 50k | `http://hot96-atunwadigital.streamguys1.com/hot96` |
| 6 | `KAME` | Kameme FM | AAC 128k | `http://kamemefm-atunwadigital.streamguys1.com/kamemefm` |
| 7 | `MILE` | Milele FM | AAC 128k | `http://milelefm-atunwadigital.streamguys1.com/milelefm` |
| 8 | `INOO` | Inooro FM | AAC 66k | `http://inoorofm-atunwadigital.streamguys1.com/inoorofm` |
| 9 | `RAMO` | Ramogi FM | AAC 66k | `http://ramogifm-atunwadigital.streamguys1.com/ramogifm` |
| 10 | `MUSY` | Musyi FM | AAC 66k | `http://musyifm-atunwadigital.streamguys1.com/musyifm` |
| 11 | `MULE` | Mulembe FM | AAC 66k | `http://mulembefm-atunwadigital.streamguys1.com/mulembefm` |
| 12 | `BAHA` | Bahari FM | AAC+ 49k | `http://baharifm-atunwadigital.streamguys1.com/baharifm` |
| 13 | `WIMW` | Wimwaro FM | AAC 66k | `http://wimwarofm-atunwadigital.streamguys1.com/wimwarofm` |
| 14 | `CHAM` | Chamgei FM | AAC 66k | `http://chamgeifm-atunwadigital.streamguys1.com/chamgeifm` |
| 15 | `MAYI` | Mayian FM | AAC 128k | `http://mayianfm-atunwadigital.streamguys1.com/mayianfm` |
| 16 | `EAST` | East FM | AAC 64k | `http://eastfm-atunwadigital.streamguys1.com/eastfm` |
| 17 | `RPAR` | Radio Paradise | AAC 320k | `http://stream-uk1.radioparadise.com/aac-320` |
| 18 | `RPRK` | Radio Paradise Rock Mix | AAC 320k | `http://stream.radioparadise.com/rock-320` |
| 19 | `INFO` | France Info | AAC 192k | `http://icecast.radiofrance.fr/franceinfo-hifi.aac` |
| 20 | `FINT` | France Inter | AAC 192k | `http://direct.franceinter.fr/live/franceinter-hifi.aac` |
| 21 | `FCUL` | France Culture | AAC 192k | `http://icecast.radiofrance.fr/franceculture-hifi.aac` |
| 22 | `FIP` | FIP | AAC 192k | `http://icecast.radiofrance.fr/fip-hifi.aac` |
| 23 | `FJAZ` | FIP Jazz | AAC 192k | `http://icecast.radiofrance.fr/fipjazz-hifi.aac` |
| 24 | `FROC` | FIP Rock | AAC 192k | `http://icecast.radiofrance.fr/fiprock-hifi.aac` |
| 25 | `FMUS` | France Musique | AAC 192k | `http://icecast.radiofrance.fr/francemusique-hifi.aac` |
| 26 | `LBC` | LBC News UK | AAC+ 48k | `http://media-ice.musicradio.com/LBCUK` |
| 27 | `SMTH` | Smooth London | AAC+ 48k | `http://media-the.musicradio.com/SmoothLondon` |
| 28 | `CXT` | Capital Xtra | AAC+ 48k | `http://media-the.musicradio.com/CapitalXTRALondon` |
| 29 | `RMF` | RMF FM (Poland) | AAC+ 48k | `http://195.150.20.9/RMFFM48` |
| 30 | `RRA` | Radio Romania Actualitati | AAC+ 128k | `http://89.238.227.6:8006/;` |

Verified AAC spares, commented in the sketch: Caracol Radio (CO, AAC+ 32k), Kossuth
Rádió (HU, AAC+ 96k), Czech Country Radio (AAC), Europa FM (RO, AAC+ 64k), Radio Record
Russian Mix (AAC+).

**Things to know**

- **AAC-LC and HE-AAC (SBR) both decode.** `libhelix-aac` ships the whole SBR family, and
  the generator takes `fi.sampRateOut`, so an AAC+ stream plays at the upsampled rate
  instead of half-rate.
- **MP3 no longer plays at all.** An MP3 URL in the table behaves like a dead station —
  `noSt` after `RADIO_FAIL_LIMIT` failed opens. Reverting means libmad back, i.e.
  `huge_app` (no OTA) or a 16 MB module (`app3M_fat9M_16MB`).
- **BBC 1Xtra and Air1 remain impossible**: HTTPS + HLS, not a codec problem.
- **The UK Global stations lost bitrate** where they survive at all: their AAC feeds are
  48 kbps (Smooth London, Capital Xtra) against the 128 kbps MP3 they had. Capital London
  has no plain-http AAC path at all, so it is gone from the list.
- **RAM is not the constraint**: the Helix decoder allocates ~10-20 KB on the first frame
  plus the generator's 1.6 KB + 4 KB buffers, against a ~90 KB largest free block.

**Archived: the previous 42-station MP3 table.** Names, codes and URLs are kept here so
the switch can be reverted by restoring the libmad build and pasting these back:

| Code | Station | URL |
|---|---|---|
| `GROV` | Groove Salad | `http://ice1.somafm.com/groovesalad-128-mp3` |
| `INFO` | France Info | `http://icecast.radiofrance.fr/franceinfo-midfi.mp3` |
| `KEXP` | KEXP | `http://kexp.streamguys1.com/kexp128.mp3` |
| `RPAR` | Radio Paradise | `http://stream.radioparadise.com/mp3-128` |
| `FIP` | FIP | `http://icecast.radiofrance.fr/fip-midfi.mp3` |
| `FJAZ` | FIP Jazz | `http://icecast.radiofrance.fr/fipjazz-midfi.mp3` |
| `FROC` | FIP Rock | `http://icecast.radiofrance.fr/fiprock-midfi.mp3` |
| `DRON` | Drone Zone | `http://ice1.somafm.com/dronezone-128-mp3` |
| `LUSH` | Lush | `http://ice1.somafm.com/lush-128-mp3` |
| `DEEP` | Deep Space One | `http://ice1.somafm.com/deepspaceone-128-mp3` |
| `SPY` | Secret Agent | `http://ice1.somafm.com/secretagent-128-mp3` |
| `ILLI` | Illinois Street Lounge | `http://ice1.somafm.com/illstreet-128-mp3` |
| `BEAT` | Beat Blender | `http://ice1.somafm.com/beatblender-128-mp3` |
| `CLIQ` | Cliqhop IDM | `http://ice1.somafm.com/cliqhop-128-mp3` |
| `TRIP` | The Trip | `http://ice1.somafm.com/thetrip-128-mp3` |
| `SOUL` | Seven Inch Soul | `http://ice1.somafm.com/7soul-128-mp3` |
| `REGG` | Heavyweight Reggae | `http://ice1.somafm.com/reggae-128-mp3` |
| `SONI` | Sonic Universe | `http://ice1.somafm.com/sonicuniverse-128-mp3` |
| `FMUS` | France Musique | `http://icecast.radiofrance.fr/francemusique-midfi.mp3` |
| `NPO4` | NPO Radio 4 | `http://icecast.omroep.nl/radio4-bb-mp3` |
| `FINT` | France Inter | `http://icecast.radiofrance.fr/franceinter-midfi.mp3` |
| `MOUV` | Mouv' | `http://icecast.radiofrance.fr/mouv-midfi.mp3` |
| `KBC` | KBC Radio Taifa | `http://stream.zeno.fm/ud2u96xst5quv` |
| `NATN` | Nation FM | `http://stream.radiojar.com/3by7s8eg65quv` |
| `CLAS` | Classic 105 | `http://classic105-atunwadigital.streamguys1.com/classic105` |
| `CAPT` | Capital FM | `http://capitalfm-atunwadigital.streamguys1.com/capitalfm` |
| `XFM` | X FM | `http://xfm-atunwadigital.streamguys1.com/xfm` |
| `MAIS` | Radio Maisha | `http://radiomaisha-atunwadigital.streamguys1.com/radiomaisha` |
| `GHET` | Ghetto Radio | `http://stream.zeno.fm/cs4q33arb2zuv` |
| `JUJA` | Juja FM | `http://stream.zeno.fm/5w8y7wcf9x8uv` |
| `KAYA` | Radio Kaya | `http://usa9-vn.mixstream.net:8084/;` |
| `WAUM` | Radio Waumini | `http://stream.zeno.fm/gvk894g072quv` |
| `HEVN` | Heaven FM | `http://stream.zeno.fm/eequgfw72hhvv` |
| `RASS` | Rasstyle Kenya | `http://stream.zeno.fm/gf58b0pt5x8uv` |
| `CAPL` | Capital London | `http://media-ice.musicradio.com/CapitalMP3` |
| `CXT` | Capital Xtra | `http://media-the.musicradio.com/CapitalXTRALondonMP3` |
| `SMTH` | Smooth London | `http://media-ice.musicradio.com/SmoothLondonMP3` |
| `PREM` | Premier Christian Radio | `http://pcr.streamguys1.com/pcrnational-64k.mp3` |
| `BLMB` | Bloomberg 99.1 | `http://playerservices.streamtheworld.com/api/livestream-redirect/WBBRDC.mp3` |
| `RNBW` | Rainbow Radio | `http://stream.zeno.fm/wv4tseqxk8quv` |
| `UTC` | UTC Radio | `http://stream.zeno.fm/jwci6c8jb5qtv` |
| `GHUS` | Greatest Hits Radio USA | `http://stream.radiojar.com/6pz06e8nv4zuv` |

Plus the 17 MP3 spares that were commented in the sketch (verified `200` +
`audio/mpeg`, all still live): FIP Groove `http://icecast.radiofrance.fr/fipgroove-midfi.mp3`,
FIP Monde `…/fipworld-midfi.mp3`, FIP Reggae `…/fipreggae-midfi.mp3`, France Culture
`…/franceculture-midfi.mp3`, NPO Radio 1/2/5 `http://icecast.omroep.nl/radio{1,2,5}-bb-mp3`,
NPO 3FM `…/3fm-bb-mp3`, Suburbs of Goa `http://ice1.somafm.com/suburbsofgoa-128-mp3`,
Synphaera `…/synphaera-128-mp3`, ThistleRadio `…/thistle-128-mp3`, Vaporwaves
`…/vaporwaves-128-mp3`, Fluid `…/fluid-128-mp3`, Folk Forward `…/folkfwd-128-mp3`, Covers
`…/covers-128-mp3`, PopTron `…/poptron-128-mp3`, DEF CON Radio `…/defcon-128-mp3`.

> **Status of B26/B27: applied, then reverted by request (2026-10-03).** The sequence was
> B25 (decoder before buffer, 16 KB buffer) → B26 (8 KB buffer, `nothrow` guards, 24 KB
> headroom gate, periodic heap log) → B27 (reserve the decoder's ~83 KB block before WiFi
> starts and hand it to `AudioGeneratorAAC(block, size)`). The user asked to go back to the
> B25 shape — the build in which audio was heard — so B26's behavioural changes and all of
> B27 are **not** in the firmware now: the connect path is source → decoder → 16 KB buffer
> with the plain (non-preallocated) constructor and the `ESP.getMaxAllocHeap()` guard. The
> `nothrow` + nullptr checks were **kept**, because they only convert a failed allocation
> into a failed station instead of an `abort()`/reboot. The analysis below is retained
> because it documents *why* the AAC decoder is marginal on this board: B27's root cause
> (the `MALLOC_CAP_INTERNAL` metric trap and the ~83 KB contiguous requirement) is still
> the reason the radio is unstable, and it is what a PSRAM module or an SBR-less build
> would fix.

### B39 — Radio "now playing" never appeared: repeats were mistaken for changes (2026-10-04)

Reported: while a station plays, the panel shows no metadata.

Cause, and it is the second half of B29 item 3: an ICY stream re-sends the **same**
`StreamTitle` every `icy-metaint` bytes — once or twice a second — so "metadata arrived" is
not the same as "the track changed". B29 stopped metadata from waking the panel (to fix "the
display stays on in radio"), and the scroll is additionally gated on `!isSleeping`, so with
the panel asleep 5 s after the last key press every radio title was copied into the buffer and
then dropped. The two reports were two halves of one confusion.

Fix — the panel now acts only on a real change:

- the incoming title is compared with the last one acted on, and identical repeats do nothing
  at all (no wake, no repaint, no log);
- a **changed** title wakes the panel for both sources and scrolls 2 s later, so radio gets a
  "now playing" banner on every track change, exactly like Bluetooth;
- radio wakes are rate-limited to one per `RADIO_METADATA_WAKE_MIN_MS` (20 s), because some
  stations cycle two or three strings, which would otherwise keep the panel lit just as the
  raw repeats did;
- between changes the panel still sleeps (`DISPLAY_SLEEP_TIMEOUT` after the last activity), and
  `checkDisplaySleep()` bails out while a scroll owns the panel, so a long title cannot be cut
  off mid-scroll.

### B38 — The panel showed "0dB" at full volume after the +3 dB change (2026-10-04)

`prepareVolumeUnitSegments()` derived its dB label as `volIndex - MAX_VOLUME`, i.e. it assumed
the taper ended at unity. That was true until the table moved to +3 dB at the top (B37), after
which full volume still read "0dB" — and every other step was labelled 3 dB lower than it now
plays.

The label is now `volIndex - GAIN_UNITY_STEP` (57), the same constant the gain table's comment
names, so the panel and the table cannot drift apart again. Positive values render with a real
"+" glyph (`SEG_PLUS` = middle bar + middle stem) — without it "+3dB" would have been drawn as
"-3dB", which is worse than showing nothing at all.

The scale now reads: step 0 mute (labelled as the bottom of the taper), step 57 "0dB", step 60
"+3dB".

### B37 — Gain table moved to +3 dB at maximum (2026-10-04)

Requested: "+3 dB headroom, i.e. max volume will be up to +3 dB".

The taper was `gain(n) = 10^((n - 60) / 20)` — 61 steps of 1 dB, mute at step 0, unity at the
top of the range. It is now `10^((n - 57) / 20)`: step 57 is unity and steps 58-60 are
+1/+2/+3 dB, so the largest gain the DSP can be asked for is +3 dB (1.412538, i.e. Q5.23
11,849,228 — comfortably inside the 5.23 format's ±16 range). `floatToFixedPoint()` scales
without clamping, so nothing else needed changing.

Two consequences, both inherent to keeping 61 steps of 1 dB:

- **Every step is 3 dB louder than before at the same volume number**, so a stored volume of
  40 arrives 3 dB up; the taper shape is unchanged.
- **The channel trims are read from this same table**, so they also gain 3 dB at a given
  step: master at +3 dB *plus* a trim at +3 dB is up to +6 dB through the DSP. That is the
  headroom that was asked for, but it is the point where a hot source can clip — capping the
  trims at unity would be a separate change if it turns out to matter.

### B36 — Amplifier STB is now driven HIGH instead of floated (2026-10-04)

`setAmpStandby(false)` used to release the amplifier by switching the STB pin back to an
input and relying on the board's pull-up:

```cpp
pinMode(AMP_STANDBY_PIN, INPUT);  // high-Z: external pull-up = normal operation
```

The reasoning was that "unconnected = normal" is what the amplifier datasheet guarantees, and
that the board might pull STB to a rail other than 3.3 V. In practice a floating STB is not
deterministic — it can sit in the undefined region, holding the amplifier muted or letting it
oscillate — so both levels are now driven explicitly:

```cpp
pinMode(AMP_STANDBY_PIN, OUTPUT);
digitalWrite(AMP_STANDBY_PIN, standby ? LOW : HIGH);
```

The old caveat still applies in reverse and is worth remembering if the amplifier ever
misbehaves: the LOW drive already assumed a 3.3 V-referenced STB, and the HIGH drive makes
that assumption load-bearing rather than incidental. Boot still calls `setAmpStandby(true)`
first, so the amplifier is driven muted from the first instruction and only released once the
boot chain hands over.

### B35 — Review of 2026-10-04, items 1-10: what was done, what was deferred

**Implemented now**

- **#5 Radio failure reasons.** `RadioFailReason` (wifi / station / decoder / memory / stall)
  is recorded at every failure site, named in the log, and rendered on the panel once
  `RADIO_FAIL_LIMIT` is reached: `noFI`, `noSt`, `AAC `, `MEM `, `STAL` instead of one
  catch-all `noSt`. That distinction matters here because the two likeliest causes on this
  board — a dead station and an exhausted heap — were previously indistinguishable.
- **#7 DSP apply is atomic.** `applySoundModeToDspChecked()` verifies every write, aborts on
  the first refusal and reports it, so a mid-sequence I2C drop can no longer leave the mux of
  one mode with the trims of another. `restoreDSPState()` now writes routing and trims first
  and the master volume **last**, so the gain that unmutes the path is only written once the
  mode is actually in place.
- **#9 Serial `info` page.** Extended to build date/time and sketch/flash usage, config
  version, chip model/revision/cores/CPU MHz/flash size/uptime, heap (`free`, `minFree` and —
  the number that actually matters — `largest8bit`), source state, Bluetooth (connected or
  not, name, codec, rate, peer), radio and DSP lines.
- **#10 Config versioning.** `PREF_CONFIG_VERSION` + `CURRENT_CONFIG_VERSION`, checked by
  `ensureSettingsVersion()` after `loadSettings()`: a mismatch is logged, a fresh NVS is
  called out, and the version is stamped back. `CURRENT_CONFIG_VERSION` starts at 1 because
  this is the first layout that records itself; the migration hook is where a future bump
  goes.
- **#4 Log levels.** `LOG_LEVEL` (0 silent / 1 faults / 2 state changes / 3 chatty) with
  `LOG_ERROR`/`LOG_INFO`/`LOG_DEBUG`, replacing the unconditional `Serial` calls on the
  noisiest routine paths: radio streaming and browsing, radio info, metadata titles, display
  sleep/wake. Faults and one-shot diagnostics deliberately stay on plain `Serial`.
  `DBG_PRINT`/`DEBUG_SERIAL` remain as the ad-hoc tier; folding them into `LOG_DEBUG` is a
  mechanical follow-up.

**Deferred, with reasons**

- **#1 PCM ring buffer between the A2DP callback and I2S.** Agreed in principle and agreed it
  is Phase 2. `A2DPOutputAdapter::write()` currently reports `len` even when the I2S write was
  short — a deliberate choice, because a short return can wedge the Bluetooth library — so
  samples are dropped rather than the stack stalling; the counter (`I2S: %lu short write(s)`)
  makes it visible. A ring buffer would decouple the two rates and cut drops, but it is a
  real architectural change to the audio path and deserves its own round.
- **#2 I2S recovery as a state machine.** The 200 ms settle is real, but it only runs while
  I2S is *already* broken (no audio) and at most every `RETRY_INTERVAL`, so nothing audible
  is lost to it. Worth doing when the audio path is next opened up (it pairs naturally with
  #1).
- **#3 Dirty-category settings writes.** Not urgent and the wear argument is weaker than it
  looks: saves are debounced 2 s and NVS is wear-levelled across the partition. Kept on the
  list as a cleanliness item.
- **#6 Watchdog strategy.** Already the design: the WDT is the last-resort net, not the
  mechanism that makes blocking safe. The long operations remove it explicitly —
  `radioConnectStation()` deletes and re-arms it around the HTTP open, `ArduinoOTA.onStart()`
  removes it for the transfer — and the open is now bounded by the 2.5 s library connect
  timeout (B28/B29) instead of relying on the WDT to fire.
- **#8 Base + trim sound modes.** `PRESET_TRIM_USER` already gives the base+trim behaviour for
  the four channel trims (`{MODE_MOVIE, …, 60, 60, 60, 50}` only overrides where the preset is
  not `USER`). Whether a preset trims *relative to* the user's value or *replaces* it is a
  product decision the owner previously asked to leave alone; it needs a decision before code.

### B34 — Entering radio never showed "RADIO" (2026-10-04) — fixed

Reported: switching the source to RADIO gave a blank panel and then the station code.

**Cause:** `restoreSourceAudioPath(MODE_RADIO)` painted the 4-character `RADIO_SHORT`
("RAD ") **once** with `updateDisplay()`, and `handleAllDisplays()` then repainted its own
content for that state — `DISPLAY_RADIO`, the connecting blink, whose off phase is blank — on
the very next `DISPLAY_REFRESH_INTERVAL`, i.e. 100 ms later. The name was therefore on screen
for at most one refresh, which reads exactly as "blank, then the station code". AUX does not
suffer from this because it holds its name for `AUX_DISPLAY_DURATION` (2 s) through the
dedicated `handleAUXDisplay()` timer path.

**Fix:** the radio branch now scrolls the full word with the same `BOOT_RADIO` segment array
the boot chain uses (`startScrollText(BOOT_RADIO, FRAMES(BOOT_RADIO), SCROLL_DELAY_FAST)`), so
the ticker owns the panel for ~1.8 s and then hands it to the code blink while the stream
opens, and to the volume display once audio flows. `RADIO_SHORT` had no other user and was
removed. Leaving UPDATE mode into radio goes through the same path, so that case is fixed
too.

### B33 — Three refinements from a review (2026-10-04)

**1. The Radio → Bluetooth restart is now optional, and documented honestly.**
`radioBtMemFreed` really does make *any* later switch into Bluetooth restart the board — a
reboot is the only way to get the controller memory back, and the path through AUX does not
avoid it, it only delays it. That is now stated that way in the README rather than as
"only Radio → Bluetooth reboots". A `RADIO_RELEASE_BT_MEMORY` switch (default 1 = today's
behaviour) lets the memory be kept instead: `a2dp_sink->end(false)` and `radioBtMemFreed`
stays false, so no mode change ever restarts — at the cost of the decoder's ~83 KB no longer
fitting, which shows up as `noSt` rather than a crash because of the existing allocation
guards.

**2. `millis() - 4500` replaced by shared constants.**
Both sides of that trick now derive from one value:

```cpp
#define RADIO_REOPEN_DELAY_MS 5000
#define RADIO_REOPEN_FAST_TRACK_MS (RADIO_REOPEN_DELAY_MS - 500)
```

used by the `RADIO_CONNECTING` timeout and by the decoder-stopped fast-track, so changing the
reopen delay cannot leave the fast-track pointing past it. (The second copy of the literal
disappeared when `radioChangeStation()` became the browse path.)

**3. `checkI2CConnection()` cannot detect a blanked DSP — reverted, deliberately.**
The check is an address ACK: it proves the ADAU1401 is alive, not that its parameter RAM
survived a brownout, and this driver is write-only (no `requestFrom` anywhere), so there is no
register to read back and compare.

A `serviceDspRefresh()` that re-pushed the whole DSP state every 60 s was implemented and then
**removed at the owner's request: re-writing the mux/gain parameters audibly clicks on this
hardware**. Nothing periodic touches the DSP now. The state is re-pushed only when it is
genuinely lost — after a real bus failure (`recoverI2C()` → `restoreDSPState()`), at boot, and
on an explicit source/sound-mode change. The remaining gap is therefore unchanged and
documented in the README: if a brownout clears the ADAU1401 while its I2C keeps answering, the
panel and the health checks will both look healthy. Closing it properly needs a readable
register exported by the SigmaStudio design (a verification, not a blind re-write); the
`dsp:` line of the serial `info` command still reports `i2c`/`i2s` state and retry counters.

### B32 — Three usability features (2026-10-04)

**1. Radio stream info banner (`showRadioInfo()`).** The radio counterpart of
`showCodecInfo()`: it scrolls `<code> <codec/bitrate> <live sample rate>`, e.g.
`CAPL AAC+ 48K 44.1K`, through the same banner machinery (`codecInfoSegments` →
`startScrollText`). Codec and bitrate come from a new `info` field on every `RadioStation`
entry (the measured values from the README table); the sample rate is read live from
`currentSampleRate`, so an AAC+ station shows its SBR-doubled rate. It fires once when a
station reaches `RADIO_STREAMING` — mirroring the Bluetooth codec readout on connect — and on
demand with PLAY/PAUSE in radio mode, which previously did nothing. `DisplayState::
codecInfoSegments` grew 16 → 32 entries to fit the longer text.

**2. Serial `info` now reports the radio state.** A second line:

```
radio: streaming stn=20/28 Z100 AAC+ 48K fails=0 rate=48000 wifi=3 rssi=-52 ip=192.168.1.179
```

state name, station index/total, code, codec/bitrate, consecutive open failures, the rate the
decoder settled on, WiFi status, RSSI and IP. That answers "why is this station silent"
without a logic analyser: `noFi` is a dead link, a climbing `fails=` a station that refuses to
open, and `rate=` what was actually negotiated.

**3. Station browse (hold NEXT/PREV).** `radioChangeStation()` no longer opens anything: it
arms a browse (`radioScanActive`) and steps the code. While browsing, `updateRadio()` only
feeds the still-playing stream and waits for the key to go quiet for `RADIO_SCAN_SETTLE_MS`
(700 ms), then opens the station under the code. Holding NEXT/PREV therefore walks all 28
entries at roughly nine codes per second with **no** HTTP opens and no ~83 KB decoder
allocations — the expensive part of a station change — and the current station keeps playing
while you look. A single tap behaves as before, just ~0.7 s later. The flag is cleared in
`stopRadio()`.

Flash is now at 98% of `min_spiffs` (1,928,134 B, 37,946 B spare), so the next feature of any
size needs either a bigger partition or OTA dropped.

### B31 — Two defects from an external review (2026-10-04) — both fixed

**1. Unchecked `AudioFileSourceBuffer` allocation (robustness, not a live crash).**
`radioConnectStationBlocking()` created the stream buffer with `new (std::nothrow)` and
handed it straight to `radioAac->begin(radioBuf, &radioOut)`. Verified: the installed
ESP8266Audio **2.4.1 does** reject a null source (`AudioGeneratorAAC.cpp:200`,
`if (!source) return false;`), so this could not dereference null today — but the failure
would have been reported as "decoder start failed", hiding the real cause, and it depended
on a library internal that a future version could drop (after that check comes
`file = source; file->isOpen()`, an immediate null dereference). Now checked explicitly:

```cpp
if (radioBuf == nullptr) {
  Serial.println(F("Radio: could not allocate the stream buffer"));
  radioFailCount++;
  radioCloseStream();
  return;
}
```

Worth knowing for the next person: a failed **ring** allocation inside
`AudioFileSourceBuffer` does *not* produce a nullptr — that constructor logs "Unable to
allocate AudioFileSourceBuffer::buffer[]" and degrades to unbuffered pass-through, so the
station still plays. `nullptr` only happens if `operator new` itself fails.

**2. Divide-by-zero in the OTA progress callback — reachable.**
`ArduinoOTA.onProgress()` computed `progress * 100 / total` with no guard. On this core the
callback really can arrive with `total == 0`: `ArduinoOTA.cpp:365` calls
`_progress_callback(0, _size)` when the transfer starts, and `_size` is only filled in from
the `Content-Length` header, so an early call passes 0. An integer division by zero on the
ESP32 is a panic — i.e. a reset at the start of an OTA update. Guarded, with a 64-bit cast
so `progress * 100` cannot overflow on a large image either:

```cpp
if (total == 0) {
  return;
}
uint8_t pct = (uint8_t)((uint64_t)progress * 100 / total);
```

Swept the sketch for other variable divisors: none unguarded (`FRAMES(x)` and
`NUM_RADIO_STATIONS` are `sizeof` ratios, the fade-out divides by the constant
`FADE_OUT_STEPS`); the only other division on the hot path is inside the library
(`fi.outputSamps / lastChannels`), where `lastChannels` is always 1 or 2.

### B30 — Station check 2026-10-04: nine added, six groups rejected (with reasons)

Method: fetch each candidate with a player user-agent and `Icy-MetaData: 1`, parse the first
frames (ADTS profile, core sample rate, frame length → bitrate) and read the server's own
`icy-name` to prove the stream really is the station asked for. The identity check matters
for iHeart, where streams are addressed by a numeric id and a wrong id would silently add a
different station.

**Added — all plain `http://`, all ADTS AAC, all 47-48 kbps HE-AAC:**

| Station | URL | `icy-name` seen |
|---|---|---|
| Z100 (WHTZ) | `http://stream.revma.ihrhls.com/zc1469` | z100 |
| KIIS-FM 102.7 | `http://stream.revma.ihrhls.com/zc185` | 102.7 KIIS-FM Los Angeles |
| 104.3 MYfm (KBIG) | `http://stream.revma.ihrhls.com/zc173` | KBIG-FM ZC Main |
| 106.7 Lite FM (WLTW) | `http://stream.revma.ihrhls.com/zc1477` | 106.7 Lite fm |
| KFI AM 640 | `http://stream.revma.ihrhls.com/zc177` | KFI |
| Capital London | `http://media-ice.musicradio.com/Capital` | Capital London |
| Heart London | `http://media-ice.musicradio.com/HeartLondon` | Heart London |
| Classic FM | `http://media-ice.musicradio.com/ClassicFM` | Classic FM |
| Radio X London | `http://media-ice.musicradio.com/RadioXLondon` | Radio X London |

iHeart serves **AAC on the bare path** and MP3 at the same id with `.mp3` appended, so the
usable form is `/zc<id>`; `<id>` is the `stationId` column of the iHeart station dataset
(1469 Z100, 185 KIIS-FM, 173 KBIG, 1477 WLTW, 177 KFI — the first two were confirmed
independently by the streams themselves). `RadioX` on its own is a 404; the London mount is
the one that exists.

**Rejected:**

| Station | Evidence |
|---|---|
| BBC Radio 1 / 2 / 4 / BBC London | `stream.live.vc.bbcmedia.co.uk/...` → 302 to `https://www.bbc.co.uk/`; the real feeds are HLS |
| KISS London, Magic 105.4 | Bauer: `stream-mz`/`stream-al.planetradio.co.uk` mounts 404/500, sharp-stream edge 404 |
| Rinse FM | `http://rinse.fm/stream` → 308 to HTTPS |
| WFAN, 1010 WINS / WINS-FM | Audacy: `live.amperwave.net/direct/audacy-…-imc` returns 503/404 — direct streams withdrawn |
| Capital XTRA | already in the table as `CXT` |
| NRG Radio Kenya | no plain-HTTP mount found: Atunwa StreamGuys name variants all 404, `*.radioca.st` names do not resolve, and the directory sites resolve the stream in JavaScript behind a login |

Everything rejected fails for one of two structural reasons that no codec change fixes:
**TLS** (`AudioFileSourceICYStream` speaks plain http only) or **HLS** (needs a demuxer).
The firmware now carries 28 stations.

### B29 — Five reported UI/robustness defects (2026-10-03) — all fixed

**1. The panel lit "NOFI" instead of "noFI".**
`NO_WIFI_SEGS` was built from `SEG_N`/`SEG_O`, which are capital glyphs, and
`SEG_F_CUST`/`SEG_I_CUST` are a capital F and a serif capital I — so the label rendered in
caps. Added lowercase `SEG_n`/`SEG_o` in the same lower-half style as the existing
`SEG_h`/`SEG_b`/`SEG_d`; the label is now `{SEG_n, SEG_o, SEG_F_CUST, SEG_I_CUST}` = "noFI".
`NO_STATION_SEGS` was changed identically ("NOST" → "noSt") so the two status labels match —
trivial to revert if only noFI was wanted.

**2. A WiFi drop in radio reset the board instead of showing noFI.**
Two causes, both fixed:
- `updateRadio()` fed the decoder regardless of the link. When the AP vanished the read
  failed, the decoder stopped, and the state machine fell into a reconnect loop. It now
  tests `WiFi.status()` **before** touching the decoder: the stream is closed, the state
  becomes `RADIO_WIFI_FAILED` (rendered as noFI by `handleAllDisplays()`) and it only
  retries every `RADIO_RETRY_MS`.
- `radioWifiBegin()` ran on every retry and power-cycled the radio
  (`WiFi.mode(WIFI_STA)` + `WiFi.begin()`, with a `WiFi.disconnect(true)` in the timeout
  branch). Repeated stop/start cycles of the WiFi stack are what make it assert on this
  core. It now brings STA up once and only restarts the association, and the timeout branch
  leaves the radio on.

**3. The display stayed lit during radio playback — and the first fix of it broke Bluetooth titles.**
The shared metadata path called `wakeDisplay()` for every incoming title. A stream sends an
ICY title every few seconds, so `lastActivityTime` was refreshed forever and
`checkDisplaySleep()` never fired. The first attempt removed the wake outright and gated the
scroll on `!displayState.isSleeping`, which also stopped **Bluetooth** titles from ever
appearing: with AVRCP the panel sleeps 5 s after the last key press, so the title was copied
into the buffer and then dropped because the panel was asleep, and nothing woke it. The rule
is now source-aware:

- **Bluetooth:** metadata wakes the panel. AVRCP titles arrive on track changes, which is
  exactly when the user wants to see them; the panel then sleeps again 5 s later.
- **Radio:** metadata never wakes it. ICY titles arrive every few seconds, so waking on them
  kept the panel lit for as long as the station played.

Both sources still paint the title whenever the panel is already awake.

**4. Key presses had to wait for animations to finish — system-wide, not just radio.**
Two separate mechanisms:
- **General (the one that was reported as "the whole system"):** `handleIRCommands()` calls
  `finishBoot()` when a key arrives during the boot chain, and `finishBoot()` set
  `bootPhase = BOOT_PHASE_NONE` **without cancelling the in-flight boot scroll**. The
  running scroll — HELLO, then the source-label ticker, up to ~5 s of chain — kept
  repainting over whatever the key had just put on the panel, so presses looked ignored
  until the animation finished. It happened in every mode because the boot chain is
  mode-independent. Fixed by calling `stopAllAnimations()` in `finishBoot()`.
- **Radio only:** `radioChangeStation()` called `radioConnectStation()` from inside the IR
  handler, and that function releases the task watchdog around the HTTP open, so the
  station-code blink froze mid-blink and further presses did nothing until it returned (up
  to the 5 s HTTPClient connect timeout). Now `radioChangeStation()` only closes the old
  stream and re-arms `RADIO_CONNECTING` (the state machine opens on a later pass, so the key
  handler returns immediately), and both library sources set `http.setConnectTimeout(2500)`
  (patch 3) to bound the stall. The open still blocks the loop for its duration
  (~0.1-2.5 s); removing that entirely means running it on its own task.

**Diagnostic left in place** (remove once confirmed): `loop()` logs any pass longer than
150 ms, or `updateRadio()` longer than 100 ms, or the settings save longer than 60 ms, as

```
Loop: pass=…ms (radio=… save=…) mode=… ui=… anim=… heap=…
```

which distinguishes "the loop was blocked" from "the command was ignored" and names the
phase. Other system-wide stalls this would reveal: the settings flash commit (fires 2 s
after any change, tens of ms of flash erase while both cores stall) and the WiFi/Bluetooth
bring-up that happens on a mode change.

**5. Leaving radio rebooted the system.**
Not a crash: `startBluetoothSink()` restarts the board on purpose whenever
`radioBtMemFreed` is set, because `a2dp_sink->end(true)` hands the Bluetooth controller
memory to the AAC decoder and that release cannot be undone at runtime. The source cycle was
BT → AUX → RADIO → BT, so the only way out of radio was *through* Bluetooth and always hit
that restart. The cycle is now **BT → RADIO → AUX → BT**: leaving radio lands on AUX (no
reboot) and the restart happens only when Bluetooth is actually selected. Known trade-off:
keeping the Bluetooth memory instead would remove the restart but take roughly 35 KB away
from the decoder, which is already the tightest resource on this board.

### B28 — P0 · HE-AAC (AAC+) stations corrupted the heap: the AAC output buffer was half the size Helix writes — patched

**Reported by the user:** after removing a group of stations the radio became stable, with
no idea why ("I don't know if it was the sample rate or something else").

**It was not the sample rate.** Every retained station and several removed ones share
44.1 kHz and 48 kHz, so the rate does not separate them. Two different faults did:

#### Fault 1 — HE-AAC (SBR) overflowed the decoder's PCM buffer (the crash driver)

`AudioGeneratorAAC.cpp:34` in the installed **ESP8266Audio 2.4.1**:

```cpp
outSample = (int16_t*)malloc(1024 * 2 * sizeof(uint16_t));   // 4,096 bytes
```

Helix `aacdec.c:186`:

```c
aacFrameInfo->outputSamps = aacDecInfo->nChans * AAC_MAX_NSAMPS * (aacDecInfo->sbrEnabled ? 2 : 1);
```

`AAC_MAX_NSAMPS` is 1024, so for stereo:

| Stream | Helix writes | Buffer | Result |
|---|---|---|---|
| AAC-**LC** | 2 × 1024 = 2048 int16 = 4,096 B | 4,096 B | exact fit |
| HE-AAC (**SBR**) | 2 × 1024 × 2 = 4096 int16 = **8,192 B** | 4,096 B | **4 KB overflow every frame** |

The generator then also *read* 8,192 bytes out of the same 4,096-byte allocation
(`outSample[curSample * 2 + 1]`, `curSample` up to 2047). Silent heap corruption, per SBR
frame — hence intermittent break-up followed by a reset. Upstream master already fixed
exactly this (`outSampleLen = 2048 * 2; // SBR enabled` on non-ESP8266); 2.4.1 predates the
split.

**Measured from the streams** (ADTS core rate + profile, cross-checked against the server's
`ice-audio-info` — `ice-samplerate=44100` with a 22,050 Hz core *is* SBR):

| Station | Core / profile | Advertised | SBR |
|---|---|---|---|
| all 15 retained Kenyan stations | 44.1/48 kHz, LC | — | no |
| LBC / Smooth / Capital Xtra | 22,050, LC | 44,100 | **yes** |
| Bahari FM, Radio Romania | 24,000 / 22,050, `aacp` | — | **yes** |
| RMF FM (retained) | 22,050, `aacp` | — | **yes** |

So the retained list happened to be *exclusively* AAC-LC (4,096 B exact fit), and every
station that overflowed was in the removed group — plus **RMF FM**, which had been retained.

**Fix applied** (`AudioGeneratorAAC.h` + `.cpp`, three sites, matching upstream):

```cpp
#ifdef ESP8266
    const int outSampleLen = 1024 * 2;  // SBR disabled
#else
    const int outSampleLen = 2048 * 2;  // SBR enabled
#endif
```

used by `malloc`, the preallocated carve and the `begin()` memset. Cost: **+4 KB heap per
decoder**. Re-apply after any library update — 2.4.1 will silently restore the bug.

#### Fault 2 — the 192/320 kbps LC feeds starve the 16 KB stream buffer

Radio France's 192 kbps feeds and Radio Paradise's 320 kbps AAC are plain LC (no overflow),
but they need 24-40 KB/s, i.e. 0.67 s and 0.4 s of buffer. When the ring runs dry,
`FillBufferWithValidFrame()` returns false, `AudioGeneratorAAC::loop()` sets
`running = false`, and the sketch treats that as a dead decoder and re-opens the stream —
allocating the ~83 KB decoder each cycle. Those nine feeds are therefore still absent from
the table; fixing them needs a larger buffer than this board's heap allows.

**Stations brought back** (the SBR group): Bahari FM, LBC News UK, Smooth London,
Capital Xtra, Radio Romania — 21 entries in total, RMF FM moved into that group.

### B27 — P0 · The AAC decoder needs ~83 KB and cannot get it once WiFi is up — fixed by reserving the block before WiFi starts

**The two facts that explain every failed attempt so far**

1. **The decoder's real footprint** (read from the structs, and confirmed by the measured
   108 KB the radio path consumed):
   | Helix allocation | Size |
   |---|---|
   | `PSInfoBase` (`coef[2][1024]` + `sbrWorkBuf[2][1024]` + `overlap[2][1024]` = 24 KB of arrays, plus ADTS/ADIF headers, PCE, data/fill buffers) | **~26 KB** |
   | `PSInfoSBR` (`sbr.c:108`, one malloc) | **50,788 B** |
   | `buff` 1,600 + `outSample` 4,096 + `AACDecInfo` | **~5.8 KB** |
   | **total, allocated in the constructor** | **~83 KB** |

2. **The metric trap**: `EspClass::getMaxAllocHeap()` and `getFreeHeap()` are
   `heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)` / `..._free_size(MALLOC_CAP_INTERNAL)`
   (`cores/esp32/Esp.cpp`). `MALLOC_CAP_INTERNAL` **includes 32-bit-only IRAM**, which plain
   `malloc()` can never be handed. That is why the log showed
   `heap=149008 max block=69620` immediately followed by
   `OOM in SBR, can't allocate 50788 bytes`: the reported "largest block" was not in the
   pool `malloc` uses. The B25 guard was built on that number and therefore waved the
   allocation through.

**Fix (applied)**

- `reserveAacDecoderMemory()` runs in `startRadio()` **before `radioWifiBegin()`** — the only
  moment when the A2DP controller memory has just been released and WiFi has not yet
  fragmented the 8-bit pool. It tries 90 / 84 / 76 / 68 / 60 KB with
  `heap_caps_malloc(size, MALLOC_CAP_8BIT)` and logs each attempt with the *8-bit* free and
  largest-block figures.
- The decoder is then built as `AudioGeneratorAAC(block, size)`, i.e.
  `AACInitDecoderPre`/`InitSBRPre`, which carve `AACDecInfo` + `PSInfoBase` + `PSInfoSBR` out
  of that block with pointer arithmetic — **no allocation inside the decoder can fail
  afterwards**, however fragmented the heap becomes.
- The block is held for the whole radio session (reconnects re-carve from it) and freed in
  `stopRadio()`.
- Radio-path logs now report the **8-bit** pool instead of the INTERNAL figure, so the numbers
  in the log finally correspond to what `malloc` can do.
- Kept from the previous round: `new (std::nothrow)` + checks everywhere in the connect path,
  and the 8 KB stream buffer.

**If the reservation itself reports FAILED for every size**, the board genuinely cannot host
the Helix decoder and the only remaining options are PSRAM hardware, an SBR-less build
(decoder ~30 KB, HE-AAC streams then play band-limited), or reverting to the MP3 decoder
(~12 KB, but loses every AAC station).

### B26 — P0 · The AAC path leaves ~20 KB of heap, so streaming is unstable and the board resets — mitigated, structural fix pending

**Reported from hardware** right after the B25 ordering fix (decoder now initialises):

```
Radio: Hot 96  (…)  heap=129020 max block=110580
Radio: decoder+buffer ready, heap=20552 max block=14324
I2S clock set to 48000 Hz
… Radio: streaming … Title: hot96 Live … Display sleep
→ audio unstable, then a reset after a while
```

**Budget, measured:** 129,020 → 20,552 bytes, i.e. the radio path consumes **~108 KB**:

| Consumer | Approx. |
|---|---|
| `AudioGeneratorAAC`: `buff` 1.6 KB + `outSample` 4 KB + `PSInfoBase` + **`PSInfoSBR` 50,788** | ~67 KB |
| `AudioFileSourceICYStream` + `HTTPClient` + lwIP / WiFi socket buffers | ~25 KB |
| `AudioFileSourceBuffer` (16 KB at the time) | 16 KB |

Helix's requirement is simply large, and with ~20 KB left the WiFi stack cannot allocate
packet buffers — data then arrives in bursts (the unstable audio) and any `new` on that
heap calls `abort()`, which is one of the ways the board reset.

**Mitigated in the sketch**

1. `RADIO_BUFFER_BYTES` **16 KB → 8 KB** — every KB there is a KB the WiFi stack cannot have.
2. Every allocation in the connect path uses `new (std::nothrow)` and is checked, so a
   failed allocation fails the **station** instead of aborting the CPU.
3. `RADIO_MIN_HEADROOM` (24 KB): once the decoder exists, a station that would leave the
   WiFi stack less than that is refused with an explicit log line and `noSt`.
4. Per-step heap logging (`source open`, `decoder+buffer ready`) so the next run shows
   exactly where the bytes go.

**Structural options (not applied — need a decision)**

| Option | Effect | Cost |
|---|---|---|
| **PSRAM module** (ESP32-WROVER) | plain `malloc` can be served from PSRAM, so the 50,788-byte SBR block and the stream buffer stay off the internal heap | new hardware; the core's PSRAM option must be enabled |
| **Build Helix without SBR** (comment out the two `#define AAC_ENABLE_SBR` lines in `aaccommon.h` / `aacdec.h`) | decoder drops to ~16 KB → ~80 KB free → stable | AAC+ streams decode only the LC core: band-limited ("dull") audio on the 50-66 kbps Kenyan music stations and the 48 kbps Global feeds |
| **Lazy SBR allocation** (patch `DecodeNextFrame` to call `InitSBR` the first time a stream signals SBR) | AAC-LC stations (Citizen, the vernacular set, France 192k, Radio Paradise) get ~80 KB free; SBR stations stay tight | decoder patch; AAC+ stations remain marginal |
| **Revert to the MP3 build** (libmad, ~12 KB decoder) | ~100 KB free, proven stable | loses every AAC station, i.e. the whole reason for the switch |

### B25 — P0 · The AAC decoder could not allocate its SBR state (heap-fragmentation, not heap size) — fixed

**Reported from hardware**, on the first AAC-only flash:

```
Radio: Citizen 106.7  (...)  heap=149208 max block=86004
OOM in SBR, can't allocate 50788 bytes
Out of memory error! hAACDecoder==NULL
Title: Radiocitizen Live
Radio: Kiss 100  (...)  heap=148016 max block=86004
OOM in SBR, can't allocate 50788 bytes
Out of memory error! hAACDecoder==NULL
```

**Cause** (read out of the Helix sources, not guessed):

- `AACInitDecoder()` (`aacdec.c:66`) does `AllocateBuffers()` and then, with
  `AAC_ENABLE_SBR` set (`aaccommon.h:54`), **`InitSBR()`** — so the SBR state is claimed
  **in the generator's constructor**, for every station, whether or not the stream is
  AAC+.
- `InitSBR` mallocs **`sizeof(PSInfoSBR)` = 50,788 bytes in one piece** (`sbr.c:108`;
  only three mallocs exist in the whole decoder: `AACDecInfo`, `PSInfoBase`, `PSInfoSBR`).
- `radioConnectStationBlocking()` built the source and then the **32 KB stream buffer**
  before the decoder. On a heap with 149 KB free but a largest block of 86,004 B, the
  32 KB buffer plus the HTTP/source allocations pulled that block below 50,788, so the
  SBR malloc failed and `hAACDecoder` came back NULL — the decoder was dead for the whole
  session while the ICY source happily kept parsing titles.

**Fix**

1. **Create the decoder before the stream buffer** (source → decoder → buffer), so the
   50,788-byte request meets the largest block while it is still whole.
2. `RADIO_BUFFER_BYTES` **32 KB → 16 KB** (~2 s at 64 kbps AAC+, 0.5 s at 320 kbps), which
   is what keeps the post-decoder block big enough for the buffer and the HTTP client.
3. A guard before construction — `ESP.getMaxAllocHeap() < RADIO_AAC_MIN_BLOCK` (52 KB) —
   fails the station with an explicit log line and `noSt` on the panel instead of silently
   running a NULL decoder.
4. Diagnostics: the connect path now logs `heap=`/`max block=` before the decoder and
   again after decoder+buffer, so a future failure is visible in the serial log.

Note the ordering trap is invisible in the old code (the buffer looked harmless), and the
`OOM in SBR` line is the only clue Helix gives.

### Left open by request: preset trims are invisible to the channel-mode UI (P2)

`applySoundModeToDsp()` writes the preset's fixed trim to the DSP (`MOVIE`: front /
surround / center 60, sub 50) while `channelVolumes[]` keeps the user's own value, and
`getCurrentChannelVolume()` returns the **user** value. So with a pinning preset active,
channel mode shows a level the DSP does not have, the first volume key writes the user's
value (an audible jump — up to 6 dB in `MOVIE`), and the next `applySoundModeToDsp()` /
`restoreDSPState()` silently puts the trim back. Deliberately left as-is; the options are
(a) treat the adjustment as the new user level and persist it, (b) treat it as a session
override that the preset re-takes on the next mode change, or (c) keep the preset
authoritative and refuse the key for pinned channels.

### Needs hardware: the sound-mode mux address

The sketch writes the mode selector to `MUX_SOUND_MODE_REGISTER_ADDR` = `0x00BA`, while
this document's register paragraph says `0x00C4`. One is wrong, and the failure mode is
quiet: the per-channel trims still change, so only the multiplexer cell stays put. The only
SigmaStudio export on disk (`bluetooth_dsp_ir/DSP.xml`, 256 parameters, max address 278)
belongs to the **older EQ design** — addresses 0-6 there are two DC blockers, a
`SWGain1940DBAlg5` target/step pair and `PEQ1Chan2xB1` bands, and nothing exists at 186 or
196 — so it cannot settle this. Confirm against the current export, or read the cell back
over I2C.





---

## 0. What is already good (keep doing this)

- Genuinely non‑blocking design: scroll, channel animation, sound‑mode slide, volume‑unit slide, ramp and fade are all tick‑based, not `delay()`‑based.
- Cross‑core safety is thought about: `std::atomic` + `portMUX` for metadata and peer name, with a documented release/acquire pairing.
- Defensive parsing before trusting BT‑stack buffers (now `isPlausibleText()` + `sanitizeToAscii()`, previously the ASCII-only `isValidPrintableString()`); enum clamps on NVS load (`loadSettings()`); `static_assert` tying `ChannelVolumeMode` to `channelVolumes[]` order (line 148).
- `checkCommandDisplayTimeout()` clearing the stale UPDATE confirmation window (line 2029) is a nice catch.
- Named timing constants and headers explaining *why* (`IR_DEBOUNCE_MS`, fade‑out, watchdog) — much better than the usual magic numbers.

---

## 1. Bugs to fix

### B1 — P0 · The volume ramp never actually ramps the DSP (hard jump from silence to target)
`updateVolumeRamp()`, line 2085.

```cpp
// Write the intermediate gain to the DSP on every step...
//setGainParameter(MASTER_VOLUME_REGISTER_ADDR, intermediateVol);   <-- disabled
showVolume(intermediateVol);
```

The only gain write in the whole ramp is the final one (line 2092). Master volume sits at `0` (set by `powerOnSystem()`, `finishBoot()`, `restoreDSPState(true)`, `switchTo*Mode()`), and after 900 ms of a *display‑only* counter it steps straight to the target. Consequences:

- The advertised soft start (anti‑pop) does not exist; onset is a single step from −∞ to as much as 0 dB.
- `adjustVolume()` while muted (line 2142) unmutes via `startVolumeRamp()`, so unmute = 900 ms of silence then a jump.
- `handleAUXDisplay()` (lines 1919‑1921) renders a progress counter that has no relationship to the actual gain.
- The code comment above it is now false, which is worse than no comment.

**Fix:** re‑enable the per‑step write (one 4‑byte I2C write per 15 ms is cheap), or, if a true ramp is unwanted, delete the ramp illusion and do a short fade‑in using the same machinery as `updateFadeOut()`, and correct the comment/display either way.

### B2 — P0 · Sound‑mode EQ presets are not part of the persisted/applied state, so they are lost on recovery and desync the UI
`applySoundMode()` lines 1383‑1450 vs `restoreDSPState()` lines 903‑921.

Presets write **literals** (`50`, `60`) straight to the DSP:

```cpp
case SOUND_THEATER:
  setGainParameter(SUB_VOLUME_REGISTER_ADDR, 50) && ... CENTER 60 ... SURROUND 60 ... FRONT 60
```

but `audioState.channelVolumes[1..4]` is never updated. Therefore:

1. **After any I2C recovery** (`recoverI2C()` → `restoreDSPState(false)`) the DSP receives the *user* channel volumes, not the preset — the active sound mode's EQ is silently gone while the display still shows `THEATER`.
2. Same after a BT reconnect (`checkBluetoothConnection()` line 2357).
3. **UI desync:** in THEATER the DSP has CENTER 60, but entering channel mode shows/edits `channelVolumes[3]` (e.g. 54). The first press jumps the center channel by 6 steps.

**Fix:** make the preset a table — `struct SoundModeDef { const uint16_t *segs; uint8_t len; uint8_t trim[4]; uint8_t mux; }` — and have `applySoundMode()` and `restoreDSPState()` both read it (a "preset trim" separate from the user's channel volumes is cleanest, so switching modes back and forth is lossless).

### B3 — P0 · The saved sound mode is never applied at boot if the boot animation is interrupted
`updateScrollText()` lines 1226‑1230, `finishBoot()` lines 2483‑2503, fallback lines 2510‑2514.

`applySoundMode()` only ever runs from the boot chain `BOOT_PHASE_INPUT → BOOT_PHASE_SOUND_MODE`. Any IR key during the boot scroll calls `stopAllAnimations()`, which cancels the scroll without advancing `bootPhase`. The `BOOT_MAX_MS` fallback then calls `finishBoot()`, which turns the amp on and ramps — but never applies the sound mode. Result: **the device boots with the stored sound mode's EQ not loaded**, and only recovers when the user cycles modes. Given the boot scroll is ~2.4 s, this is easy to hit (e.g. pressing a volume key right after power‑on).

**Fix:** call `applySoundMode()` from `finishBoot()` (or from a single `enterOperatingState()` used by both paths), and make `applySoundMode()` idempotent/wake‑safe rather than relying on animation chaining.

### B4 — P1 · Error display freezes (and can freeze blank)
`showErrorDisplay()` line 1677 sets `displayState.uiState = DISP_ERROR`; the only periodic caller is `handleAllDisplays()`, gated at line 1979 by `uiState == DISP_IDLE`.

So on the first error the blink advances once, then `uiState` stays `DISP_ERROR` forever and the `loop()` gate blocks every further call. The display stays on whatever the last toggle produced — which may be `clearDisplay()` — until some unrelated path calls `stopAllAnimations()` (i.e. the user presses a key). An error indicator that only updates when you press buttons is not an indicator.

**Fix:** drive the error display from its own unconditional tick in `loop()` (or in `checkAndRecoverErrors()`), independent of `uiState`; keep `DISP_ERROR` as a *mode*, not as a lock on the renderer.

### B5 — P1 · The UPDATE confirmation prompt ("CONF") is destroyed within ~100 ms while powered on
Lines 2821‑2823 (two‑press path) and 2836‑2844 (long‑press path).

`stopAllAnimations()` leaves `uiState == DISP_IDLE`, then `updateDisplay(CONF_SEGS)` writes the prompt. On the next `handleAllDisplays()` tick (≤100 ms later) `uiState` is still `DISP_IDLE`, so `getDisplayMode()` returns `DISPLAY_BLUETOOTH`/`DISPLAY_VOLUME` and `handleBTBlinking()`/`showVolume()` overwrite `CONF`. The user never sees the confirmation prompt; the two‑key sequence only "works" because they happen to press twice.

Note the asymmetry: while **powered off**, `stopAllAnimations()` sets `DISP_STANDBY`, so `CONF` survives and is visible. That inconsistency is the tell.

**Fix:** give it an explicit UI state (e.g. `DISP_CONFIRM_UPDATE`) with its own timeout, instead of relying on `DISP_IDLE`.

### B6 — P1 · `saveSettingsIfDirty()` persists `MODE_UPDATE`, losing the user's input preference
Line 1095: `preferences.putUInt(PREF_OP_MODE, (uint32_t)audioState.currentMode);`

`switchToUpdateMode()` doesn't set the dirty flag, but if any setting was dirty before entering UPDATE mode (a volume change 2 s earlier is enough), `saveSettingsIfDirty()` runs afterwards and writes `MODE_UPDATE` (2). `loadSettings()` rejects anything that isn't BT/AUX (lines 1126‑1131) and silently falls back to Bluetooth — so a user who was on AUX and passed through UPDATE mode comes back as BT.

**Fix:** persist `preUpdateMode` when `currentMode == MODE_UPDATE` (or skip the op‑mode key entirely while in UPDATE mode).

### B7 — P1 · Bluetooth metadata and peer names containing non‑ASCII are rejected wholesale
`isValidPrintableString()` lines 657‑676 requires every byte in `[0x20,0x7E]`; used at line 2304 (peer name) and line 3264 (title).

Any UTF‑8 metadata — accents, `’`, `&`, Japanese, emoji — fails validation and **nothing is displayed at all**. Since AVRCP titles are routinely UTF‑8, this quietly disables the metadata feature for a large part of real content.

**Fix:** sanitize instead of reject: walk the buffer as UTF‑8, transliterate/approximate to the 14‑segment repertoire, substitute `?`/space for unmappable code points, and keep "reject" only for the uninitialised‑garbage case (a NUL‑run / control‑byte heuristic). Also use `toupper((unsigned char)c)` at lines 2293/2311/3271 — passing a negative `char` to `toupper` is UB.

### B8 — P1 · I2C/I2S recovery gives up permanently after 3 attempts
`checkAndRecoverErrors()` lines 2962‑2968, `recoverI2C()` line 956, `recoverI2S()` line 1043.

Once `i2cRetryCount`/`i2sRetryCount` reaches `MAX_RETRIES`, the counters are only reset on *success*, and the health check refuses to try again. A transient bus disturbance that lasts longer than 15 s therefore bricks the audio path until a power cycle, with a frozen error display (see B4). There is no re‑arm interval, no escalation (bus unstick, DSP re‑init) and no user‑visible instruction.

**Fix:** re‑arm after a cooldown (e.g. reset the counter every 60 s), add a real bus‑unstick (9 SCL pulses + STOP when SDA is held low), and let a long IR power‑off/on cycle re‑arm everything.

### B9 — P1 · An in‑flight fade‑out is not cancelled by user input or mode switching
`powerOffSystem()` lines 2579‑2603, `updateFadeOut()` lines 2614‑2648.

Only `powerOnSystem()` clears `isFadingOut` (line 2536). During the ~300 ms + 100 ms window, `handleIRCommands()` will happily run `switchToAUXMode()`/`switchToBluetoothMode()`/`adjustVolume()`, and then `updateFadeOut()` still mutes the DSP, ends BT, sets `POWER_SEQ_STOPPING_MUTED` and shows "BYE" on a device the user just turned back on. The likely real‑world trigger is the BT idle timeout firing just as the user picks up the remote.

**Fix:** cancel the fade in `wakeDisplay()`/`handleIRCommands()` (or in `stopAllAnimations()`), and re‑check `systemState.isPoweredOn` inside `updateFadeOut()` before the teardown step.

### B10 — P1 · `updateSampleRate()` reconfigures the live I2S driver from the Bluetooth task
Lines 2700‑2736, invoked by `sample_rate_callback()` line 2741 (registered line 3160).

The A2DP callback runs on the BT/AVRC task. `i2s->configureTX()` / `i2s->end()` / `i2s->begin()` mutate the same I2S peripheral that the A2DP stream task is feeding via DMA, while `loop()` (Core 1) may simultaneously reconfigure it via `recoverI2S()`. This is a cross‑core race on the audio path with an unbounded `delay`-free teardown in the middle.

**Fix:** make the callback only publish intent (`std::atomic<uint32_t> requestedSampleRate`) and perform the reconfiguration in `loop()` where all other I2S/DSP access already happens; set a `pending` guard so `recoverI2S()` can't run concurrently.

### B11 — P2 · Boot watchdog is armed too late, so the "feed while waiting" in `initOTA()` is a no‑op
`initOTA()` line 3020 (`esp_task_wdt_reset()`) vs the WDT block at lines 3186‑3193 — `initOTA()` is called at line 3155, *before* the watchdog is initialised. `esp_task_wdt_reset()` therefore returns `ESP_ERR_NOT_FOUND` for the whole 8 s blocking WiFi wait; the comment claims protection that isn't there.

Also note `ArduinoOTA.onError()` (lines 3065‑3077) re‑initialises the WDT: on IDF ≥ 5.1 `esp_task_wdt_init()` is a deprecated wrapper over `esp_task_wdt_reconfigure()`, but on IDF 5.0 it returns `ESP_ERR_INVALID_STATE` when already initialised and the timeout is *not* restored. Check the return codes and prefer `esp_task_wdt_reconfigure()`.

Finally, after `esp_task_wdt_delete(NULL)` in `onStart` (line 3046) every subsequent `esp_task_wdt_reset()` in `loop()` (line 3206) returns an error for the rest of the transfer — gate it on `!systemState.otaActive` to be safe.

### B12 — P2 · `updateChannelBlink()` uses a fixed 5 s deadline while `checkChannelModeTimeout()` already tracks inactivity
Lines 1630‑1672. `channelBlinkStart` is written exactly once (line 1211) and never refreshed, so the branch at line 1636 measures "5 s since the intro scroll ended", not "5 s untouched" as its comment says. It happens to behave acceptably only because `stopAllAnimations()` clears `channelBlinkActive` on any key press, at which point the *other* timeout takes over. Two overlapping mechanisms for one behaviour, with a misleading comment, is a bug waiting for the next edit.

**Fix:** collapse to a single inactivity timer refreshed by every user action.

### B13 — P2 · Cosmetic/state-machine overlap: the sound‑mode hold is cut short for `SURROUND` and `THEATER`
`startSoundModeAnimation()` (lines 1298‑1361) runs 8 chars × 130 ms slide + 1200 ms hold ≈ 2.37 s for `SURROUND` (2.24 s for `THEATER`), but `checkCommandDisplayTimeout()` (lines 2020‑2027) flips `uiState` to `DISP_IDLE` at 2000 ms. `handleAllDisplays()` then paints the volume over the still‑held mode label for the last 240‑370 ms. The GIF‑like polish you built deserves a timeout derived from the animation length (`slideSteps*FRAME + HOLD + margin`) rather than a fixed 2000 ms.

---

## 2. Robustness and hygiene issues (quick wins)

| ID | Where | Issue | Fix |
|----|-------|-------|-----|
| I1 | `updateDisplay()` 775‑795 | `pos + length` is trusted; `cachedSegments[4]`/`writeDigitRaw` would overrun if a caller ever passes `length=4, pos=2`. Today's call sites are fine, which makes it a landmine rather than a bug. | Clamp/skip when `pos + length > DISPLAY_WIDTH`, or take a full 4‑element frame and mask. |
| I2 | 21, 943, 3107 | `Wire.setTimeOut(I2C_TIMEOUT)` = 1000 ms. `restoreDSPState()` issues 6 writes → up to 6 s of stall on a sick bus (and `checkI2CConnection()` blocks a full second). | 50 ms is ample for a 400 kHz bus; keep the watchdog as the backstop. |
| I3 | 926‑960 | `recoverI2C()` is `Wire.end()/begin()` only — it cannot unstick a slave holding SDA low. | Add 9 SCL pulses + STOP before re‑init; also `Wire1` has no timeout/health handling at all. |
| I4 | 3119 | `display.begin()` return value ignored; a missing HT16K33 is completely silent (no error state, no serial). | Check the return, log it, surface `ERR_DSP`/display‑missing on the panel or serial. |
| I5 | 3115 | `IrReceiver.begin(pin, ENABLE_LED_FEEDBACK)` toggles `LED_BUILTIN`; on boards where `LED_BUILTIN == 13` that collides with `AMP_STANDBY_PIN` (13) and would click the amplifier on every IR frame. **Measured on this toolchain (core 3.3.12, IRremote 4.7.1):** IRremote warns "No definition for LED_BUILTIN found -> default LED feedback is disabled", so the risk does not materialise today — but it is board/core dependent. | Use `DISABLE_LED_FEEDBACK` explicitly so the behaviour can't change under you. |
| I6 | 96‑97 | `HT16K33_SDA 4` / `HT16K33_SCL 16`: GPIO 16/17 are the PSRAM pins on ESP32‑WROVER modules (and 17 is your IR input). Fine on WROOM, fatal on WROVER. | Document the required module; keep 16/17 off the I2C bus if a WROVER is ever used. |
| I7 | 3035‑3037, `ota_config.h` 16 | `OTA_PASSWORD ""` means anyone on the LAN can reflash the device; credentials are hard‑coded in the sketch folder with only a comment asking you not to commit, and there is no `.gitignore`. | Set a password, ship `ota_config.h.example`, add `.gitignore` (and rotate the SSID password that now lives in this folder). |
| I8 | 1117 | `preferences.getUChar(PREF_BRIGHTNESS, 0x00)` → a freshly erased device boots at brightness 0 (HT16K33 step 0, barely visible). | Default to ~4‑6; keep `standbyBrightness = 1` for standby only. |
| I9 | 363‑378 | Positional aggregate initialisers for `AudioState`/`SystemState` (17+ fields, with a hand‑written comment mapping them). One inserted field silently shifts everything; `SystemState` isn't even fully initialised (omits `otaActive`, `wifiReady`). | Initialise explicitly in a small `initState()` function, or use designated initialisers. |
| I10 | 3202‑3310 | `loop()` never yields. The Arduino loop task busy‑spins on Core 1 at 100% CPU, which is why `idle_core_mask = 0` was needed in the WDT config. | `delay(1)` at the end of `loop()` (1 ms is still ≫ fast enough for IR, which is interrupt/timer driven) and enable idle‑task watching. Saves power and heat. |
| I11 | 29, 156, 526, 884, 1365, 1475, 2655 | Dead code / stale references: `BLUETOOTH_TIMEOUT` unused; `SOFT_START_DELAY_MS` referenced in a comment but never defined; `SEG_C_CUST` unused; `adau1466_write_register()` unused alias; `applySoundMode()` declared twice (632 and 1365); `getCurrentChannelIndex()` unused; `AVRC_ATTR_ARTIST` unused; `BLINK_INTERVAL == BT_BLINK_INTERVAL == 500`. | Delete; the stale `SOFT_START_DELAY_MS` comment actively misleads about the boot sequence. |
| I12 | `getSegment()` 695‑767 | Every glyph is re‑spelled as raw `SEG14_*` expressions even though named constants exist (`SEG_A_CUST`, `SEG_B_CUST`, …) two dozen lines above. The two copies will drift. | Return the named constants; add a unit test asserting `getSegment('A') == SEG_A_CUST` etc. |
| I13 | 201, 1368‑1450 | `const int NUM_SOUND_MODES = 7`, a hand‑written switch, and magic trims `50`/`60`. | `constexpr` count + preset table (see B2); add a `static_assert` on count vs enum. |
| I14 | 218, 1083‑1085, 2369‑2396 | `sourceVolume[2]` indexed by `OperatingMode` with manual BT/AUX guards in three places. | A tiny `int &activeSourceVolume()` accessor with a bounds guard (or size the array to the enum). |
| I15 | 686‑687 | `floatToFixedPoint()` truncates instead of rounding (`value * 8388608` then C cast). Sub‑LSB. The comment used to name two formats ("5.23" and "Q8.23") — **resolved 2026-10-04: the ADAU1401 is 5.23 throughout** (1 sign + 4 integer + 23 fractional, ±16 range). | `lroundf()` for the rounding half. |
| I16 | many | `Serial.print` on every IR event and every volume step (~1 ms at 115200 per line) sits inside the control path. | Gate behind a `#define DEBUG_SERIAL 0` / build flag. |
| I17 | 1046, 1110, 3110 | `ADAU1401 found/NOT found` messages name the wrong chip (the code and defines target the ADAU1466). | Rename for sanity when debugging a real board. |
| I18 | 754‑755, 1226‑1230 | `startScrollText()` decides `uiState` by comparing pointers (`msg == STANDBY`, `msg == metadataSegments`). It works, but it's implicit coupling between a data array and a state. | Pass the target `DisplayState` explicitly. |

---

## 3. Improvements (structure and process)

### I19 — Split the 3,310‑line sketch into modules (L, highest long‑term value)
The file is one translation unit with ~60 globals and a global‑state graph (`audioState` × `displayState` × `systemState` × `timers` × `IrReceiver`). Suggested cut, in dependency order:

```
audio_state.h/.cpp     structs + accessors (channel volume, source volume, mux/preset table)
dsp_iface.h/.cpp       Wire, writeDSPRegister, setGain/setMux, restoreDSPState, recoverI2C
display_hw.h/.cpp      HT16K33, updateDisplay cache, brightness, sleep
segments.h/.cpp        SEG_* table + getSegment() + text arrays
ui_scroll.cpp          scroll / channel anim / sound-mode anim / volume-unit anim
power.cpp              powerOn/Off, fade, ramp, power sequence
bt_link.cpp            A2DP callbacks, timeouts, peer name, metadata
ir_input.cpp           handleIRCommands + key map
settings.cpp           Preferences load/save
ota.cpp                WiFi + ArduinoOTA
main.ino               setup()/loop() wiring only
```
This alone removes most of the "who owns `uiState`" class of bug, because each module's invariants become local.

### I20 — Give the display exactly one owner (M)
`uiState` is written from 20+ places and read as a render gate; the sound‑mode, volume‑unit, channel and scroll animators all write pixels without consulting each other. B4/B5/B13 are all symptoms. Introduce an explicit arbiter — a small priority queue or `DisplayOwner displayOwner` with `requestDisplay(owner, priority)` — so that an error can pre‑empt a marquee, a user action can pre‑empt an animation, and a *timeout* can never clobber a higher‑priority owner. This also lets you delete `showingCommand`/`showingSoundMode`/`isSoundModeAnimating` as redundant flags.

### I21 — Model the sound modes as data, not code (S, unlocks F7)
One table drives the animation, the DSP writes, the mux, `restoreDSPState()`, NVS persistence and the boot restore. See B2/B3/I13.

### I22 — Add PlatformIO + native unit tests + CI (M)
Nothing in this project is testable today, yet much of it is pure logic: `getSegment()`, `floatToFixedPoint()`, `isPlausibleText()` + `sanitizeToAscii()` (good candidates for example-based tests: accents, curly quotes, emoji, control bytes, truncated UTF-8), the dB/format helpers (`showVolume`/`prepareVolumeUnitSegments` right‑alignment), the preset table, and the ramp math.

- `platformio.ini` with an `env:esp32dev` (build) and an `env:native` (test) using `unity`/`doctest` for the pure functions.
- GitHub Actions: build firmware + run native tests on every push.
- Enable `-Wall -Wextra` and treat warnings as errors in the CI env. Measured baseline: the sketch itself is already warning-clean under `--warnings all` on ESP32 core 3.3.12 (only third-party libraries warn), so this would mainly catch future regressions.

### I23 — Documentation a future you will need (S)
There is no README and no version string. Add: wiring/pin table (including the WROVER 16/17 caveat), the IR key map (the 0x40 address/command collision deserves a table), the state machine diagram (`PowerSequenceState` × `BootPhase` × `DisplayState`), the DSP register/Q‑format contract, and `#define FW_VERSION "1.0.0"` printed at boot and exposed via OTA/HTTP. Keep the existing `Improvement D`-style rationale comments — they're the best part of this file.

### I24 — Repo hygiene (S)
`bluetooth_dsp_ir__1_.ino.bak` (94 KB), `sample 1.ino.bak` (64 KB) and no VCS. Initialise git, add `.gitignore` (`.bak`, `ota_config.h`, `.pio`, `build/`), move secrets to a template, and let the history be the backup. Also fix the doubled trailing underscore in the sketch/folder name (must match the folder exactly — it does today, but it's an accident waiting for a rename).

---

## 4. New feature ideas (ranked by value/effort)

| ID | Feature | Why it matters | Effort |
|----|---------|----------------|--------|
| F1 | **AVRCP absolute volume → DSP master** (`a2dp_sink->set_volume()` / absolute‑volume callback, so the phone's slider drives the same gain as the IR keys) | Today the phone volume and the DSP volume are two independent controls; users blame the amp. Best UX win on the list. | M |
| F2 | **Artist/album + UTF‑8 metadata pipeline**: handle `ESP_AVRC_MD_ATTR_ARTIST`/`ALBUM`, compose `ARTIST - TITLE`, transliterate to the 14‑segment set (also fixes B7) | Makes the metadata feature actually usable; the constant `AVRC_ATTR_ARTIST` is already waiting. | M |
| F3 | **Non‑blocking WiFi/OTA with idle shutdown and IR re‑arm**: no 8 s boot stall (B11), WiFi off after N minutes without a push, "OTA" long‑press to re‑enable, optional version check | Removes the current boot delay and the "WiFi died → OTA unreachable until reboot" dead end. | M |
| F4 | **Config web UI + HTTP/MQTT API** (`/status`, `/volume?set=40`, `/mode`, `/preset`, settings page, firmware upload) | Turns the device into something a home‑automation setup can drive; also removes the need for the Arduino IDE to update it. | L |
| F5 | **IR learning mode + NVS key map** ("hold POWER+MUTE 5 s, press a key on any remote") | Makes the box remote‑agnostic; the current single hard‑coded NEC address is a support burden. | M |
| F6 | **Sleep timer / auto‑standby schedule + wake-on‑source** (AUX jack detect or ADC level on the AUX input, BT connect already known) | The three BT timeouts are a start; explicit sleep timer + "auto power on when a source appears" is what AV receivers do. | M |
| F7 | **User‑editable presets**: 3 memory slots (`MEM1..3`) storing channel trims + sound mode + tone, recallable by IR | Cheap once I21 exists; makes the EQ feature feel finished. | M |
| F8 | **Tone controls** (bass/treble/loudness, night‑mode DRC) mapped to spare DSP registers, with a display UI | Natural extension of the existing gain/mux plumbing; `SEG_*` glyphs for `bAS`/`trb` mostly exist. | M |
| F9 | **DSP self‑programming from the ESP32** over I2C (the `DSP_WP_PIN`/write‑protect pin already exists) with a checksum‑verified program image, so a blank DSP board self‑boots | Removes the SigmaStudio/USBi cable step from production and field recovery. | L |
| F10 | **Diagnostics panel**: reset reason, boot count, error counters, uptime, last fault, plus a `SELFTEST` display sequence (display, DSP, I2S, IR, NVS) | Turns "it clicks and shows nothing" into a 20‑second diagnosis; pairs with B4 and B8. | S/M |
| F11 | **Rotary encoder / physical buttons** | IR requires line of sight and a remote that may be lost; an encoder is the natural volume control for a HiFi box. | S/M |
| F12 | **Codec / sample‑rate / bitrate readout on connect** (`SBC`/`AAC`/`LDAC`, 44.1/48 kHz) | Quick confidence signal for the user, and it already has a natural home in the CONNECT scroll. | S |
| F13 | **Device pairing memory + configurable BT name** in NVS (currently `DEVICE_NAME` is a compile‑time constant) | Multi‑user households; avoids reflashing to rename. | S |
| F14 | **Volume limit / child lock / startup‑volume cap** (`volMax`, `volStart`, `lock` persisted) | Safety feature for a 60‑step unity‑gain amplifier; trivial once settings exist. | S |
| F15 | **Standby clock / idle info screen** (NTP over the existing WiFi, or RTC) and a "no source" hint instead of a bare marquee | Makes the 4‑digit panel earn its keep when idle. | M |
| F16 | **Persistent fault log** (ring buffer in NVS, dump over serial/HTTP) | Post‑mortem on an intermittent I2C/I2S fault without a serial cable attached. | S |

---

## 5. Suggested order of work

1. **Sprint 1 — audible correctness (P0):** ~~B2 + B3 + I21 (preset table, apply on boot, restore on recovery)~~ **done** — the table and `applySoundModeToDsp()` are in place, so this is now just **B1** (re-enable the per-step `setGainParameter()` in `updateVolumeRamp()` or drop the ramp illusion), which makes the soft-start actually soft.
2. **Sprint 2 — UI state integrity (P1):** I20 (display arbiter) first, then B4, B5, B13 collapse into it almost for free; B6 (persist `preUpdateMode`), B9 (cancel fade on input).
3. **Sprint 3 — resilience (P1):** B8 + I3 (recovery that can recover), B11 + I7 (OTA/WiFi/security), I2/I10 (timeouts, yield).
4. **Sprint 4 — maintainability:** I19 (module split) → I22 (tests/CI) → I23/I24 (docs, git). Do the split *after* sprints 1‑3 so the fixes are small, reviewable diffs; doing it first makes every fix a merge conflict.
5. **Sprint 5 — features:** F1 (absolute volume) → F2 → F3/F10 → F4 → the rest by appetite.

---

## Appendix — issue‑ready backlog

> Copy each block into your tracker as one issue.
> **Status:** B2–B13 are fixed, and B16–B21 (internet radio plus the boot/BYE/channel-timer
> fixes) are fixed in the current revision — see the fix log at the top and the
> "Internet radio (MODE_RADIO)" section. B1, the preset-trim/channel-UI quirk and the
> sound-mode mux address are still open, as is everything in section 3/4 below.

**B1** `[P0][audio] Volume ramp never writes intermediate gain — 900 ms of silence then a hard jump`
`updateVolumeRamp()` line 2085 has the per‑step `setGainParameter()` commented out while the comment above it claims otherwise. Expected: smooth 0→target fade over `FADE_OUT`‑like timing. Actual: single step to target after the display counter finishes; unmute path too. Fix or remove the ramp illusion and the comment.

**B2** `[P0][audio][dsp] Sound-mode presets are not tracked in state → lost after I2C recovery / BT reconnect, channel UI desyncs`
`applySoundMode()` writes literals; `restoreDSPState()` restores user volumes. Repro: select THEATER, induce an I2C error, press a key → EQ silently reverts while the display still says THEATER.

**B3** `[P0][audio] Saved sound mode is not applied at boot if the boot animation is interrupted`
Any IR key during the boot scroll cancels `bootPhase` progression; `finishBoot()` never calls `applySoundMode()`.

**B4** `[P1][ui] Error display freezes / can freeze blank`
`showErrorDisplay()` sets `uiState = DISP_ERROR`, which blocks its only periodic caller.

**B5** `[P1][ui] UPDATE confirmation prompt ("CONF") is overwritten within ~100 ms while powered on`
Needs its own UI state; currently only visible in standby.

**B6** `[P1][settings] Passing through UPDATE mode persists MODE_UPDATE and resets the input preference to Bluetooth on next boot`

**B7** `[P1][ui][bt] Non-ASCII (UTF-8) metadata and peer names are rejected entirely`
Also: `toupper()` on a possibly-negative `char`.

**B8** `[P1][recovery] I2C/I2S recovery permanently gives up after 3 attempts`
No re-arm, no bus unstick, no user guidance.

**B9** `[P1][power] Fade-out is not cancelled by user input or mode switch`

**B10** `[P1][bt][i2s] updateSampleRate() reconfigures the live I2S driver from the BT task`

**B11** `[P2][ota][wdt] Watchdog armed after initOTA() (feed is a no-op); onError re-init may not restore the timeout`

**B12** `[P2][ui] Channel-mode 5 s timeout is duplicated and its comment is wrong`

**B13** `[P2][ui] Sound-mode hold is cut short for SURROUND/THEATER (2000 ms fixed vs ~2370 ms animation)`

**B16–B21, B24** `[fixed]` — internet radio P0 (`loop()` kept inside the MP3 decoder →
task-watchdog reboot), dead station URL, parked sample rate on radio entry, boot-phase
ownership, the never-clearing `BYE` frame, the channel-mode timer on the unmute path, and
the `LoadProhibited` panic when a station drops the socket (fixed with a null guard in the
installed ESP8266Audio copy — re-apply it after any library update). Full write-ups with
the library evidence are in "Internet radio (MODE_RADIO)" above.

**B22** `[P2][radio][ui] Preset trims are invisible to the channel-mode UI` — see that
section; left open by request (three options listed there).

**B23** `[P2][dsp][docs] Sound-mode mux address disagrees with the documentation`
(`0x00BA` in code vs `0x00C4` in this document) — confirm against the current SigmaStudio
export or read the cell back over I2C.

**I19** `[tech-debt] Split the 3,310-line .ino into modules`
**I20** `[tech-debt] Single display owner instead of 20 writers of uiState`
**I21** `[tech-debt] Sound modes as a table, not a switch with magic numbers`
**I22** `[tech-debt] PlatformIO + native unit tests + CI, warnings-as-errors`
**I23** `[docs] README: pinout, IR map, state machine, DSP register contract, FW_VERSION`
**I24** `[chore] git init, .gitignore (.bak, ota_config.h, .pio), remove 158 KB of .bak files, secrets template`

**F1..F16** — see section 4; file them in that order (F1 absolute volume, F2 metadata UTF-8 + artist/album, F3 non-blocking OTA, F4 web UI/API, F10 diagnostics, then the rest).
