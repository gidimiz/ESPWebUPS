#include "led_controller.h"

#include <stdint.h>

#include "esp_err.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "led_strip.h"

namespace {

constexpr uint32_t COMMUNICATION_DISPLAY_MS = 180;
constexpr uint32_t WIFI_BLINK_MS = 500;

led_strip_handle_t ledStrip = nullptr;
SemaphoreHandle_t ledMutex = nullptr;
volatile LedStatus status = LedStatus::NoConnection;
volatile bool wifiConnecting = false;
volatile bool mqttConnected = false;
bool wifiBlinkOn = false;
uint8_t brightness = DEFAULT_LED_BRIGHTNESS;
int64_t communicationUntilMs = 0;
int64_t nextWifiBlinkMs = 0;
volatile bool statusChanged = false;
volatile bool activityRequested = false;
volatile bool testActive = false;
uint8_t testStep = 0;
int64_t nextTestAtMs = 0;

int64_t nowMs() {
  return esp_timer_get_time() / 1000;
}

void writeColor(uint8_t red, uint8_t green, uint8_t blue) {
  if (ledStrip == nullptr || ledMutex == nullptr ||
      xSemaphoreTake(ledMutex, portMAX_DELAY) != pdTRUE) {
    return;
  }

  const auto scale = [](uint8_t component) {
    return static_cast<uint8_t>((static_cast<uint16_t>(component) * brightness) / 255);
  };

  ESP_ERROR_CHECK(led_strip_set_pixel(ledStrip, 0, scale(red), scale(green), scale(blue)));
  ESP_ERROR_CHECK(led_strip_refresh(ledStrip));
  xSemaphoreGive(ledMutex);
}

void writeCurrentColor() {
  if (testActive) {
    switch (testStep) {
      case 0: writeColor(255, 0, 0); break;
      case 1: writeColor(0, 255, 0); break;
      case 2: writeColor(0, 0, 255); break;
      default: writeColor(255, 255, 255); break;
    }
  } else if (wifiConnecting) {
    writeColor(wifiBlinkOn ? 255 : 0, wifiBlinkOn ? 128 : 0, 0);
  } else if (!mqttConnected) {
    writeColor(wifiBlinkOn ? 160 : 0, 0, wifiBlinkOn ? 160 : 0);
#if LED_DEBUG_MODE
  } else if (communicationUntilMs > nowMs()) {
    writeColor(0, 0, 255);
  } else if (status == LedStatus::Connected) {
    writeColor(0, 255, 0);
  } else {
    writeColor(255, 0, 0);
#else
  } else if (status != LedStatus::Connected) {
    writeColor(255, 0, 0);
  } else {
    writeColor(0, 0, 0);
#endif
  }
}

}  // namespace

void ledControllerBegin() {
  ledMutex = xSemaphoreCreateMutex();
  ESP_ERROR_CHECK(ledMutex == nullptr ? ESP_FAIL : ESP_OK);

  const led_strip_config_t stripConfig = {
      .strip_gpio_num = RGB_LED_PIN,
      .max_leds = 1,
  };
  const led_strip_rmt_config_t rmtConfig = {
      .clk_src = RMT_CLK_SRC_DEFAULT,
      .resolution_hz = 10 * 1000 * 1000,
      .mem_block_symbols = 0,
      .flags = {.with_dma = false},
  };

  ESP_ERROR_CHECK(led_strip_new_rmt_device(&stripConfig, &rmtConfig, &ledStrip));
  ESP_ERROR_CHECK(led_strip_clear(ledStrip));
  printf("LED controller initialized: WS2812 data GPIO=%u brightness=%u\n",
         RGB_LED_PIN, brightness);
  ledControllerSetStatus(LedStatus::NoConnection);
}

void ledControllerUpdate() {
  bool renderRequested = false;

  if (testActive && nowMs() >= nextTestAtMs) {
    printf("LED test: GPIO=%u step=%u color=%s\n", RGB_LED_PIN, testStep,
           testStep == 0 ? "red" : testStep == 1 ? "green" : testStep == 2 ? "blue" : "white");
    writeCurrentColor();
    ++testStep;
    if (testStep >= 4) {
      testActive = false;
      statusChanged = true;
      printf("LED test complete: GPIO=%u\n", RGB_LED_PIN);
    } else {
      nextTestAtMs = nowMs() + 500;
    }
    return;
  }

  if (statusChanged) {
    statusChanged = false;
    communicationUntilMs = 0;
    renderRequested = true;
  }

  const bool networkErrorActive = wifiConnecting || !mqttConnected;
  if (networkErrorActive && nowMs() >= nextWifiBlinkMs) {
    nextWifiBlinkMs = nowMs() + WIFI_BLINK_MS;
    wifiBlinkOn = !wifiBlinkOn;
    renderRequested = true;
#if LED_DEBUG_MODE
    printf("LED network blink: %s GPIO=%u\n", wifiBlinkOn ?
           (wifiConnecting ? "orange-on" : "purple-on") : "off", RGB_LED_PIN);
#endif
  }

  if (activityRequested) {
    activityRequested = false;
    communicationUntilMs = nowMs() + COMMUNICATION_DISPLAY_MS;
    renderRequested = true;
  }

  if (communicationUntilMs != 0 && communicationUntilMs <= nowMs()) {
    communicationUntilMs = 0;
    renderRequested = true;
  }

  if (renderRequested) {
    writeCurrentColor();
  }
}

void ledControllerSetBrightness(uint8_t newBrightness) {
  brightness = newBrightness;
  statusChanged = true;
}

void ledControllerSetStatus(LedStatus newStatus) {
  status = newStatus;
  if (newStatus == LedStatus::WifiConnecting) nextWifiBlinkMs = 0;
  statusChanged = true;
}

void ledControllerSetWifiConnecting(bool connecting) {
  wifiConnecting = connecting;
  if (connecting) {
    nextWifiBlinkMs = 0;
    wifiBlinkOn = false;
  }
  printf("LED Wi-Fi state: %s GPIO=%u\n", connecting ? "connecting/orange-blink" : "normal", RGB_LED_PIN);
  statusChanged = true;
}

void ledControllerSetMqttConnected(bool connected) {
  mqttConnected = connected;
  if (!connected && !wifiConnecting) {
    nextWifiBlinkMs = 0;
    wifiBlinkOn = false;
  }
  printf("LED MQTT state: %s GPIO=%u\n", connected ? "connected/normal" : "disconnected/purple",
         RGB_LED_PIN);
  statusChanged = true;
}

void ledControllerCommunicationActivity() {
  activityRequested = true;
}

void ledControllerRunTest() {
  testStep = 0;
  nextTestAtMs = 0;
  testActive = true;
  printf("LED test requested on GPIO=%u\n", RGB_LED_PIN);
}
