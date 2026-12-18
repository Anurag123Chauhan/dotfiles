#!/usr/bin/python3
"""Refresh Xfce panel indicators and keep adjacent islands aligned."""
from contextlib import suppress
import fcntl
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import time

import gi
import psutil

gi.require_version("Gdk", "3.0")
gi.require_version("Wnck", "3.0")
gi.require_version("Xfconf", "0")
from gi.repository import Gdk, Gio, GLib, Wnck, Xfconf

from popups import BLUEZ, BLUEZ_DEVICE, pulse, volume_of

STATS_LAUNCHER = Path.home() / ".config/xfce4/panel/launcher-36/panel-system.desktop"
BATTERY_LAUNCHER = Path.home() / ".config/xfce4/panel/launcher-32/panel-battery.desktop"
AUDIO_LAUNCHER = Path.home() / ".config/xfce4/panel/launcher-33/panel-audio.desktop"
BLUETOOTH_LAUNCHER = Path.home() / ".config/xfce4/panel/launcher-35/panel-bluetooth.desktop"
last_network_sample = None
last_network_time = None

# Font Awesome glyphs included in the installed FiraCode Nerd Font.
ICON_CPU = "\uf2db"
ICON_MEMORY = "\uf0ae"
ICON_GPU = "\uf11b"
ICON_TEMPERATURE = "\uf2c9"
ICON_DISK = "\uf0a0"


def set_panel_property(key, value):
    channel = Xfconf.Channel.get("xfce4-panel")
    if not channel.has_property(key):
        return
    if isinstance(value, bool):
        if channel.get_bool(key, not value) != value:
            channel.set_bool(key, value)
    elif isinstance(value, float):
        if channel.get_double(key, -1) != value:
            channel.set_double(key, value)
    elif channel.get_string(key, "") != value:
        channel.set_string(key, value)


def panel_setting(panel, key, value):
    set_panel_property(f"/panels/panel-{panel}/{key}", value)


def place_top(x, y, width):
    center = x + width // 2
    if width < 1150:
        clock_x = max(center, x + 496)
        clock_anchor = 11
        media_x = clock_x - 78
        clock_format = "%I:%M %p"
    else:
        clock_x = center
        clock_anchor = 9
        media_x = center - 137
        clock_format = "%a %d %b   %I:%M %p"

    panel_setting(1, "position", f"p=6;x={x};y={y}")
    panel_setting(4, "position", f"p=11;x={x + 137};y={y}")
    panel_setting(6, "position", f"p=11;x={media_x};y={y}")
    panel_setting(3, "position", f"p={clock_anchor};x={clock_x};y={y}")
    set_panel_property("/plugins/plugin-13/digital-time-format", clock_format)
    panel_setting(5, "position", f"p=11;x={x + width - 180};y={y}")
    panel_setting(7, "position", f"p=2;x={x + width - 1};y={y}")


def align_panel_groups(screen, monitor):
    if monitor is None:
        return
    area = monitor.get_geometry()
    right = area.x + area.width
    panels = []
    for window in screen.get_windows():
        if window.get_class_group_name() != "Xfce4-panel" or window.get_window_type() != Wnck.WindowType.DOCK:
            continue
        x, y, width, _height = window.get_geometry()
        if y == area.y and area.x <= x < right:
            panels.append((x + width, x, width))

    if len(panels) < 2:
        return
    panels.sort()
    if area.width >= 1280 and len(panels) == 8:
        launcher, workspace, stats, media, clock, apps = panels[:6]

        def set_left(panel, geometry, target):
            _, current, width = geometry
            if current != target:
                panel_setting(panel, "position", f"p=11;x={target + width // 2};y={area.y}")

        # Each window has 8 px of transparent padding on both sides.
        workspace_left = launcher[0] - 8
        set_left(4, workspace, workspace_left)
        set_left(8, stats, workspace_left + workspace[2] - 8)
        set_left(6, media, clock[1] - media[2] + 8)
        set_left(10, apps, clock[0] - 8)
    (status_right, _, status_width), (power_right, power_left, _) = panels[-2:]
    if power_right != right or status_right < power_left - 100:
        return
    # Both panel windows have an 8 px transparent border. Share one border's
    # worth of space so the visible gap stays 8 px as the status labels resize.
    target_right = power_left + 8
    if status_right != target_right:
        center = target_right - (status_width + 1) // 2
        panel_setting(5, "position", f"p=11;x={center};y={area.y}")


