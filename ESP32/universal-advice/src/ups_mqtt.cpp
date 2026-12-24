#include "ups_mqtt.h"

#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <stdlib.h>

#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "mqtt_client.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "led_controller.h"
#include "ups_config.h"

namespace {

constexpr char TAG[] = "ups_mqtt";
constexpr char BASE[] = "tv_advice_ups";
constexpr char DEVICE_ID[] = "tv_advice_ups";
constexpr char AVAILABILITY_TOPIC[] = "tv_advice_ups/available";
constexpr char STATE_TOPIC[] = "tv_advice_ups/state";
constexpr char COMMAND_RESULT_TOPIC[] = "tv_advice_ups/command_result";
constexpr char COMMAND_BEEPER[] = "tv_advice_ups/command/beeper";
constexpr char COMMAND_QUICK_TEST[] = "tv_advice_ups/command/test_quick";
constexpr char COMMAND_TEST_STOP[] = "tv_advice_ups/command/test_stop";
constexpr char COMMAND_STOP[] = "tv_advice_ups/command/shutdown_stop";
constexpr char COMMAND_OUTPUT_OFF[] = "tv_advice_ups/command/output_off";
constexpr char COMMAND_SHUTDOWN_RETURN[] = "tv_advice_ups/command/shutdown_return";

esp_mqtt_client_handle_t mqttClient = nullptr;
bool mqttConnected = false;
bool mqttStarted = false;
volatile bool mqttSessionSetupPending = false;
bool wifiStarted = false;
bool wifiConnected = false;
bool provisioningModeActive = false;
bool configStorageReady = false;
char wifiIpAddress[16] = {};

char wifiSsid[33] = {};
char wifiPassword[65] = {};
char mqttBrokerUri[128] = {};
char mqttUsername[65] = {};
char mqttPassword[65] = {};

constexpr char CONFIG_NAMESPACE[] = "ups_cfg";
constexpr char KEY_WIFI_SSID[] = "wifi_ssid";
constexpr char KEY_WIFI_PASSWORD[] = "wifi_pass";
constexpr char KEY_MQTT_BROKER[] = "mqtt_broker";
constexpr char KEY_MQTT_USERNAME[] = "mqtt_user";
constexpr char KEY_MQTT_PASSWORD[] = "mqtt_pass";
constexpr char SETUP_AP_SSID[] = "TV-Advice-UPS-Setup";
constexpr int64_t WIFI_RETRY_INTERVAL_MS = 10000;
httpd_handle_t setupServer = nullptr;
constexpr size_t MAX_SCANNED_NETWORKS = 20;
char scannedSsids[MAX_SCANNED_NETWORKS][33] = {};
size_t scannedSsidCount = 0;
// wifi_ap_record_t is large on ESP-IDF. Keep the scan buffer out of the
// application task's limited stack; scanForNetworks() runs during startup.
wifi_ap_record_t scannedRecords[MAX_SCANNED_NETWORKS] = {};
int64_t nextWifiRetryMs = 0;

int64_t nowMs() {
  return esp_timer_get_time() / 1000;
}

void mqttEventHandler(void *, esp_event_base_t, int32_t, void *);

bool initConfigStorage() {
  if (configStorageReady) return true;
  esp_err_t result = nvs_flash_init();
  if (result == ESP_ERR_NVS_NO_FREE_PAGES || result == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    nvs_flash_erase();
    result = nvs_flash_init();
  }
  if (result != ESP_OK) {
    printf("NVS initialization failed: %s\n", esp_err_to_name(result));
    return false;
  }
  configStorageReady = true;
  return true;
}

bool readConfigValue(nvs_handle_t handle, const char *key, char *value, size_t valueSize,
                     const char *fallback) {
  size_t length = valueSize;
  const esp_err_t result = nvs_get_str(handle, key, value, &length);
  if (result == ESP_OK) return true;
  strncpy(value, fallback, valueSize - 1);
  value[valueSize - 1] = '\0';
  return false;
}

void loadConfig() {
  wifiSsid[0] = wifiPassword[0] = '\0';
  strncpy(mqttBrokerUri, UPS_MQTT_BROKER_URI, sizeof(mqttBrokerUri) - 1);
  strncpy(mqttUsername, UPS_MQTT_USERNAME, sizeof(mqttUsername) - 1);
  strncpy(mqttPassword, UPS_MQTT_PASSWORD, sizeof(mqttPassword) - 1);
  if (!initConfigStorage()) return;
  nvs_handle_t handle = 0;
  if (nvs_open(CONFIG_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
    strncpy(wifiSsid, UPS_WIFI_SSID, sizeof(wifiSsid) - 1);
    strncpy(wifiPassword, UPS_WIFI_PASSWORD, sizeof(wifiPassword) - 1);
    return;
  }
  readConfigValue(handle, KEY_WIFI_SSID, wifiSsid, sizeof(wifiSsid), UPS_WIFI_SSID);
  readConfigValue(handle, KEY_WIFI_PASSWORD, wifiPassword, sizeof(wifiPassword), UPS_WIFI_PASSWORD);
  readConfigValue(handle, KEY_MQTT_BROKER, mqttBrokerUri, sizeof(mqttBrokerUri), UPS_MQTT_BROKER_URI);
  readConfigValue(handle, KEY_MQTT_USERNAME, mqttUsername, sizeof(mqttUsername), UPS_MQTT_USERNAME);
  readConfigValue(handle, KEY_MQTT_PASSWORD, mqttPassword, sizeof(mqttPassword), UPS_MQTT_PASSWORD);
  nvs_close(handle);
}

bool saveConfigValue(const char *key, const char *value) {
  if (!initConfigStorage()) return false;
  nvs_handle_t handle = 0;
  if (nvs_open(CONFIG_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) return false;
  const esp_err_t result = nvs_set_str(handle, key, value);
  if (result == ESP_OK) nvs_commit(handle);
  nvs_close(handle);
  return result == ESP_OK;
}

void printConfigStatus() {
  printf("Wi-Fi config: ssid=%s saved_in_nvs=yes\n", wifiSsid[0] ? wifiSsid : "<not set>");
  printf("Wi-Fi runtime: %s ip=%s\n", wifiConnected ? "connected" : (wifiStarted ? "starting/disconnected" : "not started"),
         wifiIpAddress[0] ? wifiIpAddress : "<none>");
  printf("MQTT config: broker=%s username=%s password=%s\n",
         mqttBrokerUri[0] ? mqttBrokerUri : "<not set>",
         mqttUsername[0] ? mqttUsername : "<not set>",
         mqttPassword[0] ? "saved" : "<not set>");
  printf("MQTT runtime: %s\n", mqttConnected ? "connected" : "not connected");
  printf("Setup AP: ssid=%s open=yes; open the gateway in a browser\n", SETUP_AP_SSID);
}

void scanForNetworks() {
  scannedSsidCount = 0;
  wifi_scan_config_t scanConfig = {};
  scanConfig.show_hidden = false;
  if (esp_wifi_scan_start(&scanConfig, true) != ESP_OK) {
    printf("Wi-Fi scan failed\n");
    return;
  }
  uint16_t count = 0;
  if (esp_wifi_scan_get_ap_num(&count) != ESP_OK) return;
  uint16_t recordCount = count < MAX_SCANNED_NETWORKS ? count : MAX_SCANNED_NETWORKS;
  if (recordCount > 0 && esp_wifi_scan_get_ap_records(&recordCount, scannedRecords) != ESP_OK) return;
  for (uint16_t i = 0; i < recordCount; ++i) {
    if (scannedRecords[i].ssid[0] == '\0') continue;
    bool duplicate = false;
    for (size_t j = 0; j < scannedSsidCount; ++j) {
      if (strcmp(scannedSsids[j], reinterpret_cast<const char *>(scannedRecords[i].ssid)) == 0) {
        duplicate = true;
        break;
      }
    }
    if (!duplicate && scannedSsidCount < MAX_SCANNED_NETWORKS) {
      strncpy(scannedSsids[scannedSsidCount++], reinterpret_cast<const char *>(scannedRecords[i].ssid),
              sizeof(scannedSsids[0]) - 1);
    }
  }
  printf("Wi-Fi scan found %u networks\n", static_cast<unsigned>(scannedSsidCount));
}

void appendHtml(char *page, size_t pageSize, size_t *used, const char *text) {
  if (*used >= pageSize) return;
  const int written = snprintf(page + *used, pageSize - *used, "%s", text);
  if (written > 0) *used += static_cast<size_t>(written) < pageSize - *used ? written : pageSize - *used - 1;
}

void appendHtmlEscaped(char *page, size_t pageSize, size_t *used, const char *text) {
  for (const char *cursor = text; *cursor != '\0'; ++cursor) {
    switch (*cursor) {
      case '&': appendHtml(page, pageSize, used, "&amp;"); break;
      case '<': appendHtml(page, pageSize, used, "&lt;"); break;
      case '>': appendHtml(page, pageSize, used, "&gt;"); break;
      case '\"': appendHtml(page, pageSize, used, "&quot;"); break;
      default: {
        char character[2] = {*cursor, '\0'};
        appendHtml(page, pageSize, used, character);
        break;
      }
    }
  }
}

void urlDecode(char *value) {
  char *source = value;
  char *target = value;
  while (*source != '\0') {
    if (*source == '+') {
      *target++ = ' ';
      ++source;
    } else if (*source == '%' && isxdigit(static_cast<unsigned char>(source[1])) &&
               isxdigit(static_cast<unsigned char>(source[2]))) {
      auto hex = [](char ch) -> uint8_t {
        if (ch >= '0' && ch <= '9') return static_cast<uint8_t>(ch - '0');
        if (ch >= 'a' && ch <= 'f') return static_cast<uint8_t>(ch - 'a' + 10);
        return static_cast<uint8_t>(ch - 'A' + 10);
      };
      *target++ = static_cast<char>((hex(source[1]) << 4) | hex(source[2]));
      source += 3;
    } else {
      *target++ = *source++;
    }
  }
  *target = '\0';
}

bool readFormValue(char *form, const char *name, char *value, size_t valueSize) {
  const size_t nameLength = strlen(name);
  char *start = strstr(form, name);
  if (start == nullptr || (start != form && start[-1] != '&')) return false;
  start += nameLength;
  char *end = strchr(start, '&');
  const size_t length = static_cast<size_t>(end == nullptr ? strlen(start) : end - start);
  if (length >= valueSize) return false;
  memcpy(value, start, length);
  value[length] = '\0';
  urlDecode(value);
  return true;
}

esp_err_t setupIndexHandler(httpd_req_t *request) {
  constexpr size_t SETUP_PAGE_SIZE = 4096;
  // The HTTP server task has a limited stack. Keep the generated page on the
  // heap; a local 4 KB buffer caused a stack overflow when the page was opened.
  char *page = static_cast<char *>(calloc(1, SETUP_PAGE_SIZE));
  if (page == nullptr) {
    httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    return ESP_ERR_NO_MEM;
  }
  size_t used = 0;
  appendHtml(page, SETUP_PAGE_SIZE, &used,
             "<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
             "<title>TV Advice UPS Wi-Fi setup</title></head><body>"
             "<h1>TV Advice UPS Wi-Fi setup</h1>"
             "<p>Select a detected network or enter the SSID manually. Credentials are stored in ESP32 flash.</p>"
             "<form method='post' action='/save'><label>SSID<br><input name='ssid' list='ssid-list' maxlength='32' required></label>"
             "<datalist id='ssid-list'>");
  for (size_t i = 0; i < scannedSsidCount; ++i) {
    appendHtml(page, SETUP_PAGE_SIZE, &used, "<option value='");
    appendHtmlEscaped(page, SETUP_PAGE_SIZE, &used, scannedSsids[i]);
    appendHtml(page, SETUP_PAGE_SIZE, &used, "'>");
  }
  appendHtml(page, SETUP_PAGE_SIZE, &used,
             "</datalist><br><br><label>Password<br><input name='password' type='password' maxlength='64' required></label>"
             "<br><br><button type='submit'>Save and reboot</button></form>"
             "<p>Setup AP: TV-Advice-UPS-Setup (open network, no password)</p></body></html>");
  httpd_resp_set_type(request, "text/html");
  const esp_err_t result = httpd_resp_send(request, page, used);
  free(page);
  return result;
}

esp_err_t setupSaveHandler(httpd_req_t *request) {
  char form[256] = {};
  const size_t length = request->content_len < sizeof(form) - 1 ? request->content_len : sizeof(form) - 1;
  if (httpd_req_recv(request, form, length) <= 0) {
    httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid form data");
    return ESP_FAIL;
  }
  form[length] = '\0';
  char ssid[33] = {};
  char password[65] = {};
  if (!readFormValue(form, "ssid=", ssid, sizeof(ssid)) ||
      !readFormValue(form, "password=", password, sizeof(password)) ||
      ssid[0] == '\0' || password[0] == '\0') {
    httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "SSID and password are required");
    return ESP_FAIL;
  }
  const bool saved = saveConfigValue(KEY_WIFI_SSID, ssid) && saveConfigValue(KEY_WIFI_PASSWORD, password);
  if (!saved) {
    httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Could not save credentials");
    return ESP_FAIL;
  }
  static const char response[] =
      "<html><body><h1>Saved</h1><p>Wi-Fi credentials saved. The UPS is rebooting now.</p></body></html>";
  httpd_resp_set_type(request, "text/html");
  httpd_resp_send(request, response, HTTPD_RESP_USE_STRLEN);
  vTaskDelay(pdMS_TO_TICKS(500));
  esp_restart();
  return ESP_OK;
}

void startSetupServer() {
  if (setupServer != nullptr) return;
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 80;
  // Some browsers send request headers larger than the ESP-IDF default while
  // connected to a captive-style setup AP.
  config.max_req_hdr_len = 2048;
  if (httpd_start(&setupServer, &config) != ESP_OK) {
    printf("Wi-Fi setup web server failed to start\n");
    return;
  }
  const httpd_uri_t indexUri = {
      .uri = "/", .method = HTTP_GET, .handler = setupIndexHandler, .user_ctx = nullptr};
  const httpd_uri_t saveUri = {
      .uri = "/save", .method = HTTP_POST, .handler = setupSaveHandler, .user_ctx = nullptr};
  httpd_register_uri_handler(setupServer, &indexUri);
  httpd_register_uri_handler(setupServer, &saveUri);
  printf("Wi-Fi setup page: open the access point gateway in a browser\n");
}

void configureAccessPoint() {
  wifi_config_t apConfig = {};
  strncpy(reinterpret_cast<char *>(apConfig.ap.ssid), SETUP_AP_SSID, sizeof(apConfig.ap.ssid));
  apConfig.ap.ssid_len = strlen(SETUP_AP_SSID);
  apConfig.ap.channel = 1;
  apConfig.ap.max_connection = 4;
  apConfig.ap.authmode = WIFI_AUTH_OPEN;
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &apConfig));
}

