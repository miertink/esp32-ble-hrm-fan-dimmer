#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <RBDdimmer.h>
#include <math.h>

#include "ble_hrm.h"
#include "config.h"
#include "led_strip.h"
#include "zc_diag.h"

WiFiClient wifiClient;
PubSubClient mqttClient(wifiClient);
dimmerLamp fanDimmer(DIMMER_OUTPUT_PIN, DIMMER_ZC_PIN);

const unsigned long ZC_DIAG_REPORT_INTERVAL_MS = 5000;
unsigned long lastZcDiagReport = 0;

uint8_t fanSpeedPercent = 0;
bool fanEnabled = false;
uint8_t fanAppliedPercent = 0;

// Master on/off override for Home Assistant; defaults OFF on every boot/reboot - the
// command topic isn't retained (see config.h), so a reboot never remembers the last ON
// state either way. Defaulting OFF means an unexpected reboot doesn't silently turn the
// fan back on; it requires an explicit ON from Home Assistant after that.
bool fanRemoteEnabled = false;

const unsigned long STATUS_BLINK_INTERVAL_MS = 400;
unsigned long lastStatusToggle = 0;
bool statusLedState = false;

const unsigned long FAN_BLINK_SLOWEST_MS = 1000; // half-period at 0% speed
const unsigned long FAN_BLINK_FASTEST_MS = 60;   // half-period at 100% speed
unsigned long lastFanToggle = 0;
bool fanLedState = false;

bool ledEnabled = false;
char lastPublishedColor[8] = "";

// True once the local WS2815 strip has shown its one-time "HRM found" boot effect.
bool hrmBootAnnounced = false;
unsigned long ledSearchStartMs = 0;
bool ledSearchTimedOut = false;

unsigned long lastWifiRetry = 0;
const unsigned long WIFI_RETRY_INTERVAL_MS = 10000;
const unsigned long STATUS_PUBLISH_INTERVAL_MS = 4000;
unsigned long lastStatusPublish = 0;

const unsigned long BPM_LOG_INTERVAL_MS = 2000;
unsigned long lastBpmLog = 0;

int currentBpm() {
    return hrmGetBpm();
}

bool hrmHealthy() {
    return hrmIsConnected() && !hrmIsStale(HRM_STALE_TIMEOUT_MS);
}

int computeFanTargetFromBpm(int bpm) {
    if (bpm <= HRM_MIN_BPM) {
        return HRM_BASE_SPEED;
    }
    if (bpm >= HRM_MAX_BPM) {
        return HRM_MAX_SPEED;
    }
    float ratio = (float) (bpm - HRM_MIN_BPM) / (float) (HRM_MAX_BPM - HRM_MIN_BPM);
    return (int) roundf(HRM_BASE_SPEED + ratio * (HRM_MAX_SPEED - HRM_BASE_SPEED));
}

const int HR_ZONE_MINS[] = {HR_ZONE1_MIN, HR_ZONE2_MIN, HR_ZONE3_MIN, HR_ZONE4_MIN, HR_ZONE5_MIN};
const int HR_ZONE_COUNT = 6; // resting + Z1..Z5
const char *HR_ZONE_COLORS[HR_ZONE_COUNT] = {"D3D3D3", "0000FF", "00FF00", "FFFF00", "FFA500", "FF6347"};
const char *HR_ZONE_LABELS[HR_ZONE_COUNT] = {"resting", "Z1", "Z2", "Z3", "Z4", "Z5"};

int currentHrZone = 0;

// Hysteresis around each zone boundary, same idea and margin as the fan's HRM_MIN_BPM
// hysteresis above - keeps the LED/strip from flickering between two zone colors when BPM
// hovers right at a boundary. Idempotent for a given bpm, so it's safe to call from every
// site that needs the current zone (computeHrZoneColor(), hrZoneLabel()) without any
// ordering dependency between them.
void updateHrZone(int bpm) {
    while (currentHrZone < HR_ZONE_COUNT - 1 && bpm >= HR_ZONE_MINS[currentHrZone] + HRM_HYSTERESIS_BPM) {
        currentHrZone++;
    }
    while (currentHrZone > 0 && bpm < HR_ZONE_MINS[currentHrZone - 1] - HRM_HYSTERESIS_BPM) {
        currentHrZone--;
    }
}

const char *computeHrZoneColor(int bpm) {
    updateHrZone(bpm);
    return HR_ZONE_COLORS[currentHrZone];
}

const char *hrZoneLabel(int bpm) {
    updateHrZone(bpm);
    return HR_ZONE_LABELS[currentHrZone];
}

