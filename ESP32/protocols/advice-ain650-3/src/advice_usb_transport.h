#pragma once

#include <stddef.h>
#include <stdint.h>

enum class AdviceUsbMessageType : uint8_t {
  Connected,
  Disconnected,
  Reply,
  CommandSent,
  Error,
};

struct AdviceUsbMessage {
  AdviceUsbMessageType type;
  char command[16];
  char response[80];
  char detail[80];
};

void adviceUsbTransportBegin();
bool adviceUsbTransportIsConnected();
bool adviceUsbTransportQueueCommand(const char *command, bool expectReply);
bool adviceUsbTransportPopMessage(AdviceUsbMessage *message);

