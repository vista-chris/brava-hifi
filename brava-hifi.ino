#include "BluetoothA2DPSink.h"
#include "ESP_I2S.h"
#include <Adafruit_GFX.h>
#include <Adafruit_LEDBackpack.h>
#include <ArduinoOTA.h>
#include <IRremote.hpp>
#include <Preferences.h>
#include <WiFi.h>
// internet radio (MODE_RADIO): ESP8266Audio Helix AAC decoder, written to the existing ESP_I2S instance
#include "AudioFileSourceICYStream.h"
#include "AudioFileSourceBuffer.h"
#include "AudioGeneratorAAC.h"
#include "AudioOutput.h"
#include <Wire.h>
#include <esp_heap_caps.h>  // heap_caps_get_largest_free_block(): the 8-bit pool malloc uses
#include <new>  // std::nothrow: a failed radio allocation must fail the station, not abort()
#include <atomic>
#include <esp_task_wdt.h>
#include <esp_idf_version.h>
#include <esp_log.h>
#include "ota_config.h"

// --- Configuration Constants ---
// Limits
#define MAX_RETRIES 3
#define MIN_VOLUME 0
#define MAX_VOLUME 60
#define METADATA_BUFFER_SIZE 64
#define DISPLAY_WIDTH 4
#define I2C_TIMEOUT 50  // ms; a 400 kHz transfer is ~0.1 ms, so this only bounds faults
#define BRIGHTNESS_CACHE_INVALID 0xFF

// set to 1 to log the control path (IR codes, every volume step, pairing retries);
// 0 keeps the serial monitor for errors, state changes and OTA progress
#define DEBUG_SERIAL 0
// Log levels: 0 = silent, 1 = faults only, 2 = + state changes (production default),
// 3 = + chatty per-event detail. Routine lines use LOG_INFO/LOG_DEBUG so the console can be
// quietened by changing one number instead of hunting call sites. LOG_LEVEL only changes
// what is compiled in; DBG_PRINT/DBG_PRINTLN remain the ad-hoc tier gated by DEBUG_SERIAL.
#ifndef LOG_LEVEL
#define LOG_LEVEL 2
#endif
#define LOG_ERROR(...) do { if (LOG_LEVEL >= 1) Serial.printf(__VA_ARGS__); } while (0)
#define LOG_INFO(...)  do { if (LOG_LEVEL >= 2) Serial.printf(__VA_ARGS__); } while (0)
#define LOG_DEBUG(...) do { if (LOG_LEVEL >= 3) Serial.printf(__VA_ARGS__); } while (0)

#if DEBUG_SERIAL
#define DBG_PRINT(...) Serial.print(__VA_ARGS__)
#define DBG_PRINTLN(...) Serial.println(__VA_ARGS__)
#define DBG_PRINTF(...) Serial.printf(__VA_ARGS__)
#else
#define DBG_PRINT(...) \
  do {                 \
  } while (0)
#define DBG_PRINTLN(...) \
  do {                   \
  } while (0)
#define DBG_PRINTF(...) \
  do {                  \
  } while (0)
#endif

// Timing
#define CHANNEL_MODE_TIMEOUT 5000
#define BLINK_INTERVAL 500
#define AUX_DISPLAY_DURATION 2000
#define BT_TIMEOUT_NEVER_CONNECTED (5 * 60 * 1000)
#define BT_TIMEOUT_DISCONNECTED    (5 * 60 * 1000)
#define BT_TIMEOUT_PAUSED          (15 * 60 * 1000)
#define RECONNECT_INTERVAL 15000        // remembered-device reconnect attempt spacing
#define RECONNECT_FIRST_DELAY 3000      // wait for the BT stack before the first attempt
#define RECONNECT_MAX_ATTEMPTS 20       // ~5 min, matching BT_TIMEOUT_NEVER_CONNECTED
#define COMMAND_DISPLAY_DURATION 1500
#define SOUND_MODE_DISPLAY_DURATION 2000
#define OFF_DISPLAY_DURATION 2000
#define RETRY_INTERVAL 5000
#define RECOVERY_REARM_INTERVAL 60000
// Hardware settle time a codec needs between i2s->end() and i2s->begin(). This used to be a
// delay(200) inside recoverI2S(), which meant the one path that runs *because* something is
// already wrong also froze IR, the panel, the radio state machine and the watchdog feed. It is
// now waited out across loop() passes (see updateI2SRecovery()): same settle time, no stall.
#define I2S_RESET_SETTLE_MS 200
#define IR_DEBOUNCE_MS 80   // NEC repeats every 108ms; 80ms debounce gives reliable volume repeat without ghost presses
#define RAMP_STEP_INTERVAL 15
#define RAMP_TOTAL_STEPS MAX_VOLUME
// The hardware master-gain glide: a multi-step volume change is written to the DSP in 1 dB steps
// instead of one jump, so no single write is a large enough discontinuity to be heard as a pop.
// One 1 dB step per 10 ms is the same class of mechanism as the power-off fade (FADE_OUT_*), just
// faster: a 40 dB move takes 400 ms. A change of HARDWARE_GLIDE_DIRECT_STEPS or less is written
// once instead - 1 dB is inaudible, and gliding it would only add lag to a normal knob turn.
#define HARDWARE_GLIDE_STEP_MS 10
#define HARDWARE_GLIDE_STEP_STEPS 1
#define HARDWARE_GLIDE_DIRECT_STEPS 1
// 0 = no glide: every master change is a single write, as in every revision before the glide
// existed. The switch exists so "does the symptom survive with the glide off?" can be answered by
// a test rather than an argument.
#define HARDWARE_GLIDE_ENABLED 1
#define ANIM_FRAME_INTERVAL 100
#define METADATA_DELAY 2000
// How often a *changed* radio title may wake the sleeping panel. AVRCP only reports on track
// changes, but some ICY stations cycle two or three strings, which would keep the panel lit
// just as effectively as the raw repeats did. Set this to 0 to let every change wake the panel
// immediately - a station that cycles strings will then keep it lit.
#define RADIO_METADATA_WAKE_MIN_MS 20000
// How long a title may wait for a free panel before it is dropped. Selecting a station runs
// the RADIO banner and then the stream-info banner, so the first title of a session almost
// always arrives while the panel is owned by one of them.
#define METADATA_PENDING_MAX_MS 30000
#define PEER_NAME_SCROLL_DELAY 800
#define STANDBY_SCROLL_INTERVAL 10000
#define ERROR_CHECK_INTERVAL 10000
#define SCROLL_START_OFFSET -4
#define DISPLAY_SLEEP_TIMEOUT 5000
#define SETTINGS_SAVE_DEBOUNCE_MS 2000
#define DISPLAY_REFRESH_INTERVAL 100
// Fallback deadline for the boot animation, after which updatePowerSequence() calls
// finishBoot() regardless. It has to sit ABOVE the deepest boot path or the
// "fallback" is what actually ends a normal boot. A scroll runs (length + 5) frames,
// because scrollStep counts from SCROLL_START_OFFSET (-4) and stops one frame past the
// end; the sound-mode slide runs (length + 2) frames, one of which merely arms the
// hold, and the hold then rounds up to a whole frame (1200 ms is not a multiple of
// 130 ms). Worst case, from timers.hw.powerSequenceStart with the 8-segment SURROUND
// mode stored - these figures come from replaying the two animators' tick loops:
//   HELLO             10 frames x SCROLL_DELAY_FAST     200 ms = 2000 ms
//   BOOT_BT/BOOT_AUX   9 frames x SCROLL_DELAY_BOOT     250 ms = 2250 ms
//   sound mode        10 frames x SOUND_MODE_FRAME_MS   130 ms = 1300 ms (arms the hold)
//                      + SOUND_MODE_HOLD_MS rounded up          = 1300 ms
//   worst total, including 2 ms/loop of overhead               = 6918 ms
// The old 5000 ms was ~1.9 s SHORT, so the fallback fired before the animation
// finished on every boot. finishBoot() logs the real figure ("[N ms since power-on]")
// - re-read it on the hardware after changing any delay above.
#define BOOT_MAX_MS 9000
#define SOFT_STOP_DELAY_MS 100
#define VOLUME_UNIT_SETTLE_DELAY 800
#define VOLUME_UNIT_SLIDE_DELAY 120
#define VOLUME_UNIT_HOLD_TIME 1000
#define CHANNEL_NAME_DISPLAY_DURATION 1000

#define FADE_OUT_STEPS   20
#define FADE_OUT_INTERVAL 15

#define WDT_TIMEOUT_SEC 10

// set to 1 to print the Bluetooth/I2S library logs on the serial monitor; useful
// when chasing a disconnect, very verbose otherwise
#define BT_LIB_DEBUG_LOG 0

// OTA
#define BT_NAME_MAX 24  // longest configurable Bluetooth device name

#define SCROLL_DELAY_FAST     200
#define SCROLL_DELAY_BOOT     250
#define SCROLL_DELAY_STANDBY  300
#define SCROLL_DELAY_CHANNEL  160

#define SOUND_MODE_FRAME_MS   130
#define SOUND_MODE_HOLD_MS   1200
#define PEER_NAME_TIMEOUT_MS  5000

// Default Bluetooth device name; the live name lives in NVS (PREF_BT_NAME)
const char DEVICE_NAME[] = "BRAVA-Audio";

// Preferences (Settings)
Preferences preferences;
#define PREF_APP_NAME "hifi_audio"
#define PREF_VOL_MASTER "volMaster"
#define PREF_VOL_MASTER_AUX "volMasterAux"
#define PREF_VOL_FRONT "volFront"
#define PREF_VOL_SURR "volSurr"
#define PREF_VOL_CENTER "volCenter"
#define PREF_VOL_SUB "volSub"
#define PREF_BRIGHTNESS "brightness"
#define PREF_OP_MODE "opMode"
#define PREF_SOUND_MODE "soundMode"
#define PREF_POWER_STATE "isPowOn"
#define PREF_BT_NAME "btName"      // configurable Bluetooth device name
#define PREF_PEER_BDA "peerBda"    // remembered device address (pairing memory)
#define PREF_VOL_MASTER_RADIO "volMasterRad"
#define PREF_RADIO_STATION "radioStn"  // index into RADIO_STATIONS[]
#define PREF_CONFIG_VERSION "cfgVer"   // NVS layout version, see CURRENT_CONFIG_VERSION
// Bump this whenever a stored key changes meaning or disappears, and add the migration for
// the old value in ensureSettingsVersion(). The version is written back after every load, so
// a mismatch is visible in the log rather than silently producing wrong settings.
constexpr uint16_t CURRENT_CONFIG_VERSION = 1;
static uint16_t settingsConfigVersion = 0;  // what was actually found in NVS

// Pin Definitions
#define AMP_STANDBY_PIN 13
#define DSP_WP_PIN 14  // DSP write-protect line: held high at boot, released in UPDATE mode
#define IR_RECEIVE_PIN 17
#define HT16K33_SDA 4
#define HT16K33_SCL 16
#define SDA_PIN 21
#define SCL_PIN 22

// HT16K33 Display
#define HT16K33_I2C_ADDRESS 0x70

// I2C & DSP Definitions
#define I2C_CLOCK_SPEED 400000

// ADAU1401 SigmaDSP (28-bit core, 2 ADCs / 4 DACs) on the shared I2C bus (SDA 21 / SCL 22).
// Its 7-bit slave address is 0x34 | (ADDR1 << 1) | ADDR0, so the ADDR0/ADDR1 strap pins select
// 0x34-0x37 (0x68/0x69 to 0x6E/0x6F in 8-bit form). Both straps are tied low on this board,
// hence 0x34 - this is not the ADAU1466's 0x38-0x3B range, which straps differently.
#define DSP_PART_NAME "ADAU1401"
#define ADAU1401_I2C_ADDRESS 0x34  // 7-bit form, as Wire.beginTransmission() expects

// Parameter RAM cells of the SigmaStudio program running on the DSP. These are design-specific
// addresses (they must match the exported design), not fixed ADAU1401 silicon registers.
#define MASTER_VOLUME_REGISTER_ADDR 0x0000
#define FRONT_VOLUME_REGISTER_ADDR 0x0004  // front L/R pair in the design; the panel labels it "LR"
#define SURROUND_VOLUME_REGISTER_ADDR 0x0003
#define CENTER_VOLUME_REGISTER_ADDR 0x0002
#define SUB_VOLUME_REGISTER_ADDR 0x0001
#define MUX_SOUND_MODE_REGISTER_ADDR 0x00BD  // sound-mode selector, indexed by SOUND_MODE_PRESETS[]

#define PARAM_DATA_SIZE 4

// IR Command Definitions
#define IR_CMD_POWER 0x12
#define IR_CMD_MUTE 0x10
#define IR_CMD_VOL_UP_A 0x1A
#define IR_CMD_VOL_UP_B 0x19
#define IR_CMD_VOL_DOWN_A 0x1E
#define IR_CMD_VOL_DOWN_B 0x1D
#define IR_CMD_PLAY_PAUSE 0x0A
#define IR_CMD_NEXT 0x47
#define IR_CMD_PREV 0x46
#define IR_CMD_MODE_SWITCH 0x14
#define IR_CMD_SOUND_MODE 0x52
#define IR_CMD_CHANNEL_MODE 0x5E
#define IR_CMD_BRIGHTNESS 0x5B
#define IR_CMD_UPDATE 0x40
// MY_REMOTE_ADDRESS intentionally shares value 0x40 with IR_CMD_UPDATE
#define MY_REMOTE_ADDRESS 0x40

// Utility Macros
#define FRAMES(x) (sizeof(x) / sizeof(x[0]))

// --- State Enums ---
enum ChannelVolumeMode {
  CHANNEL_MASTER,
  CHANNEL_LR,  // front left/right pair (FRONT_VOLUME_REGISTER_ADDR)
  CHANNEL_SURROUND,
  CHANNEL_CENTER,
  CHANNEL_SUB
};
static_assert(CHANNEL_MASTER == 0 && CHANNEL_LR == 1 &&
              CHANNEL_SURROUND == 2 && CHANNEL_CENTER == 3 && CHANNEL_SUB == 4,
              "ChannelVolumeMode must match channelVolumes[] index order");

// MODE_BLUETOOTH/MODE_AUX keep values 0/1: they are what PREF_OP_MODE stores in NVS
enum OperatingMode { MODE_BLUETOOTH, MODE_AUX, MODE_RADIO, MODE_UPDATE };

enum PowerSequenceState {
  POWER_SEQ_OFF,
  POWER_SEQ_STARTING_RELAY,
  POWER_SEQ_ON,
  POWER_SEQ_STOPPING_MUTED
};

enum BootPhase {
  BOOT_PHASE_NONE,
  BOOT_PHASE_HELLO,
  BOOT_PHASE_INPUT,
  BOOT_PHASE_SOUND_MODE
};

enum SoundMode {
  SOUND_HIFI,
  SOUND_DTS,
  SOUND_MUSIC,
  SOUND_SURROUND_ENH,
  SOUND_PARTY,
  SOUND_MOVIE,
  SOUND_VOCAL
};

enum DisplayState {
  DISP_IDLE,
  DISP_SCROLLING,
  DISP_VOLUME,
  DISP_CHANNEL_INTRO,
  DISP_CHANNEL_ADJUST,
  DISP_SOUND_MODE,
  DISP_METADATA,
  DISP_ERROR,
  DISP_CONFIRM,  // the UPDATE two-key confirmation prompt owns the panel
  DISP_STANDBY
};

enum DisplayMode {
  DISPLAY_ERROR,
  DISPLAY_OFF,
  DISPLAY_CHANNEL,
  DISPLAY_MUTE,
  DISPLAY_BLUETOOTH,
  DISPLAY_AUX,
  DISPLAY_RADIO,
  DISPLAY_VOLUME,
  DISPLAY_UPDATE
};

const int NUM_SOUND_MODES = 7;

// --- State Structs ---
struct AudioState {
  ChannelVolumeMode currentChannelMode;
  int channelVolumes[5];
  bool isMuted;
  OperatingMode currentMode;
  SoundMode currentSoundMode;
  bool isRampingUp;
  int rampTargetVolume;
  int rampCurrentStep;
  bool settingsDirty;

  // channelVolumes[0] always holds the active master volume
  int sourceVolume[3];  // [MODE_BLUETOOTH], [MODE_AUX], [MODE_RADIO]

  bool isFadingOut;
  int  fadeOutStep;
  int  fadeOutStartVol;
};

struct SystemState {
  bool isPoweredOn;
  PowerSequenceState powerSeqState;
  bool i2cError;
  bool i2sError;
  bool i2cConnectionValid;
  uint8_t i2cRetryCount;
  uint8_t i2sRetryCount;
  BootPhase bootPhase;
  bool otaActive;         // true while ArduinoOTA has taken the system over
  bool otaTransferActive; // true only while a firmware transfer is in flight
  bool wifiReady;         // true while WiFi + the OTA server are up (UPDATE mode)
};

struct TimerState {
  // --- Bluetooth ---
  struct {
    unsigned long connectionTimeout;
    unsigned long disconnectTime;
    unsigned long pausedTime;
    bool hasEverConnected;
    unsigned long metadataDelayStart;
    unsigned long peerNameScrollStart;
    unsigned long lastReconnectAttempt;  // pairing-memory reconnect pacing
    uint8_t reconnectAttempts;
  } bt;

  // --- Display animations & UI ---
  struct {
    unsigned long channelModeStart;
    unsigned long lastBlink;
    unsigned long lastBTBlink;
    unsigned long auxDisplayStart;
    unsigned long commandDisplayStart;
    unsigned long soundModeDisplayStart;
    unsigned long powerOff;
    unsigned long lastScroll;
    unsigned long lastAnim;
    unsigned long lastSoundModeAnim;
    unsigned long soundModeHoldStart;
    unsigned long lastStandbyScroll;
    unsigned long lastDisplayUpdate;
    unsigned long volumeAdjustTime;
    unsigned long lastVolumeUnitAnim;
    unsigned long volumeUnitHoldStart;
    unsigned long channelIntroStart;
    unsigned long lastChannelBlink;
    unsigned long lastUpdateKeyTime;
  } display;

  // --- Hardware / recovery ---
  struct {
    unsigned long lastI2CRetry;
    unsigned long lastI2SRetry;
    unsigned long lastIR;
    unsigned long lastRampStep;
    unsigned long lastGlideStep;  // hardware master-gain glide, see startHardwareGlide()
    unsigned long lastErrorCheck;
    unsigned long powerSequenceStart;
    unsigned long lastFadeStep;
    unsigned long lastRecoveryRearm;
  } hw;

  // --- Settings persistence ---
  struct {
    unsigned long lastSave;
  } prefs;
};

struct DisplayContext {
  DisplayState uiState;
  bool channelModeActive;
  bool blinkState;
  bool btBlinkState;
  bool auxRampUpComplete;
  uint8_t brightnessLevel;
  uint8_t standbyBrightness;
  bool showingCommand;
  bool showingSoundMode;
  bool showOffDisplay;
  bool wasConnected;
  bool rampUpPending;

  bool isScrolling;
  const uint16_t *scrollMsg;
  uint8_t scrollLength;
  int scrollStep;
  int scrollDelay;

  bool isChannelAnimating;
  int channelAnimStep;
  const uint16_t (*currentChannelAnim)[2];
  int currentChannelAnimFrames;

  bool isSoundModeAnimating;
  bool soundModeHolding;
  const uint16_t *soundModeMsg;
  uint8_t soundModeMsgLength;
  int soundModeStep;
  int soundModeDelay;
  int soundModeBlinkCount;
  bool soundModeBlinkState;

  bool metadataDisplayPending;
  bool peerNamePending;
  char metadataBuffer[METADATA_BUFFER_SIZE];
  uint16_t metadataSegments[METADATA_BUFFER_SIZE];
  uint8_t metadataLength;

  // F12: one-shot "codec + sample rate" banner shown after the connect sequence
  bool codecInfoPending;
  uint16_t codecInfoSegments[32];  // room for "CAPL AAC+ 48K 44.1K" and the BT banner

  uint16_t cachedSegments[4];
  uint8_t cachedBrightness;
  bool forceRefresh;
  unsigned long lastActivityTime;
  bool isSleeping;
  bool displayPresent;  // false when the HT16K33 never answered at startup

  bool isVolumeUnitAnimating;
  bool volumeUnitPending;
  bool volumeUnitHolding;
  uint8_t volumeUnitStep;
  uint16_t volumeUnitSegments[6];

  bool isChannelIntroActive;
  uint8_t channelIntroPhase;
  uint16_t channelScrollBuffer[8];
  uint8_t channelScrollLength;

  bool channelBlinkActive;
  bool channelBlinkState;

  bool channelAnimPendingIntro;
};

// --- Global State Objects ---
AudioState audioState = {CHANNEL_MASTER,
                         {20, MAX_VOLUME, MAX_VOLUME, MAX_VOLUME, MAX_VOLUME},
                         false,
                         MODE_BLUETOOTH,
                         SOUND_HIFI,
                         false,
                         0,
                         0,
                         false,
                         {40, 40, 40}, // sourceVolume: [MODE_BLUETOOTH], [MODE_AUX], [MODE_RADIO]
                         false, 0, 0};  // isFadingOut, fadeOutStep, fadeOutStartVol

SystemState systemState = {true, POWER_SEQ_OFF, false, false, false, 0, 0, BOOT_PHASE_NONE};
TimerState timers = {};
DisplayContext displayState =
    {};

// lock-free atomic read/write on ESP32 (Xtensa 32-bit atomics; bool is 32-bit)
std::atomic<bool> newMetadataAvailable(false);
// spinlock protects the buffer shared between the BT task and the main loop
portMUX_TYPE metadataMux = portMUX_INITIALIZER_UNLOCKED;
char metadataPendingBuffer[METADATA_BUFFER_SIZE];

#define PEER_NAME_BUFFER_SIZE 32
uint16_t peerNameSegments[PEER_NAME_BUFFER_SIZE];
uint8_t peerNameLength = 0;
char lastPeerName[PEER_NAME_BUFFER_SIZE] = {0};
std::atomic<bool> newPeerNameAvailable(false);
portMUX_TYPE peerNameMux = portMUX_INITIALIZER_UNLOCKED;
char peerNamePendingBuffer[PEER_NAME_BUFFER_SIZE];

static_assert(PEER_NAME_BUFFER_SIZE <= METADATA_BUFFER_SIZE,
              "publishText() stages into METADATA_BUFFER_SIZE bytes");

// Hands a string from a Bluetooth/audio callback to the consumer in loop() (Core 1).
//
// portENTER_CRITICAL() takes a spinlock that masks interrupts on the calling core, so it must
// cover the shared-buffer write and nothing else. All three of these callbacks used to run
// snprintf() *inside* the lock, holding interrupts off for the whole format-and-copy - from
// exactly the tasks (AVRCP, ICY stream) where a long mask is least affordable. The bounded
// copy happens into a local first; the lock then guards a plain memcpy().
static void publishText(char *dest, size_t destSize, portMUX_TYPE *mux,
                        std::atomic<bool> &flag, const char *src) {
  if (src == nullptr || destSize == 0) {
    return;
  }

  char staged[METADATA_BUFFER_SIZE];
  const size_t maxLen = destSize - 1;  // always leave room for the terminator
  size_t len = 0;
  while (len < maxLen && src[len] != '\0') {
    staged[len] = src[len];
    len++;
  }
  staged[len] = '\0';

  portENTER_CRITICAL(mux);
  memcpy(dest, staged, len + 1);
  portEXIT_CRITICAL(mux);

  // release-store: the consumer's acquire-load sees the buffer write above
  flag.store(true, std::memory_order_release);
}

// the sample-rate callback runs on the BT task; it only publishes the rate, and
// loop() (Core 1) applies it alongside every other I2S/DSP access
std::atomic<uint32_t> pendingSampleRate(0);

// --- Bluetooth identity & pairing memory (F13) ---
// The device name is configurable and persisted; the last peer address is remembered
// so the box can offer a reconnect after a power cycle. The library's own NVS copy
// cannot be used for this: BluetoothA2DPCommon::end() calls clean_last_connection(),
// and this sketch calls end() on every AUX switch, power-off and UPDATE entry.
char btDeviceName[BT_NAME_MAX + 1] = {0};  // filled by loadSettings() from DEVICE_NAME/NVS
esp_bd_addr_t rememberedPeer = {0};
bool haveRememberedPeer = false;

// mode active before MODE_UPDATE; persisted instead of the transient MODE_UPDATE value
static OperatingMode preUpdateMode = MODE_BLUETOOTH;

// WiFi/OTA lifecycle (only up inside UPDATE mode); the panel uses these to show
// whether the OTA server is up, still connecting, or never answered
bool wifiConnecting = false;
bool wifiConnectFailed = false;

// --- Internet radio (MODE_RADIO) ---
// The classic ESP32 has one radio shared by WiFi and Bluetooth, so radio is a SOURCE
// like AUX, not something that runs beside A2DP: entering it ends the A2DP sink and
// brings WiFi up, leaving it does the reverse (the same pattern UPDATE mode uses).
// WiFi credentials are the ones from ota_config.h (OTA_WIFI_SSID / OTA_WIFI_PASSWORD).
//
// Decoding is ESP8266Audio's Helix AAC decoder (plain http). It runs on the main task and
// writes PCM into the SAME ESP_I2S instance the A2DP sink uses, so there is no I2S
// ownership handover: the stream's sample rate goes through updateSampleRate().
struct RadioStation {
  const char *name;  // full name, for the serial log
  const char *code;  // up to 4 chars painted on the panel via getSegment()
  const char *url;   // http:// only: AudioFileSourceICYStream does not do TLS
  const char *info;  // codec + stream bitrate, e.g. "AAC+ 48K" - see showRadioInfo()
};

// Every URL here answered 200 + Content-Type: audio/aac or audio/aacp to a plain
// http:// GET. Check a new one with:
//   curl -A WinampMPEG/5.09 -sS -D - -o NUL <url>
// The user-agent matters for some hosts (SomaFM answers 403 to curl's own UA), and
// https:// cannot be used at all: AudioFileSourceICYStream has no TLS. A dead entry
// shows up as "noSt" on the panel after RADIO_FAIL_LIMIT failed opens.
//
// This build links ONLY the Helix AAC decoder, so every entry must be AAC / AAC+ -
// see the notes under the table for what that costs. The panel shows each station's
// 4-character code while it connects and for a moment after NEXT/PREV, because it
// cannot render a full name.
const RadioStation RADIO_STATIONS[] = {
    // --- Kenya: the majors, all AAC / AAC+ over plain http (Radio Africa, Royal Media
    // and Mediamax on StreamGuys). Verified 2026-10-03: 200 + audio/aac|aacp ---
    {"Citizen 106.7", "CTZN", "http://radiocitizen-atunwadigital.streamguys1.com/radiocitizen", "AAC-LC 130K"},
    {"Kiss 100", "KISS", "http://kiss100fm-atunwadigital.streamguys1.com/kiss100fm", "AAC-LC 64K"},
    {"Radio Jambo", "JAMB", "http://radiojambo-atunwadigital.streamguys1.com/radiojambo", "AAC-LC 65K"},
    {"Homeboyz 103.5", "HYBZ", "http://homeboyzradio-atunwadigital.streamguys1.com/homeboyzradio", "AAC-LC 65K"},
    {"Hot 96", "HOT", "http://hot96-atunwadigital.streamguys1.com/hot96", "AAC-LC 50K"},
    {"Kameme FM", "KAME", "http://kamemefm-atunwadigital.streamguys1.com/kamemefm", "AAC-LC 128K"},
    {"Milele FM", "MILE", "http://milelefm-atunwadigital.streamguys1.com/milelefm", "AAC-LC 128K"},
    {"Inooro FM", "INOO", "http://inoorofm-atunwadigital.streamguys1.com/inoorofm", "AAC-LC 66K"},
    {"Ramogi FM", "RAMO", "http://ramogifm-atunwadigital.streamguys1.com/ramogifm", "AAC-LC 67K"},
    {"Musyi FM", "MUSY", "http://musyifm-atunwadigital.streamguys1.com/musyifm", "AAC-LC 68K"},
    {"Mulembe FM", "MULE", "http://mulembefm-atunwadigital.streamguys1.com/mulembefm", "AAC-LC 66K"},
    {"Wimwaro FM", "WIMW", "http://wimwarofm-atunwadigital.streamguys1.com/wimwarofm", "AAC-LC 67K"},
    {"Chamgei FM", "CHAM", "http://chamgeifm-atunwadigital.streamguys1.com/chamgeifm", "AAC-LC 67K"},
    {"Mayian FM", "MAYI", "http://mayianfm-atunwadigital.streamguys1.com/mayianfm", "AAC-LC 128K"},

    // --- AAC+ (HE-AAC with SBR). These need the patched Helix PCM output buffer: stock
    // ESP8266Audio 2.4.1 allocated half of what Helix writes for an SBR frame (4096 B for
    // 8192 B of samples) and corrupted the heap on every frame. See CODE_REVIEW.md B28.
    // Verified 2026-10-03 (200 + audio/aac|aacp) ---
    {"LBC News UK", "LBC", "http://media-ice.musicradio.com/LBCUK", "AAC+ 48K"},
    {"Smooth London", "SMTH", "http://media-the.musicradio.com/SmoothLondon", "AAC+ 48K"},
    {"Capital Xtra", "CXT", "http://media-the.musicradio.com/CapitalXTRALondon", "AAC+ 48K"},

    // --- US: iHeart's revma edge. With no suffix the path serves HE-AAC; the ".mp3" form is
    // MP3, which this build cannot decode. IDs were taken from the iHeart station dataset and
    // each stream was confirmed by its own icy-name. Verified 2026-10-04 ---
    {"Z100 (WHTZ)", "Z100", "http://stream.revma.ihrhls.com/zc1469", "AAC+ 48K"},
    {"KIIS-FM 102.7", "KIIS", "http://stream.revma.ihrhls.com/zc185", "AAC+ 48K"},
    {"104.3 MYfm (KBIG)", "KBIG", "http://stream.revma.ihrhls.com/zc173", "AAC+ 48K"},
    {"106.7 Lite FM (WLTW)", "LITE", "http://stream.revma.ihrhls.com/zc1477", "AAC+ 48K"},

    // --- UK: Global's icecast edge, same platform as LBC/Smooth/Capital Xtra above.
    // "RadioX" on its own 404s - the London mount is the one that exists ---
    {"Capital London", "CAPL", "http://media-ice.musicradio.com/Capital", "AAC+ 48K"},
    {"Heart London", "HRT", "http://media-ice.musicradio.com/HeartLondon", "AAC+ 48K"},
    {"Classic FM", "CLAS", "http://media-ice.musicradio.com/ClassicFM", "AAC+ 48K"},
    {"Radio X London", "RADX", "http://media-ice.musicradio.com/RadioXLondon", "AAC+ 48K"},
};
const uint8_t NUM_RADIO_STATIONS = sizeof(RADIO_STATIONS) / sizeof(RADIO_STATIONS[0]);

