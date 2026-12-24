#include "advice_protocol.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

void setError(char *error, size_t errorSize, const char *message) {
  if (error == nullptr || errorSize == 0) return;
  snprintf(error, errorSize, "%s", message);
}

bool parseFixedNumber(const char *text, size_t from, size_t to,
                      double minimum, double maximum, double *value) {
  if (text == nullptr || value == nullptr || to < from || to - from + 1 >= 16) return false;
  char field[16] = {};
  memcpy(field, text + from, to - from + 1);
  char *end = nullptr;
  errno = 0;
  const double parsed = strtod(field, &end);
  while (end != nullptr && *end == ' ') ++end;
  if (errno != 0 || end == field || (end != nullptr && *end != '\0') ||
      !isfinite(parsed) || parsed < minimum || parsed > maximum) {
    return false;
  }
  *value = parsed;
  return true;
}

uint16_t roundedUnsigned(double value, double scale) {
  return static_cast<uint16_t>(value * scale + 0.5);
}

bool validateSeparators(const char *reply, const size_t *positions, size_t count) {
  for (size_t index = 0; index < count; ++index) {
    if (reply[positions[index]] != ' ') return false;
  }
  return true;
}

}  // namespace

bool adviceParseStatus(const char *reply, AdviceStatus *status,
                       char *error, size_t errorSize) {
  if (status == nullptr) return false;
  *status = {};
  if (reply == nullptr) {
    setError(error, errorSize, "null_status_reply");
    return false;
  }
  const size_t length = strlen(reply);
  if (length != 47 || reply[0] != '(' || reply[46] != '\r') {
    setError(error, errorSize, "status_length_or_framing");
    return false;
  }
  constexpr size_t separators[] = {6, 12, 18, 22, 27, 32, 37};
  if (!validateSeparators(reply, separators, sizeof(separators) / sizeof(separators[0]))) {
    setError(error, errorSize, "status_separator");
    return false;
  }
  for (size_t position = 38; position <= 45; ++position) {
    if (reply[position] != '0' && reply[position] != '1') {
      setError(error, errorSize, "status_bits");
      return false;
    }
  }

  double input = 0, fault = 0, output = 0, load = 0, frequency = 0, battery = 0;
  if (!parseFixedNumber(reply, 1, 5, 0, 300, &input) ||
      !parseFixedNumber(reply, 7, 11, 0, 300, &fault) ||
      !parseFixedNumber(reply, 13, 17, 0, 300, &output) ||
      !parseFixedNumber(reply, 19, 21, 0, 100, &load) ||
      !parseFixedNumber(reply, 23, 26, 0, 70, &frequency) ||
      !parseFixedNumber(reply, 28, 31, 0, 100, &battery)) {
    setError(error, errorSize, "status_numeric_field");
    return false;
  }

  status->inputVoltageTenths = roundedUnsigned(input, 10);
  status->faultVoltageTenths = roundedUnsigned(fault, 10);
  status->outputVoltageTenths = roundedUnsigned(output, 10);
  status->loadPercent = static_cast<uint8_t>(roundedUnsigned(load, 1));
  status->frequencyTenths = roundedUnsigned(frequency, 10);
  status->batteryVoltageHundredths = roundedUnsigned(battery, 100);
  if (strncmp(reply + 33, "--.-", 4) != 0) {
    double temperature = 0;
    if (!parseFixedNumber(reply, 33, 36, -99, 200, &temperature)) {
      setError(error, errorSize, "status_temperature");
      return false;
    }
    status->temperatureValid = true;
    status->temperatureTenths = static_cast<int16_t>(temperature * 10 + (temperature >= 0 ? 0.5 : -0.5));
  }

  status->onBattery = reply[38] == '1';
  status->lowBattery = reply[39] == '1';
  status->buckBoostActive = reply[40] == '1';
  status->upsFault = reply[41] == '1';
  status->lineInteractive = reply[42] == '1';
  status->testActive = reply[43] == '1';
  status->shutdownActive = reply[44] == '1';
  status->beeperEnabled = reply[45] == '1';
  snprintf(status->raw, sizeof(status->raw), "%s", reply);
  status->valid = true;
  setError(error, errorSize, "");
  return true;
}

bool adviceParseRatings(const char *reply, AdviceRatings *ratings,
                        char *error, size_t errorSize) {
  if (ratings == nullptr) return false;
  *ratings = {};
  if (reply == nullptr) {
    setError(error, errorSize, "null_ratings_reply");
    return false;
  }
  const size_t length = strlen(reply);
  if (length != 22 || reply[0] != '#' || reply[21] != '\r') {
    setError(error, errorSize, "ratings_length_or_framing");
    return false;
  }
  constexpr size_t separators[] = {6, 10, 16};
  if (!validateSeparators(reply, separators, sizeof(separators) / sizeof(separators[0]))) {
    setError(error, errorSize, "ratings_separator");
    return false;
  }
  double input = 0, current = 0, battery = 0, frequency = 0;
  if (!parseFixedNumber(reply, 1, 5, 80, 300, &input) ||
      !parseFixedNumber(reply, 7, 9, 0, 100, &current) ||
      !parseFixedNumber(reply, 11, 15, 1, 100, &battery) ||
      !parseFixedNumber(reply, 17, 20, 40, 70, &frequency)) {
    setError(error, errorSize, "ratings_numeric_field");
    return false;
  }
  ratings->inputVoltageTenths = roundedUnsigned(input, 10);
  ratings->inputCurrentTenths = roundedUnsigned(current, 10);
  ratings->batteryVoltageHundredths = roundedUnsigned(battery, 100);
  ratings->frequencyTenths = roundedUnsigned(frequency, 10);
  snprintf(ratings->raw, sizeof(ratings->raw), "%s", reply);
  ratings->valid = true;
  setError(error, errorSize, "");
  return true;
}

uint8_t adviceEstimateBatteryPercent(uint16_t batteryVoltageHundredths) {
  // Same documented estimate used by the existing PRV650 project. This is
  // not a UPS-reported charge value and must be labelled as an estimate.
  constexpr uint16_t low = 1050;
  constexpr uint16_t high = 1370;
  if (batteryVoltageHundredths <= low) return 0;
  if (batteryVoltageHundredths >= high) return 100;
  return static_cast<uint8_t>(((batteryVoltageHundredths - low) * 100U) / (high - low));
}

