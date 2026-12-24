#include "platform/macos/host/host.h"

#include <chrono>
#include <iostream>
#include <stdexcept>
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
  --check-update [PKG]    手动检查线上更新或验证本地包
  --install-update [PKG]  确认并授权后安装，自动重启 Host
  仅手动更新。本地更新需同目录下的 <PKG>.update.json 签名文件。
)";
  return code;
}

int Update(ConfigCenter& config, const std::filesystem::path& cache, bool install,
           const std::filesystem::path& package) {
  namespace fs = std::filesystem;
  using namespace std::chrono_literals;
  std::string version, envelope;
  HttpProxyRoute proxy;
  if (package.empty()) {
    proxy = config.GetUpdateProxy();
    const auto response = CheckUpdateViaProxy(proxy);
    const auto* latest = std::get_if<VersionInfo>(&response);
    if (!latest) {
      std::cerr << "未获取到有效的 Host 签名清单。也可指定本地 PKG 和同目录签名文件。\n";
      return 1;
    }
    version = latest->version;
    envelope = latest->update_envelope;
  } else {
    try {
      auto metadata = package;
      metadata += ".update.json";
      if (!fs::is_regular_file(fs::symlink_status(package)) ||
          !fs::is_regular_file(fs::symlink_status(metadata)))
        throw std::runtime_error("Missing update files");
      envelope = updater::ReadText(metadata);
      const auto artifact = updater::VerifyEnvelope(envelope, updater::PublicKey(),
          updater::PlatformKey(updater::ExecutablePath()), "0.0.0");
      if (package.filename() != artifact.filename) throw std::runtime_error("Wrong filename");
      updater::VerifyPackage(package, artifact);
      version = artifact.version;
    } catch (const std::exception&) {
      std::cerr << "本地 Host 更新校验失败，请检查 PKG 和同名 .pkg.update.json 文件。\n";
      return 1;
    }
  }
  std::cout << "当前版本 " << updater::BuildVersion() << "，候选版本 " << version << '\n';
  if (!IsNewerVersion(updater::BuildVersion(), version)) {
    std::cout << "版本未提高，不安装。\n";
    return install && !package.empty() ? 1 : 0;
  }
  if (!install) return 0;

  // Serialize CLI updates independently of the live Host's client/launcher leases.
  // The privileged helper holds the maintenance lock before we request a stop.
  platform::SingleInstanceGuard update(kHostControl);
  std::string error;
  if (update.TryAcquire(platform::InstanceRole::kLauncher, error) != platform::InstanceResult::kAcquired) {
    std::cerr << "无法独占更新任务，请稍后重试。\n";
    return 1;
  }
  updater::Controller controller(cache);
  if (!controller.Available(envelope, version)) {
    std::cerr << "无法更新，请检查安装位置和版本。\n";
    return 1;
  }
  if (!isatty(STDIN_FILENO)) {
    std::cerr << "请在交互终端确认安装。\n";
    return 1;
  }
  std::cerr << "安装将中断远控和文件传输，并重新启动 Host。确认安装？[y/N] ";
  std::string answer;
  if (!std::getline(std::cin, answer) || (answer != "y" && answer != "Y")) return 1;
  controller.Start(envelope, proxy, package);
  while (controller.busy()) {
    controller.Poll(false);
    if (controller.ReadyToCommit()) {
      platform::SingleInstanceGuard host(kHostControl);
      const auto state = host.TryAcquire(platform::InstanceRole::kClient, error);
      if (state == platform::InstanceResult::kError ||
          (state == platform::InstanceResult::kAlreadyRunning &&
           !platform::RequestInstanceActivation(error, kHostControl))) {
        controller.Cancel();
        std::cerr << "无法正常停止 Host，已取消更新。\n";
        return 1;
      }
      if (controller.Poll(true)) {
        std::cout << "已交给系统安装，完成后请用 --status 确认版本和运行状态。\n";
        return 0;
      }
      break;
    }
    std::this_thread::sleep_for(100ms);
  }
  std::cerr << "更新准备失败或已取消。\n";
  return 1;
}

int Run(int argc, char** argv) {
  using namespace platform;
  const std::string_view command = argc > 1 ? argv[1] : "--headless";
  if (command == kMacDaemonArgument) return RunMacRuntimeDaemon(argc, argv);
  const bool update = command == "--install-update" || command == "--check-update";
  if (argc > 2 && (!update || argc != 3 || !argv[2][0] || argv[2][0] == '-')) return Usage(2);
  if (command == "--help" || command == "--headless-help") return Usage(0);
  const bool run = command == "--headless" || command == "--autostart";
  const bool setup = command == "--setup";
  const bool login = command == "--autostart-on" || command == "--autostart-off";
  const bool restart = command == "--restart-on" || command == "--restart-off";
  const bool clipboard = command == "--clipboard-on" || command == "--clipboard-off";
  if (command == "--download-off" || command == "--download-on") {
    std::cerr << "Host 仅支持手动更新，自动检查和下载已关闭。\n";
    return command == "--download-off" ? 0 : 2;
  }
  const bool preference = login || restart || clipboard;
  if (!run && !setup && !preference && command != "--stop" &&
      command != "--status" && command != "--headless-check" && !update &&
      command != "--autostart-migrate") return Usage(2);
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
                << " clipboard=" << config.IsClipboardSyncEnabled();
    }
    std::cout << " download=0 updates=manual\n";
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
  if (update) {
    ConfigCenter config(profile, ConfigCenter::LoadMode::ReadOnly);
    if (!config.LoadedFromFile() && std::filesystem::exists(profile)) {
      std::cerr << "配置读取失败。\n";
      return 1;
    }
    return Update(config, cache, command == "--install-update", argc == 3 ? argv[2] : "");
  }
  if (launcher.TryAcquire(InstanceRole::kLauncher, error) != InstanceResult::kAcquired ||
      client.TryAcquire(InstanceRole::kClient, error) != InstanceResult::kAcquired) {
    std::cerr << "请先完全退出桌面版，或使用 --stop 停止 Host。\n";
    return 1;
  }
  if (preference) {
    if (!std::filesystem::is_regular_file(profile)) {
      std::cerr << "尚未配置设备，请先执行 --setup。\n";
      return 1;
    }
    ConfigCenter config(profile, ConfigCenter::LoadMode::ReadOnly);
    if (!config.LoadedFromFile()) {
      std::cerr << "配置读取失败，已保留原配置。\n";
      return 1;
    }
    const bool enable = command.ends_with("-on");
    int result;
    if (login) result = config.SetAutostart(enable);
    else if (restart) result = config.SetDaemon(enable);
    else result = config.SetClipboardSyncEnabled(enable);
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