// Notes kept for the next person:
//  - This build links ONLY the Helix AAC decoder, so no MP3 station can play. The
//    previous 42-station MP3 table (SomaFM, the Radio France MP3 feeds, NPO, the UK
//    Global MP3 feeds, the Kenyan MP3 stations, KEXP, Radio Paradise MP3, ...) is
//    archived with its URLs in CODE_REVIEW.md. Restoring MP3 needs libmad back, which
//    does not fit next to Helix AAC on min_spiffs (measured 2026-10-03: 16.8 KB over
//    with the Helix MP3 decoder, 66.4 KB over with libmad).
//  - BBC 1Xtra and Air1 (K216EM) stay impossible even with AAC: they are HTTPS + HLS
//    only, so they need a TLS-capable source and an HLS demuxer, not another codec.
//  - "noSt" on the panel after RADIO_FAIL_LIMIT failed opens means this station is not
//    answering - which is also what an MP3 entry in this table would look like.
//  - The Radio France 192 kbps feeds and Radio Paradise's 320 kbps AAC are deliberately
//    NOT in the table: they decode fine (AAC-LC, no SBR) but run at 24-40 KB/s, so the
//    16 KB stream buffer goes dry, the decoder stops and the sketch reconnects in a loop.
//    Retrying them needs a larger buffer, which this board's heap cannot spare.

enum RadioState {
  RADIO_IDLE,             // radio source not active
  RADIO_WIFI_CONNECTING,
  RADIO_WIFI_FAILED,      // retried every RADIO_RETRY_MS
  RADIO_CONNECTING,       // WiFi up, opening the stream / filling the buffer
  RADIO_STREAMING
};

#define RADIO_RETRY_MS 15000
#define RADIO_STREAM_TIMEOUT_MS 20000  // no audio this long after opening the stream: retry
#define RADIO_BUFFER_BYTES 16384       // ~2 s at 64 kbps AAC+; 32 KB left no room for the AAC decoder
#define RADIO_AAC_MIN_BLOCK (60 * 1024) // sizeof(PSInfoSBR)=50,788 + the generator's 5.7 KB, one block
#define RADIO_MIN_FRAMES 8192          // decoded frames before the stream counts as audible
#define RADIO_DROP_MS 6000             // no decoded audio this long while STREAMING: reconnect
#define RADIO_OUT_FRAMES 256           // PCM frames collected before one i2s->write()
#define RADIO_FAIL_LIMIT 3             // failed opens before the panel says "noSt"
#define RADIO_SCAN_SETTLE_MS 700       // hold NEXT/PREV to browse; connect once it goes quiet
#define RADIO_REOPEN_DELAY_MS 5000     // RADIO_CONNECTING waits this long before re-opening
#define RADIO_REOPEN_FAST_TRACK_MS (RADIO_REOPEN_DELAY_MS - 500)  // "reopen on the next pass"
// The ICY source's own reconnect budget - see the SetReconnect() call in
// radioConnectStationBlocking(). AudioGeneratorAAC treats ANY zero-length read as end-of-stream
// and clears its running flag for good, and the source returns that zero after only 500 ms
// without socket data (having closed the connection first). Its internal retry is what turns such
// a gap back into data instead of a fatal EOF, and it is disabled by default (reconnectTries = 0).
// Kept small because this runs from loop(): the worst case is the 500 ms wait plus two tries of
// (delay + one open()) when the station is genuinely unreachable.
#define RADIO_RECONNECT_TRIES 2
#define RADIO_RECONNECT_DELAY_MS 150
// The AAC decoder needs ~83 KB of contiguous heap, which on this chip only exists if the
// Bluetooth controller hands its own memory back (a2dp_sink->end(true)). That release is
// irreversible for the rest of the power session, so once radio has been visited ANY later
// switch into Bluetooth - including one made from AUX - saves settings and restarts the
// board. Set this to 0 to keep the Bluetooth memory instead: mode changes then never
// restart, but the decoder's ~83 KB usually no longer fits and stations report noSt.
#define RADIO_RELEASE_BT_MEMORY 1

AudioFileSourceICYStream *radioSrc = nullptr;
AudioFileSourceBuffer *radioBuf = nullptr;
AudioGeneratorAAC *radioAac = nullptr;
// Station browsing (hold NEXT/PREV). While this is set, updateRadio() only walks the table
// and repaints codes; the stream is opened once the key has been quiet for
// RADIO_SCAN_SETTLE_MS. See radioScanStep() and radioChangeStation().
static bool radioScanActive = false;
static unsigned long radioScanSettleAt = 0;
// Why the last station attempt failed. The panel shows a distinct code per cause once
// RADIO_FAIL_LIMIT is reached and the log names it: "noSt" alone could not tell a dead
// station from an exhausted heap.
enum RadioFailReason : uint8_t {
  RADIO_REASON_NONE = 0,
  RADIO_REASON_WIFI,     // no link                -> noFI
  RADIO_REASON_STATION,  // HTTP/ICY open refused  -> noSt
  RADIO_REASON_DECODER,  // decoder would not run  -> AAC
  RADIO_REASON_MEMORY,   // allocation refused     -> MEM
  RADIO_REASON_STALL,    // stream died mid-play   -> STAL
};
static RadioFailReason radioFailReason = RADIO_REASON_NONE;
RadioState radioState = RADIO_IDLE;
uint8_t radioStation = 0;
unsigned long radioStateSince = 0;
unsigned long radioStalledSince = 0;
uint32_t radioLastFrames = 0;
uint8_t radioFailCount = 0;  // consecutive failed opens for the current station
// true once the Bluetooth controller memory has been handed back to the heap for the
// radio; it cannot be re-acquired at runtime, so going back to Bluetooth reboots
bool radioBtMemFreed = false;

// Decoder timing instrumentation. AudioGeneratorAAC::loop() is *expected* to return promptly
// because RadioI2SOutput::ConsumeSample() refuses samples once its block is full, but that
// backpressure contract belongs to the library, not to this sketch: one long call is what
// starves the watchdog, the panel and IR. Rather than capping the call with an arbitrary
// iteration count - which would silently drop audio if the cap were wrong - the real cost of
// every call is measured here and surfaced in the `info` console. RADIO_LOOP_WARN_US is the
// "this is a stall, not a decode" line.
#define RADIO_LOOP_WARN_US 100000UL    // 100 ms
static uint32_t radioMaxLoopUs = 0;    // worst single decoder loop() call this session
static uint32_t radioLongLoopCount = 0;  // calls that overran RADIO_LOOP_WARN_US

// --- Component Objects ---
Adafruit_AlphaNum4 display = Adafruit_AlphaNum4();
I2SClass *i2s = nullptr;
BluetoothA2DPSink *a2dp_sink = nullptr;

// --- A2DP Output Adapter ---
// The sink writes PCM into a Print from the Bluetooth data callback, and its
// i2s_write_data() loop is `while (open > 0)` with A2DP_I2S_MAX_WRITE_DELAY_MS = 0
// and no error handling: a write reporting 0 bytes spins forever inside the
// Bluetooth task, the ACL link stops being serviced and the phone drops the link a
// few seconds later. Reporting the requested length keeps that loop terminating;
// short writes are counted so loop() can report them.
std::atomic<uint32_t> i2sShortWrites(0);

class A2DPOutputAdapter : public Print {
 public:
  void setTarget(I2SClass &targetSink) { target = &targetSink; }

  size_t write(const uint8_t *data, size_t len) override {
    if (target != nullptr && target->write(data, len) != len) {
      i2sShortWrites.fetch_add(1, std::memory_order_relaxed);
    }
    return len;
  }

  size_t write(uint8_t b) override { return write(&b, 1); }

 private:
  I2SClass *target = nullptr;
};

A2DPOutputAdapter a2dpOutput;

// --- Gain Table ---
// true logarithmic taper: gain(n) = 10^((n - GAIN_UNITY_STEP) / 20), 1 dB per step. Step
// GAIN_UNITY_STEP is unity and MAX_VOLUME is the top of the range, so the taper reaches full
// scale (0 dB) and never exceeds it: a source already near full scale would otherwise be pushed
// into clipping by the DSP. GAIN_UNITY_STEP is also what the panel's dB label is derived from -
// keep the two in mind together, they used to disagree when the top of the table moved.
#define GAIN_UNITY_STEP 60
static_assert(GAIN_UNITY_STEP == MAX_VOLUME,
              "the volume taper must top out at 0 dB (full scale), not above it");
// PROGMEM is a no-op on ESP32; const data already resides in flash
const float gainTable[MAX_VOLUME + 1] = {
    0.000000f,  // step  0: mute
    0.001122f,  // step  1: -59 dB
    0.001259f,  // step  2: -58 dB
    0.001413f,  // step  3: -57 dB
    0.001585f,  // step  4: -56 dB
    0.001778f,  // step  5: -55 dB
    0.001995f,  // step  6: -54 dB
    0.002239f,  // step  7: -53 dB
    0.002512f,  // step  8: -52 dB
    0.002818f,  // step  9: -51 dB
    0.003162f,  // step 10: -50 dB
    0.003548f,  // step 11: -49 dB
    0.003981f,  // step 12: -48 dB
    0.004467f,  // step 13: -47 dB
    0.005012f,  // step 14: -46 dB
    0.005623f,  // step 15: -45 dB
    0.006310f,  // step 16: -44 dB
    0.007079f,  // step 17: -43 dB
    0.007943f,  // step 18: -42 dB
    0.008913f,  // step 19: -41 dB
    0.010000f,  // step 20: -40 dB
    0.011220f,  // step 21: -39 dB
    0.012589f,  // step 22: -38 dB
    0.014125f,  // step 23: -37 dB
    0.015849f,  // step 24: -36 dB
    0.017783f,  // step 25: -35 dB
    0.019953f,  // step 26: -34 dB
    0.022387f,  // step 27: -33 dB
    0.025119f,  // step 28: -32 dB
    0.028184f,  // step 29: -31 dB
    0.031623f,  // step 30: -30 dB
    0.035481f,  // step 31: -29 dB
    0.039811f,  // step 32: -28 dB
    0.044668f,  // step 33: -27 dB
    0.050119f,  // step 34: -26 dB
    0.056234f,  // step 35: -25 dB
    0.063096f,  // step 36: -24 dB
    0.070795f,  // step 37: -23 dB
    0.079433f,  // step 38: -22 dB
    0.089125f,  // step 39: -21 dB
    0.100000f,  // step 40: -20 dB
    0.112202f,  // step 41: -19 dB
    0.125893f,  // step 42: -18 dB
    0.141254f,  // step 43: -17 dB
    0.158489f,  // step 44: -16 dB
    0.177828f,  // step 45: -15 dB
    0.199526f,  // step 46: -14 dB
    0.223872f,  // step 47: -13 dB
    0.251189f,  // step 48: -12 dB
    0.281838f,  // step 49: -11 dB
    0.316228f,  // step 50: -10 dB
    0.354813f,  // step 51: -9 dB
    0.398107f,  // step 52: -8 dB
    0.446684f,  // step 53: -7 dB
    0.501187f,  // step 54: -6 dB
    0.562341f,  // step 55: -5 dB
    0.630957f,  // step 56: -4 dB
    0.707946f,  // step 57: -3 dB
    0.794328f,  // step 58: -2 dB
    0.891251f,  // step 59: -1 dB
    1.000000f,  // step 60: 0 dB (full scale)
};

// The dB a given volume step actually plays, on the same scale as gainTable[] (step
// GAIN_UNITY_STEP and MAX_VOLUME are both 0 dB). Every dB label on the panel must come from
// here: this arithmetic used to be duplicated in four places, and three of them kept showing
// the old "0 dB at maximum" scale after the table moved, so the steady display disagreed with
// the unit animation by exactly 3 dB at every volume.
static inline int volumeStepToDb(int volIndex) { return volIndex - GAIN_UNITY_STEP; }

// --- 14-Segment (HT16K33 Alphanumeric) Bit Definitions ---
// Adafruit_AlphaNum4 / HT16K33 14-segment bitmask layout:
//   Bit 0  = A  (top)
//   Bit 1  = B  (top-right)
//   Bit 2  = C  (bottom-right)
//   Bit 3  = D  (bottom)
//   Bit 4  = E  (bottom-left)
//   Bit 5  = F  (top-left)
//   Bit 6  = G1 (middle-left)
//   Bit 7  = G2 (middle-right)
//   Bit 8  = H  (upper-left diagonal)
//   Bit 9  = I  (upper vertical)
//   Bit 10 = J  (upper-right diagonal)
//   Bit 11 = K  (lower-left diagonal)
//   Bit 12 = L  (lower vertical)
//   Bit 13 = M  (lower-right diagonal)

#define SEG14_A   0x0001
#define SEG14_B   0x0002
#define SEG14_C   0x0004
#define SEG14_D   0x0008
#define SEG14_E   0x0010
#define SEG14_F   0x0020
#define SEG14_G1  0x0040
#define SEG14_G2  0x0080
#define SEG14_H   0x0100
#define SEG14_I   0x0200
#define SEG14_J   0x0400
#define SEG14_K   0x0800
#define SEG14_L   0x1000
#define SEG14_M   0x2000

// --- Display Segments (14-segment encodings) ---
const uint16_t SEG_SPACE   = 0x0000;
const uint16_t SEG_DASH    = SEG14_G1 | SEG14_G2;
const uint16_t SEG_PLUS    = SEG14_G1 | SEG14_G2 | SEG14_I | SEG14_L;  // "+" = bar + stem
const uint16_t SEG_0       = SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_E | SEG14_F;
const uint16_t SEG_1       = SEG14_B | SEG14_C;
const uint16_t SEG_2       = SEG14_A | SEG14_B | SEG14_D | SEG14_E | SEG14_G1 | SEG14_G2;
const uint16_t SEG_3       = SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_G2;
const uint16_t SEG_4       = SEG14_B | SEG14_C | SEG14_F | SEG14_G1 | SEG14_G2;
const uint16_t SEG_5       = SEG14_A | SEG14_C | SEG14_D | SEG14_F | SEG14_G1 | SEG14_G2;
const uint16_t SEG_6       = SEG14_A | SEG14_C | SEG14_D | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
const uint16_t SEG_7       = SEG14_A | SEG14_B | SEG14_C;
const uint16_t SEG_8       = SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
const uint16_t SEG_9       = SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_F | SEG14_G1 | SEG14_G2;

const uint16_t SEG_A_CUST  = SEG14_A | SEG14_B | SEG14_C | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
const uint16_t SEG_B_CUST  = SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_G2 | SEG14_I | SEG14_L;
const uint16_t SEG_C_CAP   = SEG14_A | SEG14_D | SEG14_E | SEG14_F;
const uint16_t SEG_D_CUST  = SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_I | SEG14_L;
const uint16_t SEG_E_CUST  = SEG14_A | SEG14_D | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
const uint16_t SEG_F_CUST  = SEG14_A | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
const uint16_t SEG_H       = SEG14_B | SEG14_C | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
const uint16_t SEG_X       = SEG14_H | SEG14_J | SEG14_K | SEG14_M;
const uint16_t SEG_I_CUST  = SEG14_A | SEG14_D | SEG14_I | SEG14_L;
const uint16_t SEG_L_CUST  = SEG14_D | SEG14_E | SEG14_F;
const uint16_t SEG_M       = SEG14_A | SEG14_B | SEG14_C | SEG14_E | SEG14_F | SEG14_H | SEG14_J;
const uint16_t SEG_N       = SEG14_B | SEG14_C | SEG14_E | SEG14_F | SEG14_H | SEG14_M;
const uint16_t SEG_O       = SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_E | SEG14_F;
const uint16_t SEG_P       = SEG14_A | SEG14_B | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
const uint16_t SEG_R_CUST  = SEG14_A | SEG14_B | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2 | SEG14_K;
const uint16_t SEG_S_CUST  = SEG14_A | SEG14_C | SEG14_D | SEG14_F | SEG14_G1 | SEG14_G2;
const uint16_t SEG_T_CUST  = SEG14_A | SEG14_I | SEG14_L;
const uint16_t SEG_U_CUST  = SEG14_B | SEG14_C | SEG14_D | SEG14_E | SEG14_F;
const uint16_t SEG_V_CUST  = SEG14_E | SEG14_F | SEG14_K | SEG14_J;
const uint16_t SEG_Y_CUST  = SEG14_B | SEG14_F | SEG14_G1 | SEG14_G2 | SEG14_L;
const uint16_t SEG_h       = SEG14_C | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
const uint16_t SEG_b       = SEG14_C | SEG14_D | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
const uint16_t SEG_d       = SEG14_B | SEG14_C | SEG14_D | SEG14_E | SEG14_G1 | SEG14_G2;
// Lowercase n/o in the same lower-half style as SEG_h/SEG_b/SEG_d. The status labels used
// SEG_N/SEG_O, which are capitals, so "noFI"/"noSt" lit up as "NOFI"/"NOST" on the panel.
const uint16_t SEG_n       = SEG14_C | SEG14_E | SEG14_G1 | SEG14_G2;
const uint16_t SEG_o       = SEG14_C | SEG14_D | SEG14_E | SEG14_G1 | SEG14_G2;

// --- Text & Animation Segments ---
const uint16_t HELLO[] = {SEG_H, SEG_E_CUST, SEG_L_CUST, SEG_L_CUST, SEG_O};
const uint16_t PAUSE[] = {SEG_P, SEG_A_CUST, SEG_U_CUST, SEG_S_CUST, SEG_E_CUST};
const uint16_t PLAY[] = {SEG_P, SEG_L_CUST, SEG_A_CUST, SEG_Y_CUST};
const uint16_t CONNECT[] = {SEG_C_CAP,  SEG_O,     SEG_N,     SEG_N,
                            SEG_E_CUST, SEG_C_CAP, SEG_T_CUST};
const uint16_t STANDBY[] = {SEG_S_CUST, SEG_T_CUST, SEG_A_CUST, SEG_N,
                            SEG_D_CUST, SEG_B_CUST, SEG_Y_CUST};
const uint16_t NEXT_CMD[] = {SEG_N, SEG_E_CUST, SEG_X, SEG_T_CUST};
const uint16_t PREV_CMD[] = {SEG_P, SEG_R_CUST, SEG_E_CUST, SEG_V_CUST};
const uint16_t CH_LR[] = {SEG_L_CUST, SEG_R_CUST};
const uint16_t CH_SR[] = {SEG_S_CUST, SEG_R_CUST};
const uint16_t CH_CE[] = {SEG_C_CAP, SEG_E_CUST};
const uint16_t CH_SB[] = {SEG_S_CUST, SEG_B_CUST};
const uint16_t MODE_HIFI[] = {SEG_H, SEG_I_CUST, SEG_F_CUST, SEG_I_CUST};
const uint16_t MODE_DTS[] = {SEG_D_CUST, SEG_T_CUST, SEG_S_CUST};
const uint16_t MODE_MUSIC[] = {SEG_M, SEG_U_CUST, SEG_S_CUST, SEG_I_CUST,
                               SEG_C_CAP};
const uint16_t MODE_VOCAL[] = {SEG_V_CUST, SEG_O, SEG_C_CAP, SEG_A_CUST,
                               SEG_L_CUST};
const uint16_t MODE_SURROUND[] = {SEG_S_CUST, SEG_U_CUST, SEG_R_CUST,
                                  SEG_R_CUST, SEG_O,      SEG_U_CUST,
                                  SEG_N,      SEG_D_CUST};
const uint16_t MODE_PARTY[] = {SEG_P, SEG_A_CUST, SEG_R_CUST, SEG_T_CUST,
                               SEG_Y_CUST};
const uint16_t MODE_MOVIE[] = {SEG_M, SEG_O, SEG_V_CUST, SEG_I_CUST,
                               SEG_E_CUST};
const uint16_t ERR_I2C[] = {SEG_I_CUST, SEG_C_CAP, 0x0000, 0x0000};
const uint16_t ERR_I2S[] = {SEG_I_CUST, SEG_S_CUST, 0x0000, 0x0000};
const uint16_t ERR_GEN[] = {SEG_E_CUST, SEG_R_CUST, SEG_R_CUST, 0x0000};
const uint16_t MODE_UPDT_SEGS[] = {SEG_U_CUST, SEG_P, SEG_D_CUST, SEG_T_CUST};
const uint16_t CONF_SEGS[]      = {SEG_C_CAP, SEG_O, SEG_N, SEG_F_CUST};
const uint16_t BOOT_AUX[] = {SEG_A_CUST, SEG_U_CUST, SEG_X, 0x0000};
const uint16_t BOOT_BT[]  = {SEG_B_CUST, SEG_L_CUST, SEG_U_CUST, SEG_E_CUST};
const uint16_t BOOT_RADIO[] = {SEG_R_CUST, SEG_A_CUST, SEG_D_CUST, SEG_I_CUST, SEG_O};
const uint16_t OTA_SEGS[]  = {SEG_O, SEG_T_CUST, SEG_A_CUST, SEG_SPACE};
const uint16_t NO_WIFI_SEGS[] = {SEG_n, SEG_o, SEG_F_CUST, SEG_I_CUST};  // "noFI"
const uint16_t NO_STATION_SEGS[] = {SEG_n, SEG_o, SEG_S_CUST, SEG_T_CUST};  // "noSt"
// The other failure reasons (see RadioFailReason), so the panel says which one it was
const uint16_t AAC_FAIL_SEGS[] = {SEG_A_CUST, SEG_A_CUST, SEG_C_CAP, SEG_SPACE};  // "AAC "
const uint16_t MEM_FAIL_SEGS[] = {SEG_M, SEG_E_CUST, SEG_M, SEG_SPACE};           // "MEM "
const uint16_t STALL_SEGS[] = {SEG_S_CUST, SEG_T_CUST, SEG_A_CUST, SEG_L_CUST};   // "STAL"

// each frame is [left-digit, right-digit] 14-seg masks
const uint16_t ANIM_LR[4][2] = {
    {SEG14_F,                    0x0000},
    {SEG14_F | SEG14_E,          0x0000},
    {SEG14_F | SEG14_E | SEG14_D, SEG14_A},
    {SEG_L_CUST,                 SEG14_A | SEG14_F | SEG14_B}};
const uint16_t ANIM_SR[5][2] = {
    {SEG14_A,                         0x0000},
    {SEG14_A | SEG14_F,               0x0000},
    {SEG14_A | SEG14_F | SEG14_E,     0x0000},
    {SEG14_A | SEG14_F | SEG14_E | SEG14_G1, SEG14_B},
    {SEG14_A | SEG14_F | SEG14_E | SEG14_G1 | SEG14_G2, SEG14_B | SEG14_F}};
const uint16_t ANIM_CE[5][2] = {
    {SEG14_A,                         SEG14_D},
    {SEG14_A | SEG14_F,               SEG14_D | SEG14_E},
    {SEG14_A | SEG14_F | SEG14_G1,    SEG14_D | SEG14_E | SEG14_F},
    {SEG14_A | SEG14_F | SEG14_G1 | SEG14_D, SEG14_A | SEG14_D | SEG14_E | SEG14_F},
    {SEG14_A | SEG14_F | SEG14_G1 | SEG14_D, SEG14_A | SEG14_D | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2}};
const uint16_t ANIM_SB[5][2] = {
    {SEG14_A,                         SEG14_G1 | SEG14_G2},
    {SEG14_A | SEG14_F,               SEG14_G1 | SEG14_G2 | SEG14_D},
    {SEG14_A | SEG14_F | SEG14_E,     SEG14_G1 | SEG14_G2 | SEG14_D | SEG14_E},
    {SEG14_A | SEG14_F | SEG14_E | SEG14_G1, SEG14_A | SEG14_G1 | SEG14_G2 | SEG14_D | SEG14_E},
    {SEG14_A | SEG14_F | SEG14_E | SEG14_G1 | SEG14_G2, SEG14_A | SEG14_B | SEG14_G1 | SEG14_G2 | SEG14_D | SEG14_E | SEG14_F}};

// --- Sound Mode Presets ---
// PRESET_TRIM_USER = use the user's stored channel volume; any other value is a fixed trim
#define PRESET_TRIM_USER 0xFF

struct SoundModePreset {
  const uint16_t *segs;
  uint8_t length;
  uint8_t muxIndex;
  uint8_t front;
  uint8_t surround;
  uint8_t center;
  uint8_t sub;
};

// order must match the SoundMode enum (SOUND_HIFI .. SOUND_VOCAL)

// A fixed trim is an absolute step in the gainTable[] scale, not an offset from the user's
// channel volume: 60 is unity (0 dB) and 50 is -10 dB. Any value here has to be re-read whenever
// the taper's unity step moves - when the table was shifted +3 dB, MOVIE's three unity trims had
// to move with it (60 -> 57) or they would have become +3 dB. They are back at 60 now that the
// taper tops out at unity again.
const SoundModePreset SOUND_MODE_PRESETS[NUM_SOUND_MODES] = {
    {MODE_HIFI,     FRAMES(MODE_HIFI),     0, PRESET_TRIM_USER, PRESET_TRIM_USER, PRESET_TRIM_USER, PRESET_TRIM_USER},
    {MODE_DTS,      FRAMES(MODE_DTS),      1, PRESET_TRIM_USER, PRESET_TRIM_USER, PRESET_TRIM_USER, PRESET_TRIM_USER},
    {MODE_MUSIC,    FRAMES(MODE_MUSIC),    1, PRESET_TRIM_USER, PRESET_TRIM_USER, 50,               PRESET_TRIM_USER},
    {MODE_PARTY,    FRAMES(MODE_PARTY),    1, PRESET_TRIM_USER, 50,               PRESET_TRIM_USER, 60},
    {MODE_SURROUND, FRAMES(MODE_SURROUND), 1, 50,               60,               50,               50},
    {MODE_MOVIE,    FRAMES(MODE_MOVIE),    1, 60,               60,               60,               50},
    {MODE_VOCAL,    FRAMES(MODE_VOCAL),    0, PRESET_TRIM_USER, 50,               60,               50},
    
};
static_assert((int)FRAMES(SOUND_MODE_PRESETS) == NUM_SOUND_MODES,
              "SOUND_MODE_PRESETS must have exactly one entry per SoundMode");

// I2S Pin Configuration
const uint8_t I2S_SCK = 27;
const uint8_t I2S_WS = 25;
const uint8_t I2S_SDOUT = 26;
#define DEFAULT_SAMPLE_RATE 44100
uint32_t currentSampleRate = DEFAULT_SAMPLE_RATE;

// --- Forward Declarations ---
void setAmpStandby(bool standby);
void setUiState(DisplayState state);
void updateSampleRate(uint32_t rate);
bool isA2dpStreamActive();
// I20: the ticker owns these states
bool scrollOwnsDisplay();
void showCodecInfo();
void showRadioInfo();
void rememberPeerAddress();
// declared here because updateI2SRecovery() (much earlier in the file) resumes a Bluetooth
// source after a power-on that found the driver broken
void startBluetoothTimeout();
void handleSerialCli();
uint8_t buildSegments(const char *text, uint16_t *out, uint8_t maxLen);
const char *bdAddrToString(const uint8_t *bda);
uint16_t getSegment(char c);
void sample_rate_callback(uint16_t rate);
void peer_name_callback(char *peer_name);
void startScrollText(const uint16_t *msg, uint8_t length, int delayTime);
void startChannelAnimation(const uint16_t animation[][2], int frameCount,
                           int *volume);
