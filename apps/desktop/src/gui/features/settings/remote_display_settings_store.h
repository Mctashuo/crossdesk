/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-09
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _REMOTE_DISPLAY_SETTINGS_STORE_H_
#define _REMOTE_DISPLAY_SETTINGS_STORE_H_

#include <filesystem>
#include <map>
#include <mutex>
#include <optional>

#include <remote_action.h>

namespace crossdesk {

struct ToolbarPreferences {
  bool privacy_screen = false;
  bool audio = true;
  bool fullscreen = false;
  bool lock_remote = false;
};

class RemoteDisplaySettingsStore {
public:
  bool Load(const std::filesystem::path &path);
  std::vector<DisplayResolutionPreference> GetResolutions(const std::string &device) const;
  bool RememberResolution(const std::string &device,
                          const DisplayResolutionPreference &preference);

  std::optional<VideoSettings> GetVideoSettings(const std::string &device) const;
  // Keeps the saved bitrate ceiling unless remember_bitrate_limit is set, so a
  // host that cannot apply one does not erase it.
  bool RememberVideoSettings(const std::string &device, const VideoSettings &settings,
                             bool remember_bitrate_limit);

  ToolbarPreferences GetToolbarPreferences(const std::string &device) const;
  bool RememberToolbarSetting(const std::string &device,
                              bool ToolbarPreferences::*setting, bool enabled);

private:
  using Resolutions = std::map<std::string, std::vector<DisplayResolutionPreference>>;
  using VideoPreferences = std::map<std::string, VideoSettings>;
  using BitrateLimits = std::map<std::string, int>;
  bool Save(const Resolutions &resolutions, const VideoPreferences &video) const;
  bool SaveBitrateLimits(const BitrateLimits &limits) const;
  using Toolbars = std::map<std::string, ToolbarPreferences>;
  bool Save(const Resolutions &resolutions, const VideoPreferences &video,
            const Toolbars &toolbars) const;

  mutable std::mutex mutex_;
  std::filesystem::path path_;
  // Builds that predate bitrate ceilings rewrite path_ with only the fields
  // they know, so the ceilings live in a file those builds never touch.
  std::filesystem::path bitrate_limits_path_;
  Resolutions resolutions_;
  VideoPreferences video_;
  BitrateLimits bitrate_limits_;
  Toolbars toolbars_;
};

} // namespace crossdesk

#endif
