// Port of islands.py: refresh Xfce panel indicators and keep adjacent islands aligned.
// psutil -> /proc + /sys reads; Xfconf/Wnck -> native C APIs; pactl watch -> Gio.Subprocess.
#include "common.hpp"
#include <glib-unix.h>
#include <gdk/gdk.h>
#include <libwnck/libwnck.h>
#include <xfconf/xfconf.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <csignal>
#include <algorithm>
#include <fstream>
#include <map>
#include <sstream>

static std::string home_path(const char *suffix) { return std::string(g_get_home_dir()) + suffix; }
static const std::string STATS_LAUNCHER = home_path("/.config/xfce4/panel/launcher-36/panel-system.desktop");
static const std::string BATTERY_LAUNCHER = home_path("/.config/xfce4/panel/launcher-32/panel-battery.desktop");
static const std::string AUDIO_LAUNCHER = home_path("/.config/xfce4/panel/launcher-33/panel-audio.desktop");
static const std::string BLUETOOTH_LAUNCHER = home_path("/.config/xfce4/panel/launcher-35/panel-bluetooth.desktop");

static const char *ICON_CPU = "\xEF\x8B\x9B";       // U+F2DB
static const char *ICON_MEMORY = "\xEF\x82\xAE";    // U+F0AE
static const char *ICON_GPU = "\xEF\x84\x9B";       // U+F11B
static const char *ICON_TEMP = "\xEF\x8B\x89";      // U+F2C9
static const char *ICON_DISK = "\xEF\x82\xA0";      // U+F0A0

