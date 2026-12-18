#include "popup.hpp"
#include <libxapp/xapp-status-icon-monitor.h>
#include <libxapp/xapp-statusicon-interface.h>
#include <algorithm>
#include <map>
#include <regex>
#include <set>
#define CB(...) ((GCallback)(__VA_ARGS__))

struct TrayApp {
    std::string title, service, path, icon_name, menu;
    void *native = nullptr; // XAppStatusIcon* or nullptr
};
struct AppsState {
    PopupCtx *ctx; gpointer monitor = nullptr; GDBusConnection *bus = nullptr;
    GtkWidget *pages, *rows, *actions, *back, *menu_title, *scroll;
    std::string displayed, layout_sig;
    bool has_menu = false;
    std::string menu_service, menu_path;
    std::vector<std::pair<int,std::string>> history;
    guint timer = 0; bool closed = false;
};
static void apps_clear(GtkWidget *box) {
    GList *ch = gtk_container_get_children(GTK_CONTAINER(box));
    for (GList *l = ch; l; l = l->next) gtk_widget_destroy(GTK_WIDGET(l->data));
    g_list_free(ch);
}
static std::string lower_str(const std::string &s) { gchar *f = g_utf8_casefold(s.c_str(), -1); std::string o = f ? f : s; g_free(f); return o; }
static const std::set<std::string> kSystemIcons = {
    "nm-applet", "blueman", "blueman-applet", "mintreport", "process-monitor", "mintupdate.py"};

