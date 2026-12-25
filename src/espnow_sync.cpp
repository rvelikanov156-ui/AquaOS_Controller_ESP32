#include "espnow_sync.h"
#include "lighting.h"
#include "feeder.h"
#include "memory.h"
#include <WiFi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

static uint8_t slaveAddress[6] = {0};
static const uint8_t otaBroadcastAddress[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
static bool displayPeerKnown = false;
static bool displayPeerRegistered = false;
static uint8_t espNowConfiguredChannel = 0;
static uint32_t lastDiscoveryBroadcastMs = 0;

struct_message_to_slave displayData;
struct_message_from_slave incomingCommand;
static QueueHandle_t remoteCommandQueue = nullptr;

struct QueuedRemoteCommand {
    struct_message_from_slave command;
    uint8_t sourceMac[6];
};

struct QueuedWaterLevelReport {
    uint8_t percent;
    uint8_t flags;
    uint16_t distanceMm;
    int16_t temperatureTenthsC;
    uint16_t atmosphericPressureTenthsHpa;
    uint16_t fullDistanceMm;
    uint8_t sourceMac[6];
};

struct __attribute__((packed)) WaterLevelReportPacket {
    uint8_t percent;
    uint8_t flags;
    uint16_t distanceMm;
    int16_t temperatureTenthsC;
    uint16_t atmosphericPressureTenthsHpa;
    uint16_t fullDistanceMm;
};

static_assert(sizeof(WaterLevelReportPacket) == 10,
              "Water level report layout changed");

struct __attribute__((packed)) MonitorCalibrationCommandPacket {
    uint8_t magic;
    uint8_t version;
    uint8_t point;
    uint16_t requestId;
};

static_assert(sizeof(MonitorCalibrationCommandPacket) == 5,
              "Monitor calibration command layout changed");

static constexpr uint8_t MONITOR_CALIBRATION_MAGIC = 0xC7;
static constexpr uint8_t MONITOR_CALIBRATION_VERSION = 1;
static constexpr uint8_t MONITOR_CALIBRATION_ACK_COMMAND = 3;
static constexpr uint8_t WATER_LEVEL_REPORT_CALIBRATED_FLAG = 0x01;

static volatile bool monitorOtaAckReceived = false;
static volatile bool monitorOtaAckSuccess = false;
static volatile uint8_t monitorOtaAckType = 0;
static volatile uint16_t monitorOtaAckSeq = 0;
static volatile bool monitorOtaTransferActive = false;
static QueueHandle_t waterLevelReportQueue = nullptr;

static float getTankLitersPerMm() {
    return (tankWidthCm * tankLengthCm) / 10000.0f;
}

static MonitorWaterLevelStatus monitorWaterLevelStatus = {
    WATER_LEVEL_UNAVAILABLE, 0, 0.0f, false, false, false, 0, 0,
    WATER_CAL_RESULT_UNKNOWN, false, WATER_CAL_FAILURE_NONE, false,
    0.0f, false, 0, 0.0f, false
};
static bool monitorCalibrationPending = false;
static unsigned long monitorCalibrationStartedMs = 0;
static unsigned long monitorCalibrationResultResetMs = 0;
static unsigned long monitorCalibrationNextSendMs = 0;
static uint8_t monitorCalibrationSendCount = 0;
static MonitorCalibrationCommandPacket pendingCalibrationPacket = {};
static uint16_t nextMonitorCalibrationRequestId = 1;
static uint8_t remoteMenuMode = 0;
static uint8_t remoteMenuItem = 0;
static uint8_t remoteMenuField = 0;
static bool remoteMenuDirty = false;

static bool isValidUnicastMac(const uint8_t *mac) {
    if (mac == nullptr || (mac[0] & 0x01) != 0) return false;

    uint8_t nonZero = 0;
    for (uint8_t i = 0; i < 6; i++) nonZero |= mac[i];
    return nonZero != 0;
}

static bool sendMonitorCalibrationPacket() {
    const esp_err_t result = esp_now_send(
        otaBroadcastAddress,
        reinterpret_cast<const uint8_t *>(&pendingCalibrationPacket),
        sizeof(pendingCalibrationPacket));
    if (result != ESP_OK) {
        Serial.printf("Failed to send water calibration command (%d)\n", result);
        return false;
    }
    return true;
}


static bool configureEspNowPeer(const uint8_t *address, uint8_t channel, const char *name) {
    esp_now_peer_info_t peerInfo = {};
    memcpy(peerInfo.peer_addr, address, sizeof(peerInfo.peer_addr));
    peerInfo.ifidx = WiFi.getMode() == WIFI_AP ? WIFI_IF_AP : WIFI_IF_STA;
    peerInfo.channel = channel;
    peerInfo.encrypt = false;

    if (esp_now_is_peer_exist(address)) {
        esp_err_t modifyResult = esp_now_mod_peer(&peerInfo);
        if (modifyResult == ESP_OK) return true;

        Serial.printf("Failed to modify ESP-NOW peer %s (%d); trying to re-add\n",
                      name, modifyResult);
        esp_err_t deleteResult = esp_now_del_peer(address);
        if (deleteResult != ESP_OK && esp_now_is_peer_exist(address)) {
            Serial.printf("Failed to remove ESP-NOW peer %s (%d)\n", name, deleteResult);
            return false;
        }
    }

    esp_err_t addResult = esp_now_add_peer(&peerInfo);
    if (addResult != ESP_OK) {
        Serial.printf("Failed to add ESP-NOW peer %s (%d)\n", name, addResult);
        return false;
    }
    return true;
}

static void loadMonitorPeerAddress() {
    size_t storedLength = preferences.getBytesLength("monMac");
    if (storedLength == 0) return;
    if (storedLength != sizeof(slaveAddress)) {
        Serial.printf("Ignoring invalid saved monitor MAC length: %u\n",
                      static_cast<unsigned>(storedLength));
        return;
    }

    uint8_t storedAddress[sizeof(slaveAddress)];
    size_t readLength = preferences.getBytes("monMac", storedAddress, sizeof(storedAddress));
    if (readLength != sizeof(storedAddress) || !isValidUnicastMac(storedAddress)) {
        Serial.println("Ignoring invalid saved monitor MAC");
        return;
    }

    memcpy(slaveAddress, storedAddress, sizeof(slaveAddress));
    displayPeerKnown = true;
}

static bool registerMonitorPeer(const uint8_t *address) {
    if (!isValidUnicastMac(address)) {
        Serial.println("Ignoring invalid monitor source MAC");
        return false;
    }

    bool addressChanged = !displayPeerKnown ||
        memcmp(slaveAddress, address, sizeof(slaveAddress)) != 0;
    uint8_t previousAddress[sizeof(slaveAddress)];
    bool hadPreviousAddress = displayPeerKnown && addressChanged;
    if (hadPreviousAddress) {
        memcpy(previousAddress, slaveAddress, sizeof(previousAddress));
    }

    uint8_t channel = WiFi.channel();
    if (!configureEspNowPeer(address, channel, "monitor")) return false;

    if (hadPreviousAddress && esp_now_is_peer_exist(previousAddress)) {
        esp_err_t deleteResult = esp_now_del_peer(previousAddress);
        if (deleteResult != ESP_OK) {
            Serial.printf("Failed to remove replaced monitor peer (%d)\n", deleteResult);
        }
    }

    memcpy(slaveAddress, address, sizeof(slaveAddress));
    displayPeerKnown = true;
    displayPeerRegistered = true;

    if (addressChanged) {
        size_t writtenLength = preferences.putBytes("monMac", address, sizeof(slaveAddress));
        if (writtenLength != sizeof(slaveAddress)) {
            Serial.printf("Failed to save monitor MAC to NVS (%u bytes written)\n",
                          static_cast<unsigned>(writtenLength));
            return false;
        }
        Serial.printf("Monitor discovered: %02X:%02X:%02X:%02X:%02X:%02X\n",
                      address[0], address[1], address[2],
                      address[3], address[4], address[5]);
    }
    return true;
}

static uint8_t remoteMenuFieldCount() {
    switch (remoteMenuItem) {
        case 0: return 5;
        case 1: case 2: return 4;
        case 3: return 1;
        case 4: return 6;
        case 6: return 6;
        default: return 0;
    }
}

static int adjustOptionalHour(int hour, int direction) {
    if (direction > 0) {
        if (hour == 25) return 0;
        return hour >= 23 ? 25 : hour + 1;
    }
    if (hour == 25) return 23;
    return hour <= 0 ? 25 : hour - 1;
}

static int adjustMinute(int minute, int direction) {
    return (minute + direction + 60) % 60;
}

static void saveRemoteMenuSettings() {
    if (!remoteMenuDirty) return;
    switch (remoteMenuItem) {
        case 0: saveLightBrightness(); break;
        case 1: case 2: case 3: saveLightTimers(); break;
        case 4: saveFeederSettings(); break;
        case 6:
            saveMoonBrightness();
            saveLightTimers();
            break;
    }
    remoteMenuDirty = false;
}

static void adjustRemoteSetting(int direction) {
    switch (remoteMenuItem) {
        case 0:
            brightnessSettings[remoteMenuField] = constrain(
                brightnessSettings[remoteMenuField] + direction, 0, 100);
            if (isLightOn) setPWMOutputs(brightnessSettings);
            break;
        case 1:
            if (remoteMenuField == 0) dayPauseStartHour = adjustOptionalHour(dayPauseStartHour, direction);
            else if (remoteMenuField == 1) dayPauseStartMinute = adjustMinute(dayPauseStartMinute, direction);
            else if (remoteMenuField == 2) dayPauseEndHour = adjustOptionalHour(dayPauseEndHour, direction);
            else dayPauseEndMinute = adjustMinute(dayPauseEndMinute, direction);
            break;
        case 2:
            if (remoteMenuField == 0) lightOnHour = (lightOnHour + direction + 24) % 24;
            else if (remoteMenuField == 1) lightOnMinute = adjustMinute(lightOnMinute, direction);
            else if (remoteMenuField == 2) lightOffHour = (lightOffHour + direction + 24) % 24;
            else lightOffMinute = adjustMinute(lightOffMinute, direction);
            break;
        case 3:
            sunriseDuration = constrain(sunriseDuration + direction * 5, 0, 240);
            break;
        case 4:
            if (remoteMenuField == 0) feed1Hour = adjustOptionalHour(feed1Hour, direction);
            else if (remoteMenuField == 1) feed1Minute = adjustMinute(feed1Minute, direction);
            else if (remoteMenuField == 2) feed2Hour = adjustOptionalHour(feed2Hour, direction);
            else if (remoteMenuField == 3) feed2Minute = adjustMinute(feed2Minute, direction);
            else if (remoteMenuField == 4 && direction > 0 && feedDuration <= 599900) feedDuration += 100;
            else if (remoteMenuField == 4 && direction < 0 && feedDuration > 100) feedDuration -= 100;
            else if (remoteMenuField == 5) feedFilterPauseEnabled = direction > 0;
            break;
        case 6:
            if (remoteMenuField < 5) {
                moonlightSettings[remoteMenuField] = constrain(
                    moonlightSettings[remoteMenuField] + direction, 0, 100);
                if (!isLightOn) setPWMOutputs(moonlightSettings);
            } else {
                isMoonlightEnabled = direction > 0;
                if (!isLightOn) {
                    if (isMoonlightEnabled) setPWMOutputs(moonlightSettings);
                    else turnOffAllChannels();
                }
            }
            break;
    }
    remoteMenuDirty = true;
}

static void processRemoteButton(uint8_t buttonId, uint8_t eventType) {
    if (eventType != 0 || buttonId < 1 || buttonId > 4) return;

    if (remoteMenuMode == 0) {
        if (buttonId == 4) {
            remoteMenuMode = 1;
            remoteMenuItem = 0;
        }
        return;
    }

    if (remoteMenuMode == 1) {
        if (buttonId == 1) remoteMenuItem = (remoteMenuItem + 6) % 7;
        else if (buttonId == 2) remoteMenuItem = (remoteMenuItem + 1) % 7;
        else if (buttonId == 3) {
            remoteMenuMode = 0;
        } else if (buttonId == 4) {
            if (remoteMenuItem == 5) {
                manualFeed();
            } else {
                remoteMenuMode = 2;
                remoteMenuField = 0;
                remoteMenuDirty = false;
            }
        }
        return;
    }

    if (buttonId == 3) {
        saveRemoteMenuSettings();
        remoteMenuMode = 1;
    } else if (buttonId == 4) {
        uint8_t fieldCount = remoteMenuFieldCount();
        if (fieldCount > 0) remoteMenuField = (remoteMenuField + 1) % fieldCount;
    } else if (buttonId == 1) {
        adjustRemoteSetting(1);
    } else if (buttonId == 2) {
        adjustRemoteSetting(-1);
    }
}

void setMonitorOtaTransferActive(bool active) {
    monitorOtaTransferActive = active;
}

static bool sendMonitorOtaPacketAndWait(const MonitorOtaPacket &pkt) {
    const uint8_t maxAttempts = 8;
    const uint32_t ackTimeoutMs = 2000;

    for (uint8_t attempt = 0; attempt < maxAttempts; attempt++) {
        monitorOtaAckReceived = false;
        if (pkt.type == OTA_START) {
            Serial.printf("OTA_START radio channel now=%u mode=%d\n",
                          WiFi.channel(), (int)WiFi.getMode());
        }
        esp_err_t result = esp_now_send(otaBroadcastAddress, (const uint8_t *)&pkt, sizeof(pkt));
        Serial.printf("OTA TX type=%u seq=%u attempt=%u result=%d\n",
                      pkt.type, pkt.seq, attempt + 1, result);
        if (result != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(30));
            continue;
        }

        uint32_t startedAt = millis();
        while (millis() - startedAt < ackTimeoutMs) {
            if (monitorOtaAckReceived && monitorOtaAckType == pkt.type && monitorOtaAckSeq == pkt.seq) {
                Serial.printf("OTA ACK type=%u seq=%u success=%u\n",
                              monitorOtaAckType, monitorOtaAckSeq, monitorOtaAckSuccess ? 1 : 0);
                return monitorOtaAckSuccess;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        Serial.printf("OTA ACK timeout type=%u seq=%u\n", pkt.type, pkt.seq);
    }

    return false;
}

bool sendMonitorOtaStart(uint32_t totalSize) {
    MonitorOtaPacket pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.type = OTA_START;
    pkt.seq = 0;
    pkt.len = 0;
    pkt.totalSize = totalSize;
    return sendMonitorOtaPacketAndWait(pkt);
}

bool sendMonitorOtaData(uint16_t seq, const uint8_t *data, uint16_t len) {
    MonitorOtaPacket pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.type = OTA_DATA;
    pkt.seq = seq;
    pkt.len = len;
    pkt.totalSize = 0;
    memcpy(pkt.payload, data, len);
    return sendMonitorOtaPacketAndWait(pkt);
}

bool sendMonitorOtaEnd() {
    MonitorOtaPacket pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.type = OTA_END;
    pkt.seq = 0;
    pkt.len = 0;
    return sendMonitorOtaPacketAndWait(pkt);
}

void OnDataRecv(const esp_now_recv_info *info, const uint8_t *incomingData, int len) {
    if (len == sizeof(MonitorOtaPacket)) {
        const MonitorOtaPacket *pkt = (const MonitorOtaPacket *)incomingData;
        if (pkt->type == OTA_ACK) {
            monitorOtaAckType = (uint8_t)pkt->len;
            monitorOtaAckSeq = pkt->seq;
            monitorOtaAckSuccess = pkt->totalSize == 0;
            monitorOtaAckReceived = true;
            return;
        }
        return;
    }

    if (len == sizeof(WaterLevelReportPacket)) {
        if (info == nullptr || info->src_addr == nullptr || waterLevelReportQueue == nullptr) return;
        WaterLevelReportPacket reportPacket;
        memcpy(&reportPacket, incomingData, sizeof(reportPacket));
        const uint8_t percent = reportPacket.percent;
        if (percent > WATER_LEVEL_MAX_PERCENT &&
            percent != WATER_LEVEL_SENSOR_UNAVAILABLE &&
            percent != WATER_LEVEL_UNAVAILABLE) return;

        QueuedWaterLevelReport report = {};
        report.percent = percent;
        report.flags = reportPacket.flags;
        report.distanceMm = reportPacket.distanceMm;
        report.temperatureTenthsC = reportPacket.temperatureTenthsC;
        report.atmosphericPressureTenthsHpa =
            reportPacket.atmosphericPressureTenthsHpa;
        report.fullDistanceMm = reportPacket.fullDistanceMm;
        memcpy(report.sourceMac, info->src_addr, sizeof(report.sourceMac));
        if (xQueueSend(waterLevelReportQueue, &report, 0) != pdTRUE) {
            Serial.println("Water-level report queue full; dropping sample");
        }
        return;
    }

    if (len == sizeof(struct_message_from_slave)) {
        QueuedRemoteCommand queuedCommand;
        memcpy(&queuedCommand.command, incomingData, sizeof(queuedCommand.command));
        if (info == nullptr || info->src_addr == nullptr) {
            Serial.println("Ignoring monitor command without source MAC");
            return;
        }
        memcpy(queuedCommand.sourceMac, info->src_addr, sizeof(queuedCommand.sourceMac));
        incomingCommand = queuedCommand.command;
        Serial.printf("Monitor command RX: command=%u button=%u event=%u\n",
                      incomingCommand.command, incomingCommand.param1, incomingCommand.param2);
        if (incomingCommand.command <= MONITOR_CALIBRATION_ACK_COMMAND &&
            (remoteCommandQueue == nullptr ||
             xQueueSend(remoteCommandQueue, &queuedCommand, 0) != pdTRUE)) {
            Serial.println("Monitor command queue full or unavailable");
        }
        return;
    }
}

void initESPNOW() {
    remoteCommandQueue = xQueueCreate(8, sizeof(QueuedRemoteCommand));
    if (remoteCommandQueue == nullptr) {
        Serial.println("Failed to create monitor command queue");
        return;
    }
    waterLevelReportQueue = xQueueCreate(4, sizeof(QueuedWaterLevelReport));
    if (waterLevelReportQueue == nullptr) {
        Serial.println("Failed to create water-level report queue");
    }

    if (esp_now_init() != ESP_OK) {
        Serial.println("Error initializing ESP-NOW");
        return;
    }

    esp_now_register_recv_cb(OnDataRecv);

    loadMonitorPeerAddress();
    Serial.print("ESP-NOW current channel: ");
    Serial.println(WiFi.channel());

    if (displayPeerKnown) {
        displayPeerRegistered = configureEspNowPeer(
            slaveAddress, WiFi.channel(), "saved monitor");
        if (!displayPeerRegistered) {
            displayPeerKnown = false;
        }
    }

    if (!configureEspNowPeer(otaBroadcastAddress, WiFi.channel(), "broadcast")) {
        return;
    }

    espNowConfiguredChannel = WiFi.channel();
    Serial.println("ESP-NOW Init Success!");
}

void updateESPNOWChannel() {
    uint8_t channel = WiFi.channel();
    if (channel == 0 || channel == espNowConfiguredChannel) return;

    bool peersUpdated = configureEspNowPeer(
        otaBroadcastAddress, channel, "broadcast");
    if (displayPeerKnown) {
        displayPeerRegistered = configureEspNowPeer(
            slaveAddress, channel, "monitor");
        peersUpdated = peersUpdated && displayPeerRegistered;
    }

    if (peersUpdated) {
        espNowConfiguredChannel = channel;
        Serial.printf("ESP-NOW peers updated to Wi-Fi channel %u\n", channel);
    } else {
        Serial.printf("ESP-NOW peer channel update to %u failed; will retry\n", channel);
    }
}

void processRemoteCommands() {
    if (remoteCommandQueue == nullptr) return;

    QueuedRemoteCommand queuedCommand;
    while (xQueueReceive(remoteCommandQueue, &queuedCommand, 0) == pdTRUE) {
        const struct_message_from_slave &command = queuedCommand.command;
        registerMonitorPeer(queuedCommand.sourceMac);

        if (command.command == 0) {
            processRemoteButton(command.param1, command.param2);
        } else if (command.command == 1) {
            int channel = command.param1;
            int value = command.param2;
            if (channel >= 0 && channel < 5) {
                brightnessSettings[channel] = value;
                if (displayData.isLightOn) setPWMOutputs(brightnessSettings);
            }
        } else if (command.command == MONITOR_CALIBRATION_ACK_COMMAND) {
            if (monitorCalibrationPending &&
                command.param1 == monitorWaterLevelStatus.calibrationPoint) {
                monitorCalibrationPending = false;
                if (command.param2 == 1) {
                    monitorWaterLevelStatus.calibrationResult = WATER_CAL_RESULT_SUCCESS;
                    monitorWaterLevelStatus.calibrationFailureReason =
                        WATER_CAL_FAILURE_NONE;
                    monitorCalibrationResultResetMs = millis() + 5000UL;
                } else {
                    monitorWaterLevelStatus.calibrationResult = WATER_CAL_RESULT_FAILED;
                    monitorWaterLevelStatus.calibrationFailureReason =
                        command.param2 >= WATER_CAL_FAILURE_SENSOR &&
                        command.param2 <= WATER_CAL_FAILURE_STORAGE
                            ? command.param2
                            : WATER_CAL_FAILURE_NONE;
                    monitorCalibrationResultResetMs = millis() + 5000UL;
                }
                Serial.printf("Water calibration point %u: %s\n",
                              command.param1,
                              command.param2 == 1 ? "saved" : "failed");
            }
        }

        sendDataToDisplay();
    }
}

void processMonitorWaterLevelReports() {
    if (waterLevelReportQueue != nullptr) {
        QueuedWaterLevelReport report;
        while (xQueueReceive(waterLevelReportQueue, &report, 0) == pdTRUE) {
            if (!registerMonitorPeer(report.sourceMac)) continue;

            monitorWaterLevelStatus.percent = report.percent;
            monitorWaterLevelStatus.distanceMm = report.distanceMm;
            monitorWaterLevelStatus.temperatureValid =
                report.temperatureTenthsC != INT16_MIN;
            monitorWaterLevelStatus.temperatureC =
                monitorWaterLevelStatus.temperatureValid
                    ? report.temperatureTenthsC / 10.0f
                    : 0.0f;
            monitorWaterLevelStatus.valid =
                report.percent <= WATER_LEVEL_MAX_PERCENT;
            monitorWaterLevelStatus.atmosphericPressureValid =
                report.atmosphericPressureTenthsHpa >= 3000 &&
                report.atmosphericPressureTenthsHpa <= 11000;
            monitorWaterLevelStatus.atmosphericPressureHpa =
                monitorWaterLevelStatus.atmosphericPressureValid
                    ? report.atmosphericPressureTenthsHpa / 10.0f
                    : 0.0f;
            monitorWaterLevelStatus.fullDistanceMm = report.fullDistanceMm;
            monitorWaterLevelStatus.evaporatedValid =
                monitorWaterLevelStatus.valid &&
                report.fullDistanceMm > 0 &&
                report.distanceMm > 0;
            if (monitorWaterLevelStatus.evaporatedValid) {
                const int32_t evaporatedMm =
                    static_cast<int32_t>(report.fullDistanceMm) -
                    static_cast<int32_t>(report.distanceMm);
                monitorWaterLevelStatus.evaporatedLiters =
                    evaporatedMm * getTankLitersPerMm();
            } else {
                monitorWaterLevelStatus.evaporatedLiters = 0.0f;
            }
            monitorWaterLevelStatus.calibrationComplete =
                (report.flags & WATER_LEVEL_REPORT_CALIBRATED_FLAG) != 0;
            monitorWaterLevelStatus.received = true;
            monitorWaterLevelStatus.lastUpdateMs = millis();
        }
    }

    if (monitorCalibrationPending &&
        millis() - monitorCalibrationStartedMs >= 15000UL) {
        monitorCalibrationPending = false;
        monitorWaterLevelStatus.calibrationResult = WATER_CAL_RESULT_TIMEOUT;
        monitorWaterLevelStatus.calibrationFailureReason =
            WATER_CAL_FAILURE_NONE;
        monitorCalibrationResultResetMs = millis() + 5000UL;
        Serial.println("Monitor water calibration timed out");
    } else if (monitorCalibrationPending &&
               monitorCalibrationSendCount < 3 &&
               millis() >= monitorCalibrationNextSendMs) {
        monitorCalibrationSendCount++;
        monitorCalibrationNextSendMs = millis() + 500UL;
        sendMonitorCalibrationPacket();
    }

    if (monitorCalibrationResultResetMs != 0 &&
        millis() >= monitorCalibrationResultResetMs) {
        monitorCalibrationResultResetMs = 0;
        if (monitorWaterLevelStatus.calibrationResult == WATER_CAL_RESULT_SUCCESS ||
            monitorWaterLevelStatus.calibrationResult == WATER_CAL_RESULT_FAILED ||
            monitorWaterLevelStatus.calibrationResult == WATER_CAL_RESULT_TIMEOUT) {
            monitorWaterLevelStatus.calibrationResult = WATER_CAL_RESULT_UNKNOWN;
            monitorWaterLevelStatus.calibrationFailureReason =
                WATER_CAL_FAILURE_NONE;
        }
    }
}

MonitorWaterLevelStatus getMonitorWaterLevelStatus() {
    MonitorWaterLevelStatus status = monitorWaterLevelStatus;
    status.fresh = status.received && millis() - status.lastUpdateMs <= 5000UL;
    if (!status.fresh) {
        status.valid = false;
        status.temperatureValid = false;
        status.atmosphericPressureValid = false;
        status.evaporatedValid = false;
    } else if (status.evaporatedValid) {
        const int32_t evaporatedMm =
            static_cast<int32_t>(status.fullDistanceMm) -
            static_cast<int32_t>(status.distanceMm);
        status.evaporatedLiters = evaporatedMm * getTankLitersPerMm();
    }
    return status;
}

bool requestMonitorWaterCalibration(uint8_t point) {
    if (point != WATER_CALIBRATE_FULL && point != WATER_CALIBRATE_SAFE) return false;
    if (monitorCalibrationPending) return false;

    pendingCalibrationPacket = {};
    pendingCalibrationPacket.magic = MONITOR_CALIBRATION_MAGIC;
    pendingCalibrationPacket.version = MONITOR_CALIBRATION_VERSION;
    pendingCalibrationPacket.point = point;
    pendingCalibrationPacket.requestId = nextMonitorCalibrationRequestId++;
    if (nextMonitorCalibrationRequestId == 0) nextMonitorCalibrationRequestId = 1;

    if (!sendMonitorCalibrationPacket()) {
        monitorWaterLevelStatus.calibrationPoint = point;
        monitorWaterLevelStatus.calibrationResult = WATER_CAL_RESULT_FAILED;
        monitorWaterLevelStatus.calibrationFailureReason =
            WATER_CAL_FAILURE_NONE;
        monitorCalibrationResultResetMs = millis() + 5000UL;
        return false;
    }

    monitorCalibrationPending = true;
    monitorCalibrationStartedMs = millis();
    monitorCalibrationNextSendMs = millis() + 500UL;
    monitorCalibrationSendCount = 1;
    monitorWaterLevelStatus.calibrationPoint = point;
    monitorWaterLevelStatus.calibrationResult = WATER_CAL_RESULT_PENDING;
    monitorWaterLevelStatus.calibrationFailureReason =
        WATER_CAL_FAILURE_NONE;
    return true;
}

void sendDataToDisplay() {
    if (monitorOtaTransferActive) return;

    for (uint8_t channel = 0; channel < 5; channel++) {
        displayData.configuredBrightness[channel] = constrain(brightnessSettings[channel], 0, 100);
        displayData.moonBrightness[channel] = constrain(moonlightSettings[channel], 0, 100);
    }
    displayData.lightOnHour = lightOnHour;
    displayData.lightOnMinute = lightOnMinute;
    displayData.lightOffHour = lightOffHour;
    displayData.lightOffMinute = lightOffMinute;
    displayData.dayPauseStartHour = dayPauseStartHour;
    displayData.dayPauseStartMinute = dayPauseStartMinute;
    displayData.dayPauseEndHour = dayPauseEndHour;
    displayData.dayPauseEndMinute = dayPauseEndMinute;
    displayData.sunriseDuration = constrain(sunriseDuration, 0, 255);
    displayData.feed1Hour = feed1Hour;
    displayData.feed1Minute = feed1Minute;
    displayData.feed2Hour = feed2Hour;
    displayData.feed2Minute = feed2Minute;
    uint32_t feedDurationDeciseconds = feedDuration / 100;
    displayData.feedDurationDeciseconds = feedDurationDeciseconds > 65535
        ? 65535 : feedDurationDeciseconds;
    displayData.moonlightEnabled = isMoonlightEnabled;
    displayData.isFeeding = isFeeding;
    displayData.remoteMenuMode = remoteMenuMode;
    displayData.remoteMenuItem = remoteMenuItem;
    displayData.remoteMenuField = remoteMenuField;

    const uint8_t *targetAddress = displayPeerKnown && displayPeerRegistered
        ? slaveAddress : otaBroadcastAddress;
    esp_err_t result = esp_now_send(targetAddress, (uint8_t *)&displayData, sizeof(displayData));
    if (result != ESP_OK) {
        Serial.printf("Failed to send display data over ESP-NOW (%d)\n", result);
    }

    if (displayPeerKnown && displayPeerRegistered &&
        millis() - lastDiscoveryBroadcastMs >= 5000) {
        lastDiscoveryBroadcastMs = millis();
        result = esp_now_send(otaBroadcastAddress,
                             (uint8_t *)&displayData, sizeof(displayData));
        if (result != ESP_OK) {
            Serial.printf("Failed to broadcast monitor discovery data (%d)\n", result);
        }
    }
}