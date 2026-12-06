#include <FastLED.h>

#include "config.h"
#include "led_strip.h"

static CRGB leds[LED_STRIP_NUM_LEDS];
static CRGB fromColor = CRGB::Black;
static CRGB toColor = CRGB::Black;
static bool transitioning = false;
static unsigned long transitionStartMs = 0;
static char currentTargetHex[8] = "000000"; // strip starts off (FastLED.clear() in ledStripBegin())

static CRGB hexToCRGB(const char *hex) {
    long v = strtol(hex, nullptr, 16);
    return CRGB((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF);
}

void ledStripBegin() {
    // This specific WS2815 strip's chip expects RGB wire order, not the GRB most
    // WS2812B-alike strips use - confirmed by testing (GRB made amber render as green).
    FastLED.addLeds<WS2815, LED_STRIP_PIN, RGB>(leds, LED_STRIP_NUM_LEDS);
    FastLED.setBrightness(LED_STRIP_BRIGHTNESS);
    FastLED.clear();
    FastLED.show();
}

void ledStripSetTargetHex(const char *hex) {
    if (strcmp(hex, currentTargetHex) == 0) {
        return;
    }
    strncpy(currentTargetHex, hex, sizeof(currentTargetHex) - 1);
    currentTargetHex[sizeof(currentTargetHex) - 1] = '\0';

    fromColor = toColor;
    toColor = hexToCRGB(hex);
    transitioning = true;
    transitionStartMs = millis();
}

// Wipes toColor in from both ends toward the center over LED_STRIP_TRANSITION_MS. If a new
// target arrives mid-transition, the in-progress color becomes the new fromColor, so it
// keeps chasing forward rather than snapping.
void ledStripLoop() {
    if (!transitioning) {
        return;
    }
    unsigned long elapsed = millis() - transitionStartMs;
    int halfCount = (LED_STRIP_NUM_LEDS + 1) / 2;
    int litEachSide = (int) ((uint32_t) elapsed * halfCount / LED_STRIP_TRANSITION_MS);
    if (litEachSide >= halfCount) {
        litEachSide = halfCount;
        transitioning = false;
    }
    for (int i = 0; i < LED_STRIP_NUM_LEDS; i++) {
        bool lit = i < litEachSide || i >= LED_STRIP_NUM_LEDS - litEachSide;
        leds[i] = lit ? toColor : fromColor;
    }
    FastLED.show();
}

// --- Boot-time status effects ---
// Shown once during startup, before normal HR-zone coloring takes over (see
// updateLocalLedStrip() in main.cpp). Purely cosmetic status feedback, so the ones called
// from setup()'s existing blocking loops (WiFi connect, HRM-found flourish) are allowed to
// block briefly themselves - nothing time-critical is running at that point (AC dimming is
// interrupt-driven and unaffected either way).

// Blue theater chase - call once per iteration of the blocking WiFi-connect loop.
void ledStripBootWifiConnecting() {
    static uint8_t step = 0;
    fill_solid(leds, LED_STRIP_NUM_LEDS, CRGB::Black);
    for (int i = step % 3; i < LED_STRIP_NUM_LEDS; i += 3) {
        leds[i] = CRGB::Blue;
    }
    step++;
    FastLED.show();
}

// Brief flash once WiFi resolves - green if connected, red if it timed out.
void ledStripBootWifiResult(bool connected) {
    CRGB flashColor = connected ? CRGB::Green : CRGB::Red;
    for (int i = 0; i < 3; i++) {
        fill_solid(leds, LED_STRIP_NUM_LEDS, flashColor);
        FastLED.show();
        delay(150);
        fill_solid(leds, LED_STRIP_NUM_LEDS, CRGB::Black);
        FastLED.show();
        delay(150);
    }
}

void ledStripOff() {
    fill_solid(leds, LED_STRIP_NUM_LEDS, CRGB::Black);
    FastLED.show();
}

// Amber breathing pulse - call every loop() iteration while waiting for the HRM strap to
// connect. Throttled internally so it doesn't hammer FastLED.show() every single iteration.
void ledStripBootScanningHrm() {
    static unsigned long lastUpdateMs = 0;
    unsigned long now = millis();
    if (now - lastUpdateMs < 30) {
        return;
    }
    lastUpdateMs = now;

    uint8_t wave = beatsin8(40, 40, 255);
    CRGB color = CRGB(255, 140, 0);
    color.nscale8(wave);
    fill_solid(leds, LED_STRIP_NUM_LEDS, color);
    FastLED.show();
}

// One-shot rainbow swirl when the strap is found, then fades to black so normal HR-zone
// coloring can take over cleanly.
void ledStripBootHrmFound() {
    for (int offset = 0; offset < 255; offset += 8) {
        for (int i = 0; i < LED_STRIP_NUM_LEDS; i++) {
            leds[i] = CHSV((uint8_t) (i * 256 / LED_STRIP_NUM_LEDS + offset), 255, 255);
        }
        FastLED.show();
        delay(15);
    }
    fill_solid(leds, LED_STRIP_NUM_LEDS, CRGB::Black);
    FastLED.show();
}
