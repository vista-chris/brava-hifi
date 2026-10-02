#include "BluetoothA2DPSink.h"
#include "ESP_I2S.h"
#include <Adafruit_GFX.h>
#include <Adafruit_LEDBackpack.h>
#include <ArduinoOTA.h>
#include <IRremote.hpp>
#include <Preferences.h>
#include <WiFi.h>
#include <Wire.h>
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
#define IR_DEBOUNCE_MS 80   // NEC repeats every 108ms; 80ms debounce gives reliable volume repeat without ghost presses
#define RAMP_STEP_INTERVAL 15
#define RAMP_TOTAL_STEPS MAX_VOLUME
#define ANIM_FRAME_INTERVAL 100
#define METADATA_DELAY 2000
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
#define MUX_SOUND_MODE_REGISTER_ADDR 0x00C4  // sound-mode selector, indexed by SOUND_MODE_PRESETS[]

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

enum OperatingMode { MODE_BLUETOOTH, MODE_AUX, MODE_UPDATE };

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
  int sourceVolume[2];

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
  uint16_t codecInfoSegments[16];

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
                         {40, 40}, // sourceVolume: [MODE_BLUETOOTH], [MODE_AUX]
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
// true logarithmic taper: gain(n) = 10^((n - 60) / 20), 1 dB per step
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
    0.354813f,  // step 51:  -9 dB
    0.398107f,  // step 52:  -8 dB
    0.446684f,  // step 53:  -7 dB
    0.501187f,  // step 54:  -6 dB
    0.562341f,  // step 55:  -5 dB
    0.630957f,  // step 56:  -4 dB
    0.707946f,  // step 57:  -3 dB
    0.794328f,  // step 58:  -2 dB
    0.891251f,  // step 59:  -1 dB
    1.000000f   // step 60:   0 dB (unity)
};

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
const uint16_t OTA_SEGS[]  = {SEG_O, SEG_T_CUST, SEG_A_CUST, SEG_SPACE};
const uint16_t NO_WIFI_SEGS[] = {SEG_N, SEG_O, SEG_F_CUST, SEG_I_CUST};  // "noFi"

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
const SoundModePreset SOUND_MODE_PRESETS[NUM_SOUND_MODES] = {
    {MODE_HIFI,     FRAMES(MODE_HIFI),     0, PRESET_TRIM_USER, PRESET_TRIM_USER, PRESET_TRIM_USER, PRESET_TRIM_USER},
    {MODE_DTS,      FRAMES(MODE_DTS),      1, PRESET_TRIM_USER, PRESET_TRIM_USER, PRESET_TRIM_USER, PRESET_TRIM_USER},
    {MODE_MUSIC,    FRAMES(MODE_MUSIC),    1, PRESET_TRIM_USER, PRESET_TRIM_USER, 50,               PRESET_TRIM_USER},
    {MODE_SURROUND, FRAMES(MODE_SURROUND), 1, 50,               PRESET_TRIM_USER, PRESET_TRIM_USER, PRESET_TRIM_USER},
    {MODE_PARTY,    FRAMES(MODE_PARTY),    1, PRESET_TRIM_USER, 50,               PRESET_TRIM_USER, PRESET_TRIM_USER},
    {MODE_MOVIE,    FRAMES(MODE_MOVIE),    1, 60,               60,               60,               50},
    {MODE_VOCAL,    FRAMES(MODE_VOCAL),    1, PRESET_TRIM_USER, 50,               PRESET_TRIM_USER, PRESET_TRIM_USER},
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
void rememberPeerAddress();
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
void restoreSourceAudioPath(OperatingMode mode);
void applySoundMode();
void applySoundModeToDsp();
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
int *getCurrentChannelVolume();
void setupOtaCallbacks();
void startOtaWifi();
void stopOtaWifi();
void updateOTA();
void enterOTAMode();

// --- Utility Functions ---

// The amplifier's STB line is only ever pulled LOW (standby); "normal" is left to
// the board's own pull-up by making the pin an input. Driving it HIGH is avoided on
// purpose: the board may pull STB to a rail other than 3.3 V, and the amplifier
// datasheet only guarantees "unconnected = normal", so high-Z is the safe release.
void setAmpStandby(bool standby) {
  if (standby) {
    pinMode(AMP_STANDBY_PIN, OUTPUT);
    digitalWrite(AMP_STANDBY_PIN, LOW);
  } else {
    pinMode(AMP_STANDBY_PIN, INPUT);  // high-Z: external pull-up = normal operation
  }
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

// Q8.23 fixed point for the ADAU14xx; gainTable[] is in [0, 1] so int32_t cannot overflow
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
    Serial.println(F("Display wake"));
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
                             !a2dp_sink->is_connected())) {
    return;
  }

  if (millis() - displayState.lastActivityTime >= DISPLAY_SLEEP_TIMEOUT) {
    if (audioState.currentMode == MODE_UPDATE) {
      return;
    }
    displayState.isSleeping = true;
    clearDisplay();
    Serial.println(F("Display sleep"));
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
    Serial.print(F("I2C Write Failed to 0x"));
    Serial.print(address, HEX);
    Serial.print(F(". Error Code: "));
    Serial.println(error);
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

void restoreDSPState(bool keepMasterMuted) {
  if (!systemState.i2cConnectionValid) {
    return;
  }

  if (keepMasterMuted || audioState.isMuted) {
    setGainParameter(MASTER_VOLUME_REGISTER_ADDR, 0);
  } else {
    setGainParameter(MASTER_VOLUME_REGISTER_ADDR, audioState.channelVolumes[0]);
  }

  applySoundModeToDsp();

  Serial.println(F("DSP state restored"));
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

  Serial.println(F("I2C: SDA held low — clocking the bus free"));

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
    Serial.println(F("I2C: bus still held low after unstick attempt"));
  }
}

