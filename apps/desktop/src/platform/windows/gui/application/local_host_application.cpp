#include "application/gui_application.h"

#include <algorithm>
#include <string_view>
#include <utility>

#include "interactive_desktop.h"
#include "service_host.h"
#include "localization.h"
#include "rd_log.h"
#include "platform/windows/screen_capturer/dxgi_cursor_state.h"

namespace crossdesk {
namespace {
using Json = nlohmann::json;
}  // namespace

void GuiApplication::PollHostPresence(uint64_t now) {
  if (!host_presence_worker_) {
    host_presence_worker_ = std::make_unique<ServiceQueryWorker>([](const std::string&) {
      ServiceQueryResult result;
      result.response = QueryCrossDeskService("host-presence", 500);
      return result;
    });
  }
  if (auto result = host_presence_worker_->Take()) {
    const auto status = Json::parse(result->response, nullptr, false);
    service_host_online_.reset();
    service_host_in_other_session_ = false;
    if (status.is_object() && status.contains("ok") && status["ok"] == true &&
        status.contains("online") && status["online"].is_boolean() &&
        status.contains("session_id") && status["session_id"].is_number_unsigned()) {
      service_host_online_ = status["online"].get<bool>();
      service_host_in_other_session_ = !IsCurrentProcessSession(status["session_id"].get<DWORD>());
    }
  }
  if (now >= next_host_presence_query_) {
    host_presence_worker_->RequestStatus();
    next_host_presence_query_ = now + 2000;
  }
}

void GuiApplication::TickLocalHost() {
  if (!local_host_) return;
  if (unattended_host_) {
    TickUnattendedLocalHost(
        [this](const std::string& password) { return RequestPasswordChange(password); },
        [this](bool reconnect) { ApplySettingsFromConfig(reconnect); },
        [this] { StopIdConnections(); });
    if (show_offline_warning_window_) {
      SendLocalHostCommand({{"op", "error"}, {"message", offline_warning_text_}});
      show_offline_warning_window_ = false;
    }
    return;
  }
  const auto error = [this](const std::string& message) {
    offline_warning_text_ = message;
    show_offline_warning_window_ = true;
  };
  const auto deliver = [this](const std::string& id, const std::string& stream,
                              const char* bytes, size_t size) {
    PeerEventHandler::OnReceiveDataBuffer(bytes, size, id.data(), id.size(),
        stream.data(), stream.size(), peer_events_.get());
  };
  const auto remove_mirror = [this](const std::string& id) {
    if (peer_events_) peer_events_->ApplyConnectionStatus(MiniRtcConnectionClosed, id);
    std::lock_guard lock(local_host_state_mutex_);
    mirrored_controllers_.erase(id);
    local_controller_info_.erase(id);
  };
  const auto ensure_mirror = [this, &remove_mirror](
      const std::string& id, uint64_t epoch, int64_t connected_at) {
    if (config_center_->IsIpDirectOnly() || !peer_ || !peer_events_ ||
        !epoch || id.empty() || id.size() > 128) return false;
    uint64_t existing = 0;
    {
      std::lock_guard lock(local_host_state_mutex_);
      const auto found = mirrored_controllers_.find(id);
      if (found != mirrored_controllers_.end()) existing = found->second;
    }
    if (existing == epoch) return true;
    local_host_status_.controllers_dirty = true;
    if (existing) remove_mirror(id);
    // Reattaching the frontend to the same service admission must retain a
    // manual deletion's generation while that remote controller stays online.
    auto saved = detached_mirror_history_.extract(id);
    if (saved && saved.mapped().first == epoch &&
        saved.mapped().second.record.connected_at == connected_at &&
        saved.mapped().second.store == thumbnail_) {
      std::unique_lock lock(connection_status_mutex_);
      controller_history_[id] = std::move(saved.mapped().second);
    }
    {
      std::lock_guard lock(local_host_state_mutex_);
      mirrored_controllers_[id] = epoch;
    }
    peer_events_->ApplyConnectionStatus(MiniRtcConnectionConnected, id, connected_at);
    return true;
  };
  for (auto& message : local_host_->Receive()) {
    try {
      const auto op = message.at("op").get<std::string>();
      if (op == "attached" || op == "detached") {
        local_host_status_.Reset();
        local_host_profile_dirty_ = true;
      }
      if (op == "attached" || op == "detached") {
        if (host_ip_policy_.Detach())
          error(localization::ip_only_host_unconfirmed[localization_language_index_]);
        host_ip_policy_deadline_ = 0;
        if (host_presence_worker_) host_presence_worker_->Reset();
        service_host_online_.reset();
        service_host_in_other_session_ = false;
        next_host_presence_query_ = 0;
        local_status_deadline_ = op == "attached" ? GetTickCount64() + 15000 : 0;
        SharedDxgiCursorState().SetExternalControllerAvailable(op == "attached");
        local_config_sent_ = false;
        local_cursor_hidden_sent_.reset();
        local_cursor_request_sent_.reset();
        local_cursor_policy_ready_ = false;
      }
      if (op == "attached") {
        LOG_INFO("GUI connected to the persistent host channel");
        local_host_->Send({{"op", "hello"},
            {"privacy_on_connect", config_center_->IsEnablePrivacyScreen()},
            {"privacy_requested", privacy_.Requested() || config_center_->IsEnablePrivacyScreen()}});
        if (local_reconnect_on_attach_ && GetTickCount64() < local_reconnect_deadline_)
          local_reconnect_on_attach_ = !local_host_->Send(
              {{"op", "reconnect"}, {"request", local_reconnect_request_}});
      } else if (op == "detached") {
        SharedDxgiCursorState().SetExternalCursorHidden(false);
        signal_connected_ = false;
        device_presence_cache_.SetSignalConnected(false);
        signal_status_ = MiniRtcSignalReconnecting;
        std::map<std::string, uint64_t> mirrors;
        {
          std::lock_guard lock(local_host_state_mutex_);
          mirrors = mirrored_controllers_;
        }
        for (const auto& [id, epoch] : mirrors) {
          {
            std::unique_lock lock(connection_status_mutex_);
            auto history = controller_history_.extract(id);
            if (history && history.mapped().store)
              detached_mirror_history_[id] = {epoch, std::move(history.mapped())};
          }
          remove_mirror(id);
        }
        privacy_.Disconnected();
      } else if (op == "status" && peer_ && local_host_->Connected()) {
        // Retain omitted fields across heartbeats, including while a local
        // settings request is pending. Detach/attach clears this snapshot.
        local_host_status_.Merge(message);
        const auto& status = local_host_status_.values;
        privacy_.NoteHostDisplayOffFrame(status.value("privacy_virtual_frame", uint64_t{0}));
        // Apply before mirroring Connected/resuming privacy. The GUI then
        // reuses this owner instead of launching another cursor hider.
        SharedDxgiCursorState().SetExternalCursorHidden(status.value("cursor_owned", false));
        if (message.contains("ip_direct_only")) {
          const auto& policy = message.at("ip_direct_only");
          // A null report means SYSTEM has committed IP-only and is draining peers.
          const std::optional<bool> stopped = policy.is_null()
              ? std::nullopt : std::optional(policy.get<bool>());
          const bool only = stopped.value_or(true);
          const bool was_only = config_center_->IsIpDirectOnly();
          host_ip_policy_.Report(stopped, status.value("ip_cleanup_failed", false));
          if (!host_ip_policy_.Pending()) host_ip_policy_deadline_ = 0;
          if (config_center_->MirrorHostIpPolicy(only) != 0 && was_only != only)
            LOG_WARN("Could not mirror the Windows host IP policy locally; will retry");
          if (only && !was_only) StopIdConnections();
        }
        const bool online = IdConnectionsAllowed() && status.at("online").get<bool>();
        local_status_deadline_ = GetTickCount64() + 15000;
        if (online && !signal_connected_) need_to_send_recent_connections_ = true;
        signal_connected_ = online;
        device_presence_cache_.SetSignalConnected(online);
        signal_status_ = online ? MiniRtcSignalConnected : MiniRtcSignalReconnecting;
        if (pending_local_config_.is_null()) {
          if (local_host_status_.config_dirty) {
            const auto& config = status.at("config").get_ref<const std::string&>();
            const bool changed = config != config_center_->ExportSharedHostConfig();
            if (!changed || config_center_->ApplySharedHostConfig(config) == 0) {
              local_host_status_.config_dirty = false;
              if (changed) ApplySettingsFromConfig(false);
            }
          }
          if (!local_host_status_.config_dirty && local_host_status_.identity_dirty) {
            // ApplyHostIdentity may activate the identity before a disk write
            // fails. Retry persistence even if ActiveIdentity already matches.
            local_host_status_.identity_dirty = !settings_.ApplyHostIdentity(
                status.at("identity"), status.at("self_hosted"));
          }
        }
        {
          std::lock_guard lock(password_change_mutex_);
          password_change_pending_ = status.at("password_pending");
          credential_recovery_in_progress_ = false;
          credential_recovery_attempt_pending_ = false;
        }
        if (local_host_status_.controllers_dirty) {
          bool applied = true;
          const auto& controllers = status.at("controllers");
          if (!controllers.empty() && std::all_of(controllers.begin(), controllers.end(),
                  [](const auto& info) { return info.contains("host_info"); }))
            local_cursor_policy_ready_ = true;
          std::vector<std::string> removed;
          {
            std::lock_guard lock(local_host_state_mutex_);
            for (const auto& [id, _] : mirrored_controllers_)
              if (!controllers.contains(id)) removed.push_back(id);
          }
          for (const auto& id : removed) remove_mirror(id);
          for (const auto& [id, info] : controllers.items()) {
            if (!ensure_mirror(id, info.at("epoch"), info.value("connected_at", int64_t{0}))) {
              applied = false;
              continue;
            }
            if (info.contains("verified")) {
              std::lock_guard lock(controller_trust_mutex_);
              auto& trust = controller_trust_[id];
              trust.events = peer_events_.get();
              trust.verified = ReadLocalHostDevice(info.at("verified"));
            }
            for (const char* field : {"host_info", "preview"}) {
              if (!info.contains(field)) continue;
              bool changed = false;
              {
                std::lock_guard lock(local_host_state_mutex_);
                auto& previous = local_controller_info_[id][field];
                changed = previous != info.at(field);
                previous = info.at(field);
              }
              if (changed) {
                const auto data = info.at(field).dump();
                deliver(id, control_data_label_, data.data(), data.size());
              }
            }
          }
          local_host_status_.controllers_dirty = !applied;
          if (applied) detached_mirror_history_.clear();
        }
        if (trusted_devices_ && local_host_status_.trusted_dirty) {
          std::vector<TrustedDevices::Device> current;
          for (const auto& item : status.at("trusted")) current.push_back(ReadLocalHostDevice(item));
          trusted_devices_->Replace(current);
          local_host_status_.trusted_dirty = false;
        }
      } else if (op == "microphone_pcm") {
        const auto id = message.at("id").get<std::string>();
        {
          std::lock_guard lock(local_host_state_mutex_);
          const auto it = mirrored_controllers_.find(id);
          if (it == mirrored_controllers_.end() || it->second != message.at("epoch")) continue;
        }
        const auto request = message.at("request_id").get<uint32_t>();
        if (!request || GetTickCount64() - message.at("tick").get<uint64_t>() > 250) continue;
        const auto& data = message.at("bytes").get_binary();
        ReceiveMicrophoneAudio(id, peer_events_.get(), reinterpret_cast<const char*>(data.data()),
                               data.size(), request);
      } else if (op == "data") {
        const auto id = message.at("id").get<std::string>();
        if (!ensure_mirror(id, message.at("epoch"), message.value("connected_at", int64_t{0}))) continue;
        const auto stream = message.at("stream").get<std::string>();
        const auto& data = message.at("bytes").get_binary();
        deliver(id, stream, reinterpret_cast<const char*>(data.data()), data.size());
      } else if (op == "signal" && peer_events_) {
        const auto data = message.at("message").get<std::string>();
        PeerEventHandler::OnSignalMessage(data.data(), data.size(), peer_events_.get());
      } else if (op == "reconnect_result") {
        if (local_reconnect_deadline_ && message.at("request") == local_reconnect_request_) {
          local_reconnect_deadline_ = 0;
          if (!message.at("ok").get<bool>())
            error(localization::host_reconnect_failed[localization_language_index_]);
        }
      } else if (op == "ip_policy_rejected") {
        if (host_ip_policy_.Reject(message.at("request").get<uint64_t>())) {
          host_ip_policy_deadline_ = 0;
          error(localization::ip_only_save_failed[localization_language_index_]);
        }
      } else if (op == "config_result") {
        if (!pending_local_config_.is_null() && message.at("request") == pending_local_config_.at("request")) {
          pending_local_config_ = Json{};
          local_host_status_.config_dirty = local_host_status_.identity_dirty = true;
        }
      } else if (op == "error") {
        error(message.at("message"));
      }
    } catch (const std::exception&) {
      LOG_WARN("Ignored malformed local host message");
    }
  }
  if (managed_host_frontend_ && !pending_local_config_.is_null() && !local_config_sent_)
    local_config_sent_ = local_host_->Send(pending_local_config_);
  if (managed_host_frontend_) {
    const auto now = GetTickCount64();
    if (!local_host_->Connected()) PollHostPresence(now);
    if (host_ip_policy_deadline_ && now >= host_ip_policy_deadline_) {
      host_ip_policy_deadline_ = 0;
      host_ip_policy_.Detach();
      error(localization::ip_only_host_unconfirmed[localization_language_index_]);
      local_host_->Reconnect();
    }
    if (local_status_deadline_ && now >= local_status_deadline_) {
      local_status_deadline_ = 0;
      LOG_WARN("Persistent host status timed out; reattaching the user frontend");
      local_host_->Reconnect();
    }
    if (local_reconnect_deadline_ && service_host_in_other_session_) {
      // The service may have restarted in another session while this retry
      // was waiting to attach. Discard the queued command for the old pipe.
      local_reconnect_deadline_ = 0;
      local_reconnect_on_attach_ = false;
      if (!service_host_online_.value_or(false))
        error(localization::host_other_session[localization_language_index_]);
    } else if (local_reconnect_deadline_ && now >= local_reconnect_deadline_) {
      local_reconnect_deadline_ = 0;
      local_reconnect_on_attach_ = false;
      if (!signal_connected_) error(localization::host_reconnect_timeout[localization_language_index_]);
    }
    // Report only the GUI's own helper and privacy intent. Echoing a borrowed
    // host owner back as GUI-owned would create a feedback loop on release.
    const bool hidden = SharedDxgiCursorState().LocalPrivacyCursorHidden();
    const bool requested = privacy_.Requested();
    if (requested || !config_center_->IsEnablePrivacyScreen()) local_cursor_policy_ready_ = true;
    if (local_cursor_hidden_sent_ != hidden ||
        (local_cursor_policy_ready_ && local_cursor_request_sent_ != requested)) {
      Json command{{"op", "privacy_cursor"}, {"hidden", hidden}};
      if (local_cursor_policy_ready_) command["requested"] = requested;
      if (local_host_->Send(command)) {
        local_cursor_hidden_sent_ = hidden;
        if (local_cursor_policy_ready_) local_cursor_request_sent_ = requested;
      }
    }
  }

}
}  // namespace crossdesk
