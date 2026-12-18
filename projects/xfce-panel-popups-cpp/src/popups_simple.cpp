#include "popup.hpp"
#include <grp.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <algorithm>
#include <sstream>
#include <stdexcept>

static void clear_box(GtkWidget *box) {
    GList *children = gtk_container_get_children(GTK_CONTAINER(box));
    for (GList *l = children; l; l = l->next) gtk_widget_destroy(GTK_WIDGET(l->data));
    g_list_free(children);
}

// ---------------- Audio ----------------
struct AudioState {
    PopupCtx *ctx; GtkWidget *search; GtkWidget *levels; GtkWidget *devices;
    std::vector<std::pair<std::string,GtkWidget*>> device_rows;
};
struct AudioPair { AudioState *st; std::string kind; std::string name; };
static void free_pair(gpointer d, GClosure *) { delete static_cast<AudioPair*>(d); }
static void audio_refresh(AudioState *st);

static void audio_adjust(GtkScale *scale, gpointer d) {
    auto *p = static_cast<AudioPair*>(d);
    int value = (int)gtk_range_get_value(GTK_RANGE(scale));
    bool ok = popup_action(p->st->ctx, [&](std::string &err) {
        std::string out;
        return pulse_cmd({"set-" + p->kind + "-volume", p->name, std::to_string(value) + "%"}, out, err);
    });
    if (!ok) return;
    GtkWidget *row = gtk_widget_get_parent(GTK_WIDGET(scale));
    GList *ch = gtk_container_get_children(GTK_CONTAINER(row));
    if (g_list_length(ch) >= 3) {
        GtkWidget *pct = GTK_WIDGET(g_list_nth_data(ch, 2));
        gtk_label_set_text(GTK_LABEL(pct), (std::to_string(value) + "%").c_str());
    }
    g_list_free(ch);
}
static void audio_mute_toggled(GtkToggleButton *btn, gpointer d) {
    if (g_object_get_data(G_OBJECT(btn), "guard")) return;
    auto *p = static_cast<AudioPair*>(d);
    bool muted = gtk_toggle_button_get_active(btn);
    std::string err, out;
    if (!pulse_cmd({"set-" + p->kind + "-mute", p->name, muted ? "1" : "0"}, out, err)) {
        g_object_set_data(G_OBJECT(btn), "guard", GINT_TO_POINTER(1));
        gtk_toggle_button_set_active(btn, !muted);
        g_object_set_data(G_OBJECT(btn), "guard", nullptr);
        popup_show_error(p->st->ctx, err);
    }
}
static GtkWidget *audio_level_row(AudioState *st, const std::string &kind, const char *title, JsonObject *device, const char *name) {
    GtkWidget *row = box_new(8, true);
    GtkWidget *tl = label_new(title, "muted"); gtk_label_set_width_chars(GTK_LABEL(tl), 6);
    gtk_box_pack_start(GTK_BOX(row), tl, FALSE, FALSE, 0);
    long volume = volume_of(device);
    GtkWidget *level = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, MAX(100, volume), 1);
    gtk_scale_set_draw_value(GTK_SCALE(level), FALSE);
    gtk_range_set_value(GTK_RANGE(level), volume);
    gtk_style_context_add_class(gtk_widget_get_style_context(level), kind.c_str());
    gtk_widget_set_tooltip_text(level, (std::string(title) + " volume").c_str());
    gtk_box_pack_start(GTK_BOX(row), level, TRUE, TRUE, 0);
    GtkWidget *pct = label_new((std::to_string(volume) + "%").c_str());
    gtk_label_set_width_chars(GTK_LABEL(pct), 4);
    gtk_box_pack_start(GTK_BOX(row), pct, FALSE, FALSE, 0);
    g_signal_connect_data(level, "value-changed", G_CALLBACK(audio_adjust),
                          new AudioPair{st, kind, name}, free_pair, (GConnectFlags)0);
    GtkWidget *mute = gtk_toggle_button_new_with_label("Mute");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(mute), json_object_get_boolean_member(device, "mute"));
    std::string low = title; if (!low.empty()) low[0] = g_ascii_tolower(low[0]);
    gtk_widget_set_tooltip_text(mute, (std::string("Mute ") + low).c_str());
    g_signal_connect_data(mute, "toggled", G_CALLBACK(audio_mute_toggled),
                          new AudioPair{st, kind, name}, free_pair, (GConnectFlags)0);
    gtk_box_pack_start(GTK_BOX(row), mute, FALSE, FALSE, 0);
    return row;
}
static void audio_filter(GtkWidget *, gpointer d) {
    auto *st = static_cast<AudioState*>(d);
    gchar *text = gtk_editable_get_chars(GTK_EDITABLE(st->search), 0, -1);
    gchar *term = g_utf8_casefold(text ? text : "", -1);
    for (auto &row : st->device_rows)
        gtk_widget_set_visible(row.second, strstr(row.first.c_str(), term) != nullptr);
    g_free(term); g_free(text);
}
static void audio_select_clicked(GtkButton *, gpointer d) {
    auto *p = static_cast<AudioPair*>(d);
    bool ok = popup_action(p->st->ctx, [&](std::string &err) {
        std::string out; return pulse_cmd({"set-default-" + p->kind, p->name}, out, err);
    });
    if (ok) popup_action(p->st->ctx, [&](std::string &) { audio_refresh(p->st); return true; });
}
static void audio_add_device(AudioState *st, const std::string &kind, const char *title, JsonObject *device, bool active) {
    const char *dev_name = json_object_get_string_member(device, "name");
    const char *description = json_object_get_string_member(device, "description");
    std::string desc = description ? description : dev_name;
    std::string display_name = desc;
    JsonArray *ports = json_object_get_array_member(device, "ports");
    const char *active_port = json_object_get_string_member(device, "active_port");
    if (ports && active_port) {
        for (guint i = 0; i < json_array_get_length(ports); i++) {
            JsonObject *port = json_array_get_object_element(ports, i);
            const char *pn = json_object_get_string_member(port, "name");
            if (pn && active_port && strcmp(pn, active_port) == 0) {
                const char *pd = json_object_get_string_member(port, "description");
                if (pd) display_name = pd;
                break;
            }
        }
    }
    std::string subtitle = std::string(title) + " \xC2\xB7 " + (active ? "In use" : "Click to use");
    const char *icon = kind == "sink" ? "audio-speakers-symbolic" : "audio-input-microphone-symbolic";
    GtkWidget *button = choice_new(icon, display_name.c_str(), subtitle.c_str(), active);
    gtk_widget_set_tooltip_text(button, desc.c_str());
    if (!active)
        g_signal_connect_data(button, "clicked", G_CALLBACK(audio_select_clicked),
                              new AudioPair{st, kind, dev_name}, free_pair, (GConnectFlags)0);
    gtk_box_pack_start(GTK_BOX(st->devices), button, FALSE, FALSE, 0);
    std::string folded = display_name + " " + title + " " + desc;
    gchar *cf = g_utf8_casefold(folded.c_str(), -1);
    st->device_rows.push_back({cf ? cf : folded, button});
    g_free(cf);
}
static void audio_refresh(AudioState *st) {
    struct Snap { std::string kind, title, active; JsonNode *root; JsonArray *devices; };
    std::vector<Snap> snaps;
    for (auto [kind, title] : {std::pair<std::string,std::string>{"sink","Output"}, {"source","Mic"}}) {
        std::string active, err;
        if (!pulse_cmd({"get-default-" + kind}, active, err) || active.empty())
            throw std::runtime_error(err.empty() ? "pactl failed" : err);
        std::string text;
        if (!pulse_cmd({"--format=json", "list", kind + "s"}, text, err))
            throw std::runtime_error(err);
        JsonNode *root = parse_json(text);
        if (!root) throw std::runtime_error("bad pactl JSON");
        JsonArray *devices = json_node_get_array(root);
        if (kind == "source") {
            // filter out monitors except the default source (done at build time below)
        }
        snaps.push_back({kind, title, active, root, devices});
    }
    clear_box(st->levels); clear_box(st->devices); st->device_rows.clear();
    for (auto &snap : snaps) {
        JsonObject *selected = nullptr;
        guint n = snap.devices ? json_array_get_length(snap.devices) : 0;
        for (guint i = 0; i < n; i++) {
            JsonObject *dev = json_array_get_object_element(snap.devices, i);
            const char *nm = json_object_get_string_member(dev, "name");
            if (snap.kind == "source" && nm && snap.active != nm) {
                std::string nm_s = nm;
                if (nm_s.size() > 8 && nm_s.substr(nm_s.size() - 8) == ".monitor") continue;
            }
            if (nm && snap.active == nm) selected = dev;
        }
        if (selected) {
            gtk_box_pack_start(GTK_BOX(st->levels),
                audio_level_row(st, snap.kind, snap.title.c_str(), selected, snap.active.c_str()),
                FALSE, FALSE, 0);
        } else {
            std::string low = snap.title; if (!low.empty()) low[0] = g_ascii_tolower(low[0]);
            gtk_box_pack_start(GTK_BOX(st->levels), label_new(("No default " + low + " device").c_str(), "muted"), FALSE, FALSE, 0);
        }
        for (guint i = 0; i < n; i++) {
            JsonObject *dev = json_array_get_object_element(snap.devices, i);
            const char *nm = json_object_get_string_member(dev, "name");
            if (!nm) continue;
            if (snap.kind == "source" && snap.active != nm) {
                std::string nm_s = nm;
                if (nm_s.size() > 8 && nm_s.substr(nm_s.size() - 8) == ".monitor") continue;
            }
            audio_add_device(st, snap.kind, snap.title.c_str(), dev, snap.active == nm);
        }
        json_node_free(snap.root);
    }
    gtk_widget_show_all(st->levels); gtk_widget_show_all(st->devices);
    audio_filter(nullptr, st);
}
static void audio_state_destroy(GtkWidget *, gpointer d) { delete static_cast<AudioState*>(d); }
static void audio_open_mixer(GtkButton *, gpointer d) {
    popup_open_application(static_cast<AudioState*>(d)->ctx, "pavucontrol.desktop");
}
void build_audio_popup(PopupCtx *ctx) {
    auto *st = new AudioState{ctx, nullptr, nullptr, nullptr, {}};
    GtkWidget *header = box_new(8, true);
    gtk_box_pack_start(GTK_BOX(header), heading_new("Audio"), FALSE, FALSE, 0);
    st->search = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(st->search), "Filter devices\xE2\x80\xA6");
    g_signal_connect(st->search, "search-changed", G_CALLBACK(audio_filter), st);
    gtk_box_pack_start(GTK_BOX(header), st->search, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(ctx->content), header, FALSE, FALSE, 0);

    st->levels = card_new();
    gtk_box_pack_start(GTK_BOX(ctx->content), st->levels, FALSE, FALSE, 0);
    GtkWidget *scroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), 328);
    st->devices = box_new(5);
    gtk_container_add(GTK_CONTAINER(scroll), st->devices);
    gtk_box_pack_start(GTK_BOX(ctx->content), scroll, TRUE, TRUE, 0);

    GtkWidget *mixer = gtk_button_new_with_label("Open audio mixer");
    gtk_style_context_add_class(gtk_widget_get_style_context(mixer), "footer");
    g_signal_connect(mixer, "clicked", G_CALLBACK(audio_open_mixer), st);
    gtk_box_pack_start(GTK_BOX(ctx->content), mixer, FALSE, FALSE, 0);

    g_object_set_data_full(G_OBJECT(ctx->win), "audio-state", st, [](gpointer d){ delete static_cast<AudioState*>(d); });
    popup_action(ctx, [&](std::string &err) {
        try { audio_refresh(st); return true; }
        catch (std::exception &e) { err = e.what(); return false; }
    });
    gtk_widget_grab_focus(st->search);
}