bool recoverI2C() {
  if (millis() - timers.hw.lastI2CRetry < RETRY_INTERVAL) {
    return false;
  }

  timers.hw.lastI2CRetry = millis();
  systemState.i2cRetryCount++;

  Serial.print(F("Attempting I2C recovery (attempt "));
  Serial.print(systemState.i2cRetryCount);
  Serial.println(F(")"));

  // brief blocking reset: recovery runs at most every RETRY_INTERVAL (5 s)
  Wire.end();
  i2cBusUnstick();
  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(I2C_CLOCK_SPEED);
  Wire.setTimeOut(I2C_TIMEOUT);

  if (checkI2CConnection()) {
    Serial.println(F("I2C recovery successful"));
    systemState.i2cRetryCount = 0;
    systemState.i2cError = false;
    systemState.i2cConnectionValid = true;
    if (systemState.isPoweredOn) {
      restoreDSPState(false);
    }
    return true;
  }

  if (systemState.i2cRetryCount >= MAX_RETRIES) {
    timers.hw.lastRecoveryRearm = millis();
    Serial.println(F("I2C recovery failed after max retries - will retry after cooldown"));
  }
  return false;
}

bool setGainParameter(uint16_t register_addr, int step) {
  if (!systemState.i2cConnectionValid) {
    return false;
  }

  step = constrain(step, MIN_VOLUME, MAX_VOLUME);

  float vol = gainTable[step];
  int32_t fixed_point_data = floatToFixedPoint(vol);

  byte data_bytes[PARAM_DATA_SIZE];
  data_bytes[0] = (byte)(fixed_point_data >> 24);
  data_bytes[1] = (byte)(fixed_point_data >> 16);
  data_bytes[2] = (byte)(fixed_point_data >> 8);
  data_bytes[3] = (byte)(fixed_point_data & 0xFF);

  byte result = writeDSPRegister(register_addr, data_bytes, PARAM_DATA_SIZE);
  if (result != 0) {
    systemState.i2cError = true;
    systemState.i2cConnectionValid = false;
    return false;
  }
  return true;
}

bool setMuxParameter(uint16_t register_addr, int index) {
  if (!systemState.i2cConnectionValid) {
    return false;
  }

  int32_t fixed_point_data = (int32_t)index << 23;

  byte data_bytes[PARAM_DATA_SIZE];
  data_bytes[0] = (byte)(fixed_point_data >> 24);
  data_bytes[1] = (byte)(fixed_point_data >> 16);
  data_bytes[2] = (byte)(fixed_point_data >> 8);
  data_bytes[3] = (byte)(fixed_point_data & 0xFF);

  byte result = writeDSPRegister(register_addr, data_bytes, PARAM_DATA_SIZE);
  if (result != 0) {
    systemState.i2cError = true;
    systemState.i2cConnectionValid = false;
    return false;
  }
  return true;
}

// --- I2S Recovery ---

bool recoverI2S() {
  if (millis() - timers.hw.lastI2SRetry < RETRY_INTERVAL) {
    return false;
  }

  timers.hw.lastI2SRetry = millis();
  systemState.i2sRetryCount++;

  Serial.print(F("Attempting I2S recovery (attempt "));
  Serial.print(systemState.i2sRetryCount);
  Serial.println(F(")"));

  if (audioState.currentMode == MODE_BLUETOOTH) {
    a2dp_sink->end();
  }
  i2s->end();
  // 200 ms settle time is required for I2S hardware reset; recovery runs at most every 5 s
  delay(200);

  i2s->setPins(I2S_SCK, I2S_WS, I2S_SDOUT);
  if (!i2s->begin(I2S_MODE_STD, currentSampleRate, I2S_DATA_BIT_WIDTH_16BIT,
                  I2S_SLOT_MODE_STEREO, I2S_STD_SLOT_BOTH)) {
    Serial.println(F("I2S recovery failed"));
    if (systemState.i2sRetryCount >= MAX_RETRIES) {
      timers.hw.lastRecoveryRearm = millis();
      Serial.println(F("I2S recovery failed after max retries - will retry after cooldown"));
    }
    return false;
  }

  if (audioState.currentMode == MODE_BLUETOOTH && systemState.isPoweredOn) {
    a2dp_sink->start(btDeviceName);
  }

  Serial.println(F("I2S recovery successful"));
  systemState.i2sError = false;
  systemState.i2sRetryCount = 0;
  return true;
}

