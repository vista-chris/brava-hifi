/**
 * @file main.c
 * @brief BRAVA HiFi on ESP32-S31.
 *
 * Phase 1: A2DP sink -> I2S.   Phase 2: HT16K33 panel + NEC remote.
 * Phase 3: DSP writes + NVS.   Phase 4: internet radio.
 * Phase 5: OTA, CLI, watchdog, recovery.
 *
 * This revision closes the behaviour gaps against the Arduino build:
 *   - Bluetooth reconnect to the remembered peer + inactivity timeouts
 *   - AVRCP transport (play/pause/next/prev) and track titles
 *   - radio hold-to-browse, ICY StreamTitle, station info banner
 *   - scroll/blink animations (boot banner, BYE, sound-mode names)
 *   - blink states while connecting / on DSP loss
 *   - UTF-8 -> panel-ASCII sanitising for names and titles
 */

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "audio_i2s.h"
#include "airplay.h"
#include "brava_pins.h"
#include "bt_audio.h"
#include "cli.h"
#include "display.h"
#include "dsp.h"
#include "font14.h"
#include "ir_nec.h"
#include "ota.h"
#include "radio.h"
#include "settings.h"
#include "ui.h"
#include "webapi.h"
#include "wifi.h"

static const char *TAG = "brava";

/* --- Remote key codes, unchanged from the Arduino build -------------------- */
#define REMOTE_ADDRESS      0x40
#define IR_CMD_POWER        0x12
#define IR_CMD_MUTE         0x10
#define IR_CMD_VOL_UP_A     0x1A
#define IR_CMD_VOL_UP_B     0x19
#define IR_CMD_VOL_DOWN_A   0x1E
#define IR_CMD_VOL_DOWN_B   0x1D
#define IR_CMD_PLAY_PAUSE   0x0A
#define IR_CMD_NEXT         0x47
#define IR_CMD_PREV         0x46
#define IR_CMD_MODE_SWITCH  0x14
#define IR_CMD_SOUND_MODE   0x52
#define IR_CMD_CHANNEL_MODE 0x5E
#define IR_CMD_BRIGHTNESS   0x5B
#define IR_CMD_UPDATE       0x40

#define IR_DEBOUNCE_MS          80
#define SETTINGS_DEBOUNCE_MS    2000
#define UPDATE_CONFIRM_MS       2500

/* Bluetooth housekeeping, values from the sketch. */
#define BT_TIMEOUT_NEVER_CONNECTED (5 * 60 * 1000)
#define BT_TIMEOUT_DISCONNECTED    (5 * 60 * 1000)
#define BT_TIMEOUT_PAUSED          (15 * 60 * 1000)
#define RECONNECT_INTERVAL         15000
#define RECONNECT_FIRST_DELAY      3000
#define RECONNECT_MAX_ATTEMPTS     20

/* Radio browsing: connect only after the key has been quiet this long. */
#define RADIO_SCAN_SETTLE_MS    700

/* Scroll speeds, roughly the sketch's. */
#define SCROLL_FAST_MS          200
#define SCROLL_TITLE_MS         240

/* Standby marquee: the sketch crawled "STANDBY" across the panel every 10 s
 * while the unit was off (STANDBY_SCROLL_INTERVAL, SCROLL_DELAY_STANDBY). */
#define STANDBY_SCROLL_INTERVAL_MS 10000
#define SCROLL_STANDBY_MS          300

/* The sketch held a new title for 2 s before showing it, and kept it while the
 * panel stayed busy (a banner, a fade) for up to this long. The window is longer
 * than the radio wake window so a held-back title is not lost before it can
 * wake the panel. */
#define METADATA_DELAY_MS       2000
#define METADATA_PENDING_MAX_MS 30000

/* A changed radio title may wake a sleeping panel, but no more often than this:
 * stations that cycle ad strings would otherwise keep the panel lit. A title
 * held back by this window is kept, not dropped, and shown when it opens. */
#define RADIO_TITLE_WAKE_MIN_MS 20000

static brava_settings_t s_cfg;
static bool s_muted = false;
static uint32_t s_last_ir_ms = 0;
static uint32_t s_bt_session_ms = 0;   /* when this BT-mode session began */

/* Display-sleep activity flags. Set from whichever task saw the event (IR task,
 * Bluetooth task, radio task) and consumed by the main loop, which owns the UI.
 * atomic_bool, not volatile bool: these are set and cleared from different tasks
 * and the main loop uses them as flag-and-clear tokens. */
static atomic_bool s_ir_activity = false;
static atomic_bool s_title_activity = false;

/* Display sleep state (the rules live with display_sleep_tick). */
static bool s_display_sleep = false;
static uint32_t s_activity_ms = 0;
static uint32_t s_title_wake_ms = 0;

static void panel_activity(void);

static uint32_t s_settings_dirty_at = 0;
static bool s_settings_dirty = false;

/* Bluetooth session state. */
static bool s_bt_connected = false;
static atomic_bool s_bt_state_dirty = false;
static uint8_t s_bt_peer[6];
static bool s_bt_ever = false;
static uint32_t s_bt_disconnected_at = 0;
static uint32_t s_bt_paused_at = 0;
static uint32_t s_bt_next_retry = 0;
static uint8_t s_bt_retries = 0;
static atomic_bool s_bt_title_new = false;
static char s_bt_title[80];
/* s_bt_title[] is written by the Bluetooth task (AVRCP metadata) and read by the
 * main loop. strncpy() copying a few dozen bytes is not atomic, so a repaint
 * could catch a half-updated string; both sides take this lock. */
static portMUX_TYPE s_bt_title_lock = portMUX_INITIALIZER_UNLOCKED;

/* Radio browsing state. */
static bool s_radio_ready = false;
static bool s_scan_active = false;
static uint8_t s_scan_index = 0;
static uint32_t s_scan_at = 0;
static radio_state_t s_last_radio_state = RADIO_IDLE;
static uint8_t s_last_radio_station = 0xFF;
static uint32_t s_radio_title_seq = 0;

/* AirPlay state tracked by the panel, so a transition is shown once. */
static airplay_state_t s_last_airplay_state = AIRPLAY_OFF;
static uint32_t s_ap_title_seq = 0;

/* Power / update mode. */
static bool s_update_mode = false;
static uint8_t s_pre_update_mode = BRAVA_MODE_BLUETOOTH;
static bool s_update_armed = false;
static uint32_t s_update_armed_at = 0;

static bool s_power_off_pending = false;
static uint32_t s_standby_scroll_at = 0;

/* Display-only volume ramp-up. The DSP master stays at zero while the panel
 * counts up; the target volume is written once at the end. This mirrors the
 * sketch's startVolumeRamp(), which only called showVolume() per step. */
#define VOL_RAMP_STEPS       15
#define VOL_RAMP_STEP_MS     100

static bool s_vol_ramp_active = false;
static bool s_vol_ramp_pending = false;
/* Armed once when a source/mode is entered. It disarms after the first ramp,
 * so a radio station change (which briefly drops and restarts the stream) does
 * not ramp the volume again. */
static bool s_vol_ramp_armed = false;
static uint8_t s_vol_ramp_step = 0;
static uint8_t s_vol_ramp_target = 0;
static uint32_t s_vol_ramp_next = 0;

/* Last source-ready state pushed to the DSP. The master gain is held at zero
 * until the selected source really has audio; AUX is analogue and always
 * ready. See source_mute_tick(). */
static bool s_source_ready = false;

/* I2S underrun notice: the panel blinks "buff" for this long, then returns to
 * whatever the base is. */
#define BUFF_BLINK_MS       2000
#define BUFF_BLINK_FRAME_MS 400

/* Mirrors bt_audio_set_output_enabled(): the PCM gate only changes with the
 * source, so this avoids a redundant call (and log line) on every switch. */
static bool s_bt_output_enabled = true;

/* Non-zero while the underrun notice owns the panel (see the main loop). */
static uint32_t s_buff_blink_until = 0;

/* Boot banner sequence: 0 idle, 1 HELLO, 2 source label, 3 sound mode. */
static uint8_t s_boot_stage = 0;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void mark_dirty(void)
{
    s_settings_dirty = true;
    s_settings_dirty_at = now_ms();
}

static const char *mode_label(uint8_t mode)
{
    switch (mode) {
    case BRAVA_MODE_BLUETOOTH: return "BT";
    case BRAVA_MODE_RADIO:     return "RADIO";
    case BRAVA_MODE_AIRPLAY:   return "ARPL";
    case BRAVA_MODE_AUX:       return "AUX";
    default:                   return "INPUT";
    }
}

/** Full source name, scrolled once when the source is selected. */
static const char *mode_long_label(uint8_t mode)
{
    switch (mode) {
    case BRAVA_MODE_BLUETOOTH: return "BLUE";
    case BRAVA_MODE_RADIO:     return "RADIO";
    case BRAVA_MODE_AIRPLAY:   return "AIRPLAY";
    case BRAVA_MODE_AUX:       return "AUX";
    default:                   return "INPUT";
    }
}

/* Source-switch intro: 1 = scrolling the full name, 2 = short-code dwell.
 * The source's own tick is held off until this reaches 0, so a connection or
 * state change that lands mid-intro is shown after the name rather than
 * overwriting it. */
static uint8_t s_mode_intro_stage = 0;
static uint32_t s_mode_intro_at = 0;

static uint8_t *master_volume(void)
{
    return settings_volume_for(&s_cfg, s_cfg.mode);
}

static void amp_standby(bool standby)
{
    gpio_set_level(PIN_AMP_STANDBY, standby ? 0 : 1);
}

/* --- panel base ------------------------------------------------------------ */

static void update_base(void)
{
    char text[16];
    if (!s_cfg.powered) {
        text[0] = '\0';
    } else if (s_muted) {
        snprintf(text, sizeof(text), "MUTE");
    } else if (s_cfg.mode == BRAVA_MODE_RADIO) {
        snprintf(text, sizeof(text), "%s", radio_station_code(radio_station()));
    } else {
        /* The panel shows dB, not the raw 0-60 step. */
        char db[5];
        settings_volume_db_text(*master_volume(), db);
        snprintf(text, sizeof(text), "%s", db);
    }
    ui_set_base(text);
}

/**
 * Begin the source-switch intro. Called on the IR task before
 * apply_source_path(), so a source tick cannot repaint the panel while the new
 * name is scrolling.
 */
static void mode_intro_begin(void)
{
    s_mode_intro_stage = 1;
    s_mode_intro_at = now_ms();
    s_activity_ms = s_mode_intro_at;
}

static bool mode_intro_active(void)
{
    return s_mode_intro_stage != 0;
}

