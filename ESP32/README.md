# Firmware projects

The supported starting point is `universal-advice`. It combines the Advice
Cypress and MEC transports in one build. It handles one USB device at a time.

The other firmware folders are historical references for protocol investigation.
They have separate MQTT contracts and require independent configuration and
hardware validation. The Eaton driver has not been merged into the unified build.

The AIN850 Network reference describes the host-side NUT configuration.
Its shared MEC identity does not establish ESP32 compatibility.
