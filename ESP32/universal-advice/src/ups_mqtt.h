#pragma once

#include <stdint.h>

struct UpsTelemetrySnapshot {
  bool valid;
  bool connected;
  uint16_t inputVoltageTenths;
  uint16_t faultVoltageTenths;
  uint16_t outputVoltageTenths;
  uint8_t loadPercent;
  uint16_t frequencyTenths;
  uint16_t batteryVoltageHundredths;
  uint8_t estimatedBatteryPercent;
  bool temperatureValid;
  int16_t temperatureTenths;
  bool onBattery;
  bool lowBattery;
  bool buckBoostActive;
  bool upsFault;
  bool lineInteractive;
  bool testActive;
  bool shutdownActive;
  bool beeperEnabled;
  bool ratingsValid;
  uint16_t nominalInputVoltageTenths;
  uint16_t nominalInputCurrentTenths;
  uint16_t nominalBatteryVoltageHundredths;
  uint16_t nominalFrequencyTenths;
  uint32_t ageMs;
  char model[48];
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
