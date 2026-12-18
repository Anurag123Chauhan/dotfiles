#include "popup.hpp"
#include <gio/gdesktopappinfo.h>

GtkWidget *label_new(const char *text, const char *style_class) {
    GtkWidget *w = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(w), 0.0f);
    if (style_class) gtk_style_context_add_class(gtk_widget_get_style_context(w), style_class);
    return w;
}
GtkWidget *heading_new(const char *title) { return label_new(title, "heading"); }

GtkWidget *box_new(int spacing, bool horizontal) {
    return gtk_box_new(horizontal ? GTK_ORIENTATION_HORIZONTAL : GTK_ORIENTATION_VERTICAL, spacing);
}
GtkWidget *card_new(int spacing) {
    GtkWidget *w = box_new(spacing);
    gtk_style_context_add_class(gtk_widget_get_style_context(w), "card");
    return w;
}

GtkWidget *choice_new(const char *icon, const char *title, const char *subtitle, bool active) {
    GtkWidget *button = gtk_button_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(button), "choice");
    if (active) gtk_style_context_add_class(gtk_widget_get_style_context(button), "selected");
    GtkWidget *row = box_new(10, true);
    GtkWidget *img = gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_MENU);
    gtk_box_pack_start(GTK_BOX(row), img, FALSE, FALSE, 0);
    GtkWidget *text = box_new(2);
    GtkWidget *name = label_new(title);
    gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(text), name, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(text), label_new(subtitle, "muted"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), text, TRUE, TRUE, 0);
    gtk_container_add(GTK_CONTAINER(button), row);
    return button;
}

static gboolean on_key_press(GtkWidget *widget, GdkEventKey *event, gpointer data) {
    auto *ctx = static_cast<PopupCtx*>(data);
    if (event->keyval == GDK_KEY_Escape) {
        if (ctx->on_escape && ctx->on_escape()) return TRUE;
        popup_destroy(ctx);
        return TRUE;
    }
    (void)widget;
    return FALSE;
}
static gboolean on_focus_out(GtkWidget *, GdkEventFocus *, gpointer data) {
    popup_destroy(static_cast<PopupCtx*>(data));
    return FALSE;
}
static void on_window_destroy(GtkWidget *, gpointer data) {
    delete static_cast<PopupCtx*>(data);
}

PopupCtx *popup_new(GtkApplication *app, const std::string &mode, int width) {
    auto *ctx = new PopupCtx();
    ctx->app = app; ctx->mode = mode;
    char title[128];
    std::string cap = mode;
    if (!cap.empty()) cap[0] = g_ascii_toupper(cap[0]);
    g_snprintf(title, sizeof(title), "Panel %s", cap.c_str());
    ctx->win = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(ctx->win), title);
    gtk_widget_set_name(ctx->win, "panel-popup");
    gtk_window_set_decorated(GTK_WINDOW(ctx->win), FALSE);
    gtk_window_set_resizable(GTK_WINDOW(ctx->win), FALSE);
    gtk_window_set_keep_above(GTK_WINDOW(ctx->win), TRUE);
    gtk_window_set_skip_taskbar_hint(GTK_WINDOW(ctx->win), TRUE);
    gtk_window_set_skip_pager_hint(GTK_WINDOW(ctx->win), TRUE);
    gtk_window_stick(GTK_WINDOW(ctx->win));
    if (GdkVisual *visual = gdk_screen_get_rgba_visual(gtk_widget_get_screen(ctx->win)))
        gtk_widget_set_visual(ctx->win, visual);
    gtk_widget_set_app_paintable(ctx->win, TRUE);
    g_signal_connect(ctx->win, "key-press-event", G_CALLBACK(on_key_press), ctx);
    g_signal_connect(ctx->win, "focus-out-event", G_CALLBACK(on_focus_out), ctx);
    g_signal_connect(ctx->win, "destroy", G_CALLBACK(on_window_destroy), ctx);

    ctx->content = box_new();
    gtk_widget_set_name(ctx->content, "popup-content");
    gtk_widget_set_size_request(ctx->content, width, -1);
    gtk_container_add(GTK_CONTAINER(ctx->win), ctx->content);
    ctx->error = label_new("", "error");
    gtk_label_set_line_wrap(GTK_LABEL(ctx->error), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(ctx->error), 44);
    gtk_widget_set_no_show_all(ctx->error, TRUE);
    gtk_box_pack_end(GTK_BOX(ctx->content), ctx->error, FALSE, FALSE, 0);
    g_object_set_data(G_OBJECT(ctx->win), "popup-ctx", ctx);
    return ctx;
}