void publish(const char *topic, const char *payload, int qos = 1, int retain = 0) {
  if (!mqttConnected || mqttClient == nullptr) return;
  const int outboxBefore = esp_mqtt_client_get_outbox_size(mqttClient);
  // Use the non-blocking API so a stalled broker cannot block the application
  // task for network.timeout_ms. The MQTT task owns the actual socket write
  // and acknowledgement processing.
  const int messageId = esp_mqtt_client_enqueue(mqttClient, topic, payload, 0, qos, retain, true);
  const int outboxAfter = esp_mqtt_client_get_outbox_size(mqttClient);
  printf("MQTT enqueue %s: t=%lldms topic=%s msg_id=%d qos=%d retain=%d payload_len=%u outbox=%d->%d\n",
         messageId >= 0 ? "ok" : "failed", nowMs(), topic, messageId, qos, retain,
         static_cast<unsigned>(strlen(payload)), outboxBefore, outboxAfter);
}

void startMqttClient() {
  if (mqttStarted || !wifiConnected || !mqttBrokerUri[0]) return;

  if (mqttClient == nullptr) {
    esp_mqtt_client_config_t config = {};
    config.broker.address.uri = mqttBrokerUri;
    config.credentials.username = mqttUsername;
    config.credentials.authentication.password = mqttPassword;
    // Keep the TCP connection active well before common AP/NAT idle windows.
    // ESP-MQTT sends keepalive traffic at roughly half this interval.
    config.session.keepalive = 30;
    config.network.reconnect_timeout_ms = 10000;
    config.network.timeout_ms = 10000;
    config.session.last_will.topic = AVAILABILITY_TOPIC;
    config.session.last_will.msg = "offline";
    config.session.last_will.qos = 1;
    config.session.last_will.retain = 1;
    mqttClient = esp_mqtt_client_init(&config);
    if (mqttClient == nullptr) {
      printf("MQTT client initialization failed\n");
      return;
    }
    esp_mqtt_client_register_event(mqttClient,
                                   static_cast<esp_mqtt_event_id_t>(ESP_EVENT_ANY_ID),
                                   mqttEventHandler, nullptr);
  }

  mqttStarted = esp_mqtt_client_start(mqttClient) == ESP_OK;
  printf("Wi-Fi connected; MQTT client start=%s\n", mqttStarted ? "ok" : "failed");
}

