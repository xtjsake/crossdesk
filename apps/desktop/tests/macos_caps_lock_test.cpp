#include <Carbon/Carbon.h>
#include <IOKit/hidsystem/IOHIDLib.h>
#include <IOKit/hidsystem/IOHIDParameter.h>

#include <iostream>
#include <vector>

#include "features/input/captured_keyboard_queue.h"
#include <keyboard_mapper.h>

// Run the native capture, queue, wire format and injection paths without
// touching the test machine's keyboard lock or posting real input.
namespace {
struct PostedKey {
  CGEventType type;
  CGKeyCode code;
  CGEventFlags flags;
};
std::vector<PostedKey> posted;
std::vector<bool> writes;
bool session_locked = false;
bool hid_locked = false;

void RecordPost(CGEventTapLocation, CGEventRef event) {
  posted.push_back({CGEventGetType(event), static_cast<CGKeyCode>(
      CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode)), CGEventGetFlags(event)});
}

bool Expect(bool result, const char* message) {
  if (!result) std::cerr << message << '\n';
  return result;
}
}  // namespace

#define CGEventPost RecordPost
#define CGEventSourceFlagsState(source) (session_locked ? kCGEventFlagMaskAlphaShift : 0)
#define IOServiceGetMatchingService(port, matching) 1
#define IOServiceOpen(service, task, kind, connection) (*(connection) = 1, KERN_SUCCESS)
#define IOObjectRelease(service) ((void)0)
#define IOServiceClose(connection) ((void)0)
#define IOHIDGetModifierLockState(connection, selector, state) (*(state) = hid_locked, KERN_SUCCESS)
#define IOHIDSetModifierLockState(connection, selector, state) (writes.push_back(state), KERN_SUCCESS)
#define _RD_LOG_H_
#define LOG_ERROR(...) ((void)0)
#include "../src/platform/macos/input/keyboard/keyboard_capturer.cpp"

