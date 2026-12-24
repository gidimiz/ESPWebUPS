#pragma once

#include "ups_mqtt.h"

// Eaton 5E 650i USB communication uses USB HID Power Device, not UART.
// The expected USB identity is VID 0x0463 and PID 0xffff.

void upsControllerBegin();
void upsControllerUpdate();
void upsControllerGetTelemetry(UpsTelemetrySnapshot *snapshot);
