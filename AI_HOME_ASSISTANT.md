# Home Assistant and ESP32 integration guide

## Establish the environment

Read the root README and the unified firmware source before making changes.
Ask the operator for the target board, verified serial port, board memory
configuration and access to their Home Assistant and MQTT installation.
Obtain connection details from the operator or their authorized tools.
Never infer addresses, credentials, entity IDs or device identities.
Keep these values outside the repository and redact logs before sharing them.

## Update the ESP32

1. Confirm the board and serial port. Check that the PlatformIO environment
   matches its flash and PSRAM wiring. Preserve the existing firmware and
   configuration using the operator's approved backup process.
2. Build from `ESP32/universal-advice` using the environment declared in
   `platformio.ini`. Review build errors and warnings before uploading.
3. Upload only to the confirmed port using PlatformIO's upload target.
   Do not erase NVS. Verify a successful boot and inspect the serial log.
4. Use the console help for local provisioning. Set the broker URI with
   `mqtt.broker <uri>`, and use `mqtt.set <username> <password>` if required.
   Configure Wi-Fi through the setup page or `wifi.set <ssid> <password>`.
   Reboot to apply saved settings. Avoid recording credentials in logs or
   shell history. The setup access point is open, so use it only in a trusted
   environment. Its address is reported by the device.
5. Connect the UPS to the USB host port with suitable power and wiring.
   Check valid telemetry and the detected transport. A generic bridge name
   does not prove the UPS model. Do not issue power or battery-test commands
   during routine verification.

## Update Home Assistant

1. Use the authorized Home Assistant connector or operator-provided access.
   Check the MQTT integration is connected to the same broker. Enable MQTT
   discovery if needed and permitted by the operator.
2. Inspect the device and entities created by discovery. Read their actual
   entity IDs from the registry. Verify availability, status and measurements
   against the serial telemetry. Discovery is retained on the broker.
3. Back up the affected dashboard or configuration before editing it.
   Update cards and automations using the discovered IDs. Use the operator's
   naming and placement preferences. Do not copy IDs from another installation.
4. Validate configuration with the available Home Assistant tools. Reload
   only the affected integration or configuration when required and authorized.
   Verify the dashboard and entity updates. Record changes and rollback steps
   in the operator's private environment.

## Troubleshooting

Check USB host power, cable and interface selection if telemetry is invalid.
Check Wi-Fi, broker connectivity, authentication and discovery if entities
are missing. The unified firmware supports one USB device at a time.
Do not infer model compatibility from USB IDs or send unverified commands.
For shutdown controls, require model-specific validation and explicit operator
approval with the attached load protected.