void publishSensorConfig(const char *objectId, const char *name, const char *templateText,
                         const char *unit, const char *icon) {
  static char topic[128];
  static char payload[1024];
  static char unitFragment[64];
  unitFragment[0] = '\0';
  if (unit[0]) snprintf(unitFragment, sizeof(unitFragment), ",\"unit_of_measurement\":\"%s\"", unit);
  snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/%s/config", DEVICE_ID, objectId);
  snprintf(payload, sizeof(payload),
           "{\"name\":\"%s\",\"object_id\":\"tv_advice_ups_%s\",\"unique_id\":\"%s_%s\",\"state_topic\":\"%s\","
           "\"value_template\":\"%s\",\"availability_topic\":\"%s\","
           "\"device\":{\"identifiers\":[\"%s\"],\"name\":\"TV Advice UPS\","
           "\"manufacturer\":\"Advice\",\"model\":\"Auto-detected\"}%s}",
           name, objectId, DEVICE_ID, objectId, STATE_TOPIC, templateText, AVAILABILITY_TOPIC,
           DEVICE_ID, unitFragment);
  if (icon[0]) {
    // Discovery remains valid without an icon; fixed payloads below provide
    // the icons for the entities that benefit from them.
  }
  publish(topic, payload, 1, 1);
}

