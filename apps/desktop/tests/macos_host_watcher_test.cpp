// Tiny subprocess used by macos_headless_test.py. Exercise the real watcher
// without starting a remote desktop, registering a device or recording a crash.
#include "platform/macos/runtime_daemon.h"

#include <fstream>
#include <string_view>
#include <unistd.h>

int main(int argc, char** argv) {
  using namespace crossdesk::platform;
  if (argc > 1 && std::string_view(argv[1]) == kMacDaemonArgument)
    return RunMacRuntimeDaemon(argc, argv);
  if (argc != 3) return 2;
  if (access(argv[2], F_OK) == 0) {
    std::ofstream(argv[2], std::ios::app) << "restarted\n";
    return 0;
  }
  auto& watcher = MacRuntimeDaemon::Instance();
  watcher.Initialize(argc, argv);
  std::string error;
  if (!watcher.SetEnabled(true, error)) return 3;
  std::ofstream(argv[2]) << "started\n";
  if (std::string_view(argv[1]) == "abnormal") _exit(42);
  watcher.Shutdown(false);
  return 0;
}