void updateStatusLed() {
    if (hrmHealthy()) {
        digitalWrite(STATUS_LED_PIN, HIGH);
        return;
    }
    unsigned long now = millis();
    if (now - lastStatusToggle >= STATUS_BLINK_INTERVAL_MS) {
        lastStatusToggle = now;
        statusLedState = !statusLedState;
        digitalWrite(STATUS_LED_PIN, statusLedState);
    }
}

void updateFanLed() {
    if (!fanEnabled) {
        digitalWrite(FAN_LED_PIN, LOW);
        return;
    }
    unsigned long halfPeriod = map(fanSpeedPercent, 0, 100, FAN_BLINK_SLOWEST_MS, FAN_BLINK_FASTEST_MS);
    unsigned long now = millis();
    if (now - lastFanToggle >= halfPeriod) {
        lastFanToggle = now;
        fanLedState = !fanLedState;
        digitalWrite(FAN_LED_PIN, fanLedState);
    }
}

// The remote switch is the master kill switch (always wins when OFF). While it's ON: no
// healthy HRM connection means the switch itself is the only control, so the fan runs at a
// fixed fallback speed; once the strap connects, control passes to the BPM curve, which can
// still idle the fan off at low BPM (with hysteresis around HRM_MIN_BPM to avoid clicking).
void updateFanFromHrm() {
    bool healthy = hrmHealthy();
    int bpm = currentBpm();
    int turnOffBelowBpm = HRM_MIN_BPM - HRM_HYSTERESIS_BPM;
    bool bpmOk = fanEnabled ? bpm > turnOffBelowBpm : bpm >= HRM_MIN_BPM;
    bool shouldRun = fanRemoteEnabled && (!healthy || bpmOk);

    if (!shouldRun) {
        if (fanEnabled) {
            fanDimmer.setState(OFF);
            fanEnabled = false;
            fanAppliedPercent = 0;
            fanDimmer.setPower(0);
            fanSpeedPercent = 0;
            Serial.println(fanRemoteEnabled ? "BPM below threshold - fan forced OFF"
                                             : "Fan remote switch OFF - fan forced OFF");
        }
        return;
    }

    if (!fanEnabled) {
        fanDimmer.setState(ON);
        fanEnabled = true;
        Serial.println(healthy ? "HRM connected - fan enabled" : "HRM not connected - fan enabled at fallback speed");
    }
    fanAppliedPercent = (uint8_t) (healthy ? computeFanTargetFromBpm(bpm) : FAN_NO_HRM_SPEED);
    fanDimmer.setPower(fanAppliedPercent);
    fanSpeedPercent = fanAppliedPercent;
}

// LED stays on (grey at rest) whenever the strap is connected; publishes only on change.
void updateLed() {
    if (WiFi.status() != WL_CONNECTED || !mqttClient.connected()) {
        return;
    }

    if (!hrmHealthy()) {
        if (ledEnabled) {
            mqttClient.publish(MQTT_ENABLE_ALL_TOPIC, "0");
            ledEnabled = false;
            lastPublishedColor[0] = '\0';
            Serial.println("HRM disconnected/stale - LED forced OFF");
        }
        return;
    }

    if (!ledEnabled) {
        mqttClient.publish(MQTT_ENABLE_ALL_TOPIC, "1");
        mqttClient.publish(MQTT_DIMMER_TOPIC, "100");
        ledEnabled = true;
    }

    const char *color = computeHrZoneColor(currentBpm());
    if (strcmp(color, lastPublishedColor) != 0) {
        mqttClient.publish(MQTT_BASE_COLOR_TOPIC, color);
        strncpy(lastPublishedColor, color, sizeof(lastPublishedColor));
        Serial.printf("LED color -> %s (bpm=%d)\n", color, currentBpm());
    }
}

// Local WS2815 strip: same HR zone coloring as updateLed() above, but wired directly to
// this ESP32 - no WiFi/MQTT needed, so it keeps working even if the network is down. Shows
// an amber "searching" pulse until the strap is found for the first time after boot (see
// ledStripBootHrmFound()), then hands off to normal zone coloring for good - later
// disconnects/reconnects just go through the normal off/on-target path below, not the boot
// effect again. If nothing is found within LED_STRIP_SEARCH_TIMEOUT_MS, the pulse just turns
// off (BLE scanning itself, via hrmLoop(), keeps running regardless) - HRM found still wins
// whenever it happens, timeout or not.
void updateLocalLedStrip() {
    if (!hrmBootAnnounced) {
        if (hrmIsConnected()) {
            ledStripBootHrmFound();
            hrmBootAnnounced = true;
            return;
        }
        if (ledSearchStartMs == 0) {
            ledSearchStartMs = millis();
        }
        if (!ledSearchTimedOut && millis() - ledSearchStartMs >= LED_STRIP_SEARCH_TIMEOUT_MS) {
            ledSearchTimedOut = true;
            ledStripOff();
            Serial.println("LED search timeout - strip OFF, still scanning for HRM in the background");
        }
        if (!ledSearchTimedOut) {
            ledStripBootScanningHrm();
        }
        return;
    }
    ledStripSetTargetHex(hrmHealthy() ? computeHrZoneColor(currentBpm()) : "000000");
    ledStripLoop();
}

