#ifndef ESPNOW_SYNC_H
#define ESPNOW_SYNC_H

#include <Arduino.h>
#include <esp_now.h>
#include <WiFi.h>

// Структура данных от Master (ESP32) к Slave (ESP8266 в крышке)
typedef struct __attribute__((packed)) struct_message_to_slave {
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
    float tempWater;
    float tempHeatsink;
    bool isFanOn;
    bool isMoonlight;
    bool isDayPause;
    bool isLightOn;
    uint8_t brightness[5]; // Яркость 0-100% для 5 каналов (R, B, W1, W2, W3)
    uint8_t wifiChannel;
    uint8_t configuredBrightness[5];
    uint8_t moonBrightness[5];
    uint8_t lightOnHour;
    uint8_t lightOnMinute;
    uint8_t lightOffHour;
    uint8_t lightOffMinute;
    uint8_t dayPauseStartHour;
    uint8_t dayPauseStartMinute;
    uint8_t dayPauseEndHour;
    uint8_t dayPauseEndMinute;
    uint8_t sunriseDuration;
    uint8_t feed1Hour;
    uint8_t feed1Minute;
    uint8_t feed2Hour;
    uint8_t feed2Minute;
    uint16_t feedDurationDeciseconds;
    bool moonlightEnabled;
    bool isFeeding;
    uint8_t remoteMenuMode;
    uint8_t remoteMenuItem;
    uint8_t remoteMenuField;
} struct_message_to_slave;

static_assert(sizeof(struct_message_to_slave) == 51,
              "ESP-NOW packet layout must remain compatible with the ESP8266 receiver");

typedef struct __attribute__((packed)) struct_message_from_slave {
    uint8_t command; // 0 - нажата кнопка, 1 - настройка яркости
    uint8_t param1;  // ID кнопки ИЛИ Номер канала (0-4)
    uint8_t param2;  // Тип нажатия ИЛИ Значение яркости (0-100)
} struct_message_from_slave;

enum WaterCalibrationPoint : uint8_t {
    WATER_CALIBRATE_FULL = 1,
    WATER_CALIBRATE_SAFE = 2
};

enum WaterCalibrationResult : uint8_t {
    WATER_CAL_RESULT_UNKNOWN = 0,
    WATER_CAL_RESULT_PENDING = 1,
    WATER_CAL_RESULT_SUCCESS = 2,
    WATER_CAL_RESULT_FAILED = 3,
    WATER_CAL_RESULT_TIMEOUT = 4
};

enum WaterCalibrationFailureReason : uint8_t {
    WATER_CAL_FAILURE_NONE = 0,
    WATER_CAL_FAILURE_SENSOR = 2,
    WATER_CAL_FAILURE_STABILITY = 3,
    WATER_CAL_FAILURE_INVALID_PAIR = 4,
    WATER_CAL_FAILURE_STORAGE = 5
};

static constexpr uint8_t WATER_LEVEL_UNAVAILABLE = 255;
static constexpr uint8_t WATER_LEVEL_SENSOR_UNAVAILABLE = 254;
static constexpr uint8_t WATER_LEVEL_MAX_PERCENT = 200;

struct MonitorWaterLevelStatus {
    uint8_t percent;
    uint16_t distanceMm;
    float temperatureC;
    bool valid;
    bool fresh;
    bool received;
    uint32_t lastUpdateMs;
    uint8_t calibrationPoint;
    uint8_t calibrationResult;
    bool calibrationComplete;
    uint8_t calibrationFailureReason;
    bool temperatureValid;
    float atmosphericPressureHpa;
    bool atmosphericPressureValid;
    uint16_t fullDistanceMm;
    float evaporatedLiters;
    bool evaporatedValid;
};

enum OtaPacketType : uint8_t {
    OTA_START = 0xA0,
    OTA_DATA = 0xA1,
    OTA_END = 0xA2,
    OTA_ABORT = 0xA3,
    OTA_ACK = 0xA4
};

typedef struct __attribute__((packed)) MonitorOtaPacket {
    uint8_t type;
    uint16_t seq;
    uint16_t len;
    uint32_t totalSize;
    uint8_t payload[200];
} MonitorOtaPacket;

extern struct_message_to_slave displayData;

void initESPNOW();
void updateESPNOWChannel();
void sendDataToDisplay();
void processRemoteCommands();
void processMonitorWaterLevelReports();
MonitorWaterLevelStatus getMonitorWaterLevelStatus();
bool requestMonitorWaterCalibration(uint8_t point);
void setMonitorOtaTransferActive(bool active);
bool sendMonitorOtaStart(uint32_t totalSize);
bool sendMonitorOtaData(uint16_t seq, const uint8_t *data, uint16_t len);
bool sendMonitorOtaEnd();

#endif // ESPNOW_SYNC_H