void publishDiscovery() {
  publishSensorConfig("model", "Model", "{{ value_json.model }}", "", "mdi:label-outline");
  publishSensorConfig("status", "Status", "{{ value_json.status }}", "", "mdi:power-plug-outline");
  publishSensorConfig("input_voltage", "Input voltage", "{{ value_json.input_voltage }}", "V", "mdi:flash");
  publishSensorConfig("fault_voltage", "Fault voltage", "{{ value_json.fault_voltage }}", "V", "mdi:flash-alert");
  publishSensorConfig("output_voltage", "Output voltage", "{{ value_json.output_voltage }}", "V", "mdi:flash-outline");
  publishSensorConfig("load_percent", "Load", "{{ value_json.load_percent }}", "%", "mdi:gauge");
  publishSensorConfig("frequency", "Frequency", "{{ value_json.frequency }}", "Hz", "mdi:sine-wave");
  publishSensorConfig("battery_voltage", "Battery voltage", "{{ value_json.battery_voltage }}", "V", "mdi:car-battery");
  publishSensorConfig("estimated_battery_charge", "Estimated battery charge", "{{ value_json.estimated_battery_percent }}", "%", "mdi:battery");
  publishSensorConfig("temperature", "Temperature", "{{ value_json.temperature if value_json.temperature is not none else 'unknown' }}", "°C", "mdi:thermometer");
  publishSensorConfig("nominal_voltage", "Nominal input voltage", "{{ value_json.nominal_input_voltage }}", "V", "mdi:flash");
  publishSensorConfig("nominal_current", "Nominal input current", "{{ value_json.nominal_input_current }}", "A", "mdi:current-ac");
  publishSensorConfig("nominal_battery_voltage", "Nominal battery voltage", "{{ value_json.nominal_battery_voltage }}", "V", "mdi:car-battery");
  publishSensorConfig("nominal_frequency", "Nominal frequency", "{{ value_json.nominal_frequency }}", "Hz", "mdi:sine-wave");
  publishSensorConfig("telemetry_valid", "Telemetry valid", "{{ value_json.valid }}", "", "mdi:check-circle-outline");
  publishSensorConfig("telemetry_age", "Telemetry age", "{{ value_json.age_ms }}", "ms", "mdi:clock-outline");
  publishSensorConfig("last_error", "Last error", "{{ value_json.last_error }}", "", "mdi:alert-circle-outline");
  publishSensorConfig("beeper_state", "Beeper state", "{{ value_json.beeper_state }}", "", "mdi:volume-high");

  static char topic[128];
  static char payload[1200];
  snprintf(topic, sizeof(topic), "homeassistant/binary_sensor/%s/connection/config", DEVICE_ID);
  snprintf(payload, sizeof(payload),
           "{\"name\":\"Connection\",\"object_id\":\"tv_advice_ups_connection\",\"unique_id\":\"%s_connection\","
           "\"state_topic\":\"%s\",\"value_template\":\"{{ value_json.connection }}\","
           "\"payload_on\":\"connected\",\"payload_off\":\"disconnected\","
           "\"availability_topic\":\"%s\",\"device_class\":\"connectivity\","
           "\"device\":{\"identifiers\":[\"%s\"],\"name\":\"TV Advice UPS\","
           "\"manufacturer\":\"Advice\",\"model\":\"Auto-detected\"}}",
           DEVICE_ID, STATE_TOPIC, AVAILABILITY_TOPIC, DEVICE_ID);
  publish(topic, payload, 1, 1);

  const char *binarySensors[][4] = {
      {"on_battery", "On battery", "on_battery", "power"},
      {"low_battery", "Low battery", "low_battery", "battery"},
      {"ups_fault", "UPS fault", "ups_fault", "problem"},
      {"test_active", "Battery test active", "test_active", "running"},
      {"shutdown_active", "Output shutdown", "shutdown_active", "problem"},
      {"buck_boost", "Buck/boost active", "buck_boost_active", "running"},
  };
  for (const auto &sensor : binarySensors) {
    snprintf(topic, sizeof(topic), "homeassistant/binary_sensor/%s/%s/config", DEVICE_ID, sensor[0]);
    snprintf(payload, sizeof(payload),
             "{\"name\":\"%s\",\"object_id\":\"tv_advice_ups_%s\",\"unique_id\":\"%s_%s\","
             "\"state_topic\":\"%s\",\"value_template\":\"{{ 'ON' if value_json.%s else 'OFF' }}\","
             "\"payload_on\":\"ON\",\"payload_off\":\"OFF\",\"availability_topic\":\"%s\",\"device_class\":\"%s\","
             "\"device\":{\"identifiers\":[\"%s\"],\"name\":\"TV Advice UPS\",\"manufacturer\":\"Advice\",\"model\":\"Auto-detected\"}}",
             sensor[1], sensor[0], DEVICE_ID, sensor[0], STATE_TOPIC, sensor[2],
             AVAILABILITY_TOPIC, sensor[3], DEVICE_ID);
    publish(topic, payload, 1, 1);
  }

  snprintf(topic, sizeof(topic), "homeassistant/switch/%s/beeper/config", DEVICE_ID);
  snprintf(payload, sizeof(payload),
           "{\"name\":\"Beeper\",\"object_id\":\"tv_advice_ups_beeper_control\",\"unique_id\":\"%s_beeper\","
           "\"state_topic\":\"%s\",\"value_template\":\"{{ value_json.beeper_state }}\","
           "\"state_on\":\"enabled\",\"state_off\":\"disabled\","
           "\"command_topic\":\"%s\",\"payload_on\":\"enable\",\"payload_off\":\"disable\","
           "\"availability_topic\":\"%s\",\"device\":{\"identifiers\":[\"%s\"],"
           "\"name\":\"TV Advice UPS\",\"manufacturer\":\"Advice\",\"model\":\"Auto-detected\"}}",
           DEVICE_ID, STATE_TOPIC, COMMAND_BEEPER, AVAILABILITY_TOPIC, DEVICE_ID);
  publish(topic, payload, 1, 1);

  const char *buttons[][4] = {
      {"quick_test", "Start quick battery test", COMMAND_QUICK_TEST, "start"},
      {"test_stop", "Stop battery test", COMMAND_TEST_STOP, "stop"},
      {"shutdown_stop", "Cancel shutdown / restore output", COMMAND_STOP, "stop"},
  };
  for (const auto &button : buttons) {
    snprintf(topic, sizeof(topic), "homeassistant/button/%s/%s/config", DEVICE_ID, button[0]);
    snprintf(payload, sizeof(payload),
             "{\"name\":\"%s\",\"object_id\":\"tv_advice_ups_%s\",\"unique_id\":\"%s_%s\",\"command_topic\":\"%s\","
             "\"payload_press\":\"%s\",\"availability_topic\":\"%s\","
             "\"device\":{\"identifiers\":[\"%s\"],\"name\":\"TV Advice UPS\","
             "\"manufacturer\":\"Advice\",\"model\":\"Auto-detected\"}}",
             button[1], button[0], DEVICE_ID, button[0], button[2],
             button[3], AVAILABILITY_TOPIC, DEVICE_ID);
    publish(topic, payload, 1, 1);
  }
}