void startSoundModeAnimation(const uint16_t *msg, uint8_t length);
void updateSoundModeAnimation();
void stopAllAnimations();
void markSettingsDirty();
void saveSettingsIfDirty();
bool setGainParameter(uint16_t register_addr, int step);
bool setMuxParameter(uint16_t register_addr, int index);
byte writeDSPRegister(uint16_t address, const byte *data_bytes, uint8_t size);
void restoreDSPState(bool keepMasterMuted = false);
bool radioActive();
void startRadio();
void stopRadio();
void updateRadio();
void radioChangeStation(int delta);
static void radioScanStep(int delta);
void stationCodeSegments(uint16_t *segments);
void showStationCode();
void restoreSourceAudioPath(OperatingMode mode);
void applySoundMode();
bool applySoundModeToDsp();
bool applySoundModeToDspChecked();
void finishBoot();
void powerOnSystem();
void powerOffSystem();
void updatePowerSequence();
void prepareVolumeUnitSegments(int volIndex);
void updateVolumeUnitAnimation();
void startChannelIntro();
void updateChannelIntro();
void updateChannelBlink();
void updateFadeOut();
void updateErrorDisplay();
void cancelFadeOut();
void i2cBusUnstick();
void configureTaskWatchdog();
bool isPlausibleText(const char *str, size_t maxLen);
bool sanitizeToAscii(const char *src, size_t srcMax, char *dst, size_t dstSize);
void showVolume(int volIndex);
void startVolumeRamp(int targetVolume);
bool startHardwareGlide(int targetStep);
void updateHardwareGlide();
int *getCurrentChannelVolume();
void setupOtaCallbacks();
void startOtaWifi();
void stopOtaWifi();
void updateOTA();
void enterOTAMode();

// --- Utility Functions ---

// Unmutes the amplifier by driving STB HIGH, mutes it by driving it LOW. It used to be
// released by switching the pin back to an input and letting the board's pull-up do the
// work, but a floating STB is not deterministic - it can sit in the undefined region and
// leave the amplifier muted, or let it oscillate. Both levels are now driven explicitly, so
// the state is never in question (the LOW drive already assumed the same 3.3 V rail).
void setAmpStandby(bool standby) {
  pinMode(AMP_STANDBY_PIN, OUTPUT);
  digitalWrite(AMP_STANDBY_PIN, standby ? LOW : HIGH);
}

// The only writer of displayState.uiState (I20). uiState is both the render mode and
// the ownership token, so funnelling it here keeps "who owns the panel" answerable in
// one place instead of twenty assignments.
void setUiState(DisplayState state) {
  if (displayState.uiState == state) {
    return;
  }
  DBG_PRINTF("UI: state %d -> %d\n", (int)displayState.uiState, (int)state);
  displayState.uiState = state;
}

// ASCII -> 14-segment glyphs for the 4-digit panel; returns the glyph count
uint8_t buildSegments(const char *text, uint16_t *out, uint8_t maxLen) {
  uint8_t n = 0;
  if (text == nullptr || out == nullptr) {
    return 0;
  }
  for (; text[n] != '\0' && n < maxLen; n++) {
    out[n] = getSegment(text[n]);
  }
  return n;
}

const char *bdAddrToString(const uint8_t *bda) {
  static char text[18];
  snprintf(text, sizeof(text), "%02X:%02X:%02X:%02X:%02X:%02X", bda[0], bda[1],
           bda[2], bda[3], bda[4], bda[5]);
  return text;
}

bool isPlausibleText(const char *str, size_t maxLen) {
  if (str == nullptr) {
    return false;
  }
  size_t len = 0;
  for (size_t i = 0; str[i] != '\0' && i < maxLen; i++) {
    uint8_t c = (uint8_t)str[i];
    if (c < 0x20 || c == 0x7F) {
      return false;
    }
    len++;
  }
  return len >= 2;
}

// ASCII replacement for a code point, '\0' to drop it, '?' when unmappable
char foldCodePoint(uint32_t code) {
  // 65 bytes: room for the terminator (never read); only indices 0..63 are used
  static const char LATIN1_FOLD[65] =
      "AAAAAAACEEEEIIII"   // U+00C0..U+00CF
      "DNOOOOOxOUUUUYPs"   // U+00D0..U+00DF
      "aaaaaaaceeeeiiii"   // U+00E0..U+00EF
      "dnooooo/ouuuuypy";  // U+00F0..U+00FF
  if (code >= 0x00C0 && code <= 0x00FF) {
    return LATIN1_FOLD[code - 0x00C0];
  }

  switch (code) {
  case 0x00A0: return ' ';
  case 0x00A9: return 'C';
  case 0x00AB: return '"';
  case 0x00B0: return 'o';
  case 0x00B7: return '*';
  case 0x00BB: return '"';
  case 0x00BF: return '?';
  case 0x0104: return 'A';
  case 0x0105: return 'a';
  case 0x0106: return 'C';
  case 0x0107: return 'c';
  case 0x010C: return 'C';
  case 0x010D: return 'c';
  case 0x0118: return 'E';
  case 0x0119: return 'e';
  case 0x011A: return 'E';
  case 0x011B: return 'e';
  case 0x0139: return 'L';
  case 0x013A: return 'l';
  case 0x013D: return 'L';
  case 0x013E: return 'l';
  case 0x0141: return 'L';
  case 0x0142: return 'l';
  case 0x0143: return 'N';
  case 0x0144: return 'n';
  case 0x0147: return 'N';
  case 0x0148: return 'n';
  case 0x0150: return 'O';
  case 0x0151: return 'o';
  case 0x0158: return 'R';
  case 0x0159: return 'r';
  case 0x015A: return 'S';
  case 0x015B: return 's';
  case 0x015E: return 'S';
  case 0x015F: return 's';
  case 0x0160: return 'S';
  case 0x0161: return 's';
  case 0x0164: return 'T';
  case 0x0165: return 't';
  case 0x016E: return 'U';
  case 0x016F: return 'u';
  case 0x0170: return 'U';
  case 0x0171: return 'u';
  case 0x0179: return 'Z';
  case 0x017A: return 'z';
  case 0x017B: return 'Z';
  case 0x017C: return 'z';
  case 0x017D: return 'Z';
  case 0x017E: return 'z';
  case 0x2013:
  case 0x2014:
  case 0x2015:
  case 0x2212: return '-';
  case 0x2018:
  case 0x2019:
  case 0x201A:
  case 0x201B:
  case 0x2032: return '\'';
  case 0x201C:
  case 0x201D:
  case 0x201E:
  case 0x201F:
  case 0x2033: return '"';
  case 0x2022: return '*';
  case 0x2026: return '.';
  case 0x2039: return '<';
  case 0x203A: return '>';
  case 0x20AC: return 'E';  // Euro sign
  case 0x2122: return 'T';  // Trademark
  default: break;
  }

  if (code >= 0x10000) {
    return '\0';  // astral plane (emoji) - drop instead of littering '?'
  }
  return '?';
}

// folds UTF-8 to displayable ASCII in dst; false when the source is not usable text
bool sanitizeToAscii(const char *src, size_t srcMax, char *dst, size_t dstSize) {
  if (src == nullptr || dst == nullptr || dstSize < 2) {
    return false;
  }
  dst[0] = '\0';

  size_t out = 0;
  size_t alnumCount = 0;
  bool sawNonAscii = false;

  for (size_t i = 0; src[i] != '\0' && i < srcMax && out + 1 < dstSize;) {
    const uint8_t c = (uint8_t)src[i];
    uint32_t code;
    size_t seqLen;

    if (c < 0x80) {
      code = c;
      seqLen = 1;
    } else if ((c & 0xE0) == 0xC0) {
      code = c & 0x1Fu;
      seqLen = 2;
    } else if ((c & 0xF0) == 0xE0) {
      code = c & 0x0Fu;
      seqLen = 3;
    } else if ((c & 0xF8) == 0xF0) {
      code = c & 0x07u;
      seqLen = 4;
    } else {
      return false;
    }

    for (size_t k = 1; k < seqLen; k++) {
      if (i + k >= srcMax) {
        return false;
      }
      const uint8_t cc = (uint8_t)src[i + k];
      if ((cc & 0xC0) != 0x80) {
        return false;
      }
      code = (code << 6) | (cc & 0x3Fu);
    }
    i += seqLen;

    char mapped;
    if (seqLen == 1) {
      if (code < 0x20 || code == 0x7F) {
        return false;
      }
      mapped = (char)code;
    } else {
      sawNonAscii = true;
      mapped = foldCodePoint(code);
      if (mapped == '\0') {
        continue;
      }
    }

    dst[out++] = mapped;
    if ((mapped >= '0' && mapped <= '9') ||
        (mapped >= 'A' && mapped <= 'Z') ||
        (mapped >= 'a' && mapped <= 'z')) {
      alnumCount++;
    }
  }
  dst[out] = '\0';

  // at least 2 chars, and >= 1 alphanumeric unless the source held non-ASCII text
  return (out >= 2 && (alnumCount >= 1 || sawNonAscii));
}

// Q5.23 fixed point (1 sign + 4 integer + 23 fractional bits) for the ADAU1401, so the
// parameter range is +/-16 - gainTable[] tops out at 1.0, nowhere near overflow
int32_t floatToFixedPoint(float value) {
  const int32_t fixed_point_scale = 8388608L;
  return (int32_t)(value * fixed_point_scale);
}

uint16_t getSegment(char c) {
  switch (c) {
  case '0': return SEG_0;
  case '1': return SEG_1;
  case '2': return SEG_2;
  case '3': return SEG_3;
  case '4': return SEG_4;
  case '5': return SEG_5;
  case '6': return SEG_6;
  case '7': return SEG_7;
  case '8': return SEG_8;
  case '9': return SEG_9;
  case 'A': return SEG14_A | SEG14_B | SEG14_C | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
  case 'B': return SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_G2 | SEG14_I | SEG14_L;
  case 'C': return SEG14_A | SEG14_D | SEG14_E | SEG14_F;
  case 'D': return SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_I | SEG14_L;
  case 'E': return SEG14_A | SEG14_D | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
  case 'F': return SEG14_A | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
  case 'G': return SEG14_A | SEG14_C | SEG14_D | SEG14_E | SEG14_F | SEG14_G2;
  case 'H': return SEG14_B | SEG14_C | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
  case 'I': return SEG14_A | SEG14_D | SEG14_I | SEG14_L;
  case 'J': return SEG14_B | SEG14_C | SEG14_D | SEG14_E;
  case 'K': return SEG14_E | SEG14_F | SEG14_G1 | SEG14_J | SEG14_K;
  case 'L': return SEG14_D | SEG14_E | SEG14_F;
  case 'M': return SEG14_B | SEG14_C | SEG14_E | SEG14_F | SEG14_H | SEG14_J;
  case 'N': return SEG14_B | SEG14_C | SEG14_E | SEG14_F | SEG14_H | SEG14_M;
  case 'O': return SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_E | SEG14_F;
  case 'P': return SEG14_A | SEG14_B | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
  case 'Q': return SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_E | SEG14_F | SEG14_M;
  case 'R': return SEG14_A | SEG14_B | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2 | SEG14_K;
  case 'S': return SEG14_A | SEG14_C | SEG14_D | SEG14_F | SEG14_G1 | SEG14_G2;
  case 'T': return SEG14_A | SEG14_I | SEG14_L;
  case 'U': return SEG14_B | SEG14_C | SEG14_D | SEG14_E | SEG14_F;
  case 'V': return SEG14_E | SEG14_F | SEG14_K | SEG14_J;
  case 'W': return SEG14_C | SEG14_E | SEG14_F | SEG14_K | SEG14_M;
  case 'X': return SEG14_H | SEG14_J | SEG14_K | SEG14_M;
  case 'Y': return SEG14_B | SEG14_F | SEG14_G1 | SEG14_G2 | SEG14_L;
  case 'Z': return SEG14_A | SEG14_D | SEG14_J | SEG14_K | SEG14_G1 | SEG14_G2;
  case 'a': return SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_E | SEG14_G1 | SEG14_G2;
  case 'b': return SEG14_C | SEG14_D | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
  case 'c': return SEG14_D | SEG14_E | SEG14_G1 | SEG14_G2;
  case 'd': return SEG14_B | SEG14_C | SEG14_D | SEG14_E | SEG14_G1 | SEG14_G2;
  case 'e': return SEG14_A | SEG14_B | SEG14_D | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
  case 'f': return SEG14_A | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
  case 'g': return SEG14_A | SEG14_B | SEG14_C | SEG14_D | SEG14_F | SEG14_G1 | SEG14_G2;
  case 'h': return SEG14_C | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
  case 'i': return SEG14_D | SEG14_L;
  case 'j': return SEG14_B | SEG14_C | SEG14_D | SEG14_E;
  case 'k': return SEG14_E | SEG14_F | SEG14_G1 | SEG14_J | SEG14_K;
  case 'l': return SEG14_D | SEG14_E | SEG14_F;
  case 'm': return SEG14_C | SEG14_E | SEG14_G1 | SEG14_G2 | SEG14_J;
  case 'n': return SEG14_C | SEG14_E | SEG14_G1 | SEG14_G2;
  case 'o': return SEG14_C | SEG14_D | SEG14_E | SEG14_G1 | SEG14_G2;
  case 'p': return SEG14_A | SEG14_B | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
  case 'q': return SEG14_A | SEG14_B | SEG14_C | SEG14_F | SEG14_G1 | SEG14_G2;
  case 'r': return SEG14_E | SEG14_G1 | SEG14_G2;
  case 's': return SEG14_A | SEG14_C | SEG14_D | SEG14_F | SEG14_G1 | SEG14_G2;
  case 't': return SEG14_D | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2;
  case 'u': return SEG14_C | SEG14_D | SEG14_E;
  case 'v': return SEG14_E | SEG14_K | SEG14_J;
  case 'w': return SEG14_C | SEG14_E | SEG14_K | SEG14_M;
  case 'x': return SEG14_H | SEG14_J | SEG14_K | SEG14_M;
  case 'y': return SEG14_B | SEG14_F | SEG14_G1 | SEG14_G2 | SEG14_L;
  case 'z': return SEG14_A | SEG14_D | SEG14_J | SEG14_K | SEG14_G1 | SEG14_G2;
  case ' ': return 0x0000;
  case '-': return SEG14_G1 | SEG14_G2;
  default:  return 0x0000;
  }
}

void updateDisplay(const uint16_t segments[], uint8_t length = 4,
                   uint8_t pos = 0) {
  if (!displayState.displayPresent || pos >= DISPLAY_WIDTH) {
    return;  // no backpack (nothing to talk to) or an out-of-range write
  }
  if (length > DISPLAY_WIDTH - pos) {
    length = DISPLAY_WIDTH - pos;  // never index past the 4-digit buffer
  }

  bool changed = false;
  for (uint8_t i = 0; i < length; i++) {
    if (displayState.cachedSegments[pos + i] != segments[i]) {
      changed = true;
      break;
    }
  }

  if (changed || displayState.forceRefresh) {
    // alphanumeric backpack uses consecutive digit indices (no colon gap)
    for (uint8_t i = 0; i < length; i++) {
      displayState.cachedSegments[pos + i] = segments[i];
      display.writeDigitRaw(pos + i, segments[i]);
    }
    display.writeDisplay();
    displayState.forceRefresh = false;
  }
}

// saved preference is 0-7; the HT16K33 takes 0-15, so double it
void setDisplayBrightness(uint8_t level) {
  if (!displayState.displayPresent) {
    return;
  }
  if (displayState.cachedBrightness != level) {
    uint8_t ht16k33Level = constrain((uint8_t)(level * 2), 0, 15);
    display.setBrightness(ht16k33Level);
    displayState.cachedBrightness = level;
    displayState.forceRefresh = true;
  }
}

void clearDisplay() {
  uint16_t blank[4] = {0, 0, 0, 0};
  updateDisplay(blank);
}

void wakeDisplay() {
  displayState.lastActivityTime = millis();
  if (displayState.isSleeping) {
    displayState.isSleeping = false;
    displayState.forceRefresh = true;
    LOG_DEBUG("Display wake\n");
  }
}

void checkDisplaySleep() {
  if (!systemState.isPoweredOn || displayState.isSleeping ||
      displayState.uiState != DISP_IDLE ||
      displayState.channelModeActive ||
      audioState.isRampingUp) {
    return;
  }

  if (audioState.isMuted || (audioState.currentMode == MODE_BLUETOOTH &&
                             !a2dp_sink->is_connected()) ||
      (audioState.currentMode == MODE_RADIO && radioState != RADIO_STREAMING)) {
    return;
  }

  if (millis() - displayState.lastActivityTime >= DISPLAY_SLEEP_TIMEOUT) {
    if (audioState.currentMode == MODE_UPDATE) {
      return;
    }
    displayState.isSleeping = true;
    clearDisplay();
    LOG_DEBUG("Display sleep\n");
  }
}

byte writeDSPRegister(uint16_t address, const byte *data_bytes, uint8_t size) {
  Wire.beginTransmission(ADAU1401_I2C_ADDRESS);
  Wire.write((byte)(address >> 8));
  Wire.write((byte)(address & 0xFF));
  for (int i = 0; i < size; i++) {
    Wire.write(data_bytes[i]);
  }
  byte error = Wire.endTransmission();

  if (error != 0) {
    LOG_ERROR("I2C Write Failed to 0x%X. Error Code: %d\n", (unsigned)address, (int)error);
  }
  return error;
}

bool checkI2CConnection() {
  Wire.beginTransmission(ADAU1401_I2C_ADDRESS);
  bool connected = (Wire.endTransmission() == 0);
  systemState.i2cConnectionValid = connected;
  systemState.i2cError = !connected;
  return connected;
}

// The master cell as last confirmed written, and whether that is known at all. Kept out of
// dspAppliedState deliberately: the master is not part of the sound mode, and that struct is
// rebuilt from the preset on every mode apply. Only a *successful* master write records a value
// here, which is what lets the glide refuse to step from a position it would otherwise have to
// invent.
static int dspMasterStep = 0;
static bool dspMasterKnown = false;

// The master-gain glide, advanced from loop(). Declared here because restoreDSPState() has to be
// able to abandon one: it writes the cell authoritatively, and a glide still walking towards an
// older target would overwrite it.
static bool hwGlideActive = false;
static int hwGlideTarget = 0;

void restoreDSPState(bool keepMasterMuted) {
  if (!systemState.i2cConnectionValid) {
    return;
  }

  // This push decides the master cell outright, so any glide still walking towards an older
  // target is abandoned rather than allowed to land on top of it.
  hwGlideActive = false;

  // Routing and trims first, master volume last: the gain that unmutes the path is written
  // only once the mode is actually in place, and a partial apply is reported as one failure
  // instead of leaving an in-between state behind.
  if (!applySoundModeToDspChecked()) {
    LOG_ERROR("DSP: state restore incomplete\n");
    return;
  }

  if (keepMasterMuted || audioState.isMuted) {
    setGainParameter(MASTER_VOLUME_REGISTER_ADDR, 0);
  } else {
    setGainParameter(MASTER_VOLUME_REGISTER_ADDR, audioState.channelVolumes[0]);
  }

  LOG_INFO("DSP state restored\n");
}

// bit-bang out of a slave holding SDA low: 9 SCL pulses then a manual STOP
void i2cBusUnstick() {
  // configure the pins first: after Wire.end() a floating SDA reads as false stuck-low
  pinMode(SCL_PIN, OUTPUT);
  pinMode(SDA_PIN, INPUT_PULLUP);
  digitalWrite(SCL_PIN, HIGH);
  delayMicroseconds(5);

  if (digitalRead(SDA_PIN) == HIGH) {
    return;
  }

  LOG_ERROR("I2C: SDA held low — clocking the bus free\n");

  for (uint8_t i = 0; i < 9 && digitalRead(SDA_PIN) == LOW; i++) {
    digitalWrite(SCL_PIN, LOW);
    delayMicroseconds(5);
    digitalWrite(SCL_PIN, HIGH);
    delayMicroseconds(5);
  }

  pinMode(SDA_PIN, OUTPUT);
  digitalWrite(SDA_PIN, LOW);
  delayMicroseconds(5);
  digitalWrite(SCL_PIN, HIGH);
  delayMicroseconds(5);
  digitalWrite(SDA_PIN, HIGH);
  delayMicroseconds(5);
  pinMode(SDA_PIN, INPUT_PULLUP);

  if (digitalRead(SDA_PIN) == LOW) {
    LOG_ERROR("I2C: bus still held low after unstick attempt\n");
  }
}

bool recoverI2C() {
  if (millis() - timers.hw.lastI2CRetry < RETRY_INTERVAL) {
    return false;
  }

  timers.hw.lastI2CRetry = millis();
  systemState.i2cRetryCount++;

  LOG_ERROR("Attempting I2C recovery (attempt %u)\n", (unsigned)systemState.i2cRetryCount);

  // brief blocking reset: recovery runs at most every RETRY_INTERVAL (5 s)
  Wire.end();
  i2cBusUnstick();
  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(I2C_CLOCK_SPEED);
  Wire.setTimeOut(I2C_TIMEOUT);

  if (checkI2CConnection()) {
    LOG_INFO("I2C recovery successful\n");
    systemState.i2cRetryCount = 0;
    systemState.i2cError = false;
    systemState.i2cConnectionValid = true;
    // Deliberately does NOT re-push the DSP state. The ADAU1401 holds its parameter RAM across
    // an I2C bus glitch - recovering the bus does not reset the DSP - so rewriting the mode and
    // the master volume only re-sent values it already had. Every one of those writes makes the
    // DSP re-slew that gain, and several landing together is audible as a pop: that is what used
    // to happen seconds after a single transient write error. State that really was lost (a DSP
    // reset, a power cycle) is re-pushed by setup()/powerOnSystem(), which is where it belongs.
    return true;
  }

  if (systemState.i2cRetryCount >= MAX_RETRIES) {
    timers.hw.lastRecoveryRearm = millis();
    LOG_ERROR("I2C recovery failed after max retries - will retry after cooldown\n");
  }
  return false;
}

// Mirror of the sound-mode registers as last confirmed written to the DSP, so a partially
// applied mode can be rolled back instead of being left half-way between two modes.
struct DspModeState {
  uint8_t muxIndex;
  uint8_t trims[4];  // front, surround, center, sub, in volume steps
};

static DspModeState dspAppliedState = {0, {0, 0, 0, 0}};
static bool dspAppliedStateValid = false;

// Where the master cell actually is, and whether that is known at all. The glide refuses to run
// without it: stepping from an invented position would write a value that is itself a jump, which
// is the discontinuity the glide exists to remove. dspAppliedStateValid is required as well
// because a brownout clears the DSP's parameter RAM while its I2C still answers, so a master
// value recorded before a power-on can no longer be trusted - powerOnSystem() invalidates that
// flag, and restoreDSPState() rebuilds both it and the master value.
static bool masterValueIfKnown(int *out) {
  if (!dspAppliedStateValid || !dspMasterKnown) {
    return false;
  }
  *out = dspMasterStep;
  return true;
}

// Keeps the rollback mirror honest. The four channel trims are not written only by
// applySoundModeToDspChecked(): the channel-mode UI moves them straight through
// setGainParameter(), and a rollback that restored a trim from before the user's own
// adjustment would silently undo it.
static void mirrorDspTrim(uint16_t register_addr, int step) {
  if (!dspAppliedStateValid) {
    return;
  }
  const uint8_t value = (uint8_t)constrain(step, MIN_VOLUME, MAX_VOLUME);
  switch (register_addr) {
  case FRONT_VOLUME_REGISTER_ADDR:    dspAppliedState.trims[0] = value; break;
  case SURROUND_VOLUME_REGISTER_ADDR: dspAppliedState.trims[1] = value; break;
  case CENTER_VOLUME_REGISTER_ADDR:   dspAppliedState.trims[2] = value; break;
  case SUB_VOLUME_REGISTER_ADDR:      dspAppliedState.trims[3] = value; break;
  default: break;  // the master volume register is not part of the mode
  }
}

// The i2cConnectionValid check in setGainParameter()/setMuxParameter() exists so that a caller
// does not queue writes at a bus that is known to be down. The rollback in
// applySoundModeToDspChecked() has the opposite job - it must put the DSP back even though the
// failure it is recovering from has just cleared that flag - so these raw writers deliberately
// skip the gate. They are the only writers that do.
static bool dspWriteGainRaw(uint16_t register_addr, int step) {
  step = constrain(step, MIN_VOLUME, MAX_VOLUME);

  float vol = gainTable[step];
  int32_t fixed_point_data = floatToFixedPoint(vol);

  byte data_bytes[PARAM_DATA_SIZE];
  data_bytes[0] = (byte)(fixed_point_data >> 24);
  data_bytes[1] = (byte)(fixed_point_data >> 16);
  data_bytes[2] = (byte)(fixed_point_data >> 8);
  data_bytes[3] = (byte)(fixed_point_data & 0xFF);

  if (writeDSPRegister(register_addr, data_bytes, PARAM_DATA_SIZE) != 0) {
    systemState.i2cError = true;
    systemState.i2cConnectionValid = false;
    return false;
  }
  return true;
}

static bool dspWriteMuxRaw(uint16_t register_addr, int index) {
  int32_t fixed_point_data = (int32_t)index;  // StMuxSwSlew index is a plain integer, not 5.23

  byte data_bytes[PARAM_DATA_SIZE];
  data_bytes[0] = (byte)(fixed_point_data >> 24);
  data_bytes[1] = (byte)(fixed_point_data >> 16);
  data_bytes[2] = (byte)(fixed_point_data >> 8);
  data_bytes[3] = (byte)(fixed_point_data & 0xFF);

  if (writeDSPRegister(register_addr, data_bytes, PARAM_DATA_SIZE) != 0) {
    systemState.i2cError = true;
    systemState.i2cConnectionValid = false;
    return false;
  }
  return true;
}

bool setGainParameter(uint16_t register_addr, int step) {
  if (!systemState.i2cConnectionValid) {
    return false;
  }
  if (!dspWriteGainRaw(register_addr, step)) {
    return false;
  }
  mirrorDspTrim(register_addr, step);
  if (register_addr == MASTER_VOLUME_REGISTER_ADDR) {
    // The one place a successful master write is recorded. The glide reads this to know where the
    // cell actually is, so it must only ever be updated by a write that landed - and the raw
    // writers used by the rollback path never touch a master cell, so this is the whole story.
    dspMasterStep = constrain(step, MIN_VOLUME, MAX_VOLUME);
    dspMasterKnown = true;
  }
  return true;
}

bool setMuxParameter(uint16_t register_addr, int index) {
  if (!systemState.i2cConnectionValid) {
    return false;
  }
  return dspWriteMuxRaw(register_addr, index);
}

// --- I2S Recovery ---

// recoverI2S() used to stop the driver, block for the codec's settle time and rebuild it in a
// single call. The settle time itself is real, but blocking through it meant a recovery - which
// only runs because something is already wrong - also froze IR, the panel, the radio state
// machine and the watchdog feed. The rebuild is now spread across loop() passes, so the settle
// time is spent with the rest of the system still running.
enum I2sRecoveryPhase {
  I2S_REC_IDLE,
  I2S_REC_SETTLE,  // driver stopped; waiting out I2S_RESET_SETTLE_MS
  I2S_REC_REINIT,  // setPins() + begin()
  I2S_REC_RESTART  // bring the source back, then clear the fault
};

static I2sRecoveryPhase i2sRecoveryPhase = I2S_REC_IDLE;
static unsigned long i2sRecoveryPhaseStart = 0;
// Set when a power-on found the driver broken: the boot path has to skip starting its source
// while the driver is down, so the start is deferred to the end of the rebuild instead.
static bool i2sRecoveryResumeSource = false;

// true while the driver is torn down or being rebuilt, i.e. while nothing may write PCM into it
bool i2sRecoveryActive() { return i2sRecoveryPhase != I2S_REC_IDLE; }

// Starts a rebuild if one is not already running. Returns true when a recovery is in flight.
bool recoverI2S() {
  if (i2sRecoveryPhase != I2S_REC_IDLE) {
    return true;  // already rebuilding; updateI2SRecovery() is driving it
  }

  if (millis() - timers.hw.lastI2SRetry < RETRY_INTERVAL) {
    return false;
  }

  timers.hw.lastI2SRetry = millis();
  systemState.i2sRetryCount++;

  LOG_ERROR("Attempting I2S recovery (attempt %u)\n",
            (unsigned)systemState.i2sRetryCount);

  // Stage 1: stop everything that could write into the driver before it is destroyed.
  if (audioState.currentMode == MODE_BLUETOOTH) {
    a2dp_sink->end();
  }
  i2s->end();

  i2sRecoveryPhase = I2S_REC_SETTLE;
  i2sRecoveryPhaseStart = millis();
  return true;
}

