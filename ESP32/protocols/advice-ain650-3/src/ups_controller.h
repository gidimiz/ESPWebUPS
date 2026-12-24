#pragma once

#include "ups_mqtt.h"

// Advice AIN650-3: USB 0001:0000 MEC0003; telemetry via HID string descriptors.
void upsControllerBegin();
void upsControllerUpdate();
void upsControllerGetTelemetry(UpsTelemetrySnapshot *snapshot);