// ---------------- Battery ----------------
static const char *UPOWER = "org.freedesktop.UPower";
static const char *UP_DEVICE = "org.freedesktop.UPower.Device";
static const char *PROFILE_SERVICE = "org.freedesktop.UPower.PowerProfiles";
static const char *LEGACY_PROFILE_SERVICE = "net.hadess.PowerProfiles";
static const char *UP_PATH = "/org/freedesktop/UPower";
static const char *GAME_UNIT = "xfce-game-performance.service";

struct BatteryState {
    PopupCtx *ctx; GDBusConnection *bus; GtkWidget *summary; GtkWidget *profiles;
    guint signal_id = 0; guint source_id = 0;
    bool profiles_available = false;
};
static void battery_game_clicked(GtkButton *btn, gpointer);
static bool battery_game_active(std::string &err) {
    std::string out;
    if (!run_command({"systemctl","--user","show","--property=ActiveState","--value",GAME_UNIT}, out, err))
        return false;
    out = trim(out);
    return out == "active" || out == "activating";
}
static void battery_show(BatteryState *st) {
    clear_box(st->summary);
    std::string err;
    GVariant *display = dbus_properties(st->bus, UPOWER, "/org/freedesktop/UPower/devices/DisplayDevice",
                                       UP_DEVICE, 1500, err);
    if (!display) {
        gtk_box_pack_start(GTK_BOX(st->summary), label_new("Battery status temporarily unavailable", "muted"),
                           FALSE, FALSE, 0);
        gtk_widget_show_all(st->summary);
        return;
    }
    if (!dict_bool(display, "IsPresent")) {
        gtk_box_pack_start(GTK_BOX(st->summary), label_new("No system battery detected", "muted"), FALSE, FALSE, 0);
        gtk_widget_show_all(st->summary);
        g_variant_unref(display);
        return;
    }
    GVariant *res = dbus_call_sync(st->bus, UPOWER, UP_PATH, UPOWER, "EnumerateDevices", nullptr, 1500, err);
    GVariant *detail = nullptr;
    if (res) {
        GVariant *arr = g_variant_get_child_value(res, 0);
        GVariantIter it; const gchar *dev_path = nullptr;
        g_variant_iter_init(&it, arr);
        while (!detail && g_variant_iter_next(&it, "&o", &dev_path)) {
            const gchar *ps = dev_path;
            std::string e2;
            GVariant *dev = dbus_properties(st->bus, UPOWER, ps, UP_DEVICE, 1500, e2);
            if (dev && dict_int(dev, "Type") == 2 && dict_bool(dev, "PowerSupply")) detail = dev;
            else if (dev) g_variant_unref(dev);
        }
        g_variant_unref(arr); g_variant_unref(res);
    }
    double percent = dict_double(display, "Percentage");
    long long state = dict_int(display, "State");
    const char *status = "Unknown";
    switch (state) {
        case 1: status = "Charging"; break;
        case 2: status = "Discharging"; break;
        case 3: status = "Empty"; break;
        case 4: status = "Fully charged"; break;
        case 5: status = "Waiting to charge"; break;
        case 6: status = "Waiting to discharge"; break;
    }
    GtkWidget *overview = box_new(8, true);
    std::string icon_str = dict_string(display, "IconName", "battery-symbolic");
    if (icon_str.empty()) icon_str = "battery-symbolic";
    gtk_box_pack_start(GTK_BOX(overview),
        gtk_image_new_from_icon_name(icon_str.c_str(), GTK_ICON_SIZE_DIALOG),
        FALSE, FALSE, 0);
    std::string status_class = "battery-status";
    if (state == 1 || state == 5) status_class += " charging";
    else if (state == 4) status_class += " full";
    else if ((state == 2 || state == 3 || state == 6) && percent <= 15) status_class += " low";
    GtkWidget *reading = box_new(2);
    char pct[32]; g_snprintf(pct, sizeof(pct), "%.0f%%", percent);
    gtk_box_pack_start(GTK_BOX(reading), label_new(pct, "battery-percent"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(reading), label_new(status, status_class.c_str()), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(overview), reading, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(st->summary), overview, FALSE, FALSE, 0);

    GtkWidget *bar = gtk_progress_bar_new();
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), CLAMP(percent, 0, 100) / 100.0);
    if (state == 1 || state == 5) gtk_style_context_add_class(gtk_widget_get_style_context(bar), "charging");
    else if ((state == 2 || state == 3 || state == 6) && percent <= 15)
        gtk_style_context_add_class(gtk_widget_get_style_context(bar), "low");
    gtk_box_pack_start(GTK_BOX(st->summary), bar, FALSE, FALSE, 0);

    const char *time_key = nullptr, *time_title = nullptr;
    if (state == 1 || state == 5) { time_key = "TimeToFull"; time_title = "Time to full"; }
    else if (state == 2 || state == 6) { time_key = "TimeToEmpty"; time_title = "Time remaining"; }
    long long seconds = time_key ? dict_int(display, time_key, 0) : 0;
    if (seconds > 0) {
        long long hours = seconds / 3600, minutes = (seconds % 3600) / 60;
        std::string rem = hours ? (std::to_string(hours) + "h " + (minutes < 10 ? "0" : "") + std::to_string(minutes) + "m")
                                : (std::to_string(minutes) + "m");
        gtk_box_pack_start(GTK_BOX(st->summary), label_new((std::string(time_title) + " \xC2\xB7 " + rem).c_str(), "muted"), FALSE, FALSE, 0);
    }
    char draw[64]; g_snprintf(draw, sizeof(draw), "Power draw \xC2\xB7 %.1f W", dict_double(display, "EnergyRate", 0));
    gtk_box_pack_start(GTK_BOX(st->summary), label_new(draw, "muted"), FALSE, FALSE, 0);
    if (detail && dict_int(detail, "Capacity", 0) > 0) {
        char health[128];
        g_snprintf(health, sizeof(health), "Battery health \xC2\xB7 %.0f%%", dict_double(detail, "Capacity", 0));
        std::string h = health;
        long long cycles = dict_int(detail, "ChargeCycles", -1);
        if (cycles >= 0) h += " \xC2\xB7 " + std::to_string(cycles) + " cycles";
        gtk_box_pack_start(GTK_BOX(st->summary), label_new(h.c_str(), "muted"), FALSE, FALSE, 0);
    }
    if (detail) g_variant_unref(detail);
    g_variant_unref(display);
    gtk_widget_show_all(st->summary);
}
static void battery_profiles(BatteryState *st) {
    bool game_active = false;
    { std::string e2; game_active = battery_game_active(e2); }
    bool group_ready = false;
    if (struct group *gr = getgrnam("gamemode")) {
        gid_t groups[64]; int n = getgroups(64, groups);
        for (int i = 0; i < n; i++) if (groups[i] == gr->gr_gid) group_ready = true;
    }
    clear_box(st->profiles);
    const char *game_detail = game_active ? "Active \xC2\xB7 CPU boost, GPU automatic"
        : group_ready ? "Boost CPU for games" : "Sign out and back in to enable";
    GtkWidget *game_row = choice_new("applications-games-symbolic", "Game performance", game_detail, game_active);
    gtk_widget_set_sensitive(game_row, (group_ready || game_active) ? TRUE : FALSE);
    gtk_box_pack_start(GTK_BOX(st->profiles), game_row, FALSE, FALSE, 0);
    g_object_set_data(G_OBJECT(game_row), "battery-game-active", GINT_TO_POINTER(game_active ? 1 : 0));
    g_object_set_data(G_OBJECT(game_row), "battery-state", st);
    g_signal_connect(game_row, "clicked", G_CALLBACK(battery_game_clicked), nullptr);

    std::string err;
    GVariant *current = dbus_properties(st->bus, PROFILE_SERVICE, "/org/freedesktop/UPower/PowerProfiles",
                                       PROFILE_SERVICE, 1500, err);
    if (!current)
        current = dbus_properties(st->bus, LEGACY_PROFILE_SERVICE, "/net/hadess/PowerProfiles",
                                  LEGACY_PROFILE_SERVICE, 1500, err);
    std::string active_profile = dict_string(current, "ActiveProfile");
    GVariant *profiles = current ? g_variant_lookup_value(current, "Profiles", G_VARIANT_TYPE("aa{sv}")) : nullptr;
    std::vector<std::string> names;
    if (profiles) {
        GVariantIter it; GVariant *elem;
        g_variant_iter_init(&it, profiles);
        while ((elem = g_variant_iter_next_value(&it))) {
            std::string name = dict_string(elem, "Profile");
            if (!name.empty()) names.push_back(name);
            g_variant_unref(elem);
        }
        g_variant_unref(profiles);
    }
    if (current) g_variant_unref(current);
    st->profiles_available = !names.empty();
    if (!st->profiles_available)
        gtk_box_pack_start(GTK_BOX(st->profiles), label_new("Power profiles temporarily unavailable", "muted"),
                           FALSE, FALSE, 0);
    for (int i = (int)names.size() - 1; i >= 0; i--) {
        std::string name = names[i];
        const char *icon = "system-run-symbolic";
        if (name == "performance") icon = "speedometer-symbolic";
        else if (name == "balanced") icon = "power-profile-balanced-symbolic";
        else if (name == "power-saver") icon = "power-profile-power-saver-symbolic";
        bool active = !game_active && name == active_profile;
        std::string title = name;
        for (size_t j = 0; j < title.size(); j++) if (title[j] == '-') title[j] = ' ';
        if (!title.empty()) title[0] = g_ascii_toupper(title[0]);
        GtkWidget *row = choice_new(icon, title.c_str(), active ? "Active" : "Click to activate", active);
        if (!active) {
            auto *data = new std::pair<BatteryState*,std::string>{st, name};
            auto cb = +[](GtkButton *, gpointer d) {
                auto *pr = static_cast<std::pair<BatteryState*,std::string>*>(d);
                BatteryState *s = pr->first;
                popup_action(s->ctx, [&](std::string &err) {
                    std::string e2, out;
                    if (battery_game_active(e2))
                        command_ok({"systemctl","--user","stop",GAME_UNIT}, e2);
                    if (!command_ok({"powerprofilesctl","set",pr->second}, e2)) {
                        g_warning("Could not change power profile: %s", e2.c_str());
                        battery_profiles(s);
                        err = "Could not change power profile. Try again.";
                        return false;
                    }
                    battery_profiles(s);
                    return true;
                });
            };
            g_signal_connect_data(row, "clicked", G_CALLBACK(cb), data,
                [](gpointer d, GClosure *) { delete static_cast<std::pair<BatteryState*,std::string>*>(d); }, (GConnectFlags)0);
        }
        gtk_box_pack_start(GTK_BOX(st->profiles), row, FALSE, FALSE, 0);
    }
    gtk_widget_show_all(st->profiles);
}
static void battery_game_clicked(GtkButton *btn, gpointer) {
    auto *st = static_cast<BatteryState*>(g_object_get_data(G_OBJECT(btn), "battery-state"));
    bool active = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "battery-game-active")) != 0;
    if (!st) return;
    popup_action(st->ctx, [&](std::string &err) {
        if (!command_ok({"systemctl","--user", active ? "stop" : "start", GAME_UNIT}, err)) return false;
        battery_profiles(st);
        return true;
    });
}
static void battery_changed(GDBusConnection *, const gchar *, const gchar *, const gchar *,
                           const gchar *, GVariant *params, gpointer d) {
    auto *st = static_cast<BatteryState*>(d);
    GVariant *iface = g_variant_get_child_value(params, 0);
    const gchar *name = g_variant_get_string(iface, nullptr);
    bool is_dev = name && strcmp(name, UP_DEVICE) == 0;
    g_variant_unref(iface);
    if (is_dev && gtk_widget_get_visible(st->ctx->win))
        battery_show(st);
}
static gboolean battery_refresh(gpointer d) {
    auto *st = static_cast<BatteryState*>(d);
    battery_show(st);
    if (!st->profiles_available) battery_profiles(st);
    return G_SOURCE_CONTINUE;
}
static void battery_destroy(GtkWidget *, gpointer d) {
    auto *st = static_cast<BatteryState*>(d);
    if (st->source_id) g_source_remove(st->source_id);
    if (st->signal_id && st->bus) g_dbus_connection_signal_unsubscribe(st->bus, st->signal_id);
    if (st->bus) g_object_unref(st->bus);
    delete st;
}
void build_battery_popup(PopupCtx *ctx) {
    auto *st = new BatteryState{ctx, nullptr, nullptr, nullptr, 0, 0};
    st->bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, nullptr);
    gtk_box_pack_start(GTK_BOX(ctx->content), heading_new("Battery"), FALSE, FALSE, 0);
    st->summary = card_new(); gtk_box_pack_start(GTK_BOX(ctx->content), st->summary, FALSE, FALSE, 0);
    st->profiles = box_new(5); gtk_box_pack_start(GTK_BOX(ctx->content), st->profiles, FALSE, FALSE, 0);
    g_object_set_data(G_OBJECT(ctx->win), "battery-state-ptr", st);
    g_signal_connect(ctx->win, "destroy", G_CALLBACK(battery_destroy), st);
    battery_show(st);
    battery_profiles(st);
    if (st->bus) {
        st->signal_id = g_dbus_connection_signal_subscribe(st->bus, UPOWER,
            "org.freedesktop.DBus.Properties", "PropertiesChanged", nullptr, nullptr,
            G_DBUS_SIGNAL_FLAGS_NONE, battery_changed, st, nullptr);
    }
    st->source_id = g_timeout_add_seconds(15, battery_refresh, st);
}

