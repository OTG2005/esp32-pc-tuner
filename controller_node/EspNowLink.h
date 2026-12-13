#pragma once

#include <stddef.h>
#include <stdint.h>

// Small ESP-NOW transport used by both boards. Router-independent: the LED
// node needs no Wi-Fi credentials. Received packets are copied into a bounded
// FreeRTOS queue from the Wi-Fi task and drained by the Arduino loop.
namespace espnow_link {

constexpr size_t MAX_PAYLOAD = 64; // matches node_protocol::MAX_PACKET_BYTES

struct Packet {
  uint8_t mac[6];
  uint8_t length;
  uint8_t data[MAX_PAYLOAD];
};

// Wi-Fi must already be started (STA, AP or AP+STA). Safe to call repeatedly.
bool begin(size_t queueDepth = 8);
bool started();

// Unicast (with MAC-level acknowledgement and retries) and broadcast sends.
// Peers are added automatically on the interface that is currently active.
bool send(const uint8_t mac[6], const uint8_t *data, size_t length);
bool broadcast(const uint8_t *data, size_t length);

// Non-blocking: returns true and fills `out` when a packet was waiting.
bool receive(Packet &out);

// Current Wi-Fi primary channel; setChannel is for a node that is not
// connected to a router (the LED node while it scans for the controller).
uint8_t channel();
bool setChannel(uint8_t channel);

uint32_t droppedPackets();
uint32_t sendFailures();
void formatMac(const uint8_t mac[6], char out[18]);

} // namespace espnow_link
