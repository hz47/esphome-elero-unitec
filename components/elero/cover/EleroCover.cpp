#include "EleroCover.h"
#include "esphome/core/log.h"

namespace esphome {
namespace elero {

using namespace esphome::cover;

static const char *const TAG = "elero.cover";

void EleroCover::dump_config() {
  LOG_COVER("", "Elero Cover", this);
}

void EleroCover::setup() {
  this->parent_->register_cover(this);

  // Persist the rolling-code counter across reboots. Without this, the counter resets to
  // 1 on boot; for HA-only control (no physical-remote press to re-sync) that can land
  // behind what the blind last accepted, so commands get rejected. We save every few
  // steps and restore one interval AHEAD to cover un-persisted increments - kept small
  // to stay inside the rolling-code window. sync_counter() still re-aligns to the real
  // remote whenever it's heard. Key on remote_addr (unique per blind).
  this->counter_pref_ = global_preferences->make_preference<uint8_t>(this->command_.remote_addr ^ 0x656c726f);
  uint8_t saved = 0;
  if(this->counter_pref_.load(&saved)) {
    uint16_t restored = (uint16_t)saved + ELERO_COUNTER_SAVE_INTERVAL;
    if(restored > 0xff) restored -= 0xff;   // wrap 256->1 (skip 0, like increase_counter)
    this->command_.counter = (uint8_t)restored;
  }

  auto restore = this->restore_state_();
  if (restore.has_value()) {
    restore->apply(this);
  } else {
    if((this->open_duration_ > 0) && (this->close_duration_ > 0))
      this->position = 0.5f;
  }
}

void EleroCover::loop() {
  uint32_t intvl = this->poll_intvl_;
  uint32_t now = millis();
  // Skip the 2-second movement poll when polling is disabled (poll_interval: never).
  // For typ-0x45 assumed-state blinds the poll never updates anything (status only
  // routes on 0xca/0xc9), but it burns a rolling-counter step every 2s and hogs the
  // single radio during a Stop - drifting our counter past the blind's acceptance
  // window (the intermittent "doesn't react"). Position is time-based, so
  // recompute_position / is_at_target / the movement-timeout finalize don't need it.
  if(this->current_operation != COVER_OPERATION_IDLE && this->poll_intvl_ != 0xFFFFFFFFUL) {
    if((now - ELERO_TIMEOUT_MOVEMENT) < this->movement_start_)
      intvl = ELERO_POLL_INTERVAL_MOVING;
  }

  if((now > this->poll_offset_) && (now - this->poll_offset_ - this->last_poll_) > intvl) {
    this->queue_command_(this->command_check_);
    this->last_poll_ = now - this->poll_offset_;
  }

  this->handle_commands(now);

  if((this->current_operation != COVER_OPERATION_IDLE) && (this->open_duration_ > 0) && (this->close_duration_ > 0)) {
    this->recompute_position();
    if(this->is_at_target()) {
      this->queue_command_(this->command_stop_);
      this->current_operation = COVER_OPERATION_IDLE;
      this->target_position_ = COVER_OPEN;
    } else if(((this->target_position_ == COVER_OPEN)   && (this->position >= 1.0f)) ||
              ((this->target_position_ == COVER_CLOSED) && (this->position <= 0.0f))) {
      // Full open/close: the blind stops itself at the end stop (we send no stop
      // command). Once our timed position reaches the limit, finalize the state to
      // IDLE - otherwise the cover stays "opening/closing" and keeps polling for up
      // to ELERO_TIMEOUT_MOVEMENT (2 minutes).
      this->current_operation = COVER_OPERATION_IDLE;
      this->publish_state();
    }

    // Publish position every second
    if(now - this->last_publish_ > 1000) {
      this->publish_state(false);
      this->last_publish_ = now;
    }
  }
}

bool EleroCover::is_at_target() {
  // We return false as we don't want to send a stop command for completely open or
  // close - this is handled by the cover
  if((this->target_position_ == COVER_OPEN) || (this->target_position_ == COVER_CLOSED))
    return false;

  switch (this->current_operation) {
    case COVER_OPERATION_OPENING:
      return this->position >= this->target_position_;
    case COVER_OPERATION_CLOSING:
      return this->position <= this->target_position_;
    case COVER_OPERATION_IDLE:
    default:
      return true;
  }
}

void EleroCover::queue_command_(uint8_t cmd) {
  // A newer command supersedes any pending repeat of the previous one.
  this->repeat_packets_left_ = 0;
  this->commands_to_send_.push(cmd);
}

void EleroCover::handle_commands(uint32_t now) {
  if((now - this->last_command_) > ELERO_DELAY_SEND_PACKETS) {
    if(this->commands_to_send_.size() > 0) {
      // Don't key up while another cover's burst is (just) on air.
      if(!this->parent_->may_transmit(this, now))
        return;
      this->command_.payload[4] = this->commands_to_send_.front();
      if(this->parent_->send_command(&this->command_)) {
        this->parent_->note_transmit(this, now);
        this->send_packets_++;
        this->send_retries_ = 0;
        if(this->send_packets_ >= ELERO_SEND_PACKETS) {
          // Arm ONE delayed repeat of this command with the SAME counter (the blind treats it
          // as the same press; if the first burst got through, the repeat is a harmless duplicate).
          this->repeat_cmd_ = this->commands_to_send_.front();
          this->repeat_counter_ = this->command_.counter;
          this->repeat_packets_left_ = ELERO_SEND_PACKETS;
          this->repeat_at_ = now + ELERO_REPEAT_DELAY;
          this->commands_to_send_.pop();
          this->send_packets_ = 0;
          this->increase_counter();
          // If another command is already queued behind this one, the repeat is moot.
          if(!this->commands_to_send_.empty())
            this->repeat_packets_left_ = 0;
        }
      } else {
        ESP_LOGD(TAG, "Retry #%d for blind 0x%02x", this->send_retries_, this->command_.blind_addr);
        this->send_retries_++;
        if(this->send_retries_ > ELERO_SEND_RETRIES) {
          ESP_LOGE(TAG, "Hit maximum number of retries, giving up.");
          this->send_retries_ = 0;
          this->commands_to_send_.pop();
        }
      }
      this->last_command_ = now;
    } else if((this->repeat_packets_left_ > 0) && ((int32_t)(now - this->repeat_at_) >= 0)) {
      if(!this->parent_->may_transmit_repeat(this, now))
        return;
      // Send the repeat from a copy so command_ (live counter) is untouched.
      t_elero_command rep = this->command_;
      rep.counter = this->repeat_counter_;
      rep.payload[4] = this->repeat_cmd_;
      ESP_LOGD(TAG, "Repeat cmd 0x%02x cnt %d for remote 0x%06x", this->repeat_cmd_, this->repeat_counter_, this->command_.remote_addr);
      this->parent_->send_command(&rep);
      this->parent_->note_transmit(this, now);
      this->repeat_packets_left_--;
      this->last_command_ = now;
    }
  }
}

void EleroCover::request_status() {
  ESP_LOGI(TAG, "Status request (check 0x%02x) for remote 0x%06x", this->command_check_, this->command_.remote_addr);
  this->queue_command_(this->command_check_);
  this->last_command_ = millis() - ELERO_DELAY_SEND_PACKETS - 1;
}

float EleroCover::get_setup_priority() const { return setup_priority::DATA; }

cover::CoverTraits EleroCover::get_traits() {
  auto traits = cover::CoverTraits();
  traits.set_supports_stop(true);
  if((this->open_duration_ > 0) && (this->close_duration_ > 0))
    traits.set_supports_position(true);
  else
    traits.set_supports_position(false);
  traits.set_supports_toggle(true);
  traits.set_is_assumed_state(true);
  traits.set_supports_tilt(this->supports_tilt_);
  return traits;
}

void EleroCover::set_rx_state(uint8_t state) {
  ESP_LOGV(TAG, "Got state: 0x%02x for blind 0x%02x", state, this->command_.blind_addr);
  float pos = this->position;
  float current_tilt = this->tilt;
  CoverOperation op = this->current_operation;

  switch(state) {
  case ELERO_STATE_TOP:
    pos = COVER_OPEN;
    op = COVER_OPERATION_IDLE;
    current_tilt = 0.0;
    break;
  case ELERO_STATE_BOTTOM:
    pos = COVER_CLOSED;
    op = COVER_OPERATION_IDLE;
    current_tilt = 0.0;
    break;
  case ELERO_STATE_START_MOVING_UP:
  case ELERO_STATE_MOVING_UP:
    op = COVER_OPERATION_OPENING;
    current_tilt = 0.0;
    break;
  case ELERO_STATE_START_MOVING_DOWN:
  case ELERO_STATE_MOVING_DOWN:
    op = COVER_OPERATION_CLOSING;
    current_tilt = 0.0;
    break;
  case ELERO_STATE_TILT:
    op = COVER_OPERATION_IDLE;
    current_tilt = 1.0;
    break;
  case ELERO_STATE_STOPPED:
    op = COVER_OPERATION_IDLE;
    current_tilt = 0.0;
    break;
  default:
    op = COVER_OPERATION_IDLE;
    current_tilt = 0.0;
  }

  if((pos != this->position) || (op != this->current_operation) || (current_tilt != this->tilt)) {
    this->position = pos;
    this->tilt = current_tilt;
    this->current_operation = op;
    this->publish_state();
  }
}

void EleroCover::increase_counter() {
  if(this->command_.counter == 0xff)
    this->command_.counter = 1;
  else
    this->command_.counter += 1;

  // Persist every few steps (not every step) to limit flash wear; ESPHome coalesces the
  // actual write. The restore in setup() adds the same interval as a forward margin.
  if(++this->counter_writes_ >= ELERO_COUNTER_SAVE_INTERVAL) {
    this->counter_writes_ = 0;
    this->counter_pref_.save(&this->command_.counter);
  }
}

void EleroCover::control(const cover::CoverCall &call) {
  if (call.get_stop()) {
    this->start_movement(COVER_OPERATION_IDLE);
  }
  if (call.get_position().has_value()) {
    auto pos = *call.get_position();
    this->target_position_ = pos;
    if((pos > this->position) || (pos == COVER_OPEN)) {
      this->start_movement(COVER_OPERATION_OPENING);
    } else {
      this->start_movement(COVER_OPERATION_CLOSING);
    }
  }
  if (call.get_tilt().has_value()) {
    auto tilt = *call.get_tilt();
    if(tilt > 0) {
      this->queue_command_(this->command_tilt_);
      this->tilt = 1.0;
    } else {
      this->tilt = 0.0;
    }
  }
  if (call.get_toggle().has_value()) {
    if(this->current_operation != COVER_OPERATION_IDLE) {
      this->start_movement(COVER_OPERATION_IDLE);
    } else {
      if(this->position == COVER_CLOSED || this->last_operation_ == COVER_OPERATION_CLOSING) {
        this->target_position_ = COVER_OPEN;
        this->start_movement(COVER_OPERATION_OPENING);
      } else {
        this->target_position_ = COVER_CLOSED;
        this->start_movement(COVER_OPERATION_CLOSING);
      }
    }
  }
}

// FIXME: Most of this should probably be moved to the
// handle_commands function to only publish a new state
// if at least the transmission was successful
void EleroCover::start_movement(CoverOperation dir) {
  switch(dir) {
    case COVER_OPERATION_OPENING:
      ESP_LOGV(TAG, "Sending OPEN command");
      this->queue_command_(this->command_up_);
      // Reset tilt state on movement
      this->tilt = 0.0;
      this->last_operation_ = COVER_OPERATION_OPENING;
    break;
    case COVER_OPERATION_CLOSING:
      ESP_LOGV(TAG, "Sending CLOSE command");
      this->queue_command_(this->command_down_);
      // Reset tilt state on movement
      this->tilt = 0.0;
      this->last_operation_ = COVER_OPERATION_CLOSING;
    break;
    case COVER_OPERATION_IDLE:
      // Make STOP responsive: drop any queued poll/movement packets so the stop
      // command transmits on the very next cycle instead of waiting behind them.
      std::queue<uint8_t>().swap(this->commands_to_send_);
      // BUGFIX (rolling code): if a command was only partially sent, its counter has
      // NOT been advanced yet (increase_counter() runs only after a full 2-packet send).
      // Reusing that counter for STOP makes the blind reject it as a replay and keep
      // moving. Burn exactly ONE step (only one - jumping further would overshoot the
      // blind's rolling-code acceptance window) so STOP carries a fresh forward code.
      if(this->send_packets_ > 0)
        this->increase_counter();
      this->send_packets_ = 0;
      this->queue_command_(this->command_stop_);   // one push = 2 on-air packets, same as up/down
    break;
  }

  // Fire packet #1 on the next loop() instead of waiting up to ELERO_DELAY_SEND_PACKETS
  // (50 ms) for the inter-packet gate - removes dead time from every press (up/down/stop).
  this->last_command_ = millis() - ELERO_DELAY_SEND_PACKETS - 1;

  if(dir == this->current_operation)
    return;

  this->current_operation = dir;
  this->movement_start_ = millis();
  this->last_recompute_time_ = millis();
  this->publish_state();
}

void EleroCover::recompute_position() {
  if(this->current_operation == COVER_OPERATION_IDLE)
    return;


  float dir;
  float action_dur;
  switch (this->current_operation) {
    case COVER_OPERATION_OPENING:
      dir = 1.0f;
      action_dur = this->open_duration_;
      break;
    case COVER_OPERATION_CLOSING:
      dir = -1.0f;
      action_dur = this->close_duration_;
      break;
    default:
      return;
  }

  const uint32_t now = millis();
  this->position += dir * (now - this->last_recompute_time_) / action_dur;
  this->position = clamp(this->position, 0.0f, 1.0f);

  this->last_recompute_time_ = now;

}

} // namespace elero
} // namespace esphome