// ---------------- Calendar ----------------
void build_calendar_popup(PopupCtx *ctx) {
    GtkWidget *header = box_new(8, true);
    gtk_box_pack_start(GTK_BOX(header), heading_new("Calendar"), TRUE, TRUE, 0);
    GtkWidget *today_btn = gtk_button_new_with_label("Today");
    gtk_box_pack_start(GTK_BOX(header), today_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(ctx->content), header, FALSE, FALSE, 0);
    GtkWidget *calendar = gtk_calendar_new();
    gtk_calendar_set_display_options(GTK_CALENDAR(calendar),
        (GtkCalendarDisplayOptions)(GTK_CALENDAR_SHOW_HEADING | GTK_CALENDAR_SHOW_DAY_NAMES));
    auto select_today = [calendar](GtkButton * = nullptr, gpointer = nullptr) {
        GDateTime *now = g_date_time_new_now_local();
        gtk_calendar_select_month(GTK_CALENDAR(calendar), g_date_time_get_month(now) - 1, g_date_time_get_year(now));
        gtk_calendar_select_day(GTK_CALENDAR(calendar), g_date_time_get_day_of_month(now));
        g_date_time_unref(now);
    };
    // connect with a heap trampoline (calendar pointer lives as long as button)
    struct TodayData { void *cal; };
    auto *td = new TodayData{calendar};
    g_signal_connect_data(today_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *c = static_cast<GtkWidget*>(static_cast<TodayData*>(d)->cal);
        GDateTime *now = g_date_time_new_now_local();
        gtk_calendar_select_month(GTK_CALENDAR(c), g_date_time_get_month(now) - 1, g_date_time_get_year(now));
        gtk_calendar_select_day(GTK_CALENDAR(c), g_date_time_get_day_of_month(now));
        g_date_time_unref(now);
    }), td, [](gpointer d, GClosure *) { delete static_cast<TodayData*>(d); }, (GConnectFlags)0);
    select_today();
    gtk_box_pack_start(GTK_BOX(ctx->content), calendar, FALSE, FALSE, 0);
    GtkWidget *full = gtk_button_new_with_label("Open Calendar app");
    gtk_style_context_add_class(gtk_widget_get_style_context(full), "footer");
    g_signal_connect_data(full, "clicked", G_CALLBACK(+[](GtkButton *, gpointer ctx_) {
        popup_open_application(static_cast<PopupCtx*>(ctx_), "org.gnome.Calendar.desktop");
    }), ctx, nullptr, (GConnectFlags)0);
    gtk_box_pack_start(GTK_BOX(ctx->content), full, FALSE, FALSE, 0);
}

