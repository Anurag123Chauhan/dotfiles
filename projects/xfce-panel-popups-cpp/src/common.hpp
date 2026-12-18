#pragma once
// Shared helpers ported from popups.py: subprocess commands (pactl etc.),
// PulseAudio JSON volume parsing (json-glib), and synchronous D-Bus calls.
#include <gio/gio.h>
#include <glib.h>
#include <json-glib/json-glib.h>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

inline std::string trim(const std::string &s) {
    size_t a = 0; while (a < s.size() && g_ascii_isspace(s[a])) a++;
    size_t b = s.size(); while (b > a && g_ascii_isspace(s[b - 1])) b--;
    return s.substr(a, b - a);
}

// Synchronous command, python: subprocess.run(args, check=True, capture_output=True, timeout=3)
// Returns stdout (untrimmed). On failure returns false and sets err (stderr first line source).
inline bool run_command(const std::vector<std::string> &args, std::string &out, std::string &err) {
    std::vector<gchar*> argv;
    for (auto &a : args) argv.push_back(const_cast<gchar*>(a.c_str()));
    argv.push_back(nullptr);
    gchar *stdout_data = nullptr, *stderr_data = nullptr;
    gint status = 0;
    GError *error = nullptr;
    auto start = g_get_monotonic_time();
    gboolean ok = g_spawn_sync(nullptr, argv.data(), nullptr, G_SPAWN_SEARCH_PATH,
                               nullptr, nullptr, &stdout_data, &stderr_data, &status, &error);
    double elapsed = (g_get_monotonic_time() - start) / 1e6;
    if (ok && stdout_data) out = stdout_data;
    if (!ok || !WIFEXITED(status) || WEXITSTATUS(status) != 0 || elapsed > 3.0) {
        err = stderr_data ? stderr_data : (error ? error->message : "command failed");
        if (error) g_error_free(error);
        g_free(stdout_data); g_free(stderr_data);
        return false;
    }
    g_free(stdout_data); g_free(stderr_data);
    return true;
}

inline bool pulse_cmd(const std::vector<std::string> &args, std::string &out, std::string &err) {
    std::vector<std::string> full{"pactl"};
    full.insert(full.end(), args.begin(), args.end());
    return run_command(full, out, err) && (out = trim(out), true);
}

// Fire-and-forget spawn (python: subprocess.Popen). Returns false on failure.
inline bool spawn_detached(const std::vector<std::string> &args) {
    std::vector<gchar*> argv;
    for (auto &a : args) argv.push_back(const_cast<gchar*>(a.c_str()));
    argv.push_back(nullptr);
    GError *error = nullptr;
    gboolean ok = g_spawn_async(nullptr, argv.data(), nullptr, G_SPAWN_SEARCH_PATH,
                                nullptr, nullptr, nullptr, &error);
    if (!ok && error) g_error_free(error);
    return ok;
}

inline bool command_ok(const std::vector<std::string> &args, std::string &err) {
    std::string out; return run_command(args, out, err);
}

// python: round(x) uses banker's rounding -> nearbyint/llrint matches.
inline long volume_of(JsonObject *device) {
    long best = 0; bool any = false;
    JsonObject *vol = device ? json_object_get_object_member(device, "volume") : nullptr;
    if (!vol) return 0;
    JsonObjectIter iter; const gchar *key; JsonNode *val;
    json_object_iter_init(&iter, vol);
    while (json_object_iter_next(&iter, &key, &val)) {
        JsonObject *ch = json_node_get_object(val);
        if (!ch) continue;
        double v = json_object_get_double_member(ch, "value") * 100.0 / 65536.0;
        long r = std::llrint(v);
        if (!any || r > best) { best = r; any = true; }
    }
    return any ? best : 0;
}

// Parse JSON text into a JsonNode (caller owns). nullptr on error.
inline JsonNode *parse_json(const std::string &text) {
    JsonParser *p = json_parser_new();
    GError *error = nullptr;
    if (!json_parser_load_from_data(p, text.c_str(), -1, &error)) {
        if (error) g_error_free(error);
        g_object_unref(p); return nullptr;
    }
    JsonNode *root = json_parser_get_root(p); // owned by parser
    JsonNode *copy = root ? json_node_copy(root) : nullptr;
    g_object_unref(p);
    return copy;
}