int main() {
  using namespace crossdesk;
  PlatformKeyboardCapturer controller, host;
  CapturedKeyboardQueue queue;
  struct Context {
    PlatformKeyboardCapturer& controller;
    CapturedKeyboardQueue& queue;
  } context{controller, queue};
  g_user_ptr = &context;
  g_on_key_action = [](int code, bool down, uint32_t scan, bool extended, void* data) {
    auto& ctx = *static_cast<Context*>(data);
    ctx.queue.Push({code, down, scan, extended, false, ctx.controller.CapturedCapsLock()});
  };
  auto capture = [&](CGEventType type, CGKeyCode code, CGEventFlags flags, bool physical = false) {
    auto event = CGEventCreateKeyboardEvent(nullptr, code, type != kCGEventKeyUp);
    if (!event) return false;
    CGEventSetType(event, type);
    CGEventSetFlags(event, flags);
    if (physical) CGEventSetIntegerValueField(event, kCGEventSourceUnixProcessID, 0);
    const bool consumed = eventCallback(nullptr, type, event, &controller) == nullptr;
    CFRelease(event);
    return consumed;
  };
  auto deliver = [&] {
    for (const auto& event : queue.Drain().events) {
      const auto& key = event.key;
      if (key.preserve_metadata || !key.caps_lock.has_value()) return false;
      RemoteAction action{}, decoded{};
      action.type = ControlType::keyboard;
      action.k = {size_t(key.key_code), key.scan_code, key.extended,
                  key.is_down ? KeyFlag::key_down : KeyFlag::key_up};
      action.caps_lock = key.caps_lock;
      if (!decoded.from_json(action.to_json()) || !decoded.caps_lock.has_value()) return false;
      if (host.SendKeyboardCommandWithState(int(decoded.k.key_value),
            decoded.k.flag == KeyFlag::key_down, decoded.k.scan_code,
            decoded.k.extended, decoded.caps_lock) != 0) return false;
    }
    return true;
  };

  // An input-source switch briefly sets AlphaShift, then clears it. It must
  // not toggle the peer's lock, even after the hold delay has passed.
  bool ok = capture(kCGEventFlagsChanged, kVK_CapsLock, kCGEventFlagMaskAlphaShift, true);
  ok &= capture(kCGEventFlagsChanged, kVK_CapsLock, 0, true);
  controller.FlushPendingCapsLock(std::chrono::steady_clock::now() + std::chrono::seconds(1));
  ok &= Expect(queue.Drain().events.empty() && controller.CapturedCapsLock() == false,
               "Switching input sources must not forward a transient lock");

  // Both presses arrive before the first one is drained. Leave the host's
  // simulated session stuck on, with its HID readback stuck off.
  session_locked = true;
  ok &= capture(kCGEventFlagsChanged, kVK_CapsLock, kCGEventFlagMaskAlphaShift, true);
  ok &= capture(kCGEventKeyDown, kVK_ANSI_A, kCGEventFlagMaskAlphaShift, true);
  ok &= capture(kCGEventKeyUp, kVK_ANSI_A, kCGEventFlagMaskAlphaShift);
  ok &= capture(kCGEventFlagsChanged, kVK_CapsLock, 0);
  ok &= capture(kCGEventFlagsChanged, kVK_CapsLock, 0);
  ok &= capture(kCGEventKeyDown, kVK_ANSI_A, 0);
  ok &= capture(kCGEventKeyUp, kVK_ANSI_A, 0);
  ok &= deliver();
  ok &= Expect(writes == std::vector<bool>{true, false}, "Expected exactly one on and one off");
  ok &= Expect(posted.size() == 6 && posted[0].type == kCGEventFlagsChanged &&
               posted[3].type == kCGEventFlagsChanged && posted[3].code == kVK_CapsLock &&
               (posted[1].flags & kCGEventFlagMaskAlphaShift) &&
               !(posted[3].flags & kCGEventFlagMaskAlphaShift) &&
               !(posted[4].flags & kCGEventFlagMaskAlphaShift),
               "Expected A then a without a stale lock release");

  // If the off transition was lost, a physical key must still correct the flags.
  ok &= capture(kCGEventFlagsChanged, kVK_CapsLock, kCGEventFlagMaskAlphaShift);
  ok &= capture(kCGEventKeyDown, kVK_ANSI_A, kCGEventFlagMaskShift, true);
  ok &= deliver();
  ok &= Expect(!posted.empty() && (posted.back().flags & kCGEventFlagMaskShift) &&
               !(posted.back().flags & kCGEventFlagMaskAlphaShift),
               "Shift must remain independent after a missed Caps Lock event");

  // An explicit off must never be treated as a missing field or a toggle,
  // even when both OS queries already report off.
  session_locked = false;
  writes.clear();
  for (int i = 0; i < 2; ++i)
    ok &= host.SendKeyboardCommandWithState(0x14, true, 0, false, false) == 0;
  ok &= Expect(writes == std::vector<bool>{false, false}, "Repeated off must stay off");

  KeyboardProfile profile;
  ok &= Expect(!profile.RemapsKey(kVkCapsLock), "Unmapped Caps Lock must sync");
  profile.rules.push_back({{kVkCapsLock}, {0x1B}});
  ok &= Expect(profile.RemapsKey(kVkCapsLock), "Source lock must respect mapping");
  profile.rules.front() = {{0x1B}, {kVkCapsLock}};
  ok &= Expect(profile.RemapsKey(kVkCapsLock), "Target lock must respect mapping");
  ok &= host.SendKeyWithModifiers({'A'}, true, kCGEventFlagMaskShift, true) == 0;
  ok &= host.SendKeyWithModifiers({'A'}, false, 0, false) == 0;
  const auto both = kCGEventFlagMaskShift | kCGEventFlagMaskAlphaShift;
  ok &= Expect(posted.size() >= 2 && (posted[posted.size()-2].flags & both) == both &&
               !(posted.back().flags & both), "Remote modifiers and absolute lock must coexist");

  // Start the legacy stream without the previous host's pending CGEvent state.
  PlatformKeyboardCapturer legacy;
  session_locked = true;
  writes.clear();
  ok &= legacy.SendKeyboardCommand(0x14, true) == 0;
  ok &= legacy.SendKeyboardCommand(0x14, false) == 0;
  session_locked = false;
  ok &= legacy.SendKeyboardCommand(0x14, true) == 0;
  ok &= Expect(writes == std::vector<bool>{false, true}, "Legacy headless toggle failed");
  if (ok) std::cout << "macOS Caps Lock round trip: PASS\n";
  return ok ? 0 : 1;
}
