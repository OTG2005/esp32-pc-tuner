#include "EspNowLink.h"

#include <atomic>
#include <esp_idf_version.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <stdio.h>
#include <string.h>

namespace espnow_link {
namespace {

const uint8_t BROADCAST_MAC[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
QueueHandle_t rxQueue = nullptr;
bool ready = false;
std::atomic<uint32_t> dropped{0};
std::atomic<uint32_t> failures{0};

// In setup-hotspot-only mode the STA interface is disabled, so ESP-NOW must
// use the AP interface; otherwise STA follows the router's channel.
wifi_interface_t activeInterface() {
  wifi_mode_t mode = WIFI_MODE_NULL;
  if (esp_wifi_get_mode(&mode) != ESP_OK) return WIFI_IF_STA;
  return mode == WIFI_MODE_AP ? WIFI_IF_AP : WIFI_IF_STA;
}

void handleReceive(const uint8_t *mac, const uint8_t *data, int length) {
  if (!rxQueue || !mac || !data || length <= 0 ||
      length > static_cast<int>(MAX_PAYLOAD)) {
    dropped.fetch_add(1);
    return;
  }
  Packet packet;
  memcpy(packet.mac, mac, sizeof(packet.mac));
  packet.length = static_cast<uint8_t>(length);
  memcpy(packet.data, data, static_cast<size_t>(length));
  if (xQueueSend(rxQueue, &packet, 0) != pdTRUE) dropped.fetch_add(1);
}

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
void onReceive(const esp_now_recv_info_t *info, const uint8_t *data, int length) {
  handleReceive(info ? info->src_addr : nullptr, data, length);
}
#else
void onReceive(const uint8_t *mac, const uint8_t *data, int length) {
  handleReceive(mac, data, length);
}
#endif

bool ensurePeer(const uint8_t mac[6]) {
  const wifi_interface_t interface = activeInterface();
  esp_now_peer_info_t peer;
  memset(&peer, 0, sizeof(peer));
  if (esp_now_get_peer(mac, &peer) == ESP_OK) {
    if (peer.ifidx == interface) return true;
    peer.ifidx = interface;
    peer.channel = 0; // 0 = whatever channel the interface is on now
    return esp_now_mod_peer(&peer) == ESP_OK;
  }
  memset(&peer, 0, sizeof(peer));
  memcpy(peer.peer_addr, mac, 6);
  peer.channel = 0;
  peer.ifidx = interface;
  peer.encrypt = false;
  const esp_err_t result = esp_now_add_peer(&peer);
  return result == ESP_OK || result == ESP_ERR_ESPNOW_EXIST;
}

bool transmit(const uint8_t mac[6], const uint8_t *data, size_t length) {
  if (!ready || !data || length == 0 || length > MAX_PAYLOAD) return false;
  if (!ensurePeer(mac) || esp_now_send(mac, data, length) != ESP_OK) {
    failures.fetch_add(1);
    return false;
  }
  return true;
}

} // namespace

bool begin(size_t queueDepth) {
  if (ready) return true;
  if (!rxQueue) rxQueue = xQueueCreate(queueDepth ? queueDepth : 1, sizeof(Packet));
  if (!rxQueue) return false;
  if (esp_now_init() != ESP_OK) return false;
  if (esp_now_register_recv_cb(onReceive) != ESP_OK) {
    esp_now_deinit();
    return false;
  }
  ready = true;
  return ensurePeer(BROADCAST_MAC);
}

bool started() { return ready; }

bool send(const uint8_t mac[6], const uint8_t *data, size_t length) {
  if (!mac) return false;
  return transmit(mac, data, length);
}

bool broadcast(const uint8_t *data, size_t length) {
  return transmit(BROADCAST_MAC, data, length);
}

bool receive(Packet &out) {
  return rxQueue && xQueueReceive(rxQueue, &out, 0) == pdTRUE;
}

uint8_t channel() {
  uint8_t primary = 0;
  wifi_second_chan_t secondary = WIFI_SECOND_CHAN_NONE;
  if (esp_wifi_get_channel(&primary, &secondary) != ESP_OK) return 0;
  return primary;
}

bool setChannel(uint8_t value) {
  return esp_wifi_set_channel(value, WIFI_SECOND_CHAN_NONE) == ESP_OK;
}

uint32_t droppedPackets() { return dropped.load(); }
uint32_t sendFailures() { return failures.load(); }

void formatMac(const uint8_t mac[6], char out[18]) {
  snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2],
           mac[3], mac[4], mac[5]);
}

} // namespace espnow_link
