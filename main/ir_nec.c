/**
 * @file ir_nec.c
 * @brief NEC decode on the v6.1 RMT RX driver.
 *
 * Timing constants and the parse strategy follow Espressif's
 * examples/peripherals/rmt/ir_nec_transceiver, adapted to hand one decoded
 * key event to the application instead of printing.
 */

#include "ir_nec.h"

#include <string.h>

#include "driver/rmt_rx.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "brava_pins.h"

static const char *TAG = "ir_nec";

#define IR_RESOLUTION_HZ           1000000 /* 1 tick = 1 us */
#define NEC_DECODE_MARGIN_US       200
#define NEC_LEADING_0_US           9000
#define NEC_LEADING_1_US           4500
#define NEC_ZERO_0_US              560
#define NEC_ZERO_1_US              560
#define NEC_ONE_0_US               560
#define NEC_ONE_1_US               1690
#define NEC_REPEAT_0_US            9000
#define NEC_REPEAT_1_US            2250
#define IR_MAX_SYMBOLS             64

static rmt_channel_handle_t s_rx = NULL;
static QueueHandle_t s_queue = NULL;
static ir_nec_cb_t s_cb = NULL;
static rmt_symbol_word_t s_symbols[IR_MAX_SYMBOLS];
static uint32_t s_frames = 0;

/* 560 us is the shortest NEC mark, so 1.25 us is safely below it; 12 ms is above
 * the 9 ms leading mark, so a valid frame is never cut short. */
static const rmt_receive_config_t k_rx_conf = {
    .signal_range_min_ns = 1250,
    .signal_range_max_ns = 12000000,
};

/* Last complete frame, so a repeat frame can be reported as "same key held". */
static uint8_t s_last_addr = 0;
static uint8_t s_last_cmd = 0;
static bool s_have_last = false;

/* When the last accepted frame (or repeat) arrived, in ms.
 *
 * A NEC repeat frame carries NO address: it is just the 9 ms/2.25 ms burst. So
 * without a time bound, any other remote in the room that is held down replays
 * whatever key the BRAVA remote pressed last - which is why foreign remotes were
 * able to drive the unit. NEC repeats arrive about every 110 ms, so a repeat is
 * only honoured within this window of the previous accepted one; a foreign
 * remote's hold then goes quiet after at most one frame instead of commanding
 * the unit. */
#define IR_REPEAT_WINDOW_MS 250
static uint32_t s_last_ms = 0;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static inline bool in_range(uint32_t duration, uint32_t spec)
{
    return duration > (spec - NEC_DECODE_MARGIN_US) && duration < (spec + NEC_DECODE_MARGIN_US);
}

static bool is_logic0(const rmt_symbol_word_t *sym)
{
    return in_range(sym->duration0, NEC_ZERO_0_US) && in_range(sym->duration1, NEC_ZERO_1_US);
}

static bool is_logic1(const rmt_symbol_word_t *sym)
{
    return in_range(sym->duration0, NEC_ONE_0_US) && in_range(sym->duration1, NEC_ONE_1_US);
}

/**
 * Decode a full NEC frame. The final stop symbol is sometimes dropped by the
 * receiver, so 33 symbols (leading + 32 bits) is accepted as well as 34.
 */
static bool parse_frame(const rmt_symbol_word_t *syms, size_t count, uint8_t *addr, uint8_t *cmd)
{
    if (count < 33) {
        return false;
    }
    if (!in_range(syms[0].duration0, NEC_LEADING_0_US) ||
        !in_range(syms[0].duration1, NEC_LEADING_1_US)) {
        return false;
    }

    uint8_t bits[32];
    for (int i = 0; i < 32; i++) {
        const rmt_symbol_word_t *sym = &syms[i + 1];
        if (is_logic1(sym)) {
            bits[i] = 1;
        } else if (is_logic0(sym)) {
            bits[i] = 0;
        } else {
            return false;
        }
    }

    /* NEC sends every byte LSB first: addr, ~addr, cmd, ~cmd. */
    uint8_t a = 0, a_inv = 0, c = 0, c_inv = 0;
    for (int i = 0; i < 8; i++) {
        a |= (uint8_t)(bits[i] << i);
        a_inv |= (uint8_t)(bits[8 + i] << i);
        c |= (uint8_t)(bits[16 + i] << i);
        c_inv |= (uint8_t)(bits[24 + i] << i);
    }
    if ((uint8_t)~a != a_inv || (uint8_t)~c != c_inv) {
        return false;
    }

    *addr = a;
    *cmd = c;
    return true;
}

