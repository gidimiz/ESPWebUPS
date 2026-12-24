#pragma once

#include <stddef.h>
#include <stdint.h>

struct AdviceStatus {
  bool valid;
  uint16_t inputVoltageTenths;
  uint16_t faultVoltageTenths;
  uint16_t outputVoltageTenths;
  uint8_t loadPercent;
  uint16_t frequencyTenths;
  uint16_t batteryVoltageHundredths;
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
  char raw[64];
};

struct AdviceRatings {
  bool valid;
  uint16_t inputVoltageTenths;
  uint16_t inputCurrentTenths;
  uint16_t batteryVoltageHundredths;
  uint16_t frequencyTenths;
  char raw[32];
};

bool adviceParseStatus(const char *reply, AdviceStatus *status,
                       char *error, size_t errorSize);
bool adviceParseRatings(const char *reply, AdviceRatings *ratings,
                        char *error, size_t errorSize);
uint8_t adviceEstimateBatteryPercent(uint16_t batteryVoltageHundredths);

