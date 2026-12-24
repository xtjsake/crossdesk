#pragma once

namespace crossdesk {
inline constexpr char kHostControl[] = "RustDeskHost";
enum class HostMode { Run, Check, Setup };
int RunMacHeadless(HostMode mode);
}  // namespace crossdesk