bool mqttTopicEquals(const esp_mqtt_event_handle_t event, const char *expected) {
  return event != nullptr && expected != nullptr &&
         event->topic_len == static_cast<int>(strlen(expected)) &&
         memcmp(event->topic, expected, event->topic_len) == 0;
}

void mqttEventHandler(void *, esp_event_base_t, int32_t eventId, void *eventData) {
  auto *event = static_cast<esp_mqtt_event_handle_t>(eventData);
  if (eventId == MQTT_EVENT_BEFORE_CONNECT) {
    printf("MQTT event: before_connect t=%lldms\n", nowMs());
  } else if (eventId == MQTT_EVENT_CONNECTED) {
    mqttConnected = true;
    ledControllerSetMqttConnected(true);
    mqttSessionSetupPending = true;
    printf("MQTT event: connected t=%lldms session_present=%d; session setup deferred\n",
           nowMs(), event != nullptr ? event->session_present : -1);
  } else if (eventId == MQTT_EVENT_DISCONNECTED) {
    mqttConnected = false;
    ledControllerSetMqttConnected(false);
    printf("MQTT event: disconnected t=%lldms\n", nowMs());
  } else if (eventId == MQTT_EVENT_ERROR && event != nullptr && event->error_handle != nullptr) {
    const auto *error = event->error_handle;
    printf("MQTT event: error t=%lldms type=%d connect_return=%d tls_err=%s tls_stack=%d tls_flags=0x%x sock_errno=%d\n",
           nowMs(),
           static_cast<int>(error->error_type),
           static_cast<int>(error->connect_return_code),
           esp_err_to_name(error->esp_tls_last_esp_err),
           error->esp_tls_stack_err,
           error->esp_tls_cert_verify_flags,
           error->esp_transport_sock_errno);
  } else if (eventId == MQTT_EVENT_ERROR) {
    printf("MQTT event: error t=%lldms without error details\n", nowMs());
  } else if (eventId == MQTT_EVENT_SUBSCRIBED && event != nullptr) {
    printf("MQTT event: subscribed t=%lldms msg_id=%d\n", nowMs(), event->msg_id);
  } else if (eventId == MQTT_EVENT_PUBLISHED && event != nullptr) {
    printf("MQTT event: published t=%lldms msg_id=%d\n", nowMs(), event->msg_id);
  } else if (eventId == MQTT_EVENT_DELETED && event != nullptr) {
    printf("MQTT event: outbox_deleted t=%lldms msg_id=%d\n", nowMs(), event->msg_id);
  } else if (eventId == MQTT_EVENT_DATA && event != nullptr) {
    char payload[32] = {};
    const size_t length = event->data_len < sizeof(payload) - 1 ? event->data_len : sizeof(payload) - 1;
    memcpy(payload, event->data, length);
    payload[length] = '\0';
    if (mqttTopicEquals(event, COMMAND_BEEPER) &&
        (strcmp(payload, "enable") == 0 || strcmp(payload, "disable") == 0)) {
      char command[40];
      snprintf(command, sizeof(command), "beeper.%s", payload);
      upsControllerQueueRemoteCommand(command);
    } else if (mqttTopicEquals(event, COMMAND_QUICK_TEST) && strcmp(payload, "start") == 0) {
      upsControllerQueueRemoteCommand("test.battery.start.quick");
    } else if (mqttTopicEquals(event, COMMAND_TEST_STOP) && strcmp(payload, "stop") == 0) {
      upsControllerQueueRemoteCommand("test.battery.stop");
    } else if (mqttTopicEquals(event, COMMAND_STOP) && strcmp(payload, "stop") == 0) {
      upsControllerQueueRemoteCommand("shutdown.stop");
    } else if (mqttTopicEquals(event, COMMAND_OUTPUT_OFF) && strcmp(payload, "CONFIRM") == 0) {
      upsControllerQueueRemoteCommand("output.off CONFIRM");
    } else if (mqttTopicEquals(event, COMMAND_SHUTDOWN_RETURN) && strcmp(payload, "CONFIRM") == 0) {
      upsControllerQueueRemoteCommand("shutdown.return CONFIRM");
    } else {
      upsMqttPublishCommandResult(payload, false, "invalid_command_or_confirmation");
    }
  }
}