// Advances the rebuild started by recoverI2S(). Called once per loop(); every stage returns so
// the rest of loop() runs in between.
void updateI2SRecovery() {
  switch (i2sRecoveryPhase) {
  case I2S_REC_IDLE:
    return;

  case I2S_REC_SETTLE:
    // this is the old delay(200), now spent across loop() passes instead of in one
    if (millis() - i2sRecoveryPhaseStart < I2S_RESET_SETTLE_MS) {
      return;
    }
    i2sRecoveryPhase = I2S_REC_REINIT;
    return;

  case I2S_REC_REINIT:
    i2s->setPins(I2S_SCK, I2S_WS, I2S_SDOUT);
    if (!i2s->begin(I2S_MODE_STD, currentSampleRate, I2S_DATA_BIT_WIDTH_16BIT,
                    I2S_SLOT_MODE_STEREO, I2S_STD_SLOT_BOTH)) {
      LOG_ERROR("I2S recovery failed\n");
      if (systemState.i2sRetryCount >= MAX_RETRIES) {
        timers.hw.lastRecoveryRearm = millis();
        LOG_ERROR("I2S recovery failed after max retries - will retry after cooldown\n");
      }
      // leave i2sError set: checkAndRecoverErrors() retries after RETRY_INTERVAL
      i2sRecoveryPhase = I2S_REC_IDLE;
      return;
    }
    i2sRecoveryPhase = I2S_REC_RESTART;
    return;

  case I2S_REC_RESTART:
    if (audioState.currentMode == MODE_BLUETOOTH && systemState.isPoweredOn) {
      a2dp_sink->start(btDeviceName);
    }
    // A power-on found the driver broken and had to skip starting its source; do the part the
    // boot path left out, now that the driver is back. A power-off during the rebuild cancels
    // the resume rather than starting a source on a unit that is being shut down.
    const bool resumeSource = i2sRecoveryResumeSource && systemState.isPoweredOn;
    i2sRecoveryResumeSource = false;
    if (resumeSource) {
      if (audioState.currentMode == MODE_BLUETOOTH) {
        startBluetoothTimeout();
      } else if (audioState.currentMode == MODE_RADIO) {
        startRadio();
      } else {
        displayState.auxRampUpComplete = false;
      }
    }
    LOG_INFO("I2S recovery successful\n");
    systemState.i2sError = false;
    systemState.i2sRetryCount = 0;
    i2sRecoveryPhase = I2S_REC_IDLE;
    return;
  }
}

// --- Settings Persistence ---

void markSettingsDirty() {
  audioState.settingsDirty = true;
  timers.prefs.lastSave = millis();
}

// The values as last written to NVS. saveSettingsIfDirty() diffs the live state against this
// and writes only the keys that actually changed: a volume step used to rewrite all thirteen,
// including the station, the brightness, the Bluetooth name and the pairing record.
//
// This is deliberately a value diff rather than a set of DIRTY_* flags passed in at each call
// site. Flags are only as good as the call sites that remember to raise them, and a missed one
// silently stops persisting a setting; comparing values cannot be forgotten, and it collapses
// several separate marks into a single write of the keys that really moved.
struct PersistedSnapshot {
  bool valid;       // false until the first save, which always writes everything
  int vol[3];       // per-source masters: [MODE_BLUETOOTH], [MODE_AUX], [MODE_RADIO]
  int trims[4];     // front, surround, center, sub
  uint8_t brightness;
  uint8_t radioStation;
  uint32_t opMode;
  uint32_t soundMode;
  bool power;
  char btName[BT_NAME_MAX + 1];
  bool havePeer;
  uint8_t peer[ESP_BD_ADDR_LEN];
};

static PersistedSnapshot lastSaved = {};

void saveSettingsIfDirty() {
  if (!audioState.settingsDirty) {
    return;
  }

  if (millis() - timers.prefs.lastSave < SETTINGS_SAVE_DEBOUNCE_MS) {
    return;
  }

  if (audioState.currentMode == MODE_BLUETOOTH || audioState.currentMode == MODE_AUX ||
      audioState.currentMode == MODE_RADIO) {
    audioState.sourceVolume[audioState.currentMode] = audioState.channelVolumes[0];
  }

  // never persist the transient MODE_UPDATE value
  const uint32_t persistedMode = (audioState.currentMode == MODE_UPDATE)
                                     ? (uint32_t)preUpdateMode
                                     : (uint32_t)audioState.currentMode;

  const bool full = !lastSaved.valid;  // first save of the session: write everything

  const bool volChanged =
      full || memcmp(lastSaved.vol, audioState.sourceVolume, sizeof(lastSaved.vol)) != 0;
  const bool trimsChanged =
      full || memcmp(lastSaved.trims, &audioState.channelVolumes[1],
                     sizeof(lastSaved.trims)) != 0;
  const bool stationChanged = full || lastSaved.radioStation != radioStation;
  const bool brightChanged  = full || lastSaved.brightness != displayState.brightnessLevel;
  const bool modeChanged    = full || lastSaved.opMode != persistedMode ||
                              lastSaved.soundMode != (uint32_t)audioState.currentSoundMode;
  const bool powerChanged   = full || lastSaved.power != systemState.isPoweredOn;
  const bool btChanged      = full || lastSaved.havePeer != haveRememberedPeer ||
                              strncmp(lastSaved.btName, btDeviceName,
                                      sizeof(lastSaved.btName)) != 0 ||
                              (haveRememberedPeer &&
                               memcmp(lastSaved.peer, rememberedPeer, ESP_BD_ADDR_LEN) != 0);

  if (!(volChanged || trimsChanged || stationChanged || brightChanged || modeChanged ||
        powerChanged || btChanged)) {
    // something marked the state dirty but no stored key moved
    audioState.settingsDirty = false;
    return;
  }

  preferences.begin(PREF_APP_NAME, false);
  if (volChanged) {
    preferences.putInt(PREF_VOL_MASTER, audioState.sourceVolume[MODE_BLUETOOTH]);
    preferences.putInt(PREF_VOL_MASTER_AUX, audioState.sourceVolume[MODE_AUX]);
    preferences.putInt(PREF_VOL_MASTER_RADIO, audioState.sourceVolume[MODE_RADIO]);
  }
  if (trimsChanged) {
    preferences.putInt(PREF_VOL_FRONT, audioState.channelVolumes[1]);
    preferences.putInt(PREF_VOL_SURR, audioState.channelVolumes[2]);
    preferences.putInt(PREF_VOL_CENTER, audioState.channelVolumes[3]);
    preferences.putInt(PREF_VOL_SUB, audioState.channelVolumes[4]);
  }
  if (stationChanged) {
    preferences.putUChar(PREF_RADIO_STATION, radioStation);
  }
  if (brightChanged) {
    preferences.putUChar(PREF_BRIGHTNESS, displayState.brightnessLevel);
  }
  if (modeChanged) {
    preferences.putUInt(PREF_OP_MODE, persistedMode);
    preferences.putUInt(PREF_SOUND_MODE, audioState.currentSoundMode);
  }
  if (powerChanged) {
    preferences.putBool(PREF_POWER_STATE, systemState.isPoweredOn);
  }
  if (btChanged) {
    preferences.putString(PREF_BT_NAME, btDeviceName);
    if (haveRememberedPeer) {
      preferences.putBytes(PREF_PEER_BDA, rememberedPeer, ESP_BD_ADDR_LEN);
    }
  }
  preferences.end();

  // only after the write: a failed write leaves the snapshot stale and it is retried
  lastSaved.valid = true;
  memcpy(lastSaved.vol, audioState.sourceVolume, sizeof(lastSaved.vol));
  memcpy(lastSaved.trims, &audioState.channelVolumes[1], sizeof(lastSaved.trims));
  lastSaved.brightness   = displayState.brightnessLevel;
  lastSaved.radioStation = radioStation;
  lastSaved.opMode       = persistedMode;
  lastSaved.soundMode    = (uint32_t)audioState.currentSoundMode;
  lastSaved.power        = systemState.isPoweredOn;
  strncpy(lastSaved.btName, btDeviceName, sizeof(lastSaved.btName) - 1);
  lastSaved.btName[sizeof(lastSaved.btName) - 1] = '\0';
  lastSaved.havePeer = haveRememberedPeer;
  memcpy(lastSaved.peer, rememberedPeer, ESP_BD_ADDR_LEN);

  audioState.settingsDirty = false;
  LOG_INFO("Settings saved to flash (%s)\n", full ? "full" : "changed keys only");
}

// Reads the stored config version, reports a mismatch, and stamps the current one back.
// Call after loadSettings(): it is the place to hang migrations off once there is a second
// version to migrate from.
static void ensureSettingsVersion() {
  preferences.begin(PREF_APP_NAME, true);
  settingsConfigVersion = preferences.getUShort(PREF_CONFIG_VERSION, 0);
  preferences.end();

  if (settingsConfigVersion == CURRENT_CONFIG_VERSION) {
    return;
  }

  LOG_INFO("Settings: config version %u -> %u\n", (unsigned)settingsConfigVersion,
                (unsigned)CURRENT_CONFIG_VERSION);
  if (settingsConfigVersion == 0) {
    LOG_INFO("Settings: fresh NVS, no migration needed\n");
  } else {
    // migration from an older layout goes here, keyed on settingsConfigVersion
    LOG_INFO("Settings: older layout - defaults apply to any changed key\n");
  }

  preferences.begin(PREF_APP_NAME, false);
  preferences.putUShort(PREF_CONFIG_VERSION, CURRENT_CONFIG_VERSION);
  preferences.end();
  settingsConfigVersion = CURRENT_CONFIG_VERSION;
}

void loadSettings() {
  LOG_INFO("Loading settings from flash...\n");
  preferences.begin(PREF_APP_NAME, true);

  audioState.sourceVolume[MODE_BLUETOOTH] = constrain(preferences.getInt(PREF_VOL_MASTER, 40), MIN_VOLUME, MAX_VOLUME);
  audioState.sourceVolume[MODE_AUX]       = constrain(preferences.getInt(PREF_VOL_MASTER_AUX, audioState.sourceVolume[MODE_BLUETOOTH]), MIN_VOLUME, MAX_VOLUME);
  audioState.sourceVolume[MODE_RADIO]     = constrain(preferences.getInt(PREF_VOL_MASTER_RADIO, audioState.sourceVolume[MODE_BLUETOOTH]), MIN_VOLUME, MAX_VOLUME);
  radioStation = constrain(preferences.getUChar(PREF_RADIO_STATION, 0), 0, NUM_RADIO_STATIONS - 1);
  audioState.channelVolumes[1] = constrain(preferences.getInt(PREF_VOL_FRONT, 54), MIN_VOLUME, MAX_VOLUME);
  audioState.channelVolumes[2] = constrain(preferences.getInt(PREF_VOL_SURR, 54), MIN_VOLUME, MAX_VOLUME);
  audioState.channelVolumes[3] = constrain(preferences.getInt(PREF_VOL_CENTER, 54), MIN_VOLUME, MAX_VOLUME);
  audioState.channelVolumes[4] = constrain(preferences.getInt(PREF_VOL_SUB, 54), MIN_VOLUME, MAX_VOLUME);
  // 4 of 7 by default: a blank-flash device used to boot at the dimmest setting
  displayState.brightnessLevel =
      constrain(preferences.getUChar(PREF_BRIGHTNESS, 4), 0, 7);
  {
    uint32_t rawSoundMode = preferences.getUInt(PREF_SOUND_MODE, SOUND_HIFI);
    rawSoundMode = min(rawSoundMode, (uint32_t)(NUM_SOUND_MODES - 1));
    audioState.currentSoundMode = (SoundMode)rawSoundMode;
  }
  {
    uint32_t rawMode = preferences.getUInt(PREF_OP_MODE, MODE_BLUETOOTH);
    if (rawMode != MODE_BLUETOOTH && rawMode != MODE_AUX && rawMode != MODE_RADIO) {
      rawMode = MODE_BLUETOOTH;
    }
    audioState.currentMode = (OperatingMode)rawMode;
  }
  systemState.isPoweredOn = preferences.getBool(PREF_POWER_STATE, true);

  audioState.channelVolumes[0] = audioState.sourceVolume[audioState.currentMode];

  // Bluetooth identity and pairing memory
  memset(btDeviceName, 0, sizeof(btDeviceName));
  preferences.getString(PREF_BT_NAME, btDeviceName, sizeof(btDeviceName));
  if (!isPlausibleText(btDeviceName, BT_NAME_MAX)) {
    strncpy(btDeviceName, DEVICE_NAME, sizeof(btDeviceName) - 1);
    btDeviceName[sizeof(btDeviceName) - 1] = '\0';
  }
  haveRememberedPeer =
      preferences.getBytesLength(PREF_PEER_BDA) == ESP_BD_ADDR_LEN;
  if (haveRememberedPeer) {
    preferences.getBytes(PREF_PEER_BDA, rememberedPeer, ESP_BD_ADDR_LEN);
  }

  preferences.end();
  LOG_INFO("Settings loaded, BT name: %s\n", btDeviceName);
}

// --- Animation System ---

void stopAllAnimations() {
  displayState.isScrolling = false;
  displayState.isChannelAnimating = false;
  displayState.channelAnimPendingIntro = false;
  displayState.isSoundModeAnimating = false;
  displayState.soundModeHolding = false;
  displayState.showingCommand = false;
  displayState.showingSoundMode = false;
  displayState.isVolumeUnitAnimating = false;
  displayState.volumeUnitPending = false;
  displayState.volumeUnitHolding = false;
  displayState.isChannelIntroActive = false;
  displayState.channelBlinkActive = false;
  setUiState(systemState.isPoweredOn ? DISP_IDLE : DISP_STANDBY);
}

void startScrollText(const uint16_t *msg, uint8_t length, int delayTime) {
  stopAllAnimations();
  displayState.isScrolling = true;
  displayState.scrollMsg = msg;
  displayState.scrollLength = length;
  displayState.scrollStep = SCROLL_START_OFFSET;
  displayState.scrollDelay = delayTime;
  timers.display.lastScroll = millis();

  if (msg == STANDBY) {
    setUiState(DISP_STANDBY);
  } else if (msg == displayState.metadataSegments) {
    setUiState(DISP_METADATA);
  } else {
    setUiState(DISP_SCROLLING);
  }
}

// I20: the ticker states. Used as the ownership test for the scroll animator.
bool scrollOwnsDisplay() {
  return displayState.uiState == DISP_SCROLLING ||
         displayState.uiState == DISP_METADATA ||
         displayState.uiState == DISP_STANDBY;
}

void updateScrollText() {
  // I20: only paint while the panel is in one of the ticker's own states. Anything
  // that steals the panel (error, confirm prompt, sound-mode slide, channel mode)
  // sets a different uiState, so a stale isScrolling flag cannot overwrite it.
  if (!displayState.isScrolling || !scrollOwnsDisplay()) {
    return;
  }

  if (millis() - timers.display.lastScroll >= displayState.scrollDelay) {
    timers.display.lastScroll = millis();
    uint16_t segs[DISPLAY_WIDTH] = {0, 0, 0, 0};

    for (int j = 0; j < DISPLAY_WIDTH; j++) {
      int index = displayState.scrollStep + j;
      if (index >= 0 && index < displayState.scrollLength) {
        segs[j] = displayState.scrollMsg[index];
      }
    }
    displayState.scrollStep++;
    if (displayState.scrollStep > displayState.scrollLength) {
      displayState.isScrolling = false;

      if (displayState.isChannelIntroActive) {
        displayState.isChannelIntroActive = false;
        // the channel-mode timeout is owned solely by checkChannelModeTimeout()
        displayState.channelBlinkActive = true;
        displayState.channelBlinkState = true;
        setUiState(DISP_CHANNEL_ADJUST);
        timers.display.lastChannelBlink = millis();
        timers.display.channelModeStart = millis();
        showVolume(*getCurrentChannelVolume());
        return;
      }

      if (systemState.bootPhase == BOOT_PHASE_HELLO) {
        systemState.bootPhase = BOOT_PHASE_INPUT;
        LOG_DEBUG("Boot: HELLO scroll done at %lu ms\n", millis() - timers.hw.powerSequenceStart);
        if (audioState.currentMode == MODE_AUX) {
          startScrollText(BOOT_AUX, FRAMES(BOOT_AUX), SCROLL_DELAY_BOOT);
        } else if (audioState.currentMode == MODE_RADIO) {
          startScrollText(BOOT_RADIO, FRAMES(BOOT_RADIO), SCROLL_DELAY_BOOT);
        } else {
          startScrollText(BOOT_BT, FRAMES(BOOT_BT), SCROLL_DELAY_BOOT);
        }
        return;
      } else if (systemState.bootPhase == BOOT_PHASE_INPUT) {
        systemState.bootPhase = BOOT_PHASE_SOUND_MODE;
        LOG_DEBUG("Boot: source label scroll done at %lu ms\n", millis() - timers.hw.powerSequenceStart);
        applySoundMode();
        return;
      }

      // F12: once the connect sequence has finished (peer name shown, or nothing to
      // show), report the negotiated codec and sample rate once
      if (displayState.codecInfoPending && !displayState.peerNamePending) {
        displayState.codecInfoPending = false;
        showCodecInfo();
        return;
      }

      setUiState(systemState.isPoweredOn ? DISP_IDLE : DISP_STANDBY);
    }
    updateDisplay(segs);
  }
}

void startChannelAnimation(const uint16_t animation[][2], int frameCount,
                           int *volume) {
  bool wasChannelActive = displayState.channelModeActive;
  stopAllAnimations();
  displayState.channelModeActive = wasChannelActive;

  int absDb = abs(volumeStepToDb(*volume));
  uint16_t volSegs[2];
  volSegs[0] = (absDb >= 10) ? getSegment(absDb / 10 + '0') : 0;
  volSegs[1] = getSegment(absDb % 10 + '0');
  updateDisplay(volSegs, 2, 2);

  displayState.isChannelAnimating = true;
  displayState.channelAnimPendingIntro = true;
  displayState.currentChannelAnim = animation;
  displayState.currentChannelAnimFrames = frameCount;
  displayState.channelAnimStep = 0;
  setUiState(DISP_CHANNEL_INTRO);
  timers.display.lastAnim = millis();
}

void updateChannelAnimation() {
  if (!displayState.isChannelAnimating ||
      displayState.uiState != DISP_CHANNEL_INTRO) {  // I20
    return;
  }

  if (millis() - timers.display.lastAnim >= ANIM_FRAME_INTERVAL) {
    timers.display.lastAnim = millis();
    if (displayState.channelAnimStep < displayState.currentChannelAnimFrames) {
      updateDisplay(
          displayState.currentChannelAnim[displayState.channelAnimStep], 2, 0);
      displayState.channelAnimStep++;
    } else {
      displayState.isChannelAnimating = false;
      if (displayState.channelAnimPendingIntro) {
        displayState.channelAnimPendingIntro = false;
        startChannelIntro();
      }
    }
  }
}

void startSoundModeAnimation(const uint16_t *msg, uint8_t length) {
  stopAllAnimations();
  displayState.isSoundModeAnimating = true;
  displayState.soundModeHolding = false;
  displayState.showingSoundMode = true;
  setUiState(DISP_SOUND_MODE);
  displayState.soundModeMsg = msg;
  displayState.soundModeMsgLength = length;
  displayState.soundModeStep = SCROLL_START_OFFSET;
  displayState.soundModeDelay = SOUND_MODE_FRAME_MS;
  timers.display.lastSoundModeAnim = millis();
  timers.display.soundModeDisplayStart = millis();
}

void updateSoundModeAnimation() {
  if (!displayState.isSoundModeAnimating ||
      displayState.uiState != DISP_SOUND_MODE) {  // I20
    return;
  }

  if (millis() - timers.display.lastSoundModeAnim >= displayState.soundModeDelay) {
    timers.display.lastSoundModeAnim = millis();
    int settleStep = (displayState.soundModeMsgLength <= 4) ? 0 : (displayState.soundModeMsgLength - 4);

    if (displayState.soundModeStep <= settleStep) {
      uint16_t segs[4] = {0, 0, 0, 0};
        for (int j = 0; j < 4; j++) {
          int idx = displayState.soundModeStep + j;
          if (idx >= 0 && idx < displayState.soundModeMsgLength) {
            segs[j] = displayState.soundModeMsg[idx];
          }
        }
      updateDisplay(segs);
      displayState.soundModeStep++;
    } else {
      if (!displayState.soundModeHolding) {
        displayState.soundModeHolding = true;
        timers.display.soundModeHoldStart = millis();
        uint16_t segs[4] = {0, 0, 0, 0};
        for (int j = 0; j < 4; j++) {
          int idx = settleStep + j;
          if (idx >= 0 && idx < displayState.soundModeMsgLength) {
            segs[j] = displayState.soundModeMsg[idx];
          }
        }
        updateDisplay(segs);
      } else {
        if (millis() - timers.display.soundModeHoldStart >= SOUND_MODE_HOLD_MS) {
          displayState.isSoundModeAnimating = false;
          displayState.soundModeHolding = false;
          setUiState(DISP_IDLE);

          if (systemState.bootPhase == BOOT_PHASE_SOUND_MODE) {
            finishBoot();
          }
        }
      }
    }
  }
}

// --- Sound Modes ---

void toggleSoundMode() {
  wakeDisplay();
  audioState.currentSoundMode = static_cast<SoundMode>(
      (audioState.currentSoundMode + 1) % NUM_SOUND_MODES);
  applySoundMode();
  markSettingsDirty();
  displayState.showingSoundMode = true;
  timers.display.soundModeDisplayStart = millis();
}

bool applySoundModeToDsp() {
  return applySoundModeToDspChecked();
}

// Applies the whole sound mode as one operation: every write is checked, only the registers that
// actually changed are written, and a failure part way through rolls the DSP back to the last
// confirmed-good mode instead of leaving it holding, say, the new mux and the old channel trims -
// a state that is neither mode, and that nothing would notice because every individual write
// "succeeded" as far as the caller knew.
bool applySoundModeToDspChecked() {
  if (!systemState.i2cConnectionValid) {
    // bail out before touching the bus: every write would burn the full I2C timeout failing
    LOG_DEBUG("DSP: bus not usable - sound mode not applied\n");
    return false;
  }

  const SoundModePreset &preset = SOUND_MODE_PRESETS[audioState.currentSoundMode];

  const uint16_t registers[4] = {
      FRONT_VOLUME_REGISTER_ADDR, SURROUND_VOLUME_REGISTER_ADDR,
      CENTER_VOLUME_REGISTER_ADDR, SUB_VOLUME_REGISTER_ADDR};
  const uint8_t trims[4] = {preset.front, preset.surround, preset.center,
                            preset.sub};

  DspModeState next;
  next.muxIndex = preset.muxIndex;
  for (uint8_t i = 0; i < 4; i++) {
    next.trims[i] = (uint8_t)((trims[i] == PRESET_TRIM_USER)
                                  ? audioState.channelVolumes[i + 1]
                                  : (int)trims[i]);
  }

  // Snapshot before writing: the writes below go through setGainParameter(), which keeps
  // dspAppliedState in step with the trims as they land, so the rollback target has to be taken
  // before any of them happen.
  const DspModeState previous = dspAppliedState;
  const bool havePrevious = dspAppliedStateValid;

  // Write only what differs from what the DSP already holds. A register write is not a no-op: it
  // makes the DSP re-slew that gain, so re-sending an identical value is audible as a click when
  // several land together. Selecting a mode that shares trims with the current one - which is
  // most of them, since the trims are drawn from the same few fixed steps - used to rewrite all
  // five registers every single time. Until a full apply has succeeded the mirror cannot be
  // trusted, so without it every value is written; that is the safe direction.
  const bool muxNeeded = !havePrevious || previous.muxIndex != next.muxIndex;
  bool trimNeeded[4];
  uint8_t pending = 0;
  for (uint8_t i = 0; i < 4; i++) {
    trimNeeded[i] = !havePrevious || previous.trims[i] != next.trims[i];
    if (trimNeeded[i]) {
      pending++;
    }
  }

  if (!muxNeeded && pending == 0) {
    // nothing to push: record the state and leave the DSP completely alone
    dspAppliedState = next;
    dspAppliedStateValid = true;
    LOG_DEBUG("DSP: sound mode already applied - nothing written\n");
    return true;
  }

  // Track exactly which registers this call changed, so a failure undoes those and only those.
  bool muxWritten = false;
  bool trimWritten[4] = {false, false, false, false};

  if (muxNeeded) {
    if (!setMuxParameter(MUX_SOUND_MODE_REGISTER_ADDR, next.muxIndex)) {
      LOG_ERROR("DSP: sound-mode mux write failed - mode not applied\n");
      return false;  // nothing had been written yet, so there is nothing to roll back
    }
    muxWritten = true;
  }

  uint8_t failedAt = 0xFF;  // index of the trim write that failed, 0xFF = none
  for (uint8_t i = 0; i < 4; i++) {
    if (!trimNeeded[i]) {
      continue;
    }
    if (!setGainParameter(registers[i], next.trims[i])) {
      LOG_ERROR("DSP: channel %u trim write failed - rolling the mode back\n",
                (unsigned)(i + 1));
      failedAt = i;
      break;
    }
    trimWritten[i] = true;
  }

  if (failedAt == 0xFF) {
    dspAppliedState = next;
    dspAppliedStateValid = true;
    return true;
  }

  if (!havePrevious) {
    dspAppliedStateValid = false;
    LOG_ERROR("DSP: partial apply with no confirmed previous mode - DSP state unknown\n");
    return false;
  }

  // The write that just failed cleared i2cConnectionValid, which is exactly why the plain
  // setMuxParameter()/setGainParameter() cannot be used here: they would return false without
  // writing anything and the "rollback" would be a silent no-op.
  bool restored = true;
  if (muxWritten) {
    restored = dspWriteMuxRaw(MUX_SOUND_MODE_REGISTER_ADDR, previous.muxIndex);
  }
  for (uint8_t n = 0; restored && n < 4; n++) {
    if (trimWritten[n]) {
      restored = dspWriteGainRaw(registers[n], previous.trims[n]);
    }
  }

  if (!restored) {
    dspAppliedStateValid = false;
    LOG_ERROR("DSP: rollback failed - DSP state unknown\n");
    return false;
  }

  // the raw writes above bypass mirrorDspTrim(), so re-seat the mirror explicitly
  dspAppliedState = previous;
  dspAppliedStateValid = true;
  LOG_INFO("DSP: rolled back to the previous sound mode\n");
  return false;
}

void applySoundMode() {
  // write the preset even when muted or off, so the next unmute plays the right mode
  const bool applied = applySoundModeToDsp();

  if (audioState.isMuted || !systemState.isPoweredOn) {
    return;
  }

  // Announcing a mode the DSP is not actually in would be a lie, and the fault display owns
  // the panel in that case anyway.
  if (!applied) {
    return;
  }

  const SoundModePreset &preset = SOUND_MODE_PRESETS[audioState.currentSoundMode];
  startSoundModeAnimation(preset.segs, preset.length);

  DBG_PRINT(F("Sound mode: "));
  DBG_PRINTLN(audioState.currentSoundMode);
}

// --- Channel Control ---

uint16_t getCurrentChannelRegister() {
  switch (audioState.currentChannelMode) {
  case CHANNEL_MASTER:
    return MASTER_VOLUME_REGISTER_ADDR;
  case CHANNEL_LR:
    return FRONT_VOLUME_REGISTER_ADDR;
  case CHANNEL_SURROUND:
    return SURROUND_VOLUME_REGISTER_ADDR;
  case CHANNEL_CENTER:
    return CENTER_VOLUME_REGISTER_ADDR;
  case CHANNEL_SUB:
    return SUB_VOLUME_REGISTER_ADDR;
  default:
    return MASTER_VOLUME_REGISTER_ADDR;
  }
}

int *getCurrentChannelVolume() {
  return &audioState.channelVolumes[audioState.currentChannelMode];
}

void startChannelIntro() {
  stopAllAnimations();
  displayState.isChannelIntroActive = true;
  setUiState(DISP_CHANNEL_INTRO);
  displayState.channelIntroPhase = 0;
  timers.display.channelIntroStart = millis();

  uint16_t segs[4] = {SEG_SPACE, SEG_SPACE, SEG_SPACE, SEG_SPACE};
  switch (audioState.currentChannelMode) {
  case CHANNEL_LR:
    segs[1] = CH_LR[0];
    segs[2] = CH_LR[1];
    break;
  case CHANNEL_SURROUND:
    segs[1] = CH_SR[0];
    segs[2] = CH_SR[1];
    break;
  case CHANNEL_CENTER:
    segs[1] = CH_CE[0];
    segs[2] = CH_CE[1];
    break;
  case CHANNEL_SUB:
    segs[1] = CH_SB[0];
    segs[2] = CH_SB[1];
    break;
  default:
    break;
  }
  updateDisplay(segs);
}

void updateChannelIntro() {
  // I20: only the channel-intro phase owns the panel here; once the dB value scrolls,
  // uiState is DISP_SCROLLING and the ticker takes over
  if (!displayState.isChannelIntroActive || !displayState.channelModeActive ||
      displayState.uiState != DISP_CHANNEL_INTRO) {
    return;
  }

  if (displayState.channelIntroPhase == 0) {
    if (millis() - timers.display.channelIntroStart >= CHANNEL_NAME_DISPLAY_DURATION) {
      displayState.channelIntroPhase = 1;

      int vol = *getCurrentChannelVolume();
      int db = volumeStepToDb(vol);  // -GAIN_UNITY_STEP .. 0
      int absDb = abs(db);

      displayState.channelScrollLength = 0;
      if (vol == 0) {
        displayState.channelScrollBuffer[0] = SEG_DASH;
        displayState.channelScrollBuffer[1] = SEG_DASH;
        displayState.channelScrollBuffer[2] = SEG_DASH;
        displayState.channelScrollBuffer[3] = SEG_DASH;
        displayState.channelScrollLength = 4;
      } else if (db == 0) {
        displayState.channelScrollBuffer[0] = getSegment('0');
        displayState.channelScrollBuffer[1] = SEG_d;
        displayState.channelScrollBuffer[2] = SEG_B_CUST;
        displayState.channelScrollLength = 3;
      } else if (absDb >= 10) {
        displayState.channelScrollBuffer[0] = SEG_DASH;
        displayState.channelScrollBuffer[1] = getSegment(absDb / 10 + '0');
        displayState.channelScrollBuffer[2] = getSegment(absDb % 10 + '0');
        displayState.channelScrollBuffer[3] = SEG_d;
        displayState.channelScrollBuffer[4] = SEG_B_CUST;
        displayState.channelScrollLength = 5;
      } else {
        displayState.channelScrollBuffer[0] = SEG_DASH;
        displayState.channelScrollBuffer[1] = getSegment(absDb + '0');
        displayState.channelScrollBuffer[2] = SEG_d;
        displayState.channelScrollBuffer[3] = SEG_B_CUST;
        displayState.channelScrollLength = 4;
      }

      startScrollText(displayState.channelScrollBuffer, displayState.channelScrollLength, SCROLL_DELAY_CHANNEL);
      displayState.isChannelIntroActive = true; // re-set: startScrollText() -> stopAllAnimations() clears it
      timers.display.channelModeStart = millis();
    }
  }
}

