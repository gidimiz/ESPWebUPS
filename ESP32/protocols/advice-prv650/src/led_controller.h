#pragma once

#include <stdint.h>

// The GOOUUU ESP32-S3 N16R8 uses an onboard WS2812 RGB LED on GPIO 48.
constexpr uint8_t RGB_LED_PIN = 48;

// Brightness range is 0 (off) to 255 (full brightness).
// Change this value to make the LED dimmer or brighter.
constexpr uint8_t DEFAULT_LED_BRIGHTNESS = 10;

// Set to 1 while diagnosing firmware behavior. In normal operation (0), the
// main WS2812 stays off unless Wi-Fi/MQTT or the UPS connection has an error.
#define LED_DEBUG_MODE 0

void ledControllerBegin();
void ledControllerUpdate();
void ledControllerSetBrightness(uint8_t brightness);

enum class LedStatus : uint8_t {
  NoConnection,
  Connected,
  Communication,
  WifiConnecting,
};

void ledControllerSetStatus(LedStatus status);
void ledControllerSetWifiConnecting(bool connecting);
void ledControllerSetMqttConnected(bool connected);
void ledControllerCommunicationActivity();
void ledControllerRunTest();