// Synchronous D-Bus method call. Returns GVariant* (transfer full) or nullptr + err.
inline GVariant *dbus_call_sync(GDBusConnection *bus, const gchar *service, const gchar *path,
                                const gchar *iface, const gchar *method, GVariant *params,
                                gint timeout_ms, std::string &err) {
    GError *error = nullptr;
    GVariant *res = g_dbus_connection_call_sync(bus, service, path, iface, method, params,
        nullptr, G_DBUS_CALL_FLAGS_NONE, timeout_ms, nullptr, &error);
    if (!res) { err = error ? error->message : "dbus call failed"; if (error) g_error_free(error); }
    return res;
}

// python: properties(bus, service, path, interface) -> GetAll unpack dict (a{sv})
inline GVariant *dbus_properties(GDBusConnection *bus, const gchar *service, const gchar *path,
                                 const gchar *iface, gint timeout_ms, std::string &err) {
    GVariant *params = g_variant_new("(s)", iface);
    GVariant *res = dbus_call_sync(bus, service, path, "org.freedesktop.DBus.Properties",
                                   "GetAll", params, timeout_ms, err);
    if (!res) return nullptr;
    GVariant *dict = g_variant_get_child_value(res, 0); // a{sv}
    g_variant_unref(res);
    return dict;
}

// Helpers to read a{sv} dicts. g_variant_lookup_value returns a 'v'-wrapped
// value; unbox it so callers always get the real string/number/dict/array.
inline GVariant *dict_lookup(GVariant *dict, const gchar *key) {
    if (!dict) return nullptr;
    GVariant *v = g_variant_lookup_value(dict, key, nullptr);
    if (v && g_variant_is_of_type(v, G_VARIANT_TYPE_VARIANT)) {
        GVariant *u = g_variant_get_variant(v);
        g_variant_unref(v);
        return u;
    }
    return v;
}
inline std::string dict_string(GVariant *dict, const gchar *key, const char *def = "") {
    GVariant *v = dict_lookup(dict, key);
    if (!v) return def;
    const gchar *s = g_variant_get_string(v, nullptr);
    std::string out = s ? s : def; g_variant_unref(v); return out;
}
inline double dict_double(GVariant *dict, const gchar *key, double def = 0) {
    GVariant *v = dict_lookup(dict, key);
    if (!v) return def;
    double out = g_variant_get_double(v); g_variant_unref(v); return out;
}
inline int64_t dict_int(GVariant *dict, const gchar *key, int64_t def = 0) {
    GVariant *v = dict_lookup(dict, key);
    if (!v) return def;
    int64_t out; 
    const gchar *t = g_variant_get_type_string(v);
    if (strcmp(t, "x") == 0) out = g_variant_get_int64(v);
    else if (strcmp(t, "y") == 0) out = g_variant_get_byte(v);
    else if (strcmp(t, "q") == 0) out = g_variant_get_uint16(v);
    else if (strcmp(t, "n") == 0) out = g_variant_get_int16(v);
    else if (strcmp(t, "u") == 0) out = g_variant_get_uint32(v);
    else if (strcmp(t, "i") == 0) out = g_variant_get_int32(v);
    else if (strcmp(t, "t") == 0) out = (int64_t)g_variant_get_uint64(v);
    else if (strcmp(t, "d") == 0) out = (int64_t)g_variant_get_double(v);
    else if (strcmp(t, "b") == 0) out = g_variant_get_boolean(v) ? 1 : 0;
    else out = def;
    g_variant_unref(v); return out;
}
inline bool dict_bool(GVariant *dict, const gchar *key, bool def = false) {
    GVariant *v = dict_lookup(dict, key);
    if (!v) return def;
    bool out = g_variant_get_boolean(v); g_variant_unref(v); return out;
}

inline bool read_file(const std::string &path, std::string &out) {
    gchar *data = nullptr; gsize len = 0; GError *e = nullptr;
    if (!g_file_get_contents(path.c_str(), &data, &len, &e)) { if (e) g_error_free(e); return false; }
    out.assign(data, len); g_free(data); return true;
}
