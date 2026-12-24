"""Exercise the installed app without starting a GUI or enrolling a device."""

import os
import plistlib
from pathlib import Path
import subprocess
import sys
import tempfile


def test_startup(binary, home):
    cache = home / "cache" / "CrossDesk"
    config = cache / "config.ini"
    env = dict(os.environ, HOME=str(home), XDG_CACHE_HOME=str(cache.parent),
               XDG_CONFIG_HOME=str(home / "config"))

    def expect(code, message, *args):
        process = subprocess.run([binary, *args], env=env, text=True, timeout=15,
                                 stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if process.returncode != code or message not in process.stdout:
            raise AssertionError(f"{args} returned {process.returncode}, expected {code} and {message}")

    expect(0, "--headless-check", "--headless-help")
    expect(2, "--headless-check", "--headless-unknown")
    expect(2, "--headless-check", "--headless", "--autostart")
    expect(2, "--headless-check", "--child", "--headless-check")
    expect(0, "stopped", "--status")
    expect(1, "交互终端", "--setup")
    expect(1, "完成设备配置")
    expect(1, "完成设备配置", "--autostart")
    expect(1, "完成设备配置", "--headless")
    if config.exists():
        raise AssertionError("Headless startup created a first-run profile")

    cache.mkdir(parents=True, exist_ok=True)
    for option, message in [("ip_direct_only", "仅 IP 直连"),
                            ("enable_privacy_screen", "自动隐私屏"),
                            ("trusted_devices_only", "设备 ID 和密码")]:
        original = f"[Settings]\n{option}=true\n"
        config.write_text(original)
        for flag in ("--headless-check", "--headless"):
            expect(1, message, flag)
            if config.read_text() != original or set(cache.iterdir()) != {config}:
                raise AssertionError(f"{flag} modified an unprovisioned profile")

    agent = home / "Library/LaunchAgents/CrossDesk.plist"
    for switch, value in [("on", 1), ("off", 0)]:
        for option in ("autostart", "restart", "clipboard"):
            expect(0, "", f"--{option}-{switch}")
            expect(0, f"{option}={value}", "--status")
        if value:
            job = plistlib.loads(agent.read_bytes())
            assert job["ProgramArguments"] == [str(Path(binary).resolve()), "--autostart"]
            assert job["Label"] == "CrossDesk" and job["RunAtLoad"]
        elif agent.exists():
            raise AssertionError("Disabling login startup left the LaunchAgent in place")
        if "trusted_devices_only" not in config.read_text():
            raise AssertionError("Changing preferences dropped the trusted device policy")

    broken = cache / "secure_cache_v3.enc"
    broken.write_bytes(b"truncated")
    expect(1, "设备 ID 和密码", "--headless")
    if broken.read_bytes() != b"truncated":
        raise AssertionError("Corrupt credential cache was replaced")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        test_startup(sys.argv[1], Path(directory))
    print("macOS headless startup checks passed")
