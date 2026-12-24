# Home Assistant reference

## Dashboard preview

![Illustrative UPS dashboard with fictional readings](ups-dashboard-preview.svg)

This illustration uses fictional readings and generic labels. The actual layout depends on your Home Assistant theme and configuration.

These examples are adapted from the UPS dashboard and battery-test automations. They contain generic entity IDs and require local mapping.

## Dashboard

Use `ups-dashboard.yaml` as a complete dashboard configuration, or copy its view into a dashboard using the Home Assistant raw configuration editor. Replace every `*.ups_*` entity ID with the corresponding entity in your own registry. The example uses built-in history graphs in place of custom chart cards. The history cards expect a battery health sensor with `health`, `trend_summary` and `table` attributes, and a power event sensor with `retained_events` and `table` attributes. Remove these cards if those sensors are not available.

## Battery tests

Merge the entries in `ups-battery-test.yaml` into your automations configuration. Both start disabled. Map the entities and verify their states and service domains first. The optional schedule presses the test button only while the connection is on, the UPS reports online, and no test or battery operation is active. Confirm the UPS supports a quick test and the attached load can tolerate it before enabling. The transition logger writes to the Home Assistant logbook. Enable recorder history for the voltage, charge and load sensors to review the test in detail.

The live installation also uses local scripts for sampled test history and buzzer handling. These depend on local services and are intentionally omitted. Configure your own notifications and logging if needed. A quick test cannot establish full battery capacity or runtime.

## Mapping

Find the actual entities in Home Assistant Settings → Devices & services → Entities. Map connection, status, state code, test active, on battery, charge, voltage, load, buzzer and control buttons. MQTT and NUT integrations may expose different domains or capabilities. Adjust actions accordingly. Never enable shutdown controls without verifying model-specific behavior and protecting attached loads.