def update_desktop_entry(path, values):
    current = path.read_text()
    lines = []
    for line in current.splitlines(keepends=True):
        key, separator, _value = line.partition("=")
        lines.append(f"{key}={values[key]}\n" if separator and key in values else line)
    updated = "".join(lines)
    if updated != current:
        temporary = path.with_suffix(".new")
        temporary.write_text(updated)
        temporary.replace(path)


def network_rate():
    global last_network_sample, last_network_time
    now = time.monotonic()
    counters = psutil.net_io_counters()
    sample = (counters.bytes_recv, counters.bytes_sent)
    rate = (0, 0)
    if last_network_sample is not None and last_network_time is not None:
        elapsed = max(now - last_network_time, 0.001)
        rate = tuple(max(0, current - previous) / elapsed
                     for current, previous in zip(sample, last_network_sample))
    last_network_sample, last_network_time = sample, now
    return rate


def compact_rate(bytes_per_second):
    if bytes_per_second >= 1_000_000:
        return f"{bytes_per_second / 1_000_000:.1f}M"
    if bytes_per_second >= 10_000:
        return f"{bytes_per_second / 1_000:.0f}K"
    return f"{bytes_per_second / 1_000:.1f}K"


def gpu_usage():
    # AMDGPU exposes busy percentage directly; systems without that interface
    # simply omit GPU usage rather than showing a misleading estimate.
    for busy_file in Path("/sys/class/drm").glob("card*/device/gpu_busy_percent"):
        try:
            value = int(busy_file.read_text().strip())
            if 0 <= value <= 100:
                return value
        except (OSError, ValueError):
            continue
    return None


def update_launcher(x, y, screen_width):
    cpu = psutil.cpu_percent()
    ram = psutil.virtual_memory().percent
    values = [f"{ICON_CPU} {cpu:.0f}%"]
    temperatures = psutil.sensors_temperatures()
    cpu_temperatures = temperatures.get("k10temp") or temperatures.get("amdgpu") or []
    if cpu_temperatures:
        values.append(f"{ICON_TEMPERATURE} {cpu_temperatures[0].current:.0f}°")
    values.append(f"{ICON_MEMORY} {ram:.0f}%")
    gpu = gpu_usage()
    if gpu is not None:
        values.append(f"{ICON_GPU} {gpu}%")
    values.append(f"{ICON_DISK} {psutil.disk_usage(Path.home()).percent:.0f}%")
    received, sent = network_rate()
    values.extend((f"↓{compact_rate(received)}", f"↑{compact_rate(sent)}"))
    name = "   ".join(values)
    update_desktop_entry(STATS_LAUNCHER, {"Name": name})
    # Grow the left-side stats island to fit its label, without letting it
    # collide with the centered media and clock panels on smaller displays.
    stats_width = max(250, min(int(screen_width * 0.28), len(name) * 7 + 38))
    panel_setting(8, "length", 100 * stats_width / screen_width)
    if screen_width < 1280:
        panel_setting(8, "position", f"p=11;x={x + 211 + stats_width // 2};y={y}")


BATTERY_GLYPHS = {
    0: "\U000f008e",   # md-battery-outline
    10: "\U000f007a",  # md-battery-10
    20: "\U000f007b",
    30: "\U000f007c",
    40: "\U000f007d",
    50: "\U000f007e",
    60: "\U000f007f",
    70: "\U000f0080",
    80: "\U000f0081",
    90: "\U000f0082",
    100: "\U000f0079",  # md-battery
}
# Material Design Icons' charging codepoints are not consecutive: 10, 50 and
# 70 live at separate positions in the font.
BATTERY_CHARGING_GLYPHS = {
    0: "\U000f089f",   # md-battery-charging-outline
    10: "\U000f089c",  # md-battery-charging-10
    20: "\U000f0086",
    30: "\U000f0087",
    40: "\U000f0088",
    50: "\U000f089d",
    60: "\U000f0089",
    70: "\U000f089e",
    80: "\U000f008a",
    90: "\U000f008b",
    100: "\U000f0085",  # md-battery-charging-100
}


def battery_is_charging():
    """Read the real charge state, falling back to psutil's AC flag."""
    for status_file in sorted(Path("/sys/class/power_supply").glob("BAT*/status")):
        try:
            return status_file.read_text().strip().lower() == "charging"
        except OSError:
            continue
    return None