// ---------------- System ----------------
static void system_add_meter(GtkWidget *parent, const char *name, double used, double total) {
    GtkWidget *row = box_new(8, true);
    gtk_box_pack_start(GTK_BOX(row), label_new(name), TRUE, TRUE, 0);
    char buf[96]; double gib = 1073741824.0;
    g_snprintf(buf, sizeof(buf), "%.1f / %.1f GiB", used / gib, total / gib);
    gtk_box_pack_start(GTK_BOX(row), label_new(buf, "muted"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(parent), row, FALSE, FALSE, 0);
    GtkWidget *meter = gtk_progress_bar_new();
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(meter), total > 0 ? used / total : 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(meter), "system-meter");
    gtk_box_pack_start(GTK_BOX(parent), meter, FALSE, FALSE, 0);
}
static void system_open_tm(GtkButton *, gpointer ctx_) {
    popup_open_application(static_cast<PopupCtx*>(ctx_), "xfce4-taskmanager.desktop");
}
void build_system_popup(PopupCtx *ctx) {
    gtk_box_pack_start(GTK_BOX(ctx->content), heading_new("System"), FALSE, FALSE, 0);
    GtkWidget *details = card_new();
    gtk_box_pack_start(GTK_BOX(ctx->content), details, FALSE, FALSE, 0);
    double load[3] = {0,0,0}; getloadavg(load, 3);
    char buf[160];
    g_snprintf(buf, sizeof(buf), "CPU load   %.2f / %.2f / %.2f", load[0], load[1], load[2]);
    gtk_box_pack_start(GTK_BOX(details), label_new(buf), FALSE, FALSE, 0);
    // k10temp temp1_input
    const gchar *dirpath = "/sys/class/hwmon";
    if (GDir *dir = g_dir_open(dirpath, 0, nullptr)) {
        const gchar *entry;
        while ((entry = g_dir_read_name(dir)) != nullptr) {
            std::string base = std::string(dirpath) + "/" + entry;
            std::string name;
            if (!read_file(base + "/name", name)) continue;
            if (trim(name) == "k10temp") {
                std::string t;
                if (read_file(base + "/temp1_input", t)) {
                    double temp = atof(t.c_str()) / 1000.0;
                    g_snprintf(buf, sizeof(buf), "CPU temp   %.0f \xC2\xB0""C", temp);
                    gtk_box_pack_start(GTK_BOX(details), label_new(buf), FALSE, FALSE, 0);
                }
                break;
            }
        }
        g_dir_close(dir);
    }
    long long mem_total = 0, mem_avail = 0;
    std::string meminfo;
    if (read_file("/proc/meminfo", meminfo)) {
        std::istringstream iss(meminfo); std::string line;
        while (std::getline(iss, line)) {
            long long v = 0; char key[64] = {0};
            if (sscanf(line.c_str(), "%63[^:]: %lld", key, &v) == 2) {
                if (strcmp(key, "MemTotal") == 0) mem_total = v * 1024;
                else if (strcmp(key, "MemAvailable") == 0) mem_avail = v * 1024;
            }
        }
    }
    if (mem_total > 0) system_add_meter(details, "Memory", (double)(mem_total - mem_avail), (double)mem_total);
    struct statvfs vfs;
    const gchar *home = g_get_home_dir();
    if (statvfs(home, &vfs) == 0) {
        double total = (double)vfs.f_blocks * vfs.f_frsize;
        double avail = (double)vfs.f_bavail * vfs.f_frsize;
        system_add_meter(details, "Home disk", total - avail, total);
    }
    GtkWidget *tm = gtk_button_new_with_label("Open Task Manager");
    gtk_style_context_add_class(gtk_widget_get_style_context(tm), "footer");
    g_signal_connect_data(tm, "clicked", G_CALLBACK(system_open_tm), ctx, nullptr, (GConnectFlags)0);
    gtk_box_pack_start(GTK_BOX(ctx->content), tm, FALSE, FALSE, 0);
}