void toggleChannelMode() {
  wakeDisplay();

  if (!displayState.channelModeActive) {
    displayState.channelModeActive = true;
    audioState.currentChannelMode = CHANNEL_LR;
    DBG_PRINTLN(F("Channel mode: LR"));
  } else {
    switch (audioState.currentChannelMode) {
    case CHANNEL_LR:
      audioState.currentChannelMode = CHANNEL_SURROUND;
      DBG_PRINTLN(F("Channel mode: SURROUND"));
      break;
    case CHANNEL_SURROUND:
      audioState.currentChannelMode = CHANNEL_CENTER;
      DBG_PRINTLN(F("Channel mode: CENTER"));
      break;
    case CHANNEL_CENTER:
      audioState.currentChannelMode = CHANNEL_SUB;
      DBG_PRINTLN(F("Channel mode: SUB"));
      break;
    case CHANNEL_SUB:
    default:
      audioState.currentChannelMode = CHANNEL_LR;
      DBG_PRINTLN(F("Channel mode: LR"));
      break;
    }
  }
  timers.display.channelModeStart = millis();

  int *channelVol = getCurrentChannelVolume();
  switch (audioState.currentChannelMode) {
  case CHANNEL_LR:
    startChannelAnimation(ANIM_LR, FRAMES(ANIM_LR), channelVol);
    break;
  case CHANNEL_SURROUND:
    startChannelAnimation(ANIM_SR, FRAMES(ANIM_SR), channelVol);
    break;
  case CHANNEL_CENTER:
    startChannelAnimation(ANIM_CE, FRAMES(ANIM_CE), channelVol);
    break;
  case CHANNEL_SUB:
    startChannelAnimation(ANIM_SB, FRAMES(ANIM_SB), channelVol);
    break;
  default:
    startChannelIntro();
    break;
  }
}

void exitChannelMode() {
  displayState.channelModeActive = false;
  audioState.currentChannelMode = CHANNEL_MASTER;
  displayState.isVolumeUnitAnimating = false;
  displayState.volumeUnitPending = false;
  displayState.volumeUnitHolding = false;
  displayState.isChannelIntroActive = false;
  displayState.channelBlinkActive = false;
  setUiState(DISP_IDLE);
  DBG_PRINTLN(F("Exited channel mode"));
}

void updateChannelBlink() {
  if (!displayState.channelBlinkActive || !displayState.channelModeActive ||
      displayState.uiState != DISP_CHANNEL_ADJUST) {  // I20
    return;
  }

  if (millis() - timers.display.lastChannelBlink >= BLINK_INTERVAL) {
    timers.display.lastChannelBlink = millis();
    displayState.channelBlinkState = !displayState.channelBlinkState;

    if (displayState.channelBlinkState) {
      showVolume(*getCurrentChannelVolume());
    } else {
      clearDisplay();
    }
  }
}

void checkChannelModeTimeout() {
  if (displayState.channelModeActive &&
      !displayState.isChannelIntroActive &&
      !displayState.isScrolling &&
      !displayState.volumeUnitPending &&
      !displayState.isVolumeUnitAnimating) {
    if (millis() - timers.display.channelModeStart >= CHANNEL_MODE_TIMEOUT) {
      displayState.channelBlinkActive = false;
      exitChannelMode();
      clearDisplay();
      displayState.isSleeping = true;
      LOG_INFO("Channel mode timeout (5s untouched) - display off\n");
    }
  }
}

// --- Display Functions ---

void showErrorDisplay() {
  setUiState(DISP_ERROR);
  static unsigned long lastErrorDisplayTime = 0;
  static bool errorDisplayState = false;

  if (millis() - lastErrorDisplayTime >= 1000) {
    lastErrorDisplayTime = millis();
    errorDisplayState = !errorDisplayState;

    if (errorDisplayState) {
      if (systemState.i2cError && systemState.i2sError) {
        updateDisplay(ERR_GEN);
      } else if (systemState.i2cError) {
        updateDisplay(ERR_I2C);
      } else if (systemState.i2sError) {
        updateDisplay(ERR_I2S);
      }
    } else {
      clearDisplay();
    }
  }
}

void updateErrorDisplay() {
  static bool errorWasActive = false;
  const bool errorActive = systemState.i2cError || systemState.i2sError;

  if (errorActive) {
    if (!errorWasActive) {
      errorWasActive = true;
      // an error pre-empts any marquee, else the scroll repaints over the pattern
      stopAllAnimations();
      displayState.isSleeping = false;  // never hide a fault behind a dark panel
      LOG_ERROR("Display: error indication active\n");
    }
    showErrorDisplay();
    return;
  }

  if (errorWasActive) {
    errorWasActive = false;
    if (displayState.uiState == DISP_ERROR) {
      setUiState(systemState.isPoweredOn ? DISP_IDLE : DISP_STANDBY);
    }
    displayState.forceRefresh = true;
    LOG_INFO("Display: fault cleared - resuming normal display\n");
  }
}

void showVolume(int volIndex) {
  if (systemState.i2cError || systemState.i2sError) {
    showErrorDisplay();
    return;
  }
  // right-aligned dB from the gain table's own scale: step 0 shows "----",
  // GAIN_UNITY_STEP (= MAX_VOLUME) shows "   0"; no step renders a "+" sign
  const int db = volumeStepToDb(volIndex);
  uint16_t segments[4] = {0x0000, 0x0000, 0x0000, 0x0000};

  if (volIndex == 0) {
    segments[0] = SEG_DASH;
    segments[1] = SEG_DASH;
    segments[2] = SEG_DASH;
    segments[3] = SEG_DASH;
  } else if (db == 0) {
    segments[3] = getSegment('0');
  } else {
    const int absDb = abs(db);
    const uint16_t sign = (db > 0) ? SEG_PLUS : SEG_DASH;
    if (absDb >= 10) {
      segments[1] = sign;
      segments[2] = getSegment(absDb / 10 + '0');
      segments[3] = getSegment(absDb % 10 + '0');
    } else {
      segments[2] = sign;
      segments[3] = getSegment(absDb + '0');
    }
  }
  updateDisplay(segments);
}

void prepareVolumeUnitSegments(int volIndex) {
  const int db = volumeStepToDb(volIndex);  // -GAIN_UNITY_STEP .. 0
  const int absDb = abs(db);

  displayState.volumeUnitSegments[0] = SEG_SPACE;
  displayState.volumeUnitSegments[1] = SEG_SPACE;
  displayState.volumeUnitSegments[2] = SEG_SPACE;
  displayState.volumeUnitSegments[3] = SEG_SPACE;
  displayState.volumeUnitSegments[4] = SEG_d;
  displayState.volumeUnitSegments[5] = SEG_B_CUST;

  if (db == 0) {
    displayState.volumeUnitSegments[3] = getSegment('0');
  } else if (absDb >= 10) {
    displayState.volumeUnitSegments[1] = (db > 0) ? SEG_PLUS : SEG_DASH;
    displayState.volumeUnitSegments[2] = getSegment(absDb / 10 + '0');
    displayState.volumeUnitSegments[3] = getSegment(absDb % 10 + '0');
  } else {
    displayState.volumeUnitSegments[2] = (db > 0) ? SEG_PLUS : SEG_DASH;
    displayState.volumeUnitSegments[3] = getSegment(absDb + '0');
  }
}

void updateVolumeUnitAnimation() {
  // I20: the dB-unit slide only owns the panel in the two volume states
  if (displayState.uiState != DISP_VOLUME &&
      displayState.uiState != DISP_CHANNEL_ADJUST) {
    displayState.volumeUnitPending = false;
    displayState.isVolumeUnitAnimating = false;
    displayState.volumeUnitHolding = false;
    return;
  }

  if (!systemState.isPoweredOn || audioState.isMuted || audioState.isRampingUp) {
    displayState.volumeUnitPending = false;
    displayState.isVolumeUnitAnimating = false;
    displayState.volumeUnitHolding = false;
    if (displayState.uiState == DISP_VOLUME) {
      setUiState(systemState.isPoweredOn ? DISP_IDLE : DISP_STANDBY);
    }
    return;
  }

  if (displayState.volumeUnitPending) {
    if (millis() - timers.display.volumeAdjustTime >= VOLUME_UNIT_SETTLE_DELAY) {
      displayState.volumeUnitPending = false;
      displayState.isVolumeUnitAnimating = true;
      displayState.volumeUnitHolding = false;
      displayState.volumeUnitStep = 1;
      timers.display.lastVolumeUnitAnim = millis();
      updateDisplay(&displayState.volumeUnitSegments[1], 4, 0);
    }
    return;
  }

  if (!displayState.isVolumeUnitAnimating) {
    return;
  }

  if (!displayState.volumeUnitHolding) {
    if (millis() - timers.display.lastVolumeUnitAnim >= VOLUME_UNIT_SLIDE_DELAY) {
      timers.display.lastVolumeUnitAnim = millis();
      displayState.volumeUnitStep++;
      if (displayState.volumeUnitStep >= 2) {
        updateDisplay(&displayState.volumeUnitSegments[2], 4, 0);
        displayState.volumeUnitHolding = true;
        timers.display.volumeUnitHoldStart = millis();
      } else {
        updateDisplay(&displayState.volumeUnitSegments[displayState.volumeUnitStep], 4, 0);
      }
    }
  } else {
    if (millis() - timers.display.volumeUnitHoldStart >= VOLUME_UNIT_HOLD_TIME) {
      displayState.isVolumeUnitAnimating = false;
      displayState.volumeUnitHolding = false;
      if (displayState.channelModeActive) {
        setUiState(DISP_CHANNEL_ADJUST);
        showVolume(*getCurrentChannelVolume());
        timers.display.channelModeStart = millis();
      } else {
        setUiState(DISP_IDLE);
        showVolume(audioState.channelVolumes[0]);
      }
    }
  }
}

void showBye() {
  if (systemState.i2cError || systemState.i2sError) {
    showErrorDisplay();
    return;
  }
  stopAllAnimations();
  setUiState(DISP_STANDBY);
  uint16_t bye[] = {SEG_B_CUST, SEG_Y_CUST, SEG_E_CUST, 0x0000};
  updateDisplay(bye);
}

void showBlue() {
  if (systemState.i2cError || systemState.i2sError) {
    showErrorDisplay();
    return;
  }
  stopAllAnimations();
  uint16_t blue[] = {SEG_B_CUST, SEG_L_CUST, SEG_U_CUST, SEG_E_CUST};
  updateDisplay(blue);
}

void showChannelVolume() {
  if (systemState.i2cError || systemState.i2sError) {
    showErrorDisplay();
    return;
  }
  showVolume(*getCurrentChannelVolume());
}

void showCommand(const uint16_t commandSegments[]) {
  if (systemState.i2cError || systemState.i2sError) {
    showErrorDisplay();
    return;
  }
  stopAllAnimations();
  displayState.showingCommand = true;
  setUiState(DISP_VOLUME);
  timers.display.commandDisplayStart = millis();
  updateDisplay(commandSegments);
}

// F12: the negotiated codec, as far as the library reports it. The A2DP codec type
// IDs are part of the wire protocol and stable, whereas the IDF enum names for them
// differ between releases (ESP_A2D_MCT_MAC exists in some, not others), so only the
// guaranteed SBC constant is used by name. Anything unlisted is shown as a raw codec
// byte by the caller, so an unexpected negotiation stays diagnosable.
const char *codecLabel(esp_a2d_mct_t type) {
  if (type == ESP_A2D_MCT_SBC) {
    return "SBC";
  }
  switch ((uint8_t)type) {
  case 0x01: return "AAC";  // Apple media codec (AAC family)
  case 0x02: return "AAC";  // MPEG-2/4 AAC
  case 0x06: return "MP3";
  case 0x07: return "MP2";
  default: return nullptr;
  }
}

// F12: one-shot "codec + sample rate" banner, e.g. "SBC 48K"
void showCodecInfo() {
  if (a2dp_sink == nullptr) {
    return;
  }
  const esp_a2d_mct_t type = a2dp_sink->get_audio_type();
  const uint16_t rate = a2dp_sink->sample_rate();
  const char *label = codecLabel(type);

  char rateText[6];
  if (rate > 0) {
    snprintf(rateText, sizeof(rateText), "%uK", (unsigned)((rate + 500) / 1000));
  } else {
    snprintf(rateText, sizeof(rateText), "??K");
  }

  char text[16];
  if (label != nullptr) {
    snprintf(text, sizeof(text), "%s %s", label, rateText);
  } else {
    snprintf(text, sizeof(text), "C%02X %s", (unsigned)type & 0xFF, rateText);
  }

  const uint8_t len =
      buildSegments(text, displayState.codecInfoSegments,
                    FRAMES(displayState.codecInfoSegments));
  if (len > 0) {
    LOG_INFO("Codec: %s\n", text);
    startScrollText(displayState.codecInfoSegments, len, SCROLL_DELAY_FAST);
  }
}

// The radio counterpart of showCodecInfo(): the station code, the codec and stream bitrate
// recorded in the table, and the sample rate the decoder actually settled on (so an AAC+
// stream shows its SBR-doubled rate). Same banner mechanism and the same display buffer -
// the two can never collide because they belong to different sources.
void showRadioInfo() {
  const RadioStation &st = RADIO_STATIONS[radioStation];

  char rateText[10];
  if (currentSampleRate > 0) {
    snprintf(rateText, sizeof(rateText), "%u.%uK", (unsigned)(currentSampleRate / 1000),
             (unsigned)((currentSampleRate % 1000) / 100));
  } else {
    snprintf(rateText, sizeof(rateText), "??K");
  }

  char text[40];
  snprintf(text, sizeof(text), "%s %s %s", st.code, st.info, rateText);

  const uint8_t len =
      buildSegments(text, displayState.codecInfoSegments,
                    FRAMES(displayState.codecInfoSegments));
  if (len > 0) {
    LOG_INFO("Radio info: %s  (%s)\n", text, st.name);
    startScrollText(displayState.codecInfoSegments, len, SCROLL_DELAY_FAST);
  }
}

void handleMuteBlinking() {
  if (systemState.i2cError || systemState.i2sError) {
    showErrorDisplay();
    return;
  }

  if (millis() - timers.display.lastBlink >= BLINK_INTERVAL) {
    timers.display.lastBlink = millis();
    displayState.blinkState = !displayState.blinkState;

    if (displayState.blinkState) {
      showVolume(audioState.channelVolumes[0]);
    } else {
      clearDisplay();
    }
  }
}

void handleBTBlinking() {
  if (systemState.i2cError || systemState.i2sError) {
    showErrorDisplay();
    return;
  }

  if (millis() - timers.display.lastBTBlink >= BLINK_INTERVAL) {
    timers.display.lastBTBlink = millis();
    displayState.btBlinkState = !displayState.btBlinkState;

    if (displayState.btBlinkState) {
      showBlue();
    } else {
      clearDisplay();
    }
  }
}

void handleAUXDisplay() {
  if (systemState.i2cError || systemState.i2sError) {
    showErrorDisplay();
    return;
  }

  if (!displayState.auxRampUpComplete) {
    if (millis() - timers.display.auxDisplayStart < AUX_DISPLAY_DURATION) {
      uint16_t aux[] = {SEG_A_CUST, SEG_U_CUST, SEG_X, SEG_SPACE};
      updateDisplay(aux);
    }
    else if (audioState.isRampingUp) {
      int rampProgress = (audioState.rampCurrentStep * audioState.rampTargetVolume) /
                         RAMP_TOTAL_STEPS;
      showVolume(constrain(rampProgress, 0, audioState.rampTargetVolume));
    } else {
      displayState.auxRampUpComplete = true;
      showVolume(audioState.channelVolumes[0]);
    }
  } else {
    if (!audioState.isMuted) {
      showVolume(audioState.channelVolumes[0]);
    }
  }
}

void handlePowerOffDisplay() {
  if (systemState.i2cError || systemState.i2sError) {
    showErrorDisplay();
    return;
  }

  if (displayState.showOffDisplay) {
    if (millis() - timers.display.powerOff < OFF_DISPLAY_DURATION) {
      // loop() calls this directly (a power-off leaves uiState at DISP_STANDBY, which
      // the normal renderer gate rejects), so throttle the repaint here
      static unsigned long lastByePaint = 0;
      if (millis() - lastByePaint >= DISPLAY_REFRESH_INTERVAL) {
        lastByePaint = millis();
        showBye();
      }
    } else {
      displayState.showOffDisplay = false;
      clearDisplay();
    }
  }
}

DisplayMode getDisplayMode() {
  if (audioState.currentMode == MODE_UPDATE) {
    return DISPLAY_UPDATE;
  }
  if (systemState.i2cError || systemState.i2sError) {
    return DISPLAY_ERROR;
  }
  if (!systemState.isPoweredOn) {
    return DISPLAY_OFF;
  }
  if (displayState.channelModeActive) {
    return DISPLAY_CHANNEL;
  }
  if (audioState.currentMode == MODE_AUX) {
    return audioState.isMuted ? DISPLAY_MUTE : DISPLAY_AUX;
  }
  if (audioState.currentMode == MODE_RADIO) {
    if (radioState != RADIO_STREAMING) {
      return DISPLAY_RADIO;  // connecting / noFi
    }
    return audioState.isMuted ? DISPLAY_MUTE : DISPLAY_VOLUME;
  }
  if (!a2dp_sink->is_connected()) {
    return DISPLAY_BLUETOOTH;
  }
  return audioState.isMuted ? DISPLAY_MUTE : DISPLAY_VOLUME;
}

void handleAllDisplays() {
  if (millis() - timers.display.lastDisplayUpdate < DISPLAY_REFRESH_INTERVAL) {
    return;
  }
  timers.display.lastDisplayUpdate = millis();

  // I20: explicit ownership test - this renderer serves the idle state, plus the
  // UPDATE mode banner (which has no uiState of its own when entered from standby)
  const bool updateMode = (audioState.currentMode == MODE_UPDATE);
  if ((!updateMode && displayState.uiState != DISP_IDLE) ||
      audioState.isRampingUp || displayState.isSleeping) {
    return;
  }

  switch (getDisplayMode()) {
  case DISPLAY_ERROR:
    showErrorDisplay();
    break;
  case DISPLAY_OFF:
    handlePowerOffDisplay();
    break;
  case DISPLAY_CHANNEL:
    showChannelVolume();
    break;
  case DISPLAY_MUTE:
    handleMuteBlinking();
    break;
  case DISPLAY_BLUETOOTH:
    handleBTBlinking();
    break;
  case DISPLAY_AUX:
    handleAUXDisplay();
    break;
  case DISPLAY_RADIO:
    if (radioState == RADIO_WIFI_FAILED) {
      updateDisplay(NO_WIFI_SEGS);
    } else if (radioFailCount >= RADIO_FAIL_LIMIT) {
      // repeated failures: say which kind it was instead of always "noSt"
      switch (radioFailReason) {
      case RADIO_REASON_DECODER: updateDisplay(AAC_FAIL_SEGS); break;
      case RADIO_REASON_MEMORY:  updateDisplay(MEM_FAIL_SEGS); break;
      case RADIO_REASON_STALL:   updateDisplay(STALL_SEGS); break;
      case RADIO_REASON_WIFI:    updateDisplay(NO_WIFI_SEGS); break;
      default:                   updateDisplay(NO_STATION_SEGS); break;
      }
    } else {
      // blink the station's own code while WiFi / the stream come up
      if (millis() - timers.display.lastBTBlink >= BLINK_INTERVAL) {
        timers.display.lastBTBlink = millis();
        displayState.btBlinkState = !displayState.btBlinkState;
      }
      if (displayState.btBlinkState) {
        showStationCode();
      } else {
        clearDisplay();
      }
    }
    break;
  case DISPLAY_VOLUME:
    showVolume(audioState.channelVolumes[0]);
    break;
  case DISPLAY_UPDATE:
    // blink while WiFi comes up, stay solid once the OTA server is listening, and
    // say so if the network never answered
    if (wifiConnecting) {
      if (millis() - timers.display.lastBTBlink >= BLINK_INTERVAL) {
        timers.display.lastBTBlink = millis();
        displayState.btBlinkState = !displayState.btBlinkState;
      }
      if (displayState.btBlinkState) {
        updateDisplay(MODE_UPDT_SEGS);
      } else {
        clearDisplay();
      }
    } else if (wifiConnectFailed) {
      updateDisplay(NO_WIFI_SEGS);
    } else {
      updateDisplay(MODE_UPDT_SEGS);
    }
    break;
  }
}

void checkCommandDisplayTimeout() {
  if (displayState.showingCommand &&
      (millis() - timers.display.commandDisplayStart >= COMMAND_DISPLAY_DURATION)) {
    displayState.showingCommand = false;
    if (displayState.uiState == DISP_VOLUME) {
      setUiState(DISP_IDLE);
    }
  }

  // Safety net: a volume display that no command and no dB-unit animation owns must hand
  // the panel back to DISP_IDLE. Without this, a volume change that starts no unit
  // animation (volume 0) left uiState stuck at DISP_VOLUME - and handleAllDisplays() only
  // paints while uiState is DISP_IDLE, so the panel froze and metadata titles never
  // appeared for the rest of the session.
  if (displayState.uiState == DISP_VOLUME && !displayState.showingCommand &&
      !displayState.isVolumeUnitAnimating && !displayState.volumeUnitPending &&
      (millis() - timers.display.volumeAdjustTime >= COMMAND_DISPLAY_DURATION)) {
    setUiState(DISP_IDLE);
  }
  if (displayState.showingSoundMode &&
      !displayState.isSoundModeAnimating &&
      (millis() - timers.display.soundModeDisplayStart >=
       SOUND_MODE_DISPLAY_DURATION)) {
    displayState.showingSoundMode = false;
    if (displayState.uiState == DISP_SOUND_MODE) {
      setUiState(DISP_IDLE);
    }
  }
  if (timers.display.lastUpdateKeyTime > 0 &&
      (millis() - timers.display.lastUpdateKeyTime > 2500)) {
    timers.display.lastUpdateKeyTime = 0;
    if (displayState.uiState == DISP_CONFIRM) {
      setUiState(systemState.isPoweredOn ? DISP_IDLE : DISP_STANDBY);
      displayState.forceRefresh = true;
    } else if (!systemState.isPoweredOn) {
      clearDisplay();
    } else if (displayState.uiState == DISP_IDLE) {
      displayState.forceRefresh = true;
    }
  }
}

// --- Volume Ramp ---

// Takes responsibility for putting the master cell at `target`. Returns true when that has been
// dealt with - written directly, already correct, or handed to the glide - and false when nothing
// was written because the cell must not be touched at all (unpowered, muted, a fault, or a master
// position that cannot be trusted).
//
// A false from an untrustworthy mirror is not a lost volume change: the caller has already
// recorded the new level in audioState.channelVolumes[0], and the next restoreDSPState() - a
// reconnect, a mode change, an I2C recovery - writes it. Declining is the point: writing from an
// invented starting position would be the very jump the glide exists to remove.
bool startHardwareGlide(int targetStep) {
  const int target = constrain(targetStep, MIN_VOLUME, MAX_VOLUME);

#if !HARDWARE_GLIDE_ENABLED
  return setGainParameter(MASTER_VOLUME_REGISTER_ADDR, target);
#else
  // Any new request supersedes the one in flight. Without this, a request that took the direct
  // path below would leave hwGlideTarget pointing at the previous, further destination, and
  // updateHardwareGlide() would carry on walking towards it.
  hwGlideActive = false;

  if (!systemState.isPoweredOn || audioState.isMuted || systemState.i2cError ||
      systemState.i2sError || !systemState.i2cConnectionValid ||
      audioState.isFadingOut || audioState.isRampingUp) {
    return false;
  }

  int current = 0;
  if (!masterValueIfKnown(&current)) {
    LOG_DEBUG("Glide: master position unknown - volume change not written\n");
    return false;
  }

  const int distance = abs(target - current);
  if (distance == 0) {
    return true;
  }
  if (distance <= HARDWARE_GLIDE_DIRECT_STEPS) {
    return setGainParameter(MASTER_VOLUME_REGISTER_ADDR, target);
  }

  hwGlideTarget = target;
  hwGlideActive = true;
  timers.hw.lastGlideStep = millis();
  LOG_DEBUG("Glide: %d -> %d\n", current, target);
  return true;
#endif
}

// Walks the master cell one step towards the glide target, at most one step per
// HARDWARE_GLIDE_STEP_MS. Each step re-reads the cell's recorded position, so a key held down
// simply re-targets from wherever the glide has reached.
void updateHardwareGlide() {
#if !HARDWARE_GLIDE_ENABLED
  return;
#else
  if (!hwGlideActive) {
    return;
  }

  // Anything here means something else owns the master cell now - a mute, a power-off, the
  // power-off fade, the panel ramp, a bus fault or an I2S rebuild - so abandon the glide instead
  // of walking against it.
  if (!systemState.isPoweredOn || audioState.isMuted || systemState.i2cError ||
      systemState.i2sError || !systemState.i2cConnectionValid ||
      audioState.isFadingOut || audioState.isRampingUp) {
    hwGlideActive = false;
    return;
  }

  if (millis() - timers.hw.lastGlideStep < HARDWARE_GLIDE_STEP_MS) {
    return;
  }
  timers.hw.lastGlideStep = millis();

  int current = 0;
  if (!masterValueIfKnown(&current)) {
    hwGlideActive = false;
    return;
  }

  // max(1, ...) matters even though the constant above is 1: a step of 0 would write the same
  // value for ever and never arrive, leaving hwGlideActive set for good.
  const int step = max(1, (int)HARDWARE_GLIDE_STEP_STEPS);
  const int next = (hwGlideTarget > current) ? min(current + step, hwGlideTarget)
                                             : max(current - step, hwGlideTarget);
  const bool arrived = (next == hwGlideTarget);

  // A failed write means the cell is in an unknown state, so the glide stops here rather than
  // continuing from a value that may never have landed. The requested level is still in
  // audioState.channelVolumes[0]: checkAndRecoverErrors() -> recoverI2C() and the next
  // restoreDSPState() push it.
  if (!setGainParameter(MASTER_VOLUME_REGISTER_ADDR, next)) {
    hwGlideActive = false;
    LOG_ERROR("Glide: write failed - stopping with %d steps still to go\n",
              abs(hwGlideTarget - current));
    return;
  }

  if (arrived) {
    hwGlideActive = false;
    LOG_DEBUG("Glide: arrived at %d\n", hwGlideTarget);
  }
#endif
}

void startVolumeRamp(int targetVolume) {
  if (systemState.i2cError || systemState.i2sError ||
      !systemState.isPoweredOn) {
    return;
  }

  stopAllAnimations();
  audioState.rampTargetVolume = constrain(targetVolume, MIN_VOLUME, MAX_VOLUME);
  audioState.rampCurrentStep = 0;
  audioState.isRampingUp = true;
  displayState.rampUpPending = false;
  displayState.auxRampUpComplete = false;
  timers.hw.lastRampStep = millis();

  LOG_DEBUG("Ramp to: %d\n", audioState.rampTargetVolume);
}

void updateVolumeRamp() {
  if (!audioState.isRampingUp) {
    return;
  }

  if (millis() - timers.hw.lastRampStep >= RAMP_STEP_INTERVAL) {
    timers.hw.lastRampStep = millis();
    audioState.rampCurrentStep++;

    if (systemState.i2cError || systemState.i2sError ||
        !systemState.isPoweredOn) {
      LOG_ERROR("Ramp aborted\n");
      audioState.isRampingUp = false;
      return;
    }

    if (audioState.rampCurrentStep < RAMP_TOTAL_STEPS) {
      int intermediateVol =
          (audioState.rampTargetVolume * audioState.rampCurrentStep) /
          RAMP_TOTAL_STEPS;

      showVolume(intermediateVol);
    } else {
      LOG_DEBUG("Ramp complete\n");
      audioState.isRampingUp = false;
      audioState.channelVolumes[0] = audioState.rampTargetVolume;
      // The panel ramp only animates the display: the cell itself is written once, here, so this
      // was a single 0 -> target jump and the last remaining one on the unmute paths. It glides
      // instead, which is what makes an unmute by the mute key come up smoothly too. The mute is
      // cleared first because the glide declines while muted, and the ramp completing IS the
      // unmute; if nothing could be written at all it is put back, so "muted" and "the cell is at
      // 0" cannot disagree.
      const bool wasMuted = audioState.isMuted;
      audioState.isMuted = false;
      if (!startHardwareGlide(audioState.rampTargetVolume) &&
          !setGainParameter(MASTER_VOLUME_REGISTER_ADDR,
                            audioState.rampTargetVolume)) {
        audioState.isMuted = wasMuted;
        LOG_ERROR("Ramp final step failed\n");
      }

      if (systemState.powerSeqState == POWER_SEQ_STARTING_RELAY) {
        systemState.powerSeqState = POWER_SEQ_ON;
        setAmpStandby(false);
        LOG_INFO("Volume ramp complete — system active\n");
      }

      // reset the sleep timer: the long boot sequence would otherwise sleep immediately
      wakeDisplay();
    }
  }
}

