/**
 * @file brava_pins.h
 * @brief BRAVA HiFi pin map for ESP32-S31-Function-CoreBoard-1.
 *
 * The Arduino build's pin map cannot be reused: the S31 board breaks out only
 * GPIO 0-4, 20-25, 35-49 and 58-61 on header J2, and 20-25 are the SDIO bus
 * shared with the 16 MB flash / 16 MB OPI PSRAM. The board also hard-wires:
 *
 *   GPIO  5-19  Ethernet PHY (RMII + MDC/MDIO + reset + power)
 *   GPIO 50-57  ES8311 codec (I2C/I2S) and the NS4150B PA enable
 *   GPIO 58,59  UART0 console
 *   GPIO 60     RGB LED
 *   GPIO 61     BOOT strap
 *
 * So the whole map below lives in 0-4 / 35-49. Compare with the Arduino map:
 *
 *   function        Arduino ESP32   ESP32-S31 (here)
 *   --------------- --------------- ---------------
 *   DSP I2C SDA           21               2
 *   DSP I2C SCL           22               3
 *   display SDA            4              35
 *   display SCL           16              36
 *   I2S BCLK              27              37
 *   I2S WS                25              38
 *   I2S DOUT              26              39
 *   IR receiver           17              42
 *   amplifier standby     13              43
 *   DSP write-protect     14              44
 */
#pragma once

/* --- DSP / display I2C ------------------------------------------------------ */
/* Two separate controllers are kept, as on the original board: the display bus
 * must keep working while the DSP bus is being recovered (see recoverI2C()). */
#define PIN_DSP_SDA        2
#define PIN_DSP_SCL        3
#define PIN_DISPLAY_SDA   35
#define PIN_DISPLAY_SCL   36

/* --- I2S to the ADAU1401 ---------------------------------------------------- */
/* ESP32-S31 is I2S master: it drives BCLK/WS and pushes 16-bit stereo PCM, with
 * the sample rate following the A2DP stream (44.1 kHz or 48 kHz). */
#define PIN_I2S_BCLK      37
#define PIN_I2S_WS        38
#define PIN_I2S_DOUT      39

/* --- Discrete control lines ------------------------------------------------- */
#define PIN_IR_RX         42   /* NEC remote, RMT RX channel */
#define PIN_AMP_STANDBY   43   /* power amplifier standby */
#define PIN_DSP_WP        44   /* ADAU1401 write-protect: high at boot */

/* --- I2C slave addresses (unchanged from the Arduino build) ----------------- */
#define DSP_I2C_ADDRESS       0x34   /* ADAU1401, ADDR0/ADDR1 strapped low */
#define HT16K33_I2C_ADDRESS   0x70