static bool is_repeat(const rmt_symbol_word_t *syms, size_t count)
{
    return count >= 1 && count <= 2 &&
           in_range(syms[0].duration0, NEC_REPEAT_0_US) &&
           in_range(syms[0].duration1, NEC_REPEAT_1_US);
}

static bool rx_done_cb(rmt_channel_handle_t channel, const rmt_rx_done_event_data_t *edata, void *user_data)
{
    BaseType_t woke = pdFALSE;
    QueueHandle_t q = (QueueHandle_t)user_data;
    xQueueSendFromISR(q, edata, &woke);
    return woke == pdTRUE;
}

static void ir_task(void *arg)
{
    (void)arg;
    rmt_rx_done_event_data_t data;

    for (;;) {
        if (xQueueReceive(s_queue, &data, portMAX_DELAY) != pdPASS) {
            continue;
        }

        uint8_t addr = 0, cmd = 0;
        if (parse_frame(data.received_symbols, data.num_symbols, &addr, &cmd)) {
            s_last_addr = addr;
            s_last_cmd = cmd;
            s_have_last = true;
            s_last_ms = now_ms();
            s_frames++;
            if (s_cb != NULL) {
                s_cb(addr, cmd, false);
            }
        } else if (is_repeat(data.received_symbols, data.num_symbols) && s_have_last &&
                   (uint32_t)(now_ms() - s_last_ms) <= IR_REPEAT_WINDOW_MS) {
            s_last_ms = now_ms();
            s_frames++;
            if (s_cb != NULL) {
                s_cb(s_last_addr, s_last_cmd, true);
            }
        } else if (is_repeat(data.received_symbols, data.num_symbols)) {
            /* A repeat with no recent frame of ours behind it: almost certainly
             * another remote being held. Drop it silently. */
            ESP_LOGD(TAG, "ignored repeat with no fresh key");
        } else {
            ESP_LOGD(TAG, "undecodable IR frame (%u symbols)", (unsigned)data.num_symbols);
        }

        /* Re-arm: RMT receives one frame per rmt_receive() call. */
        esp_err_t err = rmt_receive(s_rx, s_symbols, sizeof(s_symbols), &k_rx_conf);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "rmt_receive re-arm failed: %s", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
}

esp_err_t ir_nec_start(ir_nec_cb_t cb)
{
    s_cb = cb;

    rmt_rx_channel_config_t rx_cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = IR_RESOLUTION_HZ,
        .mem_block_symbols = 64,
        .gpio_num = PIN_IR_RX,
    };
    ESP_RETURN_ON_ERROR(rmt_new_rx_channel(&rx_cfg, &s_rx), TAG, "new rx channel");

    s_queue = xQueueCreate(4, sizeof(rmt_rx_done_event_data_t));
    if (s_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }

    rmt_rx_event_callbacks_t cbs = {.on_recv_done = rx_done_cb};
    ESP_RETURN_ON_ERROR(rmt_rx_register_event_callbacks(s_rx, &cbs, s_queue), TAG, "rx callbacks");
    ESP_RETURN_ON_ERROR(rmt_enable(s_rx), TAG, "enable rx");

    rmt_receive_config_t rx_conf = {
        .signal_range_min_ns = 1250,
        .signal_range_max_ns = 12000000,
    };
    ESP_RETURN_ON_ERROR(rmt_receive(s_rx, s_symbols, sizeof(s_symbols), &rx_conf), TAG, "arm receive");
    if (xTaskCreate(ir_task, "ir_nec", 4096, NULL, 10, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "NEC receiver armed on GPIO%d", PIN_IR_RX);
    return ESP_OK;
}

uint32_t ir_nec_frame_count(void)
{
    return s_frames;
}
