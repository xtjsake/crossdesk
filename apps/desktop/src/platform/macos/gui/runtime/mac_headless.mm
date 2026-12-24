#include "runtime/gui_runtime.h"
#include "platform/macos/host/host.h"
#ifdef CROSSDESK_RUSTDESK_HOST
#include "platform/instance_activation.h"
#include "platform/macos/runtime_daemon.h"
#include "updater/update_controller.h"
#include "version_checker/update_checker.h"
#include "rd_log.h"
#endif
#include "filesystem_utf8.h"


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
class MacHost final : private GuiRuntime {
 public:
  int Run(HostMode mode);
#ifdef CROSSDESK_RUSTDESK_HOST
 private:
  int Setup();
#endif
};

#ifdef CROSSDESK_RUSTDESK_HOST
// Registration is signaling-only. Never start a capture or accept an incoming
// connection while provisioning, even if a controller knows this device ID.
int MacHost::Setup() {
  using namespace std::chrono_literals;
  if (!settings_.ActiveIdentity().empty() || !settings_.UnassignedIdentity().empty())
    return Fail("已有设备身份，已保留原配置。");
  device_cli_only_ = true;
  InitializeTrustedDevices(path_manager_->GetConfigPath() / "trusted-devices");
  if (!trusted_devices_) return Fail("无法读取可信设备。");
  settings_.Load();
  if (!settings_.ActiveIdentity().empty() || settings_.HasPendingPasswordChange()) return 1;
  const auto deadline = std::chrono::steady_clock::now() + 60s;
  try {
    while (std::chrono::steady_clock::now() < deadline) {
      if (!HasRegistration() && CreateConnectionPeer() != 0) break;
      if (ServerIdentities::Valid(settings_.ActiveIdentity()) ||
          signal_status_ == MiniRtcSignalTlsCertError || signal_status_ == MiniRtcSignalFailed) break;
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
    }
  } catch (...) {
    CloseConnectionPeer();
    WaitForSessionCleanup();
    throw;
  }
  CloseConnectionPeer();
  WaitForSessionCleanup();
  const auto identity = settings_.ActiveIdentity();
  if (!ServerIdentities::Valid(identity)) return Fail("设备注册未完成。");
  // Only the person explicitly running --setup sees the new credential.
  // Never send it through the logger or a redirectable stdout/stderr.
  auto* terminal = std::fopen("/dev/tty", "w");
  if (!terminal) return Fail("无法打开交互终端。");
  std::fprintf(terminal, "已注册设备 %.9s，初始密码 %s，请妥善保管。\n", identity.c_str(), identity.c_str() + 10);
  std::fclose(terminal);
  return 0;
}
#endif

