"""Run with python3 on a system with Fcitx5, its headers and Python Gio."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from gi.repository import Gio, GLib


def exercise():
    bus = Gio.bus_get_sync(Gio.BusType.SESSION)
    service = "org.fcitx.Fcitx5"

    def call(method, signature=None, *args):
        params = GLib.Variant(signature, args) if signature else None
        return bus.call_sync(service, path, interface, method, params, None,
                             Gio.DBusCallFlags.NO_AUTO_START, 2000, None).unpack()

    path = "/org/freedesktop/portal/inputmethod"
    interface = "org.fcitx.Fcitx.InputMethod1"
    for _ in range(100):
        try:
            path, _ = call("CreateInputContext", "(a(ss))", [("program", "test")])
            break
        except GLib.Error:
            time.sleep(0.02)
    else:
        raise RuntimeError("Fcitx5 did not start")
    owner = bus.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus",
                          "org.freedesktop.DBus", "GetNameOwner",
                          GLib.Variant("(s)", ("org.ergohaven.Entropy.Fcitx5",)),
                          None, Gio.DBusCallFlags.NO_AUTO_START, 2000, None)
    assert owner.unpack()[0] == bus.call_sync(
        "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
        "GetNameOwner", GLib.Variant("(s)", (service,)), None,
        Gio.DBusCallFlags.NO_AUTO_START, 2000, None).unpack()[0]
    interface = "org.fcitx.Fcitx.InputContext1"

    def key(ch):
        sym = {"\b": 0xff08, "я": 0x06d1}.get(ch, ord(ch))
        return call("ProcessKeyEventBatch", "(uuubu)", sym, 0, 0, False, 0)

    call("FocusIn")
    call("SetCapability", "(t)", 1 << 6)
    # Fcitx5 can accept D-Bus requests before the matcher finishes starting.
    for _ in range(50):
        call("Reset")
        call("SetSurroundingText", "(suu)", "", 0, 0)
        assert not key(":")[1]
        call("SetSurroundingText", "(suu)", ":", 1, 1)
        events, handled = key("z")
        if handled:
            break
        time.sleep(0.02)
    assert handled and events == [
        (3, (-1, 1)), (0, "hello!"), (2, (65361, 0, False)), (2, (65361, 0, True))
    ], events
    assert not key(":")[1]
    call("SetSurroundingText", "(suu)", "x", 1, 1)
    assert not key("z")[1]
    call("FocusOut")
    call("FocusIn")
    assert not key("z")[1]
    call("SetCapability", "(t)", 1 << 32)
    assert not key(":")[1]
    events, handled = key("z")
    assert handled and events[0] == (0, "\x7fhello!"), events
    assert not key(":")[1]
    assert not key("\b")[1]
    assert not key("z")[1]
    assert not key(":")[1]
    events, handled = key("я")
    assert handled and events[0] == (0, "\x7fhello!"), events
    call("SetCapability", "(t)", 1 << 3)
    assert not key(":")[1] and not key("z")[1]
    call("DestroyIC")

    # WezTerm on KWin advertises surrounding text but supplies an empty
    # snapshot, and does not set the terminal capability.
    path = "/org/freedesktop/portal/inputmethod"
    interface = "org.fcitx.Fcitx.InputMethod1"
    path, _ = call("CreateInputContext", "(a(ss))", [("program", "org.wezfurlong.wezterm")])
    interface = "org.fcitx.Fcitx.InputContext1"
    call("FocusIn")
    call("SetCapability", "(t)", 0x72)
    call("SetSurroundingText", "(suu)", "", 0, 0)
    assert not key(":")[1]
    events, handled = key("z")
    assert handled and events[0] == (0, "\x7fhello!"), events
    call("SetCapability", "(t)", 0x72 | (1 << 3))
    assert not key(":")[1] and not key("z")[1]
    call("DestroyIC")


def main():
    with tempfile.TemporaryDirectory() as root:
        os.environ.update(XDG_DATA_HOME=root + "/data", XDG_CONFIG_HOME=root + "/config",
                          XDG_RUNTIME_DIR=root, XDG_CURRENT_DESKTOP="KDE")
        for variable in ("DISPLAY", "WAYLAND_DISPLAY", "DBUS_SESSION_BUS_ADDRESS"):
            os.environ.pop(variable, None)
        script = Path(__file__).with_name("setup.sh")
        subprocess.run(["sh", script, "install"], check=True)
        config = Path(root) / "config/entropy"
        config.mkdir(parents=True)
        (config / "app_settings.json").write_text(json.dumps({
            "text_expander_enabled": True,
            "text_expansion_rules": [{"trigger": ":z", "replacement": "hello$|$!"}],
        }))
        subprocess.run(["dbus-run-session", "--", sys.executable, __file__, "session"], check=True)
        subprocess.run(["sh", script, "uninstall"], check=True)
        assert not (Path(root) / "data/fcitx5/addon/entropy-text-expander.conf").exists()


if __name__ == "__main__":
    if sys.argv[1:] == ["session"]:
        daemon = subprocess.Popen(["fcitx5", "-k", "--disable", "all", "--enable",
                                   "keyboard,entropy-text-expander,dbus,dbusfrontend"])
        try:
            exercise()
        finally:
            bus = Gio.bus_get_sync(Gio.BusType.SESSION)
            bus.call_sync("org.fcitx.Fcitx5", "/controller", "org.fcitx.Fcitx.Controller1",
                          "Exit", None, None, Gio.DBusCallFlags.NO_AUTO_START, 2000, None)
            daemon.wait(timeout=5)
    else:
        main()
