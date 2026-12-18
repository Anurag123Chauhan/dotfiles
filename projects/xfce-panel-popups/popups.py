#!/usr/bin/python3
import json
import grp
import os
from pathlib import Path
import shutil
import subprocess
import sys
import re
import threading
import urllib.parse
import urllib.request
from time import monotonic

import gi

gi.require_version("Gtk", "3.0")
gi.require_version("Gdk", "3.0")
gi.require_version("NM", "1.0")
gi.require_version("XApp", "1.0")
from gi.repository import Gdk, Gio, GLib, Gtk, NM, Pango, XApp


def command(*args):
    return subprocess.run(args, check=True, capture_output=True, text=True, timeout=3).stdout


def pulse(*args):
    return command("pactl", *args).strip()


def volume_of(device):
    channels = device.get("volume", {}).values()
    return max((round(channel["value"] * 100 / 65536) for channel in channels), default=0)


def label(text, style=None):
    widget = Gtk.Label(label=text, xalign=0)
    if style:
        widget.get_style_context().add_class(style)
    return widget


def heading(title):
    return label(title, "heading")


def box(spacing=8, horizontal=False):
    orientation = Gtk.Orientation.HORIZONTAL if horizontal else Gtk.Orientation.VERTICAL
    return Gtk.Box(orientation=orientation, spacing=spacing)


def card(spacing=6):
    widget = box(spacing)
    widget.get_style_context().add_class("card")
    return widget


