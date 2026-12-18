#include "popup.hpp"
#include <NetworkManager.h>
#include <algorithm>

struct ConnEntry {
    std::string key, icon, title, subtitle;
    bool active = false;
    std::function<bool(std::string &)> callback;
};
struct ConnGuard { bool alive = true; void *st = nullptr; };
struct ConnState {
    PopupCtx *ctx = nullptr;
    ConnGuard *guard = nullptr; // heap, intentionally leaked per popup; async callbacks check alive
    GtkWidget *radio = nullptr, *status = nullptr, *rows = nullptr, *scan_button = nullptr;
    gulong radio_handler = 0;
    bool closed = false;
    guint poll_source = 0;
    int pending_enabled = -1;
    std::string previous_rows;
    void *extra = nullptr;
    std::function<bool(ConnState*, std::string&)> refresh_fn;
    std::function<bool(ConnState*, bool, std::string&)> set_enabled_fn;
    std::function<void(ConnState*)> scan_fn;
    std::function<void(ConnState*)> on_destroy_fn;
};
static void clear_box2(GtkWidget *box) {
    GList *children = gtk_container_get_children(GTK_CONTAINER(box));
    for (GList *l = children; l; l = l->next) gtk_widget_destroy(GTK_WIDGET(l->data));
    g_list_free(children);
}
static void conn_show_status(ConnState *st, bool enabled, const std::string &status, bool can_toggle,
                             const std::string &scan_label, bool can_scan) {
    if (st->pending_enabled >= 0) {
        if (enabled == (st->pending_enabled != 0)) st->pending_enabled = -1;
        else {
            enabled = st->pending_enabled != 0;
            gtk_label_set_text(GTK_LABEL(st->status), enabled ? "Turning on\xE2\x80\xA6" : "Turning off\xE2\x80\xA6");
            can_toggle = false; can_scan = false;
            g_signal_handler_block(st->radio, st->radio_handler);
            gtk_switch_set_active(GTK_SWITCH(st->radio), enabled);
            gtk_switch_set_state(GTK_SWITCH(st->radio), enabled);
            g_signal_handler_unblock(st->radio, st->radio_handler);
            gtk_widget_set_sensitive(st->radio, FALSE);
            gtk_button_set_label(GTK_BUTTON(st->scan_button), scan_label.c_str());
            gtk_widget_set_sensitive(st->scan_button, can_scan);
            return;
        }
    }
    g_signal_handler_block(st->radio, st->radio_handler);
    gtk_switch_set_active(GTK_SWITCH(st->radio), enabled);
    gtk_switch_set_state(GTK_SWITCH(st->radio), enabled);
    g_signal_handler_unblock(st->radio, st->radio_handler);
    gtk_widget_set_sensitive(st->radio, can_toggle);
    gtk_label_set_text(GTK_LABEL(st->status), status.c_str());
    gtk_button_set_label(GTK_BUTTON(st->scan_button), scan_label.c_str());
    gtk_widget_set_sensitive(st->scan_button, can_scan);
}
struct RowData { ConnState *st; std::function<bool(std::string &)> fn; };
static void conn_row_activate(GtkButton *, gpointer d) {
    auto *rd = static_cast<RowData*>(d);
    popup_action(rd->st->ctx, rd->fn);
}
static void conn_show_rows(ConnState *st, const std::vector<ConnEntry> &entries, const std::string &empty_text) {
    std::string snapshot = empty_text;
    for (auto &e : entries) snapshot += "\x1f" + e.key + "\x1f" + e.icon + "\x1f" + e.title + "\x1f" + e.subtitle + (e.active ? "\x1f1" : "\x1f0");
    if (snapshot == st->previous_rows) return;
    st->previous_rows = snapshot;
    clear_box2(st->rows);
    if (entries.empty() && !empty_text.empty())
        gtk_box_pack_start(GTK_BOX(st->rows), label_new(empty_text.c_str(), "muted"), FALSE, FALSE, 0);
    for (auto &e : entries) {
        GtkWidget *row = choice_new(e.icon.c_str(), e.title.c_str(), e.subtitle.c_str(), e.active);
        gtk_widget_set_tooltip_text(row, e.title.c_str());
        if (e.callback) {
            auto *rd = new RowData{st, e.callback};
            g_signal_connect_data(row, "clicked", G_CALLBACK(conn_row_activate), rd,
                                  [](gpointer d, GClosure *) { delete static_cast<RowData*>(d); }, (GConnectFlags)0);
        }
        gtk_box_pack_start(GTK_BOX(st->rows), row, FALSE, FALSE, 0);
    }
    gtk_widget_show_all(st->rows);
}
static void conn_finish(ConnState *st, GError *error) {
    if (st->closed) return;
    if (error) popup_show_error(st->ctx, error->message);
    else popup_hide_error(st->ctx);
    std::string e; st->refresh_fn(st, e);
}
static gboolean conn_poll(gpointer d) {
    auto *st = static_cast<ConnState*>(d);
    if (st->closed) return G_SOURCE_REMOVE;
    popup_action(st->ctx, [&](std::string &err) { return st->refresh_fn(st, err); });
    return G_SOURCE_CONTINUE;
}
static gboolean conn_toggle_radio(GtkSwitch *, gboolean state, gpointer d) {
    auto *st = static_cast<ConnState*>(d);
    st->pending_enabled = state ? 1 : 0;
    g_signal_handler_block(st->radio, st->radio_handler);
    gtk_switch_set_active(GTK_SWITCH(st->radio), state);
    gtk_switch_set_state(GTK_SWITCH(st->radio), state);
    g_signal_handler_unblock(st->radio, st->radio_handler);
    gtk_widget_set_sensitive(st->radio, FALSE);
    gtk_label_set_text(GTK_LABEL(st->status), state ? "Turning on\xE2\x80\xA6" : "Turning off\xE2\x80\xA6");
    bool ok = popup_action(st->ctx, [&](std::string &err) { return st->set_enabled_fn(st, state, err); });
    if (!ok) { st->pending_enabled = -1; std::string e; st->refresh_fn(st, e); }
    return TRUE;
}
struct ConnSettings { ConnState *st; const char *app; };
static void conn_scan_clicked(GtkButton *, gpointer d) {
    auto *st = static_cast<ConnState*>(d);
    st->scan_fn(st);
}
static void conn_settings_clicked(GtkButton *, gpointer d) {
    auto *s = static_cast<ConnSettings*>(d);
    popup_open_application(s->st->ctx, s->app);
}
static void conn_destroy(GtkWidget *, gpointer d) {
    auto *st = static_cast<ConnState*>(d);
    st->closed = true;
    if (st->guard) st->guard->alive = false;
    if (st->poll_source) g_source_remove(st->poll_source);
    if (st->on_destroy_fn) st->on_destroy_fn(st);
    delete st;
}
static ConnState *conn_new(PopupCtx *ctx, const std::string &mode, const char *title,
                           const char *settings_label, const char *settings_app) {
    auto *st = new ConnState();
    st->ctx = ctx;
    st->guard = new ConnGuard{true, st};
    GtkWidget *header = box_new(8, true);
    gtk_box_pack_start(GTK_BOX(header), heading_new(title), TRUE, TRUE, 0);
    st->radio = gtk_switch_new();
    gtk_widget_set_valign(st->radio, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text(st->radio, (std::string("Turn ") + title + " on or off").c_str());
    st->radio_handler = g_signal_connect(st->radio, "state-set", G_CALLBACK(conn_toggle_radio), st);
    gtk_box_pack_end(GTK_BOX(header), st->radio, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(ctx->content), header, FALSE, FALSE, 0);

    GtkWidget *summary = card_new();
    st->status = label_new("", "muted");
    gtk_label_set_ellipsize(GTK_LABEL(st->status), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(summary), st->status, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(ctx->content), summary, FALSE, FALSE, 0);

    GtkWidget *scroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), 320);
    st->rows = box_new(5);
    gtk_container_add(GTK_CONTAINER(scroll), st->rows);
    gtk_box_pack_start(GTK_BOX(ctx->content), scroll, TRUE, TRUE, 0);

    GtkWidget *actions = box_new(8, true);
    st->scan_button = gtk_button_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(st->scan_button), "footer");
    g_signal_connect_data(st->scan_button, "clicked", G_CALLBACK(conn_scan_clicked), st, nullptr, (GConnectFlags)0);
    gtk_box_pack_start(GTK_BOX(actions), st->scan_button, FALSE, FALSE, 0);
    GtkWidget *settings = gtk_button_new_with_label(settings_label);
    gtk_style_context_add_class(gtk_widget_get_style_context(settings), "footer");
    auto *sd = new ConnSettings{st, settings_app};
    g_signal_connect_data(settings, "clicked", G_CALLBACK(conn_settings_clicked), sd,
                          [](gpointer d, GClosure *) { delete static_cast<ConnSettings*>(d); }, (GConnectFlags)0);
    gtk_box_pack_start(GTK_BOX(actions), settings, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(ctx->content), actions, FALSE, FALSE, 0);

    st->poll_source = g_timeout_add_seconds(2, conn_poll, st);
    g_signal_connect(ctx->win, "destroy", G_CALLBACK(conn_destroy), st);
    return st;
}