static std::vector<TrayApp> apps_tray_apps(AppsState *st) {
    std::vector<TrayApp> out;
    std::string err;
    // bridge owner for artwork
    std::string bridge;
    {
        GVariant *params = g_variant_new("(s)", "org.x.StatusNotifierWatcher");
        GVariant *r = dbus_call_sync(st->bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
            "org.freedesktop.DBus", "GetNameOwner", params, 800, err);
        if (r) { GVariant *v = g_variant_get_child_value(r, 0); bridge = g_variant_get_string(v, nullptr); g_variant_unref(v); g_variant_unref(r); }
    }
    std::map<std::string,std::string> artwork;
    if (st->monitor) {
        GList *icons = xapp_status_icon_monitor_list_icons(XAPP_STATUS_ICON_MONITOR(st->monitor));
        for (GList *l = icons; l; l = l->next) {
            gpointer icon = l->data;
            gchar *name = nullptr, *label = nullptr, *icon_name = nullptr; gboolean visible = FALSE;
            g_object_get(icon, "name", &name, "label", &label, "icon-name", &icon_name, "visible", &visible, nullptr);
            std::string sender;
            if (G_IS_DBUS_PROXY(icon)) sender = g_dbus_proxy_get_name(G_DBUS_PROXY(icon));
            std::string objpath;
            if (G_IS_DBUS_PROXY(icon)) objpath = g_dbus_proxy_get_object_path(G_DBUS_PROXY(icon));
            std::string nm = name ? name : "";
            if (!bridge.empty() && sender == bridge) {
                artwork[lower_str(nm)] = icon_name ? icon_name : "";
            } else if (!nm.empty() && visible && !kSystemIcons.count(lower_str(nm))) {
                TrayApp ta;
                ta.title = label && *label ? label : nm;
                ta.service = sender; ta.path = objpath;
                ta.icon_name = icon_name ? icon_name : "";
                ta.native = icon;
                out.push_back(ta);
            }
            g_free(name); g_free(label); g_free(icon_name);
        }
    }
    // StatusNotifierItems
    GVariant *params = g_variant_new("(ss)", "org.kde.StatusNotifierWatcher", "RegisteredStatusNotifierItems");
    GVariant *r = dbus_call_sync(st->bus, "org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher",
        "org.freedesktop.DBus.Properties", "Get", params, 800, err);
    if (!r) return out;
    GVariant *items = g_variant_get_child_value(r, 0); g_variant_unref(r);
    if (g_variant_is_of_type(items, G_VARIANT_TYPE_VARIANT)) {
        GVariant *u = g_variant_get_variant(items);
        g_variant_unref(items); items = u;
    }
    GVariantIter it; const gchar *item;
    g_variant_iter_init(&it, items);
    std::vector<std::string> item_strs;
    while (g_variant_iter_next(&it, "&s", &item)) item_strs.push_back(item);
    g_variant_unref(items);
    for (auto &full : item_strs) {
        size_t slash = full.find('/');
        std::string service = slash == std::string::npos ? full : full.substr(0, slash);
        std::string path = slash == std::string::npos ? "/StatusNotifierItem" : "/" + full.substr(slash + 1);
        GVariant *pres = dbus_call_sync(st->bus, service.c_str(), path.c_str(),
            "org.freedesktop.DBus.Properties", "GetAll",
            g_variant_new("(s)", "org.kde.StatusNotifierItem"), 800, err);
        if (!pres) continue;
        GVariant *props = g_variant_get_child_value(pres, 0); g_variant_unref(pres);
        std::string app_id = dict_string(props, "Id");
        std::string category = dict_string(props, "Category");
        std::string status = dict_string(props, "Status");
        if (category == "Hardware" || kSystemIcons.count(lower_str(app_id)) || status == "Passive") {
            g_variant_unref(props); continue;
        }
        std::string title = dict_string(props, "Title");
        if (title.empty()) {
            title = app_id;
            // strip _status_icon_<digits> suffix
            std::regex re(R"(_status_icon_\d+$)");
            title = std::regex_replace(title, re, "");
            if (title.empty()) title = service;
        }
        std::string image;
        auto ia = artwork.find(lower_str(service));
        if (ia != artwork.end()) image = ia->second;
        else { auto ib = artwork.find(lower_str(app_id)); if (ib != artwork.end()) image = ib->second; }
        if (image.empty()) image = dict_string(props, "IconName");
        if (!image.empty() && image[0] != '/' && !gtk_icon_theme_has_icon(gtk_icon_theme_get_default(), image.c_str()))
            image = lower_str(app_id);
        std::string menu = dict_string(props, "Menu");
        if (menu == "/NO_DBUSMENU") menu = "";
        out.push_back({title, service, path, image, menu, nullptr});
        g_variant_unref(props);
    }
    return out;
}
static bool apps_render_actions(AppsState *st, std::string &err);
static void apps_show_apps(AppsState *st);
static gboolean apps_refresh(gpointer d) {
    auto *st = static_cast<AppsState*>(d);
    if (st->closed) return G_SOURCE_REMOVE;
    if (st->has_menu) {
        std::string err;
        if (!apps_render_actions(st, err)) { apps_show_apps(st); popup_show_error(st->ctx, err); }
        return G_SOURCE_CONTINUE;
    }
    auto apps = apps_tray_apps(st);
    std::sort(apps.begin(), apps.end(), [](const TrayApp &a, const TrayApp &b) {
        if (lower_str(a.title) != lower_str(b.title)) return lower_str(a.title) < lower_str(b.title);
        return std::tie(a.service, a.path, a.icon_name) < std::tie(b.service, b.path, b.icon_name);
    });
    std::string sig;
    for (auto &a : apps) sig += a.title + "\x1f" + a.service + "\x1f" + a.path + "\x1f" + a.icon_name + "\x1f" + a.menu + "\x1e";
    if (sig == st->displayed) return G_SOURCE_CONTINUE;
    st->displayed = sig;
    apps_clear(st->rows);
    if (apps.empty()) gtk_box_pack_start(GTK_BOX(st->rows), label_new("No background apps in the tray.", "muted"), FALSE, FALSE, 0);
    for (auto &a : apps) {
        GtkWidget *button = gtk_button_new();
        gtk_style_context_add_class(gtk_widget_get_style_context(button), "choice");
        GtkWidget *row = box_new(10, true);
        GtkWidget *image = gtk_image_new();
        if (!a.icon_name.empty() && a.icon_name[0] == '/') {
            GFile *f = g_file_new_for_path(a.icon_name.c_str());
            GIcon *gi = g_file_icon_new(f);
            gtk_image_set_from_gicon(GTK_IMAGE(image), gi, GTK_ICON_SIZE_LARGE_TOOLBAR);
            g_object_unref(gi); g_object_unref(f);
        } else {
            gtk_image_set_from_icon_name(GTK_IMAGE(image), a.icon_name.empty() ? "application-x-executable" : a.icon_name.c_str(), GTK_ICON_SIZE_LARGE_TOOLBAR);
        }
        gtk_image_set_pixel_size(GTK_IMAGE(image), 24);
        gtk_box_pack_start(GTK_BOX(row), image, FALSE, FALSE, 0);
        GtkWidget *caption = label_new(a.title.c_str());
        gtk_label_set_max_width_chars(GTK_LABEL(caption), 27);
        gtk_label_set_ellipsize(GTK_LABEL(caption), PANGO_ELLIPSIZE_END);
        gtk_box_pack_start(GTK_BOX(row), caption, TRUE, TRUE, 0);
        gtk_box_pack_end(GTK_BOX(row), gtk_image_new_from_icon_name(a.menu.empty() ? "go-next-symbolic" : "view-more-symbolic", GTK_ICON_SIZE_MENU), FALSE, FALSE, 0);
        gtk_container_add(GTK_CONTAINER(button), row);
        auto *data = new std::tuple<AppsState*,TrayApp>{st, a};
        g_signal_connect_data(button, "clicked", CB(+[](GtkButton *, gpointer d) {
            auto *tp = static_cast<std::tuple<AppsState*,TrayApp>*>(d);
            AppsState *s = std::get<0>(*tp); TrayApp &a = std::get<1>(*tp);
            if (!a.menu.empty() && a.menu != "/") {
                s->has_menu = true; s->menu_service = a.service; s->menu_path = a.menu;
                s->history.clear(); s->layout_sig.clear();
                std::string err;
                // enter_menu(0,title) inlined via render below (AboutToShow best-effort)
                GVariant *r = dbus_call_sync(s->bus, a.service.c_str(), a.menu.c_str(),
                    "com.canonical.dbusmenu", "AboutToShow", g_variant_new("(i)", 0), 1200, err);
                if (r) g_variant_unref(r);
                s->history.push_back({0, a.title});
                std::string e2;
                if (apps_render_actions(s, e2)) {
                    gtk_stack_set_visible_child_name(GTK_STACK(s->pages), "menu");
                    gtk_widget_grab_focus(s->back);
                    gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(s->scroll)), 0);
                } else { popup_show_error(s->ctx, e2); apps_show_apps(s); }
                return;
            }
            gint x = 0, y = 0; gtk_window_get_position(GTK_WINDOW(s->ctx->win), &x, &y);
            bool done = false; std::string err2;
            if (a.native) {
                GError *e = nullptr;
                gboolean p = xapp_status_icon_interface_call_button_press_sync(
                    XAPP_STATUS_ICON_INTERFACE(a.native), x, y, 1, gtk_get_current_event_time(), 1, nullptr, &e);
                if (!p) { err2 = e ? e->message : "button press failed"; if (e) g_error_free(e); }
                else {
                    gboolean rel = xapp_status_icon_interface_call_button_release_sync(
                        XAPP_STATUS_ICON_INTERFACE(a.native), x, y, 1, gtk_get_current_event_time(), 1, nullptr, &e);
                    if (!rel) { err2 = e ? e->message : "button release failed"; if (e) g_error_free(e); }
                    else done = true;
                }
            } else {
                GVariant *r = dbus_call_sync(s->bus, a.service.c_str(), a.path.c_str(),
                    "org.kde.StatusNotifierItem", "Activate", g_variant_new("(ii)", x, y), 1000, err2);
                if (r) { g_variant_unref(r); done = true; }
            }
            if (done) popup_destroy(s->ctx); else popup_show_error(s->ctx, err2);
        }), data, [](gpointer d, GClosure *) { delete static_cast<std::tuple<AppsState*,TrayApp>*>(d); }, (GConnectFlags)0);
        gtk_box_pack_start(GTK_BOX(st->rows), button, FALSE, FALSE, 0);
    }
    gtk_widget_show_all(st->rows);
    return G_SOURCE_CONTINUE;
}
static GVariant *apps_menu_call(AppsState *st, const char *method, GVariant *params, std::string &err) {
    return dbus_call_sync(st->bus, st->menu_service.c_str(), st->menu_path.c_str(),
                          "com.canonical.dbusmenu", method, params, 1200, err);
}
static bool apps_render_actions(AppsState *st, std::string &err) {
    if (st->history.empty()) return false;
    auto [item_id, title] = st->history.back();
    GVariantBuilder fields; g_variant_builder_init(&fields, G_VARIANT_TYPE("as"));
    for (const char *f : {"label","type","visible","enabled","children-display","toggle-type","toggle-state"})
        g_variant_builder_add(&fields, "s", f);
    GVariant *params = g_variant_new("(iias)", item_id, 1, &fields);
    GVariant *res = apps_menu_call(st, "GetLayout", params, err);
    if (!res) return false;
    GVariant *layout2 = g_variant_get_child_value(res, 1);
    GVariant *items = g_variant_get_child_value(layout2, 2);
    g_variant_unref(layout2); g_variant_unref(res);
    gchar *printed = g_variant_print(items, FALSE);
    std::string sig = printed ? printed : ""; g_free(printed);
    if (sig == st->layout_sig) { g_variant_unref(items); return true; }
    st->layout_sig = sig;
    gtk_label_set_text(GTK_LABEL(st->menu_title), title.c_str());
    apps_clear(st->actions);
    GVariantIter it; GVariant *elem;
    g_variant_iter_init(&it, items);
    struct ItemData { AppsState *st; int id; };
    while (g_variant_iter_next(&it, "v", &elem)) {
        // elem is (ia{sv}av) tuple
        int ident = 0; GVariant *props = nullptr;
        if (g_variant_is_of_type(elem, G_VARIANT_TYPE("(ia{sv}av)"))) {
            ident = g_variant_get_int32(g_variant_get_child_value(elem, 0));
            props = g_variant_get_child_value(elem, 1);
        }
        if (!props) { g_variant_unref(elem); continue; }
        bool visible = dict_lookup(props, "visible") ? dict_bool(props, "visible", true) : true;
        if (visible) {
            std::string type = dict_string(props, "type");
            if (type == "separator") {
                gtk_box_pack_start(GTK_BOX(st->actions), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 0);
            } else {
                std::string raw = dict_string(props, "label");
                std::string name;
                for (size_t i = 0; i < raw.size(); i++) {
                    if (raw[i] == '_' && i + 1 < raw.size() && raw[i+1] == '_') { name += '_'; i++; }
                    else if (raw[i] == '_') continue;
                    else name += raw[i];
                }
                if (!name.empty()) {
                    bool submenu = dict_string(props, "children-display") == "submenu";
                    bool checked = dict_int(props, "toggle-state", 0) == 1;
                    GtkWidget *button = gtk_button_new();
                    GtkWidget *row = box_new(6, true);
                    GtkWidget *caption = label_new(name.c_str());
                    gtk_label_set_max_width_chars(GTK_LABEL(caption), 30);
                    gtk_label_set_ellipsize(GTK_LABEL(caption), PANGO_ELLIPSIZE_END);
                    gtk_box_pack_start(GTK_BOX(row), caption, TRUE, TRUE, 0);
                    if (submenu || checked)
                        gtk_box_pack_end(GTK_BOX(row), gtk_image_new_from_icon_name(submenu ? "go-next-symbolic" : "object-select-symbolic", GTK_ICON_SIZE_MENU), FALSE, FALSE, 0);
                    gtk_container_add(GTK_CONTAINER(button), row);
                    gtk_widget_set_name(button, name.c_str());
                    gtk_widget_set_tooltip_text(button, name.c_str());
                    gtk_widget_set_sensitive(button, dict_lookup(props, "enabled") ? dict_bool(props, "enabled", true) : TRUE);
                    if (submenu) {
                        auto *d2 = new std::tuple<AppsState*,int,std::string>{st, ident, name};
                        g_signal_connect_data(button, "clicked", CB(+[](GtkButton *, gpointer dd) {
                            auto *tp = static_cast<std::tuple<AppsState*,int,std::string>*>(dd);
                            AppsState *s = std::get<0>(*tp);
                            popup_action(s->ctx, [&](std::string &e) {
                                std::string e0;
                                GVariant *r = dbus_call_sync(s->bus, s->menu_service.c_str(), s->menu_path.c_str(),
                                    "com.canonical.dbusmenu", "AboutToShow", g_variant_new("(i)", std::get<1>(*tp)), 1200, e);
                                if (r) g_variant_unref(r);
                                s->history.push_back({std::get<1>(*tp), std::get<2>(*tp)});
                                s->layout_sig.clear();
                                return apps_render_actions(s, e);
                            });
                            if (gtk_stack_get_visible_child_name(GTK_STACK(s->pages)) &&
                                strcmp(gtk_stack_get_visible_child_name(GTK_STACK(s->pages)), "menu") == 0) {
                                gtk_widget_grab_focus(s->back);
                                gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(s->scroll)), 0);
                            }
                        }), d2, [](gpointer d, GClosure *) { delete static_cast<std::tuple<AppsState*,int,std::string>*>(d); }, (GConnectFlags)0);
                    } else {
                        auto *d3 = new std::pair<AppsState*,int>{st, ident};
                        g_signal_connect_data(button, "clicked", CB(+[](GtkButton *, gpointer dd) {
                            auto *pr = static_cast<std::pair<AppsState*,int>*>(dd);
                            AppsState *s = pr->first;
                            GVariant *args = g_variant_new("(isvu)", pr->second, "clicked",
                                g_variant_new_string(""), (guint32)gtk_get_current_event_time());
                            bool ok = popup_action(s->ctx, [&](std::string &e) {
                                std::string e2;
                                GVariant *r = dbus_call_sync(s->bus, s->menu_service.c_str(), s->menu_path.c_str(),
                                    "com.canonical.dbusmenu", "Event", args, 1200, e2);
                                if (r) g_variant_unref(r);
                                // args ownership: consumed? dbus_call_sync does not unref params; leak one variant per click is acceptable, but unref:
                                return r != nullptr;
                            });
                            if (ok) popup_destroy(s->ctx);
                        }), d3, [](gpointer d, GClosure *) { delete static_cast<std::pair<AppsState*,int>*>(d); }, (GConnectFlags)0);
                    }
                    gtk_box_pack_start(GTK_BOX(st->actions), button, FALSE, FALSE, 0);
                }
            }
        }
        g_variant_unref(props); g_variant_unref(elem);
    }
    g_variant_unref(items);
    gtk_widget_show_all(st->actions);
    return true;
}
static void apps_go_back(GtkButton *, gpointer d) {
    auto *st = static_cast<AppsState*>(d);
    if (!st->history.empty()) st->history.pop_back();
    if (!st->history.empty()) {
        st->layout_sig.clear();
        std::string e; popup_action(st->ctx, [&](std::string &err) { return apps_render_actions(st, err); });
        (void)e;
    } else apps_show_apps(st);
}
static void apps_show_apps(AppsState *st) {
    st->has_menu = false;
    gtk_stack_set_visible_child_name(GTK_STACK(st->pages), "apps");
    apps_refresh(st);
}
static void apps_destroy(GtkWidget *, gpointer d) {
    auto *st = static_cast<AppsState*>(d);
    st->closed = true;
    if (st->timer) g_source_remove(st->timer);
    if (st->bus) g_object_unref(st->bus);
    delete st;
}
void build_apps_popup(PopupCtx *ctx, gpointer status_monitor) {
    auto *st = new AppsState();
    st->ctx = ctx; st->monitor = status_monitor;
    st->bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    st->pages = GTK_WIDGET(gtk_stack_new());
    gtk_stack_set_hhomogeneous(GTK_STACK(st->pages), FALSE);
    gtk_stack_set_vhomogeneous(GTK_STACK(st->pages), FALSE);
    gtk_box_pack_start(GTK_BOX(ctx->content), st->pages, FALSE, FALSE, 0);

    GtkWidget *overview = box_new();
    gtk_box_pack_start(GTK_BOX(overview), heading_new("Background apps"), FALSE, FALSE, 0);
    GtkWidget *app_list = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(app_list), GTK_POLICY_NEVER, GTK_POLICY_EXTERNAL);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(app_list), 316);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(app_list), TRUE);
    st->rows = box_new(4);
    gtk_container_add(GTK_CONTAINER(app_list), st->rows);
    gtk_box_pack_start(GTK_BOX(overview), app_list, FALSE, FALSE, 0);
    gtk_stack_add_named(GTK_STACK(st->pages), overview, "apps");

    GtkWidget *detail = box_new(6);
    GtkWidget *header = box_new(8, true);
    st->back = gtk_button_new_from_icon_name("go-previous-symbolic", GTK_ICON_SIZE_MENU);
    gtk_style_context_add_class(gtk_widget_get_style_context(st->back), "app-menu-back");
    gtk_widget_set_tooltip_text(st->back, "Back to previous page");
    g_signal_connect_data(st->back, "clicked", G_CALLBACK(apps_go_back), st, nullptr, (GConnectFlags)0);
    gtk_box_pack_start(GTK_BOX(header), st->back, FALSE, FALSE, 0);
    st->menu_title = heading_new("");
    gtk_label_set_ellipsize(GTK_LABEL(st->menu_title), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(header), st->menu_title, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(detail), header, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(detail), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 0);
    st->scroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(st->scroll), GTK_POLICY_NEVER, GTK_POLICY_EXTERNAL);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(st->scroll), 316);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(st->scroll), TRUE);
    st->actions = box_new(0);
    gtk_widget_set_name(st->actions, "app-menu-actions");
    gtk_container_add(GTK_CONTAINER(st->scroll), st->actions);
    gtk_box_pack_start(GTK_BOX(detail), st->scroll, FALSE, FALSE, 0);
    gtk_stack_add_named(GTK_STACK(st->pages), detail, "menu");

    g_signal_connect(ctx->win, "destroy", G_CALLBACK(apps_destroy), st);
    apps_refresh(st);
    st->timer = g_timeout_add_seconds(1, apps_refresh, st);
}
