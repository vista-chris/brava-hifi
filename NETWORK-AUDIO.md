# Network audio: AirPlay

This note covers the network source added to the ESP32-S31 port: what is
implemented, how it is wired into the source model, how to test it, and the
known limitations.

## AirPlay 1 (RAOP)

`main/airplay.c` is a complete AirPlay 1 audio receiver.

| Piece | File | Notes |
|---|---|---|
| Discovery | `main/mdns.c` | mDNS/DNS-SD responder; advertises `_raop._tcp` with the AirPlay TXT record (including `pk`, the RSA modulus) |
| Control | `main/airplay.c` | RTSP server on port 5000: OPTIONS, ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, GET/SET_PARAMETER |
| Key exchange | `main/airplay.c` | Generates a 2048-bit RSA key with PSA, publishes the modulus, decrypts the sender's AES key with RSA-OAEP/SHA-1, and signs `Apple-Challenge` with the same key |
| Audio | `main/airplay.c` | AES-128-CBC per packet, RTP over UDP (primary) or interleaved TCP, ALAC frames, 44.1 kHz/16-bit stereo |
| Codec | `main/alac_dec.c` | ALAC decoder ported from David Hammerton's MIT decoder, with bounds checks |
| Output | `main/audio_i2s.c` | PCM into a PSRAM ring (about 3 s) drained by a playback task into the I2S DMA |

### How it fits the product

`BRAVA_MODE_AIRPLAY` is the fourth source. The INPUT key cycles
**BT -> RADIO -> AIRPLAY -> AUX -> BT**. Selecting it:

1. suspends the Bluetooth stack and stops the radio (as RADIO already does),
2. brings Wi-Fi up,
3. starts the mDNS advertisement and the RTSP server,
4. gives AirPlay its own persisted master volume (`volMasterAip`).

The panel shows `ARPL` on entry, blinks while waiting for a sender, and shows
the attached device's name and the stream's `ARTIST - TITLE` via the same
metadata path the radio uses. The DSP master volume, mute, sound modes, channel
trims, brightness and display sleep all behave exactly as for the other
sources.

### Protocol notes that matter

* Senders normally request **UDP** RTP (`RTP/AVP/UDP;...`) and supply their own
  `control_port`/`timing_port`. The reply advertises the receiver's three ports
  (`server_port`, `control_port`, `timing_port`).
* AES-128-CBC is applied **per packet**, with the session IV reused and only
  the whole 16-byte blocks encrypted (the trailing `len & 15` bytes are
  plaintext). Packet loss therefore cannot desynchronise decryption: UDP
  packets are buffered briefly so playback stays in order, missing sequence
  numbers are re-requested on the control channel (Apple's `0x80 0xD5` resend
  request), and a gap that is not filled within 200 ms is skipped.
* A sender may negotiate **TCP interleaved** instead; that path is also
  implemented (`$<channel><length><payload>` frames on the RTSP connection).
* Senders pre-buffer. The PSRAM ring absorbs the burst independently of the
  network loop, so RTSP control is never blocked by an I2S write.

## Build and try it

Wi-Fi credentials come from `idf.py menuconfig` -> *BRAVA HiFi*
(`BRAVA_WIFI_SSID`, `BRAVA_WIFI_PASSWORD`), exactly as for internet radio and
OTA.

```sh
idf.py build
idf.py -p COMx flash monitor
```

Then press INPUT until the panel shows `ARPL`. On an iPhone/iPad: Control Center
-> AirPlay -> `BRAVA-Audio`; on macOS: Sound output -> `BRAVA-Audio`. The serial
`info` command reports:

```
airplay: state=ready client=0 frames=0 errors=0 rate=0 title=""
```

Useful log tags: `airplay`, `mdns`, `wifi`, `audio_i2s`.

Note that Spotify on an iPhone/iPad/Mac can also use this path: choose the
AirPlay output in Spotify and select `BRAVA-Audio`. The phone sends the audio,
so no Spotify Connect login is involved.

## Limitations

* **AirPlay 1 only.** AirPlay 2 (multi-room, HomePod stereo pairs, buffered
  audio) needs Apple's MFi authentication chip; that is a hardware/licensing
  matter, not a software one.
* 44.1 kHz/16-bit ALAC only, which is what AirPlay 1 senders send.
* One sender at a time. A second sender waits for the first session to end; a
  vanished sender is dropped after 120 s of inactivity.
* The sender's volume slider is parsed but not applied: the DSP master volume
  remains the product's single volume control.
* Cover art is parsed but not displayed: a metadata body up to 32 kB is kept so
  the title/artist/album beside the artwork are still shown. Larger bodies are
  drained and ignored.
* Remote control of the sender (DACP, as the iOS Remote app uses) is not
  implemented, so the PLAY key shows the current track instead of pausing.
* Wi-Fi credentials are compile-time. A SoftAP/captive-portal provisioning flow
  would be the natural next step for a device that is meant to join a home
  network.

## Verification status

* `idf.py build` completes for `esp32s31` with no project warnings; the image is
  well inside the 3 MB OTA slot.
* The ALAC decoder is a direct port of the reference implementation, with the
  frame parser, Rice decoder and adaptive FIR checked against it line by line.
* The mDNS responder and the RTSP/RTP paths have been compiled but not observed
  on a live network. First hardware bring-up should watch the `airplay` log for
  `ANNOUNCE`, `SETUP`, `RECORD`, and a rising `frames` count.
