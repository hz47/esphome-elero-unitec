#pragma once

#include "esphome/core/component.h"
#include "esphome/core/automation.h"
#include "esphome/components/cover/cover.h"
#include "esphome/components/elero/elero.h"
#include <queue>

namespace esphome {
namespace elero {

class EleroCover : public cover::Cover, public Component {
 public:
  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override;

  cover::CoverTraits get_traits() override;

  void set_elero_parent(Elero *parent) { this->parent_ = parent; }
  void set_blind_address(uint32_t address) { this->command_.blind_addr = address; }
  void set_channel(uint8_t channel) { this->command_.channel = channel; }
  void set_remote_address(uint32_t remote) { this->command_.remote_addr = remote; }
  void set_payload_1(uint8_t payload) { this->command_.payload[0] = payload; }
  void set_payload_2(uint8_t payload) { this->command_.payload[1] = payload; }
  void set_hop(uint8_t hop) { this->command_.hop = hop; }
  void set_pckinf_1(uint8_t pckinf) { this->command_.pck_inf[0] = pckinf; }
  void set_pckinf_2(uint8_t pckinf) { this->command_.pck_inf[1] = pckinf; }
  void set_command_up(uint8_t cmd) { this->command_up_ = cmd; }
  void set_command_down(uint8_t cmd) { this->command_down_ = cmd; }
  void set_command_stop(uint8_t cmd) { this->command_stop_ = cmd; }
  void set_command_check(uint8_t cmd) { this->command_check_ = cmd; }
  void set_command_tilt(uint8_t cmd) { this->command_tilt_ = cmd; }
  void set_poll_offset(uint32_t offset) { this->poll_offset_ = offset; }
  void set_close_duration(uint32_t dur) { this->close_duration_ = dur; }
  void set_open_duration(uint32_t dur) { this->open_duration_ = dur; }
  void set_poll_interval(uint32_t intvl) { this->poll_intvl_ = intvl; }
  uint32_t get_blind_address() { return this->command_.blind_addr; }
  uint32_t get_remote_address() { return this->command_.remote_addr; }
  // Keep our TX rolling counter just ahead of the real remote's last-seen value.
  // Called when the REAL remote is heard: the remote's press supersedes our pending repeat
  // (e.g. HA DOWN, then STOP on the wall remote within the repeat delay -> no late DOWN).
  // Unconditional: verified 2026-12-24 (68 own TX, 0 self-syncs) that relayed copies of our own
  // packets never reach here (relays have bwd != src), so this only fires on a real remote press.
  void sync_counter(uint8_t cnt) {
    this->repeat_packets_left_ = 0;
    this->command_.counter = (cnt >= 0xff) ? 1 : (uint8_t)(cnt + 1);
  }
  void set_supports_tilt(bool tilt) { this->supports_tilt_ = tilt; }
  void set_seed_constant(uint16_t s) { this->command_.seed_const = s; }
  void set_rx_state(uint8_t state);
  void handle_commands(uint32_t now);
  void recompute_position();
  void start_movement(cover::CoverOperation op);
  // On-demand status request: queues command_check (0x00). Never moves the blind.
  void request_status();
  bool is_at_target();

 protected:
  void control(const cover::CoverCall &call) override;
  void increase_counter();
  // Queue a NEW command. Always use this (never commands_to_send_.push directly): it cancels a
  // pending delayed repeat, so an old command can never be re-sent after a newer one.
  void queue_command_(uint8_t cmd);

  t_elero_command command_ = {
    .counter = 1,
    .seed_const = 0x4751,   // default; override per-blind via the seed_constant option
  };
  Elero *parent_;
  uint32_t last_poll_{0};
  uint32_t last_command_{0};
  uint32_t poll_offset_{0};
  uint32_t movement_start_{0};
  uint32_t open_duration_{0};
  uint32_t close_duration_{0};
  uint32_t last_publish_{0};
  uint32_t last_recompute_time_{0};
  uint32_t poll_intvl_{0};
  float target_position_{0};
  bool supports_tilt_{false};
  uint8_t command_up_{0x20};
  uint8_t command_down_{0x40};
  uint8_t command_check_{0x00};
  uint8_t command_stop_{0x10};
  uint8_t command_tilt_{0x24};
  std::queue<uint8_t> commands_to_send_;
  uint8_t send_retries_{0};
  uint8_t send_packets_{0};
  ESPPreferenceObject counter_pref_;   // persist the rolling counter across reboots
  uint8_t counter_writes_{0};          // steps since last persist
  // Delayed repeat of the last fully sent command (same counter, see ELERO_REPEAT_DELAY).
  uint8_t repeat_cmd_{0};
  uint8_t repeat_counter_{0};
  uint8_t repeat_packets_left_{0};     // 0 = no repeat pending
  uint32_t repeat_at_{0};
  cover::CoverOperation last_operation_{cover::COVER_OPERATION_OPENING};
};

} // namespace elero
} // namespace esphome