/** Full source name scroll -> short code dwell -> the source's own panel UI. */
static void mode_intro_tick(void)
{
    if (s_mode_intro_stage == 0) {
        return;
    }
    if (!s_cfg.powered || s_update_mode) {
        s_mode_intro_stage = 0;
        return;
    }

    uint32_t now = now_ms();
    if ((now - s_mode_intro_at) >= 15000) {   /* never wedge the panel */
        s_mode_intro_stage = 0;
        s_activity_ms = now;
        update_base();
        ui_cancel();
        return;
    }

    if (s_mode_intro_stage == 1) {
        if (ui_busy()) {
            return;
        }
        if (strcmp(mode_label(s_cfg.mode), mode_long_label(s_cfg.mode)) == 0) {
            s_mode_intro_stage = 0;
            s_activity_ms = now;
            update_base();
            ui_cancel();
            return;
        }
        s_mode_intro_stage = 2;
        s_mode_intro_at = now;
        s_activity_ms = now;
        ui_transient(mode_label(s_cfg.mode), 1200);
        return;
    }

    /* The short code is a transient: it ends on its own. */
    if (!ui_busy()) {
        s_mode_intro_stage = 0;
        s_activity_ms = now;
        update_base();
        ui_cancel();
    }
}

/**
 * Volume feedback, as the sketch had it: the number appears at once, and once
 * the key goes quiet for 800 ms the dB unit slides in and then the panel returns
 * to its idle display. Holding the key never animates, because every press
 * restarts the settle wait.
 */
static void show_volume_db(int step)
{
    char db[5];
    settings_volume_db_text(step, db);
    if (step <= BRAVA_MIN_VOLUME) {
        ui_transient("----", 1200);
        return;
    }
    ui_volume_begin(db, 800);
}

/* --- audio state -> DSP --------------------------------------------------- */

/**
 * True when the selected source has audio that should reach the DSP. The
 * master gain is held at zero until this becomes true, so a digital input that
 * is still connecting cannot pass noise or a stale stream. AUX is an analogue
 * pass-through and is always ready - it is the one mode the mute must not gate.
 */
static bool source_audio_ready(void)
{
    switch (s_cfg.mode) {
    case BRAVA_MODE_AUX:
        return true;
    case BRAVA_MODE_BLUETOOTH:
        return bt_audio_is_connected();
    case BRAVA_MODE_RADIO:
        return s_radio_ready && radio_state() == RADIO_STREAMING;
    case BRAVA_MODE_AIRPLAY:
        return airplay_state() == AIRPLAY_PLAYING;
    default:
        return true;
    }
}

static bool volume_ramp_active(void)
{
    return s_vol_ramp_active;
}

/** Drop a pending/running ramp without touching the DSP (the caller decides). */
static void volume_ramp_cancel(void)
{
    s_vol_ramp_pending = false;
    s_vol_ramp_active = false;
}

/** Allow one display ramp for the newly entered source/mode. */
static void volume_ramp_arm(void)
{
    s_vol_ramp_armed = true;
}

/** Cancel the ramp and suppress any further one until a mode/source entry. */
static void volume_ramp_disarm(void)
{
    volume_ramp_cancel();
    s_vol_ramp_armed = false;
}

/** The DSP master must be zero while muted, in standby, or without a source. */
static bool master_should_mute(void)
{
    /* While the display ramp is pending/running the DSP must stay at zero: the
     * ramp's final step writes the target exactly once. */
    return s_muted || !s_cfg.powered || !source_audio_ready() ||
           s_vol_ramp_pending || s_vol_ramp_active;
}

static void apply_master(void)
{
    /* The user mute, standby and the source gate are independent: any one of
     * them silences the path. */
    esp_err_t err = dsp_set_master(*master_volume(), master_should_mute());
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "master volume write failed: %s", esp_err_to_name(err));
    }
}

/** Apply the current source's gain immediately, cancelling a display ramp. */
static void apply_master_now(void)
{
    volume_ramp_disarm();
    apply_master();
}

/**
 * Push a change in the source gate to the DSP. Called every main-loop tick:
 * a peer connecting, a station starting to stream or a sender beginning to
 * play starts the display-only volume ramp; losing that source mutes it again
 * immediately.
 */
static void source_mute_tick(void)
{
    if (!s_cfg.powered || s_update_mode) {
        return;
    }

    bool ready = source_audio_ready();
    if (ready == s_source_ready) {
        return;
    }
    s_source_ready = ready;

    bool ramp = false;
    if (!ready) {
        volume_ramp_cancel();
        apply_master();
    } else if (s_muted) {
        /* Muted: no ramp to show, and the gate keeps the DSP silent. */
        volume_ramp_cancel();
        apply_master();
    } else if (!s_vol_ramp_armed) {
        /* A station change or a reconnect inside an already-ramped source: the
         * stream briefly drops and comes back, but the volume should simply be
         * restored, not counted up again. */
        apply_master();
    } else {
        /* Do not touch the DSP yet: volume_ramp_tick() counts the panel up and
         * writes the target once at the end. */
        s_vol_ramp_pending = true;
        ramp = true;
    }
    ESP_LOGI(TAG, "%s: source %s", mode_label(s_cfg.mode),
             !ready ? "not ready (DSP muted)" : ramp ? "ready (display ramp)" : "ready (no ramp)");
}

static void apply_sound_mode(void)
{
    uint8_t user_trims[4] = {s_cfg.trims[0], s_cfg.trims[1], s_cfg.trims[2], s_cfg.trims[3]};
    if (!dsp_apply_sound_mode(s_cfg.sound_mode, user_trims)) {
        ESP_LOGW(TAG, "sound mode %u not fully applied", s_cfg.sound_mode);
    }
}

/* --- source path: radio owns I2S while it plays ---------------------------- */

/**
 * Bluetooth is a source, not a background service. The stack (advertising and
 * connections included) is only up while Bluetooth is the selected source and
 * the unit is powered, matching the sketch's single-radio discipline. AUX now
 * suspends it too, so a phone cannot stay attached while another input plays.
 */
static bool bt_mode_wanted(void)
{
    return s_cfg.powered && !s_update_mode && s_cfg.mode == BRAVA_MODE_BLUETOOTH;
}

static void bt_mode_sync(void)
{
    if (bt_mode_wanted()) {
        if (!bt_audio_stack_up()) {
            esp_err_t err = bt_audio_start(s_cfg.bt_name);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Bluetooth start failed: %s", esp_err_to_name(err));
                return;
            }
        }
        if (!s_bt_output_enabled) {
            bt_audio_set_output_enabled(true);
            s_bt_output_enabled = true;
        }
        return;
    }

    if (bt_audio_stack_up()) {
        if (s_bt_output_enabled) {
            bt_audio_set_output_enabled(false);
            s_bt_output_enabled = false;
        }
        bt_audio_suspend();
    }
}

static void channel_reset(void);

static void apply_source_path(void)
{
    if (s_cfg.mode == BRAVA_MODE_RADIO) {
        /* These sources share the 2.4 GHz front end: Wi-Fi is up, Bluetooth is
         * not, and the radio owns I2S while it plays. */
        airplay_stop();
        if (!s_radio_ready) {
            if (radio_init() != ESP_OK) {
                ESP_LOGE(TAG, "radio init failed - staying silent (Bluetooth is BT-mode only)");
                bt_mode_sync();
                return;
            }
            s_radio_ready = true;
        }
        wifi_start();
        radio_play(s_cfg.station);
        s_last_radio_state = RADIO_IDLE;   /* force a panel refresh */
    } else if (s_cfg.mode == BRAVA_MODE_AIRPLAY) {
        s_scan_active = false;
        channel_reset();
        if (s_radio_ready) {
            radio_stop();                  /* it must release I2S and the stream */
        }
        s_last_airplay_state = AIRPLAY_OFF;   /* force a panel refresh */
        wifi_start();
        airplay_start(s_cfg.bt_name);
    } else {
        s_scan_active = false;
        channel_reset();
        if (s_radio_ready) {
            radio_stop();
        }
        airplay_stop();
        wifi_stop();
    }

    /* Only the Bluetooth source keeps the stack up; every other source (AUX
     * included) has just taken it down. */
    bt_mode_sync();
}

/* --- channel select (0x5E) ------------------------------------------------- */

#define CHANNEL_COUNT           4
#define CHANNEL_MODE_TIMEOUT_MS 5000
#define CHANNEL_CODE_MS         900

static bool s_chan_active = false;
static uint8_t s_chan_index = 0;
static uint32_t s_chan_last_ms = 0;

/* front L/R, surround, center, sub - the order the sketch cycles. */
static const uint16_t k_chan_regs[CHANNEL_COUNT] = {
    DSP_ADDR_FRONT, DSP_ADDR_SURROUND, DSP_ADDR_CENTER, DSP_ADDR_SUB,
};
static const char *k_chan_codes[CHANNEL_COUNT] = {"LR", "SR", "CE", "SB"};

/* The sketch's channel letters drawn stroke by stroke, two digits per frame.
 * SEG_CH_L is its SEG_L_CUST: a lower-case L without the top bar. */
#define SEG_CH_L (SEG14_D | SEG14_E | SEG14_F)

static const uint16_t k_anim_lr[4][2] = {
    {SEG14_F, 0},
    {SEG14_F | SEG14_E, 0},
    {SEG14_F | SEG14_E | SEG14_D, SEG14_A},
    {SEG_CH_L, SEG14_A | SEG14_F | SEG14_B},
};
static const uint16_t k_anim_sr[5][2] = {
    {SEG14_A, 0},
    {SEG14_A | SEG14_F, 0},
    {SEG14_A | SEG14_F | SEG14_E, 0},
    {SEG14_A | SEG14_F | SEG14_E | SEG14_G1, SEG14_B},
    {SEG14_A | SEG14_F | SEG14_E | SEG14_G1 | SEG14_G2, SEG14_B | SEG14_F},
};
static const uint16_t k_anim_ce[5][2] = {
    {SEG14_A, SEG14_D},
    {SEG14_A | SEG14_F, SEG14_D | SEG14_E},
    {SEG14_A | SEG14_F | SEG14_G1, SEG14_D | SEG14_E | SEG14_F},
    {SEG14_A | SEG14_F | SEG14_G1 | SEG14_D, SEG14_A | SEG14_D | SEG14_E | SEG14_F},
    {SEG14_A | SEG14_F | SEG14_G1 | SEG14_D,
     SEG14_A | SEG14_D | SEG14_E | SEG14_F | SEG14_G1 | SEG14_G2},
};
static const uint16_t k_anim_sb[5][2] = {
    {SEG14_A, SEG14_G1 | SEG14_G2},
    {SEG14_A | SEG14_F, SEG14_G1 | SEG14_G2 | SEG14_D},
    {SEG14_A | SEG14_F | SEG14_E, SEG14_G1 | SEG14_G2 | SEG14_D | SEG14_E},
    {SEG14_A | SEG14_F | SEG14_E | SEG14_G1,
     SEG14_A | SEG14_G1 | SEG14_G2 | SEG14_D | SEG14_E},
    {SEG14_A | SEG14_F | SEG14_E | SEG14_G1 | SEG14_G2,
     SEG14_A | SEG14_B | SEG14_G1 | SEG14_G2 | SEG14_D | SEG14_E | SEG14_F},
};

