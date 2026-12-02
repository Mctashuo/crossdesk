#include "config_center.h"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <string>

int main() {
  using crossdesk::ConfigCenter;
  const auto directory = std::filesystem::temp_directory_path() /
      ("crossdesk-config-test-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(directory);
  const std::string path = (directory / "config.ini").string();
  bool ok = true;
  const auto expect = [&ok](const char* name, bool condition) {
    if (!condition) std::cerr << "Failed: " << name << '\n';
    ok &= condition;
  };
  const std::string release = "1.7.8-1-20261201|2026-12-01|1";
  {
    ConfigCenter config(path);
    expect("trusted-only setting saves", config.SetTrustedDevicesOnly(true) == 0);
    expect("skipped release saves", config.SetSkippedUpdateRelease(release) == 0);
    for (const char* separator : {"\n", "\r", "\r\n"}) {
      const std::string injected =
          std::string("x") + separator + "trusted_devices_only = false";
      expect("line breaks are rejected",
             config.SetSkippedUpdateRelease(injected) != 0 &&
                 config.SetLastPresentedRelease(injected) != 0);
    }
  }
  {
    ConfigCenter config(path);
    expect("trusted-only setting survives reload", config.IsTrustedDevicesOnly());
    expect("skipped release survives reload",
           config.GetSkippedUpdateRelease() == release);
  }
  std::error_code error;
  std::filesystem::remove_all(directory, error);
  if (ok) std::cout << "Config center: PASS\n";
  return ok ? 0 : 1;
}
