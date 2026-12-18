#include "popup.hpp"
#include <libxapp/xapp-status-icon-monitor.h>
#include <unistd.h>
#include <limits.h>
#include <libgen.h>

static const char *APP_ID_DEFAULT = "org.xfce.PanelPopups";
static std::string app_id() {
    const char *e = getenv("POPUPS_APP_ID");
    return e && *e ? e : APP_ID_DEFAULT;
}
static std::string css_path() {
    if (const char *e = getenv("POPUPS_CSS")) return e;
    char exe[PATH_MAX]; ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = 0;
        std::string dir = exe; size_t slash = dir.rfind('/');
        if (slash != std::string::npos) {
            std::string cand = dir.substr(0, slash) + "/popups.css";
            if (g_file_test(cand.c_str(), G_FILE_TEST_EXISTS)) return cand;
        }
    }
    return std::string(g_get_home_dir()) + "/.local/share/xfce-panel-popups/popups.css";
}
struct AppData { gpointer status_monitor = nullptr; std::string current_mode; };
static AppData g_data;

static bool audio_key_impl(const std::string &key) {
    std::string err, out;
    if (key == "mute" || key == "mic-mute") {
        std::string kind = key == "mute" ? "sink" : "source";
        std::string target = "@DEFAULT_" + (kind == "sink" ? std::string("SINK") : std::string("SOURCE")) + "@";
        return pulse_cmd({"set-" + kind + "-mute", target, "toggle"}, out, err);
    }
    if (!pulse_cmd({"get-default-sink"}, out, err)) { g_printerr("Audio key %s: %s\n", key.c_str(), err.c_str()); return false; }
    std::string current = out, text;
    if (!pulse_cmd({"--format=json", "list", "sinks"}, text, err)) { g_printerr("Audio key %s: %s\n", key.c_str(), err.c_str()); return false; }
    JsonNode *root = parse_json(text);
    if (!root) return false;
    JsonArray *sinks = json_node_get_array(root);
    JsonObject *device = nullptr;
    for (guint i = 0; sinks && i < json_array_get_length(sinks); i++) {
        JsonObject *d = json_array_get_object_element(sinks, i);
        const char *nm = json_object_get_string_member(d, "name");
        if (nm && current == nm) { device = d; break; }
    }
    if (device) {
        long volume = volume_of(device);
        if (key == "up") volume = MIN(MAX(100L, volume), volume + 5);
        else volume = MAX(0L, volume - 5);
        pulse_cmd({"set-sink-volume", current, std::to_string(volume) + "%"}, out, err);
    }
    json_node_free(root);
    return device != nullptr;
}
static void audio_action_activate(GSimpleAction *, GVariant *, gpointer key) {
    audio_key_impl((const char*)key);
}
static void show_popup(GtkApplication *app, const std::string &mode) {
    GtkWindow *previous = gtk_application_get_active_window(app);
    if (previous) {
        bool same = g_data.current_mode == mode;
        gtk_widget_destroy(GTK_WIDGET(previous));
        if (same) { g_data.current_mode.clear(); return; }
    }
    PopupCtx *ctx = nullptr;
    if (mode == "audio") { ctx = popup_new(app, mode, 394); build_audio_popup(ctx); }
    else if (mode == "battery") { ctx = popup_new(app, mode, 368); build_battery_popup(ctx); }
    else if (mode == "calendar") { ctx = popup_new(app, mode, 340); build_calendar_popup(ctx); }
    else if (mode == "wifi") { ctx = popup_new(app, mode, 368); build_wifi_popup(ctx); }
    else if (mode == "bluetooth") { ctx = popup_new(app, mode, 368); build_bluetooth_popup(ctx); }
    else if (mode == "media") { ctx = popup_new(app, mode, 360); build_media_popup(ctx); }
    else if (mode == "apps") { ctx = popup_new(app, mode, 264); build_apps_popup(ctx, g_data.status_monitor); }
    else if (mode == "system") { ctx = popup_new(app, mode, 344); build_system_popup(ctx); }
    else if (mode == "session") { ctx = popup_new(app, mode, 330); build_session_popup(ctx); }
    else return;
    g_data.current_mode = mode;
    gtk_widget_show_all(ctx->content);
    popup_place(ctx);
    gtk_window_present(GTK_WINDOW(ctx->win));
}
static void popup_action_activate(GSimpleAction *action, GVariant *, gpointer app) {
    std::string mode = g_action_get_name(G_ACTION(action));
    show_popup(GTK_APPLICATION(app), mode);
}
static void on_startup(GtkApplication *app, gpointer) {
    g_data.status_monitor = xapp_status_icon_monitor_new();
    GtkCssProvider *provider = gtk_css_provider_new();
    std::string css = css_path();
    GError *error = nullptr;
    if (gtk_css_provider_load_from_path(provider, css.c_str(), &error)) {
        gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(provider),
                                                  GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    }
    if (error) g_error_free(error);
    g_object_unref(provider);
    for (const char *mode : {"apps","audio","battery","calendar","wifi","bluetooth","media","system","session"}) {
        GSimpleAction *action = g_simple_action_new(mode, nullptr);
        g_signal_connect(action, "activate", G_CALLBACK(popup_action_activate), app);
        g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(action));
        g_object_unref(action);
    }
    for (const char *key : {"up", "down", "mute", "mic-mute"}) {
        std::string name = std::string("audio-") + key;
        GSimpleAction *action = g_simple_action_new(name.c_str(), nullptr);
        g_signal_connect(action, "activate", G_CALLBACK(audio_action_activate), (gpointer)key);
        g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(action));
        g_object_unref(action);
    }
    g_application_hold(G_APPLICATION(app));
}
static const char *POPUP_MODES[] = {"apps","audio","battery","calendar","wifi","bluetooth","media","system","session", nullptr};

int main(int argc, char **argv) {
    if (argc < 2) { g_printerr("Usage: %s <serve|audio-key <key>|%s>\n", argv[0], "mode"); return 1; }
    std::string mode = argv[1];
    if (mode == "audio-key") {
        if (argc < 3) return 1;
        return audio_key_impl(argv[2]) ? 0 : 1;
    }
    if (mode == "serve") {
        GtkApplication *app = gtk_application_new(app_id().c_str(), G_APPLICATION_IS_SERVICE);
        g_signal_connect(app, "startup", G_CALLBACK(on_startup), nullptr);
        int status = g_application_run(G_APPLICATION(app), 1, argv);
        g_object_unref(app);
        return status;
    }
    for (int i = 0; POPUP_MODES[i]; i++) {
        if (mode == POPUP_MODES[i]) {
            execl("/usr/bin/gapplication", "gapplication", "action", app_id().c_str(), mode.c_str(), (char*)nullptr);
            return 1;
        }
    }
    g_printerr("Unknown panel popup: %s\n", mode.c_str());
    return 1;
}
