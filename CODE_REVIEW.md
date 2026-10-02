# Code Review — `bluetooth_dsp_ir__1_`

**Scope reviewed:** `bluetooth_dsp_ir__1_.ino` (3,310 lines), `ota_config.h`, workspace layout.
**Date:** review of the 2026‑10‑01 revision.
**Perspective:** correctness first (audio behaviour, state machine, recovery), then maintainability, then feature gaps.

**How to read this:** `B*` = bug to fix, `I*` = improvement, `F*` = new feature.
Priority = P0 (audible/wrong behaviour, fix now) · P1 (feature broken in normal use) · P2 (edge case / polish).
Effort = S (< 1 h) · M (half day) · L (multi-day).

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
annotations, the 14-segment bit layout, Q8.23, hardware/I2C facts, the NEC 108 ms vs 80 ms
debounce rationale, the I2S reset settle time, cross-core/spinlock ownership, and the
"never persist MODE_UPDATE" constraint. All 35 `// --- Section ---` banners are intact.

Two one-line contracts were deliberately re-added after the trim, because both functions
have non-obvious return semantics that callers depend on: `foldCodePoint()` returning `'\0'`
as "drop this code point", and `sanitizeToAscii()` returning `false` for unusable text.
Those two additions are comment-only insertions above unchanged signatures, so the verified
build still stands.

> **Line numbers in this document refer to the reviewed (pre-fix) revision.** The file has
> since been fixed and comment-trimmed, so they no longer match; use the function names.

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
| I15 | 686‑687 | `floatToFixedPoint()` truncates instead of rounding (`value * 8388608` then C cast). Sub‑LSB, but the doc comment also says both "5.23" and "Q8.23". | `lroundf()` + pick one format name. |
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
> **Status:** B2–B13 are fixed in the current revision (see the fix log at the top);
> B1 and everything from section 3/4 below are still open.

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

**I19** `[tech-debt] Split the 3,310-line .ino into modules`
**I20** `[tech-debt] Single display owner instead of 20 writers of uiState`
**I21** `[tech-debt] Sound modes as a table, not a switch with magic numbers`
**I22** `[tech-debt] PlatformIO + native unit tests + CI, warnings-as-errors`
**I23** `[docs] README: pinout, IR map, state machine, DSP register contract, FW_VERSION`
**I24** `[chore] git init, .gitignore (.bak, ota_config.h, .pio), remove 158 KB of .bak files, secrets template`

**F1..F16** — see section 4; file them in that order (F1 absolute volume, F2 metadata UTF-8 + artist/album, F3 non-blocking OTA, F4 web UI/API, F10 diagnostics, then the rest).