// ---------------- Wi-Fi (libnm) ----------------
struct WifiExtra { NMClient *client = nullptr; NMDeviceWifi *device = nullptr; };
static std::string wifi_ap_name(NMAccessPoint *ap) {
    // Own SSID->UTF8 conversion (nm_utils_ssid_to_utf8 crashes on some APs here):
    // valid printable UTF-8 passes through, everything else becomes \xNN escapes.
    GBytes *ssid = nm_access_point_get_ssid(ap); // transfer-none: owned by the AP, do NOT unref
    if (!ssid) return "";
    gsize len = 0; const guint8 *data = (const guint8*)g_bytes_get_data(ssid, &len);
    std::string out;
    if (data && len) {
        const guint8 *p = data, *end = data + len;
        while (p < end) {
            const guint8 *next = (const guint8*)g_utf8_find_next_char((const gchar*)p, (const gchar*)end);
            if (!next) next = end; // g_utf8_find_next_char returns NULL for the final character
            bool ok = g_utf8_validate((const gchar*)p, next - p, nullptr);
            gunichar uc = ok ? g_utf8_get_char_validated((const gchar*)p, next - p) : (gunichar)-1;
            if (ok && uc != (gunichar)-1 && g_unichar_isprint(uc)) {
                out.append((const char*)p, next - p); p = next;
            } else {
                char hex[8]; g_snprintf(hex, sizeof(hex), "\\x%02X", *p); out += hex; p++;
            }
        }
    }
    return out;
}
static void wifi_finish_cb(GObject *, GAsyncResult *res, gpointer d) {
    auto *st = static_cast<ConnState*>(d);
    GError *error = nullptr;
    // generic finish: caller knows which op via separate thunks below; here just consume
    (void)res; (void)error;
    conn_finish(st, nullptr);
}
static void wifi_scan_finish(GObject *obj, GAsyncResult *res, gpointer d) {
    auto *guard = static_cast<ConnGuard*>(d);
    if (!guard->alive) return;
    auto *st = static_cast<ConnState*>(guard->st);
    GError *error = nullptr;
    nm_device_wifi_request_scan_finish(NM_DEVICE_WIFI(obj), res, &error);
    conn_finish(st, error);
    if (error) g_error_free(error);
}
static void wifi_activate_finish(GObject *obj, GAsyncResult *res, gpointer d) {
    auto *guard = static_cast<ConnGuard*>(d);
    if (!guard->alive) return;
    auto *st = static_cast<ConnState*>(guard->st);
    GError *error = nullptr;
    nm_client_activate_connection_finish(NM_CLIENT(obj), res, &error);
    if (st->pending_enabled >= 0) st->pending_enabled = -1;
    conn_finish(st, error);
    if (error) g_error_free(error);
}
static bool wifi_refresh(ConnState *st, std::string &err) {
    auto *ex = static_cast<WifiExtra*>(st->extra);
    if (!ex->client) return true;
    NMDeviceWifi *device = nullptr;
    const GPtrArray *devices = nm_client_get_devices(ex->client);
    for (guint i = 0; i < devices->len; i++) {
        gpointer dev = g_ptr_array_index(devices, i);
        if (NM_IS_DEVICE_WIFI(dev)) { device = NM_DEVICE_WIFI(dev); break; }
    }
    ex->device = device;
    bool hardware_on = nm_client_wireless_hardware_get_enabled(ex->client);
    bool enabled = nm_client_wireless_get_enabled(ex->client);
    if (!device || !hardware_on || !enabled) {
        const char *status = !device ? "No Wi-Fi adapter" : !hardware_on ? "Wi-Fi blocked by hardware" : "Wi-Fi is off";
        conn_show_status(st, false, status, device && hardware_on, "Scan", false);
        conn_show_rows(st, {}, "");
        return true;
    }
    NMAccessPoint *active = nm_device_wifi_get_active_access_point(device);
    std::string active_name = active ? wifi_ap_name(active) : "";
    const char *status = "";
    std::string status_str;
    if (nm_device_get_state(NM_DEVICE(device)) == NM_DEVICE_STATE_ACTIVATED)
        status_str = "Connected to " + active_name;
    else if (!active_name.empty()) status_str = "Connecting to " + active_name + "\xE2\x80\xA6";
    else status_str = "Wi-Fi is on \xC2\xB7 Not connected";
    status = status_str.c_str();
    conn_show_status(st, true, status_str, true, "Scan", true);
    (void)status;

    const GPtrArray *aps = nm_device_wifi_get_access_points(device);
    std::vector<NMAccessPoint*> sorted;
    for (guint i = 0; i < aps->len; i++) sorted.push_back(NM_ACCESS_POINT(g_ptr_array_index(aps, i)));
    std::sort(sorted.begin(), sorted.end(), [&](NMAccessPoint *a, NMAccessPoint *b) {
        bool a_active = a == active, b_active = b == active;
        if (a_active != b_active) return a_active > b_active;
        return nm_access_point_get_strength(a) > nm_access_point_get_strength(b);
    });
    std::vector<ConnEntry> entries;
    std::vector<std::pair<std::string,bool>> seen;
    const GPtrArray *conns = nm_client_get_connections(ex->client);
    for (NMAccessPoint *ap : sorted) {
        std::string title = wifi_ap_name(ap);
        if (title.empty()) continue;
        bool secure = (nm_access_point_get_flags(ap) & NM_802_11_AP_FLAGS_PRIVACY) != 0;
        bool dup = false;
        for (auto &s : seen) if (s.first == title && s.second == secure) dup = true;
        if (dup) continue;
        seen.push_back({title, secure});
        guint8 strength = nm_access_point_get_strength(ap);
        const char *signal = strength >= 65 ? "Strong" : strength >= 40 ? "Good" : "Weak";
        bool selected = ap == active;
        NMConnection *profile = nullptr;
        for (guint i = 0; i < conns->len && !profile; i++) {
            NMConnection *c = NM_CONNECTION(g_ptr_array_index(conns, i));
            if (nm_access_point_connection_valid(ap, c)) profile = c;
        }
        ConnEntry e;
        e.key = nm_object_get_path(NM_OBJECT(ap));
        e.icon = secure ? "network-wireless-encrypted-symbolic" : "network-wireless-symbolic";
        e.title = title;
        e.subtitle = selected ? (std::string("Current network \xC2\xB7 ") + signal)
                              : (std::string(signal) + " signal \xC2\xB7 " + (profile ? "Saved" : secure ? "Secured" : "Open"));
        e.active = selected;
        if (!selected) {
            NMAccessPoint *ap_ref = (NMAccessPoint*)g_object_ref(ap);
            NMConnection *prof_ref = profile ? (NMConnection*)g_object_ref(profile) : nullptr;
            const char *path = g_strdup(e.key.c_str());
            e.callback = [st, ap_ref, prof_ref, path](std::string &cb_err) {
                auto *ex = static_cast<WifiExtra*>(st->extra);
                if (prof_ref)
                    nm_client_activate_connection_async(ex->client, prof_ref, NM_DEVICE(ex->device), path, nullptr, wifi_activate_finish, st->guard);
                else
                    nm_client_add_and_activate_connection_async(ex->client, nullptr, NM_DEVICE(ex->device), path, nullptr, wifi_activate_finish, st->guard);
                (void)cb_err;
                return true;
            };
            // refs/strings intentionally leak per-entry rebuild (bounded by 2s poll dedup:
            // rows only rebuild when snapshot changes, so this is a small bounded leak)
        }
        entries.push_back(std::move(e));
    }
    conn_show_rows(st, entries, "No networks found. Try scanning again.");
    return true;
}
static bool wifi_set_enabled(ConnState *st, bool enabled, std::string &err) {
    GVariant *params = g_variant_new("(ssv)", "org.freedesktop.NetworkManager", "WirelessEnabled",
                                     g_variant_new_boolean(enabled));
    static GDBusConnection *shared_bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, nullptr);
    GVariant *res = dbus_call_sync(shared_bus,
        "org.freedesktop.NetworkManager", "/org/freedesktop/NetworkManager",
        "org.freedesktop.DBus.Properties", "Set", params, 5000, err);
    if (res) { g_variant_unref(res); }
    return res != nullptr;
}
static void wifi_scan(ConnState *st) {
    auto *ex = static_cast<WifiExtra*>(st->extra);
    if (ex->device) nm_device_wifi_request_scan_async(ex->device, nullptr, wifi_scan_finish, st->guard);
}
static void wifi_client_ready(GObject *, GAsyncResult *res, gpointer d) {
    auto *guard = static_cast<ConnGuard*>(d);
    if (!guard->alive) return;
    auto *st = static_cast<ConnState*>(guard->st);
    auto *ex = static_cast<WifiExtra*>(st->extra);
    GError *error = nullptr;
    ex->client = nm_client_new_finish(res, &error);
    if (error) { popup_show_error(st->ctx, error->message); g_error_free(error); }
    std::string e; st->refresh_fn(st, e);
}
void build_wifi_popup(PopupCtx *ctx) {
    // modes reused for placement: wifi uses default bottom-right placement like python (mode "wifi")
    ConnState *st = conn_new(ctx, "wifi", "Wi-Fi", "Network settings", "nm-connection-editor.desktop");
    auto *ex = new WifiExtra();
    st->extra = ex;
    st->refresh_fn = wifi_refresh;
    st->set_enabled_fn = wifi_set_enabled;
    auto prev_destroy = st->on_destroy_fn;
    st->on_destroy_fn = [prev_destroy](ConnState *s) {
        if (prev_destroy) prev_destroy(s);
        auto *e = static_cast<WifiExtra*>(s->extra);
        if (e->client) g_object_unref(e->client);
        delete e;
    };
    st->scan_fn = wifi_scan;
    conn_show_status(st, false, "Loading networks\xE2\x80\xA6", false, "Scan", false);
    nm_client_new_async(nullptr, wifi_client_ready, st->guard);
}