void wifiEventHandler(void *, esp_event_base_t base, int32_t eventId, void *eventData) {
  if (base == WIFI_EVENT && eventId == WIFI_EVENT_STA_START) {
    wifiStarted = true;
    if (!provisioningModeActive) esp_wifi_connect();
  } else if (base == WIFI_EVENT && eventId == WIFI_EVENT_STA_DISCONNECTED) {
    if (provisioningModeActive) return;
    const auto *disconnected = static_cast<const wifi_event_sta_disconnected_t *>(eventData);
    wifiConnected = false;
    mqttConnected = false;
    ledControllerSetMqttConnected(false);
    wifiIpAddress[0] = '\0';
    nextWifiRetryMs = nowMs() + WIFI_RETRY_INTERVAL_MS;
    ledControllerSetWifiConnecting(true);
    printf("Wi-Fi disconnected; reason=%u rssi=%d; retrying\n",
           disconnected != nullptr ? disconnected->reason : 0,
           disconnected != nullptr ? disconnected->rssi : 0);
    esp_wifi_connect();
  } else if (base == IP_EVENT && eventId == IP_EVENT_STA_GOT_IP) {
    wifiConnected = true;
    const auto *gotIp = static_cast<const ip_event_got_ip_t *>(eventData);
    if (gotIp != nullptr) {
      snprintf(wifiIpAddress, sizeof(wifiIpAddress), IPSTR, IP2STR(&gotIp->ip_info.ip));
      printf("Wi-Fi connected; DHCP IP=%s\n", wifiIpAddress);
    }
    ledControllerSetWifiConnecting(false);
    nextWifiRetryMs = nowMs() + WIFI_RETRY_INTERVAL_MS;

    // mqttStarted remains true across a normal Wi-Fi interruption. The MQTT
    // client owns its reconnect cycle, but the Wi-Fi state and LED must be
    // restored every time DHCP succeeds again.
    if (mqttStarted) {
      printf("Wi-Fi connection restored; existing MQTT client will reconnect if needed\n");
      return;
    }
    startMqttClient();
  }
}

}  // namespace

