#include "ups_controller.h"

#include <stdio.h>
#include <stdint.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "esp_err.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "usb/usb_host.h"
#include "usb/hid_host.h"

#include "led_controller.h"
#include "ups_config.h"

namespace {

constexpr uint16_t EATON_VENDOR_ID = 0x0463;
constexpr uint16_t EATON_PRODUCT_ID = 0xffff;
constexpr size_t REPORT_BUFFER_SIZE = 64;
// Report IDs found in the 549-byte descriptor captured from this exact UPS
// with Windows USBPcap. These are feature reports used by the Windows HID
// driver; report ID 3 is not present in the descriptor and is not probed.
constexpr uint8_t SAFE_REPORT_IDS[] = {
    0x01, 0x02, 0x06, 0x07, 0x09, 0x0b, 0x0c,
    0x0d, 0x0e, 0x0f, 0x10, 0x12, 0x14,
};

volatile hid_host_device_handle_t upsHandle = nullptr;
volatile bool upsConnected = false;
uint32_t lastPollAt = 0;
uint32_t lastMqttPublishAt = 0;
uint32_t lastMqttHeartbeatAt = 0;
bool hasPublishedTelemetry = false;
UpsTelemetrySnapshot lastPublishedTelemetry = {};
bool consoleConfigured = false;
char consoleLine[96] = {};
size_t consoleLineLength = 0;
volatile bool remoteCommandPending = false;
char remoteCommand[32] = {};

struct Telemetry {
  bool valid = false;
  uint8_t rawLoadPercent = 0;
  uint8_t adjustedLoadPercent = 0;
  uint8_t rawBatteryField = 0;
  uint16_t inputVoltage = 0;
  uint16_t outputVoltage = 0;
  uint16_t frequencyTenths = 0;
  uint16_t nominalPower = 0;
  uint8_t nominalFrequency = 0;
  uint8_t nominalVoltage = 0;
  uint8_t beeperValue = 0;
  uint32_t lastUpdateMs = 0;
  char lastError[64] = "";
} telemetry;

uint32_t nowMs() {
  return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

bool changedByMoreThanPercent(uint32_t previous, uint32_t current) {
  if (previous == current) return false;
  if (previous == 0) return current != 0;

  const uint32_t difference = previous > current ? previous - current : current - previous;
  return difference * 100U > previous * UPS_MQTT_CHANGE_THRESHOLD_PERCENT;
}

bool numericTelemetryChanged(const UpsTelemetrySnapshot &previous,
                             const UpsTelemetrySnapshot &current) {
  return changedByMoreThanPercent(previous.rawLoadPercent, current.rawLoadPercent) ||
         changedByMoreThanPercent(previous.adjustedLoadPercent, current.adjustedLoadPercent) ||
         changedByMoreThanPercent(previous.rawBatteryField, current.rawBatteryField) ||
         changedByMoreThanPercent(previous.inputVoltage, current.inputVoltage) ||
         changedByMoreThanPercent(previous.outputVoltage, current.outputVoltage) ||
         changedByMoreThanPercent(previous.frequencyTenths, current.frequencyTenths) ||
         changedByMoreThanPercent(previous.nominalPower, current.nominalPower) ||
         changedByMoreThanPercent(previous.nominalFrequency, current.nominalFrequency) ||
         changedByMoreThanPercent(previous.nominalVoltage, current.nominalVoltage);
}

bool immediateTelemetryChange(const UpsTelemetrySnapshot &previous,
                              const UpsTelemetrySnapshot &current) {
  return previous.connected != current.connected ||
         previous.valid != current.valid ||
         previous.beeperValue != current.beeperValue;
}

bool shouldPublishTelemetry(const UpsTelemetrySnapshot &snapshot, uint32_t now) {
  if (!hasPublishedTelemetry) return true;

  const uint32_t sinceLastPublish = now - lastMqttPublishAt;
  const bool heartbeatDue = now - lastMqttHeartbeatAt >= UPS_MQTT_HEARTBEAT_INTERVAL_MS;
  if (immediateTelemetryChange(lastPublishedTelemetry, snapshot) &&
      sinceLastPublish >= UPS_MQTT_MIN_PUBLISH_INTERVAL_MS) return true;
  if (heartbeatDue && sinceLastPublish >= UPS_MQTT_MIN_PUBLISH_INTERVAL_MS) return true;
  const bool errorChanged = strcmp(lastPublishedTelemetry.lastError, snapshot.lastError) != 0;
  return (numericTelemetryChanged(lastPublishedTelemetry, snapshot) || errorChanged) &&
         sinceLastPublish >= UPS_MQTT_MIN_PUBLISH_INTERVAL_MS;
}

void publishTelemetryIfNeeded(const UpsTelemetrySnapshot &snapshot, uint32_t now) {
  if (!shouldPublishTelemetry(snapshot, now)) return;

  const bool heartbeatDue = !hasPublishedTelemetry ||
                            now - lastMqttHeartbeatAt >= UPS_MQTT_HEARTBEAT_INTERVAL_MS;
  upsMqttPublishTelemetry(snapshot);
  hasPublishedTelemetry = true;
  lastPublishedTelemetry = snapshot;
  lastMqttPublishAt = now;
  if (heartbeatDue) lastMqttHeartbeatAt = now;
}

void printHex(const uint8_t *data, size_t length) {
  for (size_t i = 0; i < length; ++i) {
    printf("%02x%s", data[i], (i + 1 == length) ? "" : " ");
  }
  printf("\n");
}

void configureConsole() {
  if (consoleConfigured) return;
  const int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
  if (flags >= 0) {
    fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
  }
  consoleConfigured = true;
  printf("UPS console commands: help, status, get <report-id>; destructive controls are disabled\n");
}

void printCommandHelp() {
  printf("UPS commands:\n");
  printf("  help             show this help\n");
  printf("  status           show USB/HID connection status\n");
  printf("  telemetry        show decoded UPS values and communication state\n");
  printf("  get <id>         read one HID feature report (hex report ID)\n");
  printf("  beeper.mute      mute the current alarm (readback verified)\n");
  printf("  beeper.disable   disable the beeper (readback verified)\n");
  printf("  beeper.enable    enable the beeper (readback verified)\n");
  printf("  shutdown.stop    cancel a pending shutdown (readback verified)\n");
  printf("  output.off CONFIRM  request output off; may not work on mains\n");
  printf("  led.test         cycle red/green/blue/white on the onboard WS2812\n");
  upsMqttPrintConsoleHelp();
}

void setLastError(const char *message) {
  strncpy(telemetry.lastError, message, sizeof(telemetry.lastError) - 1);
  telemetry.lastError[sizeof(telemetry.lastError) - 1] = '\0';
}

uint8_t adjustedLoad(uint8_t raw) {
  int value = static_cast<int>(raw) + UPS_LOAD_PERCENT_OFFSET;
  if (value < 0) value = 0;
  if (value > 100) value = 100;
  return static_cast<uint8_t>(value);
}

void decodeFeatureReport(const uint8_t *report, size_t length) {
  if (length == 0) return;
  switch (report[0]) {
    case 0x07:
      if (length >= 3) {
        telemetry.rawLoadPercent = report[1];
        telemetry.adjustedLoadPercent = adjustedLoad(report[1]);
        telemetry.rawBatteryField = report[2];
      }
      break;
    case 0x0d:
      if (length >= 4) {
        telemetry.nominalPower = static_cast<uint16_t>(report[1] | (report[2] << 8));
        telemetry.nominalFrequency = report[3];
      }
      break;
    case 0x0e:
      if (length >= 7) {
        telemetry.inputVoltage = static_cast<uint16_t>(report[1] | (report[2] << 8));
        telemetry.frequencyTenths = static_cast<uint16_t>(report[3] | (report[4] << 8));
        telemetry.outputVoltage = static_cast<uint16_t>(report[5] | (report[6] << 8));
      }
      break;
    case 0x12:
      if (length >= 2) telemetry.nominalVoltage = report[1];
      break;
    case 0x14:
      if (length >= 2) telemetry.beeperValue = report[1];
      break;
    default:
      break;
  }
  telemetry.valid = true;
  telemetry.lastUpdateMs = nowMs();
}

const char *beeperName(uint8_t value) {
  switch (value) {
    case 1: return "disabled";
    case 2: return "enabled";
    case 3: return "muted";
    default: return "unknown";
  }
}

void printTelemetry() {
  printf("UPS telemetry: connection=%s valid=%s age_ms=%u last_error=%s\n",
         upsConnected ? "connected" : "disconnected", telemetry.valid ? "yes" : "no",
         static_cast<unsigned>(telemetry.valid ? nowMs() - telemetry.lastUpdateMs : 0),
         telemetry.lastError[0] ? telemetry.lastError : "none");
  if (!telemetry.valid) return;
  printf("  raw_load_percent=%u adjusted_load_percent=%u offset=%d\n",
         telemetry.rawLoadPercent, telemetry.adjustedLoadPercent, UPS_LOAD_PERCENT_OFFSET);
  printf("  raw_battery_field=%u (descriptor meaning not confirmed)\n", telemetry.rawBatteryField);
  printf("  input_voltage=%u V output_voltage=%u V frequency=%.1f Hz\n",
         telemetry.inputVoltage, telemetry.outputVoltage, telemetry.frequencyTenths / 10.0f);
  printf("  nominal_power=%u nominal_voltage=%u V nominal_frequency=%u Hz\n",
         telemetry.nominalPower, telemetry.nominalVoltage, telemetry.nominalFrequency);
  printf("  beeper=%s (%u)\n", beeperName(telemetry.beeperValue), telemetry.beeperValue);
}

void getFeatureReport(uint8_t reportId) {
  hid_host_device_handle_t handle = const_cast<hid_host_device_handle_t>(upsHandle);
  if (!upsConnected || handle == nullptr) {
    printf("UPS get %u: not connected\n", reportId);
    return;
  }
  uint8_t report[REPORT_BUFFER_SIZE] = {};
  size_t reportLength = sizeof(report);
  const esp_err_t result = hid_class_request_get_report(
      handle, HID_REPORT_TYPE_FEATURE, reportId, report, &reportLength);
  if (result == ESP_OK) {
    printf("UPS feature report id=%u (%u bytes): ", reportId,
           static_cast<unsigned>(reportLength));
    printHex(report, reportLength);
    decodeFeatureReport(report, reportLength);
    telemetry.lastError[0] = '\0';
    ledControllerCommunicationActivity();
  } else {
    char error[64] = {};
    snprintf(error, sizeof(error), "report %u: %s", reportId, esp_err_to_name(result));
    setLastError(error);
    printf("UPS feature report id=%u failed: %s (0x%08x)\n", reportId,
           esp_err_to_name(result), static_cast<unsigned>(result));
  }
}

bool writeAndVerify(uint8_t reportId, const uint8_t *payload, size_t payloadLength,
                    const char *label, uint8_t expectedFirst, uint8_t expectedSecond) {
  hid_host_device_handle_t handle = const_cast<hid_host_device_handle_t>(upsHandle);
  if (!upsConnected || handle == nullptr) {
    printf("%s: not connected\n", label);
    return false;
  }
  auto sendAndReadback = [&](uint8_t reportType, const char *transport,
                             const uint8_t *data, size_t dataLength) {
    const esp_err_t result = hid_class_request_set_report(
        handle, reportType, reportId, const_cast<uint8_t *>(data), dataLength);
    if (result != ESP_OK) {
      printf("%s %s write failed: %s (0x%08x)\n", label, transport,
             esp_err_to_name(result), static_cast<unsigned>(result));
      return false;
    }
    printf("%s: accepted by UPS via %s report; verifying readback\n", label, transport);
    uint8_t report[REPORT_BUFFER_SIZE] = {};
    bool verified = false;
    // The UPS applies report writes asynchronously. Give it a short retry
    // window before reporting a failed remote command to Home Assistant.
    for (int attempt = 1; attempt <= 5 && !verified; ++attempt) {
      vTaskDelay(pdMS_TO_TICKS(100));
      memset(report, 0, sizeof(report));
      size_t length = sizeof(report);
      const esp_err_t readResult = hid_class_request_get_report(
          handle, HID_REPORT_TYPE_FEATURE, reportId, report, &length);
      verified = readResult == ESP_OK && length >= payloadLength + 1 &&
                 report[1] == expectedFirst &&
                 (payloadLength < 2 || report[2] == expectedSecond);
      if (readResult == ESP_OK) {
        printf("%s %s readback attempt %d: ", label, transport, attempt);
        printHex(report, length);
        decodeFeatureReport(report, length);
      }
    }
    return verified;
  };

  bool verified = sendAndReadback(HID_REPORT_TYPE_FEATURE, "feature", payload, payloadLength);
  if (!verified) {
    // Some UPS HID implementations describe this command as a feature report
    // but accept it only through the output-report request path.
    verified = sendAndReadback(HID_REPORT_TYPE_OUTPUT, "output", payload, payloadLength);
  }
  if (!verified && reportId == 0x14 && payloadLength == 1) {
    // Compatibility fallback for devices that incorrectly expect the report
    // ID to be repeated in the control-transfer data buffer.
    uint8_t prefixedPayload[] = {reportId, payload[0]};
    verified = sendAndReadback(HID_REPORT_TYPE_FEATURE, "feature-prefixed",
                               prefixedPayload, sizeof(prefixedPayload));
  }
  printf("%s result: %s\n", label, verified ? "verified" : "accepted but not verified");
  if (verified) ledControllerCommunicationActivity();
  return verified;
}

bool runControl(const char *command) {
  if (strcmp(command, "beeper.mute") == 0) {
    const uint8_t payload[] = {0x03};
    return writeAndVerify(0x14, payload, sizeof(payload), "beeper.mute", 0x03, 0);
  } else if (strcmp(command, "beeper.disable") == 0) {
    const uint8_t payload[] = {0x01};
    return writeAndVerify(0x14, payload, sizeof(payload), "beeper.disable", 0x01, 0);
  } else if (strcmp(command, "beeper.enable") == 0) {
    const uint8_t payload[] = {0x02};
    return writeAndVerify(0x14, payload, sizeof(payload), "beeper.enable", 0x02, 0);
  } else if (strcmp(command, "shutdown.stop") == 0) {
    const uint8_t payload[] = {0xff, 0xff};
    return writeAndVerify(0x09, payload, sizeof(payload), "shutdown.stop", 0xff, 0xff);
  } else if (strcmp(command, "output.off CONFIRM") == 0) {
    printf("WARNING: output.off can interrupt UPS output and is not reliable while mains is present.\n");
    const uint8_t payload[] = {0x00, 0x00};
    const bool success = writeAndVerify(0x09, payload, sizeof(payload), "output.off", 0x00, 0x00);
    printf("Physical output state is not proven by HID acceptance; observe the connected load.\n");
    return success;
  } else {
    printf("Unknown UPS command; type help\n");
    return false;
  }
}

void processConsoleLine() {
  consoleLine[consoleLineLength] = '\0';
  char *command = consoleLine;
  while (isspace(static_cast<unsigned char>(*command))) ++command;
  if (*command == '\0') return;
  if (strcmp(command, "help") == 0) {
    printCommandHelp();
  } else if (strcmp(command, "led.test") == 0) {
    ledControllerRunTest();
  } else if (strcmp(command, "telemetry") == 0) {
    printTelemetry();
  } else if (strcmp(command, "status") == 0) {
    printf("UPS status: %s, telemetry=%s, last_update_ms=%u, last_error=%s\n",
           upsConnected ? "connected" : "not connected", telemetry.valid ? "valid" : "none",
           static_cast<unsigned>(telemetry.valid ? nowMs() - telemetry.lastUpdateMs : 0),
           telemetry.lastError[0] ? telemetry.lastError : "none");
  } else if (upsMqttHandleConsoleCommand(command)) {
    return;
  } else {
    unsigned reportId = 0;
    if (sscanf(command, "get %u", &reportId) == 1 && reportId <= 255) {
      getFeatureReport(static_cast<uint8_t>(reportId));
    } else {
      runControl(command);
    }
  }
}

void serviceConsole() {
  configureConsole();
  char input[16];
  const ssize_t count = read(STDIN_FILENO, input, sizeof(input));
  if (count <= 0) return;
  for (ssize_t i = 0; i < count; ++i) {
    const char ch = input[i];
    if (ch == '\r' || ch == '\n') {
      processConsoleLine();
      consoleLineLength = 0;
    } else if (consoleLineLength + 1 < sizeof(consoleLine)) {
      consoleLine[consoleLineLength++] = ch;
    }
  }
}

void hidInterfaceCallback(hid_host_device_handle_t handle,
                          const hid_host_interface_event_t event,
                          void *) {
  if (handle != upsHandle) {
    return;
  }

  if (event == HID_HOST_INTERFACE_EVENT_INPUT_REPORT) {
    uint8_t report[REPORT_BUFFER_SIZE] = {};
    size_t length = 0;
    if (hid_host_device_get_raw_input_report_data(handle, report, sizeof(report), &length) == ESP_OK) {
      printf("UPS input report (%u bytes): ", static_cast<unsigned>(length));
      printHex(report, length);
      ledControllerCommunicationActivity();
    }
  } else if (event == HID_HOST_INTERFACE_EVENT_TRANSFER_ERROR) {
    printf("UPS HID transfer error\n");
    ledControllerSetStatus(LedStatus::NoConnection);
  } else if (event == HID_HOST_INTERFACE_EVENT_DISCONNECTED) {
    printf("UPS HID disconnected\n");
    upsHandle = nullptr;
    upsConnected = false;
    ledControllerSetStatus(LedStatus::NoConnection);
    hid_host_device_close(handle);
  }
}

void hidDriverCallback(hid_host_device_handle_t handle,
                       const hid_host_driver_event_t event,
                       void *) {
  if (event != HID_HOST_DRIVER_EVENT_CONNECTED) {
    return;
  }

  hid_host_dev_info_t info = {};
  if (hid_host_get_device_info(handle, &info) != ESP_OK) {
    printf("UPS HID device information unavailable\n");
    return;
  }

  printf("USB HID device VID=%04x PID=%04x\n", info.VID, info.PID);
  if (info.VID != EATON_VENDOR_ID || info.PID != EATON_PRODUCT_ID) {
    printf("USB HID device is not the expected Eaton 5E UPS\n");
    return;
  }

  hid_host_dev_params_t params = {};
  hid_host_device_get_params(handle, &params);
  printf("Eaton HID interface address=%u interface=%u subclass=%u protocol=%u\n",
                params.addr, params.iface_num, params.sub_class, params.proto);

  const hid_host_device_config_t config = {
      .callback = hidInterfaceCallback,
      .callback_arg = nullptr,
  };

  if (hid_host_device_open(handle, &config) != ESP_OK) {
    printf("Unable to open Eaton HID interface\n");
    return;
  }

  // The device's descriptor was captured externally with Windows USBPcap.
  // Avoid requesting it again here: this UPS has been observed to stall that
  // class request on the ESP32 host, which then poisons later control reads.
  printf("Eaton HID descriptor: 549 bytes captured via Windows USBPcap; "
         "using descriptor-derived report IDs\n");

  if (hid_host_device_start(handle) != ESP_OK) {
    printf("Unable to start Eaton HID input reports\n");
    hid_host_device_close(handle);
    return;
  }

  upsHandle = handle;
  upsConnected = true;
  ledControllerSetStatus(LedStatus::Connected);
  printf("Eaton 5E UPS connected\n");
}

void usbHostTask(void *) {
  const usb_host_config_t usbConfig = {
      .skip_phy_setup = false,
      .intr_flags = ESP_INTR_FLAG_LOWMED,
  };

  if (usb_host_install(&usbConfig) != ESP_OK) {
    printf("USB host installation failed\n");
    vTaskDelete(nullptr);
    return;
  }

  const hid_host_driver_config_t hidConfig = {
      .create_background_task = true,
      .task_priority = 5,
      .stack_size = 4096,
      .core_id = tskNO_AFFINITY,
      .callback = hidDriverCallback,
      .callback_arg = nullptr,
  };

  if (hid_host_install(&hidConfig) != ESP_OK) {
    printf("USB HID host installation failed\n");
    vTaskDelete(nullptr);
    return;
  }

  printf("USB HID host ready; waiting for Eaton 5E UPS\n");
  while (true) {
    uint32_t eventFlags = 0;
    const esp_err_t result = usb_host_lib_handle_events(portMAX_DELAY, &eventFlags);
    if (result != ESP_OK) {
      printf("USB host event handling stopped: %s\n", esp_err_to_name(result));
      break;
    }
  }

  vTaskDelete(nullptr);
}

}  // namespace

void upsControllerBegin() {
  ledControllerSetStatus(LedStatus::NoConnection);
  xTaskCreate(usbHostTask, "usb_host", 6144, nullptr, 5, nullptr);
  configureConsole();
}

void upsControllerUpdate() {
  serviceConsole();
  if (remoteCommandPending) {
    remoteCommandPending = false;
    const bool success = runControl(remoteCommand);
    upsMqttPublishCommandResult(remoteCommand, success, success ? "verified" : "failed_or_not_connected");
  }
  if (!upsConnected || upsHandle == nullptr) {
    if (hasPublishedTelemetry && lastPublishedTelemetry.connected) {
      UpsTelemetrySnapshot snapshot = {};
      upsControllerGetTelemetry(&snapshot);
      publishTelemetryIfNeeded(snapshot, nowMs());
    }
    return;
  }

  const uint32_t now = nowMs();
  if (now - lastPollAt < UPS_TELEMETRY_INTERVAL_MS) {
    return;
  }
  lastPollAt = now;
  for (const uint8_t reportId : SAFE_REPORT_IDS) {
    getFeatureReport(reportId);
  }
  UpsTelemetrySnapshot snapshot = {};
  upsControllerGetTelemetry(&snapshot);
  publishTelemetryIfNeeded(snapshot, now);
}

void upsControllerGetTelemetry(UpsTelemetrySnapshot *snapshot) {
  if (snapshot == nullptr) return;
  snapshot->valid = telemetry.valid;
  snapshot->connected = upsConnected;
  snapshot->rawLoadPercent = telemetry.rawLoadPercent;
  snapshot->adjustedLoadPercent = telemetry.adjustedLoadPercent;
  snapshot->rawBatteryField = telemetry.rawBatteryField;
  snapshot->inputVoltage = telemetry.inputVoltage;
  snapshot->outputVoltage = telemetry.outputVoltage;
  snapshot->frequencyTenths = telemetry.frequencyTenths;
  snapshot->nominalPower = telemetry.nominalPower;
  snapshot->nominalFrequency = telemetry.nominalFrequency;
  snapshot->nominalVoltage = telemetry.nominalVoltage;
  snapshot->beeperValue = telemetry.beeperValue;
  snapshot->ageMs = telemetry.valid ? nowMs() - telemetry.lastUpdateMs : 0;
  strncpy(snapshot->lastError, telemetry.lastError, sizeof(snapshot->lastError) - 1);
  snapshot->lastError[sizeof(snapshot->lastError) - 1] = '\0';
}

void upsControllerQueueRemoteCommand(const char *command) {
  if (command == nullptr) return;
  strncpy(remoteCommand, command, sizeof(remoteCommand) - 1);
  remoteCommand[sizeof(remoteCommand) - 1] = '\0';
  remoteCommandPending = true;
}
