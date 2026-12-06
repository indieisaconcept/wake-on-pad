// SPDX-License-Identifier: MIT
// Copyright (c) 2026 indieisaconcept
// Portions adapted from amdydesign/switch2-waker (MIT) and FreeTHX/wakepsx-on-bt (MIT).
// See THIRD_PARTY_LICENSES.

#include "wake_on_pad.h"

#include "esphome/core/log.h"
#include "esphome/core/application.h"
#include "esphome/core/hal.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

#include "esp_bt.h"
#include "esp_mac.h"
#include "esp_chip_info.h"
#include "esp_efuse.h"
#include "esp_flash.h"
#include "esp_private/esp_clk.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

namespace esphome {
namespace wake_on_pad {

static const char *const TAG = "wake_on_pad";

// Timings (see FreeTHX/wakepsx-on-bt for the PSX values).
static constexpr uint32_t BT_SETTLE_MS = 100;        // after deinit, before re-spoofing
static constexpr uint32_t VHCI_WARMUP_MS = 200;      // no "ready" event in VHCI mode
static constexpr uint32_t VHCI_TX_POLL_MS = 10;
static constexpr int VHCI_TX_POLL_MAX = 50;
static constexpr uint32_t PSX_PAGE_TIMEOUT_MS = 6000;  // BT page timeout is 5.12 s
static constexpr uint32_t STATUS_RESET_MS = 5000;
static constexpr uint32_t POWER_REPLY_TIMEOUT_MS = 2000;
static constexpr uint8_t POWER_MISSES_FOR_OFF = 2;  // one lost UDP reply shouldn't flip to Off
static constexpr uint16_t HCI_BR_PACKET_TYPE = 0xCC18;  // DM1|DH1|DM3|DH3|DM5|DH5

// HCI opcodes
static constexpr uint16_t OP_RESET = 0x0C03;
static constexpr uint16_t OP_SET_EVENT_MASK = 0x0C01;
static constexpr uint16_t OP_CREATE_CONN = 0x0405;
static constexpr uint16_t OP_LE_SET_ADV_PARAMS = 0x2006;
static constexpr uint16_t OP_LE_SET_ADV_DATA = 0x2008;
static constexpr uint16_t OP_LE_SET_ADV_ENABLE = 0x200A;
static constexpr uint16_t OP_LE_SET_SCAN_PARAMS = 0x200B;
static constexpr uint16_t OP_LE_SET_SCAN_ENABLE = 0x200C;

// HCI events
static constexpr uint8_t EVT_CONN_COMPLETE = 0x03;
static constexpr uint8_t EVT_CMD_COMPLETE = 0x0E;
static constexpr uint8_t EVT_CMD_STATUS = 0x0F;
static constexpr uint8_t EVT_LE_META = 0x3E;
static constexpr uint8_t LE_ADV_REPORT = 0x02;

WakeOnPad *WakeOnPad::instance_ = nullptr;

static const esp_vhci_host_callback_t VHCI_CALLBACKS = {
    .notify_host_send_available = WakeOnPad::vhci_send_available_,
    .notify_host_recv = WakeOnPad::vhci_recv_,
};

static std::string fmt_mac(const uint8_t m[6]) {
  char b[18];
  snprintf(b, sizeof(b), "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
  return b;
}

// ---------------------------------------------------------------------------
// Parsing helpers
// ---------------------------------------------------------------------------

std::string WakeOnPad::status_code(const std::string &label) {
  std::string out;
  for (char ch : label) {
    if (std::isalnum((unsigned char) ch)) {
      out += (char) std::toupper((unsigned char) ch);
    } else if (!out.empty() && out.back() != '_') {
      out += '_';
    }
  }
  while (!out.empty() && out.back() == '_')
    out.pop_back();
  return out;
}

bool WakeOnPad::parse_mac(const std::string &s, uint8_t out[6]) {
  unsigned v[6];
  char tail;
  if (sscanf(s.c_str(), "%x:%x:%x:%x:%x:%x%c", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &tail) != 6)
    return false;
  uint8_t all_or = 0, all_and = 0xFF;
  for (int i = 0; i < 6; i++) {
    if (v[i] > 255)
      return false;
    out[i] = (uint8_t) v[i];
    all_or |= out[i];
    all_and &= out[i];
  }
  // Reject zero, broadcast and multicast addresses.
  return all_or != 0 && all_and != 0xFF && (out[0] & 0x01) == 0;
}

static std::vector<uint8_t> parse_hex(const std::string &s) {
  std::string t, h;
  for (char c : s)
    t += (char) tolower((unsigned char) c);
  size_t p;
  while ((p = t.find("0x")) != std::string::npos)
    t.erase(p, 2);
  for (char c : t)
    if (isxdigit((unsigned char) c))
      h += c;
  std::vector<uint8_t> o;
  for (size_t i = 0; i + 1 < h.size(); i += 2)
    o.push_back((uint8_t) strtol(h.substr(i, 2).c_str(), nullptr, 16));
  return o;
}

// Same rules as switch2-waker's s2_payload(): returns manufacturer data
// starting with 53 05 (Nintendo company ID, little-endian). Accepts a raw
// advertisement, manufacturer data, or data without the company ID.
std::vector<uint8_t> WakeOnPad::switch_payload(const std::string &hex) {
  auto raw = parse_hex(hex);
  size_t i = 0;
  while (i < raw.size()) {
    uint8_t ln = raw[i];
    if (ln == 0 || i + 1 + ln > raw.size())
      break;
    if (raw[i + 1] == 0xFF && ln >= 3 && raw[i + 2] == 0x53 && raw[i + 3] == 0x05)
      return std::vector<uint8_t>(raw.begin() + i + 2, raw.begin() + i + 1 + ln);
    i += 1 + ln;
  }
  if (raw.size() >= 2 && raw[0] == 0x53 && raw[1] == 0x05)
    return raw;
  std::vector<uint8_t> o = {0x53, 0x05};
  o.insert(o.end(), raw.begin(), raw.end());
  return o;
}

std::string WakeOnPad::chip_description() {
  esp_chip_info_t ci;
  esp_chip_info(&ci);
  // Package names from ESP-IDF soc/esp32/include/soc/efuse_defs.h.
  const char *pkg;
  switch (esp_efuse_get_pkg_ver()) {
    case 0: pkg = "ESP32-D0WDQ6"; break;  // 6x6 package
    case 1: pkg = "ESP32-D0WD"; break;    // 5x5 package
    case 2: pkg = "ESP32-D2WD"; break;
    case 4: pkg = "ESP32-U4WDH"; break;
    case 5: pkg = "ESP32-PICO-D4"; break;
    case 6: pkg = "ESP32-PICO-V3-02"; break;
    case 7: pkg = "ESP32-D0WDR2-V3"; break;
    default: pkg = "ESP32"; break;
  }
  const unsigned major = ci.revision / 100, minor = ci.revision % 100;
  uint32_t flash = 0;
  esp_flash_get_size(nullptr, &flash);
  char b[96];
  snprintf(b, sizeof(b), "%s%s rev %u.%u, %u cores, %u MHz, %u MB flash", pkg,
           (major >= 3 && esp_efuse_get_pkg_ver() <= 1) ? "-V3" : "", major, minor, (unsigned) ci.cores,
           (unsigned) (esp_clk_cpu_freq() / 1000000), (unsigned) (flash / (1024 * 1024)));
  return b;
}

// ---------------------------------------------------------------------------
// Component lifecycle (main loop)
// ---------------------------------------------------------------------------

void WakeOnPad::setup() {
  instance_ = this;
  this->job_q_ = xQueueCreate(2, sizeof(Job));
  this->evt_q_ = xQueueCreate(24, sizeof(HciEvent));
  if (this->job_q_ == nullptr || this->evt_q_ == nullptr ||
      xTaskCreatePinnedToCore(worker_entry_, "wake_on_pad", 8192, this, 5, &this->worker_, 1) != pdPASS) {
    ESP_LOGE(TAG, "Failed to create worker");
    this->mark_failed();
    return;
  }
  this->publish_psx_("Ready");
  this->publish_switch_("Ready");
  if (this->base_ != nullptr) {
    this->base_->init();
    this->base_->add_handler(this);
  }
  this->publish_joycon_status_();
}

void WakeOnPad::dump_config() {
  uint8_t m[6];
  esp_read_mac(m, ESP_MAC_BT);
  ESP_LOGCONFIG(TAG,
                "Wake-on-Pad:\n"
                "  Factory BT address: %s\n"
                "  BT controller: VHCI, dual mode, powered only while waking",
                fmt_mac(m).c_str());
}

void WakeOnPad::loop() {
  this->poll_power_();
  std::vector<Result> pending;
  {
    std::lock_guard<std::mutex> lock(this->results_mutex_);
    if (this->results_.empty())
      return;
    pending.swap(this->results_);
  }
  for (auto &r : pending) {
    switch (r.type) {
      case ResultType::SWITCH_DONE:
        this->busy_ = false;
        this->publish_switch_(r.text);
        break;
      case ResultType::PSX_DONE:
        this->busy_ = false;
        this->publish_psx_(r.text);
        break;
      case ResultType::CAPTURE_PACKET:
        this->cap_addr_ = r.text;
        this->cap_hex_ = r.hex;
        this->cap_wake_ = r.wake;
        ESP_LOGI(TAG, "Nintendo packet from %s: %s (%s)", r.text.c_str(), r.hex.c_str(),
                 r.wake ? "state 0x81 - wake packet" : "other state");
        if (this->last_packet_ != nullptr)
          this->last_packet_->publish_state(r.text + " " + r.hex + (r.wake ? " [0x81 OK]" : " [other]"));
        // Got the HOME-button wake packet: save it and stop listening.
        if (r.wake && this->joycon_address_ != nullptr && this->wake_packet_ != nullptr) {
          auto c1 = this->joycon_address_->make_call();
          c1.set_value(r.text);
          c1.perform();
          auto c2 = this->wake_packet_->make_call();
          c2.set_value(r.hex);
          c2.perform();
          ESP_LOGI(TAG, "Saved Joy-Con %s", r.text.c_str());
          this->stop_capture();
        }
        break;
      case ResultType::CAPTURE_DONE:
        this->capturing_ = false;
        ESP_LOGI(TAG, "Capture stopped");
        this->publish_joycon_status_();
        break;
    }
  }
}

// Any result (not Ready / in progress) reverts to Ready after STATUS_RESET_MS.
static bool is_terminal(const std::string &s) { return s != "Ready" && s != "Connecting..." && s != "Waking..."; }

void WakeOnPad::publish_psx_(const std::string &s) {
  {
    std::lock_guard<std::mutex> lock(this->status_mutex_);
    this->psx_text_ = s;
  }
  if (this->psx_status_ != nullptr)
    this->psx_status_->publish_state(s);
  this->cancel_timeout("psx_ready");
  if (is_terminal(s))
    this->set_timeout("psx_ready", STATUS_RESET_MS, [this]() { this->publish_psx_("Ready"); });
}

void WakeOnPad::publish_switch_(const std::string &s) {
  {
    std::lock_guard<std::mutex> lock(this->status_mutex_);
    this->switch_text_ = s;
  }
  if (this->switch_status_ != nullptr)
    this->switch_status_->publish_state(s);
  this->cancel_timeout("switch_ready");
  if (is_terminal(s))
    this->set_timeout("switch_ready", STATUS_RESET_MS, [this]() { this->publish_switch_("Ready"); });
}

void WakeOnPad::post_(Result r) {
  std::lock_guard<std::mutex> lock(this->results_mutex_);
  this->results_.push_back(std::move(r));
}

bool WakeOnPad::joycon_saved_() const {
  return this->joycon_address_ != nullptr && this->wake_packet_ != nullptr &&
         !this->joycon_address_->state.empty() && switch_payload(this->wake_packet_->state).size() >= 12;
}

void WakeOnPad::publish_joycon_status_() {
  if (this->joycon_status_ == nullptr)
    return;
  std::string s;
  if (this->capturing_ && !this->stop_capture_)
    s = "Listening: press HOME on a detached Joy-Con 2";
  else if (this->joycon_saved_())
    s = "Saved (" + this->joycon_address_->state + ")";
  else
    s = "Not set up";
  this->joycon_status_->publish_state(s);
}

bool WakeOnPad::wake_switch(uint32_t duration_ms) {
  if (!this->joycon_saved_()) {
    ESP_LOGE(TAG, "No Joy-Con saved - press 'Set up Joy-Con' first");
    this->publish_switch_("Not Set Up");
    return false;
  }
  return this->wake_switch(this->joycon_address_->state, this->wake_packet_->state, duration_ms);
}

void WakeOnPad::forget_joycon() {
  for (auto *t : {this->joycon_address_, this->wake_packet_}) {
    if (t == nullptr)
      continue;
    auto c = t->make_call();
    c.set_value("");
    c.perform();
  }
  this->cap_addr_.clear();
  this->cap_hex_.clear();
  this->cap_wake_ = false;
  this->publish_joycon_status_();
}

// ---------------------------------------------------------------------------
// HTTP: short URLs without spaces
//   POST /wake/<slug>  -> press the mapped Wake button, 200 + status JSON
//   (ESPHome's IDF server only maps 200/204/400/401/404/409/422; others become 500.)
//   GET  /status       -> one object per route, keyed by its slug:
//     {"switch":      {"wake": "READY", "power": "UNKNOWN",   "url": "/wake/switch"},
//      "playstation": {"wake": "READY", "power": "REST_MODE", "url": "/wake/playstation"}}
//   Codes are the status labels in upper snake case (see README "Status values").
// ---------------------------------------------------------------------------

static constexpr const char *WAKE_PREFIX = "/wake/";

bool WakeOnPad::canHandle(AsyncWebServerRequest *request) const {
  char buf[AsyncWebServerRequest::URL_BUF_SIZE];
  StringRef url = request->url_to(buf);
  return url == "/status" || (url.size() > strlen(WAKE_PREFIX) && strncmp(url.c_str(), WAKE_PREFIX, strlen(WAKE_PREFIX)) == 0);
}

void WakeOnPad::handleRequest(AsyncWebServerRequest *request) {
  char buf[AsyncWebServerRequest::URL_BUF_SIZE];
  std::string url(request->url_to(buf));

  std::string json = "{";
  {
    std::lock_guard<std::mutex> lock(this->status_mutex_);
    for (size_t i = 0; i < this->routes_.size(); i++) {
      const Route &r = this->routes_[i];
      std::string power = "UNKNOWN";  // the Switch 2 can't be asked
      if (r.playstation) {
        for (auto &p : this->probes_)
          if (strcmp(p.key, r.slug) == 0 && !p.state.empty())
            power = status_code(p.state);
      }
      json += std::string(i ? "," : "") + "\"" + r.slug + "\":{\"wake\":\"" +
              status_code(r.playstation ? this->psx_text_ : this->switch_text_) + "\",\"power\":\"" + power +
              "\",\"url\":\"" + WAKE_PREFIX + r.slug + "\"}";
    }
  }
  json += "}";

  if (url == "/status") {
    if (request->method() != HTTP_GET) {
      request->send(400, "text/plain", "Use GET");
      return;
    }
    request->send(200, "application/json", json.c_str());
    return;
  }

  std::string slug = url.substr(strlen(WAKE_PREFIX));
  for (auto &route : this->routes_) {
    if (slug != route.slug)
      continue;
    // POST only, so link previews and prefetching can't wake a console.
    if (request->method() != HTTP_POST) {
      request->send(400, "text/plain", "Use POST");
      return;
    }
    button::Button *b = route.button;
    this->defer([b]() { b->press(); });  // run on the main loop
    request->send(200, "application/json", json.c_str());
    return;
  }
  request->send(404, "text/plain", "Unknown console");
}

// ---------------------------------------------------------------------------
// Public API (main loop)
// ---------------------------------------------------------------------------

bool WakeOnPad::wake_switch(const std::string &joycon_mac, const std::string &packet_hex, uint32_t duration_ms) {
  Job job{};
  job.type = JobType::WAKE_SWITCH;
  job.duration_ms = std::max<uint32_t>(500, std::min<uint32_t>(duration_ms, 15000));
  if (!parse_mac(joycon_mac, job.addr)) {
    ESP_LOGE(TAG, "No valid Joy-Con address saved - capture your Joy-Con first");
    this->publish_switch_("Not Set Up");
    return false;
  }
  auto payload = switch_payload(packet_hex);
  if (payload.size() < 12) {
    ESP_LOGE(TAG, "No wake packet saved - capture your Joy-Con first");
    this->publish_switch_("Not Set Up");
    return false;
  }
  if (payload.size() + 5 > sizeof(job.adv)) {
    ESP_LOGE(TAG, "Wake packet too long (%u bytes)", (unsigned) payload.size());
    this->publish_switch_("Bad Packet");
    return false;
  }
  // Flags (LE General Discoverable, BR/EDR not supported) + manufacturer data,
  // byte-identical to switch2-waker's s2_start_adv().
  size_t n = 0;
  job.adv[n++] = 0x02;
  job.adv[n++] = 0x01;
  job.adv[n++] = 0x06;
  job.adv[n++] = payload.size() + 1;
  job.adv[n++] = 0xFF;
  memcpy(job.adv + n, payload.data(), payload.size());
  job.adv_len = n + payload.size();

  if (this->busy_.exchange(true)) {
    this->publish_switch_("Busy");
    return false;
  }
  this->stop_capture();
  this->publish_switch_("Waking...");
  if (xQueueSend(this->job_q_, &job, 0) != pdTRUE) {
    this->busy_ = false;
    this->publish_switch_("Busy");
    return false;
  }
  return true;
}

bool WakeOnPad::wake_psx(const std::string &controller_mac, const std::string &console_mac) {
  Job job{};
  job.type = JobType::WAKE_PSX;
  if (!parse_mac(controller_mac, job.addr) || !parse_mac(console_mac, job.target)) {
    ESP_LOGW(TAG, "Invalid MAC address: controller=%s console=%s", controller_mac.c_str(), console_mac.c_str());
    this->publish_psx_("Invalid MAC");
    return false;
  }
  if (this->busy_.exchange(true)) {
    this->publish_psx_("Busy");
    return false;
  }
  this->stop_capture();
  this->publish_psx_("Connecting...");
  if (xQueueSend(this->job_q_, &job, 0) != pdTRUE) {
    this->busy_ = false;
    this->publish_psx_("Busy");
    return false;
  }
  return true;
}

bool WakeOnPad::wake_psx_network(const std::string &ip, uint16_t port, const std::string &credential) {
  if (ip.empty() || credential.empty()) {
    ESP_LOGW(TAG, "Network wake needs the console IP and the Remote Play user credential");
    this->publish_psx_("Not Set Up");
    return false;
  }
  struct sockaddr_in to {};
  to.sin_family = AF_INET;
  to.sin_port = htons(port);
  if (inet_aton(ip.c_str(), &to.sin_addr) == 0) {
    ESP_LOGW(TAG, "Invalid console IP '%s'", ip.c_str());
    this->publish_psx_("Invalid IP");
    return false;
  }
  // Remote Play Device Discovery Protocol wake-up, as sent by playactor
  // (src/waker.ts, src/protocol.ts) and pyremoteplay (ddp.py). The credential
  // is playactor's "user-credential" (decimal string derived from RegistKey).
  char msg[256];
  int n = snprintf(msg, sizeof(msg),
                   "WAKEUP * HTTP/1.1\n"
                   "client-type:vr\n"
                   "auth-type:R\n"
                   "model:w\n"
                   "app-type:r\n"
                   "user-credential:%s\n"
                   "device-discovery-protocol-version:%s\n",
                   credential.c_str(), port == 987 ? "00020020" : "00030010");
  if (n <= 0 || n >= (int) sizeof(msg)) {
    this->publish_psx_("Bad Credential");
    return false;
  }
  int s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (s < 0) {
    ESP_LOGE(TAG, "socket() failed: %d", errno);
    this->publish_psx_("Network Error");
    return false;
  }
  int yes = 1;
  ::setsockopt(s, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
  int sent = 0;
  for (int i = 0; i < 3; i++) {
    if (::sendto(s, msg, n, 0, (struct sockaddr *) &to, sizeof(to)) == n)
      sent++;
  }
  ::close(s);
  ESP_LOGI(TAG, "Sent Remote Play wake-up to %s:%u (%d/3)", ip.c_str(), port, sent);
  this->publish_psx_(sent > 0 ? "Network Sent" : "Network Error");
  return sent > 0;
}

// Remote Play Device Discovery Protocol status query, as used by playactor and
// pyremoteplay: "HTTP/1.1 200 Ok" when the console is on, "620 Server Standby"
// in Rest Mode (only if Rest Mode keeps it connected to the internet).
void WakeOnPad::check_psx_power(const char *key, text_sensor::TextSensor *sensor, const std::string &ip,
                                const std::string &model) {
  PowerProbe *p = nullptr;
  for (auto &x : this->probes_)
    if (x.sensor == sensor)
      p = &x;
  if (p == nullptr) {
    std::lock_guard<std::mutex> lock(this->status_mutex_);
    this->probes_.push_back(PowerProbe{key, sensor});
    p = &this->probes_.back();
  }
  if (model == "PS3") {  // no network discovery on PS3
    p->awaiting = false;
    this->set_power_(*p, "Unknown");
    return;
  }
  struct in_addr a {};
  if (ip.empty() || inet_aton(ip.c_str(), &a) == 0) {
    p->awaiting = false;
    this->set_power_(*p, "Not Set Up");
    return;
  }
  if (p->addr != a.s_addr) {
    p->addr = a.s_addr;
    p->misses = 0;
  }
  if (this->power_sock_ < 0) {
    this->power_sock_ = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (this->power_sock_ < 0) {
      ESP_LOGE(TAG, "socket() failed: %d", errno);
      return;
    }
  }
  const bool ps4 = model == "PS4";
  char msg[96];
  int n = snprintf(msg, sizeof(msg), "SRCH * HTTP/1.1\ndevice-discovery-protocol-version:%s\n",
                   ps4 ? "00020020" : "00030010");
  struct sockaddr_in to {};
  to.sin_family = AF_INET;
  to.sin_port = htons(ps4 ? 987 : 9302);
  to.sin_addr = a;
  // A failed send is counted like a missing reply.
  ::sendto(this->power_sock_, msg, n, 0, (struct sockaddr *) &to, sizeof(to));
  if (!p->awaiting) {
    p->awaiting = true;
    p->sent_at = millis();
  }
}

void WakeOnPad::poll_power_() {
  if (this->probes_.empty())
    return;
  if (this->power_sock_ >= 0) {
    char buf[512];
    while (true) {
      struct sockaddr_in from {};
      socklen_t fl = sizeof(from);
      int n = ::recvfrom(this->power_sock_, buf, sizeof(buf) - 1, MSG_DONTWAIT, (struct sockaddr *) &from, &fl);
      if (n <= 0)
        break;
      buf[n] = '\0';
      int code = 0;
      if (sscanf(buf, "HTTP/1.1 %d", &code) != 1)
        continue;
      for (auto &p : this->probes_) {
        if (p.addr != from.sin_addr.s_addr)
          continue;
        p.awaiting = false;
        p.misses = 0;
        if (code == 200) {
          this->set_power_(p, "On");
        } else if (code == 620) {
          this->set_power_(p, "Rest Mode");
        } else {
          ESP_LOGW(TAG, "Unexpected discovery reply %d from %s", code, inet_ntoa(from.sin_addr));
        }
      }
    }
  }
  const uint32_t now = millis();
  for (auto &p : this->probes_) {
    if (!p.awaiting || now - p.sent_at < POWER_REPLY_TIMEOUT_MS)
      continue;
    p.awaiting = false;
    if (p.misses < POWER_MISSES_FOR_OFF)
      p.misses++;
    if (p.misses >= POWER_MISSES_FOR_OFF)
      this->set_power_(p, "Off");
  }
}

void WakeOnPad::set_power_(PowerProbe &p, const char *state) {
  {
    std::lock_guard<std::mutex> lock(this->status_mutex_);
    if (p.state == state)
      return;
    p.state = state;
  }
  ESP_LOGI(TAG, "%s power: %s", p.key, state);
  if (p.sensor != nullptr)
    p.sensor->publish_state(state);
}

bool WakeOnPad::start_capture(uint32_t duration_ms) {
  if (this->busy_ || this->capturing_.exchange(true)) {
    ESP_LOGW(TAG, "Radio busy - capture not started");
    return false;
  }
  this->stop_capture_ = false;
  Job job{};
  job.type = JobType::CAPTURE;
  job.duration_ms = duration_ms;
  if (xQueueSend(this->job_q_, &job, 0) != pdTRUE) {
    this->capturing_ = false;
    return false;
  }
  ESP_LOGI(TAG, "Listening for a Joy-Con 2 for %us - detach it and press HOME near the device",
           (unsigned) (duration_ms / 1000));
  this->publish_joycon_status_();
  return true;
}

void WakeOnPad::stop_capture() {
  if (this->capturing_)
    this->stop_capture_ = true;
}

// ---------------------------------------------------------------------------
// VHCI transport
// ---------------------------------------------------------------------------

void WakeOnPad::vhci_send_available_() {}

int WakeOnPad::vhci_recv_(uint8_t *data, uint16_t len) {
  WakeOnPad *self = instance_;
  if (self == nullptr || data == nullptr || len < 3 || data[0] != 0x04)
    return 0;  // only HCI events; ignore ACL data
  HciEvent ev;
  ev.len = len > sizeof(ev.data) ? sizeof(ev.data) : len;
  memcpy(ev.data, data, ev.len);
  xQueueSend(self->evt_q_, &ev, 0);  // drop if full
  return 0;
}

bool WakeOnPad::next_event_(HciEvent &ev, uint32_t timeout_ms) {
  return xQueueReceive(this->evt_q_, &ev, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

bool WakeOnPad::hci_send_(const uint8_t *pkt, uint16_t len) {
  for (int i = 0; i < VHCI_TX_POLL_MAX && !esp_vhci_host_check_send_available(); i++)
    vTaskDelay(pdMS_TO_TICKS(VHCI_TX_POLL_MS));
  if (!esp_vhci_host_check_send_available())
    return false;
  esp_vhci_host_send_packet(const_cast<uint8_t *>(pkt), len);
  return true;
}

int WakeOnPad::hci_cmd_(uint16_t opcode, const uint8_t *params, uint8_t plen, uint32_t timeout_ms) {
  uint8_t pkt[4 + 255];
  pkt[0] = 0x01;
  pkt[1] = opcode & 0xFF;
  pkt[2] = opcode >> 8;
  pkt[3] = plen;
  if (plen)
    memcpy(pkt + 4, params, plen);
  if (!this->hci_send_(pkt, 4 + plen)) {
    ESP_LOGW(TAG, "HCI 0x%04X: controller not ready to send", opcode);
    return -1;
  }
  uint32_t start = xTaskGetTickCount();
  HciEvent ev;
  while ((xTaskGetTickCount() - start) < pdMS_TO_TICKS(timeout_ms)) {
    if (!this->next_event_(ev, 50))
      continue;
    const uint8_t *d = ev.data;
    // Command Complete: 04 0E len ncmd op_lo op_hi status
    if (d[1] == EVT_CMD_COMPLETE && ev.len >= 7 && (d[4] | (d[5] << 8)) == opcode)
      return d[6];
    // Command Status: 04 0F len status ncmd op_lo op_hi
    if (d[1] == EVT_CMD_STATUS && ev.len >= 7 && (d[5] | (d[6] << 8)) == opcode)
      return d[3];
  }
  ESP_LOGW(TAG, "HCI 0x%04X: no response", opcode);
  return -1;
}

bool WakeOnPad::bt_start_(const uint8_t *spoof_addr, const char **err) {
  this->bt_stop_();
  vTaskDelay(pdMS_TO_TICKS(BT_SETTLE_MS));

  if (spoof_addr != nullptr) {
    // Must happen while the controller is deinitialised; it reads BD_ADDR at init.
    if (esp_iface_mac_addr_set(spoof_addr, ESP_MAC_BT) != ESP_OK) {
      *err = "Spoof Error";
      return false;
    }
  }
  esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
  cfg.mode = ESP_BT_MODE_BTDM;
  esp_err_t e = esp_bt_controller_init(&cfg);
  if (e != ESP_OK) {
    ESP_LOGE(TAG, "esp_bt_controller_init: %s", esp_err_to_name(e));
    *err = "Init Error";
    return false;
  }
  e = esp_bt_controller_enable(ESP_BT_MODE_BTDM);
  if (e != ESP_OK) {
    ESP_LOGE(TAG, "esp_bt_controller_enable: %s", esp_err_to_name(e));
    *err = "Enable Error";
    this->bt_stop_();
    return false;
  }
  if (esp_vhci_host_register_callback(&VHCI_CALLBACKS) != ESP_OK) {
    *err = "VHCI Error";
    this->bt_stop_();
    return false;
  }
  vTaskDelay(pdMS_TO_TICKS(VHCI_WARMUP_MS));
  xQueueReset(this->evt_q_);

  if (this->hci_cmd_(OP_RESET, nullptr, 0) != 0) {
    *err = "TX Unavailable";
    this->bt_stop_();
    return false;
  }
  // Default event mask plus LE Meta (bit 61) so advertising reports arrive.
  static const uint8_t mask[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x1F, 0x00, 0x20};
  if (this->hci_cmd_(OP_SET_EVENT_MASK, mask, sizeof(mask)) != 0)
    ESP_LOGW(TAG, "Set Event Mask failed");

  uint8_t m[6];
  esp_read_mac(m, ESP_MAC_BT);
  ESP_LOGD(TAG, "BT controller up, address %s", fmt_mac(m).c_str());
  return true;
}

void WakeOnPad::bt_stop_() {
  esp_err_t e = esp_bt_controller_disable();
  if (e != ESP_OK && e != ESP_ERR_INVALID_STATE)
    ESP_LOGW(TAG, "esp_bt_controller_disable: %s", esp_err_to_name(e));
  e = esp_bt_controller_deinit();
  if (e != ESP_OK && e != ESP_ERR_INVALID_STATE)
    ESP_LOGW(TAG, "esp_bt_controller_deinit: %s", esp_err_to_name(e));
}

// ---------------------------------------------------------------------------
// Worker task
// ---------------------------------------------------------------------------

void WakeOnPad::worker_entry_(void *arg) { static_cast<WakeOnPad *>(arg)->worker_loop_(); }

void WakeOnPad::worker_loop_() {
  Job job;
  while (true) {
    if (xQueueReceive(this->job_q_, &job, portMAX_DELAY) != pdTRUE)
      continue;
    switch (job.type) {
      case JobType::WAKE_SWITCH:
        this->run_switch_(job);
        break;
      case JobType::WAKE_PSX:
        this->run_psx_(job);
        break;
      case JobType::CAPTURE:
        this->run_capture_(job);
        break;
    }
    this->bt_stop_();
  }
}

void WakeOnPad::run_switch_(const Job &job) {
  const char *err = "BT Error";
  if (!this->bt_start_(job.addr, &err)) {
    this->post_({ResultType::SWITCH_DONE, err});
    return;
  }
  // LE Set Advertising Parameters: 20 ms ADV_IND from the public (spoofed)
  // address on all channels - same as switch2-waker.
  const uint8_t params[15] = {0x20, 0x00, 0x20, 0x00,  // interval min/max = 0x20 * 0.625 ms
                              0x00,                    // ADV_IND
                              0x00,                    // own address: public
                              0x00, 0, 0, 0, 0, 0, 0,  // peer (unused)
                              0x07,                    // channels 37, 38, 39
                              0x00};                   // no filter
  uint8_t data[32] = {0};
  data[0] = job.adv_len;
  memcpy(data + 1, job.adv, job.adv_len);
  const uint8_t on = 0x01, off = 0x00;

  int st;
  if ((st = this->hci_cmd_(OP_LE_SET_ADV_PARAMS, params, sizeof(params))) != 0 ||
      (st = this->hci_cmd_(OP_LE_SET_ADV_DATA, data, sizeof(data))) != 0 ||
      (st = this->hci_cmd_(OP_LE_SET_ADV_ENABLE, &on, 1)) != 0) {
    ESP_LOGE(TAG, "Advertising setup failed (HCI status %d)", st);
    this->post_({ResultType::SWITCH_DONE, "BT Error"});
    return;
  }
  ESP_LOGI(TAG, "Broadcasting Joy-Con wake packet for %.1fs", job.duration_ms / 1000.0f);
  vTaskDelay(pdMS_TO_TICKS(job.duration_ms));
  this->hci_cmd_(OP_LE_SET_ADV_ENABLE, &off, 1);
  this->post_({ResultType::SWITCH_DONE, "Sent"});
}

void WakeOnPad::run_psx_(const Job &job) {
  const char *err = "BT Error";
  if (!this->bt_start_(job.addr, &err)) {
    this->post_({ResultType::PSX_DONE, err});
    return;
  }
  uint8_t le[6];
  for (int i = 0; i < 6; i++)
    le[i] = job.target[5 - i];
  // HCI Create Connection (Core Spec Vol 4 Part E 7.1.5).
  const uint8_t params[13] = {le[0], le[1], le[2], le[3], le[4], le[5],
                              HCI_BR_PACKET_TYPE & 0xFF, HCI_BR_PACKET_TYPE >> 8,
                              0x02,        // page scan repetition mode R2
                              0x00,        // reserved
                              0x00, 0x00,  // clock offset (invalid)
                              0x01};       // allow role switch
  int st = this->hci_cmd_(OP_CREATE_CONN, params, sizeof(params));
  if (st != 0) {
    ESP_LOGW(TAG, "Create Connection rejected (status %d)", st);
    this->post_({ResultType::PSX_DONE, st < 0 ? "No Response" : "BT Error"});
    return;
  }
  ESP_LOGI(TAG, "Paging %s as %s", fmt_mac(job.target).c_str(), fmt_mac(job.addr).c_str());
  uint32_t start = xTaskGetTickCount();
  HciEvent ev;
  while ((xTaskGetTickCount() - start) < pdMS_TO_TICKS(PSX_PAGE_TIMEOUT_MS)) {
    if (!this->next_event_(ev, 100))
      continue;
    // Connection Complete: 04 03 len status handle(2) bdaddr(6) ...
    if (ev.data[1] == EVT_CONN_COMPLETE && ev.len >= 12 && memcmp(&ev.data[6], le, 6) == 0) {
      uint8_t status = ev.data[3];
      ESP_LOGI(TAG, "Connection Complete, status 0x%02X", status);
      this->post_({ResultType::PSX_DONE, status == 0x00 ? "Success" : status == 0x04 ? "Page Timeout" : "BT Error"});
      return;
    }
  }
  this->post_({ResultType::PSX_DONE, "No Response"});
}

void WakeOnPad::run_capture_(const Job &job) {
  if (this->stop_capture_) {
    this->post_({ResultType::CAPTURE_DONE, ""});
    return;
  }
  const char *err = "BT Error";
  // Passive scanning sends nothing, so whichever address is current is fine.
  if (!this->bt_start_(nullptr, &err)) {
    ESP_LOGE(TAG, "Capture: %s", err);
    this->post_({ResultType::CAPTURE_DONE, ""});
    return;
  }
  // Passive scan, 100 ms interval / 50 ms window: leaves airtime for Wi-Fi.
  const uint8_t params[7] = {0x00, 0xA0, 0x00, 0x50, 0x00, 0x00, 0x00};
  const uint8_t on[2] = {0x01, 0x00};  // enable, no duplicate filtering
  const uint8_t off[2] = {0x00, 0x00};
  if (this->hci_cmd_(OP_LE_SET_SCAN_PARAMS, params, sizeof(params)) != 0 ||
      this->hci_cmd_(OP_LE_SET_SCAN_ENABLE, on, sizeof(on)) != 0) {
    ESP_LOGE(TAG, "Capture: scan setup failed");
    this->post_({ResultType::CAPTURE_DONE, ""});
    return;
  }
  std::string last_key;
  uint32_t start = xTaskGetTickCount();
  HciEvent ev;
  while (!this->stop_capture_ && (xTaskGetTickCount() - start) < pdMS_TO_TICKS(job.duration_ms)) {
    if (this->next_event_(ev, 100) && ev.data[1] == EVT_LE_META && ev.len >= 4 && ev.data[3] == LE_ADV_REPORT)
      this->handle_adv_report_(ev.data, ev.len, last_key);
  }
  this->hci_cmd_(OP_LE_SET_SCAN_ENABLE, off, sizeof(off));
  this->post_({ResultType::CAPTURE_DONE, ""});
}

// LE Advertising Report: 04 3E len 02 num [evt_type addr_type addr(6) dlen data(dlen) rssi]...
// Reports from the ESP32 controller carry one report each; only the first is parsed.
void WakeOnPad::handle_adv_report_(const uint8_t *d, uint16_t len, std::string &last_key) {
  if (len < 14 || d[4] < 1)
    return;
  const uint8_t *addr = &d[7];
  uint8_t dlen = d[13];
  if (14u + dlen > len)
    return;
  const uint8_t *ad = &d[14];
  for (size_t i = 0; i + 1 < dlen;) {
    uint8_t ln = ad[i];
    if (ln == 0 || i + 1 + ln > dlen)
      break;
    if (ad[i + 1] == 0xFF && ln >= 3 && ad[i + 2] == 0x53 && ad[i + 3] == 0x05) {
      // Manufacturer data including the 53 05 company ID.
      const uint8_t *md = &ad[i + 2];
      size_t mlen = ln - 1;
      std::string hex;
      char b[3];
      for (size_t k = 0; k < mlen; k++) {
        snprintf(b, sizeof(b), "%02X", md[k]);
        hex += b;
      }
      uint8_t be[6];
      for (int k = 0; k < 6; k++)
        be[k] = addr[5 - k];  // report addresses are little-endian
      std::string a = fmt_mac(be);
      std::string key = a + hex;
      if (key == last_key)
        return;
      last_key = key;
      // switch2-waker checks data[9] after the company ID -> index 11 here.
      bool wake = mlen > 11 && md[11] == 0x81;
      this->post_({ResultType::CAPTURE_PACKET, a, hex, wake});
      return;
    }
    i += 1 + ln;
  }
}

}  // namespace wake_on_pad
}  // namespace esphome
