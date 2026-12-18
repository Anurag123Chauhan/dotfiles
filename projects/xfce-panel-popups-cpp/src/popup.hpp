#pragma once
// Popup window shell ported from popups.py Popup class + widget helpers.
#include "common.hpp"
#include <gtk/gtk.h>
#include <functional>
#include <string>

struct PopupCtx {
    GtkApplication *app = nullptr;
    GtkWidget *win = nullptr;      // GtkWindow (undecorated popup)
    GtkWidget *content = nullptr;  // vertical box, width requested
    GtkWidget *error = nullptr;    // error label (packed end, hidden)
    std::string mode;
    std::function<bool()> on_escape = nullptr; // session popup confirm-page override
};

GtkWidget *label_new(const char *text, const char *style_class = nullptr);
GtkWidget *heading_new(const char *title);
GtkWidget *box_new(int spacing = 8, bool horizontal = false);
GtkWidget *card_new(int spacing = 6);
// python: choice(icon,title,subtitle,active) -> GtkButton with icon+two-line text
GtkWidget *choice_new(const char *icon, const char *title, const char *subtitle, bool active);

PopupCtx *popup_new(GtkApplication *app, const std::string &mode, int width);
void popup_place(PopupCtx *ctx);
void popup_show_error(PopupCtx *ctx, const std::string &detail);
void popup_hide_error(PopupCtx *ctx);
// python: Popup.action(cb,*args): run, on exception show_error + false, else hide error + true.
bool popup_action(PopupCtx *ctx, const std::function<bool(std::string &)> &fn);
bool popup_open_application(PopupCtx *ctx, const gchar *desktop_id);
bool popup_launch_command(PopupCtx *ctx, const std::vector<std::string> &args);
void popup_destroy(PopupCtx *ctx);

// Per-popup builders (each packs its UI into ctx->content)
void build_audio_popup(PopupCtx *ctx);
void build_battery_popup(PopupCtx *ctx);
void build_calendar_popup(PopupCtx *ctx);
void build_wifi_popup(PopupCtx *ctx);
void build_bluetooth_popup(PopupCtx *ctx);
void build_media_popup(PopupCtx *ctx);
void build_apps_popup(PopupCtx *ctx, gpointer status_monitor);
void build_system_popup(PopupCtx *ctx);
void build_session_popup(PopupCtx *ctx);
