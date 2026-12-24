#include "runtime/gui_runtime.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>

#include "rd_log.h"
#include "stream_names.h"

namespace crossdesk {
using namespace std::chrono_literals;

void GuiRuntime::ShareLocalCursorState() {
  constexpr auto kCursorEchoSuppressionInterval = 300ms;
  constexpr auto kCursorStateHeartbeatInterval = 500ms;
  constexpr auto kCursorPositionShareInterval = 16ms;
  constexpr float kCursorPositionEpsilon = 0.00005f;

  struct Controller {
    std::string id;
    uint64_t epoch;
    bool supports_bitmap;
  };
  std::vector<Controller> connected_controllers;
  {
    std::shared_lock lock(connection_status_mutex_);
    connected_controllers.reserve(connection_status_.size());
    for (const auto& [remote_id, status] : connection_status_) {
      if (UsesHostMirror(remote_id)) continue;
      if (status == MiniRtcConnectionConnected) {
        const auto epoch = controller_connection_epochs_.find(remote_id);
        if (epoch != controller_connection_epochs_.end())
          connected_controllers.push_back({remote_id, epoch->second,
                                           cursor_image_controllers_.contains(remote_id)});
      }
    }
  }
  if (!is_server_mode_ || connected_controllers.empty()) {
    cursor_delivery_states_.clear();
    return;
  }

  CursorState sampled{};
  std::shared_ptr<const CapturedCursorImage> bitmap;
  const bool needs_bitmap = std::any_of(connected_controllers.begin(), connected_controllers.end(),
                                       [](const auto& controller) { return controller.supports_bitmap; });
  const bool sample_ok = cursor_state_provider_.Sample(
      devices_.display_info_list(), selected_display_, &sampled, needs_bitmap ? &bitmap : nullptr);
  if (!sample_ok) {
    sampled.render_mode = CursorRenderMode::unknown;
    if (sampled.hidden_reason == CursorHiddenReason::unspecified) {
      sampled.hidden_reason = CursorHiddenReason::sampling_failed;
    }
  } else if (sampled.render_mode == CursorRenderMode::legacy) {
    // Providers without platform-specific presentation metadata only need to
    // sample visible/shape; normalize that common case once for every peer.
    sampled.render_mode = sampled.visible ? CursorRenderMode::separate
                                          : CursorRenderMode::hidden;
    sampled.hidden_reason = sampled.visible ? CursorHiddenReason::unspecified
                                            : CursorHiddenReason::system_hidden;
  }

  const std::string* encoded_image = nullptr;
  if (sample_ok && sampled.visible && sampled.render_mode == CursorRenderMode::separate && bitmap) {
    if (last_captured_cursor_image_ != bitmap) {
      last_captured_cursor_image_ = bitmap;
      last_captured_cursor_image_id_ = CursorImageId(*bitmap);
    }
    const auto id = last_captured_cursor_image_id_;
    if (!encoded_cursor_images_.Touch(id))
      encoded_cursor_images_.Insert(id, EncodeCursorImage(*bitmap, id));
    encoded_image = encoded_cursor_images_.Find(id);
    if (!encoded_image->empty()) sampled.image_id = id;
  }

  const auto now = std::chrono::steady_clock::now();

  std::unordered_map<std::string, std::chrono::steady_clock::time_point>
      last_input_times;
  {
    std::lock_guard lock(remote_pointer_input_mutex_);
    for (const auto& controller : connected_controllers) {
      const auto& remote_id = controller.id;
      const auto input_it = last_remote_pointer_input_time_.find(remote_id);
      if (input_it != last_remote_pointer_input_time_.end()) {
        last_input_times.emplace(remote_id, input_it->second);
      }
    }
  }

  std::unordered_set<std::string> connected_ids;
  for (const auto& controller : connected_controllers) connected_ids.insert(controller.id);
  std::erase_if(cursor_delivery_states_, [&](const auto& entry) {
    return connected_ids.find(entry.first) == connected_ids.end();
  });

  struct CursorRecipient {
    std::string remote_id;
    bool include_position = true;
    uint64_t image_id = 0;
  };
  std::vector<CursorRecipient> recipients;
  for (const auto& [remote_id, epoch, supports_bitmap] : connected_controllers) {
    auto& delivery = cursor_delivery_states_[remote_id];
    if (delivery.connection_epoch != epoch) {
      delivery = {};
      delivery.connection_epoch = epoch;
    }
    const auto input_it = last_input_times.find(remote_id);
    const bool suppress_position =
        input_it != last_input_times.end() &&
        input_it->second != std::chrono::steady_clock::time_point{} &&
        now - input_it->second < kCursorEchoSuppressionInterval;
    delivery.feedback_pending =
        delivery.feedback_pending || suppress_position;

    const auto image_id = supports_bitmap ? sampled.image_id : 0;
    const CursorState& previous = delivery.last_sent;
    const bool shape_changed =
        image_id != previous.image_id ||
        !delivery.has_sent || sampled.render_mode != previous.render_mode ||
        sampled.hidden_reason != previous.hidden_reason ||
        (sample_ok &&
         (sampled.visible != previous.visible || sampled.shape != previous.shape ||
          std::abs(sampled.visual_offset_x - previous.visual_offset_x) >
              kCursorPositionEpsilon ||
          std::abs(sampled.visual_offset_y - previous.visual_offset_y) >
              kCursorPositionEpsilon));
    // Preserve sub-point cursor motion. At 10x client zoom, the old roughly
    // one-logical-pixel threshold became several visible phone points.
    const bool position_changed =
        sample_ok &&
        (!delivery.has_sent || sampled.position_valid != previous.position_valid ||
         sampled.display_id != previous.display_id ||
         (sampled.position_valid && previous.position_valid &&
          (std::abs(sampled.x - previous.x) > kCursorPositionEpsilon ||
           std::abs(sampled.y - previous.y) > kCursorPositionEpsilon)));
    const bool position_update_due =
        position_changed &&
        (delivery.last_sent_time.time_since_epoch().count() == 0 ||
         now - delivery.last_sent_time >= kCursorPositionShareInterval);
    const bool heartbeat_due =
        delivery.last_sent_time.time_since_epoch().count() == 0 ||
        now - delivery.last_sent_time >= kCursorStateHeartbeatInterval;
    // Position feedback waits for a good sample and the echo-suppression
    // interval. Appearance changes and heartbeats are independent of both.
    const bool include_position = sample_ok && !suppress_position;
    if (shape_changed || heartbeat_due ||
        (include_position && (delivery.feedback_pending || position_update_due))) {
      recipients.push_back({remote_id, include_position, image_id});
    }
  }
  if (recipients.empty()) return;

  sampled.seq = ++cursor_state_sequence_;
  for (const auto& recipient : recipients) {
    auto& delivery = cursor_delivery_states_[recipient.remote_id];
    CursorState outgoing = sampled;
    outgoing.image_id = recipient.image_id;
    if (!sample_ok) {
      // Explicitly report unknown to new receivers, but retain the last
      // presentation for peers that only understand visible/shape.
      outgoing = delivery.has_sent ? delivery.last_sent : CursorState{};
      if (!delivery.has_sent) {
        outgoing.visible = true;
        outgoing.shape = RemoteCursorShape::default_cursor;
      }
      outgoing.seq = sampled.seq;
      outgoing.image_id = 0;
      outgoing.render_mode = sampled.render_mode;
      outgoing.hidden_reason = sampled.hidden_reason;
    }
    outgoing.position_update = recipient.include_position;
    if (!recipient.include_position) {
      // Keep legacy receivers at their last acknowledged position as well.
      // New receivers honor position_update=false and leave their optimistic
      // local position untouched.
      outgoing.position_valid =
          delivery.has_sent && delivery.last_sent.position_valid;
      outgoing.x = delivery.has_sent ? delivery.last_sent.x : 0.5f;
      outgoing.y = delivery.has_sent ? delivery.last_sent.y : 0.5f;
      outgoing.display_id = delivery.has_sent
                                ? delivery.last_sent.display_id
                                : -1;
    }

    if (outgoing.image_id != 0 && !delivery.sent_images.Find(outgoing.image_id)) {
      const int result = SendControllerData(recipient.remote_id, encoded_image->data(),
                                            encoded_image->size(), kCursorImageStream);
      if (result == 0) {
        delivery.sent_images.Insert(outgoing.image_id, true);
        LOG_DEBUG("Sent cursor image: id={}, bytes={}", outgoing.image_id, encoded_image->size());
      } else {
        LOG_WARN("Send cursor image failed, ret={}", result);
        outgoing.image_id = 0;
      }
    }

    RemoteAction action{};
    action.type = ControlType::cursor_state;
    action.cs = outgoing;
    const std::string message = action.to_json();
    const int result = SendControllerData(recipient.remote_id, message.c_str(),
                                          message.size(), mouse_label_.c_str());
    if (result != 0) {
      LOG_WARN("Send cursor state failed, ret={}", result);
      continue;
    }

    if (!delivery.has_sent ||
        delivery.last_sent.render_mode != outgoing.render_mode ||
        delivery.last_sent.hidden_reason != outgoing.hidden_reason) {
      LOG_INFO("Send cursor presentation: mode={}, reason={}",
               static_cast<int>(outgoing.render_mode),
               static_cast<int>(outgoing.hidden_reason));
    }
    delivery.last_sent = outgoing;
    delivery.has_sent = true;
    if (recipient.include_position) {
      delivery.feedback_pending = false;
    }
    delivery.last_sent_time = now;
  }
}

}  // namespace crossdesk
