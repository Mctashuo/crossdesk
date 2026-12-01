#include "runtime/gui_runtime.h"

#include "rd_log.h"

namespace crossdesk {

bool GuiRuntime::MicrophoneRedirectAllowed() const {
#ifdef __APPLE__
  std::shared_lock lock(connection_status_mutex_);
  return microphone_.Allowed();
#else
  return false;
#endif
}

void GuiRuntime::DeliverMicrophoneUpdate(const MicrophoneUpdate& update) {
  if (update.changed) incoming_controllers_changed_ = true;
  for (const auto& [id, status] : update.notifications) {
    RemoteAction action{};
    action.type = ControlType::microphone_status;
    action.ms = status;
    const auto message = action.to_json();
    if (SendControllerData(id, message.data(), message.size(), control_data_label_.c_str()) != 0)
      LOG_WARN("Microphone status send failed");
  }
}

bool GuiRuntime::SetMicrophoneRedirectAllowed(bool allowed) {
#ifdef __APPLE__
  auto persist = [this](bool value) {
    if (config_center_->SetMicrophoneRedirectAllowed(value) == 0) return true;
    LOG_WARN("Could not save microphone redirect preference");
    return false;
  };
  auto apply = [this](bool value) {
    MicrophoneUpdate update;
    bool changed;
    {
      std::unique_lock lock(connection_status_mutex_);
      changed = microphone_.Allowed() != value;
      update = microphone_.SetAllowed(value);
    }
    DeliverMicrophoneUpdate(update);
    if (changed) {
      for (const auto& id : ConnectedControllers()) AnnounceHostCapabilities(id);
    }
  };
  return SaveMicrophonePermission(allowed, persist, apply);
#else
  return true;
#endif
}

std::optional<MicrophoneOwnerInfo> GuiRuntime::CurrentMicrophoneOwner() const {
#ifdef __APPLE__
  std::shared_lock lock(connection_status_mutex_);
  return microphone_.Owner();
#else
  return std::nullopt;
#endif
}

void GuiRuntime::DisconnectMicrophoneOwner() {
#ifdef __APPLE__
  MicrophoneUpdate update;
  {
    std::unique_lock lock(connection_status_mutex_);
    update = microphone_.ForceRelease();
  }
  DeliverMicrophoneUpdate(update);
#endif
}

#ifdef __APPLE__
void GuiRuntime::TickMicrophone() {
  FinishMicrophoneComponentChange();
  MicrophoneUpdate update;
  {
    std::unique_lock lock(connection_status_mutex_);
    update = microphone_.Tick();
  }
  DeliverMicrophoneUpdate(update);
}
#endif

bool GuiRuntime::MicrophoneAvailable(const RemoteSession& session) const {
#ifdef __APPLE__
  return !session.closing_ &&
      session.connection_status_ == MiniRtcConnectionStatus::MiniRtcConnectionConnected &&
      session.SupportsMicrophone();
#else
  return false;
#endif
}

bool GuiRuntime::ShouldShowMicrophoneFirstUseHint() const {
#ifdef __APPLE__
  return microphone_session_ && microphone_session_->MicrophoneUiState().button == MicrophoneButton::on &&
      !config_center_->MicrophoneFirstUseHintShown();
#else
  return false;
#endif
}

void GuiRuntime::MarkMicrophoneFirstUseHintShown() {
#ifdef __APPLE__
  if (config_center_->MarkMicrophoneFirstUseHintShown() != 0)
    LOG_WARN("Could not save microphone first-use hint");
#endif
}

void GuiRuntime::ToggleMicrophone(RemoteSession& session) {
#ifdef __APPLE__
  const auto current = FindRemoteSession(session.remote_id_);
  if (current.get() != &session) return;
  if (microphone_session_ != current && !MicrophoneAvailable(session)) return;
  if (!SelectMicrophoneForToggle(microphone_session_, current, [this](RemoteSession& old) {
        return StopControllerMicrophone(old);
      })) return;
  {
    std::lock_guard lock(session.microphone_mutex_);
    if (!session.microphone_supported_ || session.closing_ || !session.stream_window_open_ ||
        session.connection_status_ != MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
      microphone_session_.reset();
      return;
    }
    session.controller_microphone_.Begin();
  }
  auto promise = std::make_shared<std::promise<bool>>();
  microphone_permission_ = promise->get_future();
  // A late TCC completion can only fulfill its own attempt, even after shutdown.
  if (CheckMicrophonePermission()) promise->set_value(true);
  else RequestMicrophonePermission([promise](bool allowed) { promise->set_value(allowed); });
  TickControllerMicrophone();
#endif
}

#ifdef __APPLE__
void GuiRuntime::CloseVoiceIO(RemoteSession& session) {
  {
    std::lock_guard lock(audio_delivery_mutex_);
    session.microphone_playback_ = nullptr;
  }
  voice_io_.reset();
}

bool GuiRuntime::StopControllerMicrophone(RemoteSession& session, MicrophoneIssue issue,
                                          std::string detail) {
  if (microphone_session_.get() != &session) return false;
  bool wanted, release;
  {
    std::lock_guard lock(session.microphone_mutex_);
    wanted = session.controller_microphone_.Wanted();
    release = wanted && session.controller_microphone_.Stop(issue, std::move(detail));
  }
  if (release) SendMicrophoneCommand(session, MicrophoneCommandFlag::disable);
  CloseVoiceIO(session);
  microphone_permission_ = {};
  microphone_session_.reset();
  return wanted;
}

void GuiRuntime::TickControllerMicrophone() {
  const auto session = microphone_session_;
  if (!session) return;
  bool wanted, expired;
  std::shared_ptr<const std::atomic<bool>> permit;
  {
    std::lock_guard lock(session->microphone_mutex_);
    expired = session->controller_microphone_.ExpireEnable();
    wanted = session->controller_microphone_.Wanted();
    permit = session->controller_microphone_.CapturePermit();
  }
  if (expired) SendMicrophoneCommand(*session, MicrophoneCommandFlag::disable);
  if (!wanted) {
    StopControllerMicrophone(*session);
    return;
  }
  if (!MicrophoneAvailable(*session) || !session->stream_window_open_) {
    StopControllerMicrophone(*session);
    return;
  }
  if (microphone_permission_.valid()) {
    if (microphone_permission_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    if (!microphone_permission_.get()) {
      StopControllerMicrophone(*session, MicrophoneIssue::no_permission);
    } else if (!SendMicrophoneCommand(*session, MicrophoneCommandFlag::enable)) {
      StopControllerMicrophone(*session, MicrophoneIssue::failed, "enable send failed");
    }
    return;
  }
  if (voice_io_ && !voice_io_->Authorized()) CloseVoiceIO(*session);
  if (!permit) return;
  if (!voice_io_) {
    const auto events = session->peer_events_;
    const auto wire_id = events->WireId(session->remote_id_);
    auto* peer = events->IsDirect() ? events->DirectPeer() : session->peer_;
    // The UI joins the sender before releasing this peer. Callback leases also
    // participate in LAN teardown. Network revocation gates each complete frame.
    auto send = [session, events, peer, wire_id](const char* data, size_t size) {
      auto lease = events->EnterCallback();
      if (!lease || !events->DataAllowed() || session->closing_ || !peer ||
          session->connection_status_ != MiniRtcConnectionStatus::MiniRtcConnectionConnected)
        return false;
      {
        std::lock_guard lock(session->microphone_mutex_);
        if (session->controller_microphone_.View().button != MicrophoneButton::on) return true;
      }
      MiniRtcAudioFrame frame{data, size, static_cast<uint64_t>(MiniRtcGetSystemTimeMicros(peer))};
      return MiniRtcSendAudioFrameToPeer(peer, &frame, kMicAudioStream, wire_id.data(), wire_id.size()) == 0;
    };
    try {
      const auto* playback = config_center_->MicrophonePlaybackViaSdl() ? nullptr : &session->audio_allowed_;
      voice_io_ = std::make_unique<MacVoiceIO>(permit, playback, std::move(send));
    } catch (const std::exception& error) {
      StopControllerMicrophone(*session, MicrophoneIssue::failed, error.what());
      return;
    }
  }
  const auto failure = voice_io_->Failure();
  if (!failure.empty()) {
    StopControllerMicrophone(*session, MicrophoneIssue::failed, failure);
    return;
  }
  if (!voice_io_->Running()) return;
  if (!config_center_->MicrophonePlaybackViaSdl()) {
    std::lock_guard lock(audio_delivery_mutex_);
    if (!session->microphone_playback_) {
      devices_.ClearAudio(session->remote_id_);
      session->microphone_playback_ = voice_io_.get();
    }
  }
  std::lock_guard lock(session->microphone_mutex_);
  if (voice_io_->Authorized()) session->controller_microphone_.CaptureStarted();
}
#endif

uint32_t GuiRuntime::SendMicrophoneCommand(RemoteSession& session, MicrophoneCommandFlag flag) {
#ifdef __APPLE__
  if (!session.SupportsMicrophone() || session.closing_ || !session.peer_events_ ||
      session.connection_status_ != MiniRtcConnectionStatus::MiniRtcConnectionConnected)
    return 0;
  auto& events = *session.peer_events_;
  auto callback = events.EnterCallback();
  if (!callback || !events.DataAllowed()) return 0;
  auto* peer = events.IsDirect() ? events.DirectPeer() : session.peer_;
  if (!peer) return 0;
  if (++session.microphone_request_id_ == 0) ++session.microphone_request_id_;
  RemoteAction action{};
  action.type = ControlType::microphone_command;
  action.mc = {flag, session.microphone_request_id_};
  if (flag == MicrophoneCommandFlag::enable) {
    std::lock_guard lock(session.microphone_mutex_);
    if (microphone_session_.get() == &session) {
      if (!session.controller_microphone_.Wanted()) return 0;
      session.controller_microphone_.Sent(action.mc.request_id);
    }
  }
  const auto message = action.to_json();
  if (!message.empty() && MiniRtcSendReliableDataFrame(peer, message.data(), message.size(),
                                                       session.control_data_label_.c_str()) == 0)
    return action.mc.request_id;
#endif
  return 0;
}
}  // namespace crossdesk
