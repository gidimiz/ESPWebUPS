# Advice AIN850 Network

The previously observed host-side NUT configuration used the `blazer_usb`
driver and a MEC bridge. This is not an ESP32 implementation or proof of
compatibility with the AIN650-3 control mapping.

For a host-side installation, identify the device using the host's USB and NUT
tools, check the installed NUT driver's supported devices, and configure the
matching driver locally. Verify read-only readings before enabling controls.
