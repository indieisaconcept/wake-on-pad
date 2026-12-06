#pragma once
// SPDX-License-Identifier: MIT
// Copyright (c) 2026 indieisaconcept

// Wake-on-Pad - wake a Nintendo Switch 2 (BLE) and PlayStation consoles
// (Classic BT or Wi-Fi) from a single ESP32.
//
// The Bluetooth controller is driven directly over VHCI. It is powered only
// while a job runs, and restarted with the BD_ADDR that job needs:
//   Switch 2  -> Joy-Con 2 address, BLE ADV_IND carrying the captured 0x81 packet
//   PSX       -> DualShock/DualSense address, HCI Create_Connection to the console
//   Capture   -> passive BLE scan for Nintendo (0x0553) manufacturer data
//
// Switch 2 approach: amdydesign/switch2-waker (MIT).
// PlayStation BT approach: FreeTHX/wakepsx-on-bt (MIT).

#include "esphome/core/component.h"
#include "esphome/components/button/button.h"
#include "esphome/components/text/text.h"
#include "esphome/components/text_sensor/text_sensor.h"
#include "esphome/components/web_server_base/web_server_base.h"

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

namespace esphome {
namespace wake_on_pad {

enum class JobType : uint8_t { WAKE_SWITCH, WAKE_PSX, CAPTURE };

struct Job {
  JobType type;
  uint8_t addr[6];    // address to spoof (Joy-Con / controller), MSB first
  uint8_t target[6];  // PSX console address, MSB first
  uint8_t adv[31];    // Switch: full advertising data
  uint8_t adv_len;
  uint32_t duration_ms;  // Switch: advertise time, Capture: scan time
};

struct HciEvent {
  uint16_t len;
  uint8_t data[64];
};

enum class ResultType : uint8_t { SWITCH_DONE, PSX_DONE, CAPTURE_PACKET, CAPTURE_DONE };

struct Result {
  ResultType type;
  std::string text;  // status text, or capture address
  std::string hex;   // capture: manufacturer data starting "5305"
  bool wake{false};  // capture: state byte is 0x81
};

class WakeOnPad : public AsyncWebHandler, public Component {
 public:
  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }

  void set_switch_status(text_sensor::TextSensor *s) { this->switch_status_ = s; }
  void set_psx_status(text_sensor::TextSensor *s) { this->psx_status_ = s; }
  void set_last_packet(text_sensor::TextSensor *s) { this->last_packet_ = s; }
  void set_web_server_base(web_server_base::WebServerBase *b) { this->base_ = b; }
  // Where the captured Joy-Con is stored, and a friendly status line for it.
  void set_joycon_address(text::Text *t) { this->joycon_address_ = t; }
  void set_wake_packet(text::Text *t) { this->wake_packet_ = t; }
  void set_joycon_status(text_sensor::TextSensor *s) { this->joycon_status_ = s; }
  /// POST /wake/<slug> presses this button. playstation: which console's status the
  /// route reports in /status (its power comes from check_psx_power with key == slug).
  void add_route(const char *slug, button::Button *b, bool playstation) {
    this->routes_.push_back({slug, b, playstation});
  }

  // --- HTTP (runs in the web server task) ---
  bool canHandle(AsyncWebServerRequest *request) const override;
  void handleRequest(AsyncWebServerRequest *request) override;

  // --- Called from YAML lambdas (main loop) ---
  /// Broadcast the captured Joy-Con 2 wake packet from the Joy-Con's address.
  bool wake_switch(const std::string &joycon_mac, const std::string &packet_hex, uint32_t duration_ms = 2000);
  /// Wake the Switch using the saved Joy-Con.
  bool wake_switch(uint32_t duration_ms = 2000);
  /// Clear the saved Joy-Con.
  void forget_joycon();
  /// Page the console from the paired controller's address (Classic BT).
  bool wake_psx(const std::string &controller_mac, const std::string &console_mac);
  /// Send a Remote Play DDP "WAKEUP" over UDP. port: 9302 (PS5) or 987 (PS4).
  bool wake_psx_network(const std::string &ip, uint16_t port, const std::string &credential);
  /// Ask the console whether it is on (Remote Play discovery "SRCH" over UDP).
  /// Call periodically; the answer arrives in loop() and is published to sensor
  /// as "On", "Rest Mode" or "Off" (no reply twice in a row). key names it in /status.
  /// Wake skipped because the console already reports On.
  void psx_already_on() { this->publish_psx_("Already On"); }
  void check_psx_power(const char *key, text_sensor::TextSensor *sensor, const std::string &ip,
                       const std::string &model);

