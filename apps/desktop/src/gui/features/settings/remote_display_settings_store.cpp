#include "remote_display_settings_store.h"

#include <algorithm>
#include <fstream>

#include <display_resolution_preferences.h>

#include "common/private_file.h"

namespace crossdesk {
namespace {
constexpr std::uintmax_t kMaxStoreBytes = 8 * 1024 * 1024;
}

bool RemoteDisplaySettingsStore::Load(const std::filesystem::path &path) {
  std::lock_guard lock(mutex_);
  path_ = path;
  bitrate_limits_path_ = path.parent_path() / "remote_video_bitrate_limits.json";
  resolutions_.clear();
  video_.clear();
  toolbars_.clear();
  bitrate_limits_.clear();
  try {
    if (std::filesystem::exists(bitrate_limits_path_) &&
        std::filesystem::file_size(bitrate_limits_path_) <= kMaxStoreBytes) {
      std::ifstream input(bitrate_limits_path_, std::ios::binary);
      const auto json = nlohmann::json::parse(input, nullptr, false);
      if (json.is_object() && json.value("version", 0) == 1 &&
          json.contains("devices") && json.at("devices").is_object()) {
        for (const auto &[device, value] : json.at("devices").items()) {
          if (!device.empty() && value.is_number_integer() &&
              value.get<int64_t>() > 0 && IsVideoBitrateLimit(value.get<int64_t>()))
            bitrate_limits_.emplace(device, value.get<int>());
        }
      }
    }
  } catch (const std::exception &) {
    bitrate_limits_.clear();
  }
  try {
    if (!std::filesystem::exists(path_)) return true;
    if (std::filesystem::file_size(path_) > kMaxStoreBytes) return false;
    std::ifstream input(path_, std::ios::binary);
    const auto json = nlohmann::json::parse(input);
    if (json.at("version") != 1 || !json.at("devices").is_object())
      return false;
    for (const auto &[device, values] : json.at("devices").items()) {
      std::vector<DisplayResolutionPreference> preferences;
      if (!device.empty() && ReadDisplayResolutionPreferences(values, preferences))
        resolutions_.emplace(device, std::move(preferences));
    }
    const auto video = json.find("video_settings");
    if (video != json.end() && video->is_object()) {
      for (const auto &[device, value] : video->items()) {
        if (device.empty() || !value.is_array() || value.size() != 3 ||
            !std::all_of(value.begin(), value.end(), [](const auto &v) {
              return v.is_number_integer() && v >= 0 && v <= kVideoFrameRates.back();
            })) continue;
        const VideoSettings settings{value[0].get<int>(), value[1].get<int>(),
                                     value[2].get<int>()};
        if (ValidVideoSettings(settings)) video_.emplace(device, settings);
      }
    }
    const auto toolbars = json.find("toolbar");
    if (toolbars != json.end() && toolbars->is_object()) {
      for (const auto &[device, value] : toolbars->items()) {
        if (device.empty() || !value.is_object()) continue;
        auto &saved = toolbars_[device];
        const auto read = [&toolbar = value](const char *name, bool &setting) {
          const auto it = toolbar.find(name);
          if (it != toolbar.end() && it->is_boolean()) setting = it->get<bool>();
        };
        read("privacy_screen", saved.privacy_screen);
        read("audio", saved.audio);
        read("fullscreen", saved.fullscreen);
        read("lock_remote", saved.lock_remote);
      }
    }
    return true;
  } catch (const std::exception &) {
    return false;
  }
}

std::vector<DisplayResolutionPreference>
RemoteDisplaySettingsStore::GetResolutions(const std::string &device) const {
  std::lock_guard lock(mutex_);
  const auto found = resolutions_.find(device);
  if (found == resolutions_.end()) return {};
  return found->second;
}

bool RemoteDisplaySettingsStore::RememberResolution(
    const std::string &device, const DisplayResolutionPreference &preference) {
  if (device.empty() || !ValidDisplayResolutionPreference(preference))
    return false;
  std::lock_guard lock(mutex_);
  auto updated = resolutions_;
  auto &preferences = updated[device];
  const auto found = std::find_if(preferences.begin(), preferences.end(),
      [&](const auto &saved) { return saved.display_key == preference.display_key; });
  if (found != preferences.end()) {
    if (found->resolution == preference.resolution &&
        found->pixel_size == preference.pixel_size) return true;
    *found = preference;
  } else {
    if (preferences.size() >= kMaxResolutionDisplays)
      preferences.erase(preferences.begin());
    preferences.push_back(preference);
  }
  if (!Save(updated, video_, toolbars_)) return false;
  resolutions_ = std::move(updated);
  return true;
}

std::optional<VideoSettings> RemoteDisplaySettingsStore::GetVideoSettings(
    const std::string &device) const {
  std::lock_guard lock(mutex_);
  const auto it = video_.find(device);
  if (it == video_.end()) return {};
  auto settings = it->second;
  const auto limit = bitrate_limits_.find(device);
  if (limit != bitrate_limits_.end()) settings.max_bitrate_bps = limit->second;
  return settings;
}

bool RemoteDisplaySettingsStore::RememberVideoSettings(
    const std::string &device, const VideoSettings &settings, bool remember_bitrate_limit) {
  if (device.empty() || !ValidVideoSettings(settings)) return false;
  std::lock_guard lock(mutex_);
  const auto it = video_.find(device);
  if (it == video_.end() || it->second.quality != settings.quality ||
      it->second.frame_rate != settings.frame_rate ||
      it->second.preference != settings.preference) {
    auto updated = video_;
    updated[device] = {settings.quality, settings.frame_rate, settings.preference};
    if (!Save(resolutions_, updated, toolbars_)) return false;
    video_ = std::move(updated);
  }
  if (!remember_bitrate_limit) return true;
  const auto limit = bitrate_limits_.find(device);
  const int saved = limit == bitrate_limits_.end() ? 0 : limit->second;
  if (saved == settings.max_bitrate_bps) return true;
  auto limits = bitrate_limits_;
  if (settings.max_bitrate_bps > 0) limits[device] = settings.max_bitrate_bps;
  else limits.erase(device);
  if (!SaveBitrateLimits(limits)) return false;
  bitrate_limits_ = std::move(limits);
  return true;
}

ToolbarPreferences RemoteDisplaySettingsStore::GetToolbarPreferences(
    const std::string &device) const {
  std::lock_guard lock(mutex_);
  const auto it = toolbars_.find(device);
  return it == toolbars_.end() ? ToolbarPreferences{} : it->second;
}

bool RemoteDisplaySettingsStore::RememberToolbarSetting(
    const std::string &device, bool ToolbarPreferences::*setting, bool enabled) {
  if (device.empty() || !setting) return false;
  // Privacy confirmations can arrive while the UI changes audio or fullscreen.
  std::lock_guard lock(mutex_);
  const auto it = toolbars_.find(device);
  if (it != toolbars_.end() && it->second.*setting == enabled) return true;
  auto updated = toolbars_;
  updated[device].*setting = enabled;
  if (!Save(resolutions_, video_, updated)) return false;
  toolbars_ = std::move(updated);
  return true;
}

bool RemoteDisplaySettingsStore::Save(const Resolutions &resolutions,
                                      const VideoPreferences &video,
                                      const Toolbars &toolbars) const {
  if (path_.empty()) return false;
  try {
    nlohmann::json json{{"version", 1}, {"devices", nlohmann::json::object()}};
    for (const auto &[id, saved] : resolutions)
      json["devices"][id] = DisplayResolutionPreferencesJson(saved);
    for (const auto &[id, settings] : video)
      json["video_settings"][id] = {settings.quality, settings.frame_rate, settings.preference};
    for (const auto &[id, saved] : toolbars)
      json["toolbar"][id] = {{"privacy_screen", saved.privacy_screen},
                             {"audio", saved.audio}, {"fullscreen", saved.fullscreen},
                             {"lock_remote", saved.lock_remote}};
    const auto text = json.dump(2);
    if (text.size() > kMaxStoreBytes) return false;
    private_file::EnsureDirectory(path_.parent_path());
    private_file::Write(path_, text);
    return true;
  } catch (const std::exception &) {
    return false;
  }
}

bool RemoteDisplaySettingsStore::SaveBitrateLimits(const BitrateLimits &limits) const {
  if (bitrate_limits_path_.empty()) return false;
  try {
    nlohmann::json json{{"version", 1}, {"devices", nlohmann::json::object()}};
    for (const auto &[id, bps] : limits) json["devices"][id] = bps;
    const auto text = json.dump(2);
    if (text.size() > kMaxStoreBytes) return false;
    private_file::EnsureDirectory(bitrate_limits_path_.parent_path());
    private_file::Write(bitrate_limits_path_, text);
    return true;
  } catch (const std::exception &) {
    return false;
  }
}

} // namespace crossdesk