// --- Volume Adjustment ---

void adjustVolume(bool increase) {
  wakeDisplay();

  if (audioState.isMuted) {
    audioState.isMuted = false;
    audioState.isRampingUp = false;
    stopAllAnimations();

    int *volumePtr = displayState.channelModeActive ? getCurrentChannelVolume()
                                                    : &audioState.channelVolumes[0];
    uint16_t regAddr = displayState.channelModeActive ? getCurrentChannelRegister()
                                                      : MASTER_VOLUME_REGISTER_ADDR;

    if (increase) {
      *volumePtr = min(MAX_VOLUME, *volumePtr + 1);
    } else {
      *volumePtr = max(MIN_VOLUME, *volumePtr - 1);
    }
    markSettingsDirty();

    if (displayState.channelModeActive) {
      setGainParameter(regAddr, *volumePtr);
      // Leaving mute has to release the MASTER cell, not just the channel trim this branch
      // adjusts: it used to write only the trim, so unmuting with a channel selected said
      // "unmuted" while the master stayed at 0 and the unit stayed silent. The master's own
      // 0 -> target climb is the same jump the glide exists to remove, so it glides too.
      startHardwareGlide(audioState.channelVolumes[0]);
      showVolume(*volumePtr);
      setUiState(DISP_CHANNEL_ADJUST);
      // same refresh the unmuted path does: the 5 s deadline is measured from the
      // user's last adjustment, not from when channel mode was entered
      timers.display.channelModeStart = millis();
    } else {
      // Unmute by the volume key. This is the worst case for a pop - the cell is at 0 (mute) and
      // has to reach the target - and it used to be handed whole to the 900 ms panel ramp. The
      // glide gets there in ~10 ms per dB, so the audio comes back in a few hundred ms while
      // still walking the gain instead of snapping it. The panel ramp is dropped rather than run,
      // so the two cannot both own the cell. isMuted was cleared above, which is what lets the
      // glide run at all.
      displayState.rampUpPending = false;
      startHardwareGlide(*volumePtr);
      setUiState(DISP_VOLUME);
    }

    prepareVolumeUnitSegments(*volumePtr);
    timers.display.volumeAdjustTime = millis();
    displayState.volumeUnitPending = (*volumePtr > 0);
    displayState.isVolumeUnitAnimating = false;
    displayState.volumeUnitHolding = false;
    return;
  }

  if (audioState.isRampingUp) {
    audioState.isRampingUp = false;
  }

  stopAllAnimations();

  int *volumePtr;
  uint16_t regAddr;

  if (displayState.channelModeActive) {
    volumePtr = getCurrentChannelVolume();
    regAddr = getCurrentChannelRegister();
    timers.display.channelModeStart = millis();
    setUiState(DISP_CHANNEL_ADJUST);
  } else {
    volumePtr = &audioState.channelVolumes[0];
    regAddr = MASTER_VOLUME_REGISTER_ADDR;
    setUiState(DISP_VOLUME);
  }

  *volumePtr = increase ? min(MAX_VOLUME, *volumePtr + 1)
                        : max(MIN_VOLUME, *volumePtr - 1);

  if (regAddr == MASTER_VOLUME_REGISTER_ADDR) {
    // The master cell: glide to the new step rather than jumping to it. Holding the key retargets
    // the glide from wherever it has actually reached, so rapid repeats walk the cell instead of
    // stacking one large jump on another. A channel trim is a different cell and is still written
    // directly, which is also what its own display path expects.
    if (startHardwareGlide(*volumePtr)) {
      markSettingsDirty();
      DBG_PRINT(F("Vol: "));
      DBG_PRINTLN(*volumePtr);
    }
  } else if (setGainParameter(regAddr, *volumePtr)) {
    markSettingsDirty();
    DBG_PRINT(F("Vol: "));
    DBG_PRINTLN(*volumePtr);
  }

  showVolume(*volumePtr);
  prepareVolumeUnitSegments(*volumePtr);
  timers.display.volumeAdjustTime = millis();
  displayState.volumeUnitPending = (*volumePtr > 0);
  displayState.isVolumeUnitAnimating = false;
  displayState.volumeUnitHolding = false;
}

// --- Bluetooth Management ---

void startBluetoothTimeout() {
  timers.bt.connectionTimeout = millis();
  timers.bt.disconnectTime = millis();
  timers.bt.pausedTime = millis();
  // restart the pairing-memory budget for this session
  timers.bt.reconnectAttempts = 0;
  timers.bt.lastReconnectAttempt = millis();
  DBG_PRINTLN(F("BT timeout started"));
}

void resetBluetoothTimeout() {
  timers.bt.connectionTimeout = millis();
  timers.bt.disconnectTime = millis();
  timers.bt.pausedTime = millis();
  DBG_PRINTLN(F("BT timeout reset"));
}

void checkBluetoothTimeout() {
  if (!systemState.isPoweredOn || audioState.currentMode != MODE_BLUETOOTH) {
    return;
  }

  if (!a2dp_sink->is_connected()) {
    if (!timers.bt.hasEverConnected) {
      if (millis() - timers.bt.connectionTimeout >= BT_TIMEOUT_NEVER_CONNECTED) {
        LOG_INFO("BT timeout (never connected) — powering off\n");
        powerOffSystem();
      }
    } else {
      if (millis() - timers.bt.disconnectTime >= BT_TIMEOUT_DISCONNECTED) {
        LOG_INFO("BT timeout (disconnected) — powering off\n");
        powerOffSystem();
      }
    }
  } else {
    esp_a2d_audio_state_t state = a2dp_sink->get_audio_state();
    if (state == ESP_A2D_AUDIO_STATE_STARTED) {
      timers.bt.pausedTime = millis();
    } else {
      if (millis() - timers.bt.pausedTime >= BT_TIMEOUT_PAUSED) {
        LOG_INFO("BT timeout (paused/idle) — powering off\n");
        powerOffSystem();
      }
    }
  }
}

// F13: pairing memory - remember who is connected so a reconnect can be offered
void rememberPeerAddress() {
  if (a2dp_sink == nullptr) {
    return;
  }
  esp_bd_addr_t *peer = a2dp_sink->get_current_peer_address();
  if (peer == nullptr) {
    return;
  }
  if (haveRememberedPeer && memcmp(rememberedPeer, *peer, ESP_BD_ADDR_LEN) == 0) {
    return;
  }
  memcpy(rememberedPeer, *peer, ESP_BD_ADDR_LEN);
  haveRememberedPeer = true;
  markSettingsDirty();
  LOG_INFO("BT: remembered device %s\n", bdAddrToString(rememberedPeer));
}

void checkBluetoothConnection() {
  if (audioState.currentMode != MODE_BLUETOOTH) {
    return;
  }

  bool isConnected = a2dp_sink->is_connected();

  if (isConnected != displayState.wasConnected) {
    wakeDisplay();
  }

  // F13: while nothing is connected, keep offering a reconnect to the remembered
  // device. Bounded, so a phone that is switched off cannot keep the radio busy
  // forever; the attempt budget matches the BT auto-off window.
  if (!isConnected && haveRememberedPeer &&
      timers.bt.reconnectAttempts < RECONNECT_MAX_ATTEMPTS) {
    const unsigned long wait = (timers.bt.reconnectAttempts == 0)
                                   ? RECONNECT_FIRST_DELAY
                                   : RECONNECT_INTERVAL;
    if (millis() - timers.bt.lastReconnectAttempt >= wait) {
      timers.bt.lastReconnectAttempt = millis();
      timers.bt.reconnectAttempts++;
      DBG_PRINTF("BT: reconnect attempt %u\n", (unsigned)timers.bt.reconnectAttempts);
      a2dp_sink->connect_to(rememberedPeer);
    }
  }

  if (isConnected && !displayState.wasConnected) {
    startScrollText(CONNECT, FRAMES(CONNECT), SCROLL_DELAY_FAST);
    LOG_INFO("BT connected\n");
    displayState.rampUpPending = true;
    displayState.wasConnected = true;
    timers.bt.hasEverConnected = true;
    timers.bt.pausedTime = millis();
    resetBluetoothTimeout();
    timers.bt.metadataDelayStart = millis();
    timers.bt.peerNameScrollStart = millis();
    displayState.metadataDisplayPending = true;
    displayState.peerNamePending = true;
    displayState.codecInfoPending = true;  // F12: shown once the peer name is done
    peerNameLength = 0;
    memset(peerNameSegments, 0, sizeof(peerNameSegments));
    newPeerNameAvailable.store(false, std::memory_order_relaxed);

    rememberPeerAddress();  // F13

    // the sample-rate callback may have fired before the connection state updated
    uint16_t negotiatedRate = a2dp_sink->sample_rate();
    if (negotiatedRate > 0 && negotiatedRate != currentSampleRate) {
      updateSampleRate(negotiatedRate);
    }
  }

  if (isConnected && displayState.peerNamePending) {
    if (newPeerNameAvailable.load(std::memory_order_acquire)) {
      newPeerNameAvailable.store(false, std::memory_order_relaxed);
      char tempName[PEER_NAME_BUFFER_SIZE];
      portENTER_CRITICAL(&peerNameMux);
      memcpy(tempName, peerNamePendingBuffer, PEER_NAME_BUFFER_SIZE);
      portEXIT_CRITICAL(&peerNameMux);
      tempName[PEER_NAME_BUFFER_SIZE - 1] = '\0';

      char tempAscii[PEER_NAME_BUFFER_SIZE];
      if (sanitizeToAscii(tempName, PEER_NAME_BUFFER_SIZE, tempAscii,
                          sizeof(tempAscii))) {
        strncpy(lastPeerName, tempAscii, PEER_NAME_BUFFER_SIZE);
        lastPeerName[PEER_NAME_BUFFER_SIZE - 1] = '\0';
        peerNameLength =
            (uint8_t)min((int)strlen(tempAscii), PEER_NAME_BUFFER_SIZE - 1);
        for (uint8_t i = 0; i < peerNameLength; i++) {
          peerNameSegments[i] = getSegment(toupper((unsigned char)tempAscii[i]));
        }
        LOG_INFO("Peer: %s\n", tempAscii);
      }
    }

    // fallback: ignore get_peer_name() until it differs from the previous device (stale buffer)
    if (peerNameLength == 0) {
      const char *peerName = a2dp_sink->get_peer_name();
      char peerAscii[PEER_NAME_BUFFER_SIZE];
      if (sanitizeToAscii(peerName, PEER_NAME_BUFFER_SIZE, peerAscii,
                          sizeof(peerAscii)) &&
          (lastPeerName[0] == '\0' || strcmp(peerAscii, lastPeerName) != 0)) {
        strncpy(lastPeerName, peerAscii, PEER_NAME_BUFFER_SIZE);
        lastPeerName[PEER_NAME_BUFFER_SIZE - 1] = '\0';
        peerNameLength =
            (uint8_t)min((int)strlen(peerAscii), PEER_NAME_BUFFER_SIZE - 1);
        for (uint8_t i = 0; i < peerNameLength; i++) {
          peerNameSegments[i] = getSegment(toupper((unsigned char)peerAscii[i]));
        }
        LOG_INFO("Peer: %s\n", peerAscii);
      }
    }

    // the timeout must be checked before the scroll-delay branch, or it is unreachable
    unsigned long elapsed = millis() - timers.bt.peerNameScrollStart;
    if (peerNameLength == 0 && elapsed > PEER_NAME_TIMEOUT_MS) {
      displayState.peerNamePending = false;
      LOG_INFO("Peer name resolution timed out (or invalid)\n");
      // F12: no peer name to scroll, so show the codec banner now
      if (displayState.codecInfoPending) {
        displayState.codecInfoPending = false;
        showCodecInfo();
      }
    } else if (peerNameLength > 0 && elapsed >= PEER_NAME_SCROLL_DELAY) {
      displayState.peerNamePending = false;
      startScrollText(peerNameSegments, peerNameLength, SCROLL_DELAY_FAST);
    }
  }

  if (!isConnected && displayState.wasConnected) {
    LOG_INFO("BT disconnected\n");
    displayState.wasConnected = false;
    timers.bt.disconnectTime = millis();
    peerNameLength = 0;
    memset(peerNameSegments, 0, sizeof(peerNameSegments));
    newPeerNameAvailable.store(false, std::memory_order_relaxed);
    audioState.isRampingUp = false;
    displayState.metadataDisplayPending = false;
    displayState.peerNamePending = false;
    wakeDisplay();
    if (setGainParameter(MASTER_VOLUME_REGISTER_ADDR, 0)) {
      startBluetoothTimeout();
    }
  }

  // guard with !isRampingUp: startVolumeRamp() can early-return and re-fire this block every loop
  if (displayState.rampUpPending && !audioState.isRampingUp &&
      isConnected && !systemState.i2cError &&
      !systemState.i2sError && systemState.powerSeqState == POWER_SEQ_ON) {
    restoreDSPState(true);
    LOG_INFO("Channel volumes and multiplexer restored to DSP\n");
    startVolumeRamp(audioState.channelVolumes[0]);
  }
}

// --- Internet radio ---

bool radioActive() { return radioState != RADIO_IDLE; }

// Fills 4 panel segments with the current station's code (e.g. "GROV"), padded with
// blanks: the panel cannot render a station name, and "ST n" stopped being meaningful
// once the list grew past nine entries.
void stationCodeSegments(uint16_t *segments) {
  const char *code = RADIO_STATIONS[radioStation].code;
  for (uint8_t i = 0; i < DISPLAY_WIDTH; i++) {
    segments[i] = (code[i] != '\0') ? getSegment(code[i]) : SEG_SPACE;
  }
}

void showStationCode() {
  uint16_t seg[DISPLAY_WIDTH];
  stationCodeSegments(seg);
  updateDisplay(seg);
}

// ESP8266Audio output sink: collects the decoder's stereo samples and writes them to
// the shared ESP_I2S instance in blocks, like A2DPOutputAdapter does for Bluetooth.
class RadioI2SOutput : public AudioOutput {
 public:
  bool begin() override { fill = 0; return true; }

  bool SetRate(int hz) override {
    flush();
    hertz = hz;
    updateSampleRate((uint32_t)hz);  // no-op when the rate already matches
    return true;
  }

  bool ConsumeSample(int16_t sample[2]) override {
    // AudioGeneratorAAC::loop() pumps its decoded samples out in a while loop that
    // only yields when this returns false - the same backpressure contract the
    // library's own ESP32 output uses ("nothing was queued"). Returning true forever
    // keeps loop() inside the decoder for as long as the stream delivers data,
    // starving the panel, IR, the radio state machine and esp_task_wdt_reset(). False
    // means "this sample was NOT consumed": the generator re-reads it from its own
    // output buffer and offers it again on the next loop() call, so nothing is lost
    // or duplicated.
    if (fill >= RADIO_OUT_FRAMES * 2) {
      flush();       // blocking i2s->write(): this is what paces decoding to real time
      return false;  // hand control back to loop()
    }
    buf[fill++] = sample[0];
    buf[fill++] = sample[1];
    return true;
  }

  bool stop() override {
    // Flush the tail instead of dropping it: the decoder normally stops part way through a
    // block, and the ~1-255 frames already decoded would otherwise be thrown away. Skip it
    // while the driver is torn down for a rebuild - there is nothing left to write into.
    if (i2sRecoveryActive()) {
      fill = 0;
    } else {
      flush();
    }
    return true;
  }

  uint32_t frames = 0;  // decoded frames written since the stream was opened

 private:
  void flush() {
    if (fill == 0 || i2s == nullptr) {
      fill = 0;
      return;
    }
    const size_t bytes = fill * sizeof(int16_t);
    if (i2s->write((const uint8_t *)buf, bytes) != bytes) {
      i2sShortWrites.fetch_add(1, std::memory_order_relaxed);
    }
    frames += fill / 2;
    fill = 0;
  }

  int16_t buf[RADIO_OUT_FRAMES * 2];
  uint16_t fill = 0;
};

RadioI2SOutput radioOut;

// stream titles come through the same buffer the Bluetooth metadata uses
void radioMetadataCallback(void *cbData, const char *type, bool isUnicode, const char *string) {
  (void)cbData;
  (void)isUnicode;
  if (type != nullptr && string != nullptr && strcmp(type, "StreamTitle") == 0) {
    publishText(metadataPendingBuffer, METADATA_BUFFER_SIZE, &metadataMux,
                newMetadataAvailable, string);
  }
}

static void radioWifiBegin() {
  // Never power-cycle the radio here: this runs again on every retry, and repeated
  // disconnect(true) / mode() / begin() cycles are what make the WiFi stack assert and
  // reset the board. Bring STA up once, then only restart the association.
  if (WiFi.getMode() != WIFI_STA) {
    WiFi.mode(WIFI_STA);
  }
  WiFi.setSleep(false);
  if (WiFi.status() != WL_CONNECTED) {
    WiFi.begin(OTA_WIFI_SSID, OTA_WIFI_PASSWORD);
  }
  radioState = RADIO_WIFI_CONNECTING;
  radioStateSince = millis();
}

static void radioCloseStream() {
  if (radioAac != nullptr) {
    if (radioAac->isRunning()) {
      radioAac->stop();
    }
    delete radioAac;
    radioAac = nullptr;
  }
  if (radioBuf != nullptr) {
    radioBuf->close();
    delete radioBuf;
    radioBuf = nullptr;
  }
  if (radioSrc != nullptr) {
    radioSrc->close();
    delete radioSrc;
    radioSrc = nullptr;
  }
  radioOut.stop();
}