  bool start_capture(uint32_t duration_ms);
  void stop_capture();

  bool is_busy() const { return this->busy_.load(); }
  bool is_capturing() const { return this->capturing_.load(); }
  bool has_wake_capture() const { return this->cap_wake_ && !this->cap_addr_.empty(); }
  const std::string &captured_address() const { return this->cap_addr_; }
  const std::string &captured_packet() const { return this->cap_hex_; }

  /// e.g. "ESP32-D0WD-V3 rev 3.1 · 2 cores · 240 MHz · 4 MB flash"
  static std::string chip_description();
  /// Status label -> /status code: "Rest Mode" -> "REST_MODE", "Waking..." -> "WAKING".
  static std::string status_code(const std::string &label);
  static bool parse_mac(const std::string &s, uint8_t out[6]);
  static std::vector<uint8_t> switch_payload(const std::string &hex);

  // VHCI callbacks (controller task context): copy and queue only.
  static void vhci_send_available_();
  static int vhci_recv_(uint8_t *data, uint16_t len);

 protected:
  // --- Worker task (Bluetooth) ---
  static void worker_entry_(void *arg);
  void worker_loop_();
  void run_switch_(const Job &job);
  void run_psx_(const Job &job);
  void run_capture_(const Job &job);
  void handle_adv_report_(const uint8_t *d, uint16_t len, std::string &last_key);

  bool bt_start_(const uint8_t *spoof_addr, const char **err);
  void bt_stop_();
  bool hci_send_(const uint8_t *pkt, uint16_t len);
  /// Send a command and wait for its Command Complete / Command Status.
  /// Returns the HCI status byte, or -1 on timeout / send failure.
  int hci_cmd_(uint16_t opcode, const uint8_t *params, uint8_t plen, uint32_t timeout_ms = 1000);
  bool next_event_(HciEvent &ev, uint32_t timeout_ms);
  void post_(Result r);

  static WakeOnPad *instance_;

  void publish_psx_(const std::string &s);
  void publish_joycon_status_();
  bool joycon_saved_() const;
  void publish_switch_(const std::string &s);

  struct PowerProbe {
    const char *key;
    text_sensor::TextSensor *sensor;
    uint32_t addr{0};  // console IPv4, network order
    uint32_t sent_at{0};
    bool awaiting{false};
    uint8_t misses{0};
    std::string state;  // guarded by status_mutex_ (read by the web server task)
  };
  void poll_power_();
  void set_power_(PowerProbe &p, const char *state);
  std::vector<PowerProbe> probes_;  // grows only under status_mutex_
  int power_sock_{-1};

  text_sensor::TextSensor *switch_status_{nullptr};
  text_sensor::TextSensor *psx_status_{nullptr};
  text_sensor::TextSensor *last_packet_{nullptr};
  web_server_base::WebServerBase *base_{nullptr};
  text::Text *joycon_address_{nullptr};
  text::Text *wake_packet_{nullptr};
  text_sensor::TextSensor *joycon_status_{nullptr};

  struct Route {
    const char *slug;
    button::Button *button;
    bool playstation;
  };
  std::vector<Route> routes_;
  // Copies of the status texts for the web server task.
  std::mutex status_mutex_;
  std::string switch_text_{"Ready"};
  std::string psx_text_{"Ready"};

  QueueHandle_t job_q_{nullptr};
  QueueHandle_t evt_q_{nullptr};
  TaskHandle_t worker_{nullptr};

  std::atomic<bool> busy_{false};       // a wake job is queued or running
  std::atomic<bool> capturing_{false};  // a capture job is queued or running
  std::atomic<bool> stop_capture_{false};

  std::mutex results_mutex_;
  std::vector<Result> results_;

  // Capture state (main loop only).
  std::string cap_addr_;
  std::string cap_hex_;
  bool cap_wake_{false};
};

}  // namespace wake_on_pad
}  // namespace esphome