// --- Settings Persistence ---

void markSettingsDirty() {
  audioState.settingsDirty = true;
  timers.prefs.lastSave = millis();
}

void saveSettingsIfDirty() {
  if (!audioState.settingsDirty) {
    return;
  }

  if (millis() - timers.prefs.lastSave < SETTINGS_SAVE_DEBOUNCE_MS) {
    return;
  }

  if (audioState.currentMode == MODE_BLUETOOTH || audioState.currentMode == MODE_AUX) {
    audioState.sourceVolume[audioState.currentMode] = audioState.channelVolumes[0];
  }

  preferences.begin(PREF_APP_NAME, false);
  preferences.putInt(PREF_VOL_MASTER, audioState.sourceVolume[MODE_BLUETOOTH]);
  preferences.putInt(PREF_VOL_MASTER_AUX, audioState.sourceVolume[MODE_AUX]);
  preferences.putInt(PREF_VOL_FRONT, audioState.channelVolumes[1]);
  preferences.putInt(PREF_VOL_SURR, audioState.channelVolumes[2]);
  preferences.putInt(PREF_VOL_CENTER, audioState.channelVolumes[3]);
  preferences.putInt(PREF_VOL_SUB, audioState.channelVolumes[4]);
  preferences.putUChar(PREF_BRIGHTNESS, displayState.brightnessLevel);
  // never persist the transient MODE_UPDATE value
  const uint32_t persistedMode = (audioState.currentMode == MODE_UPDATE)
                                     ? (uint32_t)preUpdateMode
                                     : (uint32_t)audioState.currentMode;
  preferences.putUInt(PREF_OP_MODE, persistedMode);
  preferences.putUInt(PREF_SOUND_MODE, audioState.currentSoundMode);
  preferences.putBool(PREF_POWER_STATE, systemState.isPoweredOn);
  preferences.putString(PREF_BT_NAME, btDeviceName);
  if (haveRememberedPeer) {
    preferences.putBytes(PREF_PEER_BDA, rememberedPeer, ESP_BD_ADDR_LEN);
  }
  preferences.end();

  audioState.settingsDirty = false;
  Serial.println(F("Settings saved to flash"));
}

