#ifndef _BOARD_CONFIG_H_
#define _BOARD_CONFIG_H_

#include <driver/gpio.h>

#define AUDIO_INPUT_SAMPLE_RATE  24000
#define AUDIO_OUTPUT_SAMPLE_RATE 24000

//音频iis部分
#define AUDIO_I2S_GPIO_MCLK      GPIO_NUM_4  //MCLK
#define AUDIO_I2S_GPIO_BCLK      GPIO_NUM_5  //SCK
#define AUDIO_I2S_GPIO_DIN       GPIO_NUM_6  //DIN
#define AUDIO_I2S_GPIO_WS        GPIO_NUM_7  //LRC
#define AUDIO_I2S_GPIO_DOUT      GPIO_NUM_8  //DOUT
#define AUDIO_CODEC_PA_PIN       GPIO_NUM_1  //PA

//音频iic部分
#define AUDIO_CODEC_I2C_NUM      I2C_NUM_0
#define AUDIO_CODEC_I2C_SCL_PIN  GPIO_NUM_15
#define AUDIO_CODEC_I2C_SDA_PIN  GPIO_NUM_16
#define AUDIO_CODEC_ES8311_ADDR  ES8311_CODEC_DEFAULT_ADDR

//boot引脚
#define BOOT_BUTTON_GPIO GPIO_NUM_0
#define BUILTIN_LED_GPIO GPIO_NUM_42

// External WS2812 RGB LED strip controlled by the AI (3 wires: +5V / DIN / GND).
// Wired from the board's SERIAL/UART port connector:
//   strip +5V -> serial 5V, strip GND -> serial GND, strip DIN -> serial TXD (GPIO43).
// NOTE: GPIO43 is U0TXD (default UART console). Using it for the LED means you lose
// UART log output — flash & monitor over USB-C instead. (Harmless brief blip on the
// LEDs at reset is possible from ROM boot messages.) Do NOT reuse 15/16 (I2C), 42 (status LED).
#define RGB_LAMP_GPIO       GPIO_NUM_43
// Number of LEDs on the strip — set to your strip length.
#define RGB_LAMP_LED_COUNT  8

// Environment monitor (DHT22 + KY-016 style RGB status LED), wired to the
// 4-pin IO expansion port (silkscreen: IO2 / IO3 / IO14 / IO21) with 3.3V and
// GND taken from the I2C port. Do NOT connect that port's IO15/IO16 wires to
// anything — they are the audio codec / touch I2C bus.
#define ENV_DHT_GPIO        GPIO_NUM_21  // DHT22 DATA (4.7k-10k pull-up to 3.3V)
#define ENV_RGB_R_GPIO      GPIO_NUM_2   // RGB LED red
#define ENV_RGB_G_GPIO      GPIO_NUM_3   // RGB LED green
#define ENV_RGB_B_GPIO      GPIO_NUM_14  // RGB LED blue

//屏幕显示部分
#define DISPLAY_BACKLIGHT_PIN GPIO_NUM_45

#define DISPLAY_RST_PIN       GPIO_NUM_NC
#define DISPLAY_SCK_PIN       GPIO_NUM_12
#define DISPLAY_DC_PIN        GPIO_NUM_46
#define DISPLAY_CS_PIN        GPIO_NUM_10
#define DISPLAY_MOSI_PIN      GPIO_NUM_11
#define DISPLAY_MIS0_PIN      GPIO_NUM_13
#define DISPLAY_SPI_SCLK_HZ   (20 * 1000 * 1000)

#define LCD_SPI_HOST          SPI3_HOST

#define LCD_TYPE_ILI9341_SERIAL
#define DISPLAY_WIDTH         320
#define DISPLAY_HEIGHT        240
#define DISPLAY_MIRROR_X      false
#define DISPLAY_MIRROR_Y      false
#define DISPLAY_SWAP_XY       true
#define DISPLAY_INVERT_COLOR  true
#define DISPLAY_RGB_ORDER     LCD_RGB_ELEMENT_ORDER_BGR
#define DISPLAY_OFFSET_X      0
#define DISPLAY_OFFSET_Y      0
#define DISPLAY_BACKLIGHT_OUTPUT_INVERT false
#define DISPLAY_SPI_MODE      0

#endif  // _BOARD_CONFIG_H_
