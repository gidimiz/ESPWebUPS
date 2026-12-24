#include "advice_usb_transport.h"

#include <stdio.h>
#include <string.h>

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

// The Advice AIN650-3 enumerates as the generic MEC0003 USB device. Its data
// channel is a USB string descriptor request, not the Cypress HID output
// report transport used by the previous Advice PRV650 firmware.
constexpr uint16_t ADVICE_VENDOR_ID = 0x0001;
constexpr uint16_t ADVICE_PRODUCT_ID = 0x0000;
constexpr uint8_t ADVICE_INTERFACE = 0;
constexpr uint8_t USB_DESC_TYPE_STRING = 0x03;
constexpr uint16_t USB_LANG_EN_US = 0x0409;
constexpr size_t MAX_STRING_DESCRIPTOR_SIZE = 255;
constexpr size_t CONTROL_BUFFER_SIZE = sizeof(usb_setup_packet_t) + MAX_STRING_DESCRIPTOR_SIZE;
constexpr uint32_t QUERY_TIMEOUT_MS = 3000;
constexpr uint32_t POLL_INTERVAL_MS = 1000;

struct CommandRequest {
  char command[16];
  bool expectReply;
};

usb_host_client_handle_t clientHandle = nullptr;
usb_device_handle_t deviceHandle = nullptr;
usb_transfer_t *controlTransfer = nullptr;
QueueHandle_t commandQueue = nullptr;
QueueHandle_t messageQueue = nullptr;
SemaphoreHandle_t hostReady = nullptr;
volatile bool connected = false;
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

void controlTransferCallback(usb_transfer_t *transfer) {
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
    printf("USB Host event: Advice AIN650-3 disconnected\n");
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

bool queryIndexForReadCommand(const char *command, uint8_t *index) {
  if (command == nullptr || index == nullptr) return false;
  if (strcmp(command, "QS\r") == 0) {
    *index = 3;
    return true;
  }
  if (strcmp(command, "F\r") == 0) {
    *index = 13;
    return true;
  }
  return false;
}

bool sendVerifiedControl(const char *command) {
  // These indexes have been exercised against this connected AIN650-3. The
  // remaining shutdown mappings are deliberately rejected until qualified.
  if (strcmp(command, "Q\r") == 0) {
    char reply[80] = {};
    return readStringDescriptor(7, reply, sizeof(reply));
  }
  if (strcmp(command, "T\r") == 0) {
    char reply[80] = {};
    return readStringDescriptor(4, reply, sizeof(reply));
  }
  if (strcmp(command, "CT\r") == 0) {
    char reply[80] = {};
    return readStringDescriptor(11, reply, sizeof(reply));
  }
  if (strcmp(command, "C\r") == 0) {
    char reply[80] = {};
    // Cancel both documented shutdown modes. Index 26 cancelled the pending
    // return shutdown and index 42 restored output after stay-off on this UPS.
    return readStringDescriptor(26, reply, sizeof(reply)) &&
           readStringDescriptor(42, reply, sizeof(reply));
  }
  if (strcmp(command, "S.2R0003\r") == 0) {
    char reply[80] = {};
    // Verified on battery: this shuts output off after about 30 seconds and
    // restores it automatically after AC returns. This differs from the
    // PRV650's two-second delay but preserves return-after-AC semantics.
    return readStringDescriptor(24, reply, sizeof(reply));
  }
  return false;
}

void executeRequest(const CommandRequest &request) {
  if (request.expectReply) {
    uint8_t index = 0;
    char response[80] = {};
    if (!queryIndexForReadCommand(request.command, &index)) {
      queueMessage(AdviceUsbMessageType::Error, request.command, nullptr,
                   "unsupported_ain650_read_command");
      return;
    }
    if (readStringDescriptor(index, response, sizeof(response))) {
      queueMessage(AdviceUsbMessageType::Reply, request.command, response, "ok");
    } else {
      queueMessage(AdviceUsbMessageType::Error, request.command, response,
                   "string_descriptor_read_failed");
    }
    return;
  }

  if (sendVerifiedControl(request.command)) {
    queueMessage(AdviceUsbMessageType::CommandSent, request.command, nullptr,
                 "descriptor_command_completed");
  } else {
    queueMessage(AdviceUsbMessageType::Error, request.command, nullptr,
                 "ain650_control_unverified_or_failed");
  }
}

bool validateDevice() {
  const usb_device_desc_t *deviceDescriptor = nullptr;
  if (usb_host_get_device_descriptor(deviceHandle, &deviceDescriptor) != ESP_OK ||
      deviceDescriptor == nullptr || deviceDescriptor->idVendor != ADVICE_VENDOR_ID ||
      deviceDescriptor->idProduct != ADVICE_PRODUCT_ID) {
    return false;
  }
  const usb_config_desc_t *config = nullptr;
  if (usb_host_get_active_config_descriptor(deviceHandle, &config) != ESP_OK || config == nullptr) {
    return false;
  }
  int offset = 0;
  const usb_intf_desc_t *interfaceDescriptor =
      usb_parse_interface_descriptor(config, ADVICE_INTERFACE, 0, &offset);
  return interfaceDescriptor != nullptr && interfaceDescriptor->bInterfaceClass == USB_CLASS_HID;
}

void closeDevice() {
  if (deviceHandle == nullptr) return;
  connected = false;
  if (interfaceClaimed) {
    usb_host_interface_release(clientHandle, deviceHandle, ADVICE_INTERFACE);
    interfaceClaimed = false;
  }
  usb_host_device_close(clientHandle, deviceHandle);
  deviceHandle = nullptr;
  pendingDeviceAddress = 0;
  deviceGone = false;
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
  if (!validateDevice()) {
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
  if (controlTransfer == nullptr &&
      usb_host_transfer_alloc(CONTROL_BUFFER_SIZE, 0, &controlTransfer) != ESP_OK) {
    closeDevice();
    return;
  }
  connected = true;
  deviceGone = false;
  nextPollAt = nowMs();
  queueMessage(AdviceUsbMessageType::Connected, nullptr, nullptr, "0001:0000 MEC0003");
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
  commandQueue = xQueueCreate(8, sizeof(CommandRequest));
  messageQueue = xQueueCreate(16, sizeof(AdviceUsbMessage));
  hostReady = xSemaphoreCreateBinary();
  if (commandQueue == nullptr || messageQueue == nullptr || hostReady == nullptr) {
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