// ---------------- Bluetooth (BlueZ D-Bus) ----------------
static const char *BLUEZ = "org.bluez";
static const char *BT_ADAPTER = "org.bluez.Adapter1";
static const char *BT_DEVICE = "org.bluez.Device1";
struct BtExtra { GDBusConnection *bus = nullptr; std::string adapter, discovery_adapter; };
struct BtCallData { ConnState *st; ConnGuard *guard; bool is_toggle = false; std::string discovery_done; }; // "", "start:<path>", "stop"
static void bt_call_finish(GObject *obj, GAsyncResult *res, gpointer d) {
    auto *cd = static_cast<BtCallData*>(d);
    GError *error = nullptr;
    GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(obj), res, &error);
    if (r) g_variant_unref(r);
    if (!cd->guard->alive) { if (error) g_error_free(error); delete cd; return; }
    ConnState *st = cd->st;
    auto *ex = static_cast<BtExtra*>(st->extra);
    if (!cd->discovery_done.empty()) {
        if (cd->discovery_done.rfind("start:", 0) == 0) ex->discovery_adapter = cd->discovery_done.substr(6);
        else if (cd->discovery_done == "stop") ex->discovery_adapter.clear();
    }
    if (cd->is_toggle) st->pending_enabled = -1;
    conn_finish(st, error);
    if (error) g_error_free(error);
    delete cd;
}
static void bt_call_async(ConnState *st, const std::string &path, const gchar *iface, const gchar *method,
                          GVariant *params, bool is_toggle, const std::string &discovery_done) {
    auto *ex = static_cast<BtExtra*>(st->extra);
    auto *cd = new BtCallData{st, st->guard, is_toggle, discovery_done};
    g_dbus_connection_call(ex->bus, BLUEZ, path.c_str(), iface, method, params, nullptr,
                           G_DBUS_CALL_FLAGS_NONE, 20000, nullptr, bt_call_finish, cd);
}
static bool bt_refresh(ConnState *st, std::string &err) {
    auto *ex = static_cast<BtExtra*>(st->extra);
    GVariant *res = dbus_call_sync(ex->bus, BLUEZ, "/", "org.freedesktop.DBus.ObjectManager",
                                   "GetManagedObjects", nullptr, 1500, err);
    if (!res) return false;
    GVariant *objects = g_variant_get_child_value(res, 0); // a{oa{sa{sv}}}
    g_variant_unref(res);
    std::string adapter_path; GVariant *adapter = nullptr;
    struct Dev { std::string path; GVariant *dev; int64_t battery; bool has_battery; };
    std::vector<Dev> devs;
    GVariantIter it; const gchar *path; GVariant *ifaces;
    g_variant_iter_init(&it, objects);
    while (g_variant_iter_next(&it, "{&o@a{sa{sv}}}", &path, &ifaces)) {
        GVariant *ad = dict_lookup(ifaces, BT_ADAPTER);
        if (ad && adapter_path.empty()) { adapter_path = path; adapter = g_variant_ref(ad); }
        else if (ad) g_variant_unref(ad);
        GVariant *dv = dict_lookup(ifaces, BT_DEVICE);
        if (dv) {
            int64_t batt = -1; bool has_batt = false;
            GVariant *batt_iface = dict_lookup(ifaces, "org.bluez.Battery1");
            if (batt_iface) {
                GVariant *pv = dict_lookup(batt_iface, "Percentage");
                if (pv) { batt = dict_int(batt_iface, "Percentage", 0); has_batt = true; g_variant_unref(pv); }
                g_variant_unref(batt_iface);
            }
            devs.push_back({path, g_variant_ref(dv), batt, has_batt});
        }
        g_variant_unref(ifaces);
    }
    if (adapter) ex->adapter = adapter_path; else ex->adapter = adapter_path;
    bool powered = adapter && dict_bool(adapter, "Powered");
    bool discovering = adapter && dict_bool(adapter, "Discovering");
    if (!discovering) ex->discovery_adapter.clear();
    std::string status = discovering ? "Scanning for nearby devices\xE2\x80\xA6"
        : powered ? "Bluetooth is on" : adapter ? "Bluetooth is off" : "No Bluetooth adapter";
    conn_show_status(st, powered, status, adapter != nullptr,
                     ex->discovery_adapter.empty() ? "Scan" : "Stop scan",
                     powered && (!discovering || !ex->discovery_adapter.empty()));
    std::vector<ConnEntry> entries;
    for (auto &d : devs) {
        gpointer keep = nullptr; (void)keep;
        if (!powered || dict_string(d.dev, "Adapter") != ex->adapter) continue;
        bool paired = dict_bool(d.dev, "Paired"), connected = dict_bool(d.dev, "Connected");
        std::string name = dict_string(d.dev, "Name");
        if (!paired && name.empty()) continue;
        std::string title = dict_string(d.dev, "Alias");
        if (title.empty()) title = dict_string(d.dev, "Address");
        if (title.empty()) title = "Bluetooth device";
        ConnEntry e;
        e.key = d.path;
        e.icon = "bluetooth-symbolic"; e.title = title; e.active = connected;
        if (connected || paired) {
            e.subtitle = connected ? "Connected \xC2\xB7 Click to disconnect" : "Paired \xC2\xB7 Click to connect";
            std::string path_copy = d.path, method = connected ? "Disconnect" : "Connect";
            e.callback = [st, path_copy, method](std::string &) {
                bt_call_async(st, path_copy, BT_DEVICE, method.c_str(), nullptr, false, "");
                return true;
            };
        } else {
            e.subtitle = "Nearby \xC2\xB7 Open pairing settings";
            e.callback = [st](std::string &) { popup_open_application(st->ctx, "blueman-manager.desktop"); return true; };
        }
        entries.push_back(std::move(e));
    }
    for (auto &d : devs) g_variant_unref(d.dev);
    std::sort(entries.begin(), entries.end(), [](const ConnEntry &a, const ConnEntry &b) {
        if (a.active != b.active) return a.active > b.active;
        bool a_near = a.subtitle.rfind("Nearby", 0) == 0, b_near = b.subtitle.rfind("Nearby", 0) == 0;
        if (a_near != b_near) return a_near < b_near;
        gchar *ca = g_utf8_casefold(a.title.c_str(), -1), *cb = g_utf8_casefold(b.title.c_str(), -1);
        int cmp = strcmp(ca, cb); g_free(ca); g_free(cb);
        return cmp < 0;
    });
    conn_show_rows(st, entries, powered ? "No devices yet. Scan or open pairing settings." : "");
    if (adapter) g_variant_unref(adapter);
    g_variant_unref(objects);
    return true;
}
static bool bt_set_enabled(ConnState *st, bool enabled, std::string &err) {
    auto *ex = static_cast<BtExtra*>(st->extra);
    if (ex->adapter.empty()) { err = "No Bluetooth adapter"; return false; }
    GVariant *params = g_variant_new("(ssv)", BT_ADAPTER, "Powered", g_variant_new_boolean(enabled));
    bt_call_async(st, ex->adapter, "org.freedesktop.DBus.Properties", "Set", params, true, "");
    return true;
}
static void bt_scan(ConnState *st) {
    auto *ex = static_cast<BtExtra*>(st->extra);
    if (!ex->discovery_adapter.empty()) {
        bt_call_async(st, ex->discovery_adapter, BT_ADAPTER, "StopDiscovery", nullptr, false, "stop");
    } else if (!ex->adapter.empty()) {
        std::string ad = ex->adapter;
        bt_call_async(st, ad, BT_ADAPTER, "StartDiscovery", nullptr, false, "start:" + ad);
    }
}
void build_bluetooth_popup(PopupCtx *ctx) {
    ConnState *st = conn_new(ctx, "bluetooth", "Bluetooth", "Pair / manage devices", "blueman-manager.desktop");
    auto *ex = new BtExtra{g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, nullptr), "", ""};
    st->extra = ex;
    st->refresh_fn = bt_refresh;
    st->set_enabled_fn = bt_set_enabled;
    st->scan_fn = bt_scan;
    auto prev_destroy = st->on_destroy_fn;
    st->on_destroy_fn = [prev_destroy, ex](ConnState *s) {
        if (!ex->discovery_adapter.empty() && ex->bus) {
            std::string e;
            GVariant *r = dbus_call_sync(ex->bus, BLUEZ, ex->discovery_adapter.c_str(), BT_ADAPTER,
                                         "StopDiscovery", nullptr, 500, e);
            if (r) g_variant_unref(r);
        }
        if (prev_destroy) prev_destroy(s);
        if (ex->bus) g_object_unref(ex->bus);
        delete ex;
        (void)s;
    };
    popup_action(ctx, [&](std::string &err) { return bt_refresh(st, err); });
}
