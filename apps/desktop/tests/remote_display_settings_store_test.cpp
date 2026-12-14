#include "gui/features/settings/remote_display_settings_store.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <unistd.h>
#include <string>

#include <nlohmann/json.hpp>

namespace {

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << message << '\n';
  return false;
}

nlohmann::json ReadJson(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  return nlohmann::json::parse(input);
}

}  // namespace

int main() {
  using crossdesk::RemoteDisplaySettingsStore;
  using crossdesk::VideoSettings;
  bool ok = true;
  const auto dir = std::filesystem::temp_directory_path() /
                   ("crossdesk_store_test_" + std::to_string(::getpid()));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto main_path = dir / "remote_display_resolutions.json";
  const auto limits_path = dir / "remote_video_bitrate_limits.json";

  {
    RemoteDisplaySettingsStore store;
    ok &= Expect(store.Load(main_path), "empty store should load");
    VideoSettings a{2, 60, 1};
    a.max_bitrate_bps = 2'000'000;
    ok &= Expect(store.RememberVideoSettings("A", a, true), "save A with a ceiling");
    const auto saved = store.GetVideoSettings("A");
    ok &= Expect(saved && saved->max_bitrate_bps == 2'000'000, "ceiling should be returned");
  }

  // Builds without ceilings read exactly three values per device.
  const auto main_json = ReadJson(main_path);
  ok &= Expect(main_json.at("video_settings").at("A").size() == 3,
               "the shared file must keep the three-value format");
  ok &= Expect(ReadJson(limits_path).at("devices").at("A") == 2'000'000,
               "the ceiling should live in its own file");

  // An older build saving device B rewrites the shared file from scratch.
  {
    nlohmann::json rewritten{{"version", 1}, {"devices", nlohmann::json::object()}};
    rewritten["video_settings"]["A"] = {2, 60, 1};
    rewritten["video_settings"]["B"] = {1, 30, 0};
    std::ofstream(main_path, std::ios::binary | std::ios::trunc) << rewritten.dump(2);
  }
  {
    RemoteDisplaySettingsStore store;
    ok &= Expect(store.Load(main_path), "store should reload after an old rewrite");
    const auto a = store.GetVideoSettings("A");
    ok &= Expect(a && a->quality == 2 && a->max_bitrate_bps == 2'000'000,
                 "A's settings and ceiling should survive an old rewrite");
    const auto b = store.GetVideoSettings("B");
    ok &= Expect(b && b->max_bitrate_bps == 0, "B should have no ceiling");

    // A host that cannot apply ceilings echoes zero; keep the saved choice.
    VideoSettings legacy_echo{1, 60, 1};
    ok &= Expect(store.RememberVideoSettings("A", legacy_echo, false),
                 "save a legacy host's echo");
    const auto kept = store.GetVideoSettings("A");
    ok &= Expect(kept && kept->quality == 1 && kept->max_bitrate_bps == 2'000'000,
                 "a legacy host must not erase the saved ceiling");

    VideoSettings cleared{1, 60, 1};
    ok &= Expect(store.RememberVideoSettings("A", cleared, true), "clear the ceiling");
    const auto none = store.GetVideoSettings("A");
    ok &= Expect(none && none->max_bitrate_bps == 0, "an explicit clear should apply");
  }

  std::filesystem::remove_all(dir);
  if (ok) std::cout << "remote display settings store: PASS\n";
  return ok ? 0 : 1;
}