void upsMqttBegin() {
  loadConfig();
  ledControllerSetWifiConnecting(true);
  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  const bool provisioningMode = wifiSsid[0] == '\0';
  provisioningModeActive = provisioningMode;
  if (provisioningMode) {
    esp_netif_create_default_wifi_ap();
  } else {
    esp_netif_create_default_wifi_sta();
  }

  const wifi_init_config_t initConfig = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&initConfig));
  ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifiEventHandler, nullptr));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifiEventHandler, nullptr));
  if (!provisioningMode) {
    wifi_config_t wifiConfig = {};
    strncpy(reinterpret_cast<char *>(wifiConfig.sta.ssid), wifiSsid, sizeof(wifiConfig.sta.ssid));
    strncpy(reinterpret_cast<char *>(wifiConfig.sta.password), wifiPassword, sizeof(wifiConfig.sta.password));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifiConfig));
    printf("Starting station-only connection for saved Wi-Fi configuration\n");
  } else {
    // Scan before starting the AP. A scan in APSTA mode changes channels and
    // can disconnect the client currently entering Wi-Fi credentials.
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    wifiStarted = true;
    printf("No saved Wi-Fi credentials; scanning networks before starting setup AP\n");
    scanForNetworks();
    ESP_ERROR_CHECK(esp_wifi_stop());
    wifiStarted = false;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    configureAccessPoint();
    ESP_ERROR_CHECK(esp_wifi_start());
    wifiStarted = true;
    printf("Setup AP started after scan; client channel is now stable\n");
    startSetupServer();
  }
  if (!provisioningMode) {
    ESP_ERROR_CHECK(esp_wifi_start());
    wifiStarted = true;
  }
}

void upsMqttUpdate() {
  if (provisioningModeActive || !wifiStarted) return;

  const int64_t currentMs = nowMs();
  if (!wifiConnected && currentMs >= nextWifiRetryMs) {
    nextWifiRetryMs = currentMs + WIFI_RETRY_INTERVAL_MS;
    const esp_err_t result = esp_wifi_connect();
    printf("Wi-Fi watchdog retry: %s\n", esp_err_to_name(result));
  }

  if (wifiConnected && !mqttStarted) {
    startMqttClient();
  }

  // MQTT callbacks run on the MQTT task. Do not enqueue the complete
  // discovery set from MQTT_EVENT_CONNECTED: a burst of QoS-1 publishes can
  // fill the outbox before that task gets a chance to process PUBACKs. Run the
  // setup from the application loop so the MQTT task remains free to drain
  // acknowledgements.
  if (wifiConnected && mqttConnected && mqttSessionSetupPending && mqttClient != nullptr) {
    mqttSessionSetupPending = false;
    esp_mqtt_client_subscribe(mqttClient, COMMAND_BEEPER, 1);
    esp_mqtt_client_subscribe(mqttClient, COMMAND_QUICK_TEST, 1);
    esp_mqtt_client_subscribe(mqttClient, COMMAND_TEST_STOP, 1);
    esp_mqtt_client_subscribe(mqttClient, COMMAND_STOP, 1);
    esp_mqtt_client_subscribe(mqttClient, COMMAND_OUTPUT_OFF, 1);
    esp_mqtt_client_subscribe(mqttClient, COMMAND_SHUTDOWN_RETURN, 1);
    publishDiscovery();
    publish(AVAILABILITY_TOPIC, "online", 1, 1);
    printf("MQTT session setup completed; Home Assistant discovery queued\n");
  }
}

void upsMqttPrintConsoleHelp() {
  printf("  wifi.set <ssid> <password>  save Wi-Fi credentials to NVS; reboot to apply\n");
  printf("  wifi.status                  show saved Wi-Fi/MQTT configuration state\n");
  printf("  wifi.clear                   erase saved Wi-Fi credentials from NVS\n");
  printf("  mqtt.broker <uri>              save broker URI to NVS; reboot to apply\n");
  printf("  mqtt.set <username> <password> save MQTT credentials to NVS; reboot to apply\n");
  printf("  mqtt.clear                   erase saved MQTT credentials from NVS\n");
}

