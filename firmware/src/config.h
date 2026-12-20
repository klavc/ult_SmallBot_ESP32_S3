#pragma once

#include <Arduino.h>
#include <IPAddress.h>

// ===== Внешний модуль W5500 (SPI) =====
constexpr int ETH_SPI_SCK  = 12;
constexpr int ETH_SPI_MISO = 13;
constexpr int ETH_SPI_MOSI = 11;
constexpr int ETH_PHY_CS   = 10;
constexpr int ETH_PHY_IRQ  = 14;  // -1 если INT не подключён
constexpr int ETH_PHY_RST  = 9;   // -1 если RST подтянут к 3.3V
constexpr uint8_t ETH_PHY_ADDR = 1;

// ===== Расширители SX1509 (I2C) =====
constexpr int I2C_SDA_PIN = 4;
constexpr int I2C_SCL_PIN = 5;
constexpr uint32_t I2C_FREQ_HZ = 100000;
constexpr uint8_t SX1509_ADDR[4] = {0x3E, 0x3F, 0x70, 0x71};

// ===== Шина RS-485 (MAX485) =====
constexpr int RS485_RX_PIN = 18;
constexpr int RS485_TX_PIN = 17;
constexpr int RS485_DE_PIN = 6;
constexpr uint32_t RS485_BAUD = 115200;

// ===== Сеть и порты =====
constexpr const char *HOSTNAME = "pultESP32S3";
inline const IPAddress ETH_IP(192, 168, 0, 101);
inline const IPAddress ETH_GW(192, 168, 0, 1);
inline const IPAddress ETH_MASK(255, 255, 255, 0);
constexpr uint16_t HTTP_PORT = 80;
constexpr uint16_t TCP_PORT  = 8888;

// ===== Тайминги, память и пути SPIFFS =====
constexpr int ALL_PINS_COUNT = 64;
constexpr uint32_t MUTEX_TIMEOUT_MS = 3000;
constexpr uint32_t OTA_BOOT_WAIT_MS = 5000;
constexpr uint32_t WS_CLEANUP_INTERVAL_MS = 10000;
constexpr size_t JSON_CAPACITY = 20000;
constexpr const char *SAVED_STATE_PATH = "/saved_state.json";
constexpr const char *CONFIG_PATH = "/configuration.json";