// ---------------- Session ----------------
struct SessionState {
    PopupCtx *ctx; GtkStack *stack; GtkWidget *prompt, *confirm, *cancel; std::string pending;
};
struct SessionAsk { SessionState *st; std::string title; std::string option; };
static void session_show_menu(SessionState *st) {
    st->pending.clear();
    gtk_stack_set_visible_child_name(st->stack, "menu");
}
static void session_ask_clicked(GtkButton *, gpointer d) {
    auto *ask = static_cast<SessionAsk*>(d);
    SessionState *st = ask->st;
    st->pending = ask->option;
    gtk_label_set_text(GTK_LABEL(st->prompt), (ask->title + " now?").c_str());
    gtk_button_set_label(GTK_BUTTON(st->confirm), ask->title.c_str());
    gtk_stack_set_visible_child_name(st->stack, "confirm");
    gtk_widget_grab_focus(st->cancel);
}
static void session_cancel_clicked(GtkButton *, gpointer d) { session_show_menu(static_cast<SessionState*>(d)); }
static void session_confirm_clicked(GtkButton *, gpointer d) {
    auto *st = static_cast<SessionState*>(d);
    if (!st->pending.empty()) popup_launch_command(st->ctx, {"xfce4-session-logout", st->pending});
}
static void session_lock_clicked(GtkButton *, gpointer d) {
    popup_launch_command(static_cast<SessionState*>(d)->ctx, {"xflock4"});
}
static void session_free(gpointer d) { delete static_cast<SessionState*>(d); }
void build_session_popup(PopupCtx *ctx) {
    auto *st = new SessionState{ctx, nullptr, nullptr, nullptr, nullptr, ""};
    gtk_box_pack_start(GTK_BOX(ctx->content), heading_new("Session"), FALSE, FALSE, 0);
    st->stack = GTK_STACK(gtk_stack_new());
    g_object_set_data(G_OBJECT(st->stack), "session-state", st);
    gtk_stack_set_vhomogeneous(st->stack, FALSE);
    gtk_box_pack_start(GTK_BOX(ctx->content), GTK_WIDGET(st->stack), FALSE, FALSE, 0);

    GtkWidget *menu = box_new(5);
    gtk_stack_add_named(st->stack, menu, "menu");
    GtkWidget *lock = choice_new("system-lock-screen-symbolic", "Lock screen", "Keep your session running", false);
    g_signal_connect_data(lock, "clicked", G_CALLBACK(session_lock_clicked), st, nullptr, (GConnectFlags)0);
    gtk_box_pack_start(GTK_BOX(menu), lock, FALSE, FALSE, 0);
    struct Row { const char *icon, *title, *detail, *option; };
    const Row rows[] = {
        {"system-suspend-symbolic", "Suspend", "Sleep and resume later", "--suspend"},
        {"system-log-out-symbolic", "Log out", "End your Xfce session", "--logout"},
        {"system-reboot-symbolic", "Restart", "Reboot this computer", "--reboot"},
        {"system-shutdown-symbolic", "Shut down", "Turn off this computer", "--halt"},
    };
    for (auto &r : rows) {
        GtkWidget *row = choice_new(r.icon, r.title, r.detail, false);
        auto *ask = new SessionAsk{st, r.title, r.option};
        g_signal_connect_data(row, "clicked", G_CALLBACK(session_ask_clicked), ask,
                              [](gpointer d, GClosure *) { delete static_cast<SessionAsk*>(d); }, (GConnectFlags)0);
        gtk_box_pack_start(GTK_BOX(menu), row, FALSE, FALSE, 0);
    }

    GtkWidget *confirmation = box_new();
    st->prompt = label_new("");
    gtk_label_set_line_wrap(GTK_LABEL(st->prompt), TRUE);
    gtk_box_pack_start(GTK_BOX(confirmation), st->prompt, FALSE, FALSE, 0);
    GtkWidget *actions = box_new(8, true);
    st->cancel = gtk_button_new_with_label("Cancel");
    gtk_style_context_add_class(gtk_widget_get_style_context(st->cancel), "footer");
    g_signal_connect_data(st->cancel, "clicked", G_CALLBACK(session_cancel_clicked), st, nullptr, (GConnectFlags)0);
    gtk_box_pack_start(GTK_BOX(actions), st->cancel, TRUE, TRUE, 0);
    st->confirm = gtk_button_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(st->confirm), "footer");
    gtk_style_context_add_class(gtk_widget_get_style_context(st->confirm), "power-confirm");
    g_signal_connect_data(st->confirm, "clicked", G_CALLBACK(session_confirm_clicked), st, nullptr, (GConnectFlags)0);
    gtk_box_pack_start(GTK_BOX(actions), st->confirm, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(confirmation), actions, FALSE, FALSE, 0);
    gtk_stack_add_named(st->stack, confirmation, "confirm");
    gtk_stack_set_visible_child_name(st->stack, "menu");

    ctx->on_escape = [st]() {
        const gchar *name = gtk_stack_get_visible_child_name(st->stack);
        if (name && strcmp(name, "confirm") == 0) { session_show_menu(st); return true; }
        return false;
    };
    g_object_set_data_full(G_OBJECT(ctx->win), "session-state", st, session_free);
}