static XfconfChannel *channel() {
    static XfconfChannel *ch = xfconf_channel_get("xfce4-panel");
    return ch;
}
static void set_prop_string(const std::string &key, const std::string &value) {
    if (!xfconf_channel_has_property(channel(), key.c_str()) || !channel()) return;
    gchar *cur = xfconf_channel_get_string(channel(), key.c_str(), nullptr);
    bool same = cur && value == cur;
    g_free(cur);
    if (!same) xfconf_channel_set_string(channel(), key.c_str(), value.c_str());
}
static void set_prop_bool(const std::string &key, bool value) {
    if (!channel() || !xfconf_channel_has_property(channel(), key.c_str())) return;
    if (xfconf_channel_get_bool(channel(), key.c_str(), !value) != value)
        xfconf_channel_set_bool(channel(), key.c_str(), value);
}
static void set_prop_double(const std::string &key, double value) {
    if (!channel() || !xfconf_channel_has_property(channel(), key.c_str())) return;
    if (xfconf_channel_get_double(channel(), key.c_str(), -1) != value)
        xfconf_channel_set_double(channel(), key.c_str(), value);
}
static void panel_string(int p, const char *k, const std::string &v) {
    set_prop_string(g_strdup_printf("/panels/panel-%d/%s", p, k), v);
}
static void panel_double(int p, const char *k, double v) {
    set_prop_double(g_strdup_printf("/panels/panel-%d/%s", p, k), v);
}
static void place_top(int x, int y, int width) {
    int center = x + width / 2;
    int clock_x, clock_anchor, media_x; const char *clock_format;
    if (width < 1150) {
        clock_x = std::max(center, x + 496); clock_anchor = 11; media_x = clock_x - 78;
        clock_format = "%I:%M %p";
    } else {
        clock_x = center; clock_anchor = 9; media_x = center - 137;
        clock_format = "%a %d %b   %I:%M %p";
    }
    panel_string(1, "position", g_strdup_printf("p=6;x=%d;y=%d", x, y));
    panel_string(4, "position", g_strdup_printf("p=11;x=%d;y=%d", x + 137, y));
    panel_string(6, "position", g_strdup_printf("p=11;x=%d;y=%d", media_x, y));
    panel_string(3, "position", g_strdup_printf("p=%d;x=%d;y=%d", clock_anchor, clock_x, y));
    set_prop_string("/plugins/plugin-13/digital-time-format", clock_format);
    panel_string(5, "position", g_strdup_printf("p=11;x=%d;y=%d", x + width - 180, y));
    panel_string(7, "position", g_strdup_printf("p=2;x=%d;y=%d", x + width - 1, y));
}
struct PanelGeom { int right, x, width; };
static void align_panel_groups(GdkMonitor *monitor) {
    if (!monitor) return;
    GdkRectangle area; gdk_monitor_get_geometry(monitor, &area);
    int right = area.x + area.width;
    WnckScreen *screen = wnck_screen_get_default();
    if (!screen) return;
    std::vector<PanelGeom> panels;
    GList *wins = wnck_screen_get_windows(screen);
    for (GList *l = wins; l; l = l->next) {
        WnckWindow *w = WNCK_WINDOW(l->data);
        const char *name = wnck_window_get_class_group_name(w);
        if (!name || strcmp(name, "Xfce4-panel") != 0) continue;
        if (wnck_window_get_window_type(w) != WNCK_WINDOW_DOCK) continue;
        int x, y, width, height;
        wnck_window_get_geometry(w, &x, &y, &width, &height);
        if (y == area.y && x >= area.x && x < right) panels.push_back({x + width, x, width});
    }
    if (panels.size() < 2) return;
    std::sort(panels.begin(), panels.end(), [](const PanelGeom &a, const PanelGeom &b) { return a.right < b.right; });
    if (area.width >= 1280 && panels.size() == 8) {
        auto set_left = [&](int panel, const PanelGeom &g, int target) {
            if (g.x != target)
                panel_string(panel, "position", g_strdup_printf("p=11;x=%d;y=%d", target + g.width / 2, area.y));
        };
        auto launcher = panels[0], workspace = panels[1], stats = panels[2], media = panels[3], clock = panels[4], apps = panels[5];
        (void)launcher;
        int workspace_left = launcher.right - 8;
        set_left(4, workspace, workspace_left);
        set_left(8, stats, workspace_left + workspace.width - 8);
        set_left(6, media, clock.x - media.width + 8);
        set_left(10, apps, clock.right - 8);
    }
    auto status = panels[panels.size() - 2], power = panels.back();
    if (power.right != right || status.right < power.x - 100) return;
    int target_right = power.x + 8;
    if (status.right != target_right) {
        int center = target_right - (status.width + 1) / 2;
        panel_string(5, "position", g_strdup_printf("p=11;x=%d;y=%d", center, area.y));
    }
}
static bool update_desktop_entry(const std::string &path, const std::map<std::string,std::string> &values) {
    std::string current;
    if (!read_file(path, current)) return false;
    std::string updated; updated.reserve(current.size());
    std::istringstream iss(current); std::string line;
    while (std::getline(iss, line)) {
        size_t eq = line.find('=');
        auto it = eq == std::string::npos ? values.end() : values.find(line.substr(0, eq));
        if (it != values.end()) updated += it->first + "=" + it->second + "\n";
        else updated += line + "\n";
    }
    // python splitlines(keepends=True) preserves no-trailing-newline edge; files here end with \n
    if (updated == current) return true;
    std::string tmp = path + ".new";
    std::ofstream out(tmp, std::ios::trunc);
    if (!out) return false;
    out << updated; out.close();
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}
// --- metrics (psutil replacements) ---
struct CpuTimes { unsigned long long user=0,nice=0,system=0,idle=0,iowait=0,irq=0,softirq=0,steal=0; };
static bool read_cpu(CpuTimes &t) {
    std::string s; if (!read_file("/proc/stat", s)) return false;
    std::istringstream iss(s); std::string line;
    while (std::getline(iss, line)) {
        if (line.rfind("cpu ", 0) == 0) {
            std::istringstream ls(line.substr(4));
            ls >> t.user >> t.nice >> t.system >> t.idle >> t.iowait >> t.irq >> t.softirq >> t.steal;
            return true;
        }
    }
    return false;
}
static CpuTimes last_cpu{}; static bool have_last_cpu = false;
static double cpu_percent() {
    CpuTimes cur; if (!read_cpu(cur)) return 0;
    if (!have_last_cpu) { last_cpu = cur; have_last_cpu = true; return 0; }
    auto total = [](const CpuTimes &t) { return (long double)(t.user+t.nice+t.system+t.idle+t.iowait+t.irq+t.softirq+t.steal); };
    auto idle_all = [](const CpuTimes &t) { return (long double)(t.idle + t.iowait); };
    long double dt = total(cur) - total(last_cpu);
    long double di = idle_all(cur) - idle_all(last_cpu);
    last_cpu = cur;
    if (dt <= 0) return 0;
    return (double)(100.0L * (dt - di) / dt);
}
static bool mem_info(long long &total, long long &avail) {
    std::string s; if (!read_file("/proc/meminfo", s)) return false;
    total = avail = 0;
    std::istringstream iss(s); std::string line;
    while (std::getline(iss, line)) {
        long long v = 0; char key[64] = {0};
        if (sscanf(line.c_str(), "%63[^:]: %lld", key, &v) == 2) {
            if (strcmp(key, "MemTotal") == 0) total = v * 1024;
            else if (strcmp(key, "MemAvailable") == 0) avail = v * 1024;
        }
    }
    return total > 0;
}
static bool mem_percent(double &out) {
    long long t, a; if (!mem_info(t, a)) return false;
    out = 100.0 * (double)(t - a) / (double)t; return true;
}
static bool disk_percent(const char *path, double &out) {
    struct statvfs vfs; if (statvfs(path, &vfs) != 0) return false;
    long long total = (long long)vfs.f_blocks * vfs.f_frsize;
    long long free_ = (long long)vfs.f_bavail * vfs.f_frsize;
    if (total <= 0) return false;
    out = 100.0 * (double)(total - free_) / (double)total; return true;
}
static bool temp_for(const char *want, double &out) {
    GDir *dir = g_dir_open("/sys/class/hwmon", 0, nullptr);
    if (!dir) return false;
    bool found = false; const gchar *entry;
    while (!found && (entry = g_dir_read_name(dir)) != nullptr) {
        std::string base = std::string("/sys/class/hwmon/") + entry;
        std::string name; if (!read_file(base + "/name", name)) continue;
        if (trim(name) == want) {
            std::string t;
            if (read_file(base + "/temp1_input", t)) { out = atof(t.c_str()) / 1000.0; found = true; }
        }
    }
    g_dir_close(dir);
    return found;
}
static bool net_counters(unsigned long long &recv, unsigned long long &sent) {
    std::string s; if (!read_file("/proc/net/dev", s)) return false;
    recv = sent = 0;
    std::istringstream iss(s); std::string line;
    while (std::getline(iss, line)) {
        size_t colon = line.find(':'); if (colon == std::string::npos) continue;
        std::istringstream ls(line.substr(colon + 1));
        unsigned long long f[16] = {0}; int n = 0;
        unsigned long long v; while (n < 16 && ls >> v) f[n++] = v;
        if (n >= 9) { recv += f[0]; sent += f[8]; }
    }
    return true;
}
static unsigned long long last_recv = 0, last_sent = 0; static gint64 last_net_t = 0;
static std::pair<double,double> network_rate() {
    unsigned long long r, s; if (!net_counters(r, s)) return {0,0};
    gint64 now = g_get_monotonic_time();
    double dr = 0, ds = 0;
    if (last_net_t) {
        double elapsed = std::max((now - last_net_t) / 1e6, 0.001);
        dr = r >= last_recv ? (r - last_recv) / elapsed : 0;
        ds = s >= last_sent ? (s - last_sent) / elapsed : 0;
    }
    last_recv = r; last_sent = s; last_net_t = now;
    return {dr, ds};
}
static std::string compact_rate(double bps) {
    char buf[32];
    if (bps >= 1e6) g_snprintf(buf, sizeof(buf), "%.1fM", bps / 1e6);
    else if (bps >= 1e4) g_snprintf(buf, sizeof(buf), "%.0fK", bps / 1e3);
    else g_snprintf(buf, sizeof(buf), "%.1fK", bps / 1e3);
    return buf;
}
static int gpu_usage() {
    GDir *dir = g_dir_open("/sys/class/drm", 0, nullptr);
    if (!dir) return -1;
    int result = -1; const gchar *entry;
    while (result < 0 && (entry = g_dir_read_name(dir)) != nullptr) {
        if (g_str_has_prefix(entry, "card") && strchr(entry, '-') == nullptr) {
            std::string txt;
            if (read_file(std::string("/sys/class/drm/") + entry + "/device/gpu_busy_percent", txt)) {
                int v = atoi(txt.c_str());
                if (v >= 0 && v <= 100) result = v;
            }
        }
    }
    g_dir_close(dir);
    return result;
}
// Battery glyph codepoints (same tables as python)
static const char32_t *glyph_for(int level, bool charging) {
    static const std::map<int,const char32_t*> normal = {
        {0,U"\U000F008E"},{10,U"\U000F007A"},{20,U"\U000F007B"},{30,U"\U000F007C"},{40,U"\U000F007D"},
        {50,U"\U000F007E"},{60,U"\U000F007F"},{70,U"\U000F0080"},{80,U"\U000F0081"},{90,U"\U000F0082"},{100,U"\U000F0079"}};
    static const std::map<int,const char32_t*> charging_map = {
        {0,U"\U000F089F"},{10,U"\U000F089C"},{20,U"\U000F0086"},{30,U"\U000F0087"},{40,U"\U000F0088"},
        {50,U"\U000F089D"},{60,U"\U000F0089"},{70,U"\U000F089E"},{80,U"\U000F008A"},{90,U"\U000F008B"},{100,U"\U000F0085"}};
    auto &m = charging ? charging_map : normal;
    auto it = m.find(level);
    return it == m.end() ? U"" : it->second;
}
static std::string to_utf8_str(const char32_t *s) {
    gchar *u = g_ucs4_to_utf8((const gunichar*)s, -1, nullptr, nullptr, nullptr);
    if (!u) return "";
    std::string out = u; g_free(u); return out;
}
static std::string glyph_of(gunichar c) {
    gunichar one[2] = {c, 0};
    return to_utf8_str((const char32_t*)one);
}
static bool battery_status_charging(bool &known, bool &charging) {
    GDir *dir = g_dir_open("/sys/class/power_supply", 0, nullptr);
    known = false; charging = false;
    if (!dir) return false;
    const gchar *entry;
    while ((entry = g_dir_read_name(dir)) != nullptr) {
        if (!g_str_has_prefix(entry, "BAT")) continue;
        std::string txt;
        if (read_file(std::string("/sys/class/power_supply/") + entry + "/status", txt)) {
            std::string low = trim(txt);
            for (char &c : low) c = g_ascii_tolower(c);
            known = true; charging = low == "charging"; break;
        }
    }
    g_dir_close(dir);
    return true;
}
static bool battery_capacity(int &percent, bool &plugged) {
    GDir *dir = g_dir_open("/sys/class/power_supply", 0, nullptr);
    if (!dir) return false;
    percent = -1; plugged = false; bool found = false;
    const gchar *entry;
    while ((entry = g_dir_read_name(dir)) != nullptr) {
        std::string base = std::string("/sys/class/power_supply/") + entry;
        std::string txt;
        if (g_str_has_prefix(entry, "BAT") && read_file(base + "/capacity", txt)) {
            percent = atoi(txt.c_str()); found = true;
        }
        if ((g_str_has_prefix(entry, "AC") || g_str_has_prefix(entry, "ADP")) && read_file(base + "/online", txt)) {
            plugged = trim(txt) == "1";
        }
    }
    g_dir_close(dir);
    return found && percent >= 0;
}
static void update_battery_launcher() {
    int percent = -1; bool plugged = false;
    std::string name, icon;
    if (!battery_capacity(percent, plugged)) {
        name = "\xE2\x80\x94"; icon = "battery-missing-symbolic";
    } else {
        percent = CLAMP(percent, 0, 100);
        int level = percent == 100 ? 100 : percent == 0 ? 0 : CLAMP(((percent + 5) / 10) * 10, 10, 90);
        bool known = false, status_charging = false;
        battery_status_charging(known, status_charging);
        bool charging = known ? status_charging : (plugged && percent < 100);
        std::string glyph = to_utf8_str(glyph_for(level, charging));
        name = glyph + " " + std::to_string(percent) + "%";
        if (charging && percent < 100) name += " CHG";
        if (level == 100) icon = charging ? "battery-level-100-charged-symbolic" : "battery-level-100-symbolic";
        else icon = "battery-level-" + std::to_string(level) + (charging ? "-charging" : "") + "-symbolic";
    }
    update_desktop_entry(BATTERY_LAUNCHER, {{"Name", name}, {"Icon", icon}});
}
static std::string update_audio_launcher() {
    std::string err, defname, text;
    pulse_cmd({"get-default-sink"}, defname, err);
    std::string sink_name;
    if (pulse_cmd({"--format=json", "list", "sinks"}, text, err)) {
        if (JsonNode *root = parse_json(text)) {
            JsonArray *sinks = json_node_get_array(root);
            for (guint i = 0; sinks && i < json_array_get_length(sinks); i++) {
                JsonObject *s = json_array_get_object_element(sinks, i);
                const char *nm = json_object_get_string_member(s, "name");
                if (nm && defname == nm) {
                    sink_name = nm;
                    std::string name; const char *icon;
                    if (json_object_get_boolean_member(s, "mute")) { name = glyph_of(0xF0581) + " Muted"; icon = "audio-volume-muted-symbolic"; }
                    else { name = glyph_of(0xF057E) + " " + std::to_string(volume_of(s)) + "%"; icon = "audio-volume-high-symbolic"; }
                    update_desktop_entry(AUDIO_LAUNCHER, {{"Name", name}, {"Icon", icon}});
                    break;
                }
            }
            json_node_free(root);
        }
    }
    if (sink_name.empty())
        update_desktop_entry(AUDIO_LAUNCHER, {{"Name", "\xE2\x80\x94"}, {"Icon", "audio-volume-high-symbolic"}});
    return sink_name;
}
// --- Bluetooth connected device (BlueZ via GIO) ---
static const char *BLUEZ = "org.bluez";
static const char *BT_DEVICE_IFACE = "org.bluez.Device1";
static std::string clean_alias(const std::string &in) {
    std::string joined;
    std::istringstream iss(in); std::string w;
    while (iss >> w) { if (!joined.empty()) joined += " "; joined += w; }
    std::string out;
    const char *p = joined.c_str();
    while (*p) {
        gunichar uc = g_utf8_get_char(p);
        if (g_unichar_isprint(uc)) out.append(p, g_utf8_next_char(p) - p);
        p = g_utf8_next_char(p);
    }
    return out;
}
static std::string truncate_chars(const std::string &s, long max_chars) {
    long len = g_utf8_strlen(s.c_str(), -1);
    if (len <= max_chars) return s;
    gchar *part = g_utf8_substring(s.c_str(), 0, max_chars - 1);
    std::string out = trim(part ? part : ""); g_free(part);
    return out + "\xE2\x80\xA6";
}
struct BtPick { bool active_audio; std::string name; bool has_battery; long battery; };
static bool connected_bluetooth_device(GDBusConnection *bus, const std::string &default_sink,
                                       long max_chars, std::string &result) {
    std::string err;
    GVariant *res = dbus_call_sync(bus, BLUEZ, "/", "org.freedesktop.DBus.ObjectManager",
                                   "GetManagedObjects", nullptr, 500, err);
    if (!res) return false;
    GVariant *objects = g_variant_get_child_value(res, 0); g_variant_unref(res);
    std::vector<BtPick> picks;
    GVariantIter it; const gchar *path; GVariant *ifaces;
    g_variant_iter_init(&it, objects);
    while (g_variant_iter_next(&it, "{&o@a{sa{sv}}}", &path, &ifaces)) {
        GVariant *dev = dict_lookup(ifaces, BT_DEVICE_IFACE);
        if (dev) {
            if (dict_bool(dev, "Connected")) {
                std::string alias = dict_string(dev, "Alias");
                if (alias.empty()) alias = dict_string(dev, "Name");
                alias = clean_alias(alias);
                if (!alias.empty()) {
                    std::string address = dict_string(dev, "Address");
                    std::string addr_us = address;
                    for (char &c : addr_us) if (c == ':') c = '_';
                    bool active_audio = !addr_us.empty() &&
                        default_sink.rfind("bluez_output." + addr_us + ".", 0) == 0;
                    bool has_batt = false; long batt = 0;
                    GVariant *batt_iface = dict_lookup(ifaces, "org.bluez.Battery1");
                    if (batt_iface) {
                        GVariant *pv = dict_lookup(batt_iface, "Percentage");
                        if (pv) { batt = dict_int(batt_iface, "Percentage", 0); has_batt = true; g_variant_unref(pv); }
                        g_variant_unref(batt_iface);
                    }
                    picks.push_back({active_audio, alias, has_batt, batt});
                }
            }
            g_variant_unref(dev);
        }
        g_variant_unref(ifaces);
    }
    g_variant_unref(objects);
    if (picks.empty()) return false;
    auto best = *std::min_element(picks.begin(), picks.end(), [](const BtPick &a, const BtPick &b) {
        if (a.active_audio != b.active_audio) return a.active_audio > b.active_audio;
        return a.name < b.name;
    });
    std::string name = (long)best.name.size() > 0 && g_utf8_strlen(best.name.c_str(), -1) > max_chars
        ? truncate_chars(best.name, max_chars) : best.name;
    result = best.has_battery ? name + " " + std::to_string(best.battery) + "%" : name;
    return true;
}
static void update_bluetooth_launcher(GDBusConnection *bus, const std::string &default_sink, long max_chars) {
    std::string name;
    bool have = connected_bluetooth_device(bus, default_sink, max_chars, name);
    update_desktop_entry(BLUETOOTH_LAUNCHER, {{"Name", have ? name : std::string("Bluetooth")}});
    set_prop_bool("/plugins/plugin-35/show-label", have);
}
static void update_launcher(int x, int y, int screen_width) {
    double cpu = cpu_percent();
    double ram = 0; mem_percent(ram);
    std::vector<std::string> values;
    char buf[64];
    g_snprintf(buf, sizeof(buf), "%0.0f%%", cpu); values.push_back(std::string(ICON_CPU) + " " + buf);
    double temp = 0;
    if (temp_for("k10temp", temp) || temp_for("amdgpu", temp)) {
        g_snprintf(buf, sizeof(buf), "%0.0f\xC2\xB0", temp);
        values.push_back(std::string(ICON_TEMP) + " " + buf);
    }
    g_snprintf(buf, sizeof(buf), "%0.0f%%", ram); values.push_back(std::string(ICON_MEMORY) + " " + buf);
    int gpu = gpu_usage();
    if (gpu >= 0) values.push_back(std::string(ICON_GPU) + " " + std::to_string(gpu) + "%");
    double disk = 0;
    if (disk_percent(g_get_home_dir(), disk)) {
        g_snprintf(buf, sizeof(buf), "%0.0f%%", disk);
        values.push_back(std::string(ICON_DISK) + " " + buf);
    }
    auto [recv, sent] = network_rate();
    values.push_back("\xE2\x86\x93" + compact_rate(recv));
    values.push_back("\xE2\x86\x91" + compact_rate(sent));
    std::string name;
    for (size_t i = 0; i < values.size(); i++) { if (i) name += "   "; name += values[i]; }
    update_desktop_entry(STATS_LAUNCHER, {{"Name", name}});
    long stats_width = std::max(250L, std::min((long)(screen_width * 0.28), (long)g_utf8_strlen(name.c_str(), -1) * 7 + 38));
    panel_double(8, "length", 100.0 * stats_width / screen_width);
    if (screen_width < 1280)
        panel_string(8, "position", g_strdup_printf("p=11;x=%d;y=%d", x + 211 + (int)(stats_width / 2), y));
}