typedef struct {
    const uint16_t (*frames)[2];
    uint8_t count;
} channel_anim_t;

static const channel_anim_t k_chan_anims[CHANNEL_COUNT] = {
    {k_anim_lr, 4},
    {k_anim_sr, 5},
    {k_anim_ce, 5},
    {k_anim_sb, 5},
};

static void channel_reset(void)
{
    s_chan_active = false;
}

/** The 0x5E key: LR -> SR -> CE -> SB -> LR, timing out after 5 s idle. */
static void channel_advance(void)
{
    if (!s_chan_active) {
        s_chan_active = true;
        s_chan_index = 0;
    } else {
        s_chan_index = (uint8_t)((s_chan_index + 1) % CHANNEL_COUNT);
    }
    s_chan_last_ms = now_ms();

    char db[5];
    settings_volume_db_text(s_cfg.trims[s_chan_index], db);
    ui_cancel();
    /* The sketch's intro: draw the channel letter, hold its name, scroll the
     * level. channel_tick() blinks the level once that finishes. */
    ui_channel_intro(k_chan_anims[s_chan_index].frames,
                     k_chan_anims[s_chan_index].count,
                     k_chan_codes[s_chan_index], db);
    ESP_LOGI(TAG, "channel mode: %s (step %u)", k_chan_codes[s_chan_index],
             s_cfg.trims[s_chan_index]);
}

static void channel_tick(void)
{
    if (!s_chan_active) {
        return;
    }
    if (!s_cfg.powered || s_update_mode) {
        channel_reset();
        return;
    }

    uint32_t now = now_ms();
    if (now - s_chan_last_ms >= CHANNEL_MODE_TIMEOUT_MS) {
        channel_reset();
        ui_cancel();
        update_base();
        ESP_LOGI(TAG, "channel mode timeout");
        return;
    }

    /* Let the intro (and any volume-unit slide after a key) finish before the
     * level starts blinking. */
    if (!ui_busy() && (now - s_chan_last_ms) >= CHANNEL_CODE_MS) {
        char db[5];
        settings_volume_db_text(s_cfg.trims[s_chan_index], db);
        ui_blink(db, 500);
    }
}

/* --- power ----------------------------------------------------------------- */

/* Sleep timer. Long-press POWER to cycle OFF -> 30 -> 60 -> 90 min -> OFF; the
 * panel answers "SLno" / "SL30" / "SL60" / "SL90". Deliberately not persisted:
 * a reboot or any power transition clears it, so a unit that was switched off
 * overnight cannot wake up with a timer the user has forgotten about. */
#define SLEEP_STEP_MIN       30
#define SLEEP_STEPS          3          /* 30, 60, 90 */
#define SLEEP_NOTICE_MS      1500

/* A POWER press is a tap (toggle power) or a hold (sleep timer). NEC repeats
 * start about 110 ms in and continue while the key is down, so "no frame for
 * this long" is the release the protocol does not tell us about. */
#define POWER_KEY_IDLE_MS    400
#define POWER_LONG_PRESS_MS  2000

static uint8_t s_sleep_index = 0;   /* 0 = off, 1 = 30, 2 = 60, 3 = 90 min */
static uint32_t s_sleep_at = 0;     /* deadline, 0 = no timer */

static atomic_bool s_power_key_down = false;
static atomic_bool s_power_key_long_fired = false;
/* The IR task records the press/repeat times; the main loop reads them. */
static _Atomic uint32_t s_power_key_press_ms = 0;
static _Atomic uint32_t s_power_key_last_ms = 0;

static void set_power(bool on)
{
    s_cfg.powered = on;
    s_mode_intro_stage = 0;   /* a power transition owns the panel, not an intro */
    volume_ramp_disarm();
    mark_dirty();

    /* The timer belongs to one listening session. */
    s_sleep_at = 0;
    s_sleep_index = 0;

    if (on) {
        /* Bring the source up before releasing the amplifier. The master stays
         * muted through the boot banner and the display-only volume ramp; the
         * ramp's final step writes the target once. */
        apply_source_path();
        apply_sound_mode();
        s_source_ready = false;
        dsp_set_master(0, true);
        amp_standby(false);
        volume_ramp_arm();
        /* A fresh Bluetooth session: the inactivity clocks start now, not at boot,
         * or a unit that sat in standby would power straight back off. */
        s_bt_session_ms = now_ms();
        s_bt_disconnected_at = bt_audio_is_connected() ? 0 : now_ms();
        s_bt_paused_at = now_ms();
        s_bt_retries = 0;
        s_bt_next_retry = now_ms() + RECONNECT_FIRST_DELAY;
        s_boot_stage = 1;
        s_display_sleep = false;
        s_activity_ms = now_ms();
        ui_scroll("HELLO", SCROLL_FAST_MS);
        ESP_LOGI(TAG, "powered on");
    } else {
        /* Mute, drop the amplifier, then say goodbye. */
        s_display_sleep = false;      /* the goodbye and STANDBY need the panel */
        s_activity_ms = now_ms();
        dsp_set_master(0, true);
        s_source_ready = false;
        s_scan_active = false;
        channel_reset();
        /* Bluetooth belongs to BT mode: standby must not keep advertising or a
         * phone attached. */
        bt_mode_sync();
        /* A network source left running would keep advertising and streaming
         * into a muted amplifier: stop it and drop Wi-Fi with it. */
        if (s_cfg.mode == BRAVA_MODE_AIRPLAY) {
            airplay_stop();
            wifi_stop();
        }
        vTaskDelay(pdMS_TO_TICKS(60));
        amp_standby(true);
        s_power_off_pending = true;
        s_standby_scroll_at = now_ms();
        /* Blank the idle text now. Without this, the panel returned to its old
         * base after BYE - and after every STANDBY sweep - so standby showed the
         * volume the unit was left at. */
        update_base();
        ui_scroll("BYE", SCROLL_FAST_MS);
        ESP_LOGI(TAG, "powered off");
    }
}

/** OFF -> 30 -> 60 -> 90 min -> OFF, announced on the panel. */
static void sleep_timer_cycle(void)
{
    s_sleep_index = (uint8_t)((s_sleep_index + 1) % (SLEEP_STEPS + 1));

    if (s_sleep_index == 0) {
        s_sleep_at = 0;
        ui_cancel();
        ui_transient("SLno", SLEEP_NOTICE_MS);
        ESP_LOGI(TAG, "sleep timer off");
        return;
    }

    uint32_t minutes = (uint32_t)s_sleep_index * SLEEP_STEP_MIN;
    s_sleep_at = now_ms() + minutes * 60u * 1000u;

    char text[8];
    snprintf(text, sizeof(text), "SL%" PRIu32, minutes);
    ui_cancel();
    ui_transient(text, SLEEP_NOTICE_MS);
    ESP_LOGI(TAG, "sleep timer %" PRIu32 " min", minutes);
}

/**
 * Resolve a POWER key press once it is over. A press longer than
 * POWER_LONG_PRESS_MS cycles the sleep timer as soon as the threshold is
 * reached (the key is still down); anything shorter toggles power once the
 * repeats stop, which is the only "release" a NEC remote offers.
 */
static void power_key_tick(void)
{
    if (!atomic_load(&s_power_key_down)) {
        return;
    }

    uint32_t now = now_ms();
    uint32_t held = now - atomic_load(&s_power_key_press_ms);
    bool still_down = (now - atomic_load(&s_power_key_last_ms)) < POWER_KEY_IDLE_MS;

    if (still_down) {
        if (!atomic_load(&s_power_key_long_fired) && held >= POWER_LONG_PRESS_MS) {
            atomic_store(&s_power_key_long_fired, true);
            sleep_timer_cycle();
        }
        return;
    }

    atomic_store(&s_power_key_down, false);
    if (!atomic_load(&s_power_key_long_fired)) {
        set_power(!s_cfg.powered);
    }
}

/** Called once per main-loop pass: the timer must not run in standby. */
static void sleep_timer_tick(void)
{
    if (s_sleep_at != 0 && s_cfg.powered && (int32_t)(now_ms() - s_sleep_at) >= 0) {
        ESP_LOGI(TAG, "sleep timer expired - powering off");
        s_sleep_at = 0;
        s_sleep_index = 0;
        set_power(false);
    }
}

/* --- Bluetooth connect banner ---------------------------------------------- */

/* The sketch's connect sequence: CONNECT, then the peer's device name (waiting
 * up to PEER_NAME_TIMEOUT_MS for it), then the negotiated codec. Track titles
 * follow through the metadata path. */
#define BT_NAME_WAIT_MS     800
#define BT_NAME_TIMEOUT_MS  5000

static atomic_bool s_bt_name_new = false;
static char s_bt_name_live[40];   /* written by the BT task */
static char s_bt_peer_name[40];   /* owned by the main task */
/* Same hand-off as s_bt_title: the Bluetooth task writes the live name, the main
 * loop copies it out when the "new name" flag is up. */
static portMUX_TYPE s_bt_name_lock = portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_bt_stage = 0;    /* 1 CONNECT, 2 wait name, 3 name, 4 codec */
static uint32_t s_bt_connect_at = 0;

/**
 * The Bluetooth task reports the peer name here. A NULL name means "forget the
 * previous one": the stack sends that before it asks the phone for its name, so
 * the clear is ordered ahead of the reply instead of racing it from the main
 * loop (which used to throw the fresh name away).
 */
static void on_peer_name(const char *name)
{
    if (name == NULL) {
        portENTER_CRITICAL(&s_bt_name_lock);
        s_bt_name_live[0] = '\0';
        portEXIT_CRITICAL(&s_bt_name_lock);
        atomic_store(&s_bt_name_new, true);
        return;
    }
    if (name[0] == '\0') {
        return;
    }
    portENTER_CRITICAL(&s_bt_name_lock);
    strncpy(s_bt_name_live, name, sizeof(s_bt_name_live) - 1);
    s_bt_name_live[sizeof(s_bt_name_live) - 1] = '\0';
    portEXIT_CRITICAL(&s_bt_name_lock);
    atomic_store(&s_bt_name_new, true);
}

static void bt_show_codec(void)
{
    const char *codec = bt_audio_codec_name();
    if (codec == NULL || codec[0] == '\0' || strcmp(codec, "none") == 0) {
        return;
    }
    ui_scroll(codec, SCROLL_FAST_MS);
    ESP_LOGI(TAG, "codec banner: %s", codec);
}

