#pragma once

#include <stdint.h>

struct UpsTelemetrySnapshot {
  bool valid;
  bool connected;
  uint8_t rawLoadPercent;
  uint8_t adjustedLoadPercent;
  uint8_t rawBatteryField;
  uint16_t inputVoltage;
  uint16_t outputVoltage;
  uint16_t frequencyTenths;
  uint16_t nominalPower;
  uint8_t nominalFrequency;
  uint8_t nominalVoltage;
  uint8_t beeperValue;
  uint32_t ageMs;
  char lastError[64];
};

void upsMqttBegin();
void upsMqttUpdate();
bool upsMqttHandleConsoleCommand(const char *command);
void upsMqttPrintConsoleHelp();
void upsMqttPublishTelemetry(const UpsTelemetrySnapshot &snapshot);
void upsMqttPublishCommandResult(const char *command, bool success, const char *detail);

// Called by the MQTT event task; execution is deferred to the main loop.
void upsControllerQueueRemoteCommand(const char *command);
