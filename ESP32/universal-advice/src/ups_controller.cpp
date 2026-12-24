#include "ups_controller.h"

#include <ctype.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "advice_protocol.h"
#include "advice_usb_transport.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "led_controller.h"
#include "ups_config.h"

namespace {

enum class PendingAction : uint8_t {
  None,
  BeeperEnable,
  BeeperDisable,
  BeeperToggle,
  QuickTest,
  StopTest,
  ShutdownStop,
  OutputOff,
  ShutdownReturn,
};

UpsTelemetrySnapshot telemetry = {};
AdviceStatus latestStatus = {};
AdviceRatings ratings = {};
uint32_t lastStatusAt = 0;
uint32_t lastMqttPublishAt = 0;
uint32_t lastMqttHeartbeatAt = 0;
bool hasPublishedTelemetry = false;
UpsTelemetrySnapshot lastPublishedTelemetry = {};
QueueHandle_t remoteCommandQueue = nullptr;
PendingAction pendingAction = PendingAction::None;
uint32_t pendingStartedAt = 0;
bool pendingInitialBeeper = false;
char pendingName[32] = {};
bool consoleConfigured = false;
char consoleLine[96] = {};
size_t consoleLineLength = 0;

uint32_t nowMs() {
  return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

void setLastError(const char *message) {
  snprintf(telemetry.lastError, sizeof(telemetry.lastError), "%s", message == nullptr ? "" : message);
}

bool telemetryFresh() {
  return telemetry.connected && telemetry.valid && nowMs() - lastStatusAt <= 5000;
}

void updateSnapshotFromStatus(const AdviceStatus &status) {
  telemetry.valid = status.valid;
  telemetry.connected = adviceUsbTransportIsConnected();
  telemetry.inputVoltageTenths = status.inputVoltageTenths;
  telemetry.faultVoltageTenths = status.faultVoltageTenths;
  telemetry.outputVoltageTenths = status.outputVoltageTenths;
  telemetry.loadPercent = status.loadPercent;
  telemetry.frequencyTenths = status.frequencyTenths;
  telemetry.batteryVoltageHundredths = status.batteryVoltageHundredths;
  telemetry.estimatedBatteryPercent = adviceEstimateBatteryPercent(status.batteryVoltageHundredths);
  telemetry.temperatureValid = status.temperatureValid;
  telemetry.temperatureTenths = status.temperatureTenths;
  telemetry.onBattery = status.onBattery;
  telemetry.lowBattery = status.lowBattery;
  telemetry.buckBoostActive = status.buckBoostActive;
  telemetry.upsFault = status.upsFault;
  telemetry.lineInteractive = status.lineInteractive;
  telemetry.testActive = status.testActive;
  telemetry.shutdownActive = status.shutdownActive;
  telemetry.beeperEnabled = status.beeperEnabled;
  telemetry.ageMs = 0;
  lastStatusAt = nowMs();
  setLastError("");
}

void updateSnapshotFromRatings(const AdviceRatings &value) {
  ratings = value;
  telemetry.ratingsValid = value.valid;
  telemetry.nominalInputVoltageTenths = value.inputVoltageTenths;
  telemetry.nominalInputCurrentTenths = value.inputCurrentTenths;
  telemetry.nominalBatteryVoltageHundredths = value.batteryVoltageHundredths;
  telemetry.nominalFrequencyTenths = value.frequencyTenths;
}

bool changedByMoreThanPercent(uint32_t previous, uint32_t current) {
  if (previous == current) return false;
  if (previous == 0) return current != 0;
  const uint32_t difference = previous > current ? previous - current : current - previous;
  return difference * 100U > previous * UPS_MQTT_CHANGE_THRESHOLD_PERCENT;
}

bool telemetryChanged(const UpsTelemetrySnapshot &a, const UpsTelemetrySnapshot &b) {
  return strcmp(a.model, b.model) != 0 || a.valid != b.valid || a.connected != b.connected ||
         a.temperatureValid != b.temperatureValid || a.onBattery != b.onBattery ||
         a.lowBattery != b.lowBattery || a.buckBoostActive != b.buckBoostActive ||
         a.upsFault != b.upsFault || a.testActive != b.testActive ||
         a.shutdownActive != b.shutdownActive || a.beeperEnabled != b.beeperEnabled ||
         changedByMoreThanPercent(a.inputVoltageTenths, b.inputVoltageTenths) ||
         changedByMoreThanPercent(a.outputVoltageTenths, b.outputVoltageTenths) ||
         changedByMoreThanPercent(a.loadPercent, b.loadPercent) ||
         changedByMoreThanPercent(a.frequencyTenths, b.frequencyTenths) ||
         changedByMoreThanPercent(a.batteryVoltageHundredths, b.batteryVoltageHundredths) ||
         strcmp(a.lastError, b.lastError) != 0;
}

void publishTelemetryIfNeeded() {
  UpsTelemetrySnapshot snapshot = telemetry;
  snapshot.ageMs = snapshot.valid ? nowMs() - lastStatusAt : 0;
  const uint32_t now = nowMs();
  const uint32_t sinceLast = now - lastMqttPublishAt;
  const bool powerEvent = snapshot.onBattery || snapshot.testActive;
  const uint32_t minPublishInterval =
      powerEvent ? UPS_MQTT_POWER_EVENT_INTERVAL_MS : UPS_MQTT_MIN_PUBLISH_INTERVAL_MS;
  const bool heartbeat = !hasPublishedTelemetry || now - lastMqttHeartbeatAt >= UPS_MQTT_HEARTBEAT_INTERVAL_MS;
  const bool changed = !hasPublishedTelemetry || telemetryChanged(lastPublishedTelemetry, snapshot);
  if (hasPublishedTelemetry && sinceLast < minPublishInterval) return;
  if (hasPublishedTelemetry && !powerEvent && !heartbeat && !changed) return;
  upsMqttPublishTelemetry(snapshot);
  hasPublishedTelemetry = true;
  lastPublishedTelemetry = snapshot;
  lastMqttPublishAt = now;
  if (heartbeat) lastMqttHeartbeatAt = now;
}

void reportCommandResult(const char *command, bool success, const char *detail) {
  printf("UPS command result: command=%s success=%s detail=%s\n",
         command, success ? "true" : "false", detail);
  upsMqttPublishCommandResult(command, success, detail);
}

void finishPending(bool success, const char *detail) {
  if (pendingAction == PendingAction::None) return;
  reportCommandResult(pendingName, success, detail);
  pendingAction = PendingAction::None;
  pendingName[0] = '\0';
}

void verifyPending() {
  if (pendingAction == PendingAction::None || !telemetry.valid) return;
  switch (pendingAction) {
    case PendingAction::BeeperEnable:
      if (telemetry.beeperEnabled) finishPending(true, "beeper_enabled_verified");
      break;
    case PendingAction::BeeperDisable:
      if (!telemetry.beeperEnabled) finishPending(true, "beeper_disabled_verified");
      break;
    case PendingAction::BeeperToggle:
      if (telemetry.beeperEnabled != pendingInitialBeeper) finishPending(true, "beeper_toggle_verified");
      break;
    case PendingAction::QuickTest:
      if (telemetry.testActive) finishPending(true, "quick_test_active_verified");
      break;
    case PendingAction::StopTest:
      if (!telemetry.testActive) finishPending(true, "test_stopped_verified");
      break;
    case PendingAction::ShutdownStop:
      if (!telemetry.shutdownActive && telemetry.outputVoltageTenths > 1000) {
        finishPending(true, "shutdown_cancelled_or_output_on_verified");
      }
      break;
    case PendingAction::OutputOff:
      if (telemetry.shutdownActive && telemetry.outputVoltageTenths < 100) {
        finishPending(true, "output_off_verified");
      }
      break;
    case PendingAction::ShutdownReturn:
      if (telemetry.shutdownActive && telemetry.outputVoltageTenths < 100) {
        finishPending(true, "shutdown_verified_return_pending");
      }
      break;
    case PendingAction::None:
      break;
  }
}

bool queueControl(PendingAction action, const char *name, const char *rawCommand) {
  if (pendingAction != PendingAction::None) {
    reportCommandResult(name, false, "another_command_is_pending");
    return false;
  }
  if (!adviceUsbTransportQueueCommand(rawCommand, false)) {
    reportCommandResult(name, false, "transport_queue_full_or_disconnected");
    return false;
  }
  pendingAction = action;
  pendingStartedAt = nowMs();
  pendingInitialBeeper = telemetry.beeperEnabled;
  snprintf(pendingName, sizeof(pendingName), "%s", name);
  return true;
}

bool runControl(const char *command) {
  if (command == nullptr) return false;
  if (!telemetryFresh()) {
    reportCommandResult(command, false, "fresh_valid_telemetry_required");
    return false;
  }
  if (strcmp(command, "beeper.enable") == 0) {
    if (telemetry.beeperEnabled) {
      reportCommandResult(command, true, "already_enabled");
      return true;
    }
    return queueControl(PendingAction::BeeperEnable, command, "Q\r");
  }
  if (strcmp(command, "beeper.disable") == 0) {
    if (!telemetry.beeperEnabled) {
      reportCommandResult(command, true, "already_disabled");
      return true;
    }
    return queueControl(PendingAction::BeeperDisable, command, "Q\r");
  }
  if (strcmp(command, "beeper.toggle") == 0) {
    return queueControl(PendingAction::BeeperToggle, command, "Q\r");
  }
  if (strcmp(command, "test.battery.start.quick") == 0) {
    if (telemetry.onBattery || telemetry.lowBattery || telemetry.upsFault || telemetry.testActive ||
        telemetry.batteryVoltageHundredths < 1300) {
      reportCommandResult(command, false, "quick_test_safety_gate_rejected");
      return false;
    }
    return queueControl(PendingAction::QuickTest, command, "T\r");
  }
  if (strcmp(command, "test.battery.stop") == 0) {
    return queueControl(PendingAction::StopTest, command, "CT\r");
  }
  if (strcmp(command, "shutdown.stop") == 0) {
    return queueControl(PendingAction::ShutdownStop, command, "C\r");
  }
  if (strcmp(command, "output.off CONFIRM") == 0) {
    return queueControl(PendingAction::OutputOff, "output.off", "S00R0000\r");
  }
  if (strcmp(command, "shutdown.return CONFIRM") == 0) {
    if (!telemetry.onBattery) {
      reportCommandResult("shutdown.return", false, "on_battery_required");
      return false;
    }
    return queueControl(PendingAction::ShutdownReturn, "shutdown.return", "S.2R0003\r");
  }
  reportCommandResult(command, false, "unsupported_command");
  return false;
}

void processUsbMessage(const AdviceUsbMessage &message) {
  switch (message.type) {
    case AdviceUsbMessageType::Connected:
      telemetry.connected = true;
      snprintf(telemetry.model, sizeof(telemetry.model), "%.47s", message.detail);
      setLastError("");
      ledControllerSetStatus(LedStatus::Connected);
      printf("Advice UPS USB connected: %s\n", message.detail);
      break;
    case AdviceUsbMessageType::Disconnected:
      telemetry.connected = false;
      telemetry.valid = false;
      telemetry.ratingsValid = false;
      telemetry.model[0] = '\0';
      setLastError(message.detail);
      ledControllerSetStatus(LedStatus::NoConnection);
      if (pendingAction != PendingAction::None) finishPending(false, "usb_disconnected_during_command");
      break;
    case AdviceUsbMessageType::Reply:
      if (strcmp(message.command, "QS") == 0) {
        AdviceStatus parsed = {};
        char error[64] = {};
        if (adviceParseStatus(message.response, &parsed, error, sizeof(error))) {
          latestStatus = parsed;
          updateSnapshotFromStatus(parsed);
          ledControllerSetStatus(LedStatus::Connected);
          ledControllerCommunicationActivity();
          verifyPending();
        } else {
          setLastError(error);
          ledControllerSetStatus(LedStatus::NoConnection);
        }
      } else if (strcmp(message.command, "F") == 0) {
        AdviceRatings parsed = {};
        char error[64] = {};
        if (adviceParseRatings(message.response, &parsed, error, sizeof(error))) {
          updateSnapshotFromRatings(parsed);
          printf("Advice UPS ratings: %.1fV %.1fA %.2fV %.1fHz\n",
                 parsed.inputVoltageTenths / 10.0,
                 parsed.inputCurrentTenths / 10.0,
                 parsed.batteryVoltageHundredths / 100.0,
                 parsed.frequencyTenths / 10.0);
        } else {
          setLastError(error);
        }
      }
      break;
    case AdviceUsbMessageType::CommandSent:
      printf("Advice UPS command transport completed: %s\n", message.command);
      break;
    case AdviceUsbMessageType::Error:
      printf("Advice UPS USB error: command=%s detail=%s\n", message.command, message.detail);
      setLastError(message.detail);
      if (pendingAction != PendingAction::None && message.command[0] != '\0') {
        finishPending(false, message.detail);
      }
      break;
  }
}

void printTelemetry() {
  UpsTelemetrySnapshot snapshot = {};
  upsControllerGetTelemetry(&snapshot);
  printf("Advice UPS: connection=%s valid=%s age_ms=%u error=%s\n",
         snapshot.connected ? "connected" : "disconnected",
         snapshot.valid ? "yes" : "no", static_cast<unsigned>(snapshot.ageMs),
         snapshot.lastError[0] ? snapshot.lastError : "none");
  if (!snapshot.valid) return;
  printf("  input=%.1fV fault=%.1fV output=%.1fV load=%u%% frequency=%.1fHz\n",
         snapshot.inputVoltageTenths / 10.0, snapshot.faultVoltageTenths / 10.0,
         snapshot.outputVoltageTenths / 10.0, snapshot.loadPercent,
         snapshot.frequencyTenths / 10.0);
  printf("  battery=%.2fV estimated_charge=%u%% on_battery=%s low_battery=%s\n",
         snapshot.batteryVoltageHundredths / 100.0, snapshot.estimatedBatteryPercent,
         snapshot.onBattery ? "yes" : "no", snapshot.lowBattery ? "yes" : "no");
  printf("  buck_boost=%s fault=%s test=%s shutdown=%s beeper=%s temperature=%s\n",
         snapshot.buckBoostActive ? "yes" : "no", snapshot.upsFault ? "yes" : "no",
         snapshot.testActive ? "active" : "idle", snapshot.shutdownActive ? "active" : "idle",
         snapshot.beeperEnabled ? "enabled" : "disabled",
         snapshot.temperatureValid ? "reported" : "not_reported");
}

void printHelp() {
  printf("UPS commands:\n");
  printf("  status | telemetry\n");
  printf("  beeper.enable | beeper.disable | beeper.toggle\n");
  printf("  test.battery.start.quick | test.battery.stop\n");
  printf("  shutdown.stop\n");
  printf("  output.off CONFIRM\n");
  printf("  shutdown.return CONFIRM  (accepted only while on battery)\n");
  printf("  led.test\n");
  printf("Timed/deep tests and shutdown.stayoff are disabled: PC qualification did not verify them.\n");
  upsMqttPrintConsoleHelp();
}

void processConsoleLine() {
  consoleLine[consoleLineLength] = '\0';
  char *command = consoleLine;
  while (isspace(static_cast<unsigned char>(*command))) ++command;
  if (*command == '\0') return;
  if (strcmp(command, "help") == 0) printHelp();
  else if (strcmp(command, "status") == 0 || strcmp(command, "telemetry") == 0) printTelemetry();
  else if (strcmp(command, "led.test") == 0) ledControllerRunTest();
  else if (!upsMqttHandleConsoleCommand(command)) runControl(command);
}

void serviceConsole() {
  if (!consoleConfigured) {
    const int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (flags >= 0) fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
    consoleConfigured = true;
    printf("Type help for Advice UPS console commands\n");
  }
  char input[16];
  const ssize_t count = read(STDIN_FILENO, input, sizeof(input));
  if (count <= 0) return;
  for (ssize_t index = 0; index < count; ++index) {
    const char value = input[index];
    if (value == '\r' || value == '\n') {
      processConsoleLine();
      consoleLineLength = 0;
    } else if (consoleLineLength + 1 < sizeof(consoleLine)) {
      consoleLine[consoleLineLength++] = value;
    }
  }
}

}  // namespace

void upsControllerBegin() {
  remoteCommandQueue = xQueueCreate(8, 40);
  telemetry.connected = false;
  telemetry.valid = false;
  setLastError("ups_not_connected");
  ledControllerSetStatus(LedStatus::NoConnection);
  adviceUsbTransportBegin();
  printf("Advice PRV650 controller initialized; expected USB=0665:5161 protocol=Mustek QS\n");
}

void upsControllerUpdate() {
  AdviceUsbMessage message = {};
  while (adviceUsbTransportPopMessage(&message)) processUsbMessage(message);
  if (telemetry.valid && nowMs() - lastStatusAt > 5000) {
    telemetry.valid = false;
    setLastError("telemetry_stale");
    ledControllerSetStatus(LedStatus::NoConnection);
    if (pendingAction != PendingAction::None) finishPending(false, "telemetry_stale");
  }

  char remote[40] = {};
  if (remoteCommandQueue != nullptr && xQueueReceive(remoteCommandQueue, remote, 0) == pdTRUE) {
    runControl(remote);
  }
  if (pendingAction != PendingAction::None && nowMs() - pendingStartedAt > 20000) {
    finishPending(false, "verification_timeout");
  }
  serviceConsole();
  publishTelemetryIfNeeded();
}

void upsControllerGetTelemetry(UpsTelemetrySnapshot *snapshot) {
  if (snapshot == nullptr) return;
  *snapshot = telemetry;
  snapshot->connected = adviceUsbTransportIsConnected();
  snapshot->ageMs = snapshot->valid ? nowMs() - lastStatusAt : 0;
}

void upsControllerQueueRemoteCommand(const char *command) {
  if (remoteCommandQueue == nullptr || command == nullptr) return;
  char queued[40] = {};
  snprintf(queued, sizeof(queued), "%s", command);
  if (xQueueSend(remoteCommandQueue, queued, 0) != pdTRUE) {
    reportCommandResult(command, false, "command_queue_full");
  }
}