static void bt_banner_tick(void)
{
    if (s_update_mode || s_display_sleep || s_cfg.mode != BRAVA_MODE_BLUETOOTH ||
        !s_cfg.powered || mode_intro_active()) {
        s_bt_stage = 0;
        return;
    }

    if (atomic_exchange(&s_bt_name_new, false)) {
        portENTER_CRITICAL(&s_bt_name_lock);
        strncpy(s_bt_peer_name, s_bt_name_live, sizeof(s_bt_peer_name) - 1);
        portEXIT_CRITICAL(&s_bt_name_lock);
        s_bt_peer_name[sizeof(s_bt_peer_name) - 1] = '\0';
    }

    uint32_t now = now_ms();
    switch (s_bt_stage) {
    case 1:   /* CONNECT scrolling */
        if (!ui_busy()) {
            s_bt_stage = 2;
        }
        break;
    case 2:   /* waiting for the name; the sketch waited 800 ms then 5 s total */
        if (s_bt_peer_name[0] != '\0' && (now - s_bt_connect_at) >= BT_NAME_WAIT_MS) {
            s_bt_stage = 3;
            /* SCROLL_DELAY_FAST in the sketch, same as its name scroll. */
            ui_scroll(s_bt_peer_name, SCROLL_FAST_MS);
            ESP_LOGI(TAG, "name banner: %s", s_bt_peer_name);
        } else if ((now - s_bt_connect_at) >= BT_NAME_TIMEOUT_MS) {
            s_bt_stage = 4;
            bt_show_codec();
        }
        break;
    case 3:   /* name scrolling, then the codec */
        if (!ui_busy()) {
            s_bt_stage = 4;
            bt_show_codec();
        }
        break;
    case 4:   /* codec scrolling */
        if (!ui_busy()) {
            s_bt_stage = 0;
            update_base();
        }
        break;
    default:
        break;
    }
}

/* --- display-only volume ramp ---------------------------------------------- */

static void volume_ramp_show(int step)
{
    char db[5];
    settings_volume_db_text(step, db);
    s_activity_ms = now_ms();   /* the ramp itself keeps the panel awake */
    /* Slightly longer than the step interval so the transient never falls back
     * to the old base between ramp frames. */
    ui_transient(db, VOL_RAMP_STEP_MS + 100);
}

/**
 * Count the panel from zero to the source volume without touching the DSP.
 * The target is written once when the ramp finishes. The ramp waits for the
 * boot banner, the source-switch intro and the connect banner, so it is the
 * last thing shown before audio is unmuted.
 */
static void volume_ramp_tick(void)
{
    if (!s_vol_ramp_pending && !s_vol_ramp_active) {
        return;
    }
    if (!s_vol_ramp_armed) {
        volume_ramp_cancel();
        return;
    }
    if (!s_cfg.powered || s_update_mode) {
        volume_ramp_cancel();
        return;
    }
    if (!s_source_ready) {
        volume_ramp_cancel();
        apply_master();   /* gate is closed: make sure the DSP is at zero */
        return;
    }

    uint32_t now = now_ms();

    if (!s_vol_ramp_active) {
        if (s_boot_stage != 0 || mode_intro_active()) {
            return;
        }
        if (ui_busy()) {
            return;
        }
        if (s_cfg.mode == BRAVA_MODE_BLUETOOTH && s_bt_stage != 0) {
            return;   /* let CONNECT -> device name -> codec finish first */
        }

        s_vol_ramp_target = *master_volume();
        s_vol_ramp_step = 0;
        if (s_vol_ramp_target == 0) {
            s_vol_ramp_pending = false;
            s_vol_ramp_armed = false;
            apply_master();
            update_base();
            return;
        }
        s_vol_ramp_active = true;
        s_vol_ramp_next = now + VOL_RAMP_STEP_MS;
        volume_ramp_show(0);
        ESP_LOGI(TAG, "volume ramp 0 -> %u", s_vol_ramp_target);
        return;
    }

    if ((int32_t)(now - s_vol_ramp_next) < 0) {
        return;
    }

    if (s_vol_ramp_step >= VOL_RAMP_STEPS) {
        s_vol_ramp_active = false;
        s_vol_ramp_pending = false;
        s_vol_ramp_armed = false;
        apply_master();          /* the ramp's single DSP write */
        update_base();
        ui_cancel();
        ESP_LOGI(TAG, "volume ramp complete (%u)", *master_volume());
        return;
    }

    s_vol_ramp_step++;
    volume_ramp_show(((int)s_vol_ramp_target * s_vol_ramp_step) / VOL_RAMP_STEPS);
    s_vol_ramp_next = now + VOL_RAMP_STEP_MS;
}

/* --- now-playing text ------------------------------------------------------ */

static char s_meta_pending[80];
static bool s_meta_pending_active = false;
static uint32_t s_meta_pending_at = 0;

/**
 * Queue a title the way the sketch's metadata path did: wait a moment before
 * showing it, hold it while the panel is busy (a banner or a fade), and drop it
 * if it waited too long. Displayed once per change - never repeated on a loop.
 */
static void metadata_schedule(const char *title)
{
    if (title == NULL || title[0] == '\0') {
        return;
    }
    strncpy(s_meta_pending, title, sizeof(s_meta_pending) - 1);
    s_meta_pending[sizeof(s_meta_pending) - 1] = '\0';
    s_meta_pending_active = true;
    s_meta_pending_at = now_ms();
    /* A fresh title is activity: it may wake a sleeping panel (rate-limited for
     * radio, whose stations can change titles faster than anyone can read). */
    atomic_store(&s_title_activity, true);
}

static void metadata_tick(void)
{
    if (!s_meta_pending_active) {
        return;
    }

    /* Nothing musical is playing in standby, and UPDATE mode owns the panel. */
    if (!s_cfg.powered || s_update_mode) {
        s_meta_pending_active = false;
        return;
    }

    /* Hold a title until the source intro and the display volume ramp are done:
     * the device name, then the ramp, then the metadata. */
    if (mode_intro_active() || s_vol_ramp_pending || s_vol_ramp_active) {
        return;
    }

    uint32_t now = now_ms();
    uint32_t age = now - s_meta_pending_at;
    if (age >= METADATA_PENDING_MAX_MS) {
        s_meta_pending_active = false;   /* stale: the moment passed */
        return;
    }

    /* A title is activity and may wake a sleeping panel. Radio titles are
     * rate-limited so a station cycling strings cannot keep it lit, but the
     * title is held - not dropped - and shown as soon as the window opens. */
    if (s_display_sleep) {
        bool window_open = (s_cfg.mode != BRAVA_MODE_RADIO) || s_title_wake_ms == 0 ||
                           (now - s_title_wake_ms) >= RADIO_TITLE_WAKE_MIN_MS;
        if (!window_open) {
            return;
        }
        if (s_cfg.mode == BRAVA_MODE_RADIO) {
            s_title_wake_ms = now;
        }
        s_display_sleep = false;
        s_activity_ms = now;   /* the 2 s metadata delay must not sleep it again */
        ui_cancel();
        update_base();
        ESP_LOGI(TAG, "display wake (title)");
    }

    if (age >= METADATA_DELAY_MS && !ui_busy()) {
        s_meta_pending_active = false;
        s_activity_ms = now;   /* keep the panel awake while the title runs */
        ui_scroll(s_meta_pending, SCROLL_TITLE_MS);
    }
}

/* --- radio panel ----------------------------------------------------------- */

static void radio_info_banner(void)
{
    char banner[80];
    uint32_t rate = radio_rate();
    snprintf(banner, sizeof(banner), "%s %s %u.%uK", radio_station_code(radio_station()),
             radio_station_info(radio_station()), (unsigned)(rate / 1000u),
             (unsigned)((rate % 1000u) / 100u));
    ui_scroll(banner, SCROLL_TITLE_MS);
    ESP_LOGI(TAG, "info: %s", banner);
}

static void radio_ui_tick(void)
{
    /* UPDATE mode owns the panel: the radio state must not repaint it (that
     * cancelled the otA banner and left the station/volume showing). */
    if (s_update_mode || !s_cfg.powered || s_cfg.mode != BRAVA_MODE_RADIO ||
        !s_radio_ready || mode_intro_active() || volume_ramp_active()) {
        return;
    }

    radio_state_t state = radio_state();
    uint8_t station = radio_station();

    if (state != s_last_radio_state || station != s_last_radio_station) {
        s_last_radio_state = state;
        s_last_radio_station = station;
        /* Connecting, streaming or a station change is activity: wake the panel
         * so the station banner is actually seen. */
        panel_activity();
        if (state != RADIO_STREAMING) {
            /* A title queued from the stream that just ended must not surface on
             * the next one; the radio publishes a fresh title when it changes. */
            s_meta_pending_active = false;
        }
        if (station != s_cfg.station) {
            s_cfg.station = station;
            mark_dirty();
            /* The old station's title must not scroll while the new one
             * connects (the radio clears its own title at the same time). */
            s_meta_pending_active = false;
        }
        switch (state) {
        case RADIO_CONNECTING:
            ui_blink(radio_station_code(station), 400);
            break;
        case RADIO_STREAMING:
            update_base();
            ui_cancel();
            ui_transient(radio_station_code(station), 1200);
            ESP_LOGI(TAG, "streaming %s (%s, %" PRIu32 " Hz%s)", radio_station_code(station),
                     radio_station_info(station), radio_rate(), radio_sbr() ? ", SBR" : "");
            break;
        case RADIO_NO_WIFI:
            ui_cancel();
            ui_transient("noFi", 2000);
            break;
        case RADIO_NO_STATION:
            ui_cancel();
            ui_transient("noSt", 2000);
            break;
        default:
            ui_cancel();
            break;
        }
    }

    /* Stream title: shown once per change, after the same short delay the
     * sketch used, and never re-scrolled while it stays the same.
     *
     * Only consume the sequence number once the station is actually streaming.
     * The first title often arrives while the prebuffer is still filling (the
     * state is CONNECTING); consuming it there threw it away, and because the
     * station then repeats the same title, nothing was shown again until the
     * next track. Leaving the sequence pending means the latest title is queued
     * as soon as RADIO_STREAMING is reached. */
    if (state == RADIO_STREAMING && radio_title_seq() != s_radio_title_seq) {
        s_radio_title_seq = radio_title_seq();
        metadata_schedule(radio_title());
    }
}

/* --- AirPlay panel --------------------------------------------------------- */

/* One device-name banner per attached sender/login session. */
static bool s_ap_named = false;