// opens the current station; the HTTP request inside the source blocks for up to a few
// seconds, which is inside the 10 s task watchdog
static void radioConnectStationBlocking() {
  radioCloseStream();
  if (WiFi.status() != WL_CONNECTED) {
    radioWifiBegin();
    return;
  }
  radioState = RADIO_CONNECTING;
  radioStateSince = millis();
  radioStalledSince = 0;
  radioLastFrames = 0;
  radioOut.frames = 0;

  LOG_INFO("Radio: %s  (%s)  heap=%u max block=%u\n", RADIO_STATIONS[radioStation].name,
                RADIO_STATIONS[radioStation].url, (unsigned)ESP.getFreeHeap(),
                (unsigned)ESP.getMaxAllocHeap());

  radioSrc = new (std::nothrow) AudioFileSourceICYStream(RADIO_STATIONS[radioStation].url);
  if (radioSrc == nullptr || !radioSrc->isOpen()) {
    LOG_ERROR("Radio: could not open the stream (reason=station, heap=%u max block=%u)\n",
                  (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
    radioFailReason = RADIO_REASON_STATION;
    radioFailCount++;
    radioCloseStream();  // updateRadio() retries after a pause
    return;
  }
  radioSrc->RegisterMetadataCB(radioMetadataCallback, nullptr);
  // Let the source heal a brief gap itself rather than handing the decoder a fatal zero. This is
  // the library's own recovery path, disabled by default; see the constant for why it matters.
  radioSrc->SetReconnect(RADIO_RECONNECT_TRIES, RADIO_RECONNECT_DELAY_MS);

  // The Helix decoder claims all of its state from the constructor: InitSBR() wants
  // sizeof(PSInfoSBR) = 50,788 bytes in ONE block and prints "OOM in SBR, can't allocate
  // 50788 bytes" when it cannot get one. So it is built BEFORE the stream buffer, while
  // the largest free block is still whole.
  if (ESP.getMaxAllocHeap() < RADIO_AAC_MIN_BLOCK) {
    LOG_ERROR("Radio: no %u-byte block for the AAC decoder (reason=memory, max block %u)\n",
                  (unsigned)RADIO_AAC_MIN_BLOCK, (unsigned)ESP.getMaxAllocHeap());
    radioFailReason = RADIO_REASON_MEMORY;
    radioFailCount++;
    radioCloseStream();
    return;
  }
  // Kept from the later hardening: nothrow instead of plain new, so an allocation failure
  // fails the station rather than calling abort() and rebooting the board.
  radioAac = new (std::nothrow) AudioGeneratorAAC();
  if (radioAac == nullptr) {
    LOG_ERROR("Radio: could not allocate the decoder object (reason=memory)\n");
    radioFailReason = RADIO_REASON_MEMORY;
    radioFailCount++;
    radioCloseStream();
    return;
  }
  radioBuf = new (std::nothrow) AudioFileSourceBuffer(radioSrc, RADIO_BUFFER_BYTES);
  if (radioBuf == nullptr) {
    // AudioGeneratorAAC::begin() does reject a null source, so this cannot dereference a
    // null today - but relying on that would report the failure as "decoder start failed"
    // and would break outright if a future library drops the check.
    LOG_ERROR("Radio: could not allocate the stream buffer (reason=memory)\n");
    radioFailReason = RADIO_REASON_MEMORY;
    radioFailCount++;
    radioCloseStream();
    return;
  }
  LOG_INFO("Radio: decoder+buffer ready, heap=%u max block=%u\n",
                (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());

  if (!radioAac->begin(radioBuf, &radioOut)) {
    LOG_ERROR("Radio: decoder start failed (reason=decoder, heap=%u max block=%u)\n",
                  (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
    radioFailReason = RADIO_REASON_DECODER;
    radioFailCount++;
    radioCloseStream();
  }
}

// Opening the HTTP stream (DNS, connect, headers) can block for several seconds, and
// longer than the 10 s task watchdog when the network is slow. Same approach the OTA
// start uses: leave the watchdog for the duration, then re-arm it.
static void radioConnectStation() {
  esp_task_wdt_delete(xTaskGetCurrentTaskHandle());
  radioConnectStationBlocking();
  esp_task_wdt_add(xTaskGetCurrentTaskHandle());
  esp_task_wdt_reset();
}

// The caller has already ended the A2DP sink (stopOutgoingSource / switchToUpdateMode /
// boot). I2S stays open and owned by ESP_I2S the whole time.
void startRadio() {
  if (radioState != RADIO_IDLE) {
    return;
  }
  audioLogger = &Serial;  // ESP8266Audio prints why a decoder/source step failed
  radioFailCount = 0;

  // the A2DP sink was ended by the caller; give the controller memory back as well
  if (!radioBtMemFreed) {
    a2dp_sink->end(RADIO_RELEASE_BT_MEMORY != 0);
    radioBtMemFreed = (RADIO_RELEASE_BT_MEMORY != 0);
  }

  // a rate parked by the previous Bluetooth session would otherwise be applied right
  // after the stream's own SetRate() and leave the I2S clock wrong
  pendingSampleRate.store(0, std::memory_order_release);

  radioWifiBegin();
  LOG_INFO("Radio: starting, heap=%u max block=%u\n",
                (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
}

void stopRadio() {
  if (radioState == RADIO_IDLE) {
    return;
  }
  radioCloseStream();
  radioState = RADIO_IDLE;
  radioScanActive = false;
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  LOG_INFO("Radio: stopped, heap=%u\n", (unsigned)ESP.getFreeHeap());
}

// One step of a browse: retune the table and repaint that station's code, but open nothing.
// Keeping the previous stream alive means walking all 28 stations costs no connections and
// no heap churn - the point of the feature, since every connect allocates the ~83 KB
// decoder.
static void radioScanStep(int delta) {
  radioStation = (uint8_t)((radioStation + delta + NUM_RADIO_STATIONS) % NUM_RADIO_STATIONS);
  radioScanSettleAt = millis();
  markSettingsDirty();

  uint16_t seg[DISPLAY_WIDTH];
  stationCodeSegments(seg);
  showCommand(seg);
}

void radioChangeStation(int delta) {
  // Holding NEXT/PREV browses: each repeat steps the panel to the next code, and the stream
  // is only opened once the key has been quiet for RADIO_SCAN_SETTLE_MS (updateRadio). A
  // single tap therefore behaves as it always did - the station opens ~0.7 s later - but the
  // IR handler no longer blocks the loop waiting for the HTTP open.
  radioFailCount = 0;
  radioScanActive = true;
  radioScanStep(delta);
  LOG_DEBUG("Radio: browsing, now on %s (%s)\n", RADIO_STATIONS[radioStation].name,
            RADIO_STATIONS[radioStation].info);
}

// Pumps the decoder once, with the timing instrumentation and the failure handling that both
// callers need. Station browsing used to call radioAac->loop() and discard the result, so a
// decoder that had stopped kept the panel showing a station it was no longer playing until the
// scan settled; browsing and streaming now behave identically.
static void pumpRadioDecoder() {
  if (radioAac == nullptr || !radioAac->isRunning()) {
    return;  // nothing open to pump
  }

  const uint32_t loopStartUs = micros();
  const bool stillRunning = radioAac->loop();
  const uint32_t loopUs = micros() - loopStartUs;

  if (loopUs > radioMaxLoopUs) {
    radioMaxLoopUs = loopUs;
  }
  if (loopUs > RADIO_LOOP_WARN_US) {
    radioLongLoopCount++;
    static unsigned long lastLongLoopLog = 0;
    if (millis() - lastLongLoopLog >= 1000) {  // rate limited: the log must not become the stall
      lastLongLoopLog = millis();
      LOG_ERROR("Radio: decoder loop() blocked %lu us (wifi=%d rssi=%d heap=%u)\n",
                (unsigned long)loopUs, (int)WiFi.status(), (int)WiFi.RSSI(),
                (unsigned)ESP.getFreeHeap());
    }
  }

  if (!stillRunning) {
    // The decoder treats a starved buffer like end of stream and stops for good. `frames` says
    // how much it decoded before dying: 0 means it never produced a single frame, so the data was
    // not decodable at all (wrong codec, or an error page served with HTTP 200) - not a
    // momentary underrun of a stream that was playing.
    LOG_ERROR("Radio: decoder stopped (reason=stall, frames=%lu open=%d wifi=%d rssi=%d heap=%u) - reconnecting\n",
              (unsigned long)radioOut.frames,
              (radioSrc != nullptr && radioSrc->isOpen()) ? 1 : 0,
              (int)WiFi.status(), (int)WiFi.RSSI(),
              (unsigned)ESP.getFreeHeap());
    radioFailReason = RADIO_REASON_STALL;

    // Count it like every other failure. This path used to leave radioFailCount alone, so the
    // panel never reached RADIO_FAIL_LIMIT from here: a decoder that died immediately reopened
    // every ~0.5 s for ever - blinking the station code and flashing a title between blinks -
    // with no fault ever shown and nothing to stop the churn. Counting it makes the fault
    // visible, and it is the input the delay below needs to back off.
    const bool firstFailure = (radioFailCount == 0);
    radioFailCount++;

    radioCloseStream();
    radioState = RADIO_CONNECTING;
    // Reopen promptly only for a one-off death of a stream that had been healthy. Once failures
    // repeat, wait the full reopen delay instead of hammering the station and the WiFi stack.
    radioStateSince = firstFailure ? (millis() - RADIO_REOPEN_FAST_TRACK_MS) : millis();
  }
}

// called every loop(): feeds the decoder and runs the WiFi/stream state machine
void updateRadio() {
  if (radioState == RADIO_IDLE) {
    return;
  }

  // The driver is torn down while an I2S rebuild is in flight; decoding into it would push PCM
  // at a dead channel. The settle window is ~200 ms and the stream buffer holds ~2 s, so this
  // is a pause rather than a dropout.
  if (i2sRecoveryActive()) {
    return;
  }

  // Station browsing (NEXT/PREV held). The previous stream keeps playing - or stays quiet if
  // there was none - while the user walks the table, and the chosen station is opened once
  // the key has been quiet for RADIO_SCAN_SETTLE_MS. Deliberately before the link check: a
  // browse should not be cut short by a WiFi hiccup.
  if (radioScanActive) {
    pumpRadioDecoder();
    if (millis() - radioScanSettleAt >= RADIO_SCAN_SETTLE_MS) {
      radioScanActive = false;
      LOG_INFO("Radio scan: settling on %s\n", RADIO_STATIONS[radioStation].name);
      radioConnectStation();
    }
    return;
  }

  // A dropped link must never be fed to the decoder. The read fails, the decoder stops and
  // the reconnect churn that follows is what used to end in a reset instead of "noFI":
  // close the stream first, then park in RADIO_WIFI_FAILED, which the panel renders as
  // noFI and which only retries every RADIO_RETRY_MS.
  if ((radioState == RADIO_STREAMING || radioState == RADIO_CONNECTING) &&
      WiFi.status() != WL_CONNECTED) {
    LOG_ERROR("Radio: WiFi lost (reason=wifi, heap=%u) - showing noFI\n",
                  (unsigned)ESP.getFreeHeap());
    radioFailReason = RADIO_REASON_WIFI;
    radioCloseStream();
    radioState = RADIO_WIFI_FAILED;
    radioStateSince = millis();
    return;
  }

  // one AAC frame per call; the blocking i2s->write() in the output paces it to real time
  pumpRadioDecoder();

  const unsigned long now = millis();
  switch (radioState) {
  case RADIO_WIFI_CONNECTING:
    if (WiFi.status() == WL_CONNECTED) {
      LOG_INFO("Radio: WiFi up, IP=%s\n", WiFi.localIP().toString().c_str());
      radioConnectStation();
    } else if (now - radioStateSince >= OTA_WIFI_TIMEOUT_MS) {
      // no disconnect(true) here - the association is left running and simply retried
      radioState = RADIO_WIFI_FAILED;
      radioStateSince = now;
      LOG_ERROR("Radio: WiFi timeout - retrying later\n");
    }
    break;

  case RADIO_WIFI_FAILED:
    if (now - radioStateSince >= RADIO_RETRY_MS) {
      radioWifiBegin();
    }
    break;

  case RADIO_CONNECTING:
    if (radioAac == nullptr) {
      // opening failed: pause, then try again (or redo WiFi if it dropped)
      if (now - radioStateSince >= RADIO_REOPEN_DELAY_MS) {
        if (WiFi.status() == WL_CONNECTED) {
          radioConnectStation();
        } else {
          radioWifiBegin();
        }
      }
    } else if (radioOut.frames >= RADIO_MIN_FRAMES) {
      radioState = RADIO_STREAMING;
      radioLastFrames = radioOut.frames;
      radioStalledSince = 0;
      radioFailCount = 0;
      radioFailReason = RADIO_REASON_NONE;
      LOG_INFO("Radio: streaming\n");
      // one-shot banner, exactly like the Bluetooth codec readout on connect
      showRadioInfo();
      // fade the master in now that audio is really flowing (BT does the same when
      // the peer connects)
      if (displayState.rampUpPending && !audioState.isRampingUp &&
          !audioState.isMuted && systemState.powerSeqState == POWER_SEQ_ON) {
        startVolumeRamp(audioState.channelVolumes[0]);
      }
    } else if (now - radioStateSince >= RADIO_STREAM_TIMEOUT_MS) {
      LOG_ERROR("Radio: stream did not start - retrying\n");
      if (WiFi.status() == WL_CONNECTED) {
        radioConnectStation();
      } else {
        radioWifiBegin();
      }
    }
    break;

  case RADIO_STREAMING:
    if (radioOut.frames != radioLastFrames) {
      radioLastFrames = radioOut.frames;
      radioStalledSince = 0;
    } else if (radioStalledSince == 0) {
      radioStalledSince = now;
    } else if (now - radioStalledSince >= RADIO_DROP_MS) {
      LOG_ERROR("Radio: stream stalled (wifi=%d rssi=%d heap=%u) - reconnecting\n",
                    (int)WiFi.status(), (int)WiFi.RSSI(), (unsigned)ESP.getFreeHeap());
      if (WiFi.status() == WL_CONNECTED) {
        radioConnectStation();
      } else {
        radioWifiBegin();
      }
    }

    break;

  default:
    break;
  }
}

// --- Mode Switching ---

// Brings the audio path of the source we are ALREADY on back up (and leaves it to
// startVolumeRamp() to fade the master gain in). Deliberately does not touch
// sourceVolume[] - see the note above switchToAUXMode().
// After a radio session the BT controller memory is gone until the next boot. The way
// back to Bluetooth is therefore a reboot: settings (source, volumes, power state) are
// written first, and setup() brings the unit back up in Bluetooth mode.
static void startBluetoothSink() {
  if (radioBtMemFreed) {
    LOG_INFO("Radio -> BT: rebooting to restore Bluetooth memory\n");
    markSettingsDirty();
    timers.prefs.lastSave = millis() - SETTINGS_SAVE_DEBOUNCE_MS;  // skip the debounce
    saveSettingsIfDirty();
    delay(100);
    ESP.restart();
  }
  a2dp_sink->start(btDeviceName);
}

void restoreSourceAudioPath(OperatingMode mode) {
  if (mode == MODE_AUX) {
    displayState.wasConnected = false;
    displayState.rampUpPending = true;
    audioState.isRampingUp = false;
    uint16_t aux[] = {SEG_A_CUST, SEG_U_CUST, SEG_X, SEG_SPACE};
    updateDisplay(aux);

    timers.display.auxDisplayStart = millis();
    displayState.auxRampUpComplete = false;

    if (!systemState.i2cError && !systemState.i2sError) {
      startVolumeRamp(audioState.channelVolumes[0]);
    }
    return;
  }

  if (mode == MODE_RADIO) {
    // like Bluetooth, the fade-in waits until audio is really flowing:
    // updateRadio() starts the ramp when the stream settles
    setGainParameter(MASTER_VOLUME_REGISTER_ADDR, 0);
    displayState.wasConnected = false;
    displayState.rampUpPending = true;
    audioState.isRampingUp = false;
    if (!systemState.i2sError) {
      startRadio();
    }
    // Announce the source the way AUX does, but with the whole word: a static 4-character
    // "RAD " was painted here and then overwritten by the connecting blink on the very next
    // 100 ms display refresh, so in practice the name was never seen (blank panel, then the
    // station code). The scroll owns the panel until it finishes, then hands it to the code
    // blink while the stream opens and to the volume display once audio flows.
    startScrollText(BOOT_RADIO, FRAMES(BOOT_RADIO), SCROLL_DELAY_FAST);
    return;
  }

  // Bluetooth: the mute also gates the sink restart, so it stays inside the if()
  if (setGainParameter(MASTER_VOLUME_REGISTER_ADDR, 0)) {
    if (!systemState.i2sError) {
      startBluetoothSink();
      // no delay needed: the BT stack initialises asynchronously
    }
    displayState.wasConnected = false;
    displayState.rampUpPending = true;
    audioState.isRampingUp = false;
    startBluetoothTimeout();
    showBlue();
  }
}

// The per-source volume slots are swapped ONLY on a real source change, i.e. only
// when currentMode still names the OUTGOING source. channelVolumes[0] always mirrors
// sourceVolume[currentMode], so swapping in any other case copies that same value over
// the other source's slot and destroys its saved volume. Leaving UPDATE mode is not a
// source change (currentMode is MODE_UPDATE there) and must not come through here:
// exitUpdateMode() calls restoreSourceAudioPath() instead.
static bool isSourceMode(OperatingMode m) {
  return m == MODE_BLUETOOTH || m == MODE_AUX || m == MODE_RADIO;
}

// the slot swap described above, for any source pair
static void swapSourceVolume(OperatingMode to) {
  if (isSourceMode(audioState.currentMode) && audioState.currentMode != to) {
    audioState.sourceVolume[audioState.currentMode] = audioState.channelVolumes[0];
    audioState.channelVolumes[0]                    = audioState.sourceVolume[to];
    LOG_INFO("Source volume restored: %d\n", audioState.channelVolumes[0]);
  } else {
    LOG_DEBUG("No source change - volume slots left untouched\n");
  }
}

// mute first to avoid pops, then tear down whatever the outgoing source was using
static void stopOutgoingSource(OperatingMode from) {
  setGainParameter(MASTER_VOLUME_REGISTER_ADDR, 0);
  if (from == MODE_BLUETOOTH) {
    a2dp_sink->end();
  } else if (from == MODE_RADIO) {
    stopRadio();
  }
}

void switchToAUXMode() {
  wakeDisplay();
  LOG_INFO("Switch to AUX\n");

  swapSourceVolume(MODE_AUX);
  stopOutgoingSource(audioState.currentMode);
  audioState.currentMode = MODE_AUX;
  markSettingsDirty();
  restoreSourceAudioPath(MODE_AUX);
}

void switchToBluetoothMode() {
  wakeDisplay();
  LOG_INFO("Switch to BT\n");

  swapSourceVolume(MODE_BLUETOOTH);
  stopOutgoingSource(audioState.currentMode);
  audioState.currentMode = MODE_BLUETOOTH;
  markSettingsDirty();
  restoreSourceAudioPath(MODE_BLUETOOTH);
}

void switchToRadioMode() {
  wakeDisplay();
  LOG_INFO("Switch to RADIO\n");

  swapSourceVolume(MODE_RADIO);
  stopOutgoingSource(audioState.currentMode);
  audioState.currentMode = MODE_RADIO;
  markSettingsDirty();
  restoreSourceAudioPath(MODE_RADIO);
}

void switchToUpdateMode() {
  preUpdateMode = audioState.currentMode;
  audioState.currentMode = MODE_UPDATE;
  stopAllAnimations();
  wakeDisplay();

  // cancel any ramp or fade so a finishing ramp cannot unmute the DSP during the update
  audioState.isRampingUp = false;
  cancelFadeOut();
  displayState.rampUpPending = false;

  LOG_INFO("Switch to UPDATE Mode\n");

  setGainParameter(MASTER_VOLUME_REGISTER_ADDR, 0);

  setAmpStandby(true);

  if (a2dp_sink != nullptr && preUpdateMode == MODE_BLUETOOTH) {
    a2dp_sink->end();
    displayState.wasConnected = false;
  }
  if (preUpdateMode == MODE_RADIO) {
    stopRadio();  // WiFi is handed to the OTA server below
  }

  digitalWrite(DSP_WP_PIN, LOW);
  updateDisplay(MODE_UPDT_SEGS);

  // WiFi/OTA is only brought up here, never at boot: Bluetooth keeps the radio to
  // itself unless the user asks for an update
  startOtaWifi();
}

void exitUpdateMode() {
  // a transfer in flight owns the flash: dropping WiFi now would abort it mid-write
  if (systemState.otaTransferActive) {
    LOG_ERROR("OTA transfer in progress - cannot leave UPDATE mode\n");
    return;
  }

  stopAllAnimations();
  wakeDisplay();
  LOG_INFO("Exiting UPDATE Mode\n");

  // radio back to Bluetooth before the sink is restarted
  stopOtaWifi();
  systemState.otaActive = false;

  digitalWrite(DSP_WP_PIN, HIGH);

  if (!systemState.isPoweredOn) {
    setAmpStandby(true);
    audioState.currentMode = preUpdateMode;
    systemState.powerSeqState = POWER_SEQ_OFF;
    setUiState(DISP_STANDBY);
    clearDisplay();
    LOG_INFO("Exited UPDATE while off: amp kept OFF, remaining in standby\n");
  } else {
    setAmpStandby(false);

    // Leaving UPDATE is NOT a source change, so this must not be routed through
    // switchToAUXMode()/switchToBluetoothMode(): their slot swap would store
    // channelVolumes[0] (this source's volume) into the OTHER source's slot and
    // destroy that source's saved volume - exiting UPDATE from a BT session used to
    // overwrite the saved AUX volume with the BT volume, and vice versa.
    // preUpdateMode is the mode we were already on, and switchToUpdateMode() never
    // touched channelVolumes[0] nor sourceVolume[], so restoring in place is exact.
    audioState.currentMode = preUpdateMode;
    markSettingsDirty();
    restoreSourceAudioPath(preUpdateMode);
  }
}

// --- Power Management ---

void finishBoot() {
  if (systemState.bootPhase == BOOT_PHASE_NONE && systemState.powerSeqState == POWER_SEQ_ON) {
    return;
  }

  // A key press during the boot chain lands here (handleIRCommands), and so does the
  // BOOT_MAX_MS fallback in updatePowerSequence(). The boot scroll that is still in flight
  // used to keep running afterwards and repaint over whatever the key had just put on the
  // panel, so presses looked ignored until the animation chain finished. This is the
  // system-wide "waiting for animations" report - cancel the animation with the boot.
  stopAllAnimations();

  systemState.bootPhase = BOOT_PHASE_NONE;
  systemState.powerSeqState = POWER_SEQ_ON;
  setAmpStandby(false);
  // the boot animation's real duration: compare it against BOOT_MAX_MS. Reaching here
  // right after "fallback triggered" means the animation did not fit in BOOT_MAX_MS.
  LOG_INFO("Boot complete — STB released (amplifier normal), DSP muted [%lu ms since power-on]\n", millis() - timers.hw.powerSequenceStart);

  if (!applySoundModeToDsp()) {
    // the boot still has to finish; the fault display reports the DSP, and the next apply
    // (sound-mode key, I2C recovery, reconnect) retries
    LOG_ERROR("DSP: sound mode not applied at boot\n");
  }

  if (audioState.currentMode == MODE_AUX) {
    startVolumeRamp(audioState.channelVolumes[0]);
  } else if (audioState.currentMode == MODE_BLUETOOTH && a2dp_sink != nullptr && a2dp_sink->is_connected()) {
    startVolumeRamp(audioState.channelVolumes[0]);
  } else if (audioState.currentMode == MODE_RADIO) {
    if (radioState == RADIO_STREAMING) {
      startVolumeRamp(audioState.channelVolumes[0]);
    } else {
      // updateRadio() starts the ramp once the stream settles
      setGainParameter(MASTER_VOLUME_REGISTER_ADDR, 0);
      LOG_INFO("Radio not streaming yet - waiting to ramp volume\n");
    }
  } else {
    // no peer yet: keep master muted until checkBluetoothConnection() starts the ramp
    setGainParameter(MASTER_VOLUME_REGISTER_ADDR, 0);
    LOG_INFO("BT not connected yet — waiting for connection to ramp volume\n");
  }
}

void updatePowerSequence() {
  // keyed on bootPhase, not powerSeqState: a volume ramp that completes during the
  // boot animation promotes powerSeqState to POWER_SEQ_ON, which used to disarm this
  // fallback and leave bootPhase at HELLO for the rest of the session - every later
  // completed scroll then replayed the boot sequence mid-session
  if (systemState.bootPhase != BOOT_PHASE_NONE &&
      millis() - timers.hw.powerSequenceStart >= BOOT_MAX_MS) {
    LOG_ERROR("Boot animation fallback triggered — finishing boot\n");
    finishBoot();
  }

  if (systemState.powerSeqState == POWER_SEQ_STOPPING_MUTED) {
    if (millis() - timers.hw.powerSequenceStart >= SOFT_STOP_DELAY_MS) {
      systemState.powerSeqState = POWER_SEQ_OFF;
      setAmpStandby(true);
      setDisplayBrightness(displayState.standbyBrightness);
      LOG_INFO("Soft Stop complete — AMP standby ACTIVE\n");
    }
  }
}

void powerOnSystem() {
  setAmpStandby(true);  // silent until the boot sequence finishes
  wakeDisplay();
  systemState.isPoweredOn = true;
  markSettingsDirty();
  // A power-on is the one moment a full DSP state can be re-pushed silently: the amplifier is in
  // standby and the master stays muted until finishBoot() ramps it up. Invalidating the mirror
  // here means a state that really was lost - a brownout clears the ADAU1401's parameter RAM
  // while its I2C still answers, and the design exports no readable register to detect that - can
  // be resynced by the user with POWER off / POWER on, instead of relying on an automatic re-push
  // that clicks mid-playback.
  dspAppliedStateValid = false;
  systemState.bootPhase = BOOT_PHASE_HELLO;
  systemState.powerSeqState = POWER_SEQ_STARTING_RELAY;
  timers.hw.powerSequenceStart = millis();

  audioState.isMuted = false;
  audioState.isFadingOut = false;
  displayState.blinkState = false;
  displayState.wasConnected = false;
  displayState.rampUpPending = false;
  audioState.isRampingUp = false;
  displayState.showOffDisplay = false;
  setDisplayBrightness(displayState.brightnessLevel);
  startScrollText(HELLO, FRAMES(HELLO), SCROLL_DELAY_FAST);

  if (systemState.i2cError)
    recoverI2C();
  // recoverI2S() no longer finishes the rebuild in one call: it stops the driver and hands the
  // rest to updateI2SRecovery(). Starting a source here would aim it at a dead I2S, so that
  // part is deferred to the end of the rebuild (I2S_REC_RESTART).
  const bool i2sRebuildInFlight = systemState.i2sError && recoverI2S();

  // soft start: keep master muted and the amp in standby until finishBoot()
  setGainParameter(MASTER_VOLUME_REGISTER_ADDR, 0);

  displayState.rampUpPending = true;

  if (i2sRebuildInFlight) {
    i2sRecoveryResumeSource = true;
  } else if (audioState.currentMode == MODE_BLUETOOTH) {
    startBluetoothSink();
    startBluetoothTimeout();
  } else if (audioState.currentMode == MODE_RADIO) {
    if (!systemState.i2sError) {
      startRadio();
    }
  } else {
    displayState.auxRampUpComplete = false;
  }

  LOG_INFO("Power ON sequence initiated (amp in standby, muted, waiting for boot finish...)\n");
}

void powerOffSystem() {
  systemState.isPoweredOn = false;
  markSettingsDirty();
  setUiState(DISP_STANDBY);
  systemState.bootPhase = BOOT_PHASE_NONE;

  // non-blocking fade to 0 so audio is silent before the amp cuts
  if (!systemState.i2cError && audioState.channelVolumes[0] > 0) {
    systemState.powerSeqState = POWER_SEQ_ON;
    audioState.isFadingOut    = true;
    audioState.fadeOutStartVol = audioState.channelVolumes[0];
    audioState.fadeOutStep    = FADE_OUT_STEPS;
    timers.hw.lastFadeStep    = millis();
    LOG_INFO("Power OFF: starting fade-out\n");
  } else {
    setGainParameter(MASTER_VOLUME_REGISTER_ADDR, 0);
    if (audioState.currentMode == MODE_BLUETOOTH) {
      a2dp_sink->end();
    } else if (audioState.currentMode == MODE_RADIO) {
      stopRadio();
    }
    displayState.wasConnected = false;
    displayState.rampUpPending = false;
    audioState.isRampingUp = false;

    systemState.powerSeqState = POWER_SEQ_STOPPING_MUTED;
    timers.hw.powerSequenceStart = millis();

    displayState.showOffDisplay = true;
    timers.display.powerOff = millis();
    showBye();
  }

  LOG_INFO("Power OFF sequence initiated\n");
}

// any path that revives the system during the ~315 ms fade must call this
void cancelFadeOut() {
  if (!audioState.isFadingOut) {
    return;
  }
  audioState.isFadingOut = false;
  audioState.fadeOutStep = 0;
  audioState.fadeOutStartVol = 0;
  LOG_INFO("Power OFF fade cancelled\n");
}

void updateFadeOut() {
  if (!audioState.isFadingOut) {
    return;
  }

  if (systemState.isPoweredOn) {
    cancelFadeOut();
    return;
  }

  if (millis() - timers.hw.lastFadeStep < FADE_OUT_INTERVAL) {
    return;
  }
  timers.hw.lastFadeStep = millis();

  if (audioState.fadeOutStep > 0) {
    audioState.fadeOutStep--;
    int vol = (audioState.fadeOutStartVol * audioState.fadeOutStep) / FADE_OUT_STEPS;
    setGainParameter(MASTER_VOLUME_REGISTER_ADDR, vol);
  } else {
    audioState.isFadingOut = false;
    setGainParameter(MASTER_VOLUME_REGISTER_ADDR, 0);
    if (audioState.currentMode == MODE_BLUETOOTH) {
      a2dp_sink->end();
    } else if (audioState.currentMode == MODE_RADIO) {
      stopRadio();
    }
    displayState.wasConnected   = false;
    displayState.rampUpPending  = false;
    audioState.isRampingUp      = false;

    systemState.powerSeqState   = POWER_SEQ_STOPPING_MUTED;
    timers.hw.powerSequenceStart = millis();

    displayState.showOffDisplay = true;
    timers.display.powerOff     = millis();
    showBye();
    LOG_INFO("Fade-out complete — entering POWER_SEQ_STOPPING_MUTED\n");
  }
}

// --- Metadata Callback ---

static constexpr uint8_t AVRC_ATTR_TITLE  = ESP_AVRC_MD_ATTR_TITLE;

void avrc_metadata_callback(uint8_t id, const uint8_t *text) {
  if (id != AVRC_ATTR_TITLE || text == nullptr) {
    return;
  }

  // runs on the library's app task: publishText() does the bounded copy and holds the lock
  // only across the memcpy. Anything that can block (Serial output, longer string work) is
  // left to the consumer in loop(), which must not stall the Bluetooth side of the stack.
  publishText(metadataPendingBuffer, METADATA_BUFFER_SIZE, &metadataMux,
              newMetadataAvailable, (const char *)text);
}

// --- Connection State Callback ---

// runs on the BT task (Core 0); the peer name is read on Core 1
void avrc_connection_state_callback(bool connected) {
  // registered so the library enables AVRC connection events (needed for metadata callbacks)
  (void)connected;
}

// --- Sample Rate Callback & Dynamic I2S Clock Reconfiguration ---

// true while the phone is streaming, i.e. while the sink's data callback may be
// writing into the I2S channel
bool isA2dpStreamActive() {
  return a2dp_sink != nullptr && audioState.currentMode == MODE_BLUETOOTH &&
         a2dp_sink->get_audio_state() == ESP_A2D_AUDIO_STATE_STARTED;
}

void updateSampleRate(uint32_t rate) {
  if (rate == 0 || rate == currentSampleRate) {
    return;
  }
  if (i2s == nullptr) {
    currentSampleRate = rate;
    return;
  }

  // configureTX() disables the TX channel before reconfiguring it, and the A2DP data
  // callback writes into that same channel from the Bluetooth task. Re-clocking
  // mid-stream makes the write fail, and a failed write wedges the Bluetooth task
  // (see A2DPOutputAdapter). Hold the request until playback stops instead.
  if (isA2dpStreamActive()) {
    pendingSampleRate.store(rate, std::memory_order_release);
    LOG_INFO("I2S: %lu Hz requested while streaming - deferred\n",
                  (unsigned long)rate);
    return;
  }

  if (i2s->configureTX(rate, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO)) {
    currentSampleRate = rate;
    systemState.i2sError = false;
    LOG_INFO("I2S clock set to %lu Hz\n", (unsigned long)rate);
    return;
  }

  // configureTX() returns without re-enabling the channel when a step fails, so put
  // the previous clock back. Tearing the driver down cannot recover a half-configured
  // channel (end() bails out on the first error and begin() then refuses the still
  // allocated channel), so keep the old rate and let the error path take over.
  LOG_ERROR("I2S: re-clock to %lu Hz failed - keeping %lu Hz\n",
                (unsigned long)rate, (unsigned long)currentSampleRate);
  if (!i2s->configureTX(currentSampleRate, I2S_DATA_BIT_WIDTH_16BIT,
                        I2S_SLOT_MODE_STEREO)) {
    systemState.i2sError = true;
  }
}

// runs on the BT task: publish the rate only, loop() (Core 1) applies it to I2S
void sample_rate_callback(uint16_t rate) {
  if (rate > 0) {
    pendingSampleRate.store(rate, std::memory_order_release);
  }
}

void peer_name_callback(char *peer_name) {
  // runs on the BT task: store the raw name, transliterate on Core 1
  if (peer_name != nullptr && isPlausibleText(peer_name, PEER_NAME_BUFFER_SIZE)) {
    publishText(peerNamePendingBuffer, PEER_NAME_BUFFER_SIZE, &peerNameMux,
                newPeerNameAvailable, peer_name);
  }
}

// --- IR Command Handler ---

void handleIRCommands() {
  if (millis() - timers.hw.lastIR < IR_DEBOUNCE_MS) {
    return;
  }

  // validate the address before the timer: foreign remotes must not consume our debounce window
  if (IrReceiver.decodedIRData.address != MY_REMOTE_ADDRESS) {
    return;
  }

  wakeDisplay();
  timers.hw.lastIR = millis();

  uint8_t command = IrReceiver.decodedIRData.command;
  bool isRepeat = IrReceiver.decodedIRData.flags & IRDATA_FLAGS_IS_REPEAT;

  DBG_PRINT(F("IR Code Received - Address: 0x"));
  DBG_PRINT(IrReceiver.decodedIRData.address, HEX);
  DBG_PRINT(F(", Command: 0x"));
  DBG_PRINT(command, HEX);
  if (isRepeat) {
    DBG_PRINTLN(F(" (Repeat)"));
  } else {
    DBG_PRINTLN();
  }

  if (audioState.currentMode == MODE_UPDATE && command != IR_CMD_UPDATE) {
    return;
  }

  if (!isRepeat) {
    if (command == IR_CMD_POWER) {
      stopAllAnimations();
      systemState.isPoweredOn ? powerOffSystem() : powerOnSystem();
      return;
    }
    if (command == IR_CMD_UPDATE) {
      if (audioState.currentMode == MODE_UPDATE) {
        exitUpdateMode();
      } else {
        unsigned long now = millis();
        if (timers.display.lastUpdateKeyTime > 0 &&
            (now - timers.display.lastUpdateKeyTime <= 2500)) {
          timers.display.lastUpdateKeyTime = 0;
          switchToUpdateMode();
        } else {
          timers.display.lastUpdateKeyTime = now;
          stopAllAnimations();
          updateDisplay(CONF_SEGS);
          // own the panel until the 2.5 s window closes
          setUiState(DISP_CONFIRM);
          LOG_INFO("UPDATE requested: press again within 2.5s or hold to confirm\n");
        }
      }
      return;
    }
    if (command == IR_CMD_BRIGHTNESS) {
      displayState.brightnessLevel = (displayState.brightnessLevel + 1) % 8;
      setDisplayBrightness(displayState.brightnessLevel);
      markSettingsDirty();
      return;
    }
  } else {
    if (command == IR_CMD_UPDATE && audioState.currentMode != MODE_UPDATE) {
      if (timers.display.lastUpdateKeyTime > 0 &&
          (millis() - timers.display.lastUpdateKeyTime >= 1500)) {
        timers.display.lastUpdateKeyTime = 0;
        switchToUpdateMode();
        return;
      }
    }
  }

  if (!systemState.isPoweredOn) {
    return;
  }

  // A key during the boot animation aborted the scroll chain without advancing
  // bootPhase, which held the amplifier in standby until the BOOT_MAX_MS fallback
  // (up to 9 s of silence). Finish the boot here and handle the key with the unit up.
  if (systemState.bootPhase != BOOT_PHASE_NONE) {
    finishBoot();
  }

  bool canControlMedia = a2dp_sink->is_connected() ||
                         audioState.currentMode == MODE_AUX ||
                         audioState.currentMode == MODE_RADIO;

  switch (command) {
  case IR_CMD_VOL_UP_A:
  case IR_CMD_VOL_UP_B:
    if (canControlMedia) {
      stopAllAnimations();
      adjustVolume(true);
    }
    break;

  case IR_CMD_VOL_DOWN_A:
  case IR_CMD_VOL_DOWN_B:
    if (canControlMedia) {
      stopAllAnimations();
      adjustVolume(false);
    }
    break;

  case IR_CMD_NEXT:
    if (audioState.currentMode == MODE_RADIO) {
      if (!isRepeat) {
        stopAllAnimations();
        radioChangeStation(1);
      } else if (radioScanActive) {
        radioScanStep(1);  // held: step through the codes, no connections yet
      }
    } else if (audioState.currentMode == MODE_BLUETOOTH && a2dp_sink->is_connected() &&
        !systemState.i2sError) {
      stopAllAnimations();
      if (!isRepeat) {
        a2dp_sink->next();
        showCommand(NEXT_CMD);
      } else {
        a2dp_sink->fast_forward();
      }
    }
    break;

  case IR_CMD_PREV:
    if (audioState.currentMode == MODE_RADIO) {
      if (!isRepeat) {
        stopAllAnimations();
        radioChangeStation(-1);
      } else if (radioScanActive) {
        radioScanStep(-1);  // held: step backwards through the codes
      }
    } else if (audioState.currentMode == MODE_BLUETOOTH && a2dp_sink->is_connected() &&
        !systemState.i2sError) {
      stopAllAnimations();
      if (!isRepeat) {
        a2dp_sink->previous();
        showCommand(PREV_CMD);
      } else {
        a2dp_sink->rewind();
      }
    }
    break;

  case IR_CMD_PLAY_PAUSE:
    if (!isRepeat && audioState.currentMode == MODE_RADIO) {
      // a live stream has no transport to control, so this reports the stream instead
      // (same banner as the Bluetooth codec readout)
      stopAllAnimations();
      showRadioInfo();
    } else if (!isRepeat && audioState.currentMode == MODE_BLUETOOTH &&
        a2dp_sink->is_connected() && !systemState.i2sError) {
      stopAllAnimations();
      if (a2dp_sink->get_audio_state() == ESP_A2D_AUDIO_STATE_STARTED) {
        a2dp_sink->pause();
        startScrollText(PAUSE, FRAMES(PAUSE), SCROLL_DELAY_FAST);
      } else {
        a2dp_sink->play();
        startScrollText(PLAY, FRAMES(PLAY), SCROLL_DELAY_FAST);
      }
    }
    break;

  case IR_CMD_SOUND_MODE:
    if (!isRepeat) {
      stopAllAnimations();
      toggleSoundMode();
    }
    break;

  case IR_CMD_CHANNEL_MODE:
    if (!isRepeat) {
      stopAllAnimations();
      toggleChannelMode();
    }
    break;

  case IR_CMD_MUTE:
    if (!isRepeat) {
      stopAllAnimations();
      audioState.isMuted = !audioState.isMuted;
      if (audioState.isMuted) {
        audioState.isRampingUp = false;
        setGainParameter(MASTER_VOLUME_REGISTER_ADDR, 0);
      } else {
        startVolumeRamp(audioState.channelVolumes[0]);
      }
    }
    break;

  case IR_CMD_MODE_SWITCH:
    if (!isRepeat) {
      stopAllAnimations();
      // RADIO -> AUX -> BT -> RADIO. Leaving radio must not land on Bluetooth: the BT
      // controller memory is released for the AAC decoder (a2dp_sink->end(true)) and can
      // only be re-acquired by restarting, so radio -> BT is the one transition that needs
      // a reboot. Exiting to AUX keeps that off the common path; the restart then happens
      // when Bluetooth is actually wanted.
      switch (audioState.currentMode) {
      case MODE_BLUETOOTH: switchToRadioMode();     break;
      case MODE_AUX:       switchToBluetoothMode(); break;
      default:             switchToAUXMode();       break;  // from RADIO
      }
    }
    break;
  }
}

// --- Error Checking ---

void checkAndRecoverErrors() {
  if (audioState.currentMode == MODE_UPDATE || systemState.otaActive) {
    return;
  }

  if (millis() - timers.hw.lastErrorCheck < ERROR_CHECK_INTERVAL) {
    return;
  }

  timers.hw.lastErrorCheck = millis();

  if ((systemState.i2cRetryCount >= MAX_RETRIES ||
       systemState.i2sRetryCount >= MAX_RETRIES) &&
      (millis() - timers.hw.lastRecoveryRearm >= RECOVERY_REARM_INTERVAL)) {
    timers.hw.lastRecoveryRearm = millis();
    if (systemState.i2cRetryCount >= MAX_RETRIES) {
      systemState.i2cRetryCount = 0;
      LOG_INFO("I2C recovery re-armed\n");
    }
    if (systemState.i2sRetryCount >= MAX_RETRIES) {
      systemState.i2sRetryCount = 0;
      LOG_INFO("I2S recovery re-armed\n");
    }
  }

  if (!systemState.i2cConnectionValid &&
      systemState.i2cRetryCount < MAX_RETRIES) {
    recoverI2C();
  }
  if (systemState.i2sError && systemState.i2sRetryCount < MAX_RETRIES) {
    recoverI2S();
  }
}

// --- OTA ---

// the TWDT may already be armed, so esp_task_wdt_init() can return
// ESP_ERR_INVALID_STATE; esp_task_wdt_reconfigure() (IDF >= 5.1) changes the timeout
void configureTaskWatchdog() {
  const esp_task_wdt_config_t wdtConfig = {.timeout_ms = WDT_TIMEOUT_SEC * 1000U,
                                           .idle_core_mask = 0,
                                           .trigger_panic = true};
  esp_err_t err = esp_task_wdt_init(&wdtConfig);

  if (err == ESP_ERR_INVALID_STATE) {
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 1, 0)
    err = esp_task_wdt_reconfigure(&wdtConfig);
    if (err != ESP_OK) {
      LOG_ERROR("Watchdog reconfigure failed: %d\n", (int)err);
    }
#else
    LOG_INFO("Watchdog already initialised (timeout unchanged)\n");
#endif
  } else if (err != ESP_OK) {
    LOG_ERROR("Watchdog init failed: %d\n", (int)err);
  }

  // explicit handle: some IDF versions reject NULL in esp_task_wdt_status()
  TaskHandle_t self = xTaskGetCurrentTaskHandle();
  if (esp_task_wdt_status(self) != ESP_OK) {
    err = esp_task_wdt_add(self);
    if (err != ESP_OK) {
      LOG_ERROR("Watchdog subscribe failed: %d\n", (int)err);
    }
  }

  LOG_INFO("Watchdog armed: %ds\n", WDT_TIMEOUT_SEC);
}

void enterOTAMode() {
  systemState.otaActive = true;
  stopAllAnimations();
  wakeDisplay();

  audioState.isRampingUp = false;
  cancelFadeOut();
  displayState.rampUpPending = false;

  setGainParameter(MASTER_VOLUME_REGISTER_ADDR, 0);
  setAmpStandby(true);

  if (a2dp_sink != nullptr && audioState.currentMode == MODE_BLUETOOTH) {
    a2dp_sink->end();
    displayState.wasConnected = false;
  }

  updateDisplay(OTA_SEGS);
  LOG_INFO("OTA: entering safe mode — DSP muted, amp standby, BT stopped\n");
}

// --- OTA / WiFi: on demand, only while UPDATE mode is active ---
// WiFi used to be connected at boot and left running for the whole session. That
// shares the radio with Bluetooth Classic (A2DP), and the coexistence arbitration
// costs link stability: devices that then fail to connect at all, and links that
// drop once audio starts. Starting the WiFi stack before the BT stack also changes
// how the two are initialised. WiFi is now only up inside UPDATE mode, where BT is
// already stopped, so the radio belongs to WiFi alone and OTA is more reliable too.

static unsigned long wifiConnectStart = 0;

void setupOtaCallbacks() {
  ArduinoOTA.setHostname(OTA_HOSTNAME);
  if (strlen(OTA_PASSWORD) > 0) {
    ArduinoOTA.setPassword(OTA_PASSWORD);
  }

  ArduinoOTA.onStart([]() {
    // runs on the Arduino task, safe to touch all globals
    String type = (ArduinoOTA.getCommand() == U_FLASH) ? "sketch" : "filesystem";
    LOG_INFO("OTA: start — type=%s\n", type.c_str());
    systemState.otaTransferActive = true;
    enterOTAMode();
    // disable the watchdog so a large flash cannot trigger a reset
    esp_task_wdt_delete(xTaskGetCurrentTaskHandle());
  });

  ArduinoOTA.onEnd([]() {
    systemState.otaTransferActive = false;
    LOG_INFO("OTA: complete — rebooting\n");
  });

  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    static uint8_t lastPct = 255;
    // total is 0 until the content length is known, and some core versions invoke this
    // callback once before that, so never divide by it. The 64-bit cast also keeps
    // progress * 100 from overflowing for a large image.
    if (total == 0) {
      return;
    }
    uint8_t pct = (uint8_t)((uint64_t)progress * 100 / total);
    if (pct / 10 != lastPct / 10) {
      lastPct = pct;
      LOG_INFO("OTA: %u%%\n", (unsigned)pct);
    }
  });

  ArduinoOTA.onError([](ota_error_t error) {
    LOG_ERROR("OTA error: %d\n", (int)error);
    // the transfer is gone but the sketch is still running: drop the OTA flags so
    // the user can leave UPDATE mode (and retry) instead of being stuck muted
    systemState.otaTransferActive = false;
    systemState.otaActive = false;
    configureTaskWatchdog();
  });
}

// starts the WiFi connection without blocking; updateOtaWifi() finishes the job
void startOtaWifi() {
  if (systemState.wifiReady || wifiConnecting) {
    return;
  }

  LOG_INFO("OTA: connecting to %s ...\n", OTA_WIFI_SSID);

  WiFi.mode(WIFI_STA);
  WiFi.begin(OTA_WIFI_SSID, OTA_WIFI_PASSWORD);
  wifiConnecting = true;
  wifiConnectFailed = false;
  wifiConnectStart = millis();
}

void stopOtaWifi() {
  // nothing was ever started (WiFi is not initialised at boot): leave the driver alone
  if (!systemState.wifiReady && !wifiConnecting && !wifiConnectFailed) {
    return;
  }

  if (systemState.wifiReady) {
    ArduinoOTA.end();
    systemState.wifiReady = false;
  }
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  wifiConnecting = false;
  wifiConnectFailed = false;
  LOG_INFO("OTA: WiFi off\n");
}

void updateOtaWifi() {
  if (!wifiConnecting) {
    return;
  }

  if (WiFi.status() == WL_CONNECTED) {
    wifiConnecting = false;
    wifiConnectFailed = false;
    LOG_INFO("OTA: connected, IP=%s\n", WiFi.localIP().toString().c_str());
    ArduinoOTA.begin();
    systemState.wifiReady = true;
    LOG_INFO("OTA: server started — listening for firmware push\n");
    return;
  }

  if (millis() - wifiConnectStart >= OTA_WIFI_TIMEOUT_MS) {
    wifiConnecting = false;
    wifiConnectFailed = true;
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    LOG_ERROR("OTA: WiFi timeout — no OTA server; leave and re-enter UPDATE to retry\n");
  }
}

void updateOTA() {
  updateOtaWifi();
  if (!systemState.wifiReady) {
    return;
  }
  ArduinoOTA.handle();
}

// Minimal serial console (F13): the Bluetooth name is persisted, so it has to be
// settable without a rebuild. Non-blocking; reads at most one line per iteration.
//   name            print the current name
//   name <text>     set and persist a new name (2..BT_NAME_MAX printable chars)
//   forget          drop the remembered device and disconnect
//   info            name, pairing, codec/rate, uptime, free heap
void handleSerialCli() {
  static char line[BT_NAME_MAX + 8];
  static uint8_t len = 0;

  while (Serial.available() > 0) {
    const char c = (char)Serial.read();
    if (c == '\r') {
      continue;
    }
    if (c != '\n') {
      if (len < sizeof(line) - 1) {
        line[len++] = c;
      } else {
        len = 0;  // overlong line: drop it
      }
      continue;
    }

    line[len] = '\0';
    len = 0;
    if (line[0] == '\0') {
      continue;
    }

    if (strncmp(line, "name", 4) == 0 && line[4] == '\0') {
      LOG_INFO("BT name: %s\n", btDeviceName);
    } else if (strncmp(line, "name ", 5) == 0) {
      const char *newName = line + 5;
      if (isPlausibleText(newName, BT_NAME_MAX) &&
          strlen(newName) <= BT_NAME_MAX) {
        strncpy(btDeviceName, newName, sizeof(btDeviceName) - 1);
        btDeviceName[sizeof(btDeviceName) - 1] = '\0';
        markSettingsDirty();
        LOG_INFO("BT name set to '%s' - used from the next start()\n", btDeviceName);
      } else {
        LOG_INFO("Name must be 2..24 printable ASCII characters\n");
      }
    } else if (strcmp(line, "forget") == 0) {
      haveRememberedPeer = false;
      memset(rememberedPeer, 0, sizeof(rememberedPeer));
      markSettingsDirty();
      if (a2dp_sink != nullptr) {
        a2dp_sink->disconnect();
      }
      LOG_INFO("Forgot the remembered device\n");
    } else if (strcmp(line, "info") == 0) {
      // Everything a remote debugging session would otherwise have to ask for; the radio and
      // DSP lines follow below.
      LOG_INFO("build: %s %s  sketch=%u/%u bytes  cfgVer=%u/%u\n", __DATE__, __TIME__,
                    (unsigned)ESP.getSketchSize(), (unsigned)ESP.getFreeSketchSpace(),
                    (unsigned)settingsConfigVersion, (unsigned)CURRENT_CONFIG_VERSION);
      LOG_INFO("chip: %s rev%u %ucore %uMHz  flash=%uMB  uptime=%lus\n",
                    ESP.getChipModel(), (unsigned)ESP.getChipRevision(),
                    (unsigned)ESP.getChipCores(), (unsigned)ESP.getCpuFreqMHz(),
                    (unsigned)(ESP.getFlashChipSize() / (1024UL * 1024UL)),
                    millis() / 1000);
      // the 8-bit pool is the one malloc() can actually be served from; ESP.getFreeHeap()
      // counts MALLOC_CAP_INTERNAL, which includes IRAM malloc can never use
      LOG_INFO("heap: free=%u minFree=%u largest8bit=%u\n", (unsigned)ESP.getFreeHeap(),
                    (unsigned)ESP.getMinFreeHeap(),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
      // pwr is what gates the radio fade-in (startVolumeRamp needs POWER_SEQ_ON): without it a
      // "streaming but silent" report cannot be told apart from a muted one from here.
      LOG_INFO("state: mode=%d vol=%d sound=%d muted=%d ramp=%d pwr=%d\n",
                    (int)audioState.currentMode, audioState.channelVolumes[0],
                    (int)audioState.currentSoundMode, (int)audioState.isMuted,
                    (int)audioState.isRampingUp, (int)systemState.powerSeqState);
      // radio state, for the same kind of remote debugging this console exists for
      static const char *const radioStateNames[] = {"idle", "wifi-connecting", "noFi",
                                                    "connecting", "streaming"};
      const uint8_t rs = (uint8_t)radioState;
      LOG_INFO("radio: %s stn=%u/%u %s %s fails=%u rate=%lu wifi=%d rssi=%d ip=%s\n",
                    radioStateNames[rs < 5 ? rs : 0], (unsigned)radioStation + 1,
                    (unsigned)NUM_RADIO_STATIONS, RADIO_STATIONS[radioStation].code,
                    RADIO_STATIONS[radioStation].info, (unsigned)radioFailCount,
                    (unsigned long)currentSampleRate, (int)WiFi.status(), (int)WiFi.RSSI(),
                    WiFi.localIP().toString().c_str());
      // decoder timing: the evidence for whether loop() ever overruns its backpressure budget
      LOG_INFO("radio: decoder maxLoop=%luus longLoops=%lu (>%luus)\n",
                    (unsigned long)radioMaxLoopUs, (unsigned long)radioLongLoopCount,
                    (unsigned long)RADIO_LOOP_WARN_US);
      LOG_INFO("dsp: i2c=%s i2s=%s i2cRetries=%u i2sRetries=%u\n",
                    systemState.i2cConnectionValid ? "ok" : "FAIL",
                    systemState.i2sError ? "FAIL" : "ok",
                    (unsigned)systemState.i2cRetryCount,
                    (unsigned)systemState.i2sRetryCount);
      if (haveRememberedPeer) {
        LOG_INFO("remembered peer: %s\n", bdAddrToString(rememberedPeer));
      } else {
        LOG_INFO("no remembered peer\n");
      }
      if (a2dp_sink != nullptr && a2dp_sink->is_connected()) {
        const char *peer = a2dp_sink->get_peer_name();
        LOG_INFO("bt: name=%s codec=%02X rate=%u peer=%s\n", btDeviceName,
                      (unsigned)a2dp_sink->get_audio_type() & 0xFF,
                      (unsigned)a2dp_sink->sample_rate(),
                      (peer != nullptr && peer[0] != '\0') ? peer : "?");
      } else {
        LOG_INFO("bt: name=%s not connected\n", btDeviceName);
      }
    } else {
      LOG_INFO("Commands: name | name <text> | forget | info\n");
    }
  }
}

// --- Setup ---

void setup() {
  Serial.begin(115200);

#if BT_LIB_DEBUG_LOG
  // surfaces the A2DP/I2S library's own logs ("audio state: Started", "i2s_write
  // failed", ...) which are otherwise compiled out at the default log level
  esp_log_level_set("*", ESP_LOG_INFO);
  LOG_INFO("Library logging enabled (BT_LIB_DEBUG_LOG)\n");
#endif

  setAmpStandby(true);  // silent from the first instruction until the boot sequence finishes
  pinMode(DSP_WP_PIN, OUTPUT);
  digitalWrite(DSP_WP_PIN, HIGH);

  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(I2C_CLOCK_SPEED);
  Wire.setTimeOut(I2C_TIMEOUT);

  if (checkI2CConnection()) {
    LOG_INFO(DSP_PART_NAME " found" "\n");
  } else {
    LOG_ERROR(DSP_PART_NAME " NOT found!" "\n");
  }

  IrReceiver.begin(IR_RECEIVE_PIN, DISABLE_LED_FEEDBACK);  // no feedback LED pin juggling

  // HT16K33 on its own I2C bus (Wire1, pins 4/16)
  Wire1.begin(HT16K33_SDA, HT16K33_SCL);
  Wire1.setTimeOut(I2C_TIMEOUT);  // bound a stuck display bus like the DSP bus
  displayState.displayPresent = display.begin(HT16K33_I2C_ADDRESS, &Wire1);
  if (!displayState.displayPresent) {
    // every display write becomes a no-op instead of blocking on a missing device
    LOG_ERROR("HT16K33 display not found - display output disabled\n");
  }

  displayState.standbyBrightness = 0x01;
  setUiState(DISP_IDLE);
  displayState.showingSoundMode = false;
  displayState.wasConnected = false;
  displayState.btBlinkState = false;
  displayState.forceRefresh = true;
  displayState.cachedBrightness = BRIGHTNESS_CACHE_INVALID;

  i2s = new I2SClass();
  // the sink talks to the I2S through the adapter, never directly (see the adapter)
  a2dpOutput.setTarget(*i2s);
  a2dp_sink = new BluetoothA2DPSink(a2dpOutput);

  i2s->setPins(I2S_SCK, I2S_WS, I2S_SDOUT);
  if (!i2s->begin(I2S_MODE_STD, currentSampleRate, I2S_DATA_BIT_WIDTH_16BIT,
                  I2S_SLOT_MODE_STEREO, I2S_STD_SLOT_BOTH)) {
    LOG_ERROR("I2S init failed\n");
    systemState.i2sError = true;
  }

  loadSettings();
  ensureSettingsVersion();

  // restore channel volumes only when the DSP is reachable, to avoid silent writes
  if (systemState.i2cConnectionValid) {
    restoreDSPState(true);
    LOG_INFO("All channel volumes and multiplexer restored to DSP (Master muted for soft start)\n");
  } else {
    LOG_ERROR("DSP not found — skipping channel volume restore\n");
  }

  // watchdog first: nothing below should be able to stall unattended
  configureTaskWatchdog();

  // OTA callbacks are registered once here; WiFi and the OTA server themselves only
  // come up when the user enters UPDATE mode. Bringing WiFi up before Bluetooth was
  // what made devices fail to connect or drop out mid-playback.
  setupOtaCallbacks();

  // register callbacks before starting A2DP / powerOnSystem()
  a2dp_sink->set_avrc_metadata_callback(avrc_metadata_callback);
  a2dp_sink->set_avrc_connection_state_callback(avrc_connection_state_callback);
  a2dp_sink->set_sample_rate_callback(sample_rate_callback);
  a2dp_sink->set_peer_name_callback(peer_name_callback);

  bool targetPowerState = systemState.isPoweredOn;
  systemState.isPoweredOn = false;

  if (targetPowerState) {
    powerOnSystem();
  } else {
    systemState.powerSeqState = POWER_SEQ_OFF;
    setAmpStandby(true);
    setDisplayBrightness(displayState.standbyBrightness);
    setUiState(DISP_STANDBY);
    clearDisplay();
  }

  // playback-status callback is deprecated; get_audio_state() is polled instead

  LOG_INFO("Setup complete\n");
  LOG_INFO("Serial commands: name | name <text> | forget | info\n");
}

// --- Main Loop ---

void loop() {

  esp_task_wdt_reset();

  // Bring-up diagnostics for the "remote waits for the animation" report: a slow pass is
  // what is felt as latency, and this names the phase responsible. Remove once confirmed.
  const unsigned long passStart = millis();
  unsigned long phaseRadio = 0;

  updateOTA();
  {
    const unsigned long t = millis();
    updateRadio();
    phaseRadio = millis() - t;
  }

  // apply the published rate here, in the Core 1 I2S/DSP context, and only while no
  // stream is running: updateSampleRate() disables the TX channel, which must never
  // happen under the sink's writer. Nor while a rebuild is in flight - re-clocking a channel
  // that recoverI2S() has just torn down is what the rebuild is there to undo.
  if (!isA2dpStreamActive() && !i2sRecoveryActive()) {
    uint32_t requestedSampleRate =
        pendingSampleRate.exchange(0, std::memory_order_acquire);
    if (requestedSampleRate != 0) {
      updateSampleRate(requestedSampleRate);
    }
  }

  // short I2S writes are absorbed by A2DPOutputAdapter so they cannot wedge the
  // Bluetooth task; report them (rate limited, cumulative) instead of dropping audio
  // silently
  static uint32_t droppedWrites = 0;
  static unsigned long lastWriteReport = 0;
  droppedWrites += i2sShortWrites.exchange(0, std::memory_order_relaxed);
  if (droppedWrites > 0 && millis() - lastWriteReport >= 1000) {
    lastWriteReport = millis();
    LOG_ERROR("I2S: %lu short write(s) dropped so far\n",
                  (unsigned long)droppedWrites);
  }

  handleSerialCli();

  if (IrReceiver.decode()) {
    handleIRCommands();
    IrReceiver.resume();
  }

  updatePowerSequence();
  updateVolumeRamp();
  updateHardwareGlide();
  updateScrollText();
  updateChannelIntro();
  updateChannelBlink();
  updateChannelAnimation();
  updateSoundModeAnimation();
  updateVolumeUnitAnimation();
  updateFadeOut();

  checkCommandDisplayTimeout();
  checkChannelModeTimeout();

  // never run the BT auto-off during an OTA transfer (it would cut the amp mid-flash)
  if (systemState.isPoweredOn &&
      (audioState.currentMode == MODE_BLUETOOTH || audioState.currentMode == MODE_RADIO) &&
      !systemState.otaActive) {
    if (audioState.currentMode == MODE_BLUETOOTH) {
      checkBluetoothTimeout();
      checkBluetoothConnection();
    }

    // acquire-load pairs with the release-store in avrc_metadata_callback()
    if (newMetadataAvailable.load(std::memory_order_acquire)) {
      newMetadataAvailable.store(false, std::memory_order_relaxed);
      portENTER_CRITICAL(&metadataMux);
      // the buffer is always null-terminated by the callback, so a full-size memcpy is safe
      memcpy(displayState.metadataBuffer, metadataPendingBuffer,
             METADATA_BUFFER_SIZE);
      portEXIT_CRITICAL(&metadataMux);
      displayState.metadataLength = strlen(displayState.metadataBuffer);

      // An ICY stream re-sends the SAME StreamTitle every icy-metaint bytes - once or twice a
      // second - so "metadata arrived" is not the same thing as "the track changed". Only a
      // real change is worth acting on; the repeats must neither wake nor repaint anything.
      // Treating the two as one is what produced both bugs in turn: waking on every repeat
      // kept the panel lit for a whole session (B29 item 3), and removing the wake outright
      // left radio titles never showing at all.
      //
      // A change is held, never dropped. A station cycling two or three strings must not keep
      // the panel lit, so its wake waits for the window - but it is still granted when the
      // window opens. That distinction is the fix for "the panel does not wake for a title":
      // the hold below cannot resolve by itself, because displayState.isSleeping is one of its
      // terms and only a wake clears it, so a suppressed title was simply discarded 30 s later.
      static char lastTitle[METADATA_BUFFER_SIZE] = {0};
      static unsigned long lastRadioTitleWake = 0;
      static bool radioTitleWakeHeld = false;

      const bool radioTitle = (audioState.currentMode == MODE_RADIO);
      const bool wakeWindowOpen =
          !radioTitle || lastRadioTitleWake == 0 ||
          (millis() - lastRadioTitleWake >= RADIO_METADATA_WAKE_MIN_MS);

      if (strcmp(displayState.metadataBuffer, lastTitle) != 0) {
        strncpy(lastTitle, displayState.metadataBuffer, METADATA_BUFFER_SIZE - 1);
        lastTitle[METADATA_BUFFER_SIZE - 1] = '\0';

        if (wakeWindowOpen) {
          if (radioTitle) {
            lastRadioTitleWake = millis();
          }
          radioTitleWakeHeld = false;
          wakeDisplay();  // no-op when the panel is already awake
        } else {
          radioTitleWakeHeld = true;
        }
        LOG_DEBUG("Title: %s (wake=%d)\n", displayState.metadataBuffer,
                  (int)wakeWindowOpen);

        displayState.metadataDisplayPending = true;
        timers.bt.metadataDelayStart = millis();
      }

      // The held wake becomes a real one as soon as the window allows, so a genuine track change
      // is always shown - merely not while a cycling station is changing titles faster than the
      // window permits. Setting RADIO_METADATA_WAKE_MIN_MS to 0 makes every change wake at once.
      if (radioTitleWakeHeld && radioTitle && displayState.metadataDisplayPending &&
          (lastRadioTitleWake == 0 ||
           millis() - lastRadioTitleWake >= RADIO_METADATA_WAKE_MIN_MS)) {
        radioTitleWakeHeld = false;
        lastRadioTitleWake = millis();
        wakeDisplay();
        LOG_INFO("Radio: showing the title held back by the wake window\n");
      }
    }

    // Hold a title while the panel is busy - a source banner, the stream-info banner, a fade -
    // instead of dropping it. Dropping is exactly why "now playing" never appeared after
    // selecting a station: the title arrives during those banners, and by the time the panel
    // was free the flag had already been cleared. The grace window stops a stale title from
    // surfacing much later.
    const bool metadataPanelBusy =
        displayState.isSleeping || displayState.uiState != DISP_IDLE ||
        audioState.isRampingUp || audioState.isMuted ||
        (audioState.currentMode != MODE_RADIO && !a2dp_sink->is_connected());
    const bool metadataHold =
        displayState.metadataDisplayPending && displayState.metadataLength > 0 &&
        metadataPanelBusy &&
        (millis() - timers.bt.metadataDelayStart < METADATA_PENDING_MAX_MS);

    if (displayState.metadataDisplayPending && !metadataHold &&
        (millis() - timers.bt.metadataDelayStart > METADATA_DELAY)) {
      displayState.metadataDisplayPending = false;

      if (displayState.metadataLength > 0) {
        char titleAscii[METADATA_BUFFER_SIZE];
        if (sanitizeToAscii(displayState.metadataBuffer, METADATA_BUFFER_SIZE,
                            titleAscii, sizeof(titleAscii))) {
          uint8_t len =
              (uint8_t)min((int)strlen(titleAscii), METADATA_BUFFER_SIZE - 1);
          for (uint8_t i = 0; i < len; i++) {
            displayState.metadataSegments[i] =
                getSegment(toupper((unsigned char)titleAscii[i]));
          }
          displayState.metadataLength = len;

          // logged here (Core 1, not the BT task) together with the truncation note
          LOG_INFO("Title: %s\n", titleAscii);
          if (len >= METADATA_BUFFER_SIZE - 1) {
            LOG_DEBUG("Metadata truncated: title exceeds buffer\n");
          }

          // Every length is shown, including the shortest. A `len > 4` guard used to drop short
          // titles outright, so a one- or two-character title displayed nothing at all; they now
          // scroll like the other short banners (PLAY, PAUSE) because that is what the ticker
          // already does with a message shorter than the panel.
          if (!displayState.isSleeping &&
              (audioState.currentMode == MODE_RADIO || a2dp_sink->is_connected()) &&
              displayState.uiState == DISP_IDLE &&
              !audioState.isRampingUp && !audioState.isMuted) {
            startScrollText(displayState.metadataSegments, len,
                            SCROLL_DELAY_FAST);
          }
        } else {
          displayState.metadataLength = 0;
        }
      }
    }
  }

  checkAndRecoverErrors();
  // drives a rebuild that checkAndRecoverErrors() or powerOnSystem() has started; it returns
  // immediately when none is in flight
  updateI2SRecovery();

  updateErrorDisplay();

  checkDisplaySleep();
  // The BYE frame lives outside handleAllDisplays(): a power-off leaves uiState at
  // DISP_STANDBY, which that renderer rejects, so OFF_DISPLAY_DURATION never elapsed
  // and "BYE" stayed lit until the standby marquee replaced it
  handlePowerOffDisplay();

  // UPDATE mode owns the panel (it reports the WiFi/OTA state), including while the
  // unit is in standby, where stopAllAnimations() would otherwise leave DISP_STANDBY
  if ((displayState.uiState == DISP_IDLE ||
       audioState.currentMode == MODE_UPDATE) &&
      !audioState.isRampingUp) {
    handleAllDisplays();
  }

  if (!systemState.isPoweredOn && audioState.currentMode != MODE_UPDATE &&
      !displayState.showOffDisplay) {
    if (millis() - timers.display.lastStandbyScroll >= STANDBY_SCROLL_INTERVAL) {
      timers.display.lastStandbyScroll = millis();
      if (!displayState.isScrolling && (displayState.uiState == DISP_STANDBY || displayState.uiState == DISP_IDLE)) {
        wakeDisplay();
        startScrollText(STANDBY, FRAMES(STANDBY), SCROLL_DELAY_STANDBY);
      }
    }
  }

  unsigned long phaseSave = 0;
  {
    const unsigned long t = millis();
    saveSettingsIfDirty();
    phaseSave = millis() - t;
  }

  const unsigned long pass = millis() - passStart;
  static unsigned long lastStallLog = 0;
  if ((pass > 150 || phaseRadio > 100 || phaseSave > 60) &&
      millis() - lastStallLog >= 500) {
    lastStallLog = millis();
    const bool anim = displayState.isScrolling || displayState.isChannelAnimating ||
                      displayState.isSoundModeAnimating ||
                      displayState.isVolumeUnitAnimating ||
                      displayState.channelBlinkActive || displayState.isChannelIntroActive;
    LOG_DEBUG("Loop: pass=%lums (radio=%lu save=%lu) mode=%d ui=%d anim=%d heap=%u\n",
                  pass, phaseRadio, phaseSave, (int)audioState.currentMode,
                  (int)displayState.uiState, (int)anim, (unsigned)ESP.getFreeHeap());
  }

  // Yield once per iteration. The loop otherwise busy-spins on Core 1 at 100% CPU,
  // which starves the idle task (and heats the chip for no reason). Everything the
  // loop services is far slower than this: IR is interrupt/timer driven, the
  // fastest animation step is RAMP_STEP_INTERVAL (15 ms) and the display runs at
  // 100 ms.
  delay(1);
}
