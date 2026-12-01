#import <Foundation/Foundation.h>

#include <filesystem>

#include "microphone_component_command.h"
#include "platform/macos/virtual_microphone/microphone_paths.h"
#include "runtime/gui_runtime.h"

namespace crossdesk {
namespace {
bool IsRegularComponentFile(const std::filesystem::path& path) {
  std::error_code error;
  return std::filesystem::canonical(path, error) == path &&
         std::filesystem::is_regular_file(path, error);
}

}  // namespace

std::pair<GuiRuntime::ComponentResult, std::string> GuiRuntime::AuthorizeComponentChange(
    bool install, const std::string& app) {
  std::string requirement;
  OSStatus status = microphone::CurrentRequirement(requirement);
  if (status != errSecSuccess || requirement.empty())
    return {ComponentResult::failed, "Could not read current CrossDesk signing requirement (OSStatus " +
                                     std::to_string(status) + ")"};
  const auto command = microphone::ComponentCommand(install, app, requirement);
  // Keep both the authorization prompt and the privileged entry point outside
  // the source bundle. The command is a single argv item, never AppleScript source.
  NSTask* task = [[NSTask alloc] init];
  task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/osascript"];
  NSString* source = @"on run argv\n"
                      "try\n"
                      "«event sysoexec» (item 1 of argv) given «class badm»:true\n"
                      "on error number -128\n"
                      "return \"cancelled\"\n"
                      "end try\n"
                      "return \"success\"\n"
                      "end run";
  task.arguments = @[@"-e", source, [NSString stringWithUTF8String:command.c_str()]];
  NSPipe* output = [NSPipe pipe];
  task.standardOutput = output;
  task.standardError = output;
  NSError* error = nil;
  if (![task launchAndReturnError:&error])
    return {ComponentResult::failed, error.localizedDescription.UTF8String ?: "could not launch osascript"};
  NSData* data = [output.fileHandleForReading readDataToEndOfFile];
  [task waitUntilExit];
  NSString* reply = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
  if (task.terminationReason == NSTaskTerminationReasonExit && task.terminationStatus == 0) {
    if ([reply hasSuffix:@"cancelled\n"]) return {ComponentResult::cancelled, {}};
    if ([reply hasSuffix:@"success\n"]) return {ComponentResult::success, {}};
  }
  return {ComponentResult::failed, reply.UTF8String ?: "microphone component authorization failed"};
}

GuiRuntime::ComponentStatus GuiRuntime::MicrophoneComponentStatus() const {
  const auto plist = std::filesystem::path(microphone::bundlePath) / "Contents/Info.plist";
  if (!IsRegularComponentFile(plist)) return {};
  @autoreleasepool {
    NSDictionary* info = [NSDictionary dictionaryWithContentsOfURL:
        [NSURL fileURLWithFileSystemRepresentation:plist.c_str() isDirectory:NO relativeToURL:nil]
        error:nullptr];
    id value = info[@"CFBundleVersion"];
    if ([value isKindOfClass:[NSNumber class]]) value = [value stringValue];
    if (![value isKindOfClass:[NSString class]]) return {};
    std::string version = [value UTF8String];
    if (version.empty() || version.find_first_not_of("0123456789") != std::string::npos) return {};
    return {true, std::move(version)};
  }
}

void GuiRuntime::InstallMicrophoneComponent(ComponentCallback callback) {
  ChangeMicrophoneComponent(true, std::move(callback));
}

void GuiRuntime::UninstallMicrophoneComponent(ComponentCallback callback) {
  ChangeMicrophoneComponent(false, std::move(callback));
}

void GuiRuntime::ChangeMicrophoneComponent(bool install, ComponentCallback callback) {
  {
    std::unique_lock lock(connection_status_mutex_);
    if (!microphone_.BeginComponentChange()) {
      const bool leased = microphone_.Owner().has_value();
      lock.unlock();
      if (callback) callback(leased ? ComponentResult::in_use : ComponentResult::in_progress,
                             leased ? "microphone_in_use" : "component_change_in_progress");
      return;
    }
  }
  auto promise = std::make_shared<std::promise<std::pair<ComponentResult, std::string>>>();
  microphone_component_result_ = promise->get_future();
  microphone_component_callback_ = std::move(callback);
  const std::string app = [NSBundle mainBundle].bundlePath.fileSystemRepresentation;
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    @autoreleasepool {
      promise->set_value(AuthorizeComponentChange(install, app));
    }
  });
}

void GuiRuntime::FinishMicrophoneComponentChange() {
  if (!microphone_component_result_.valid() ||
      microphone_component_result_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
  auto [result, detail] = microphone_component_result_.get();
  auto callback = std::move(microphone_component_callback_);
  MicrophoneUpdate update;
  {
    std::unique_lock lock(connection_status_mutex_);
    update = microphone_.EndComponentChange();
  }
  DeliverMicrophoneUpdate(update);
  for (const auto& id : ConnectedControllers()) AnnounceHostCapabilities(id);
  if (callback) callback(result, std::move(detail));
}

}  // namespace crossdesk