void loadSettings() {
  Serial.println(F("Loading settings from flash..."));
  preferences.begin(PREF_APP_NAME, true);

  audioState.sourceVolume[MODE_BLUETOOTH] = constrain(preferences.getInt(PREF_VOL_MASTER, 40), MIN_VOLUME, MAX_VOLUME);
  audioState.sourceVolume[MODE_AUX]       = constrain(preferences.getInt(PREF_VOL_MASTER_AUX, audioState.sourceVolume[MODE_BLUETOOTH]), MIN_VOLUME, MAX_VOLUME);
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
    if (rawMode != MODE_BLUETOOTH && rawMode != MODE_AUX) {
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
  Serial.print(F("Settings loaded, BT name: "));
  Serial.println(btDeviceName);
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
        Serial.print(F("Boot: HELLO scroll done at "));
        Serial.print(millis() - timers.hw.powerSequenceStart);
        Serial.println(F(" ms"));
        if (audioState.currentMode == MODE_AUX) {
          startScrollText(BOOT_AUX, FRAMES(BOOT_AUX), SCROLL_DELAY_BOOT);
        } else {
          startScrollText(BOOT_BT, FRAMES(BOOT_BT), SCROLL_DELAY_BOOT);
        }
        return;
      } else if (systemState.bootPhase == BOOT_PHASE_INPUT) {
        systemState.bootPhase = BOOT_PHASE_SOUND_MODE;
        Serial.print(F("Boot: source label scroll done at "));
        Serial.print(millis() - timers.hw.powerSequenceStart);
        Serial.println(F(" ms"));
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

  int absDb = MAX_VOLUME - *volume;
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

void applySoundModeToDsp() {
  const SoundModePreset &preset = SOUND_MODE_PRESETS[audioState.currentSoundMode];

  setMuxParameter(MUX_SOUND_MODE_REGISTER_ADDR, preset.muxIndex);

  const uint16_t registers[4] = {
      FRONT_VOLUME_REGISTER_ADDR, SURROUND_VOLUME_REGISTER_ADDR,
      CENTER_VOLUME_REGISTER_ADDR, SUB_VOLUME_REGISTER_ADDR};
  const uint8_t trims[4] = {preset.front, preset.surround, preset.center,
                            preset.sub};

  for (uint8_t i = 0; i < 4; i++) {
    const int step = (trims[i] == PRESET_TRIM_USER)
                         ? audioState.channelVolumes[i + 1]
                         : (int)trims[i];
    setGainParameter(registers[i], step);
  }
}

void applySoundMode() {
  // write the preset even when muted or off, so the next unmute plays the right mode
  applySoundModeToDsp();

  if (audioState.isMuted || !systemState.isPoweredOn) {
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
      int db = vol - MAX_VOLUME; // -MAX_VOLUME to 0
      int absDb = -db;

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
      Serial.println(F("Channel mode timeout (5s untouched) - display off"));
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
      Serial.println(F("Display: error indication active"));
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
    Serial.println(F("Display: fault cleared - resuming normal display"));
  }
}

void showVolume(int volIndex) {
  if (systemState.i2cError || systemState.i2sError) {
    showErrorDisplay();
    return;
  }
  // right-aligned dB: step 0 shows "----", step 60 shows "   0"
  int db = volIndex - MAX_VOLUME;
  uint16_t segments[4] = {0x0000, 0x0000, 0x0000, 0x0000};

  if (volIndex == 0) {
    segments[0] = SEG_DASH;
    segments[1] = SEG_DASH;
    segments[2] = SEG_DASH;
    segments[3] = SEG_DASH;
  } else if (db == 0) {
    segments[3] = getSegment('0');
  } else {
    int absDb = -db;
    if (absDb >= 10) {
      segments[1] = SEG_DASH;
      segments[2] = getSegment(absDb / 10 + '0');
      segments[3] = getSegment(absDb % 10 + '0');
    } else {
      segments[2] = SEG_DASH;
      segments[3] = getSegment(absDb + '0');
    }
  }
  updateDisplay(segments);
}

void prepareVolumeUnitSegments(int volIndex) {
  int db = volIndex - MAX_VOLUME; // -MAX_VOLUME to 0
  int absDb = -db;

  displayState.volumeUnitSegments[0] = SEG_SPACE;
  displayState.volumeUnitSegments[1] = SEG_SPACE;
  displayState.volumeUnitSegments[2] = SEG_SPACE;
  displayState.volumeUnitSegments[3] = SEG_SPACE;
  displayState.volumeUnitSegments[4] = SEG_d;
  displayState.volumeUnitSegments[5] = SEG_B_CUST;

  if (db == 0) {
    displayState.volumeUnitSegments[3] = getSegment('0');
  } else if (absDb >= 10) {
    displayState.volumeUnitSegments[1] = SEG_DASH;
    displayState.volumeUnitSegments[2] = getSegment(absDb / 10 + '0');
    displayState.volumeUnitSegments[3] = getSegment(absDb % 10 + '0');
  } else {
    displayState.volumeUnitSegments[2] = SEG_DASH;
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
    Serial.print(F("Codec: "));
    Serial.println(text);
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
      showBye();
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

  Serial.print(F("Ramp to: "));
  Serial.println(audioState.rampTargetVolume);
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
      Serial.println(F("Ramp aborted"));
      audioState.isRampingUp = false;
      return;
    }

    if (audioState.rampCurrentStep < RAMP_TOTAL_STEPS) {
      int intermediateVol =
          (audioState.rampTargetVolume * audioState.rampCurrentStep) /
          RAMP_TOTAL_STEPS;

      showVolume(intermediateVol);
    } else {
      Serial.println(F("Ramp complete"));
      audioState.isRampingUp = false;
      audioState.channelVolumes[0] = audioState.rampTargetVolume;
      if (setGainParameter(MASTER_VOLUME_REGISTER_ADDR,
                           audioState.rampTargetVolume)) {
        audioState.isMuted = false;
      } else {
        Serial.println(F("Ramp final step failed"));
      }

      if (systemState.powerSeqState == POWER_SEQ_STARTING_RELAY) {
        systemState.powerSeqState = POWER_SEQ_ON;
        setAmpStandby(false);
        Serial.println(F("Volume ramp complete — system active"));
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
      showVolume(*volumePtr);
      setUiState(DISP_CHANNEL_ADJUST);
    } else {
      startVolumeRamp(*volumePtr);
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

  if (setGainParameter(regAddr, *volumePtr)) {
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
        Serial.println(F("BT timeout (never connected) — powering off"));
        powerOffSystem();
      }
    } else {
      if (millis() - timers.bt.disconnectTime >= BT_TIMEOUT_DISCONNECTED) {
        Serial.println(F("BT timeout (disconnected) — powering off"));
        powerOffSystem();
      }
    }
  } else {
    esp_a2d_audio_state_t state = a2dp_sink->get_audio_state();
    if (state == ESP_A2D_AUDIO_STATE_STARTED) {
      timers.bt.pausedTime = millis();
    } else {
      if (millis() - timers.bt.pausedTime >= BT_TIMEOUT_PAUSED) {
        Serial.println(F("BT timeout (paused/idle) — powering off"));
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
  Serial.print(F("BT: remembered device "));
  Serial.println(bdAddrToString(rememberedPeer));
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
    Serial.println(F("BT connected"));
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
        Serial.print(F("Peer: "));
        Serial.println(tempAscii);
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
        Serial.print(F("Peer: "));
        Serial.println(peerAscii);
      }
    }

    // the timeout must be checked before the scroll-delay branch, or it is unreachable
    unsigned long elapsed = millis() - timers.bt.peerNameScrollStart;
    if (peerNameLength == 0 && elapsed > PEER_NAME_TIMEOUT_MS) {
      displayState.peerNamePending = false;
      Serial.println(F("Peer name resolution timed out (or invalid)"));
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
    Serial.println(F("BT disconnected"));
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
    Serial.println(F("Channel volumes and multiplexer restored to DSP"));
    startVolumeRamp(audioState.channelVolumes[0]);
  }
}

// --- Mode Switching ---

// Brings the audio path of the source we are ALREADY on back up (and leaves it to
// startVolumeRamp() to fade the master gain in). Deliberately does not touch
// sourceVolume[] - see the note above switchToAUXMode().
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

  // Bluetooth: the mute also gates the sink restart, so it stays inside the if()
  if (setGainParameter(MASTER_VOLUME_REGISTER_ADDR, 0)) {
    if (!systemState.i2sError) {
      a2dp_sink->start(btDeviceName);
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
void switchToAUXMode() {
  wakeDisplay();
  Serial.println(F("Switch to AUX"));

  if (audioState.currentMode == MODE_BLUETOOTH) {
    audioState.sourceVolume[MODE_BLUETOOTH] = audioState.channelVolumes[0];
    audioState.channelVolumes[0]            = audioState.sourceVolume[MODE_AUX];
    Serial.print(F("AUX vol restored: ")); Serial.println(audioState.channelVolumes[0]);
  } else {
    Serial.println(F("No source change - volume slots left untouched"));
  }

  // mute before tearing down the BT stream to avoid pops
  setGainParameter(MASTER_VOLUME_REGISTER_ADDR, 0);
  a2dp_sink->end();
  audioState.currentMode = MODE_AUX;
  markSettingsDirty();
  restoreSourceAudioPath(MODE_AUX);
}

void switchToBluetoothMode() {
  wakeDisplay();
  Serial.println(F("Switch to BT"));

  if (audioState.currentMode == MODE_AUX) {
    audioState.sourceVolume[MODE_AUX]       = audioState.channelVolumes[0];
    audioState.channelVolumes[0]            = audioState.sourceVolume[MODE_BLUETOOTH];
    Serial.print(F("BT vol restored: ")); Serial.println(audioState.channelVolumes[0]);
  } else {
    Serial.println(F("No source change - volume slots left untouched"));
  }

  audioState.currentMode = MODE_BLUETOOTH;
  markSettingsDirty();
  restoreSourceAudioPath(MODE_BLUETOOTH);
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

  Serial.println(F("Switch to UPDATE Mode"));

  setGainParameter(MASTER_VOLUME_REGISTER_ADDR, 0);

  setAmpStandby(true);

  if (a2dp_sink != nullptr && preUpdateMode == MODE_BLUETOOTH) {
    a2dp_sink->end();
    displayState.wasConnected = false;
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
    Serial.println(F("OTA transfer in progress - cannot leave UPDATE mode"));
    return;
  }

  stopAllAnimations();
  wakeDisplay();
  Serial.println(F("Exiting UPDATE Mode"));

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
    Serial.println(F("Exited UPDATE while off: amp kept OFF, remaining in standby"));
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

  systemState.bootPhase = BOOT_PHASE_NONE;
  systemState.powerSeqState = POWER_SEQ_ON;
  setAmpStandby(false);
  // the boot animation's real duration: compare it against BOOT_MAX_MS. Reaching here
  // right after "fallback triggered" means the animation did not fit in BOOT_MAX_MS.
  Serial.print(F("Boot complete — STB released (amplifier normal), DSP muted ["));
  Serial.print(millis() - timers.hw.powerSequenceStart);
  Serial.println(F(" ms since power-on]"));

  applySoundModeToDsp();

  if (audioState.currentMode == MODE_AUX) {
    startVolumeRamp(audioState.channelVolumes[0]);
  } else if (audioState.currentMode == MODE_BLUETOOTH && a2dp_sink != nullptr && a2dp_sink->is_connected()) {
    startVolumeRamp(audioState.channelVolumes[0]);
  } else {
    // no peer yet: keep master muted until checkBluetoothConnection() starts the ramp
    setGainParameter(MASTER_VOLUME_REGISTER_ADDR, 0);
    Serial.println(F("BT not connected yet — waiting for connection to ramp volume"));
  }
}

void updatePowerSequence() {
  if (systemState.powerSeqState == POWER_SEQ_STARTING_RELAY &&
      millis() - timers.hw.powerSequenceStart >= BOOT_MAX_MS) {
    Serial.println(F("Boot animation fallback triggered — finishing boot"));
    finishBoot();
  }

  if (systemState.powerSeqState == POWER_SEQ_STOPPING_MUTED) {
    if (millis() - timers.hw.powerSequenceStart >= SOFT_STOP_DELAY_MS) {
      systemState.powerSeqState = POWER_SEQ_OFF;
      setAmpStandby(true);
      setDisplayBrightness(displayState.standbyBrightness);
      Serial.println(F("Soft Stop complete — AMP standby ACTIVE"));
    }
  }
}

void powerOnSystem() {
  setAmpStandby(true);  // silent until the boot sequence finishes
  wakeDisplay();
  systemState.isPoweredOn = true;
  markSettingsDirty();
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
  if (systemState.i2sError)
    recoverI2S();

  // soft start: keep master muted and the amp in standby until finishBoot()
  setGainParameter(MASTER_VOLUME_REGISTER_ADDR, 0);

  displayState.rampUpPending = true;

  if (audioState.currentMode == MODE_BLUETOOTH) {
    a2dp_sink->start(btDeviceName);
    startBluetoothTimeout();
  } else {
    displayState.auxRampUpComplete = false;
  }

  Serial.println(F("Power ON sequence initiated (amp in standby, muted, waiting for boot finish...)"));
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
    Serial.println(F("Power OFF: starting fade-out"));
  } else {
    setGainParameter(MASTER_VOLUME_REGISTER_ADDR, 0);
    if (audioState.currentMode == MODE_BLUETOOTH) {
      a2dp_sink->end();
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

  Serial.println(F("Power OFF sequence initiated"));
}

// any path that revives the system during the ~315 ms fade must call this
void cancelFadeOut() {
  if (!audioState.isFadingOut) {
    return;
  }
  audioState.isFadingOut = false;
  audioState.fadeOutStep = 0;
  audioState.fadeOutStartVol = 0;
  Serial.println(F("Power OFF fade cancelled"));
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
    }
    displayState.wasConnected   = false;
    displayState.rampUpPending  = false;
    audioState.isRampingUp      = false;

    systemState.powerSeqState   = POWER_SEQ_STOPPING_MUTED;
    timers.hw.powerSequenceStart = millis();

    displayState.showOffDisplay = true;
    timers.display.powerOff     = millis();
    showBye();
    Serial.println(F("Fade-out complete — entering POWER_SEQ_STOPPING_MUTED"));
  }
}

// --- Metadata Callback ---

static constexpr uint8_t AVRC_ATTR_TITLE  = ESP_AVRC_MD_ATTR_TITLE;

void avrc_metadata_callback(uint8_t id, const uint8_t *text) {
  if (id != AVRC_ATTR_TITLE || text == nullptr) {
    return;
  }

  // runs on the library's app task: keep it to the bounded buffer copy. Anything
  // that can block (Serial output, longer string work) is left to the consumer in
  // loop(), which must not stall the Bluetooth side of the stack.
  portENTER_CRITICAL(&metadataMux);
  snprintf(metadataPendingBuffer, METADATA_BUFFER_SIZE, "%s",
           (const char *)text);
  portEXIT_CRITICAL(&metadataMux);

  // release-store: visible to Core 1 only after the buffer write above
  newMetadataAvailable.store(true, std::memory_order_release);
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
    Serial.printf("I2S: %lu Hz requested while streaming - deferred\n",
                  (unsigned long)rate);
    return;
  }

  if (i2s->configureTX(rate, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO)) {
    currentSampleRate = rate;
    systemState.i2sError = false;
    Serial.printf("I2S clock set to %lu Hz\n", (unsigned long)rate);
    return;
  }

  // configureTX() returns without re-enabling the channel when a step fails, so put
  // the previous clock back. Tearing the driver down cannot recover a half-configured
  // channel (end() bails out on the first error and begin() then refuses the still
  // allocated channel), so keep the old rate and let the error path take over.
  Serial.printf("I2S: re-clock to %lu Hz failed - keeping %lu Hz\n",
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
    portENTER_CRITICAL(&peerNameMux);
    snprintf(peerNamePendingBuffer, PEER_NAME_BUFFER_SIZE, "%s", peer_name);
    portEXIT_CRITICAL(&peerNameMux);
    newPeerNameAvailable.store(true, std::memory_order_release);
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
          Serial.println(F("UPDATE requested: press again within 2.5s or hold to confirm"));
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

  bool canControlMedia =
      a2dp_sink->is_connected() || audioState.currentMode == MODE_AUX;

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
    if (audioState.currentMode == MODE_BLUETOOTH && a2dp_sink->is_connected() &&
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
    if (audioState.currentMode == MODE_BLUETOOTH && a2dp_sink->is_connected() &&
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
    if (!isRepeat && audioState.currentMode == MODE_BLUETOOTH &&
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
      audioState.currentMode == MODE_BLUETOOTH ? switchToAUXMode()
                                               : switchToBluetoothMode();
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
      Serial.println(F("I2C recovery re-armed"));
    }
    if (systemState.i2sRetryCount >= MAX_RETRIES) {
      systemState.i2sRetryCount = 0;
      Serial.println(F("I2S recovery re-armed"));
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
      Serial.printf("Watchdog reconfigure failed: %d\n", (int)err);
    }
#else
    Serial.println(F("Watchdog already initialised (timeout unchanged)"));
#endif
  } else if (err != ESP_OK) {
    Serial.printf("Watchdog init failed: %d\n", (int)err);
  }

  // explicit handle: some IDF versions reject NULL in esp_task_wdt_status()
  TaskHandle_t self = xTaskGetCurrentTaskHandle();
  if (esp_task_wdt_status(self) != ESP_OK) {
    err = esp_task_wdt_add(self);
    if (err != ESP_OK) {
      Serial.printf("Watchdog subscribe failed: %d\n", (int)err);
    }
  }

  Serial.print(F("Watchdog armed: "));
  Serial.print(WDT_TIMEOUT_SEC);
  Serial.println(F("s"));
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
  Serial.println(F("OTA: entering safe mode — DSP muted, amp standby, BT stopped"));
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
    Serial.print(F("OTA: start — type="));
    Serial.println(type);
    systemState.otaTransferActive = true;
    enterOTAMode();
    // disable the watchdog so a large flash cannot trigger a reset
    esp_task_wdt_delete(xTaskGetCurrentTaskHandle());
  });

  ArduinoOTA.onEnd([]() {
    systemState.otaTransferActive = false;
    Serial.println(F("OTA: complete — rebooting"));
  });

  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    static uint8_t lastPct = 255;
    uint8_t pct = (uint8_t)(progress * 100 / total);
    if (pct / 10 != lastPct / 10) {
      lastPct = pct;
      Serial.print(F("OTA: "));
      Serial.print(pct);
      Serial.println('%');
    }
  });

  ArduinoOTA.onError([](ota_error_t error) {
    Serial.print(F("OTA error: "));
    Serial.println(error);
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

  Serial.print(F("OTA: connecting to "));
  Serial.print(OTA_WIFI_SSID);
  Serial.println(F(" ..."));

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
  Serial.println(F("OTA: WiFi off"));
}

void updateOtaWifi() {
  if (!wifiConnecting) {
    return;
  }

  if (WiFi.status() == WL_CONNECTED) {
    wifiConnecting = false;
    wifiConnectFailed = false;
    Serial.print(F("OTA: connected, IP="));
    Serial.println(WiFi.localIP());
    ArduinoOTA.begin();
    systemState.wifiReady = true;
    Serial.println(F("OTA: server started — listening for firmware push"));
    return;
  }

  if (millis() - wifiConnectStart >= OTA_WIFI_TIMEOUT_MS) {
    wifiConnecting = false;
    wifiConnectFailed = true;
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    Serial.println(F("OTA: WiFi timeout — no OTA server; leave and re-enter UPDATE to retry"));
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
      Serial.print(F("BT name: "));
      Serial.println(btDeviceName);
    } else if (strncmp(line, "name ", 5) == 0) {
      const char *newName = line + 5;
      if (isPlausibleText(newName, BT_NAME_MAX) &&
          strlen(newName) <= BT_NAME_MAX) {
        strncpy(btDeviceName, newName, sizeof(btDeviceName) - 1);
        btDeviceName[sizeof(btDeviceName) - 1] = '\0';
        markSettingsDirty();
        Serial.print(F("BT name set to '"));
        Serial.print(btDeviceName);
        Serial.println(F("' - used from the next start()"));
      } else {
        Serial.println(F("Name must be 2..24 printable ASCII characters"));
      }
    } else if (strcmp(line, "forget") == 0) {
      haveRememberedPeer = false;
      memset(rememberedPeer, 0, sizeof(rememberedPeer));
      markSettingsDirty();
      if (a2dp_sink != nullptr) {
        a2dp_sink->disconnect();
      }
      Serial.println(F("Forgot the remembered device"));
    } else if (strcmp(line, "info") == 0) {
      Serial.printf("name=%s uptime=%lus heap=%u\n", btDeviceName,
                    millis() / 1000, (unsigned)ESP.getFreeHeap());
      if (haveRememberedPeer) {
        Serial.printf("remembered peer: %s\n", bdAddrToString(rememberedPeer));
      } else {
        Serial.println(F("no remembered peer"));
      }
      if (a2dp_sink != nullptr && a2dp_sink->is_connected()) {
        const char *peer = a2dp_sink->get_peer_name();
        Serial.printf("codec=%02X rate=%u peer=%s\n",
                      (unsigned)a2dp_sink->get_audio_type() & 0xFF,
                      (unsigned)a2dp_sink->sample_rate(),
                      (peer != nullptr && peer[0] != '\0') ? peer : "?");
      }
    } else {
      Serial.println(F("Commands: name | name <text> | forget | info"));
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
  Serial.println(F("Library logging enabled (BT_LIB_DEBUG_LOG)"));
#endif

  setAmpStandby(true);  // silent from the first instruction until the boot sequence finishes
  pinMode(DSP_WP_PIN, OUTPUT);
  digitalWrite(DSP_WP_PIN, HIGH);

  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(I2C_CLOCK_SPEED);
  Wire.setTimeOut(I2C_TIMEOUT);

  if (checkI2CConnection()) {
    Serial.println(F(DSP_PART_NAME " found"));
  } else {
    Serial.println(F(DSP_PART_NAME " NOT found!"));
  }

  IrReceiver.begin(IR_RECEIVE_PIN, DISABLE_LED_FEEDBACK);  // no feedback LED pin juggling

  // HT16K33 on its own I2C bus (Wire1, pins 4/16)
  Wire1.begin(HT16K33_SDA, HT16K33_SCL);
  Wire1.setTimeOut(I2C_TIMEOUT);  // bound a stuck display bus like the DSP bus
  displayState.displayPresent = display.begin(HT16K33_I2C_ADDRESS, &Wire1);
  if (!displayState.displayPresent) {
    // every display write becomes a no-op instead of blocking on a missing device
    Serial.println(F("HT16K33 display not found - display output disabled"));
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
    Serial.println(F("I2S init failed"));
    systemState.i2sError = true;
  }

  loadSettings();

  // restore channel volumes only when the DSP is reachable, to avoid silent writes
  if (systemState.i2cConnectionValid) {
    restoreDSPState(true);
    Serial.println(F("All channel volumes and multiplexer restored to DSP (Master muted for soft start)"));
  } else {
    Serial.println(F("DSP not found — skipping channel volume restore"));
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

  Serial.println(F("Setup complete"));
  Serial.println(F("Serial commands: name | name <text> | forget | info"));
}

// --- Main Loop ---

void loop() {

  esp_task_wdt_reset();

  updateOTA();

  // apply the published rate here, in the Core 1 I2S/DSP context, and only while no
  // stream is running: updateSampleRate() disables the TX channel, which must never
  // happen under the sink's writer
  if (!isA2dpStreamActive()) {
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
    Serial.printf("I2S: %lu short write(s) dropped so far\n",
                  (unsigned long)droppedWrites);
  }

  handleSerialCli();

  if (IrReceiver.decode()) {
    handleIRCommands();
    IrReceiver.resume();
  }

  updatePowerSequence();
  updateVolumeRamp();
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
  if (systemState.isPoweredOn && audioState.currentMode == MODE_BLUETOOTH &&
      !systemState.otaActive) {
    checkBluetoothTimeout();
    checkBluetoothConnection();

    // acquire-load pairs with the release-store in avrc_metadata_callback()
    if (newMetadataAvailable.load(std::memory_order_acquire)) {
      newMetadataAvailable.store(false, std::memory_order_relaxed);
      portENTER_CRITICAL(&metadataMux);
      // the buffer is always null-terminated by the callback, so a full-size memcpy is safe
      memcpy(displayState.metadataBuffer, metadataPendingBuffer,
             METADATA_BUFFER_SIZE);
      portEXIT_CRITICAL(&metadataMux);
      displayState.metadataLength = strlen(displayState.metadataBuffer);
      wakeDisplay();
      displayState.metadataDisplayPending = true;
      timers.bt.metadataDelayStart = millis();
    }

    if (displayState.metadataDisplayPending &&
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
          Serial.print(F("Title: "));
          Serial.println(titleAscii);
          if (len >= METADATA_BUFFER_SIZE - 1) {
            Serial.println(F("Metadata truncated: title exceeds buffer"));
          }

          if (len > 4 && a2dp_sink->is_connected() &&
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

  updateErrorDisplay();

  checkDisplaySleep();
  // UPDATE mode owns the panel (it reports the WiFi/OTA state), including while the
  // unit is in standby, where stopAllAnimations() would otherwise leave DISP_STANDBY
  if ((displayState.uiState == DISP_IDLE ||
       audioState.currentMode == MODE_UPDATE) &&
      !audioState.isRampingUp) {
    handleAllDisplays();
  }

  if (!systemState.isPoweredOn && audioState.currentMode != MODE_UPDATE) {
    if (millis() - timers.display.lastStandbyScroll >= STANDBY_SCROLL_INTERVAL) {
      timers.display.lastStandbyScroll = millis();
      if (!displayState.isScrolling && (displayState.uiState == DISP_STANDBY || displayState.uiState == DISP_IDLE)) {
        wakeDisplay();
        startScrollText(STANDBY, FRAMES(STANDBY), SCROLL_DELAY_STANDBY);
      }
    }
  }

  saveSettingsIfDirty();

  // Yield once per iteration. The loop otherwise busy-spins on Core 1 at 100% CPU,
  // which starves the idle task (and heats the chip for no reason). Everything the
  // loop services is far slower than this: IR is interrupt/timer driven, the
  // fastest animation step is RAMP_STEP_INTERVAL (15 ms) and the display runs at
  // 100 ms.
  delay(1);
}
