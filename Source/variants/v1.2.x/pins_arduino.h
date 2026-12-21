#pragma once

#include <stdint.h>

#define NEOPIXEL_GPIO 1
#define ESP32_EN_GPIO 0
#define HEAD_SWITCH_GPIO 45

#define I2C_SDA 42
#define I2C_SCL 44
#define I2C_IRQ_IP5306 43
#define I2C_IRQ_GYRO 2
#define SDA I2C_SDA
#define SCL I2C_SCL
#define IRQ I2C_IRQ

#define DIN_GPIO 39
#define BCLK_GPIO 40
#define LRCLK_GPIO 41

// SD card
#define SDMMC_SLOT_CLK 7
#define SDMMC_SLOT_CMD 6
#define SDMMC_SLOT_D0 15
#define SDMMC_SLOT_D1 16
#define SDMMC_SLOT_D2 4
#define SDMMC_SLOT_D3 5

// USB
#define USB_D_PLUS_GPIO 20
#define USB_D_MINUS_GPIO 19

#define PWDN_GPIO_NUM 46 // CAM_PWDN (Pin 16)
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM 10 // CAM_MCLK (Pin 18)

#define SIOD_GPIO_NUM 17 // CAM_SDA (Pin 10)
#define SIOC_GPIO_NUM 18 // CAM_SCL (Pin 11)

#define Y2_GPIO_NUM 21 // CAM_D2 (Pin 23)
#define Y3_GPIO_NUM 48 // CAM_D3 (Pin 25)
#define Y4_GPIO_NUM 38 // CAM_D4 (Pin 31)
#define Y5_GPIO_NUM 47 // CAM_D5 (Pin 24)
#define Y6_GPIO_NUM 14 // CAM_D6 (Pin 22)
#define Y7_GPIO_NUM 12 // CAM_D7 (Pin 20)
#define Y8_GPIO_NUM 11 // CAM_D8 (Pin 19)
#define Y9_GPIO_NUM 9  // CAM_D9 (Pin 17)

#define VSYNC_GPIO_NUM 8 // CAM_VSYNC (Pin 12)
#define HREF_GPIO_NUM 3  // CAM_HREF (Pin 15)
#define PCLK_GPIO_NUM 13 // CAM_PCLK (Pin 21)

// I2C

// Dummy definitions
#define PIN_SPI_SS (-1)
#define PIN_SPI_MOSI (-1)
#define PIN_SPI_MISO (-1)
#define PIN_SPI_SCK (-1)

static const uint8_t SS = PIN_SPI_SS;
static const uint8_t MOSI = PIN_SPI_MOSI;
static const uint8_t MISO = PIN_SPI_MISO;
static const uint8_t SCK = PIN_SPI_SCK;