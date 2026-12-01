#pragma once

#import <Foundation/Foundation.h>
#import <Security/Security.h>

#include <string>
#include <string_view>
#include <sys/types.h>

namespace crossdesk::microphone {

inline OSStatus CurrentRequirement(std::string& result) {
  SecCodeRef self = nullptr;
  SecRequirementRef requirement = nullptr;
  CFStringRef text = nullptr;
  OSStatus status = SecCodeCopySelf(kSecCSDefaultFlags, &self);
  if (status == errSecSuccess)
    status = SecCodeCopyDesignatedRequirement(self, kSecCSDefaultFlags, &requirement);
  if (status == errSecSuccess)
    status = SecCodeCheckValidity(self, kSecCSDefaultFlags, requirement);
  if (status == errSecSuccess)
    status = SecRequirementCopyString(requirement, kSecCSDefaultFlags, &text);
  if (status == errSecSuccess) result = [(__bridge NSString*)text UTF8String] ?: "";
  if (text) CFRelease(text);
  if (requirement) CFRelease(requirement);
  if (self) CFRelease(self);
  return status;
}

inline std::string ShellArgument(std::string_view value) {
  std::string result = "'";
  for (char c : value) {
    if (c == '\'') result += "'\\''";
    else result += c;
  }
  return result + "'";
}

// Only the offline fixture supplies a different staging parent and owner.
inline std::string ComponentCommand(bool install, std::string_view app, std::string_view requirement,
                                    std::string_view stagingParent = "/private/var/tmp", uid_t owner = 0) {
  constexpr std::string_view script = R"SH(set -euo pipefail
export PATH=/usr/bin:/bin:/usr/sbin:/sbin
umask 077
tmp=$(/usr/bin/mktemp -d "$4/crossdesk-mic.XXXXXX")
[[ -d "$tmp" && ! -L "$tmp" && $(/usr/bin/stat -f '%u:%Lp' "$tmp") == "$5:700" ]] ||
    { echo 'unsafe microphone staging directory' >&2; exit 1; }
trap '/usr/bin/find -P "$tmp" -depth -delete' EXIT
trap 'exit 1' HUP INT TERM
copy="$tmp/CrossDesk.app"
/usr/bin/ditto --noacl "$2" "$copy"
/usr/bin/codesign --verify --strict --deep "-R=$3" "$copy"
/usr/bin/env -i PATH="$PATH" "$copy/Contents/Resources/microphone_component.sh" "$1" "$copy"
)SH";
  return "/bin/bash -p -c " + ShellArgument(script) + " crossdesk-microphone " +
         (install ? "install " : "uninstall ") + ShellArgument(app) + " " +
         ShellArgument(requirement) + " " + ShellArgument(stagingParent) + " " + std::to_string(owner);
}

}  // namespace crossdesk::microphone
