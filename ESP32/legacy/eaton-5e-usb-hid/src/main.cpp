#include "led_controller.h"
#include "ups_controller.h"
#include "ups_mqtt.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

void setup() {
  ledControllerBegin();
  upsControllerBegin();
  upsMqttBegin();
}

void loop() {
  ledControllerUpdate();
  upsControllerUpdate();
  upsMqttUpdate();
}

extern "C" void app_main() {
  setup();
  while (true) {
    loop();
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}