int MacHost::Run(HostMode mode) {
  using namespace std::chrono_literals;
  unattended_host_ = true;
  path_manager_ = std::make_unique<PathManager>("CrossDesk");
  exec_log_path_ = path_manager_->GetLogPath();
  dll_log_path_ = PathToUtf8(exec_log_path_);
  const auto cache = path_manager_->GetCachePath();
  cache_path_ = PathToUtf8(cache);
  const auto config = cache / "config.ini";
  const bool setup = mode == HostMode::Setup;
  if (setup && !path_manager_->CreateDirectories(cache)) return Fail("无法创建配置目录。");
  if (!setup && !std::filesystem::is_regular_file(config))
    return Fail("请先完成设备配置，独立 Host 可使用 --setup。");
  config_center_ = std::make_unique<ConfigCenter>(config,
      setup && !std::filesystem::exists(config) ? ConfigCenter::LoadMode::RepairFile
                                               : ConfigCenter::LoadMode::ReadOnly);
  if (!IdConnectionsAllowed())
    return Fail("仅 IP 直连或配置不可读，无法启动 ID 被控端。");
  if (config_center_->IsEnablePrivacyScreen())
    return Fail("无窗口模式不支持自动隐私屏，请使用桌面版。");
  if (!config_center_->HasValidSignalingProxy())
    return Fail("信令代理配置不可用，请在桌面版检查代理。");

  // A probe must never provision a new ID, rotate credentials or contact a server.
  if (!settings_.LoadDeviceStatus() || settings_.HasPendingPasswordChange() ||
      (!setup && !ServerIdentities::Valid(settings_.ActiveIdentity())))
    return Fail("请先确认当前服务器的设备 ID 和密码。");
#ifdef CROSSDESK_RUSTDESK_HOST
  if (setup) return Setup();
#endif
  RefreshMacPermissionStatus(true);
  if (!mac_screen_recording_permission_granted_ || !mac_accessibility_permission_granted_) {
    if (!mac_screen_recording_permission_granted_) std::cerr << "缺少屏幕录制权限。\n";
    if (!mac_accessibility_permission_granted_) std::cerr << "缺少辅助功能权限。\n";
    return Fail("请在系统设置的隐私与安全性中检查授权，然后重新运行。");
  }
  if (mode == HostMode::Check) {
    std::cout << "设备配置和权限检查通过，未连接服务器。\n";
    return 0;
  }

  InitializeTrustedDevices(path_manager_->GetConfigPath() / "trusted-devices");
  if (!trusted_devices_ || settings_.Load() != 0 ||
      !ServerIdentities::Valid(settings_.ActiveIdentity()) || settings_.HasPendingPasswordChange())
    return Fail("无法加载已有设备身份或可信设备列表。");

  remote_display_settings_.Load(cache / "remote_display_resolutions.json");
#ifdef CROSSDESK_RUSTDESK_HOST
  std::string error;
  platform::InstanceActivationReceiver stop(kHostControl);
  if (!stop.Start(error)) return Fail("无法创建当前用户的停止命令入口。");
  auto& watcher = platform::MacRuntimeDaemon::Instance();
  UpdateChecker checker(updater::BuildVersion(),
                        [this] { return CheckUpdateViaProxy(config_center_->GetUpdateProxy()); });
  updater::Controller updates(cache);
#endif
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
#ifdef CROSSDESK_RUSTDESK_HOST
    clipboard_.Initialize(config_center_->IsClipboardSyncEnabled());
#endif
    devices_.Initialize();
    if (devices_.EnsureCaptureReady() != 0)
      result = Fail("无法初始化屏幕采集，请检查当前桌面会话。");
#ifdef CROSSDESK_RUSTDESK_HOST
    else if (!watcher.SetEnabled(config_center_->IsEnableDaemon(), error))
      result = Fail("异常重启监控启动失败。");
    if (!result) updates.ConfirmStartup();
#endif
    if (!result) std::cerr << "RustDesk 被控端正在运行，按 Ctrl+C 退出。\n";

    auto next_attempt = std::chrono::steady_clock::now();
    bool online = false;
    while (!result && !stop_requested) {
      @autoreleasepool {
#ifdef CROSSDESK_RUSTDESK_HOST
        if (stop.TakeRequest()) break;
#endif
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
#ifdef CROSSDESK_RUSTDESK_HOST
        clipboard_.HandleLocalUpdate(ClipboardController::LocalUpdate::Poll);
        clipboard_.ApplyPendingRemoteText();
        const bool changed = checker.Poll();
        const auto& latest = checker.latest();
        const bool available = checker.update_available() && latest &&
            updates.Available(latest->update_envelope, latest->version);
        if (changed && available) LOG_INFO("RustDesk Host update available: {}", latest->version);
        updates.ScheduleAutomatic(available ? &latest->update_envelope : nullptr,
            {config_center_->AutoDownloadUpdates(), false, false},
            [this] { return config_center_->GetUpdateProxy(); });
        const auto previous = updates.state();
        updates.Poll(false);  // Only the explicit, exclusive --install-update command commits.
        if (previous != updates.state() && updates.state() == updater::Controller::State::Downloaded)
          LOG_INFO("Host update verified. Stop Host and use --install-update to install.");
#endif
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
#ifdef CROSSDESK_RUSTDESK_HOST
  // Explicit stops, rejected identities, permission loss and update exits
  // disarm the watcher. An actual crash closes its control socket instead.
  watcher.Shutdown(false);
  updates.Cancel();
#endif
  remote_input_.Stop();
  BeginShutdown();
  while (!ShutdownDrained()) {
    @autoreleasepool {
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
    }
  }
  WaitForSessionCleanup();
#ifdef CROSSDESK_RUSTDESK_HOST
  clipboard_.Shutdown();
  transfers_.Shutdown();
  checker.Stop();
#endif
  keyboard_.ReleaseAllRemotePressedKeys("mac_headless_exit");
  devices_.DestroyDevices();
  devices_.DestroyFactories();
  privacy_.Shutdown();
  HandleScreenLock();
  SDL_Quit();
  return result;
}
}  // namespace

int RunMacHeadless(HostMode mode) {
  @autoreleasepool {
    MacHost host;
    return host.Run(mode);
  }
}
}  // namespace crossdesk