bool upsMqttHandleConsoleCommand(const char *command) {
  if (command == nullptr) return false;
  if (strcmp(command, "wifi.status") == 0 || strcmp(command, "mqtt.status") == 0) {
    printConfigStatus();
    return true;
  }
  if (strncmp(command, "mqtt.broker ", 12) == 0) {
    const char *uri = command + 12;
    const bool valid = (strncmp(uri, "mqtt://", 7) == 0 || strncmp(uri, "mqtts://", 8) == 0)
        && strlen(uri) < sizeof(mqttBrokerUri) && strpbrk(uri, " \t\r\n@") == nullptr
        && strlen(uri) > (uri[4] == 's' ? 8U : 7U);
    const bool ok = valid && saveConfigValue(KEY_MQTT_BROKER, uri);
    if (ok) snprintf(mqttBrokerUri, sizeof(mqttBrokerUri), "%s", uri);
    printf("MQTT broker save: %s; reboot required\n", ok ? "ok" : "failed");
    return true;
  }
  if (strcmp(command, "wifi.clear") == 0) {
    const bool ok = saveConfigValue(KEY_WIFI_SSID, "") && saveConfigValue(KEY_WIFI_PASSWORD, "");
    printf("Wi-Fi credentials NVS erase: %s; reboot required\n", ok ? "saved" : "failed");
    return true;
  }
  if (strcmp(command, "mqtt.clear") == 0) {
    const bool ok = saveConfigValue(KEY_MQTT_USERNAME, "") && saveConfigValue(KEY_MQTT_PASSWORD, "");
    printf("MQTT credentials NVS erase: %s; reboot required\n", ok ? "saved" : "failed");
    return true;
  }
  char ssid[33] = {};
  char password[65] = {};
  if (sscanf(command, "wifi.set %32s %64s", ssid, password) == 2) {
    const bool ok = saveConfigValue(KEY_WIFI_SSID, ssid) && saveConfigValue(KEY_WIFI_PASSWORD, password);
    if (ok) {
      strncpy(wifiSsid, ssid, sizeof(wifiSsid) - 1);
      strncpy(wifiPassword, password, sizeof(wifiPassword) - 1);
    }
    printf("Wi-Fi credentials save to NVS: %s; password not displayed; reboot required\n",
           ok ? "ok" : "failed");
    return true;
  }

  char username[65] = {};
  if (sscanf(command, "mqtt.set %64s %64s", username, password) == 2) {
    const bool ok = saveConfigValue(KEY_MQTT_USERNAME, username) &&
                    saveConfigValue(KEY_MQTT_PASSWORD, password);
    if (ok) {
      strncpy(mqttUsername, username, sizeof(mqttUsername) - 1);
      strncpy(mqttPassword, password, sizeof(mqttPassword) - 1);
    }
    printf("MQTT credentials saved to NVS: %s; password not displayed; reboot required\n",
           ok ? "ok" : "failed");
    return true;
  }

  return false;
}

void upsMqttPublishTelemetry(const UpsTelemetrySnapshot &snapshot) {
  // This function is called from the ESP-IDF main task. Keep the large JSON
  // buffer out of that task's limited stack; it is only used for this
  // synchronous publish operation.
  static char payload[1400];
  const char *status = !snapshot.connected ? "OFFLINE" :
                       !snapshot.valid ? "NO_DATA" :
                       snapshot.upsFault ? "FAULT" :
                       snapshot.lowBattery ? "LOW_BATTERY" :
                       snapshot.shutdownActive ? "OUTPUT_OFF" :
                       snapshot.testActive ? "BATTERY_TEST" :
                       snapshot.onBattery ? "ON_BATTERY" : "ONLINE";
  char temperature[24] = "null";
  if (snapshot.temperatureValid) {
    snprintf(temperature, sizeof(temperature), "%.1f", snapshot.temperatureTenths / 10.0);
  }
  snprintf(payload, sizeof(payload),
           "{\"model\":\"%s\",\"connection\":\"%s\",\"status\":\"%s\",\"valid\":%s,"
           "\"input_voltage\":%.1f,\"fault_voltage\":%.1f,\"output_voltage\":%.1f,"
           "\"load_percent\":%u,\"frequency\":%.1f,\"battery_voltage\":%.2f,"
           "\"estimated_battery_percent\":%u,\"temperature\":%s,"
           "\"on_battery\":%s,\"low_battery\":%s,\"buck_boost_active\":%s,"
           "\"ups_fault\":%s,\"line_interactive\":%s,\"test_active\":%s,"
           "\"shutdown_active\":%s,\"beeper_state\":\"%s\",\"ratings_valid\":%s,"
           "\"nominal_input_voltage\":%.1f,\"nominal_input_current\":%.1f,"
           "\"nominal_battery_voltage\":%.2f,\"nominal_frequency\":%.1f,"
           "\"last_error\":\"%s\",\"age_ms\":%u}",
           snapshot.model[0] ? snapshot.model : "Unknown",
           snapshot.connected ? "connected" : "disconnected",
           status,
           snapshot.valid ? "true" : "false",
           snapshot.inputVoltageTenths / 10.0, snapshot.faultVoltageTenths / 10.0,
           snapshot.outputVoltageTenths / 10.0, snapshot.loadPercent,
           snapshot.frequencyTenths / 10.0, snapshot.batteryVoltageHundredths / 100.0,
           snapshot.estimatedBatteryPercent, temperature,
           snapshot.onBattery ? "true" : "false", snapshot.lowBattery ? "true" : "false",
           snapshot.buckBoostActive ? "true" : "false", snapshot.upsFault ? "true" : "false",
           snapshot.lineInteractive ? "true" : "false", snapshot.testActive ? "true" : "false",
           snapshot.shutdownActive ? "true" : "false",
           snapshot.beeperEnabled ? "enabled" : "disabled",
           snapshot.ratingsValid ? "true" : "false",
           snapshot.nominalInputVoltageTenths / 10.0,
           snapshot.nominalInputCurrentTenths / 10.0,
           snapshot.nominalBatteryVoltageHundredths / 100.0,
           snapshot.nominalFrequencyTenths / 10.0,
           snapshot.lastError, static_cast<unsigned>(snapshot.ageMs));
  publish(STATE_TOPIC, payload, 1, 1);
}

void upsMqttPublishCommandResult(const char *command, bool success, const char *detail) {
  char payload[192];
  snprintf(payload, sizeof(payload), "{\"command\":\"%s\",\"success\":%s,\"detail\":\"%s\"}",
           command, success ? "true" : "false", detail);
  publish(COMMAND_RESULT_TOPIC, payload, 1, 0);
}
