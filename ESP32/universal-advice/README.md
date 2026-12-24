# Unified Advice firmware

The firmware runs on an ESP32-S3 as a USB host. It polls the connected UPS,
parses status and rating replies, estimates battery charge, and publishes
telemetry and MQTT discovery for Home Assistant. It also provides a serial
console and local Wi-Fi provisioning.

## Transport selection

The Cypress transport sends QS commands through HID reports. The MEC transport
reads indexed USB string descriptors. The firmware selects a transport using
the USB identity and interface descriptors. A shared bridge identity does not
identify the UPS model. The MEC control mapping was inherited from the tested
AIN650-3 and is not validated for every device using that bridge.

Only one USB device is managed at a time. The AIN850 Network has a separate
host-side NUT reference and needs independent qualification for ESP use.
The legacy Eaton implementation is separate from this firmware.

## Build

The PlatformIO environment specifies ESP-IDF, QIO flash and OPI PSRAM.
Verify the board matches the profile before building and uploading.

```text
platformio run
platformio run --target upload --upload-port <confirmed-port>
```

Run these commands from this directory. Do not upload until the port and board
are confirmed. Use the serial console `help` command for configuration.
Set the broker locally with `mqtt.broker <uri>`. Wi-Fi and MQTT credentials
are saved in NVS. Keep credentials out of source control.

## MQTT

The state and availability topics are `tv_advice_ups/state` and
`tv_advice_ups/available`. Command results use
`tv_advice_ups/command_result`. Discovery uses the Home Assistant MQTT
discovery prefix. These identifiers preserve the existing integration contract.
Read the discovery payloads to find the actual entity IDs in your installation.

Power controls and battery tests can interrupt attached equipment. Verify the
exact model and its command behavior before use. Immediate output-off is not
implemented for the MEC transport. Shutdown-return is a distinct operation.

See [the integration guide](../../AI_HOME_ASSISTANT.md) for verification and
Home Assistant updates.