// --- Main-loop state ---
struct IslandsApp {
    GdkDisplay *display = nullptr; WnckScreen *screen = nullptr;
    GDBusConnection *system_bus = nullptr;
    std::string default_sink;
    int last_x = 0, last_y = 0, last_w = 0, last_h = -1;
    guint alignment_timer = 0, audio_timer = 0, bluetooth_timer = 0;
    GCancellable *audio_cancel = nullptr; GSubprocess *audio_sub = nullptr;
    GMainLoop *loop = nullptr;
};
static IslandsApp *g_app = nullptr;
static bool have_geometry(IslandsApp *a) { return a->last_h >= 0; }
static void schedule_align();
static void schedule_bluetooth();
static gboolean refresh_alignment_cb(gpointer) {
    IslandsApp *a = g_app; a->alignment_timer = 0;
    GdkMonitor *m = gdk_display_get_primary_monitor(a->display);
    if (!m) m = gdk_display_get_monitor(a->display, 0);
    align_panel_groups(m);
    return G_SOURCE_REMOVE;
}
static void schedule_align() {
    if (!g_app->alignment_timer) g_app->alignment_timer = g_timeout_add(40, refresh_alignment_cb, nullptr);
}
static gboolean refresh_bluetooth_cb(gpointer) {
    IslandsApp *a = g_app; a->bluetooth_timer = 0;
    int width = have_geometry(a) ? a->last_w : 1920;
    std::string e;
    (void)e;
    update_bluetooth_launcher(a->system_bus, a->default_sink, width < 1000 ? 12 : 20);
    return G_SOURCE_REMOVE;
}
static void schedule_bluetooth() {
    if (!g_app->bluetooth_timer) g_app->bluetooth_timer = g_timeout_add(40, refresh_bluetooth_cb, nullptr);
}
static gboolean refresh_audio_cb(gpointer) {
    IslandsApp *a = g_app; a->audio_timer = 0;
    std::string sink = update_audio_launcher();
    if (sink != a->default_sink) { a->default_sink = sink; schedule_bluetooth(); }
    return G_SOURCE_REMOVE;
}
static void schedule_audio() {
    if (!g_app->audio_timer) g_app->audio_timer = g_timeout_add(40, refresh_audio_cb, nullptr);
}
static gboolean islands_refresh(gpointer) {
    IslandsApp *a = g_app;
    GdkMonitor *m = gdk_display_get_primary_monitor(a->display);
    if (!m) m = gdk_display_get_monitor(a->display, 0);
    if (!m) return G_SOURCE_CONTINUE;
    GdkRectangle area; gdk_monitor_get_geometry(m, &area);
    std::string apps_position = area.width >= 1280
        ? g_strdup_printf("p=11;x=%d;y=%d", area.x + area.width / 2 + 130, area.y)
        : g_strdup_printf("p=12;x=%d;y=%d", area.x + 38, area.y + area.height - 1);
    bool changed = !have_geometry(a) || a->last_x != area.x || a->last_y != area.y ||
                   a->last_w != area.width || a->last_h != area.height;
    if (changed) {
        panel_string(10, "position", apps_position);
        place_top(area.x, area.y, area.width);
        a->last_x = area.x; a->last_y = area.y; a->last_w = area.width; a->last_h = area.height;
        schedule_align(); schedule_bluetooth();
    }
    update_launcher(area.x, area.y, area.width);
    update_battery_launcher();
    return G_SOURCE_CONTINUE;
}
// --- pactl subscribe watcher ---
static void audio_sub_start();
static void audio_line_ready(GObject *, GAsyncResult *res, gpointer);
struct AudioWatch { GDataInputStream *stream; };
static gboolean audio_restart(gpointer) { audio_sub_start(); return G_SOURCE_REMOVE; }
static void audio_line_ready(GObject *source, GAsyncResult *res, gpointer) {
    IslandsApp *a = g_app;
    GDataInputStream *stream = G_DATA_INPUT_STREAM(source);
    GError *error = nullptr;
    gchar *line = g_data_input_stream_read_line_finish(stream, res, nullptr, &error);
    if (g_cancellable_is_cancelled(a->audio_cancel)) { g_free(line); return; }
    if (!line) {
        if (error) g_error_free(error);
        if (a->audio_sub) { g_subprocess_force_exit(a->audio_sub); a->audio_sub = nullptr; }
        g_timeout_add_seconds(3, audio_restart, nullptr);
        return;
    }
    static GRegex *re = g_regex_new(" on (sink|server)( |$)", (GRegexCompileFlags)0, (GRegexMatchFlags)0, nullptr);
    if (g_regex_match(re, line, (GRegexMatchFlags)0, nullptr)) schedule_audio();
    g_free(line);
    if (a->audio_sub)
        g_data_input_stream_read_line_async(stream, G_PRIORITY_DEFAULT, a->audio_cancel, audio_line_ready, nullptr);
}
static void audio_sub_start() {
    IslandsApp *a = g_app;
    GSubprocessLauncher *launcher = g_subprocess_launcher_new(
        (GSubprocessFlags)(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE));
    g_subprocess_launcher_setenv(launcher, "LC_ALL", "C", TRUE);
    const gchar *argv[] = {"pactl", "subscribe", nullptr};
    GError *error = nullptr;
    a->audio_sub = g_subprocess_launcher_spawnv(launcher, argv, &error);
    g_object_unref(launcher);
    if (!a->audio_sub) {
        if (error) g_error_free(error);
        g_timeout_add_seconds(3, [](gpointer) { audio_sub_start(); return G_SOURCE_REMOVE; }, nullptr);
    } else {
        GInputStream *in = g_subprocess_get_stdout_pipe(a->audio_sub);
        GDataInputStream *stream = g_data_input_stream_new(in);
        g_data_input_stream_read_line_async(stream, G_PRIORITY_DEFAULT, a->audio_cancel, audio_line_ready, nullptr);
    }
    schedule_audio();
}
// --- Wnck watcher ---
static void watch_panel_window(WnckWindow *window) {
    const char *name = wnck_window_get_class_group_name(window);
    if (name && strcmp(name, "Xfce4-panel") == 0) {
        g_signal_connect(window, "geometry-changed",
            G_CALLBACK(+[](WnckWindow *, gint, gint, gint, gint, gpointer) { schedule_align(); }), nullptr);
        schedule_align();
    }
}
static void on_window_opened(WnckScreen *, WnckWindow *window, gpointer) { watch_panel_window(window); }
// --- Bluetooth watcher ---
static void bt_changed(GDBusConnection *, const gchar *, const gchar *, const gchar *,
                       const gchar *, GVariant *, gpointer) { schedule_bluetooth(); }
