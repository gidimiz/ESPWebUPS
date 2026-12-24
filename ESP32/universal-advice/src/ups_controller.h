#pragma once

#include "ups_mqtt.h"

// Advice PRV650: USB 0665:5161, Cypress HID bridge, Mustek QS protocol.
void upsControllerBegin();
void upsControllerUpdate();
void upsControllerGetTelemetry(UpsTelemetrySnapshot *snapshot);