void publishFanPowerState() {
    if (!mqttClient.connected()) {
        return;
    }
    mqttClient.publish(MQTT_FAN_POWER_STATE_TOPIC, fanRemoteEnabled ? "ON" : "OFF", true);
}

void onMqttMessage(char *topic, byte *payload, unsigned int length) {
    if (strcmp(topic, MQTT_FAN_POWER_COMMAND_TOPIC) != 0) {
        return;
    }
    bool turnOn = !((length == 3 && strncasecmp((const char *) payload, "OFF", 3) == 0) ||
                     (length == 1 && payload[0] == '0'));
    if (turnOn != fanRemoteEnabled) {
        fanRemoteEnabled = turnOn;
        Serial.printf("Fan remote switch -> %s\n", fanRemoteEnabled ? "ON" : "OFF");
    }
    publishFanPowerState();
}

void connectWifi() {
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    Serial.printf("Connecting to WiFi %s", WIFI_SSID);
    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < 10000) {
        ledStripBootWifiConnecting();
        delay(500);
        Serial.print(".");
    }
    bool connected = WiFi.status() == WL_CONNECTED;
    ledStripBootWifiResult(connected);
    if (connected) {
        Serial.printf("\nWiFi connected, IP: %s\n", WiFi.localIP().toString().c_str());
    } else {
        Serial.println("\nWiFi connect timed out - will keep retrying in the background");
    }
}

void connectMqtt() {
    if (mqttClient.connected()) {
        return;
    }
    // Last Will turns the LED off if this ESP32 crashes/loses power uncleanly.
    if (mqttClient.connect(MQTT_CLIENT_ID, MQTT_LOGIN, MQTT_PASSWORD, MQTT_ENABLE_ALL_TOPIC, 0, true, "0")) {
        Serial.println("MQTT connected");
        ledEnabled = false;
        lastPublishedColor[0] = '\0';
        mqttClient.subscribe(MQTT_FAN_POWER_COMMAND_TOPIC);
        publishFanPowerState();
    }
}

void publishStatus() {
    if (!mqttClient.connected()) {
        return;
    }
    // currentBpm() holds the last reading forever; only report it while healthy.
    bool healthy = hrmHealthy();
    char payload[128];
    snprintf(payload, sizeof(payload), "{\"bpm\":%d,\"connected\":%s,\"fan_speed\":%d}", healthy ? currentBpm() : 0,
              healthy ? "true" : "false", fanSpeedPercent);
    mqttClient.publish(MQTT_STATUS_TOPIC, payload);
}

void setup() {
    Serial.begin(115200);

    pinMode(STATUS_LED_PIN, OUTPUT);
    pinMode(FAN_LED_PIN, OUTPUT);
    digitalWrite(STATUS_LED_PIN, LOW);
    digitalWrite(FAN_LED_PIN, LOW);

    fanDimmer.begin(NORMAL_MODE, OFF);
    fanDimmer.setPower(0);

    ledStripBegin();

    hrmBegin();

    connectWifi();
    mqttClient.setServer(MQTT_HOST, MQTT_PORT);
    mqttClient.setCallback(onMqttMessage);
    connectMqtt();
}

void loop() {
    hrmLoop();
    updateFanFromHrm();
    updateLocalLedStrip();

    if (WiFi.status() != WL_CONNECTED) {
        unsigned long now = millis();
        if (now - lastWifiRetry >= WIFI_RETRY_INTERVAL_MS) {
            lastWifiRetry = now;
            WiFi.reconnect();
        }
    } else if (!mqttClient.connected()) {
        connectMqtt();
    } else {
        mqttClient.loop();
    }

    updateStatusLed();
    updateFanLed();
    updateLed();

    unsigned long now = millis();
    if (now - lastZcDiagReport >= ZC_DIAG_REPORT_INTERVAL_MS) {
        lastZcDiagReport = now;
        zcDiagReportAndReset();
    }
    if (now - lastStatusPublish >= STATUS_PUBLISH_INTERVAL_MS) {
        lastStatusPublish = now;
        publishStatus();
    }
    if (now - lastBpmLog >= BPM_LOG_INTERVAL_MS) {
        lastBpmLog = now;
        int bpmNow = currentBpm();
        Serial.printf("HRM: healthy=%d bpm=%d zone=%s -> fan target=%d%% applied=%d%%\n", hrmHealthy(), bpmNow,
                       hrZoneLabel(bpmNow), computeFanTargetFromBpm(bpmNow), fanAppliedPercent);
    }
}
