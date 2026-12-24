#pragma once

#include <stdint.h>

constexpr uint32_t UPS_TELEMETRY_INTERVAL_MS = 1000;

// Numeric telemetry must change by more than this percentage from the last
// published reading before it is considered an MQTT change event. All UPS
// telemetry snapshots share the minimum publication window so transient HID
// errors or state changes cannot fill the MQTT outbox.
constexpr uint32_t UPS_MQTT_CHANGE_THRESHOLD_PERCENT = 1;

// Coalesce numeric MQTT changes so that the latest snapshot is published no
// more often than once per 10 seconds.
constexpr uint32_t UPS_MQTT_MIN_PUBLISH_INTERVAL_MS = 10000;

// During a mains outage or battery test, publish complete state often enough
// for Home Assistant to show the battery response live.
constexpr uint32_t UPS_MQTT_POWER_EVENT_INTERVAL_MS = 2000;

// Publish a complete retained snapshot at least this often even when the UPS
// values remain stable.
constexpr uint32_t UPS_MQTT_HEARTBEAT_INTERVAL_MS = 60000;

// Fill these values locally before uploading. They intentionally remain empty
// in source control so Wi-Fi and broker credentials are not committed.
#define UPS_WIFI_SSID ""
#define UPS_WIFI_PASSWORD ""
#define UPS_MQTT_BROKER_URI ""
#define UPS_MQTT_USERNAME ""
#define UPS_MQTT_PASSWORD ""