class Popup(Gtk.Window):
    def __init__(self, app, mode, width):
        super().__init__(application=app, title=f"Panel {mode.capitalize()}")
        self.mode = mode
        self.set_name("panel-popup")
        self.set_decorated(False)
        self.set_resizable(False)
        self.set_keep_above(True)
        self.set_skip_taskbar_hint(True)
        self.set_skip_pager_hint(True)
        self.stick()
        if (visual := self.get_screen().get_rgba_visual()):
            self.set_visual(visual)
        self.set_app_paintable(True)
        self.connect("key-press-event", self.close_on_escape)
        self.connect("focus-out-event", lambda *_: self.destroy())

        self.content = box()
        self.content.set_name("popup-content")
        self.content.set_size_request(width, -1)
        self.add(self.content)
        self.error = label("", "error")
        self.error.set_line_wrap(True)
        self.error.set_max_width_chars(44)
        self.error.set_no_show_all(True)
        self.content.pack_end(self.error, False, False, 0)

    def close_on_escape(self, _window, event):
        if event.keyval == Gdk.KEY_Escape:
            self.destroy()
            return True
        return False

    def place(self):
        display = self.get_display()
        pointer = display.get_default_seat().get_pointer()
        _, x, y = pointer.get_position()
        area = display.get_monitor_at_point(x, y).get_workarea()
        width = self.get_preferred_width()[1]
        if self.mode == "apps":
            x = min(x - width // 2, area.x + area.width - width)
            if y > area.y + area.height // 2:
                height = self.get_preferred_height()[1]
                self.move(max(area.x, x), area.y + area.height - height - 4)
                return
        elif self.mode in ("calendar", "media"):
            x = area.x + (area.width - width) // 2
        elif self.mode == "system":
            x = area.x + 8
        else:
            x = area.x + area.width - width - 10
        self.move(max(area.x, x), area.y + 3)

    def action(self, callback, *args):
        try:
            callback(*args)
        except (OSError, subprocess.SubprocessError, GLib.Error, json.JSONDecodeError) as error:
            self.show_error(error)
            return False
        self.error.hide()
        return True

    def show_error(self, error):
        detail = getattr(error, "stderr", None) or str(error)
        self.error.set_text(detail.strip().partition("\n")[0] or "This action failed.")
        self.error.show()

    def open_application(self, desktop_id):
        desktop = Gio.DesktopAppInfo.new(desktop_id)
        if desktop is not None and self.action(desktop.launch, [], None):
            self.destroy()

    def launch_command(self, *command_line):
        if self.action(subprocess.Popen, command_line):
            self.destroy()


class AudioPopup(Popup):
    def __init__(self, app):
        super().__init__(app, "audio", 394)
        header = box(horizontal=True)
        header.pack_start(heading("Audio"), False, False, 0)
        self.search = Gtk.SearchEntry(placeholder_text="Filter devices…")
        self.search.connect("search-changed", self.filter_devices)
        header.pack_start(self.search, True, True, 0)
        self.content.pack_start(header, False, False, 0)

        self.levels = card()
        self.content.pack_start(self.levels, False, False, 0)
        scroll = Gtk.ScrolledWindow()
        scroll.set_policy(Gtk.PolicyType.NEVER, Gtk.PolicyType.AUTOMATIC)
        scroll.set_propagate_natural_height(True)
        scroll.set_max_content_height(328)
        self.devices = box(5)
        scroll.add(self.devices)
        self.content.pack_start(scroll, True, True, 0)

        mixer = Gtk.Button(label="Open audio mixer")
        mixer.get_style_context().add_class("footer")
        mixer.connect("clicked", lambda *_: self.open_application("pavucontrol.desktop"))
        self.content.pack_start(mixer, False, False, 0)
        self.device_rows = []
        self.action(self.refresh)
        self.set_focus(self.search)

    def refresh(self):
        snapshots = []
        for kind, title in (("sink", "Output"), ("source", "Mic")):
            active = pulse(f"get-default-{kind}")
            devices = json.loads(pulse("--format=json", "list", f"{kind}s"))
            if kind == "source":
                devices = [device for device in devices
                           if device["name"] == active or not device["name"].endswith(".monitor")]
            snapshots.append((kind, title, active, devices))
        for container in (self.levels, self.devices):
            for child in container.get_children():
                child.destroy()
        self.device_rows.clear()
        for kind, title, active, devices in snapshots:
            selected = next((device for device in devices if device["name"] == active), None)
            if selected:
                self.levels.pack_start(self.level_row(kind, title, selected), False, False, 0)
            else:
                self.levels.pack_start(label(f"No default {title.lower()} device", "muted"),
                                       False, False, 0)
            for device in devices:
                self.add_device(kind, title, device, device["name"] == active)
        self.levels.show_all()
        self.devices.show_all()
        self.filter_devices()

    def level_row(self, kind, title, device):
        row = box(horizontal=True)
        name = device["name"]
        title_label = label(title, "muted")
        title_label.set_width_chars(6)
        row.pack_start(title_label, False, False, 0)
        volume = volume_of(device)
        level = Gtk.Scale.new_with_range(Gtk.Orientation.HORIZONTAL, 0, max(100, volume), 1)
        level.set_draw_value(False)
        level.set_value(volume)
        level.get_style_context().add_class(kind)
        level.set_tooltip_text(f"{title} volume")
        row.pack_start(level, True, True, 0)
        percent = label(f"{volume}%")
        percent.set_width_chars(4)
        row.pack_start(percent, False, False, 0)

        def adjust(scale):
            value = int(scale.get_value())
            if self.action(pulse, f"set-{kind}-volume", name, f"{value}%"):
                percent.set_text(f"{value}%")

        level.connect("value-changed", adjust)
        mute = Gtk.ToggleButton(label="Mute")
        mute.set_active(device["mute"])
        mute.set_tooltip_text(f"Mute {title.lower()}")

        def toggle(button):
            muted = button.get_active()
            if not self.action(pulse, f"set-{kind}-mute", name, str(int(muted))):
                button.handler_block(handler)
                button.set_active(not muted)
                button.handler_unblock(handler)

        handler = mute.connect("toggled", toggle)
        row.pack_start(mute, False, False, 0)
        return row

    def add_device(self, kind, title, device, active):
        description = device.get("description") or device["name"]
        port = next((port for port in device.get("ports", [])
                     if port["name"] == device.get("active_port")), None)
        name = port["description"] if port else description
        subtitle = f"{title} · {'In use' if active else 'Click to use'}"
        icon = "audio-speakers-symbolic" if kind == "sink" else "audio-input-microphone-symbolic"
        button = choice(icon, name, subtitle, active)
        button.set_tooltip_text(description)
        if not active:
            button.connect("clicked", lambda *_: self.select_device(kind, device["name"]))
        self.devices.pack_start(button, False, False, 0)
        self.device_rows.append((f"{name} {title} {description}".casefold(), button))

    def select_device(self, kind, name):
        if self.action(pulse, f"set-default-{kind}", name):
            self.action(self.refresh)

    def filter_devices(self, *_):
        term = self.search.get_text().strip().casefold()
        for title, row in self.device_rows:
            row.set_visible(term in title)


def choice(icon, title, subtitle, active):
    button = Gtk.Button()
    button.get_style_context().add_class("choice")
    if active:
        button.get_style_context().add_class("selected")
    row = box(10, horizontal=True)
    row.pack_start(Gtk.Image.new_from_icon_name(icon, Gtk.IconSize.MENU), False, False, 0)
    text = box(2)
    name = label(title)
    name.set_ellipsize(Pango.EllipsizeMode.END)
    text.pack_start(name, False, False, 0)
    text.pack_start(label(subtitle, "muted"), False, False, 0)
    row.pack_start(text, True, True, 0)
    button.add(row)
    return button


UPOWER = "org.freedesktop.UPower"
DEVICE = f"{UPOWER}.Device"
POWER_PROFILES = f"{UPOWER}.PowerProfiles"
UP_PATH = "/org/freedesktop/UPower"
PROFILE_PATH = f"{UP_PATH}/PowerProfiles"
GAME_PERFORMANCE_UNIT = "xfce-game-performance.service"


def properties(bus, service, path, interface):
    result = bus.call_sync(
        service, path, "org.freedesktop.DBus.Properties", "GetAll",
        GLib.Variant("(s)", (interface,)), None, Gio.DBusCallFlags.NONE, 1500, None,
    )
    return result.unpack()[0]


class BatteryPopup(Popup):
    def __init__(self, app):
        super().__init__(app, "battery", 368)
        self.content.pack_start(heading("Battery"), False, False, 0)
        self.summary = card()
        self.content.pack_start(self.summary, False, False, 0)
        self.profiles = box(5)
        self.content.pack_start(self.profiles, False, False, 0)
        self.bus = Gio.bus_get_sync(Gio.BusType.SYSTEM, None)
        self.action(self.show_battery)
        self.action(self.show_profiles)
        self.battery_signal = self.bus.signal_subscribe(
            UPOWER, "org.freedesktop.DBus.Properties", "PropertiesChanged",
            None, None, Gio.DBusSignalFlags.NONE, self.battery_changed,
        )
        self.battery_source = GLib.timeout_add_seconds(15, self.refresh_battery)
        self.connect("destroy", self.stop_refresh)

    def show_battery(self):
        for child in self.summary.get_children():
            child.destroy()
        display = properties(self.bus, UPOWER, f"{UP_PATH}/devices/DisplayDevice", DEVICE)
        paths = self.bus.call_sync(
            UPOWER, UP_PATH, UPOWER, "EnumerateDevices", None, None,
            Gio.DBusCallFlags.NONE, 1500, None,
        ).unpack()[0]
        detail = {}
        for path in paths:
            device = properties(self.bus, UPOWER, path, DEVICE)
            if device.get("Type") == 2 and device.get("PowerSupply"):
                detail = device
                break
        if not display.get("IsPresent"):
            self.summary.pack_start(label("No system battery detected", "muted"), False, False, 0)
            self.summary.show_all()
            return
        percent = display["Percentage"]
        state = display.get("State")
        states = {1: "Charging", 2: "Discharging", 3: "Empty", 4: "Fully charged",
                  5: "Waiting to charge", 6: "Waiting to discharge"}
        status = states.get(state, "Unknown")
        overview = box(horizontal=True)
        overview.pack_start(
            Gtk.Image.new_from_icon_name(display.get("IconName") or "battery-symbolic",
                                         Gtk.IconSize.DIALOG),
            False, False, 0,
        )
        status_class = "battery-status"
        if state in (1, 5):
            status_class += " charging"
        elif state == 4:
            status_class += " full"
        elif state in (2, 3, 6) and percent <= 15:
            status_class += " low"
        reading = box(2)
        reading.pack_start(label(f"{percent:.0f}%", "battery-percent"), False, False, 0)
        reading.pack_start(label(status, status_class), False, False, 0)
        overview.pack_start(reading, True, True, 0)
        self.summary.pack_start(overview, False, False, 0)

        bar = Gtk.ProgressBar(fraction=max(0, min(percent, 100)) / 100)
        if state in (1, 5):
            bar.get_style_context().add_class("charging")
        elif state in (2, 3, 6) and percent <= 15:
            bar.get_style_context().add_class("low")
        self.summary.pack_start(bar, False, False, 0)
        if state in (1, 5):
            time_key, time_title = "TimeToFull", "Time to full"
        elif state in (2, 6):
            time_key, time_title = "TimeToEmpty", "Time remaining"
        else:
            time_key, time_title = None, None
        seconds = display.get(time_key, 0) if time_key else 0
        if seconds > 0:
            hours, remainder = divmod(int(seconds), 3600)
            minutes = remainder // 60
            remaining = f"{hours}h {minutes:02}m" if hours else f"{minutes}m"
            self.summary.pack_start(label(f"{time_title} · {remaining}", "muted"), False, False, 0)
        self.summary.pack_start(
            label(f"Power draw · {display.get('EnergyRate', 0):.1f} W", "muted"),
            False, False, 0,
        )
        if detail.get("Capacity", 0) > 0:
            health = f"Battery health · {detail['Capacity']:.0f}%"
            if detail.get("ChargeCycles", -1) >= 0:
                health += f" · {detail['ChargeCycles']} cycles"
            self.summary.pack_start(label(health, "muted"), False, False, 0)
        self.summary.show_all()

    def battery_changed(self, _connection, _sender, _path, _interface, _signal, parameters,
                        _user_data=None):
        interface, _changed, _invalidated = parameters.unpack()
        if interface == DEVICE and self.get_visible():
            self.action(self.show_battery)

    def refresh_battery(self):
        self.action(self.show_battery)
        return GLib.SOURCE_CONTINUE

    def stop_refresh(self, *_):
        GLib.source_remove(self.battery_source)
        self.bus.signal_unsubscribe(self.battery_signal)

    def show_profiles(self):
        icons = {"performance": "speedometer-symbolic", "balanced": "power-profile-balanced-symbolic",
                 "power-saver": "power-profile-power-saver-symbolic"}
        current = properties(self.bus, POWER_PROFILES, PROFILE_PATH, POWER_PROFILES)
        game_active = self.game_performance_active()
        try:
            group_ready = grp.getgrnam("gamemode").gr_gid in os.getgroups()
        except KeyError:
            group_ready = False
        for child in self.profiles.get_children():
            child.destroy()
        if game_active:
            game_detail = "Active · CPU boost, GPU automatic"
        elif group_ready:
            game_detail = "Boost CPU for games"
        else:
            game_detail = "Sign out and back in to enable"
        game_row = choice("applications-games-symbolic", "Game performance",
                          game_detail, game_active)
        game_row.set_sensitive(group_ready or game_active)
        if group_ready or game_active:
            game_row.connect("clicked", lambda *_: self.toggle_game_performance(game_active))
        self.profiles.pack_start(game_row, False, False, 0)
        for profile in reversed(current.get("Profiles", [])):
            name = profile["Profile"]
            active = not game_active and name == current["ActiveProfile"]
            title = name.replace("-", " ").capitalize()
            row = choice(icons.get(name, "system-run-symbolic"), title,
                         "Active" if active else "Click to activate", active)
            if not active:
                row.connect("clicked", lambda _row, name=name: self.select_profile(name))
            self.profiles.pack_start(row, False, False, 0)
        self.profiles.show_all()

    def game_performance_active(self):
        state = command("systemctl", "--user", "show", "--property=ActiveState", "--value",
                        GAME_PERFORMANCE_UNIT).strip()
        return state in ("active", "activating")

    def toggle_game_performance(self, active):
        action = "stop" if active else "start"
        if self.action(command, "systemctl", "--user", action, GAME_PERFORMANCE_UNIT):
            self.action(self.show_profiles)

    def select_profile(self, name):
        if not self.action(self.stop_game_performance):
            return
        if self.action(command, "powerprofilesctl", "set", name):
            self.action(self.show_profiles)

    def stop_game_performance(self):
        if self.game_performance_active():
            command("systemctl", "--user", "stop", GAME_PERFORMANCE_UNIT)


class CalendarPopup(Popup):
    def __init__(self, app):
        super().__init__(app, "calendar", 340)
        header = box(horizontal=True)
        header.pack_start(heading("Calendar"), True, True, 0)
        today = Gtk.Button(label="Today")
        header.pack_start(today, False, False, 0)
        self.content.pack_start(header, False, False, 0)

        calendar = Gtk.Calendar()
        calendar.set_display_options(Gtk.CalendarDisplayOptions.SHOW_HEADING |
                                     Gtk.CalendarDisplayOptions.SHOW_DAY_NAMES)

        def select_today(*_):
            now = GLib.DateTime.new_now_local()
            calendar.select_month(now.get_month() - 1, now.get_year())
            calendar.select_day(now.get_day_of_month())

        today.connect("clicked", select_today)
        select_today()
        self.content.pack_start(calendar, False, False, 0)
        full = Gtk.Button(label="Open Calendar app")
        full.get_style_context().add_class("footer")
        full.connect("clicked", lambda *_: self.open_application("org.gnome.Calendar.desktop"))
        self.content.pack_start(full, False, False, 0)


class ConnectivityPopup(Popup):
    def __init__(self, app, mode, title, settings_label, settings_app):
        super().__init__(app, mode, 368)
        header = box(horizontal=True)
        header.pack_start(heading(title), True, True, 0)
        self.radio = Gtk.Switch(valign=Gtk.Align.CENTER)
        self.radio.set_tooltip_text(f"Turn {title} on or off")
        self.radio_handler = self.radio.connect("state-set", self.toggle_radio)
        header.pack_end(self.radio, False, False, 0)
        self.content.pack_start(header, False, False, 0)

        summary = card()
        self.status = label("", "muted")
        self.status.set_ellipsize(Pango.EllipsizeMode.END)
        summary.pack_start(self.status, False, False, 0)
        self.content.pack_start(summary, False, False, 0)
        scroll = Gtk.ScrolledWindow()
        scroll.set_policy(Gtk.PolicyType.NEVER, Gtk.PolicyType.AUTOMATIC)
        scroll.set_propagate_natural_height(True)
        scroll.set_max_content_height(320)
        self.rows = box(5)
        scroll.add(self.rows)
        self.content.pack_start(scroll, True, True, 0)

        actions = box(horizontal=True)
        self.scan_button = Gtk.Button()
        self.scan_button.get_style_context().add_class("footer")
        self.scan_button.connect("clicked", lambda *_: self.action(self.scan))
        actions.pack_start(self.scan_button, False, False, 0)
        settings = Gtk.Button(label=settings_label)
        settings.get_style_context().add_class("footer")
        settings.connect("clicked", lambda *_: self.open_application(settings_app))
        actions.pack_start(settings, True, True, 0)
        self.content.pack_start(actions, False, False, 0)
        self.previous_rows = None
        self.pending_enabled = None
        self.closed = False
        self.refresh_source = GLib.timeout_add_seconds(2, self.poll)
        self.connect("destroy", self.stop_polling)

    def stop_polling(self, *_):
        self.closed = True
        GLib.source_remove(self.refresh_source)

    def poll(self):
        try:
            self.refresh()
        except GLib.Error as error:
            self.show_error(error)
        return GLib.SOURCE_CONTINUE

    def toggle_radio(self, _switch, state):
        self.pending_enabled = state
        self.radio.handler_block(self.radio_handler)
        self.radio.set_active(state)
        self.radio.set_state(state)
        self.radio.handler_unblock(self.radio_handler)
        self.radio.set_sensitive(False)
        self.status.set_text("Turning on…" if state else "Turning off…")
        if not self.action(self.set_enabled, state):
            self.pending_enabled = None
            self.poll()
        return True

    def show_status(self, enabled, status, can_toggle, scan_label, can_scan):
        if self.pending_enabled is not None:
            if enabled == self.pending_enabled:
                self.pending_enabled = None
            else:
                enabled = self.pending_enabled
                status = "Turning on…" if enabled else "Turning off…"
                can_toggle = False
                can_scan = False
        self.radio.handler_block(self.radio_handler)
        self.radio.set_active(enabled)
        self.radio.set_state(enabled)
        self.radio.handler_unblock(self.radio_handler)
        self.radio.set_sensitive(can_toggle)
        self.status.set_text(status)
        self.scan_button.set_label(scan_label)
        self.scan_button.set_sensitive(can_scan)

    def show_rows(self, entries, empty_text):
        snapshot = (empty_text, [entry[:-1] for entry in entries])
        if snapshot == self.previous_rows:
            return
        self.previous_rows = snapshot
        for child in self.rows.get_children():
            child.destroy()
        if not entries and empty_text:
            self.rows.pack_start(label(empty_text, "muted"), False, False, 0)
        for _key, icon, title, subtitle, active, callback in entries:
            row = choice(icon, title, subtitle, active)
            row.set_tooltip_text(title)
            if callback:
                row.connect("clicked", lambda _button, action=callback: self.action(action))
            self.rows.pack_start(row, False, False, 0)
        self.rows.show_all()

    def finish(self, _origin, result, complete):
        if self.closed:
            return
        if self.action(complete, result):
            self.poll()

    def finish_toggle(self, _origin, result, complete):
        if self.closed:
            return
        if not self.action(complete, result):
            self.pending_enabled = None
        self.poll()


AP_PRIVACY = getattr(NM, "80211ApFlags").PRIVACY


class WifiPopup(ConnectivityPopup):
    def __init__(self, app):
        super().__init__(app, "wifi", "Wi-Fi", "Network settings", "nm-connection-editor.desktop")
        self.client = None
        self.show_status(False, "Loading networks…", False, "Scan", False)
        NM.Client.new_async(None, self.finish, self.load_client)

    def load_client(self, result):
        self.client = NM.Client.new_finish(result)

    def refresh(self):
        if self.client is None:
            return
        device = next((item for item in self.client.get_devices() if isinstance(item, NM.DeviceWifi)), None)
        self.device = device
        hardware_on = self.client.wireless_hardware_get_enabled()
        enabled = self.client.wireless_get_enabled()
        if device is None or not hardware_on or not enabled:
            status = "No Wi-Fi adapter" if device is None else (
                "Wi-Fi blocked by hardware" if not hardware_on else "Wi-Fi is off"
            )
            self.show_status(False, status, device is not None and hardware_on, "Scan", False)
            self.show_rows([], "")
            return
        active = device.get_active_access_point()
        active_path = active.get_path() if active else None
        active_name = self.network_name(active) if active else ""
        status = f"Connected to {active_name}" if device.get_state() == NM.DeviceState.ACTIVATED else (
            f"Connecting to {active_name}…" if active_name else "Wi-Fi is on · Not connected"
        )
        self.show_status(True, status, True, "Scan", True)

        entries = []
        seen = set()
        access_points = sorted(device.get_access_points(),
                               key=lambda ap: (ap.get_path() == active_path, ap.get_strength()), reverse=True)
        for ap in access_points:
            title = self.network_name(ap)
            secure = bool(ap.get_flags() & AP_PRIVACY)
            network = (title, secure)
            if not title or network in seen:
                continue
            seen.add(network)
            strength = ap.get_strength()
            signal = "Strong" if strength >= 65 else "Good" if strength >= 40 else "Weak"
            icon = "network-wireless-encrypted-symbolic" if secure else "network-wireless-symbolic"
            selected = ap.get_path() == active_path
            profile = next((saved for saved in self.client.get_connections() if ap.connection_valid(saved)), None)
            security = "Saved" if profile else "Secured" if secure else "Open"
            subtitle = f"Current network · {signal}" if selected else f"{signal} signal · {security}"
            callback = None if selected else (lambda ap=ap, profile=profile: self.connect_to(ap, profile))
            entries.append((ap.get_path(), icon, title, subtitle, selected, callback))
        self.show_rows(entries, "No networks found. Try scanning again.")

    @staticmethod
    def network_name(ap):
        ssid = ap.get_ssid()
        return NM.utils_ssid_to_utf8(ssid.get_data()) if ssid else ""

    def set_enabled(self, enabled):
        self.client.dbus_set_property(
            "/org/freedesktop/NetworkManager", "org.freedesktop.NetworkManager",
            "WirelessEnabled", GLib.Variant("b", enabled), 5000, None,
            self.finish_toggle, self.client.dbus_set_property_finish,
        )

    def scan(self):
        self.device.request_scan_async(None, self.finish, self.device.request_scan_finish)

    def connect_to(self, ap, profile):
        path = ap.get_path()
        if profile:
            self.client.activate_connection_async(
                profile, self.device, path, None, self.finish, self.client.activate_connection_finish,
            )
        else:
            # NetworkManager completes the profile and asks its session secret agent for credentials.
            self.client.add_and_activate_connection_async(
                None, self.device, path, None, self.finish, self.client.add_and_activate_connection_finish,
            )


BLUEZ = "org.bluez"
ADAPTER = f"{BLUEZ}.Adapter1"
BLUEZ_DEVICE = f"{BLUEZ}.Device1"


class BluetoothPopup(ConnectivityPopup):
    def __init__(self, app):
        super().__init__(app, "bluetooth", "Bluetooth", "Pair / manage devices", "blueman-manager.desktop")
        self.bus = Gio.bus_get_sync(Gio.BusType.SYSTEM, None)
        self.discovery_adapter = None
        self.connect("destroy", self.stop_discovery)
        self.action(self.refresh)

    def refresh(self):
        objects = self.bus.call_sync(
            BLUEZ, "/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects",
            None, None, Gio.DBusCallFlags.NONE, 1500, None,
        ).unpack()[0]
        self.adapter = next((path for path, data in objects.items() if ADAPTER in data), None)
        adapter = objects.get(self.adapter, {}).get(ADAPTER, {})
        powered = adapter.get("Powered", False)
        discovering = adapter.get("Discovering", False)
        if not discovering:
            self.discovery_adapter = None
        status = "Scanning for nearby devices…" if discovering else (
            "Bluetooth is on" if powered else "Bluetooth is off" if adapter else "No Bluetooth adapter"
        )
        self.show_status(powered, status, bool(adapter), "Stop scan" if self.discovery_adapter else "Scan",
                         powered and (not discovering or bool(self.discovery_adapter)))
        entries = []
        for path, data in objects.items():
            device = data.get(BLUEZ_DEVICE, {})
            if not powered or device.get("Adapter") != self.adapter:
                continue
            paired = device.get("Paired", False)
            connected = device.get("Connected", False)
            if not paired and not device.get("Name"):
                continue
            title = device.get("Alias") or device.get("Address") or "Bluetooth device"
            if connected or paired:
                method = "Disconnect" if connected else "Connect"
                subtitle = "Connected · Click to disconnect" if connected else "Paired · Click to connect"
                callback = lambda path=path, method=method: self.call(path, BLUEZ_DEVICE, method)
            else:
                subtitle = "Nearby · Open pairing settings"
                callback = lambda: self.open_application("blueman-manager.desktop")
            entries.append((path, "bluetooth-symbolic", title, subtitle, connected, callback))
        entries.sort(key=lambda row: (not row[4], row[3].startswith("Nearby"), row[2].casefold()))
        self.show_rows(entries, "No devices yet. Scan or open pairing settings." if powered else "")

    def call(self, path, interface, method, parameters=None, done=None, completion=None):
        def complete(result):
            self.bus.call_finish(result)
            if done:
                done()

        self.bus.call(BLUEZ, path, interface, method, parameters, None,
                      Gio.DBusCallFlags.NONE, 20000, None, completion or self.finish, complete)

    def set_enabled(self, enabled):
        self.call(self.adapter, "org.freedesktop.DBus.Properties", "Set",
                  GLib.Variant("(ssv)", (ADAPTER, "Powered", GLib.Variant("b", enabled))),
                  completion=self.finish_toggle)

    def scan(self):
        if self.discovery_adapter:
            self.call(self.discovery_adapter, ADAPTER, "StopDiscovery",
                      done=lambda: setattr(self, "discovery_adapter", None))
        else:
            adapter = self.adapter
            self.call(adapter, ADAPTER, "StartDiscovery",
                      done=lambda: setattr(self, "discovery_adapter", adapter))

    def stop_discovery(self, *_):
        if self.discovery_adapter:
            try:
                self.bus.call_sync(BLUEZ, self.discovery_adapter, ADAPTER, "StopDiscovery",
                                   None, None, Gio.DBusCallFlags.NONE, 500, None)
            except GLib.Error:
                # BlueZ also releases discovery sessions when the owner disconnects.
                pass


MPRIS_PATH = "/org/mpris/MediaPlayer2"
MPRIS_PLAYER = "org.mpris.MediaPlayer2.Player"


class MediaPopup(Popup):
    lyrics_cache = {}

    def __init__(self, app):
        super().__init__(app, "media", 360)
        self.bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        self.player = None
        self.content.pack_start(heading("Media"), False, False, 0)
        player_card = card(10)
        player_card.set_orientation(Gtk.Orientation.HORIZONTAL)
        self.content.pack_start(player_card, False, False, 0)
        self.art = Gtk.Image()
        self.art.set_pixel_size(78)
        self.art.set_size_request(80, 80)
        player_card.pack_start(self.art, False, False, 0)
        self.art_uri = None
        details = box(3)
        player_card.pack_start(details, True, True, 0)
        self.track = label("", "heading")
        self.artist = label("", "muted")
        for item in (self.track, self.artist):
            item.set_ellipsize(Pango.EllipsizeMode.END)
            item.set_max_width_chars(23)
            details.pack_start(item, False, False, 0)
        self.clock = label("", "muted")
        details.pack_start(self.clock, False, False, 0)
        self.seek = Gtk.Scale.new_with_range(Gtk.Orientation.HORIZONTAL, 0, 1, 1)
        self.seek.set_draw_value(False)
        self.seek.get_accessible().set_name("Playback position")
        self.seek.connect("change-value", self.seek_to)
        details.pack_start(self.seek, False, False, 0)
        controls = box(4, horizontal=True)
        self.buttons = {}
        for method, icon in (("Previous", "skip-backward"), ("PlayPause", "playback-start"), ("Next", "skip-forward")):
            button = Gtk.Button.new_from_icon_name(f"media-{icon}-symbolic", Gtk.IconSize.MENU)
            button.set_tooltip_text(method)
            button.get_style_context().add_class("footer")
            button.connect("clicked", lambda _button, method=method: self.control(method))
            controls.pack_start(button, True, True, 0)
            self.buttons[method] = button
        details.pack_start(controls, False, False, 0)
        self.content.pack_start(heading("Lyrics"), False, False, 0)
        self.lyrics = Gtk.TextView(editable=False, cursor_visible=False, wrap_mode=Gtk.WrapMode.WORD_CHAR)
        self.lyrics.set_name("media-lyrics")
        self.lyrics.set_pixels_below_lines(5)
        self.lyrics.get_buffer().create_tag("current", weight=Pango.Weight.BOLD)
        scroll = Gtk.ScrolledWindow()
        scroll.set_policy(Gtk.PolicyType.NEVER, Gtk.PolicyType.AUTOMATIC)
        scroll.set_min_content_height(134)
        scroll.add(self.lyrics)
        self.content.pack_start(scroll, True, True, 0)
        self.track_key = None
        self.track_id = None
        self.times = []
        self.active_line = -1
        self.playing = None
        self.update()
        timer = GLib.timeout_add_seconds(1, self.update)
        def closed(*_):
            self.track_key = None
            GLib.source_remove(timer)
        self.connect("destroy", closed)

    def seek_to(self, _scale, _scroll, seconds):
        if self.player and self.track_id:
            self.action(self.bus.call_sync, self.player, MPRIS_PATH, MPRIS_PLAYER, "SetPosition",
                        GLib.Variant("(ox)", (self.track_id, int(seconds * 1_000_000))),
                        None, Gio.DBusCallFlags.NONE, 1500, None)
        return False

    def set_lyrics(self, text):
        timed = []
        for line in text.splitlines():
            stamps = re.findall(r"\[(\d+):(\d+(?:\.\d+)?)\]", line)
            for minute, second in stamps:
                timed.append((int(minute) * 60 + float(second), line.rsplit("]", 1)[-1].strip()))
        timed.sort(key=lambda row: row[0])
        self.times = [stamp for stamp, _ in timed]
        self.active_line = -1
        self.lyrics.get_buffer().set_text("\n".join(line for _, line in timed) if timed else text)

    def find_lyrics(self):
        key = self.track_key
        _, _, title, artist, album = key
        song = (title, artist, album)
        cached = self.lyrics_cache.get(song)
        if cached and monotonic() < cached[0]:
            self.set_lyrics(cached[1])
            return
        self.set_lyrics("Looking up lyrics…")

        def finish(text, ttl):
            if len(self.lyrics_cache) >= 128:
                self.lyrics_cache.pop(next(iter(self.lyrics_cache)))
            self.lyrics_cache[song] = (monotonic() + ttl, text)
            if self.track_key == key:
                self.set_lyrics(text)
            return False

        def fetch():
            params = {"track_name": title, "artist_name": artist}
            if album:
                params["album_name"] = album
            url = "https://lrclib.net/api/get?" + urllib.parse.urlencode(params)
            ttl = 3600
            try:
                with urllib.request.urlopen(url, timeout=7) as response:
                    data = json.loads(response.read(512 * 1024))
                text = data.get("syncedLyrics") or data.get("plainLyrics") or "No lyrics for this track."
            except urllib.error.HTTPError as error:
                text = "No lyrics found for this track." if error.code == 404 else "Lyrics service unavailable."
                ttl = 300 if error.code == 404 else 10
            except (OSError, ValueError):
                text = "Couldn’t reach the lyrics service."
                ttl = 10
            GLib.idle_add(finish, text, ttl)

        threading.Thread(target=fetch, daemon=True).start()

    def current_player(self):
        names = self.bus.call_sync(
            "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "ListNames",
            None, None, Gio.DBusCallFlags.NONE, 1000, None,
        ).unpack()[0]
        candidates = []
        for name in sorted(names):
            if not name.startswith("org.mpris.MediaPlayer2."):
                continue
            try:
                state = properties(self.bus, name, MPRIS_PATH, MPRIS_PLAYER)
            except GLib.Error:
                continue
            candidates.append((name, state))
        rank = {"Playing": 2, "Paused": 1}
        return max(candidates, key=lambda item: (rank.get(item[1].get("PlaybackStatus"), 0),
                                                  item[0] == self.player), default=(None, {}))

    def refresh(self):
        self.player, state = self.current_player()
        metadata = state.get("Metadata", {})
        track = metadata.get("xesam:title") or ("No track selected" if self.player else "No active player")
        artist = ", ".join(metadata.get("xesam:artist", []))
        status = state.get("PlaybackStatus")
        playing = status == "Playing"
        self.track.set_text(track)
        self.artist.set_text(artist or status or "Start music or a video to control it here.")
        if self.playing != playing:
            icon = "pause" if playing else "start"
            button = self.buttons["PlayPause"]
            button.set_image(Gtk.Image.new_from_icon_name(f"media-playback-{icon}-symbolic", Gtk.IconSize.MENU))
            button.set_tooltip_text("Pause" if playing else "Play")
            self.playing = playing
        art_uri = metadata.get("mpris:artUrl", "")
        if art_uri != self.art_uri:
            self.art_uri = art_uri
            if art_uri:
                self.art.set_from_gicon(Gio.FileIcon.new(Gio.File.new_for_uri(art_uri)), Gtk.IconSize.DIALOG)
            else:
                self.art.set_from_icon_name("audio-x-generic", Gtk.IconSize.DIALOG)
        self.track_id = metadata.get("mpris:trackid")
        length = max(0, metadata.get("mpris:length", 0) // 1_000_000)
        pos = max(0, state.get("Position", 0) // 1_000_000)
        self.clock.set_text(f"{pos // 60}:{pos % 60:02d} / {length // 60}:{length % 60:02d}" if length else status or "—")
        self.seek.set_range(0, max(length, 1))
        self.seek.set_value(pos)
        self.seek.set_sensitive(bool(length and self.track_id and state.get("CanSeek")))
        key = (self.player, self.track_id, metadata.get("xesam:title"), artist, metadata.get("xesam:album"))
        if key != self.track_key:
            self.track_key = key
            if metadata.get("xesam:asText"):
                self.set_lyrics(metadata["xesam:asText"])
            elif artist and key[2]:
                self.find_lyrics()
            else:
                self.set_lyrics("Waiting for track information.")
        if self.times:
            from bisect import bisect_right
            current = bisect_right(self.times, pos) - 1
            if current != self.active_line:
                buf = self.lyrics.get_buffer()
                buf.remove_tag_by_name("current", *buf.get_bounds())
                self.active_line = current
                if current >= 0:
                    start = buf.get_iter_at_line(current)
                    end = start.copy()
                    end.forward_line()
                    buf.apply_tag_by_name("current", start, end)
                    self.lyrics.scroll_to_iter(start, 0.15, True, 0, 0.35)
        self.buttons["PlayPause"].set_sensitive(state.get("CanPause" if playing else "CanPlay", False))
        self.buttons["Previous"].set_sensitive(state.get("CanGoPrevious", False))
        self.buttons["Next"].set_sensitive(state.get("CanGoNext", False))

    def update(self):
        try:
            self.refresh()
        except GLib.Error as error:
            self.show_error(error)
        return GLib.SOURCE_CONTINUE

    def control(self, method):
        if self.player and self.action(
            self.bus.call_sync, self.player, MPRIS_PATH, MPRIS_PLAYER, method,
            None, None, Gio.DBusCallFlags.NONE, 1500, None,
        ):
            self.update()


class BackgroundAppsPopup(Popup):
    def __init__(self, app):
        super().__init__(app, "apps", 264)
        self.monitor = app.status_icons
        self.bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        self.menu = None
        self.pages = Gtk.Stack(hhomogeneous=False, vhomogeneous=False)
        self.rows = box(4)
        self.content.pack_start(self.pages, False, False, 0)
        overview = box()
        overview.add(heading("Background apps"))
        app_list = Gtk.ScrolledWindow()
        app_list.set_policy(Gtk.PolicyType.NEVER, Gtk.PolicyType.EXTERNAL)
        app_list.set_max_content_height(316)
        app_list.set_propagate_natural_height(True)
        app_list.add(self.rows)
        overview.add(app_list)
        self.pages.add_named(overview, "apps")
        detail = box(6)
        header = box(8, horizontal=True)
        self.back = Gtk.Button.new_from_icon_name("go-previous-symbolic", Gtk.IconSize.MENU)
        self.back.get_style_context().add_class("app-menu-back")
        self.back.set_tooltip_text("Back to previous page")
        self.back.connect("clicked", self.go_back)
        header.add(self.back)
        self.menu_title = heading("")
        self.menu_title.set_ellipsize(Pango.EllipsizeMode.END)
        header.pack_start(self.menu_title, True, True, 0)
        detail.add(header)
        detail.add(Gtk.Separator())
        self.scroll = Gtk.ScrolledWindow()
        # Keep vertical scrolling and focus tracking without drawing a scrollbar.
        self.scroll.set_policy(Gtk.PolicyType.NEVER, Gtk.PolicyType.EXTERNAL)
        self.scroll.set_max_content_height(316)
        self.scroll.set_propagate_natural_height(True)
        self.actions = box(0)
        self.actions.set_name("app-menu-actions")
        self.scroll.add(self.actions)
        detail.add(self.scroll)
        self.pages.add_named(detail, "menu")
        self.displayed = None
        self.refresh()
        timer = GLib.timeout_add_seconds(1, self.refresh)
        self.connect("destroy", lambda *_: GLib.source_remove(timer))

    def refresh(self):
        if self.menu:
            try:
                self.render_actions()
            except GLib.Error as error:
                self.show_apps()
                self.show_error(error)
            return True
        apps = sorted(self.tray_apps(), key=lambda item: (item[0].casefold(), item[1:3]))
        signature = [item[:-1] for item in apps]
        if self.displayed == signature:
            return True
        self.displayed = signature
        for child in self.rows.get_children():
            child.destroy()
        if not apps:
            self.rows.add(label("No background apps in the tray.", "muted"))
        for title, service, path, icon_name, menu, native in apps:
            button = Gtk.Button()
            button.get_style_context().add_class("choice")
            row = box(10, horizontal=True)
            image = Gtk.Image()
            if icon_name and os.path.isabs(icon_name):
                image.set_from_gicon(Gio.FileIcon.new(Gio.File.new_for_path(icon_name)), Gtk.IconSize.LARGE_TOOLBAR)
            else:
                image.set_from_icon_name(icon_name or "application-x-executable",
                                         Gtk.IconSize.LARGE_TOOLBAR)
            image.set_pixel_size(24)
            row.pack_start(image, False, False, 0)
            caption = label(title)
            caption.set_max_width_chars(27)
            caption.set_ellipsize(Pango.EllipsizeMode.END)
            row.pack_start(caption, True, True, 0)
            glyph = "view-more-symbolic" if menu else "go-next-symbolic"
            row.pack_end(Gtk.Image.new_from_icon_name(glyph, Gtk.IconSize.MENU), False, False, 0)
            button.add(row)
            button.connect("clicked", self.select_app, title, service, path, menu, native)
            self.rows.add(button)
        self.rows.show_all()
        return True

    def tray_apps(self):
        watcher = "org.kde.StatusNotifierWatcher"
        interface = "org.kde.StatusNotifierItem"
        # The XApp bridge mirrors StatusNotifierItems. Use the originals for
        # inline menus and the bridge for artwork; keep native XApp icons too.
        icons = self.monitor.list_icons()
        try:
            bridge = self.bus.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus",
                                        "org.freedesktop.DBus", "GetNameOwner",
                                        GLib.Variant("(s)", ("org.x.StatusNotifierWatcher",)),
                                        None, Gio.DBusCallFlags.NONE, 800, None).unpack()[0]
        except GLib.Error:
            bridge = None
        artwork = {}
        system_icons = {"nm-applet", "blueman", "blueman-applet", "mintreport", "process-monitor", "mintupdate.py"}
        for icon in icons:
            name = icon.props.name or ""
            if icon.get_name() == bridge:
                artwork[name.casefold()] = icon.props.icon_name
            elif name and icon.props.visible and name.casefold() not in system_icons:
                yield (icon.props.label or name, icon.get_name(), icon.get_object_path(),
                       icon.props.icon_name, "", icon)
        try:
            items = self.bus.call_sync(watcher, "/StatusNotifierWatcher", "org.freedesktop.DBus.Properties",
                                       "Get", GLib.Variant("(ss)", (watcher, "RegisteredStatusNotifierItems")),
                                       None, Gio.DBusCallFlags.NONE, 800, None).unpack()[0]
        except GLib.Error:
            return
        for item in items:
            service, _, suffix = item.partition("/")
            path = "/" + suffix if suffix else "/StatusNotifierItem"
            try:
                props = self.bus.call_sync(service, path, "org.freedesktop.DBus.Properties", "GetAll",
                                           GLib.Variant("(s)", (interface,)), None,
                                           Gio.DBusCallFlags.NO_AUTO_START, 800, None).get_child_value(0)
            except GLib.Error:
                continue
            def value(key):
                variant = props.lookup_value(key, None)
                return variant.get_string() if variant is not None else ""
            app_id = value("Id")
            if (value("Category") == "Hardware" or app_id.casefold() in system_icons
                    or value("Status") == "Passive"):
                continue
            title = value("Title") or re.sub(r"_status_icon_\d+$", "", app_id) or service
            image = artwork.get(service.casefold()) or artwork.get(app_id.casefold()) or value("IconName")
            if image and not os.path.isabs(image) and not Gtk.IconTheme.get_default().has_icon(image):
                image = app_id.lower()
            menu = value("Menu")
            yield title, service, path, image, menu if menu != "/NO_DBUSMENU" else "", None

    def select_app(self, _, title, service, path, menu_path, native):
        if menu_path and menu_path != "/":
            self.menu = (service, menu_path)
            self.history = []
            if not self.action(self.enter_menu, 0, title):
                self.show_apps()
            return
        x, y = self.get_position()
        if native is not None:
            args = (x, y, 1, Gtk.get_current_event_time(), Gtk.PositionType.TOP, None)
            done = self.action(native.call_button_press_sync, *args) and self.action(native.call_button_release_sync, *args)
        else:
            done = self.action(self.bus.call_sync, service, path, "org.kde.StatusNotifierItem", "Activate",
                               GLib.Variant("(ii)", (x, y)), None, Gio.DBusCallFlags.NO_AUTO_START, 1000, None)
        if done:
            self.destroy()

    def menu_call(self, method, args):
        return self.bus.call_sync(*self.menu, "com.canonical.dbusmenu", method, args, None,
                                  Gio.DBusCallFlags.NONE, 1200, None).unpack()

    def enter_menu(self, item_id, title):
        try:
            self.menu_call("AboutToShow", GLib.Variant("(i)", (item_id,)))
        except GLib.Error:
            pass  # Some exporters provide a static layout only.
        self.history.append((item_id, title))
        self.layout = None
        self.render_actions()
        self.pages.set_visible_child_name("menu")
        self.back.grab_focus()
        self.scroll.get_vadjustment().set_value(0)

    def render_actions(self):
        item_id, title = self.history[-1]
        fields = ["label", "type", "visible", "enabled", "children-display", "toggle-type", "toggle-state"]
        _, (_, _, items) = self.menu_call("GetLayout", GLib.Variant("(iias)", (item_id, 1, fields)))
        if self.layout == items:
            return
        self.layout = items
        self.menu_title.set_text(title)
        for child in self.actions.get_children():
            child.destroy()
        for ident, props, _ in items:
            if not props.get("visible", True):
                continue
            if props.get("type") == "separator":
                self.actions.add(Gtk.Separator())
                continue
            name = props.get("label", "").replace("__", "\0").replace("_", "").replace("\0", "_")
            if not name:
                continue
            submenu = props.get("children-display") == "submenu"
            button = Gtk.Button()
            row = box(6, horizontal=True)
            caption = label(name)
            caption.set_max_width_chars(30)
            caption.set_ellipsize(Pango.EllipsizeMode.END)
            row.pack_start(caption, True, True, 0)
            if submenu or props.get("toggle-state") == 1:
                icon = "go-next-symbolic" if submenu else "object-select-symbolic"
                row.pack_end(Gtk.Image.new_from_icon_name(icon, Gtk.IconSize.MENU), False, False, 0)
            button.add(row)
            button.get_accessible().set_name(name)
            button.set_tooltip_text(name)
            button.set_sensitive(props.get("enabled", True))
            if submenu:
                button.connect("clicked", lambda _, i=ident, n=name: self.action(self.enter_menu, i, n))
            else:
                button.connect("clicked", self.activate_item, ident)
            self.actions.add(button)
        self.actions.show_all()

    def activate_item(self, _, ident):
        args = GLib.Variant("(isvu)", (ident, "clicked", GLib.Variant("s", ""), Gtk.get_current_event_time()))
        if self.action(self.menu_call, "Event", args):
            self.destroy()

    def go_back(self, _):
        self.history.pop()
        if self.history:
            self.layout = None
            self.action(self.render_actions)
        else:
            self.show_apps()

    def show_apps(self):
        self.menu = None
        self.pages.set_visible_child_name("apps")
        self.refresh()


class SystemPopup(Popup):
    def __init__(self, app):
        super().__init__(app, "system", 344)
        self.content.pack_start(heading("System"), False, False, 0)
        details = card()
        self.content.pack_start(details, False, False, 0)
        loads = " / ".join(f"{value:.2f}" for value in os.getloadavg())
        details.pack_start(label(f"CPU load   {loads}"), False, False, 0)
        for name in Path("/sys/class/hwmon").glob("hwmon*/name"):
            try:
                if name.read_text().strip() == "k10temp":
                    temperature = int(name.with_name("temp1_input").read_text()) / 1000
                    details.pack_start(label(f"CPU temp   {temperature:.0f} °C"), False, False, 0)
                    break
            except (OSError, ValueError):
                continue
        memory = {}
        for line in Path("/proc/meminfo").read_text().splitlines():
            key, _, value = line.partition(":")
            if key in ("MemTotal", "MemAvailable"):
                memory[key] = int(value.split()[0]) * 1024
        total = memory["MemTotal"]
        self.add_meter(details, "Memory", total - memory["MemAvailable"], total)
        disk = shutil.disk_usage(Path.home())
        self.add_meter(details, "Home disk", disk.used, disk.total)
        task_manager = Gtk.Button(label="Open Task Manager")
        task_manager.get_style_context().add_class("footer")
        task_manager.connect("clicked", lambda *_: self.open_application("xfce4-taskmanager.desktop"))
        self.content.pack_start(task_manager, False, False, 0)

    @staticmethod
    def add_meter(parent, name, used, total):
        row = box(horizontal=True)
        row.pack_start(label(name), True, True, 0)
        size = 1024 ** 3
        row.pack_end(label(f"{used / size:.1f} / {total / size:.1f} GiB", "muted"), False, False, 0)
        parent.pack_start(row, False, False, 0)
        meter = Gtk.ProgressBar(fraction=used / total)
        meter.get_style_context().add_class("system-meter")
        parent.pack_start(meter, False, False, 0)


class SessionPopup(Popup):
    def __init__(self, app):
        super().__init__(app, "session", 330)
        self.content.pack_start(heading("Session"), False, False, 0)
        self.pages = Gtk.Stack(vhomogeneous=False)
        self.content.pack_start(self.pages, False, False, 0)
        menu = box(5)
        self.pages.add_named(menu, "menu")
        lock = choice("system-lock-screen-symbolic", "Lock screen", "Keep your session running", False)
        lock.connect("clicked", lambda *_: self.launch_command("xflock4"))
        menu.pack_start(lock, False, False, 0)

        for icon, title, detail, option in (
            ("system-suspend-symbolic", "Suspend", "Sleep and resume later", "--suspend"),
            ("system-log-out-symbolic", "Log out", "End your Xfce session", "--logout"),
            ("system-reboot-symbolic", "Restart", "Reboot this computer", "--reboot"),
            ("system-shutdown-symbolic", "Shut down", "Turn off this computer", "--halt"),
        ):
            row = choice(icon, title, detail, False)
            row.connect(
                "clicked", lambda _row, title=title, option=option: self.ask_confirmation(title, option),
            )
            menu.pack_start(row, False, False, 0)

        confirmation = box()
        self.prompt = label("")
        self.prompt.set_line_wrap(True)
        confirmation.pack_start(self.prompt, False, False, 0)
        actions = box(horizontal=True)
        self.cancel = Gtk.Button(label="Cancel")
        self.cancel.get_style_context().add_class("footer")
        self.cancel.connect("clicked", self.show_menu)
        actions.pack_start(self.cancel, True, True, 0)
        self.confirm = Gtk.Button()
        self.confirm.get_style_context().add_class("footer")
        self.confirm.get_style_context().add_class("power-confirm")
        self.confirm.connect("clicked", self.run_confirmed_action)
        actions.pack_start(self.confirm, True, True, 0)
        confirmation.pack_start(actions, False, False, 0)
        self.pages.add_named(confirmation, "confirm")
        self.pages.set_visible_child_name("menu")
        self.pending_option = None

    def ask_confirmation(self, title, option):
        self.pending_option = option
        self.prompt.set_text(f"{title} now?")
        self.confirm.set_label(title)
        self.pages.set_visible_child_name("confirm")
        self.cancel.grab_focus()

    def run_confirmed_action(self, _button):
        if self.pending_option is not None:
            self.launch_command("xfce4-session-logout", self.pending_option)

    def show_menu(self, *_):
        self.pending_option = None
        self.pages.set_visible_child_name("menu")

    def close_on_escape(self, window, event):
        if event.keyval == Gdk.KEY_Escape and self.pages.get_visible_child_name() == "confirm":
            self.show_menu()
            return True
        return super().close_on_escape(window, event)


APP_ID = "org.xfce.PanelPopups"
POPUPS = {
    "apps": BackgroundAppsPopup,
    "audio": AudioPopup,
    "battery": BatteryPopup,
    "calendar": CalendarPopup,
    "wifi": WifiPopup,
    "bluetooth": BluetoothPopup,
    "media": MediaPopup,
    "system": SystemPopup,
    "session": SessionPopup,
}


class Application(Gtk.Application):
    def __init__(self):
        super().__init__(application_id=APP_ID, flags=Gio.ApplicationFlags.IS_SERVICE)

    def do_startup(self):
        Gtk.Application.do_startup(self)
        self.status_icons = XApp.StatusIconMonitor.new()
        provider = Gtk.CssProvider()
        provider.load_from_path(str(Path(__file__).with_name("popups.css")))
        Gtk.StyleContext.add_provider_for_screen(
            Gdk.Screen.get_default(), provider, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION,
        )
        for mode in POPUPS:
            action = Gio.SimpleAction.new(mode, None)
            action.connect("activate", self.show_popup)
            self.add_action(action)
        for key in ("up", "down", "mute", "mic-mute"):
            action = Gio.SimpleAction.new(f"audio-{key}", None)
            action.connect("activate", self.handle_audio_key, key)
            self.add_action(action)
        self.hold()

    def handle_audio_key(self, _action, _parameter, key):
        try:
            audio_key(key)
        except (OSError, subprocess.SubprocessError, json.JSONDecodeError) as error:
            print(f"Audio key {key}: {error}", file=sys.stderr)

    def show_popup(self, action, _parameter):
        mode = action.get_name()
        if previous := self.get_active_window():
            previous.destroy()
            if previous.mode == mode:
                return
        window = POPUPS[mode](self)
        window.content.show_all()
        window.place()
        window.present()


def audio_key(key):
    if key in ("mute", "mic-mute"):
        kind = "sink" if key == "mute" else "source"
        pulse(f"set-{kind}-mute", f"@DEFAULT_{kind.upper()}@", "toggle")
        return
    current = pulse("get-default-sink")
    devices = json.loads(pulse("--format=json", "list", "sinks"))
    device = next((device for device in devices if device["name"] == current), None)
    if device:
        volume = volume_of(device)
        if key == "up":
            volume = min(max(100, volume), volume + 5)
        else:
            volume = max(0, volume - 5)
        pulse("set-sink-volume", current, f"{volume}%")


if __name__ == "__main__":
    mode = sys.argv[1]
    if mode == "audio-key":
        audio_key(sys.argv[2])
    elif mode == "serve":
        sys.exit(Application().run([sys.argv[0]]))
    elif mode in POPUPS:
        os.execl("/usr/bin/gapplication", "gapplication", "action", APP_ID, mode)
    else:
        sys.exit(f"Unknown panel popup: {mode}")
