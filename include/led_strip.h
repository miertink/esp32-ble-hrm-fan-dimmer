#pragma once

// Local WS2815 addressable RGB strip, driven directly from this ESP32 (no WiFi/MQTT
// dependency). Runs in parallel with the Tasmota/MQTT RGB LED in main.cpp.

void ledStripBegin();

// hex is "RRGGBB" (same format as computeHrZoneColor()/MQTT_BASE_COLOR_TOPIC), or
// "000000" for off. Changing the target starts a wipe/chase transition across the strip;
// call ledStripLoop() every iteration to advance it.
void ledStripSetTargetHex(const char *hex);
void ledStripLoop();

// Blanks the strip immediately, outside of the normal target/transition state machine.
void ledStripOff();

// Boot-time status effects, shown once during startup before normal HR-zone coloring takes
// over - see the call sites in main.cpp for exactly when each one runs.
void ledStripBootWifiConnecting();
void ledStripBootWifiResult(bool connected);
void ledStripBootScanningHrm();
void ledStripBootHrmFound();