void popup_place(PopupCtx *ctx) {
    GdkDisplay *display = gtk_widget_get_display(ctx->win);
    GdkSeat *seat = gdk_display_get_default_seat(display);
    GdkDevice *pointer = gdk_seat_get_pointer(seat);
    gint x = 0, y = 0;
    gdk_device_get_position(pointer, nullptr, &x, &y);
    GdkMonitor *monitor = gdk_display_get_monitor_at_point(display, x, y);
    if (!monitor) return;
    GdkRectangle area; gdk_monitor_get_workarea(monitor, &area);
    gint width = 0; gtk_widget_get_preferred_width(ctx->win, nullptr, &width);
    if (ctx->mode == "apps") {
        x = MIN(x - width / 2, area.x + area.width - width);
        if (y > area.y + area.height / 2) {
            gint height = 0; gtk_widget_get_preferred_height(ctx->win, nullptr, &height);
            gtk_window_move(GTK_WINDOW(ctx->win), MAX(area.x, x), area.y + area.height - height - 4);
            return;
        }
    } else if (ctx->mode == "calendar" || ctx->mode == "media") {
        x = area.x + (area.width - width) / 2;
    } else if (ctx->mode == "system") {
        x = area.x + 8;
    } else {
        x = area.x + area.width - width - 10;
    }
    gtk_window_move(GTK_WINDOW(ctx->win), MAX(area.x, x), area.y + 3);
}

static std::string first_line(const std::string &s) {
    std::string t = trim(s);
    size_t nl = t.find('\n');
    std::string line = nl == std::string::npos ? t : t.substr(0, nl);
    return line.empty() ? std::string("This action failed.") : line;
}
void popup_show_error(PopupCtx *ctx, const std::string &detail) {
    gtk_label_set_text(GTK_LABEL(ctx->error), first_line(detail).c_str());
    gtk_widget_show(ctx->error);
}
void popup_hide_error(PopupCtx *ctx) { gtk_widget_hide(ctx->error); }

bool popup_action(PopupCtx *ctx, const std::function<bool(std::string &)> &fn) {
    std::string err;
    if (!fn(err)) { popup_show_error(ctx, err); return false; }
    popup_hide_error(ctx);
    return true;
}

bool popup_open_application(PopupCtx *ctx, const gchar *desktop_id) {
    GDesktopAppInfo *desktop = g_desktop_app_info_new(desktop_id);
    if (!desktop) return false;
    bool ok = popup_action(ctx, [&](std::string &err) {
        GError *e = nullptr;
        gboolean launched = g_app_info_launch(G_APP_INFO(desktop), nullptr, nullptr, &e);
        if (!launched) { err = e ? e->message : "launch failed"; if (e) g_error_free(e); }
        return launched;
    });
    g_object_unref(desktop);
    if (ok) popup_destroy(ctx);
    return ok;
}

bool popup_launch_command(PopupCtx *ctx, const std::vector<std::string> &args) {
    bool ok = popup_action(ctx, [&](std::string &err) {
        if (!spawn_detached(args)) { err = "Could not start command"; return false; }
        return true;
    });
    if (ok) popup_destroy(ctx);
    return ok;
}

void popup_destroy(PopupCtx *ctx) {
    if (ctx && ctx->win && GTK_IS_WIDGET(ctx->win)) gtk_widget_destroy(ctx->win);
}
