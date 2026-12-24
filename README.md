# ESPWebUPS

ESP32-S3 USB host firmware that reports UPS telemetry to Home Assistant over MQTT.
The unified Advice build is in [ESP32/universal-advice](ESP32/universal-advice/README.md).
It selects a USB transport at connection time and handles one UPS at a time.
It publishes retained state, availability and Home Assistant MQTT discovery.

## Compatibility

| UPS | Implementation |
| --- | --- |
| Advice PRV650 | Cypress HID bridge using the QS protocol |
| Advice AIN650-3 | MEC indexed USB string transport using Q1-style replies |
| Advice AIN850 Network | Previously configured through host-side NUT; the shared USB identity does not establish compatibility |
| Eaton 5E650I | Separate legacy firmware; not supported by the unified Advice build |

Generic USB bridge identifiers cannot reliably identify the retail model.
Use read-only telemetry to qualify a device before enabling controls. Commands
and battery estimates require model-specific validation. Shutdown controls can
interrupt power to attached equipment.

## Build and connect

Build the PlatformIO environment in the unified project using the board and
flash configuration documented there. Configure Wi-Fi and MQTT locally.
See [AI_HOME_ASSISTANT.md](AI_HOME_ASSISTANT.md) for setup and verification.
Never commit credentials, network addresses, device dumps or local backups.

## Home Assistant examples

See the [dashboard and battery-test reference](home-assistant/README.md).
