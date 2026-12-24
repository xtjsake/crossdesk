#include "platform/macos/host/host.h"

#include <chrono>
#include <iostream>
#include <string_view>
#include <thread>
#include <unistd.h>

#include "config_center.h"
#include "path_manager.h"
#include "platform/autostart_backend.h"
#include "platform/instance_activation.h"
#include "platform/macos/runtime_daemon.h"
#include "platform/single_instance.h"
#include "rd_log.h"
#include "updater/update_controller.h"
#include "updater/update_platform.h"
#include "version_checker/version_checker.h"

namespace crossdesk {
namespace {
int Usage(int code) {
  std::cerr << "RustDesk Host " << updater::BuildVersion() << R"(
  --headless          运行被控端（默认），Ctrl+C 退出
  --headless-check    离线检查配置和权限
  --setup             首次注册，限本地交互终端
  --status            查看进程、登录自启、异常重启及剪贴板开关
  --stop              正常停止当前用户的 Host
  --autostart-on / --autostart-off  开启或关闭登录自启
  --restart-on / --restart-off      开启或关闭异常重启
  --clipboard-on / --clipboard-off  开启或关闭剪贴板同步
  --download-on / --download-off    开启或关闭更新包自动下载
  --check-update      检查 Host 更新
  --install-update    退出 Host 后确认安装更新，需要管理员授权
)";
  return code;
}

int Update(ConfigCenter& config, const std::filesystem::path& cache, bool install) {
  const auto proxy = config.GetUpdateProxy();
  const auto response = CheckUpdateViaProxy(proxy);
  const auto* latest = std::get_if<VersionInfo>(&response);
  if (!latest) {
    std::cerr << "未获取到有效的 Host 签名清单。\n";
    return 1;
  }
  std::cout << "当前版本 " << updater::BuildVersion() << "，Host 最新版本 " << latest->version << '\n';
  if (!install || !IsNewerVersion(updater::BuildVersion(), latest->version)) return 0;
  updater::Controller controller(cache);
  if (!controller.Available(latest->update_envelope, latest->version)) return 1;
  if (!isatty(STDIN_FILENO)) return 1;
  std::cerr << "安装后会重新启动 Host。确认安装？[y/N] ";
  std::string answer;
  if (!std::getline(std::cin, answer) || (answer != "y" && answer != "Y")) return 1;
  controller.Start(latest->update_envelope, proxy);
  while (controller.busy()) {
    if (controller.Poll()) return 0;  // Release instance locks for the verified helper.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  std::cerr << "更新准备失败或已取消。\n";
  return 1;
}

int Run(int argc, char** argv) {
  using namespace platform;
  const std::string_view command = argc > 1 ? argv[1] : "--headless";
  if (command == kMacDaemonArgument) return RunMacRuntimeDaemon(argc, argv);
  if (argc > 2) return Usage(2);
  if (command == "--help" || command == "--headless-help") return Usage(0);
  const bool run = command == "--headless" || command == "--autostart";
  const bool setup = command == "--setup";
  const bool login = command == "--autostart-on" || command == "--autostart-off";
  const bool restart = command == "--restart-on" || command == "--restart-off";
  const bool clipboard = command == "--clipboard-on" || command == "--clipboard-off";
  const bool download = command == "--download-on" || command == "--download-off";
  const bool preference = login || restart || clipboard || download;
  if (!run && !setup && !preference && command != "--stop" &&
      command != "--status" && command != "--headless-check" && command != "--check-update" &&
      command != "--install-update" && command != "--autostart-migrate") return Usage(2);
  if (!geteuid()) {
    std::cerr << "请使用已登录桌面的普通用户运行 RustDesk Host。\n";
    return 1;
  }
  std::string error;
  if (command == "--stop") {
    if (RequestInstanceActivation(error, kHostControl)) return 0;
    std::cerr << "没有可停止的 Host 实例。\n";
    return 1;
  }
  PathManager paths("CrossDesk");
  InitLogger(paths.GetLogPath());
  const auto cache = paths.GetCachePath();
  const auto profile = cache / "config.ini";
  SingleInstanceGuard control(kHostControl);
  if (command == "--status") {
    const auto state = control.TryAcquire(InstanceRole::kClient, error);
    if (state == InstanceResult::kError) return 1;
    std::cout << "RustDesk Host " << updater::BuildVersion()
              << (state == InstanceResult::kAlreadyRunning ? " running" : " stopped")
              << " autostart=" << IsAutostartEnabled("CrossDesk");
    if (std::filesystem::is_regular_file(profile)) {
      ConfigCenter config(profile, ConfigCenter::LoadMode::ReadOnly);
      if (!config.LoadedFromFile()) {
        std::cerr << " 配置读取失败。\n";
        return 1;
      }
      std::cout << " restart=" << config.IsEnableDaemon()
                << " clipboard=" << config.IsClipboardSyncEnabled()
                << " download=" << config.AutoDownloadUpdates();
    }
    std::cout << '\n';
    return 0;
  }
  SingleInstanceGuard client, launcher;
  if (command == "--autostart-migrate") {
    if (!std::filesystem::exists(profile)) return MigrateLegacyAutostart("CrossDesk") ? 0 : 1;
    const auto lease = client.TryAcquire(InstanceRole::kClient, error);
    return lease != InstanceResult::kError && ConfigCenter::MigrateAutostartFromFile(
        profile.string(), lease == InstanceResult::kAlreadyRunning) ? 0 : 1;
  }
  if (updater::MaintenanceActive(updater::ExecutablePath())) return 1;
  if (command == "--check-update") {
    ConfigCenter config(profile, ConfigCenter::LoadMode::ReadOnly);
    return Update(config, cache, false);
  }
  if (launcher.TryAcquire(InstanceRole::kLauncher, error) != InstanceResult::kAcquired ||
      client.TryAcquire(InstanceRole::kClient, error) != InstanceResult::kAcquired) {
    std::cerr << "请先完全退出桌面版，或使用 --stop 停止 Host。\n";
    return 1;
  }
  if (preference || command == "--install-update") {
    if (!std::filesystem::is_regular_file(profile)) {
      std::cerr << "尚未配置设备，请先执行 --setup。\n";
      return 1;
    }
    ConfigCenter config(profile, ConfigCenter::LoadMode::ReadOnly);
    if (!config.LoadedFromFile()) {
      std::cerr << "配置读取失败，已保留原配置。\n";
      return 1;
    }
    if (command == "--install-update") return Update(config, cache, true);
    const bool enable = command.ends_with("-on");
    int result;
    if (login) result = config.SetAutostart(enable);
    else if (restart) result = config.SetDaemon(enable);
    else if (clipboard) result = config.SetClipboardSyncEnabled(enable);
    else result = config.SetUpdatePreferences(enable, config.AutoInstallUpdates());
    if (result != 0) std::cerr << "未能更改配置。\n";
    return result == 0 ? 0 : 1;
  }
  if (setup && (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO))) {
    std::cerr << "首次注册需要交互终端。\n";
    return 1;
  }
  if (run) {
    if (control.TryAcquire(InstanceRole::kClient, error) != InstanceResult::kAcquired) return 1;
    MacRuntimeDaemon::Instance().Initialize(argc, argv);
  }
  return RunMacHeadless(run ? HostMode::Run : setup ? HostMode::Setup : HostMode::Check);
}
}  // namespace
}  // namespace crossdesk

int main(int argc, char** argv) {
  try {
    return crossdesk::Run(argc, argv);
  } catch (const std::exception&) {
    std::cerr << "RustDesk Host 操作失败，请检查本机配置和日志。\n";
    return 1;
  }
}
