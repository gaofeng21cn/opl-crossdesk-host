// SPDX-License-Identifier: GPL-3.0-only

#include "runtime/gui_runtime.h"

#include <SDL3/SDL_timer.h>
#include <stream_names.h>
#include <web_clipboard_protocol.h>
#include <tuple>
#include <utility>

#include "rd_log.h"
#include "platform/windows/screen_capturer/dxgi_cursor_state.h"

namespace crossdesk {
namespace {
using Json = nlohmann::json;
Json DeviceInfo(const TrustedDevices::Device& device) {
  return {{"key", device.public_key}, {"name", device.name}, {"device", device.device_id}};
}
auto ServerSettings(const ConfigCenter& config) {
  return std::tuple(config.IsSelfHosted(), config.GetSignalServerHost(),
                    config.GetSignalServerPort());
}
}  // namespace

TrustedDevices::Device GuiRuntime::ReadLocalHostDevice(const Json& message) {
  return {message.at("key").get<std::string>(), message.at("name").get<std::string>(),
          message.at("device").get<std::string>()};
}

bool GuiRuntime::SendLocalHostCommand(Json message) {
  return local_host_ && local_host_->Send(message);
}

bool GuiRuntime::ForwardUserSessionData(const std::string& id,
    const std::string& stream, const char* data, size_t size, bool trusted) {
  if (!trusted && stream != control_data_label_) return true;
  const bool user_stream = stream == file_label_ || stream == file_feedback_label_ ||
      stream == clipboard_label_ || stream == web_clipboard::kStream ||
      stream == kClipboardFilesStream;
  Json action;
  if ((stream == control_data_label_ || stream == kWebControlStream) && size <= 65536)
    action = Json::parse(data, data + size, nullptr, false);
  const auto type = action.is_object() ? action.value("type", Json{}) : Json{};
  const bool host_info = type == static_cast<int>(ControlType::host_infomation);
  const bool preview = type == "deskhub_preview";
  const bool user_control = type == "file_browser" ||
      (stream == control_data_label_ && type == static_cast<int>(ControlType::microphone_request)) ||
      type == static_cast<int>(ControlType::privacy_command);
  const bool audio = type == static_cast<int>(ControlType::audio_capture);
  uint64_t epoch = 0;
  int64_t connected_at = 0;
  {
    std::lock_guard lock(local_host_state_mutex_);
    const auto found = local_controller_info_.find(id);
    if (found == local_controller_info_.end()) return user_stream || user_control;
    if (!found->second.contains("epoch")) {
      // The first status snapshot after admission will carry this metadata.
      // Commands and user data must not reach the GUI before then.
      if (host_info) found->second["host_info"] = std::move(action);
      return user_stream || user_control;
    }
    if (!trusted) return true;
    epoch = found->second.at("epoch");
    connected_at = found->second.value("connected_at", int64_t{0});
    if (host_info) found->second["host_info"] = action;
    if (preview) found->second["preview"] = action;
  }
  if (local_gui_ready_ && local_host_ &&
      (user_stream || user_control || host_info || preview || audio)) {
    // IPC uses the native label; the Web alias belongs to the SCTP boundary.
    const auto& forwarded_stream = stream == kWebControlStream ? control_data_label_ : stream;
    if (!local_host_->Send({{"op", "data"}, {"id", id}, {"epoch", epoch},
        {"connected_at", connected_at}, {"stream", forwarded_stream},
        {"bytes", Json::binary(std::vector<uint8_t>(data, data + size))}})) {
      LOG_WARN(
          "Cannot forward user-session data on {}; reconnecting local frontend",
          stream);
      local_gui_ready_ = false;
      // Reset the mirrored sessions so an incomplete reliable stream fails
      // explicitly. Never fall through to file/clipboard handling as SYSTEM.
      local_host_->Reconnect();
    }
  }
  return user_stream || user_control;
}

void GuiRuntime::PublishLocalHostStatus() {
  if (!local_host_ || !local_gui_ready_) return;
  Json controllers = Json::object();
  for (const auto& id : ConnectedControllers()) {
    if (!IsAuthorizedController(id)) continue;
    Json info;
    {
      std::lock_guard lock(local_host_state_mutex_);
      const auto found = local_controller_info_.find(id);
      if (found == local_controller_info_.end() || !found->second.contains("epoch")) continue;
      info = found->second;
    }
    if (auto device = VerifiedController(id)) info["verified"] = DeviceInfo(*device);
    controllers[id] = std::move(info);
  }
  bool password_pending = false;
  {
    std::lock_guard lock(password_change_mutex_);
    password_pending = password_change_pending_ || credential_recovery_in_progress_;
  }
  Json status{{"op", "status"}, {"online", signal_connected_.load()},
      {"identity", settings_.ActiveIdentity()}, {"self_hosted", config_center_->IsSelfHosted()},
      {"controllers", std::move(controllers)},
      {"capture", screen_capturer_is_started_ && host_capture_tick_ != 0 &&
                  SDL_GetTicks() - host_capture_tick_.load() < 2000},
      {"privacy_virtual_frame", privacy_.DisplayOffFrameTime()},
      {"cursor_owned", devices_.OwnsNativeCursor()},
      {"password_pending", password_pending}, {"identity_rejected", CanRegisterDevice()}};
  // Settings/trust mutations invalidate this profile; reattachment sends a
  // full snapshot. Frequent heartbeats carry only changed large fields.
  // Do not advertise IP-only until MiniRTC has finished destroying its peers.
  // A JSON null is an explicit transition; an absent field identifies older hosts.
  status["ip_direct_only"] = IdConnectionsAllowed() ? Json(false)
      : IdConnectionsStopped() ? Json(true) : Json(nullptr);
  status["ip_cleanup_failed"] = IdPeerCleanupFailed();
  const bool refresh_profile = local_host_profile_dirty_.exchange(false);
  if (refresh_profile) {
    // The GUI reads these fixed log files under its own Windows token.
    const auto directory = std::filesystem::path(dll_log_path_).u8string();
    status["diagnostic_log_directory"] = std::string(directory.begin(), directory.end());
    status["config"] = config_center_->ExportSharedHostConfig();
    auto& trusted = status["trusted"] = Json::array();
    if (trusted_devices_)
      for (const auto& device : trusted_devices_->List()) trusted.push_back(DeviceInfo(device));
  }
  for (const char* field : {"config", "trusted", "controllers"}) {
    if (status.contains(field) && local_host_status_.values.contains(field) &&
        status.at(field) == local_host_status_.values.at(field)) status.erase(field);
  }
  if (local_host_->Send(status)) local_host_status_.values.update(status);
  else if (refresh_profile) local_host_profile_dirty_ = true;
}

void GuiRuntime::TickUnattendedLocalHost(
    const std::function<bool(const std::string&)>& request_password,
    const std::function<void(bool)>& apply_settings,
    const std::function<void()>& stop_id_connections) {
  if (!local_host_) return;
  const auto error = [this](const std::string& message) {
    local_host_->Send({{"op", "error"}, {"message", message}});
  };
  for (const auto& message : local_host_->Receive()) {
    try {
      const auto op = message.at("op").get<std::string>();
      if (op == "attached" || op == "detached" || op == "hello") {
        local_host_status_.Reset();
        local_host_profile_dirty_ = true;
      }
      if (op == "attached" || op == "hello" || op == "detached") {
        local_gui_ready_ = op != "detached";
        if (op == "detached") {
          std::string id;
          uint32_t request;
          {
            std::lock_guard lock(incoming_microphone_mutex_);
            id.swap(incoming_microphone_controller_);
            request = std::exchange(incoming_microphone_request_, 0);
          }
          if (request) SendMicrophoneStatus(id, {request, MicrophoneState::unavailable});
          SharedDxgiCursorState().SetExternalCursorHidden(false);
          devices_.SetNativeCursorPolicy(true, true);
        }
        if (op == "hello") {
          devices_.SetNativeCursorPolicy(message.value("privacy_on_connect", true),
              message.value("privacy_requested", true));
        }
        PublishLocalHostStatus();
        for (const auto& id : ConnectedControllers()) AnnounceHostCapabilities(id);
        LOG_INFO("User-session frontend {}; RTC host remains running",
                 local_gui_ready_ ? "attached" : "detached");
        continue;
      }
      if (!local_gui_ready_) continue;
      if (op == "privacy_cursor") {
        if (message.contains("requested"))
          devices_.SetNativeCursorPolicy(host_cursor_default_, message.at("requested").get<bool>());
        const bool hidden = message.at("hidden").get<bool>();
        if (hidden != SharedDxgiCursorState().ExternalCursorHidden()) {
          SharedDxgiCursorState().SetExternalCursorHidden(hidden);
          LOG_INFO("Host cursor: user-session privacy cursor hidden={}", hidden);
        }
        continue;
      }
      if (op == "data" || op == "audio" || op == "disconnect") {
        const auto id = message.at("id").get<std::string>();
        if (!IsAuthorizedController(id)) continue;
        {
          std::lock_guard lock(local_host_state_mutex_);
          const auto found = local_controller_info_.find(id);
          if (found == local_controller_info_.end() || !found->second.contains("epoch") ||
              message.at("epoch") != found->second.at("epoch")) continue;
        }
        if (op == "disconnect") { CloseServerController(id); continue; }
        const auto& bytes = message.at("bytes").get_binary();
        const auto stream = message.at("stream").get<std::string>();
        if (bytes.empty()) continue;
        if (op == "audio") {
          if (stream != audio_label_ || bytes.size() > 65536) continue;
          WithController(id, [&](MiniRtcPeerPtr* peer, const std::string& wire) {
            MiniRtcAudioFrame frame{};
            frame.data = reinterpret_cast<const char*>(bytes.data());
            frame.size = bytes.size();
            frame.captured_timestamp = MiniRtcGetSystemTimeMicros(peer);
            return MiniRtcSendAudioFrameToPeer(peer, &frame, audio_label_.c_str(),
                                             wire.data(), wire.size());
          });
        } else if (stream == file_label_ || stream == file_feedback_label_ ||
                   stream == clipboard_label_ || stream == web_clipboard::kStream ||
                   stream == kClipboardFilesStream ||
                   stream == control_data_label_) {
          // Forward PCM only after the user-session GUI opened its virtual cable.
          if (stream == control_data_label_ && bytes.size() <= 512) {
            const std::string_view payload(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            if (payload.find("\"microphone\"") != std::string_view::npos) {
              RemoteAction status{};
              if (status.from_json(std::string(payload)) && status.type == ControlType::microphone_status) {
                std::lock_guard lock(incoming_microphone_mutex_);
                if (status.microphone.state == MicrophoneState::ready) {
                  incoming_microphone_controller_ = id;
                  incoming_microphone_request_ = status.microphone.request_id;
                } else if (id == incoming_microphone_controller_ &&
                           incoming_microphone_request_ == status.microphone.request_id) {
                  incoming_microphone_controller_.clear();
                  incoming_microphone_request_ = 0;
                }
              }
            }
          }
          SendControllerData(id, reinterpret_cast<const char*>(bytes.data()), bytes.size(), stream.c_str());
        }
      } else if (op == "signal") {
        const auto text = message.at("message").get<std::string>();
        const auto request = Json::parse(text, nullptr, false);
        const auto type = request.is_object() ? request.value("type", Json{}) : Json{};
        // Authentication, credential changes and connection ownership stay
        // exclusively in the persistent host's own signaling exchange.
        if (IdConnectionsAllowed() && peer_ &&
            (type == "recent_connections_presence" || type == "announcements_list"))
          MiniRtcSendSignalMessage(peer_, text.data(), text.size());
      } else if (op == "password") {
        if (!IdConnectionsAllowed()) continue;
        if (!request_password(message.at("password").get<std::string>()))
          error("Invalid host password");
      } else if (op == "ip_policy") {
        const bool only = message.at("only").get<bool>();
        const auto request = message.at("request").get<uint64_t>();
        std::string diagnostic;
        if (config_center_->IsIpDirectOnly() != only) {
          // Persist the machine policy before switching signaling modes.
          if (!shared_identity_->Publish(config_center_->ExportSharedHostConfig(only),
                                         diagnostic)) {
            LOG_ERROR("Cannot save the host IP policy: {}", diagnostic);
            if (!local_host_->Send({{"op", "ip_policy_rejected"}, {"request", request}}))
              local_host_->Reconnect();
            continue;
          }
          config_center_->UsePersistedHostIpPolicy(only);
          if (only) stop_id_connections();
          local_host_profile_dirty_ = true;
        }
        PublishLocalHostStatus();
      } else if (op == "config") {
        const auto previous = config_center_->ExportSharedHostConfig();
        const auto server = ServerSettings(*config_center_);
        bool ok = config_center_->ApplySharedHostConfig(message.at("config")) == 0;
        const bool reconnect = server != ServerSettings(*config_center_);
        if (ok && reconnect && HasActiveSession()) {
          config_center_->ApplySharedHostConfig(previous);
          ok = false;
        }
        if (ok) {
          devices_.SetNativeCursorPolicy(message.value("privacy_on_connect", true),
                                         host_cursor_preference_);
          ok = PublishSharedIdentity(true);
          apply_settings(reconnect);
          TickControllerTrust();
        }
        if (!local_host_->Send({{"op", "config_result"}, {"ok", ok},
                                {"request", message.at("request")}})) {
          LOG_WARN("Cannot acknowledge host settings; reconnecting local frontend");
          local_host_->Reconnect();
        }
        if (!ok) error("Could not apply host settings while a connection is active");
      } else if (op == "connection_settings") {
        const auto turn = message.at("turn").get<int>();
        const int codec = message.value("codec", message.value("av1", false) ? 1 : 0);
        if (peer_ && turn >= 0 && turn <= 3 && codec >= 0 &&
            codec <= static_cast<int>(MiniRtcVideoCodec::H265)) {
          MiniRtcConnectionParams params{};
          params.video_codec = static_cast<MiniRtcVideoCodec>(codec);
          params.hardware_acceleration = message.value("hardware_acceleration", true);
          params.turn_mode = static_cast<MiniRtcTurnMode>(turn);
          params.desktop_encoding_mode = config_center_->GetDesktopEncodingMode();
          if (message.contains("disable_desktop_realtime_rate_control")) {
            params.desktop_encoding_mode = message.at("disable_desktop_realtime_rate_control").get<bool>()
                ? MiniRtcDesktopEncodingMode::EncoderDefault : MiniRtcDesktopEncodingMode::LowLoad;
          }
          MiniRtcUpdateConnectionParams(peer_, &params);
        }
      } else if (op == "reconnect" || op == "register_device") {
        const bool register_device = op == "register_device";
        const bool target_matches = !register_device ||
            (message.at("device") == std::string(client_id_) &&
             message.at("server") == config_center_->GetSignalServerHost() &&
             message.at("port") == config_center_->GetSignalServerPort());
        const bool accepted = target_matches && !HasActiveSession() &&
                              ForceSignalReconnect(register_device) == 0;
        if (message.contains("request")) {
          local_host_->Send({{"op", "reconnect_result"}, {"request", message.at("request")},
                             {"ok", accepted}});
        } else if (!accepted) {
          error("Cannot reconnect host signaling during an active session or while the peer is unavailable");
        }
        LOG_INFO("Host signaling reconnect request accepted={}", accepted);
        PublishLocalHostStatus();
      } else if (op == "trust_add") {
        if (!AddTrustedDevice(ReadLocalHostDevice(message))) error("Could not add trusted device");
      } else if (op == "trust_remove") {
        if (!RemoveTrustedDevice(message.at("key"))) error("Could not remove trusted device");
      }
    } catch (const std::exception&) {
      LOG_WARN("Ignored malformed local host message");
    }
  }
  if (GetTickCount64() >= next_local_host_status_) {
    next_local_host_status_ = GetTickCount64() + 250;
    PublishLocalHostStatus();
  }
}
}  // namespace crossdesk
