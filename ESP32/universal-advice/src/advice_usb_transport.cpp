#include "advice_usb_transport.h"
#include "advice_protocol.h"

#include <stdio.h>
#include <string.h>
#include <ctype.h>

#include "esp_err.h"
#include "esp_intr_alloc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "usb/usb_helpers.h"
#include "usb/usb_host.h"

namespace {

constexpr uint16_t ADVICE_VENDOR_ID = 0x0665;
constexpr uint16_t ADVICE_PRODUCT_ID = 0x5161;
constexpr uint8_t ADVICE_INTERFACE = 0;
constexpr size_t MAX_STRING_DESCRIPTOR_SIZE = 255;
constexpr uint8_t USB_DESC_TYPE_STRING = 0x03;
constexpr uint16_t USB_LANG_EN_US = 0x0409;
constexpr size_t CONTROL_BUFFER_SIZE = sizeof(usb_setup_packet_t) + MAX_STRING_DESCRIPTOR_SIZE;
enum class Transport { None, Cypress, MecString };
Transport transport = Transport::None;
bool mecStatusValid = false;
bool mecRatingsValid = false;
bool mecControlQualified = false;
char detectedModel[48] = {};
constexpr uint8_t ADVICE_ENDPOINT_IN = 0x81;
constexpr size_t REPORT_SIZE = 8;
constexpr uint32_t QUERY_TIMEOUT_MS = 3000;
constexpr uint32_t POLL_INTERVAL_MS = 1000;
constexpr size_t MAX_STALE_REPORTS = 10;

struct UsbReport {
  size_t length;
  uint8_t data[REPORT_SIZE];
};

struct CommandRequest {
  char command[16];
  bool expectReply;
};

usb_host_client_handle_t clientHandle = nullptr;
usb_device_handle_t deviceHandle = nullptr;
usb_transfer_t *inputTransfer = nullptr;
usb_transfer_t *controlTransfer = nullptr;
QueueHandle_t reportQueue = nullptr;
QueueHandle_t commandQueue = nullptr;
QueueHandle_t messageQueue = nullptr;
SemaphoreHandle_t hostReady = nullptr;
volatile bool connected = false;
volatile bool inputTransferActive = false;
volatile bool controlTransferDone = false;
volatile bool controlTransferSucceeded = false;
volatile bool deviceGone = false;
volatile uint8_t pendingDeviceAddress = 0;
bool interfaceClaimed = false;
uint32_t nextPollAt = 0;

uint32_t nowMs() {
  return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

void queueMessage(AdviceUsbMessageType type, const char *command,
                  const char *response, const char *detail) {
  if (messageQueue == nullptr) return;
  AdviceUsbMessage message = {};
  message.type = type;
  if (command != nullptr) {
    size_t length = strcspn(command, "\r");
    if (length >= sizeof(message.command)) length = sizeof(message.command) - 1;
    memcpy(message.command, command, length);
  }
  if (response != nullptr) snprintf(message.response, sizeof(message.response), "%s", response);
  if (detail != nullptr) snprintf(message.detail, sizeof(message.detail), "%s", detail);
  xQueueSend(messageQueue, &message, 0);
}

void inputTransferCallback(usb_transfer_t *transfer) {
  inputTransferActive = false;
  if (transfer->status == USB_TRANSFER_STATUS_COMPLETED && transfer->actual_num_bytes > 0) {
    UsbReport report = {};
    report.length = transfer->actual_num_bytes > static_cast<int>(REPORT_SIZE)
                        ? REPORT_SIZE : static_cast<size_t>(transfer->actual_num_bytes);
    memcpy(report.data, transfer->data_buffer, report.length);
    xQueueSend(reportQueue, &report, 0);
  }
  if (connected && !deviceGone) {
    transfer->num_bytes = REPORT_SIZE;
    const esp_err_t result = usb_host_transfer_submit(transfer);
    if (result == ESP_OK) {
      inputTransferActive = true;
    } else {
      char detail[80];
      snprintf(detail, sizeof(detail), "interrupt_resubmit:%s", esp_err_to_name(result));
      queueMessage(AdviceUsbMessageType::Error, nullptr, nullptr, detail);
    }
  }
}

void controlTransferCallback(usb_transfer_t *transfer) {
  // For control-OUT transfers, successful completion is authoritative. Some
  // host-controller implementations report only the data-stage byte count in
  // actual_num_bytes while num_bytes also includes the setup packet.
  controlTransferSucceeded = transfer->status == USB_TRANSFER_STATUS_COMPLETED;
  controlTransferDone = true;
}

void clientEventCallback(const usb_host_client_event_msg_t *event, void *) {
  if (event->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
    printf("USB Host event: new device address=%u\n", event->new_dev.address);
    if (pendingDeviceAddress == 0 && deviceHandle == nullptr) {
      pendingDeviceAddress = event->new_dev.address;
    }
  } else if (event->event == USB_HOST_CLIENT_EVENT_DEV_GONE &&
             event->dev_gone.dev_hdl == deviceHandle) {
    printf("USB Host event: Advice device disconnected\n");
    connected = false;
    deviceGone = true;
  }
}

void pumpClientEvents(uint32_t waitMs) {
  if (clientHandle != nullptr) {
    usb_host_client_handle_events(clientHandle, pdMS_TO_TICKS(waitMs));
  }
}

bool waitForControlTransfer(uint32_t timeoutMs) {
  const uint32_t started = nowMs();
  while (!controlTransferDone && !deviceGone && nowMs() - started < timeoutMs) {
    pumpClientEvents(10);
  }
  return controlTransferDone && controlTransferSucceeded;
}

bool readStringDescriptor(uint8_t index, char *response, size_t responseSize) {
  if (!connected || deviceHandle == nullptr || controlTransfer == nullptr ||
      response == nullptr || responseSize < 2) {
    return false;
  }
  response[0] = '\0';
  memset(controlTransfer->data_buffer, 0, controlTransfer->data_buffer_size);
  auto *setup = reinterpret_cast<usb_setup_packet_t *>(controlTransfer->data_buffer);
  setup->bmRequestType = 0x80;  // Device-to-host, standard, device.
  setup->bRequest = 0x06;       // GET_DESCRIPTOR.
  setup->wValue = static_cast<uint16_t>((USB_DESC_TYPE_STRING << 8) | index);
  setup->wIndex = USB_LANG_EN_US;
  setup->wLength = MAX_STRING_DESCRIPTOR_SIZE;
  controlTransfer->device_handle = deviceHandle;
  controlTransfer->bEndpointAddress = 0;
  controlTransfer->num_bytes = CONTROL_BUFFER_SIZE;
  controlTransfer->callback = controlTransferCallback;
  controlTransfer->context = nullptr;
  controlTransferDone = false;
  controlTransferSucceeded = false;
  const esp_err_t result = usb_host_transfer_submit_control(clientHandle, controlTransfer);
  if (result != ESP_OK || !waitForControlTransfer(QUERY_TIMEOUT_MS)) return false;

  const int totalBytes = controlTransfer->actual_num_bytes;
  const int dataBytes = totalBytes - static_cast<int>(sizeof(usb_setup_packet_t));
  const uint8_t *descriptor = controlTransfer->data_buffer + sizeof(usb_setup_packet_t);
  if (dataBytes < 2 || descriptor[1] != USB_DESC_TYPE_STRING || descriptor[0] < 4 ||
      descriptor[0] > dataBytes || (descriptor[0] & 1) != 0) {
    return false;
  }

  size_t used = 0;
  for (size_t offset = 2; offset + 1 < descriptor[0]; offset += 2) {
    const uint8_t low = descriptor[offset];
    const uint8_t high = descriptor[offset + 1];
    if (high != 0 || (low < 0x20 && low != '\r') || low > 0x7e) return false;
    if (used + 1 >= responseSize) return false;
    response[used++] = static_cast<char>(low);
    response[used] = '\0';
    if (low == '\r') return true;
  }
  return used > 0;
}


bool sendControlChunk(const uint8_t *data) {
  if (!connected || deviceHandle == nullptr || controlTransfer == nullptr) return false;
  memset(controlTransfer->data_buffer, 0, controlTransfer->data_buffer_size);
  auto *setup = reinterpret_cast<usb_setup_packet_t *>(controlTransfer->data_buffer);
  setup->bmRequestType = 0x21;  // Host-to-device, class, interface.
  setup->bRequest = 0x09;      // HID SET_REPORT.
  setup->wValue = 0x0200;      // Output report, report ID 0.
  setup->wIndex = ADVICE_INTERFACE;
  setup->wLength = REPORT_SIZE;
  memcpy(controlTransfer->data_buffer + sizeof(usb_setup_packet_t), data, REPORT_SIZE);
  controlTransfer->device_handle = deviceHandle;
  controlTransfer->bEndpointAddress = 0;
  controlTransfer->num_bytes = sizeof(usb_setup_packet_t) + REPORT_SIZE;
  controlTransfer->callback = controlTransferCallback;
  controlTransfer->context = nullptr;
  controlTransferDone = false;
  controlTransferSucceeded = false;
  const esp_err_t result = usb_host_transfer_submit_control(clientHandle, controlTransfer);
  if (result != ESP_OK) return false;
  return waitForControlTransfer(5000);
}

bool drainStaleReports() {
  UsbReport report = {};
  size_t count = 0;
  while (xQueueReceive(reportQueue, &report, 0) == pdTRUE) {
    ++count;
    if (count > MAX_STALE_REPORTS) {
      queueMessage(AdviceUsbMessageType::Error, nullptr, nullptr, "input_endpoint_stayed_busy");
      return false;
    }
  }
  return true;
}

bool sendCommandBytes(const char *command) {
  if (command == nullptr || !drainStaleReports()) return false;
  const size_t length = strlen(command);
  if (length == 0 || length >= sizeof(CommandRequest::command)) return false;
  for (size_t offset = 0; offset < length; offset += REPORT_SIZE) {
    uint8_t chunk[REPORT_SIZE] = {};
    size_t count = length - offset;
    if (count > REPORT_SIZE) count = REPORT_SIZE;
    memcpy(chunk, command + offset, count);
    if (!sendControlChunk(chunk)) return false;
  }
  return true;
}

bool readReply(char *response, size_t responseSize) {
  if (response == nullptr || responseSize < 2) return false;
  response[0] = '\0';
  size_t used = 0;
  const uint32_t started = nowMs();
  while (!deviceGone && nowMs() - started < QUERY_TIMEOUT_MS) {
    pumpClientEvents(10);
    UsbReport report = {};
    while (xQueueReceive(reportQueue, &report, 0) == pdTRUE) {
      for (size_t index = 0; index < report.length; ++index) {
        const uint8_t value = report.data[index];
        if (value == 0) continue;
        if (used + 1 >= responseSize) return false;
        response[used++] = static_cast<char>(value);
        response[used] = '\0';
        if (value == '\r') return true;
      }
    }
  }
  return false;
}

void executeRequest(const CommandRequest &request) {
  if (transport == Transport::MecString) {
    uint8_t index = 0;
    if (request.expectReply) {
      if (strcmp(request.command, "QS\r") == 0) index = 3;
      else if (strcmp(request.command, "F\r") == 0) index = 13;
    } else {
      // Preserve the previously deployed MEC0003 control mapping only for
      // the same USB product and after valid status and rating replies.
      if (mecControlQualified && mecStatusValid && mecRatingsValid) {
        uint8_t controlIndex = 0;
        if (strcmp(request.command, "Q\r") == 0) controlIndex = 7;
        else if (strcmp(request.command, "T\r") == 0) controlIndex = 4;
        else if (strcmp(request.command, "CT\r") == 0) controlIndex = 11;
        else if (strcmp(request.command, "C\r") == 0) {
          char reply[80] = {};
          if (readStringDescriptor(26, reply, sizeof(reply)) &&
              readStringDescriptor(42, reply, sizeof(reply))) {
            queueMessage(AdviceUsbMessageType::CommandSent, request.command, nullptr,
                         "descriptor_command_completed");
            return;
          }
        } else if (strcmp(request.command, "S.2R0003\r") == 0) controlIndex = 24;
        if (controlIndex) {
          char reply[80] = {};
          if (readStringDescriptor(controlIndex, reply, sizeof(reply))) {
            queueMessage(AdviceUsbMessageType::CommandSent, request.command, nullptr,
                         "descriptor_command_completed");
            return;
          }
        }
      }
      queueMessage(AdviceUsbMessageType::Error, request.command, nullptr,
                   "mec_control_unqualified_or_failed");
      return;
    }
    char response[80] = {};
    if (index && readStringDescriptor(index, response, sizeof(response))) {
      char error[64] = {};
      if (index == 3) {
        AdviceStatus parsed = {};
        mecStatusValid = adviceParseStatus(response, &parsed, error, sizeof(error));
      } else {
        AdviceRatings parsed = {};
        mecRatingsValid = adviceParseRatings(response, &parsed, error, sizeof(error));
      }
      queueMessage(AdviceUsbMessageType::Reply, request.command, response, "ok");
    } else {
      if (index == 3) mecStatusValid = false;
      if (index == 13) mecRatingsValid = false;
      queueMessage(AdviceUsbMessageType::Error, request.command, nullptr,
                   "mec_descriptor_read_failed");
    }
    return;
  }
  if (transport != Transport::Cypress || !sendCommandBytes(request.command)) {
    queueMessage(AdviceUsbMessageType::Error, request.command, nullptr, "send_failed");
    return;
  }
  if (request.expectReply) {
    char response[80] = {};
    if (readReply(response, sizeof(response))) {
      queueMessage(AdviceUsbMessageType::Reply, request.command, response, "ok");
    } else {
      queueMessage(AdviceUsbMessageType::Error, request.command, response, "reply_timeout_or_overflow");
    }
  } else {
    const uint32_t until = nowMs() + 250;
    while (!deviceGone && nowMs() < until) pumpClientEvents(10);
    drainStaleReports();
    queueMessage(AdviceUsbMessageType::CommandSent, request.command, nullptr, "transport_completed");
  }
}

bool validateDeviceAndEndpoint() {
  const usb_device_desc_t *deviceDescriptor = nullptr;
  if (usb_host_get_device_descriptor(deviceHandle, &deviceDescriptor) != ESP_OK ||
      deviceDescriptor == nullptr ||
      !((deviceDescriptor->idVendor == ADVICE_VENDOR_ID && deviceDescriptor->idProduct == ADVICE_PRODUCT_ID) ||
        (deviceDescriptor->idVendor == 0x0001 && deviceDescriptor->idProduct == 0x0000))) {
    return false;
  }
  const usb_config_desc_t *config = nullptr;
  if (usb_host_get_active_config_descriptor(deviceHandle, &config) != ESP_OK || config == nullptr) {
    return false;
  }
  int offset = 0;
  const usb_intf_desc_t *interfaceDescriptor =
      usb_parse_interface_descriptor(config, ADVICE_INTERFACE, 0, &offset);
  if (interfaceDescriptor == nullptr || interfaceDescriptor->bInterfaceClass != USB_CLASS_HID) {
    return false;
  }
  transport = deviceDescriptor->idVendor == ADVICE_VENDOR_ID
                  ? Transport::Cypress : Transport::MecString;
  offset = 0;
  const usb_ep_desc_t *endpoint = usb_parse_endpoint_descriptor_by_address(
      config, ADVICE_INTERFACE, 0, ADVICE_ENDPOINT_IN, &offset);
  return endpoint != nullptr && USB_EP_DESC_GET_XFERTYPE(endpoint) == USB_TRANSFER_TYPE_INTR &&
         endpoint->wMaxPacketSize == REPORT_SIZE;
}

void identifyModel() {
  detectedModel[0] = '\0';
  mecControlQualified = false;
  char product[64] = {};
  usb_device_info_t info = {};
  if (usb_host_device_info(deviceHandle, &info) == ESP_OK &&
      info.str_desc_product != nullptr) {
    const usb_str_desc_t *desc = info.str_desc_product;
    size_t count = desc->bLength >= 2 ? (desc->bLength - 2) / 2 : 0;
    if (count >= sizeof(product)) count = sizeof(product) - 1;
    for (size_t i = 0; i < count; ++i) {
      if (desc->wData[i] > 127) break;
      product[i] = static_cast<char>(desc->wData[i]);
    }
  }
  if (!product[0]) {
    const usb_device_desc_t *device = nullptr;
    if (usb_host_get_device_descriptor(deviceHandle, &device) == ESP_OK &&
        device != nullptr && device->iProduct != 0) {
      readStringDescriptor(device->iProduct, product, sizeof(product));
    }
  }
  for (size_t i = 0; product[i]; ++i) {
    product[i] = static_cast<char>(toupper(static_cast<unsigned char>(product[i])));
  }
  {
    // The legacy firmware used this profile for MEC0003. It identifies a
    // transport family, not a specific retail model.
    if (transport == Transport::MecString && strcmp(product, "MEC0003") == 0) {
      mecControlQualified = true;
    }
    if (strstr(product, "AIN650-3")) {
      snprintf(detectedModel, sizeof(detectedModel), "Advice AIN650-3");
      mecControlQualified = transport == Transport::MecString;
    } else if (strstr(product, "AIN850-3")) {
      snprintf(detectedModel, sizeof(detectedModel), "Advice AIn850-3");
    } else if (strstr(product, "PRV650")) {
      snprintf(detectedModel, sizeof(detectedModel), "Advice PRV650");
    }
  }
  if (!detectedModel[0]) {
    snprintf(detectedModel, sizeof(detectedModel), "%s",
             transport == Transport::Cypress ? "Advice QS 0665:5161" :
             strcmp(product, "MEC0003") == 0 ? "MEC0003 Q1 (model unknown)" :
                                               "USB 0001:0000 (model unknown)");
  }
}

void closeDevice() {
  if (deviceHandle == nullptr) return;
  connected = false;
  transport = Transport::None;
  mecStatusValid = false;
  mecRatingsValid = false;
  mecControlQualified = false;
  if (interfaceClaimed) {
    usb_host_interface_release(clientHandle, deviceHandle, ADVICE_INTERFACE);
    interfaceClaimed = false;
  }
  usb_host_device_close(clientHandle, deviceHandle);
  deviceHandle = nullptr;
  pendingDeviceAddress = 0;
  deviceGone = false;
  inputTransferActive = false;
  if (reportQueue != nullptr) xQueueReset(reportQueue);
  queueMessage(AdviceUsbMessageType::Disconnected, nullptr, nullptr, "usb_disconnected");
}

void openPendingDevice() {
  const uint8_t address = pendingDeviceAddress;
  pendingDeviceAddress = 0;
  if (address == 0 || deviceHandle != nullptr) return;
  if (usb_host_device_open(clientHandle, address, &deviceHandle) != ESP_OK) {
    deviceHandle = nullptr;
    return;
  }
  if (!validateDeviceAndEndpoint()) {
    usb_host_device_close(clientHandle, deviceHandle);
    deviceHandle = nullptr;
    queueMessage(AdviceUsbMessageType::Error, nullptr, nullptr, "unsupported_usb_device");
    return;
  }
  if (usb_host_interface_claim(clientHandle, deviceHandle, ADVICE_INTERFACE, 0) != ESP_OK) {
    usb_host_device_close(clientHandle, deviceHandle);
    deviceHandle = nullptr;
    queueMessage(AdviceUsbMessageType::Error, nullptr, nullptr, "interface_claim_failed");
    return;
  }
  interfaceClaimed = true;
  const size_t controlSize = transport == Transport::MecString
      ? CONTROL_BUFFER_SIZE : sizeof(usb_setup_packet_t) + REPORT_SIZE;
  if (controlTransfer != nullptr && controlTransfer->data_buffer_size < controlSize) {
    usb_host_transfer_free(controlTransfer);
    controlTransfer = nullptr;
  }
  if (controlTransfer == nullptr &&
      usb_host_transfer_alloc(controlSize, 0, &controlTransfer) != ESP_OK) {
    closeDevice();
    return;
  }
  connected = true;
  deviceGone = false;
  nextPollAt = nowMs();
  if (transport == Transport::Cypress) {
    if (inputTransfer == nullptr &&
        usb_host_transfer_alloc(REPORT_SIZE, 0, &inputTransfer) != ESP_OK) {
      closeDevice();
      return;
    }
    inputTransfer->device_handle = deviceHandle;
    inputTransfer->bEndpointAddress = ADVICE_ENDPOINT_IN;
    inputTransfer->num_bytes = REPORT_SIZE;
    inputTransfer->callback = inputTransferCallback;
    inputTransfer->context = nullptr;
    if (usb_host_transfer_submit(inputTransfer) != ESP_OK) {
      closeDevice();
      return;
    }
    inputTransferActive = true;
  }
  identifyModel();
  queueMessage(AdviceUsbMessageType::Connected, nullptr, nullptr, detectedModel);
  CommandRequest ratings = {};
  snprintf(ratings.command, sizeof(ratings.command), "F\r");
  ratings.expectReply = true;
  xQueueSendToFront(commandQueue, &ratings, 0);
}

void hostDaemonTask(void *) {
  usb_host_config_t config = {};
  config.skip_phy_setup = false;
  config.intr_flags = ESP_INTR_FLAG_LEVEL1;
  const esp_err_t result = usb_host_install(&config);
  if (result != ESP_OK) {
    char detail[80];
    snprintf(detail, sizeof(detail), "usb_host_install:%s", esp_err_to_name(result));
    queueMessage(AdviceUsbMessageType::Error, nullptr, nullptr, detail);
    vTaskDelete(nullptr);
  }
  printf("USB Host library installed: internal PHY, root port powered logically\n");
  xSemaphoreGive(hostReady);
  while (true) {
    uint32_t flags = 0;
    const esp_err_t eventResult = usb_host_lib_handle_events(portMAX_DELAY, &flags);
    if (eventResult != ESP_OK) {
      printf("USB Host library event error: %s\n", esp_err_to_name(eventResult));
    }
  }
}

void clientTask(void *) {
  xSemaphoreTake(hostReady, portMAX_DELAY);
  usb_host_client_config_t config = {};
  config.is_synchronous = false;
  config.max_num_event_msg = 8;
  config.async.client_event_callback = clientEventCallback;
  config.async.callback_arg = nullptr;
  if (usb_host_client_register(&config, &clientHandle) != ESP_OK) {
    queueMessage(AdviceUsbMessageType::Error, nullptr, nullptr, "usb_client_register_failed");
    vTaskDelete(nullptr);
  }
  usb_host_lib_info_t info = {};
  const esp_err_t infoResult = usb_host_lib_info(&info);
  printf("USB Host client registered: info=%s devices=%u clients=%u\n",
         esp_err_to_name(infoResult), static_cast<unsigned>(info.num_devices),
         static_cast<unsigned>(info.num_clients));
  while (true) {
    pumpClientEvents(20);
    if (deviceGone) closeDevice();
    if (pendingDeviceAddress != 0 && deviceHandle == nullptr) openPendingDevice();
    if (!connected) continue;

    CommandRequest request = {};
    if (xQueueReceive(commandQueue, &request, 0) == pdTRUE) {
      executeRequest(request);
      nextPollAt = nowMs() + 500;
    } else if (nowMs() >= nextPollAt) {
      CommandRequest poll = {};
      snprintf(poll.command, sizeof(poll.command), "QS\r");
      poll.expectReply = true;
      executeRequest(poll);
      nextPollAt = nowMs() + POLL_INTERVAL_MS;
    }
  }
}

}  // namespace

void adviceUsbTransportBegin() {
  reportQueue = xQueueCreate(16, sizeof(UsbReport));
  commandQueue = xQueueCreate(8, sizeof(CommandRequest));
  messageQueue = xQueueCreate(16, sizeof(AdviceUsbMessage));
  hostReady = xSemaphoreCreateBinary();
  if (reportQueue == nullptr || commandQueue == nullptr || messageQueue == nullptr || hostReady == nullptr) {
    printf("USB Host initialization failed: transport allocation\n");
    return;
  }
  const BaseType_t daemonCreated =
      xTaskCreatePinnedToCore(hostDaemonTask, "usb_host_daemon", 4096, nullptr, 2, nullptr, 0);
  const BaseType_t clientCreated =
      xTaskCreatePinnedToCore(clientTask, "advice_usb", 6144, nullptr, 3, nullptr, 0);
  printf("USB Host tasks created: daemon=%s client=%s\n",
         daemonCreated == pdPASS ? "yes" : "no", clientCreated == pdPASS ? "yes" : "no");
}

bool adviceUsbTransportIsConnected() {
  return connected;
}

bool adviceUsbTransportQueueCommand(const char *command, bool expectReply) {
  if (commandQueue == nullptr || command == nullptr || strlen(command) >= sizeof(CommandRequest::command)) {
    return false;
  }
  CommandRequest request = {};
  snprintf(request.command, sizeof(request.command), "%s", command);
  request.expectReply = expectReply;
  return xQueueSend(commandQueue, &request, 0) == pdTRUE;
}

bool adviceUsbTransportPopMessage(AdviceUsbMessage *message) {
  return message != nullptr && messageQueue != nullptr &&
         xQueueReceive(messageQueue, message, 0) == pdTRUE;
}