static void bt_name_changed(GDBusConnection *, ...) { schedule_bluetooth(); }
static void watch_bluetooth() {
    IslandsApp *a = g_app;
    g_bus_watch_name_on_connection(a->system_bus, BLUEZ, G_BUS_NAME_WATCHER_FLAGS_NONE,
        [](GDBusConnection *, const gchar *, const gchar *, gpointer) { schedule_bluetooth(); },
        [](GDBusConnection *, const gchar *, gpointer) { schedule_bluetooth(); }, nullptr, nullptr);
    g_dbus_connection_signal_subscribe(a->system_bus, BLUEZ, "org.freedesktop.DBus.ObjectManager",
        nullptr, nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, bt_changed, nullptr, nullptr);
    for (const char *iface : {BT_DEVICE_IFACE, "org.bluez.Battery1"}) {
        g_dbus_connection_signal_subscribe(a->system_bus, BLUEZ, "org.freedesktop.DBus.Properties",
            "PropertiesChanged", nullptr, iface, G_DBUS_SIGNAL_FLAGS_NONE, bt_changed, nullptr, nullptr);
    }
}
static gboolean quit_loop(gpointer) { g_main_loop_quit(g_app->loop); return G_SOURCE_REMOVE; }

int main() {
    const char *runtime = g_get_user_runtime_dir();
    std::string lock_path = std::string(runtime) + "/xfce-panel-islands.lock";
    int fd = open(lock_path.c_str(), O_WRONLY | O_CREAT, 0644);
    if (fd < 0) return 1;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) return 0; // already running
    if (!gdk_init_check(nullptr, nullptr)) return 1;
    { GError *xe = nullptr; if (!xfconf_init(&xe)) { if (xe) g_error_free(xe); return 1; } }
    IslandsApp app;
    g_app = &app;
    app.display = gdk_display_get_default();
    app.screen = wnck_screen_get_default();
    if (app.screen) wnck_screen_force_update(app.screen);
    app.system_bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, nullptr);
    app.audio_cancel = g_cancellable_new();

    if (app.screen) {
        g_signal_connect(app.screen, "window-opened", G_CALLBACK(on_window_opened), nullptr);
        GList *wins = wnck_screen_get_windows(app.screen);
        for (GList *l = wins; l; l = l->next) watch_panel_window(WNCK_WINDOW(l->data));
    }
    cpu_percent(); // prime sampler like python psutil.cpu_percent()
    islands_refresh(nullptr);
    g_timeout_add_seconds(3, islands_refresh, nullptr);
    watch_bluetooth();
    audio_sub_start();
    app.loop = g_main_loop_new(nullptr, FALSE);
    g_unix_signal_add(SIGTERM, quit_loop, nullptr);
    g_unix_signal_add(SIGINT, quit_loop, nullptr);
    g_main_loop_run(app.loop);
    g_cancellable_cancel(app.audio_cancel);
    if (app.audio_sub) g_subprocess_force_exit(app.audio_sub);
    xfconf_shutdown();
    return 0;
}