/** The attached device's name, with the unit's own name as the fallback. */
static const char *connected_device_name(uint8_t mode)
{
    const char *name = NULL;
    if (mode == BRAVA_MODE_AIRPLAY) {
        name = airplay_client_name();
    }
    if (name == NULL || name[0] == '\0') {
        name = s_cfg.bt_name;
    }
    if (name == NULL || name[0] == '\0') {
        name = mode_label(mode);
    }
    return name;
}

/** Show the connected device once; the track title follows through metadata. */
static void show_connected_device(uint8_t mode)
{
    const char *name = connected_device_name(mode);
    update_base();
    ui_cancel();
    ui_scroll(name, SCROLL_TITLE_MS);
    ESP_LOGI(TAG, "%s connected: %s", mode_label(mode), name);
}

static void airplay_ui_tick(void)
{
    if (s_update_mode || !s_cfg.powered || s_cfg.mode != BRAVA_MODE_AIRPLAY ||
        mode_intro_active() || volume_ramp_active()) {
        return;
    }

    airplay_state_t state = airplay_state();

    if (state != s_last_airplay_state) {
        s_last_airplay_state = state;
        panel_activity();
        switch (state) {
        case AIRPLAY_STARTING:
            s_ap_named = false;
            ui_cancel();
            ui_blink("ARPL", 500);
            break;
        case AIRPLAY_READY:
            s_ap_named = false;
            update_base();
            ui_cancel();
            /* Ready is still "waiting for a sender": blink, do not look done. */
            ui_blink("ARPL", 600);
            ESP_LOGI(TAG, "AirPlay ready on %s", wifi_ip());
            break;
        case AIRPLAY_CONNECTING:
            ui_cancel();
            ui_blink("ARPL", 400);
            ESP_LOGI(TAG, "AirPlay sender attached");
            break;
        case AIRPLAY_PLAYING:
            if (!s_ap_named) {
                s_ap_named = true;
                show_connected_device(BRAVA_MODE_AIRPLAY);
            } else {
                update_base();
                ui_cancel();
            }
            ESP_LOGI(TAG, "AirPlay streaming %" PRIu32 " Hz", airplay_rate());
            break;
        case AIRPLAY_NO_WIFI:
            s_ap_named = false;
            ui_cancel();
            ui_transient("noFi", 2000);
            break;
        case AIRPLAY_ERROR:
            s_ap_named = false;
            ui_cancel();
            ui_blink("ARPL", 800);
            break;
        default:
            ui_cancel();
            break;
        }
    }

    /* Track titles arrive through SET_PARAMETER. Only consume the sequence
     * while playing, so a title that arrived during ANNOUNCE/SETUP is not
     * thrown away before the sender starts. */
    if (state == AIRPLAY_PLAYING && airplay_title_seq() != s_ap_title_seq) {
        s_ap_title_seq = airplay_title_seq();
        metadata_schedule(airplay_title());
    }
}

/* --- radio browsing (hold NEXT/PREV) --------------------------------------- */

static void radio_scan_step(int delta)
{
    if (!s_scan_active) {
        s_scan_active = true;
        s_scan_index = radio_station();
    }
    int n = (int)radio_station_count();
    if (n > 0) {
        int next = (int)s_scan_index + delta;
        while (next < 0) {
            next += n;
        }
        s_scan_index = (uint8_t)(next % n);
    }
    s_scan_at = now_ms();
    ui_cancel();
    ui_transient(radio_station_code(s_scan_index), 1200);
    ESP_LOGI(TAG, "browse -> %s", radio_station_code(s_scan_index));
}

static void radio_scan_tick(void)
{
    if (!s_scan_active) {
        return;
    }
    if (s_cfg.mode != BRAVA_MODE_RADIO || !s_cfg.powered) {
        s_scan_active = false;
        return;
    }
    if (now_ms() - s_scan_at < RADIO_SCAN_SETTLE_MS) {
        return;
    }
    /* Key has been quiet: open the browsed station. */
    s_scan_active = false;
    s_cfg.station = s_scan_index;
    mark_dirty();
    radio_play(s_scan_index);
    ESP_LOGI(TAG, "scan settled on %s", radio_station_code(s_scan_index));
}

/* --- UPDATE mode (OTA) ----------------------------------------------------- */

/* The sketch's UPDATE panel: blink "UPDT" while Wi-Fi comes up, hold it once the
 * server is listening, "noFI" if the network never answered, and "otA" while an
 * image is being written. OTA_WIFI_TIMEOUT_MS in the sketch was 8 s. */
#define UPDATE_WIFI_TIMEOUT_MS 8000

static uint32_t s_update_enter_at = 0;
static uint8_t s_update_ui = 0;   /* 1 connecting, 2 ready, 3 failed, 4 transfer */
static bool s_ota_failed = false;

static void update_ui_tick(void)
{
    if (!s_update_mode) {
        s_update_ui = 0;
        return;
    }

    uint8_t want;
    if (s_ota_failed) {
        want = 3;
    } else if (ota_in_progress()) {
        want = 4;
    } else if (wifi_connected()) {
        want = 2;
    } else if ((now_ms() - s_update_enter_at) >= UPDATE_WIFI_TIMEOUT_MS) {
        want = 3;
    } else {
        want = 1;
    }

    if (want == s_update_ui) {
        return;
    }
    s_update_ui = want;

    ui_cancel();
    switch (want) {
    case 1:
        ui_blink("UPDT", 500);                 /* Wi-Fi still coming up */
        break;
    case 2:
        ui_transient("UPDT", 3600000);         /* server listening */
        ESP_LOGI(TAG, "UPDATE ready on http://%s/update", wifi_ip());
        break;
    case 3:
        ui_transient("noFI", 3600000);         /* network never answered */
        break;
    case 4:
    default:
        ui_transient("otA", 3600000);          /* transfer in flight */
        break;
    }
}

static void enter_update_mode(void)
{
    if (s_update_mode) {
        return;
    }
    s_pre_update_mode = s_cfg.mode;
    s_update_mode = true;
    s_mode_intro_stage = 0;
    volume_ramp_disarm();

    dsp_set_master(0, true);
    amp_standby(true);
    s_source_ready = false;
    /* The flash belongs to the update: take Bluetooth down too. */
    bt_mode_sync();
    if (s_radio_ready) {
        radio_stop();
    }
    airplay_stop();
    gpio_set_level(PIN_DSP_WP, 0);

    /* UPDATE mode owns the panel until it is left: nothing to fall back to, and
     * the banner cannot be cancelled by another UI owner. */
    ui_set_base("");
    ui_cancel();

    s_ota_failed = false;
    s_update_ui = 0;
    s_update_enter_at = now_ms();

    wifi_start();
    if (ota_start() != ESP_OK) {
        ESP_LOGE(TAG, "OTA server failed to start");
        s_ota_failed = true;
        update_ui_tick();       /* shows noFI immediately */
        return;
    }
    update_ui_tick();           /* starts the UPDT blink while Wi-Fi connects */
    ESP_LOGI(TAG, "update mode: POST the image to http://%s/update", wifi_ip());
}

static void exit_update_mode(void)
{
    if (ota_in_progress()) {
        ESP_LOGW(TAG, "transfer in flight - staying in update mode");
        return;
    }

    ota_stop();
    s_update_mode = false;
    s_update_ui = 0;
    s_ota_failed = false;
    gpio_set_level(PIN_DSP_WP, 1);

    s_cfg.mode = s_pre_update_mode;

    /* Leaving UPDATE while off must not start a source: apply_source_path()
     * would bring a network source (or Bluetooth) up on a unit that is still
     * in standby. */
    if (!s_cfg.powered) {
        s_source_ready = false;
        bt_mode_sync();
        amp_standby(true);
        display_clear();
        return;
    }

    apply_source_path();
    apply_sound_mode();
    apply_master_now();
    s_source_ready = source_audio_ready();
    amp_standby(false);
    update_base();
    ui_cancel();
    ESP_LOGI(TAG, "update mode exited -> %s", mode_label(s_cfg.mode));
}

/* --- serial CLI hooks ------------------------------------------------------ */

static void cli_on_rename(const char *name)
{
    strncpy(s_cfg.bt_name, name, sizeof(s_cfg.bt_name) - 1);
    s_cfg.bt_name[sizeof(s_cfg.bt_name) - 1] = '\0';
    bt_audio_set_name(s_cfg.bt_name);
    mark_dirty();
}

static void cli_on_forget(void)
{
    /* The Bluetooth stack only runs in BT mode now; removing a link key needs
     * it up. Refusing is honest: clearing have_peer while the bond survives
     * would just leave a phone that re-pairs on its own. */
    if (!bt_audio_stack_up()) {
        printf("Bluetooth is off; select BT mode (and power on) to forget the peer\n");
        return;
    }
    if (!s_cfg.have_peer) {
        printf("no remembered peer\n");
        return;
    }
    bt_audio_forget_peer(s_cfg.peer_bda);
    s_cfg.have_peer = false;
    memset(s_cfg.peer_bda, 0, sizeof(s_cfg.peer_bda));
    mark_dirty();
}