def update_battery_launcher():
    battery = psutil.sensors_battery()
    if battery is None:
        name, icon = "—", "battery-missing-symbolic"
    else:
        percent = round(min(100, max(0, battery.percent)))
        # Use the same rounded reading for the text and the battery glyph.
        if percent == 100:
            level = 100
        elif percent == 0:
            level = 0
        else:
            # Nerd Fonts' battery levels run consecutively from 10% to 90%.
            level = min(90, max(10, ((percent + 5) // 10) * 10))
        status_charging = battery_is_charging()
        charging = (battery.power_plugged and percent < 100
                    if status_charging is None else status_charging)
        glyph = (BATTERY_CHARGING_GLYPHS if charging else BATTERY_GLYPHS)[level]
        name = f"{glyph} {percent}%"
        if charging and percent < 100:
            name += " CHG"
        if level == 100:
            icon = ("battery-level-100-charged-symbolic" if charging
                    else "battery-level-100-symbolic")
        else:
            suffix = "-charging" if charging else ""
            icon = f"battery-level-{level}{suffix}-symbolic"
    update_desktop_entry(BATTERY_LAUNCHER, {"Name": name, "Icon": icon})


def update_audio_launcher():
    try:
        default_sink = pulse("get-default-sink")
        sinks = json.loads(pulse("--format=json", "list", "sinks"))
        sink = next((sink for sink in sinks if sink["name"] == default_sink), None)
    except (OSError, subprocess.SubprocessError, json.JSONDecodeError):
        sink = None
    name = "—"
    icon = "audio-volume-high-symbolic"
    if sink is not None:
        if sink["mute"]:
            name = "\U000f0581 Muted"
            icon = "audio-volume-muted-symbolic"
        else:
            name = f"\U000f057e {volume_of(sink)}%"
    update_desktop_entry(AUDIO_LAUNCHER, {"Name": name, "Icon": icon})
    return sink["name"] if sink else ""


def connected_bluetooth_device(default_sink, max_chars):
    try:
        bus = Gio.bus_get_sync(Gio.BusType.SYSTEM, None)
        objects = bus.call_sync(
            BLUEZ, "/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects",
            None, None, Gio.DBusCallFlags.NONE, 500, None,
        ).unpack()[0]
    except GLib.Error:
        return None

    connected = []
    for interfaces in objects.values():
        device = interfaces.get(BLUEZ_DEVICE, {})
        if device.get("Connected"):
            alias = " ".join(str(device.get("Alias") or device.get("Name") or "").split())
            alias = "".join(char for char in alias if char.isprintable())
            if alias:
                address = device.get("Address", "").replace(":", "_")
                active_audio = bool(address and default_sink.startswith(f"bluez_output.{address}."))
                battery = interfaces.get(f"{BLUEZ}.Battery1", {}).get("Percentage")
                connected.append((not active_audio, alias, battery))

    if connected:
        _, name, battery = min(connected, key=lambda item: item[:2])
        if len(name) > max_chars:
            name = f"{name[:max_chars - 1].rstrip()}…"
        return name if battery is None else f"{name} {battery}%"
    return None


def update_bluetooth_launcher(default_sink, max_chars):
    name = connected_bluetooth_device(default_sink, max_chars)
    update_desktop_entry(BLUETOOTH_LAUNCHER, {"Name": name or "Bluetooth"})
    set_panel_property("/plugins/plugin-35/show-label", name is not None)


def watch_audio(changed, cancellable):
    launcher = Gio.SubprocessLauncher.new(
        Gio.SubprocessFlags.STDOUT_PIPE | Gio.SubprocessFlags.STDERR_SILENCE
    )
    launcher.setenv("LC_ALL", "C", True)
    listener = None

    def start():
        nonlocal listener
        try:
            listener = launcher.spawnv(["pactl", "subscribe"])
        except GLib.Error:
            GLib.timeout_add_seconds(3, start)
        else:
            stream = Gio.DataInputStream.new(listener.get_stdout_pipe())
            stream.read_line_async(GLib.PRIORITY_DEFAULT, cancellable, read_event)
        changed()
        return GLib.SOURCE_REMOVE

    def read_event(stream, result):
        try:
            line, _length = stream.read_line_finish_utf8(result)
        except GLib.Error:
            line = None
        if cancellable.is_cancelled():
            return
        if line is None:
            listener.force_exit()
            GLib.timeout_add_seconds(3, start)
        else:
            if re.search(r" on (sink|server)(?: |$)", line):
                changed()
            stream.read_line_async(GLib.PRIORITY_DEFAULT, cancellable, read_event)

    def stop():
        cancellable.cancel()
        if listener is not None:
            listener.force_exit()

    start()
    return stop


def watch_bluetooth(changed):
    try:
        bus = Gio.bus_get_sync(Gio.BusType.SYSTEM, None)
    except GLib.Error:
        return

    Gio.bus_watch_name_on_connection(bus, BLUEZ, Gio.BusNameWatcherFlags.NONE, changed, changed)
    bus.signal_subscribe(
        BLUEZ, "org.freedesktop.DBus.ObjectManager", None, None, None,
        Gio.DBusSignalFlags.NONE, changed,
    )
    for interface in (BLUEZ_DEVICE, f"{BLUEZ}.Battery1"):
        bus.signal_subscribe(
            BLUEZ, "org.freedesktop.DBus.Properties", "PropertiesChanged", None, interface,
            Gio.DBusSignalFlags.NONE, changed,
        )


def main():
    # Xfce may load the autostart entry while a manually started copy is running.
    lock_path = Path(os.environ["XDG_RUNTIME_DIR"]) / "xfce-panel-islands.lock"
    with lock_path.open("w") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            return
        Gdk.init([])
        if not Xfconf.init():
            raise RuntimeError("Could not connect to Xfconf")
        display = Gdk.Display.get_default()
        screen = Wnck.Screen.get_default()
        screen.force_update()
        last_geometry = None
        default_sink = ""
        alignment_timer = 0
        audio_timer = 0
        bluetooth_timer = 0

        def refresh_alignment():
            nonlocal alignment_timer
            alignment_timer = 0
            align_panel_groups(screen, display.get_primary_monitor() or display.get_monitor(0))
            return GLib.SOURCE_REMOVE

        def align_status(*_args):
            nonlocal alignment_timer
            if not alignment_timer:
                alignment_timer = GLib.timeout_add(40, refresh_alignment)

        def watch_panel(_screen, window):
            if window.get_class_group_name() == "Xfce4-panel":
                window.connect("geometry-changed", align_status)
                align_status()

        screen.connect("window-opened", watch_panel)
        for window in screen.get_windows():
            watch_panel(screen, window)

        def refresh_bluetooth():
            nonlocal bluetooth_timer
            bluetooth_timer = 0
            width = last_geometry[2] if last_geometry else 1920
            with suppress(FileNotFoundError):
                update_bluetooth_launcher(default_sink, 12 if width < 1000 else 20)
            return GLib.SOURCE_REMOVE

        def bluetooth_changed(*_args):
            nonlocal bluetooth_timer
            if not bluetooth_timer:
                bluetooth_timer = GLib.timeout_add(40, refresh_bluetooth)

        def refresh_audio():
            nonlocal audio_timer, default_sink
            audio_timer = 0
            with suppress(FileNotFoundError):
                sink = update_audio_launcher()
                if sink != default_sink:
                    default_sink = sink
                    bluetooth_changed()
            return GLib.SOURCE_REMOVE

        def audio_changed():
            nonlocal audio_timer
            if not audio_timer:
                audio_timer = GLib.timeout_add(40, refresh_audio)

        def refresh():
            nonlocal last_geometry
            monitor = display.get_primary_monitor() or display.get_monitor(0)
            if monitor is None:
                return GLib.SOURCE_CONTINUE
            area = monitor.get_geometry()
            apps_position = (f"p=11;x={area.x + area.width // 2 + 130};y={area.y}"
                             if area.width >= 1280 else
                             f"p=12;x={area.x + 38};y={area.y + area.height - 1}")
            geometry = (area.x, area.y, area.width)
            monitor_geometry = (*geometry, area.height)
            if monitor_geometry != last_geometry:
                panel_setting(10, "position", apps_position)
                place_top(*geometry)
                last_geometry = monitor_geometry
                align_status()
                bluetooth_changed()
            with suppress(FileNotFoundError):
                update_launcher(*geometry)
            with suppress(FileNotFoundError):
                update_battery_launcher()
            return GLib.SOURCE_CONTINUE

        psutil.cpu_percent()
        refresh()
        GLib.timeout_add_seconds(3, refresh)
        watch_bluetooth(bluetooth_changed)
        stop_audio = watch_audio(audio_changed, Gio.Cancellable())
        loop = GLib.MainLoop()

        def quit_loop():
            loop.quit()
            return GLib.SOURCE_REMOVE

        GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, signal.SIGTERM, quit_loop)
        GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, signal.SIGINT, quit_loop)
        try:
            loop.run()
        finally:
            stop_audio()


if __name__ == "__main__":
    main()
