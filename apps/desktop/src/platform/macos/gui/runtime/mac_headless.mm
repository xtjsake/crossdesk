#include "application/gui_application.h"
#include "filesystem_utf8.h"
#include "render.h"

#import <Foundation/Foundation.h>
#include <SDL3/SDL.h>
#include <signal.h>

#include <chrono>
#include <iostream>

namespace crossdesk {
namespace {
volatile sig_atomic_t stop_requested = 0;
void RequestStop(int) { stop_requested = 1; }

int Fail(const char* reason) {
  std::cerr << "RustDesk: " << reason << '\n';
  return 1;
}
}  // namespace

int Render::RunMacHeadless(bool check_only) {
  @autoreleasepool {
    return application_->RunMacHeadless(check_only);
  }
}

int GuiApplication::RunMacHeadless(bool check_only) {
  using namespace std::chrono_literals;
  unattended_host_ = true;
  path_manager_ = std::make_unique<PathManager>("CrossDesk");
  exec_log_path_ = path_manager_->GetLogPath();
  dll_log_path_ = PathToUtf8(exec_log_path_);
  const auto cache = path_manager_->GetCachePath();
  cache_path_ = PathToUtf8(cache);
  const auto config = cache / "config.ini";
  if (!std::filesystem::is_regular_file(config))
    return Fail("请先在桌面版完成设备配置，再完全退出桌面版。");
  config_center_ = std::make_unique<ConfigCenter>(config, ConfigCenter::LoadMode::ReadOnly);
  if (!IdConnectionsAllowed())
    return Fail("仅 IP 直连或配置不可读，无法启动 ID 被控端。");
  if (config_center_->IsEnablePrivacyScreen())
    return Fail("无窗口模式不支持自动隐私屏，请使用桌面版。");
  if (!config_center_->HasValidSignalingProxy())
    return Fail("信令代理配置不可用，请在桌面版检查代理。");

  // A probe must never provision a new ID, rotate credentials or contact a server.
  if (!settings_.LoadDeviceStatus() || !ServerIdentities::Valid(settings_.ActiveIdentity()) ||
      settings_.HasPendingPasswordChange())
    return Fail("请先在桌面版确认当前服务器的设备 ID 和密码。");
  RefreshMacPermissionStatus(true);
  if (!mac_screen_recording_permission_granted_ || !mac_accessibility_permission_granted_) {
    if (!mac_screen_recording_permission_granted_) std::cerr << "缺少屏幕录制权限。\n";
    if (!mac_accessibility_permission_granted_) std::cerr << "缺少辅助功能权限。\n";
    return Fail("请在系统设置的隐私与安全性中检查授权，然后重新运行。");
  }
  if (check_only) {
    std::cout << "设备配置和权限检查通过，未连接服务器。\n";
    return 0;
  }

  InitializeTrustedDevices(path_manager_->GetConfigPath() / "trusted-devices");
  if (!trusted_devices_ || !InitializeSettings() ||
      !ServerIdentities::Valid(settings_.ActiveIdentity()) || settings_.HasPendingPasswordChange())
    return Fail("无法加载已有设备身份或可信设备列表。");

  // This foreground process owns its lifetime. Leave the GUI's login item
  // and daemon preferences alone, and drain callbacks on the main run loop.
  struct sigaction action{};
  action.sa_handler = RequestStop;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGINT, &action, nullptr) || sigaction(SIGTERM, &action, nullptr) ||
      sigaction(SIGHUP, &action, nullptr))
    return Fail("无法设置退出信号。");
  SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
  if (!SDL_Init(SDL_INIT_EVENTS)) return Fail("无法初始化事件处理。");

  int result = 0;
  try {
    devices_.Initialize();
    if (devices_.EnsureCaptureReady() != 0)
      result = Fail("无法初始化屏幕采集，请检查当前桌面会话。");
    else
      std::cerr << "RustDesk 被控端正在运行，按 Ctrl+C 退出。\n";

    auto next_attempt = std::chrono::steady_clock::now();
    bool online = false;
    while (!result && !stop_requested) {
      @autoreleasepool {
        RefreshMacPermissionStatus(false);
        if (!mac_screen_recording_permission_granted_ || !mac_accessibility_permission_granted_) {
          result = Fail("屏幕录制或辅助功能权限已失效，正在停止。");
          break;
        }
        HandleSessionCleanup();
        const auto now = std::chrono::steady_clock::now();
        if (!HasRegistration() && now >= next_attempt) {
          next_attempt = now + 3s;
          if (CreateConnectionPeer() != 0) CloseConnectionPeer();
        }
        TickSignalReconnect();
        if (HasRegistration() && peer_events_->Login().IdentityRejected()) {
          result = Fail("设备认证失败，请在桌面版确认设备身份。");
          break;
        }
        TickControllerTrust();
        ProcessAutomationRequests();
        HandleScreenLock();
        devices_.UpdateInteractions();
        ShareLocalCursorState();
        const bool connected = signal_connected_.load();
        if (online != connected) {
          online = connected;
          std::cerr << (online ? "被控端已上线。\n" : "被控端已离线，正在重连。\n");
        }
        if (incoming_controllers_changed_.exchange(false))
          std::cerr << "当前远控连接数: " << ConnectedControllers().size() << '\n';
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.016, false);
      }
    }
  } catch (const std::exception&) {
    result = Fail("被控端运行出错，正在停止。");
  }
  remote_input_.Stop();
  BeginShutdown();
  while (!ShutdownDrained()) {
    @autoreleasepool {
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
    }
  }
  WaitForSessionCleanup();
  keyboard_.ReleaseAllRemotePressedKeys("mac_headless_exit");
  devices_.DestroyDevices();
  devices_.DestroyFactories();
  privacy_.Shutdown();
  HandleScreenLock();
  SDL_Quit();
  return result;
}
}  // namespace crossdesk