static void cli_on_info(void)
{
    printf("name: %s\n", s_cfg.bt_name);
    printf("uptime: %lu s  heap: %u internal, %u psram\n",
           (unsigned long)(now_ms() / 1000),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    printf("bt: conn=%d stream=%d codec=%s rate=%lu peer=%02x:%02x:%02x:%02x:%02x:%02x retries=%u\n",
           (int)bt_audio_is_connected(), (int)bt_audio_is_streaming(), bt_audio_codec_name(),
           (unsigned long)audio_i2s_get_rate(), s_cfg.peer_bda[0], s_cfg.peer_bda[1],
           s_cfg.peer_bda[2], s_cfg.peer_bda[3], s_cfg.peer_bda[4], s_cfg.peer_bda[5],
           s_bt_retries);
    printf("mode: %u vol=%u/%u/%u/%u muted=%d snd=%s powered=%d\n",
           s_cfg.mode, s_cfg.vol_bt, s_cfg.vol_aux, s_cfg.vol_radio, s_cfg.vol_airplay,
           (int)s_muted, dsp_sound_mode_name(s_cfg.sound_mode), (int)s_cfg.powered);
    printf("radio: state=%d stn=%s %s rate=%lu title=\"%s\" wifi=%s ip=%s\n",
           (int)radio_state(), radio_station_code(radio_station()),
           radio_station_info(radio_station()), (unsigned long)radio_rate(), radio_title(),
           wifi_connected() ? "up" : "down", wifi_ip());
    printf("airplay: state=%s client=%d frames=%" PRIu32 " errors=%" PRIu32 " rate=%" PRIu32
           " title=\"%s\"\n",
           airplay_state_name(airplay_state()), (int)airplay_connected(), airplay_frames(),
           airplay_errors(), airplay_rate(), airplay_title());
    printf("dsp: %s  update: %s (%s)\n", dsp_ok() ? "ok" : "FAIL",
           s_update_mode ? "on" : "off", ota_status());
}

/* --- web API hooks --------------------------------------------------------- */

#if CONFIG_BRAVA_WEB_API

/* Called from webapi_poll() on the main task, so everything below may touch the
 * settings, the DSP, the panel and the source modules exactly like a key press
 * would. The HTTP handlers themselves never call these directly. */

/** API name for the current source ("RADIO", not the panel's "ARPL"). */
static const char *web_mode_name(void)
{
    if (s_update_mode) {
        return "UPDATE";
    }
    switch (s_cfg.mode) {
    case BRAVA_MODE_BLUETOOTH: return "BT";
    case BRAVA_MODE_RADIO:     return "RADIO";
    case BRAVA_MODE_AIRPLAY:   return "AIRPLAY";
    case BRAVA_MODE_AUX:       return "AUX";
    default:                   return "UNKNOWN";
    }
}

static void web_status(webapi_status_t *out)
{
    memset(out, 0, sizeof(*out));
    snprintf(out->mode, sizeof(out->mode), "%s", web_mode_name());
    snprintf(out->station, sizeof(out->station), "%s", radio_station_code(radio_station()));
    out->volume = *master_volume();
    out->muted = s_muted;
    out->powered = s_cfg.powered;
    snprintf(out->sound_mode, sizeof(out->sound_mode), "%s",
             dsp_sound_mode_code(s_cfg.sound_mode));
    out->bt_connected = bt_audio_is_connected();
    out->wifi_rssi = wifi_rssi();
    out->uptime_s = now_ms() / 1000u;
    out->heap = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
}

/**
 * Absolute volume set. Mirrors the volume keys: clamped, marked dirty, and it
 * unmutes (a volume command that stays silent because of a mute the caller
 * cannot see is worse than an unrequested unmute).
 */
static int web_set_volume(int step)
{
    if (step < BRAVA_MIN_VOLUME) {
        step = BRAVA_MIN_VOLUME;
    }
    if (step > BRAVA_MAX_VOLUME) {
        step = BRAVA_MAX_VOLUME;
    }

    uint8_t *vol = master_volume();
    if ((uint8_t)step != *vol) {
        *vol = (uint8_t)step;
        mark_dirty();
    }
    s_muted = false;
    apply_master_now();
    update_base();
    show_volume_db(*vol);
    ESP_LOGI(TAG, "web: volume %u", *vol);
    return *vol;
}

static int web_adjust_volume(int delta)
{
    return web_set_volume((int)*master_volume() + delta);
}

static int web_set_station(int index)
{
    if (index < 0 || index >= (int)radio_station_count()) {
        return -1;
    }
    if (!s_cfg.powered || s_update_mode || s_cfg.mode != BRAVA_MODE_RADIO) {
        return -1;
    }

    s_scan_active = false;
    s_cfg.station = (uint8_t)index;
    mark_dirty();
    radio_play((uint8_t)index);
    ui_cancel();
    ui_transient(radio_station_code((uint8_t)index), 1200);
    ESP_LOGI(TAG, "web: station %u (%s)", (unsigned)index,
             radio_station_code((uint8_t)index));
    return index;
}

/** Same sequence as the MODE key, minus the key. */
static bool web_set_source(const char *name)
{
    uint8_t mode;
    if (strcasecmp(name, "BT") == 0 || strcasecmp(name, "BLUETOOTH") == 0) {
        mode = BRAVA_MODE_BLUETOOTH;
    } else if (strcasecmp(name, "AUX") == 0) {
        mode = BRAVA_MODE_AUX;
    } else if (strcasecmp(name, "RADIO") == 0) {
        mode = BRAVA_MODE_RADIO;
    } else if (strcasecmp(name, "AIRPLAY") == 0) {
        mode = BRAVA_MODE_AIRPLAY;
    } else {
        return false;
    }

    if (s_update_mode || !s_cfg.powered) {
        return false;
    }
    if (s_cfg.mode == mode) {
        return true;
    }

    channel_reset();
    /* A title queued for the old source must not surface on the new one. */
    s_meta_pending_active = false;
    s_cfg.mode = mode;
    mark_dirty();
    volume_ramp_disarm();
    s_source_ready = false;
    dsp_set_master(0, true);
    s_boot_stage = 0;
    mode_intro_begin();
    ui_scroll(mode_long_label(s_cfg.mode), SCROLL_FAST_MS);
    apply_source_path();
    volume_ramp_arm();
    update_base();
    ESP_LOGI(TAG, "web: source -> %s (vol %u)", mode_long_label(s_cfg.mode),
             *master_volume());
    return true;
}

#endif /* CONFIG_BRAVA_WEB_API */

#if CONFIG_BRAVA_WEB_API_STANDALONE
/**
 * Keep the status-only server in step with the source (Kconfig option, off by
 * default). UPDATE mode owns the server while it runs, so this only starts one
 * for a network source and only when no server is up.
 */
static void web_server_tick(void)
{
    bool want = s_cfg.powered && !s_update_mode && wifi_connected() &&
                (s_cfg.mode == BRAVA_MODE_RADIO || s_cfg.mode == BRAVA_MODE_AIRPLAY);

    if (want && !ota_web_running()) {
        static uint32_t retry_at = 0;
        if ((int32_t)(now_ms() - retry_at) < 0) {
            return;
        }
        retry_at = now_ms() + 10000;   /* do not spin on a busy port */
        if (ota_web_start() == ESP_OK) {
            ESP_LOGI(TAG, "status API on http://%s/", wifi_ip());
        }
    } else if (!want && ota_web_running()) {
        ota_web_stop();
    }
}
#else
static void web_server_tick(void)
{
}
#endif

/* --- IR -------------------------------------------------------------------- */

static void on_ir(uint8_t address, uint8_t command, bool repeat)
{
    if (address != REMOTE_ADDRESS) {
        ESP_LOGD(TAG, "IR ignored: remote 0x%02x key 0x%02x", address, command);
        return;
    }

    /* One line per key press (not per repeat): if a foreign remote ever gets
     * through, its codes show up here. */
    if (!repeat) {
        ESP_LOGI(TAG, "IR key 0x%02x", command);
    }

    /* Any key wakes a sleeping panel; the main loop does the actual wake, since
     * this callback runs on the IR task. */
    atomic_store(&s_ir_activity, true);

    uint32_t now = now_ms();
    if (now - s_last_ir_ms < IR_DEBOUNCE_MS) {
        return;
    }
    s_last_ir_ms = now;

    /* A user key ends a running display ramp at its target instead of letting
     * the ramp repaint over the key's own feedback. */
    if (!repeat && volume_ramp_active()) {
        apply_master_now();
    }

    switch (command) {
    case IR_CMD_POWER:
        /* Not acted on here: a tap toggles power, a hold (>2 s) cycles the sleep
         * timer, and only the main loop can tell the two apart (see
         * power_key_tick()). Each frame just keeps the press alive. */
        if (repeat) {
            if (atomic_load(&s_power_key_down)) {
                atomic_store(&s_power_key_last_ms, now);
            }
        } else {
            atomic_store(&s_power_key_long_fired, false);
            atomic_store(&s_power_key_press_ms, now);
            atomic_store(&s_power_key_last_ms, now);
            atomic_store(&s_power_key_down, true);
        }
        break;

    case IR_CMD_MUTE:
        if (!repeat) {
            s_muted = !s_muted;
            apply_master_now();
            update_base();
            ui_cancel();
            ESP_LOGI(TAG, "mute %s", s_muted ? "on" : "off");
        }
        break;

    case IR_CMD_VOL_UP_A:
    case IR_CMD_VOL_UP_B:
    case IR_CMD_VOL_DOWN_A:
    case IR_CMD_VOL_DOWN_B: {
        if (!s_cfg.powered) {
            break;
        }
        bool up = (command == IR_CMD_VOL_UP_A || command == IR_CMD_VOL_UP_B);
        int delta = up ? 1 : -1;

        if (s_chan_active) {
            /* Channel mode: the key moves that channel's trim, not the master. */
            uint8_t *trim = &s_cfg.trims[s_chan_index];
            int next = (int)*trim + delta;
            if (next < BRAVA_MIN_VOLUME) {
                next = BRAVA_MIN_VOLUME;
            }
            if (next > BRAVA_MAX_VOLUME) {
                next = BRAVA_MAX_VOLUME;
            }
            if (next != (int)*trim) {
                *trim = (uint8_t)next;
                mark_dirty();
                dsp_write_gain(k_chan_regs[s_chan_index], next);
            }
            s_chan_last_ms = now_ms();
            show_volume_db(next);
            break;
        }

        uint8_t *vol = master_volume();
        if (s_muted) {
            s_muted = false;
        }
        int next = (int)*vol + delta;
        if (next < BRAVA_MIN_VOLUME) {
            next = BRAVA_MIN_VOLUME;
        }
        if (next > BRAVA_MAX_VOLUME) {
            next = BRAVA_MAX_VOLUME;
        }
        if (next != (int)*vol) {
            *vol = (uint8_t)next;
            mark_dirty();
        }
        apply_master_now();
        update_base();
        show_volume_db(*vol);
        break;
    }

    case IR_CMD_MODE_SWITCH:
        if (!repeat && s_cfg.powered) {
            channel_reset();
            /* A title queued for the old source must not surface on the new one. */
            s_meta_pending_active = false;
            /* BT -> RADIO -> AIRPLAY -> AUX -> BT. */
            if (s_cfg.mode == BRAVA_MODE_BLUETOOTH) {
                s_cfg.mode = BRAVA_MODE_RADIO;
            } else if (s_cfg.mode == BRAVA_MODE_RADIO) {
                s_cfg.mode = BRAVA_MODE_AIRPLAY;
            } else if (s_cfg.mode == BRAVA_MODE_AIRPLAY) {
                s_cfg.mode = BRAVA_MODE_AUX;
            } else {
                s_cfg.mode = BRAVA_MODE_BLUETOOTH;
            }
            mark_dirty();
            /* Mute at once: the new source's level is only written after its
             * display ramp, never while the old stream is still draining. */
            volume_ramp_disarm();
            s_source_ready = false;
            dsp_set_master(0, true);
            /* The intro owns the panel until the full name and short code have
             * been shown; source ticks are gated while it runs. Start the
             * scroll before apply_source_path(), which can block for a moment
             * (Bluetooth teardown), so the intro cannot advance early. */
            s_boot_stage = 0;
            mode_intro_begin();
            ui_scroll(mode_long_label(s_cfg.mode), SCROLL_FAST_MS);
            apply_source_path();
            volume_ramp_arm();
            update_base();
            ESP_LOGI(TAG, "source -> %s (vol %u)", mode_long_label(s_cfg.mode),
                     *master_volume());
        }
        break;

    case IR_CMD_SOUND_MODE:
        if (!repeat && s_cfg.powered) {
            s_cfg.sound_mode = (uint8_t)((s_cfg.sound_mode + 1) % BRAVA_NUM_SOUND_MODES);
            mark_dirty();
            apply_sound_mode();
            ui_scroll(dsp_sound_mode_name(s_cfg.sound_mode), SCROLL_FAST_MS);
            ESP_LOGI(TAG, "sound mode -> %s (mux %u)", dsp_sound_mode_name(s_cfg.sound_mode),
                     dsp_sound_mode_mux(s_cfg.sound_mode));
        }
        break;

    case IR_CMD_BRIGHTNESS:
        if (!repeat) {
            s_cfg.brightness = (uint8_t)((s_cfg.brightness + 1) % 8);
            display_set_brightness(s_cfg.brightness);
            mark_dirty();
            char buf[8];
            snprintf(buf, sizeof(buf), "br%u", s_cfg.brightness);
            ui_transient(buf, 1000);
            ESP_LOGI(TAG, "brightness %u", s_cfg.brightness);
        }
        break;

    case IR_CMD_PLAY_PAUSE:
        if (!repeat) {
            if (s_cfg.mode == BRAVA_MODE_RADIO) {
                radio_info_banner();
            } else if (s_cfg.mode == BRAVA_MODE_AIRPLAY) {
                /* RAOP has no remote transport channel (that is DACP, which is
                 * out of scope); the key shows what is playing instead. */
                const char *title = airplay_title();
                if (title[0] != '\0') {
                    ui_scroll(title, SCROLL_TITLE_MS);
                } else {
                    ui_transient(airplay_state() == AIRPLAY_PLAYING ? "PLAY" : "ARPL", 900);
                }
            } else if (s_cfg.mode == BRAVA_MODE_BLUETOOTH) {
                bool was_streaming = bt_audio_is_streaming();
                bt_audio_transport(BT_TRANSPORT_TOGGLE);
                ui_transient(was_streaming ? "PAUS" : "PLAY", 900);
            }
        }
        break;

    case IR_CMD_NEXT:
    case IR_CMD_PREV: {
        int delta = (command == IR_CMD_NEXT) ? 1 : -1;
        if (s_cfg.mode == BRAVA_MODE_RADIO) {
            /* Tap and hold differ: each step only previews the code, and the
             * stream opens once the key has been quiet for 0.7 s. */
            radio_scan_step(delta);
        } else if (!repeat && s_cfg.mode == BRAVA_MODE_BLUETOOTH) {
            bt_audio_transport(delta > 0 ? BT_TRANSPORT_NEXT : BT_TRANSPORT_PREV);
            ui_transient(delta > 0 ? "NEXT" : "PREV", 900);
        }
        break;
    }

    case IR_CMD_CHANNEL_MODE:
        if (!repeat && s_cfg.powered) {
            channel_advance();
        }
        break;

    case IR_CMD_UPDATE:
        if (!repeat) {
            if (s_update_mode) {
                exit_update_mode();
                break;
            }
            uint32_t press = now_ms();
            if (s_update_armed && (press - s_update_armed_at) <= UPDATE_CONFIRM_MS) {
                s_update_armed = false;
                enter_update_mode();
            } else {
                s_update_armed = true;
                s_update_armed_at = press;
                ui_transient("CONF", UPDATE_CONFIRM_MS);
                ESP_LOGI(TAG, "update armed: press UPDATE again within 2.5 s");
            }
        }
        break;

    default:
        ESP_LOGD(TAG, "unmapped IR command 0x%02X", command);
        break;
    }
}

/* --- Bluetooth callbacks (run on the BT task: no I2C, no display) ---------- */

static void on_bt_conn(bool connected, const uint8_t bda[6])
{
    s_bt_connected = connected;
    if (connected && bda != NULL) {
        memcpy(s_bt_peer, bda, sizeof(s_bt_peer));
    }
    atomic_store(&s_bt_state_dirty, true);
}

static void on_bt_rate(uint32_t rate)
{
    ESP_LOGI(TAG, "stream rate %" PRIu32 " Hz", rate);
}

static void on_bt_title(const char *title)
{
    if (title == NULL || title[0] == '\0') {
        return;
    }
    portENTER_CRITICAL(&s_bt_title_lock);
    strncpy(s_bt_title, title, sizeof(s_bt_title) - 1);
    s_bt_title[sizeof(s_bt_title) - 1] = '\0';
    portEXIT_CRITICAL(&s_bt_title_lock);
    atomic_store(&s_bt_title_new, true);
}

/* --- Bluetooth housekeeping ------------------------------------------------ */

static void bt_state_tick(void)
{
    /* Let the source-switch intro and the volume ramp finish before the BT
     * banner/inactivity machinery takes the panel; connection events are
     * processed afterwards. */
    if (mode_intro_active() || volume_ramp_active()) {
        return;
    }

    uint32_t now = now_ms();

    if (atomic_exchange(&s_bt_state_dirty, false)) {
        /* Connecting or dropping is activity: wake the panel so the banner or
         * the blinking BT label is actually visible. */
        panel_activity();
        if (s_bt_connected) {
            s_bt_ever = true;
            s_bt_retries = 0;
            /* The idle countdown starts at the connection, not before it. */
            s_bt_paused_at = now;

            if (!s_cfg.have_peer || memcmp(s_cfg.peer_bda, s_bt_peer, sizeof(s_bt_peer)) != 0) {
                memcpy(s_cfg.peer_bda, s_bt_peer, sizeof(s_cfg.peer_bda));
                s_cfg.have_peer = true;
                mark_dirty();
                ESP_LOGI(TAG, "remembered peer %02x:%02x:%02x:%02x:%02x:%02x",
                         s_bt_peer[0], s_bt_peer[1], s_bt_peer[2], s_bt_peer[3],
                         s_bt_peer[4], s_bt_peer[5]);
            }
            if (s_cfg.mode == BRAVA_MODE_BLUETOOTH && s_cfg.powered) {
                /* CONNECT -> device name -> codec, as the sketch did.
                 * The old name is cleared by the Bluetooth task (name_cb(NULL))
                 * before it asks for the new one, so this must not touch it: doing
                 * it here raced the callback and threw the name away. */
                s_bt_stage = 1;
                s_bt_connect_at = now;
                ui_cancel();
                update_base();
                ui_scroll("CONNECT", SCROLL_FAST_MS);
            }
        } else {
            s_bt_disconnected_at = now;
            s_bt_next_retry = now + RECONNECT_FIRST_DELAY;
            s_bt_stage = 0;
            if (s_cfg.mode == BRAVA_MODE_BLUETOOTH && s_cfg.powered) {
                ui_blink("BT", 800);
            }
        }
    }

    if (!s_cfg.powered || s_update_mode) {
        return;
    }

    if (bt_audio_is_streaming()) {
        s_bt_paused_at = now;
    }

    if (s_cfg.mode != BRAVA_MODE_BLUETOOTH) {
        /* Not in Bluetooth: the idle clocks must not run, or coming back after a
         * while would power the unit off the instant BT is selected. */
        s_bt_session_ms = 0;
        s_bt_disconnected_at = 0;
        return;
    }

    /* First tick in Bluetooth mode: the clocks start here, from a clean slate. */
    if (s_bt_session_ms == 0) {
        s_bt_session_ms = now;
        s_bt_disconnected_at = now;
        s_bt_paused_at = now;
        s_bt_retries = 0;
        s_bt_next_retry = now + RECONNECT_FIRST_DELAY;
        ESP_LOGI(TAG, "BT session started");
    }

    if (bt_audio_is_connected()) {
        if (!bt_audio_is_streaming() && (now - s_bt_paused_at) >= BT_TIMEOUT_PAUSED) {
            ESP_LOGI(TAG, "BT timeout (idle) - powering off");
            set_power(false);
        }
        return;
    }

    /* Reconnect to the phone we were last attached to. */
    if (s_cfg.have_peer && s_bt_retries < RECONNECT_MAX_ATTEMPTS &&
        (int32_t)(now - s_bt_next_retry) >= 0) {
        s_bt_retries++;
        s_bt_next_retry = now + RECONNECT_INTERVAL;
        bt_audio_connect(s_cfg.peer_bda);
    }

    /* Inactivity timeouts, as the sketch had them - measured from the BT session,
     * never from boot. */
    if (!s_bt_ever) {
        if ((now - s_bt_session_ms) >= BT_TIMEOUT_NEVER_CONNECTED) {
            ESP_LOGI(TAG, "BT timeout (never connected) - powering off");
            set_power(false);
        }
    } else if (s_bt_disconnected_at != 0 &&
               (now - s_bt_disconnected_at) >= BT_TIMEOUT_DISCONNECTED) {
        ESP_LOGI(TAG, "BT timeout (disconnected) - powering off");
        set_power(false);
    }
}

/* --- display sleep ---------------------------------------------------------- */

/* The sketch's rule set: blank the panel after 5 s without activity, but never
 * while a banner or prompt owns it, never while nothing is playing (muted,
 * Bluetooth not connected, or radio not streaming), and never in UPDATE mode.
 * Any key, a connection, a station change or a new title wakes it; radio titles
 * are rate-limited, because a busy station would otherwise keep it awake. */
#define DISPLAY_SLEEP_TIMEOUT_MS 5000

/** Record activity and wake the panel if it was asleep. Main-loop context. */
static void panel_activity(void)
{
    s_activity_ms = now_ms();
    if (s_display_sleep) {
        s_display_sleep = false;
        /* Refresh the idle text, but never cancel an effect: a key that woke the
         * panel may already have started its volume animation on the IR task. */
        update_base();
        if (!ui_busy()) {
            ui_cancel();
        }
        ESP_LOGI(TAG, "display wake");
    }
}

static void display_sleep_tick(void)
{
    uint32_t now = now_ms();

    if (atomic_exchange(&s_ir_activity, false)) {
        panel_activity();
    }

    if (atomic_exchange(&s_title_activity, false)) {
        if (!s_display_sleep) {
            s_activity_ms = now;
        } else if (s_cfg.mode != BRAVA_MODE_RADIO || s_title_wake_ms == 0 ||
                   (now - s_title_wake_ms) >= RADIO_TITLE_WAKE_MIN_MS) {
            if (s_cfg.mode == BRAVA_MODE_RADIO) {
                s_title_wake_ms = now;
            }
            s_display_sleep = false;
            /* The wake has to count as activity, or the timeout check below
             * puts the panel straight back to sleep before the title's 2 s
             * delay elapses - which is why titles only ever appeared on an
             * already-awake panel. */
            s_activity_ms = now;
            ui_cancel();
            update_base();
            ESP_LOGI(TAG, "display wake (title)");
        }
    }

    if (!s_cfg.powered || s_update_mode || s_display_sleep) {
        return;
    }
    if (ui_busy() || s_chan_active || s_muted || mode_intro_active() ||
        s_boot_stage != 0 || s_vol_ramp_pending || s_vol_ramp_active) {
        return;                       /* an effect owns the panel, or nothing plays */
    }
    if (s_cfg.mode == BRAVA_MODE_BLUETOOTH && !bt_audio_is_connected()) {
        return;
    }
    if (s_cfg.mode == BRAVA_MODE_RADIO && radio_state() != RADIO_STREAMING) {
        return;
    }
    /* AirPlay: keep the panel awake while an important status is showing, but
     * let it sleep once the receiver is merely ready or playing (as BT and the
     * radio do). */
    if (s_cfg.mode == BRAVA_MODE_AIRPLAY &&
        (airplay_state() == AIRPLAY_STARTING || airplay_state() == AIRPLAY_CONNECTING ||
         airplay_state() == AIRPLAY_NO_WIFI || airplay_state() == AIRPLAY_ERROR)) {
        return;
    }
    if ((now - s_activity_ms) < DISPLAY_SLEEP_TIMEOUT_MS) {
        return;
    }

    s_display_sleep = true;
    ui_cancel();
    ui_set_base("");
    display_clear();
    ESP_LOGI(TAG, "display sleep");
}

/* --- boot ------------------------------------------------------------------ */

void app_main(void)
{
    ESP_LOGI(TAG, "BRAVA HiFi - ESP32-S31 port, ESP-IDF %s", esp_get_idf_version());

    ESP_ERROR_CHECK(settings_init(&s_cfg));



    /* Amplifier standby first: it must stay off until the DSP is restored. */
    gpio_config_t amp = {
        .pin_bit_mask = 1ULL << PIN_AMP_STANDBY,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&amp));
    amp_standby(true);

    ESP_ERROR_CHECK(display_init());
    if (!display_present()) {
        ESP_LOGW(TAG, "running headless: no HT16K33 answered");
    }
    display_set_brightness(s_cfg.brightness);

    ESP_ERROR_CHECK(audio_i2s_init(44100));
    ESP_ERROR_CHECK(dsp_init());
    if (dsp_ok()) {
        /* No source exists yet: restore the routing with the master muted. The
         * first power-on/source selection pushes the real value. */
        dsp_restore(*master_volume(), true, s_cfg.sound_mode, s_cfg.trims);
    } else {
        ESP_LOGE(TAG, "DSP absent: volume keys will not reach the amplifier");
    }

    ESP_ERROR_CHECK(ir_nec_start(on_ir));

    bt_audio_register_conn_cb(on_bt_conn);
    bt_audio_register_rate_cb(on_bt_rate);
    bt_audio_set_title_cb(on_bt_title);
    bt_audio_set_peer_name_cb(on_peer_name);
    /* The Bluetooth stack is started by apply_source_path()/set_power(): it only
     * runs while Bluetooth is the selected source and the unit is powered. */

    update_base();

    if (s_cfg.powered) {
        set_power(true);
    } else {
        display_clear();
        s_standby_scroll_at = now_ms();   /* first marquee 10 s after boot */
    }

    static const cli_hooks_t hooks = {
        .bt_name = s_cfg.bt_name,
        .bt_name_len = BRAVA_BT_NAME_MAX,
        .on_rename = cli_on_rename,
        .on_forget = cli_on_forget,
        .on_info = cli_on_info,
    };
    cli_start(&hooks);

#if CONFIG_BRAVA_WEB_API
    static const webapi_hooks_t web_hooks = {
        .status = web_status,
        .set_volume = web_set_volume,
        .adjust_volume = web_adjust_volume,
        .set_station = web_set_station,
        .set_source = web_set_source,
    };
    esp_err_t web_err = webapi_init(&web_hooks);
    if (web_err != ESP_OK) {
        ESP_LOGW(TAG, "web API unavailable: %s", esp_err_to_name(web_err));
    }
#endif

    esp_task_wdt_config_t wdt_cfg = {
        .timeout_ms = 10000,
        .idle_core_mask = 0,
        .trigger_panic = true,
    };
    esp_err_t wdt_err = esp_task_wdt_reconfigure(&wdt_cfg);
    if (wdt_err != ESP_OK) {
        wdt_err = esp_task_wdt_init(&wdt_cfg);
    }
    if (wdt_err == ESP_OK) {
        esp_task_wdt_add(NULL);
    } else {
        ESP_LOGW(TAG, "watchdog not configured: %s", esp_err_to_name(wdt_err));
    }

    uint32_t ticks = 0;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_task_wdt_reset();
        uint32_t now = now_ms();
        /* One increment here, at the top: both 100-tick jobs below then read the
         * same value. Incrementing at the bottom made the DSP-recovery check see
         * tick N and the heartbeat see N+1, so they never fired together. */
        ticks++;

        /* Power key resolution and the sleep timer run before the panel ticks:
         * a power transition resets what the panel is allowed to paint. */
        power_key_tick();
        sleep_timer_tick();
        webapi_poll();
        web_server_tick();

        /* Panel: animations first, then the sleep decision (so a waking title is
         * honoured before the metadata tick can drop it), then the state that
         * owns the panel. */
        ui_tick();
        mode_intro_tick();
        display_sleep_tick();
        bt_banner_tick();
        update_ui_tick();
        metadata_tick();

        if (!s_update_mode && s_boot_stage == 1 && !ui_busy()) {
            s_boot_stage = 2;
            ui_scroll(mode_label(s_cfg.mode), SCROLL_FAST_MS);
        } else if (!s_update_mode && s_boot_stage == 2 && !ui_busy()) {
            /* The sketch announced the active sound mode during boot. */
            s_boot_stage = 3;
            ui_scroll(dsp_sound_mode_name(s_cfg.sound_mode), SCROLL_FAST_MS);
        } else if (!s_update_mode && s_boot_stage == 3 && !ui_busy()) {
            s_boot_stage = 0;
            update_base();
            ui_cancel();
        }

        if (s_power_off_pending && !ui_busy()) {
            s_power_off_pending = false;
            display_clear();
            /* Start the standby clock once BYE has finished. */
            s_standby_scroll_at = now_ms();
        }

        /* Standby marquee: while off, crawl "STANDBY" across the panel every
         * 10 s, which also wakes a slept display - as the sketch did. */
        if (!s_cfg.powered && !s_update_mode && !s_power_off_pending &&
            !ui_busy() && (now - s_standby_scroll_at) >= STANDBY_SCROLL_INTERVAL_MS) {
            s_standby_scroll_at = now;
            ui_scroll("STANDBY", SCROLL_STANDBY_MS);
        }

        /* Error states outrank everything else on the panel. */
        if (!s_update_mode && !dsp_ok() && !ui_busy()) {
            ui_blink("i2c", 600);
        }

        radio_ui_tick();
        airplay_ui_tick();        radio_scan_tick();
        channel_tick();
        bt_state_tick();
        source_mute_tick();
        volume_ramp_tick();

        /* I2S starvation: blink "buff" for two seconds. Only when the panel is
         * free - a banner or a volume animation matters more, and the flag stays
         * pending until it can be shown. */
        if (audio_i2s_underrun_alarm() && s_cfg.powered && !s_update_mode && !ui_busy()) {
            audio_i2s_clear_underrun_alarm();
            s_buff_blink_until = now + BUFF_BLINK_MS;
            ui_blink("buff", BUFF_BLINK_FRAME_MS);
            ESP_LOGW(TAG, "I2S underruns (%" PRIu32 " short writes) - showing buff",
                     audio_i2s_short_writes());
        }
        if (s_buff_blink_until != 0 && (int32_t)(now - s_buff_blink_until) >= 0) {
            s_buff_blink_until = 0;
            ui_cancel();
        }

        if (atomic_exchange(&s_bt_title_new, false)) {
            if (s_cfg.mode == BRAVA_MODE_BLUETOOTH && s_cfg.powered) {
                /* Copy under the lock: metadata_schedule() only reads the text,
                 * but the Bluetooth task may be writing the next title. */
                char title[sizeof(s_bt_title)];
                portENTER_CRITICAL(&s_bt_title_lock);
                memcpy(title, s_bt_title, sizeof(title));
                portEXIT_CRITICAL(&s_bt_title_lock);
                metadata_schedule(title);
            }
        }

        if (s_settings_dirty && (now - s_settings_dirty_at) >= SETTINGS_DEBOUNCE_MS) {
            s_settings_dirty = false;
            settings_save_if_changed(&s_cfg);
        }

        if (ticks % 100 == 0 && !s_update_mode && !dsp_ok()) {
            ESP_LOGW(TAG, "DSP absent - resetting the I2C bus");
            if (dsp_recover()) {
                dsp_restore(*master_volume(), master_should_mute(), s_cfg.sound_mode,
                            s_cfg.trims);
                ui_cancel();
            }
        }

        if (ticks % 100 == 0) {
            /* Snapshot the Bluetooth title: the log must not read a string the
             * Bluetooth task is halfway through replacing. */
            char bt_title_log[sizeof(s_bt_title)];
            portENTER_CRITICAL(&s_bt_title_lock);
            memcpy(bt_title_log, s_bt_title, sizeof(bt_title_log));
            portEXIT_CRITICAL(&s_bt_title_lock);
            ESP_LOGI(TAG, "state: conn=%d stream=%d codec=%s rate=%" PRIu32
                     " mode=%u vol=%u snd=%s muted=%d ir=%" PRIu32 " dsp=%d"
                     " radio=%d stn=%s stage=%d frames=%" PRIu32 " errs=%" PRIu32
                     " ap=%d aframes=%" PRIu32 " ashort=%" PRIu32
                     " rtitle=\"%s\" btitle=\"%s\" heap=%u",
                     (int)bt_audio_is_connected(), (int)bt_audio_is_streaming(),
                     bt_audio_codec_name(), audio_i2s_get_rate(), s_cfg.mode,
                     *master_volume(), dsp_sound_mode_name(s_cfg.sound_mode), (int)s_muted,
                     ir_nec_frame_count(), (int)dsp_ok(), (int)radio_state(),
                     s_cfg.mode == BRAVA_MODE_RADIO ? radio_station_code(radio_station()) : "-",
                     radio_stage(), radio_frames(), radio_decode_errors(),
                     (int)airplay_state(), airplay_frames(), airplay_errors(),
                     audio_i2s_short_writes(), radio_title(), bt_title_log,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        }
    }
}
