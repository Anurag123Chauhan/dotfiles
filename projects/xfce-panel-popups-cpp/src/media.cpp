#include "popup.hpp"
#include <algorithm>
#include <map>
#include <regex>
#include <thread>

static const char *MPRIS_PATH = "/org/mpris/MediaPlayer2";
static const char *MPRIS_PLAYER = "org.mpris.MediaPlayer2.Player";

struct MediaState {
    PopupCtx *ctx; GDBusConnection *bus = nullptr;
    GtkWidget *art, *track, *artist, *clock, *seek, *lyrics;
    std::map<std::string, GtkWidget*> buttons;
    std::string player, art_uri;
    std::string track_id_str; // object path string, empty if none
    std::string track_key;    // player|trackid|title|artist|album joined with \x1f
    std::vector<double> times;
    int active_line = -1;
    int playing = -1; // -1 unknown, 0 paused, 1 playing
    guint timer = 0;
    bool closed = false;
    static std::map<std::string, std::pair<gint64,std::string>> lyrics_cache;
};
std::map<std::string, std::pair<gint64,std::string>> MediaState::lyrics_cache;

static void media_set_lyrics(MediaState *st, const std::string &text) {
    std::vector<std::pair<double,std::string>> timed;
    std::istringstream iss(text); std::string line;
    std::regex stamp_re(R"(\[(\d+):(\d+(?:\.\d+)?)\])");
    while (std::getline(iss, line)) {
        auto begin = std::sregex_iterator(line.begin(), line.end(), stamp_re);
        auto end = std::sregex_iterator();
        if (begin == end) continue;
        size_t last = line.rfind(']');
        std::string clean = last == std::string::npos ? line : trim(line.substr(last + 1));
        for (auto it = begin; it != end; ++it) {
            double m = std::stoi((*it)[1].str()), s = std::stod((*it)[2].str());
            timed.push_back({m * 60 + s, clean});
        }
    }
    std::sort(timed.begin(), timed.end(), [](auto &a, auto &b) { return a.first < b.first; });
    st->times.clear(); for (auto &t : timed) st->times.push_back(t.first);
    std::string joined;
    if (!timed.empty()) { for (size_t i = 0; i < timed.size(); i++) { if (i) joined += "\n"; joined += timed[i].second; } }
    else joined = text;
    GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(st->lyrics));
    gtk_text_buffer_set_text(buf, joined.c_str(), -1);
    st->active_line = -1;
}
struct LyricsJob { MediaState *st; std::string key, title, artist, album; std::string song_key; };
static gboolean lyrics_finish(gpointer d) {
    auto *job = static_cast<LyricsJob*>(d);
    MediaState *st = job->st;
    // text/ttl stashed in job fields repurposed below via globals-free approach:
    // job->title holds fetched text, job->artist holds ttl as string
    long ttl = atol(job->artist.c_str());
    if (MediaState::lyrics_cache.size() >= 128)
        MediaState::lyrics_cache.erase(MediaState::lyrics_cache.begin());
    MediaState::lyrics_cache[job->song_key] = {g_get_monotonic_time() / 1000000 + ttl, job->title};
    if (!st->closed && st->track_key == job->key) media_set_lyrics(st, job->title);
    delete job;
    return G_SOURCE_REMOVE;
}
static bool media_find_lyrics(MediaState *st, const std::string &title, const std::string &artist, const std::string &album) {
    std::string song_key = title + "\x1f" + artist + "\x1f" + album;
    auto it = MediaState::lyrics_cache.find(song_key);
    if (it != MediaState::lyrics_cache.end() && it->second.first > g_get_monotonic_time() / 1000000) {
        media_set_lyrics(st, it->second.second);
        return true;
    }
    media_set_lyrics(st, "Looking up lyrics\xE2\x80\xA6");
    auto *job = new LyricsJob{st, st->track_key, title, artist, album, song_key};
    std::string key_copy = st->track_key;
    std::thread([job, title, artist, album, key_copy]() {
        std::string text; long ttl = 3600;
        std::vector<std::string> args = {"curl", "-s", "--max-time", "7", "-A", "xfce-panel-popups/1.0"};
        std::string url = "https://lrclib.net/api/get?track_name=" + 
            std::string(g_uri_escape_string(title.c_str(), nullptr, TRUE)) +
            "&artist_name=" + std::string(g_uri_escape_string(artist.c_str(), nullptr, TRUE));
        if (!album.empty()) url += "&album_name=" + std::string(g_uri_escape_string(album.c_str(), nullptr, TRUE));
        args.push_back(url);
        std::string out, err;
        if (run_command(args, out, err) && !out.empty()) {
            if (JsonNode *root = parse_json(out)) {
                JsonObject *o = json_node_get_object(root);
                const char *synced = o ? json_object_get_string_member(o, "syncedLyrics") : nullptr;
                const char *plain = o ? json_object_get_string_member(o, "plainLyrics") : nullptr;
                text = synced && *synced ? synced : plain && *plain ? plain : "No lyrics for this track.";
                json_node_free(root);
            } else text = "Couldn\xE2\x80\x99t reach the lyrics service.";
        } else {
            // Distinguish 404-ish empty responses approximately: curl -s succeeded with {} -> not found
            JsonNode *root = out.empty() ? nullptr : parse_json(out);
            if (root) { text = "No lyrics found for this track."; ttl = 300; json_node_free(root); }
            else { text = "Couldn\xE2\x80\x99t reach the lyrics service."; ttl = 10; }
        }
        job->title = text; job->artist = std::to_string(ttl); job->key = key_copy;
        g_idle_add(lyrics_finish, job);
    }).detach();
    return true;
}
static void media_control(MediaState *st, const std::string &method) {
    if (st->player.empty()) return;
    popup_action(st->ctx, [&](std::string &err) {
        GVariant *r = dbus_call_sync(st->bus, st->player.c_str(), MPRIS_PATH, MPRIS_PLAYER,
                                     method.c_str(), nullptr, 1500, err);
        if (r) g_variant_unref(r);
        return r != nullptr;
    });
}
struct MediaBtn { MediaState *st; std::string method; };
static void media_btn_clicked(GtkButton *, gpointer d) {
    auto *b = static_cast<MediaBtn*>(d);
    media_control(b->st, b->method);
}
static gboolean media_seek(GtkRange *, GtkScrollType, gdouble value, gpointer d) {
    auto *st = static_cast<MediaState*>(d);
    if (!st->player.empty() && !st->track_id_str.empty()) {
        std::string err;
        GVariant *params = g_variant_new("(ox)", st->track_id_str.c_str(), (gint64)(value * 1000000));
        GVariant *r = dbus_call_sync(st->bus, st->player.c_str(), MPRIS_PATH, MPRIS_PLAYER,
                                     "SetPosition", params, 1500, err);
        if (r) g_variant_unref(r);
    }
    return FALSE;
}
static bool media_refresh(MediaState *st, std::string &err) {
    GVariant *names_res = dbus_call_sync(st->bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "ListNames", nullptr, 1000, err);
    if (!names_res) return false;
    GVariant *names = g_variant_get_child_value(names_res, 0); g_variant_unref(names_res);
    std::vector<std::string> cand_names;
    GVariantIter it; const gchar *name;
    g_variant_iter_init(&it, names);
    while (g_variant_iter_next(&it, "&s", &name))
        if (g_str_has_prefix(name, "org.mpris.MediaPlayer2.")) cand_names.push_back(name);
    g_variant_unref(names);
    std::sort(cand_names.begin(), cand_names.end());
    std::string best_name, best_status; GVariant *best_state = nullptr; int best_rank = -1;
    for (auto &n : cand_names) {
        std::string e2;
        GVariant *state = dbus_properties(st->bus, n.c_str(), MPRIS_PATH, MPRIS_PLAYER, 1000, e2);
        if (!state) continue;
        std::string status = dict_string(state, "PlaybackStatus");
        int rank = status == "Playing" ? 2 : status == "Paused" ? 1 : 0;
        bool prefer_self = n == st->player;
        if (rank > best_rank || (rank == best_rank && prefer_self)) {
            if (best_state) g_variant_unref(best_state);
            best_state = state; best_name = n; best_status = status; best_rank = rank;
        } else g_variant_unref(state);
    }
    st->player = best_name;
    GVariant *state = best_state; // may be nullptr -> empty dict semantics
    auto sget = [&](const char *k) -> std::string { return state ? dict_string(state, k) : ""; };
    GVariant *metadata = state ? dict_lookup(state, "Metadata") : nullptr;
    std::string title = metadata ? dict_string(metadata, "xesam:title") : "";
    std::string track = !title.empty() ? title : (st->player.empty() ? "No active player" : "No track selected");
    std::string artist;
    if (metadata) {
        GVariant *artists = dict_lookup(metadata, "xesam:artist");
        if (artists) {
            GVariantIter ait; const gchar *a;
            g_variant_iter_init(&ait, artists);
            while (g_variant_iter_next(&ait, "&s", &a)) { if (!artist.empty()) artist += ", "; artist += a; }
            g_variant_unref(artists);
        }
    }
    bool playing = sget("PlaybackStatus") == "Playing";
    gtk_label_set_text(GTK_LABEL(st->track), track.c_str());
    gtk_label_set_text(GTK_LABEL(st->artist),
        (!artist.empty() ? artist : (!sget("PlaybackStatus").empty() ? sget("PlaybackStatus") : "Start music or a video to control it here")).c_str());
    int playing_i = playing ? 1 : 0;
    if (st->playing != playing_i) {
        GtkWidget *btn = st->buttons["PlayPause"];
        gtk_button_set_image(GTK_BUTTON(btn), gtk_image_new_from_icon_name(
            playing ? "media-playback-pause-symbolic" : "media-playback-start-symbolic", GTK_ICON_SIZE_MENU));
        gtk_widget_set_tooltip_text(btn, playing ? "Pause" : "Play");
        st->playing = playing_i;
    }
    std::string art_uri = metadata ? dict_string(metadata, "mpris:artUrl") : "";
    if (art_uri != st->art_uri) {
        st->art_uri = art_uri;
        if (!art_uri.empty()) {
            GFile *f = g_file_new_for_uri(art_uri.c_str());
            GIcon *gicon = g_file_icon_new(f);
            gtk_image_set_from_gicon(GTK_IMAGE(st->art), gicon, GTK_ICON_SIZE_DIALOG);
            g_object_unref(gicon); g_object_unref(f);
        } else gtk_image_set_from_icon_name(GTK_IMAGE(st->art), "audio-x-generic", GTK_ICON_SIZE_DIALOG);
    }
    st->track_id_str = metadata ? dict_string(metadata, "mpris:trackid") : "";
    long long length = metadata && state ? 0 : 0;
    length = metadata ? dict_int(metadata, "mpris:length", 0) / 1000000 : 0;
    long long pos = state ? dict_int(state, "Position", 0) / 1000000 : 0;
    if (length < 0) length = 0; if (pos < 0) pos = 0;
    char clockbuf[64];
    if (length) g_snprintf(clockbuf, sizeof(clockbuf), "%lld:%02lld / %lld:%02lld", pos/60, pos%60, length/60, length%60);
    else g_snprintf(clockbuf, sizeof(clockbuf), "%s", sget("PlaybackStatus").empty() ? "\xE2\x80\x94" : sget("PlaybackStatus").c_str());
    gtk_label_set_text(GTK_LABEL(st->clock), clockbuf);
    gtk_range_set_range(GTK_RANGE(st->seek), 0, MAX(length, 1));
    gtk_range_set_value(GTK_RANGE(st->seek), pos);
    bool can_seek = length && !st->track_id_str.empty() && state && dict_bool(state, "CanSeek");
    gtk_widget_set_sensitive(st->seek, can_seek);
    std::string album = metadata ? dict_string(metadata, "xesam:album") : "";
    std::string key = st->player + "\x1f" + st->track_id_str + "\x1f" + title + "\x1f" + artist + "\x1f" + album;
    if (key != st->track_key) {
        st->track_key = key;
        std::string as_text = metadata ? dict_string(metadata, "xesam:asText") : "";
        if (!as_text.empty()) media_set_lyrics(st, as_text);
        else if (!artist.empty() && !title.empty()) media_find_lyrics(st, title, artist, album);
        else media_set_lyrics(st, "Waiting for track information.");
    }
    if (!st->times.empty()) {
        int current = (int)(std::upper_bound(st->times.begin(), st->times.end(), (double)pos) - st->times.begin()) - 1;
        if (current != st->active_line) {
            GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(st->lyrics));
            gtk_text_buffer_remove_tag_by_name(buf, "current", nullptr, nullptr);
            st->active_line = current;
            if (current >= 0) {
                GtkTextIter start; gtk_text_buffer_get_iter_at_line(buf, &start, current);
                GtkTextIter end = start; gtk_text_iter_forward_line(&end);
                gtk_text_buffer_apply_tag_by_name(buf, "current", &start, &end);
                gtk_text_view_scroll_to_iter(GTK_TEXT_VIEW(st->lyrics), &start, 0.15, TRUE, 0.0, 0.35);
            }
        }
    }
    gtk_widget_set_sensitive(st->buttons["PlayPause"], state ? dict_bool(state, playing ? "CanPause" : "CanPlay") : FALSE);
    gtk_widget_set_sensitive(st->buttons["Previous"], state ? dict_bool(state, "CanGoPrevious") : FALSE);
    gtk_widget_set_sensitive(st->buttons["Next"], state ? dict_bool(state, "CanGoNext") : FALSE);
    if (metadata) g_variant_unref(metadata);
    if (state) g_variant_unref(state);
    return true;
}
static gboolean media_update(gpointer d) {
    auto *st = static_cast<MediaState*>(d);
    popup_action(st->ctx, [&](std::string &err) { return media_refresh(st, err); });
    return G_SOURCE_CONTINUE;
}
static void media_destroy(GtkWidget *, gpointer d) {
    auto *st = static_cast<MediaState*>(d);
    st->closed = true; st->track_key.clear();
    if (st->timer) g_source_remove(st->timer);
    if (st->bus) g_object_unref(st->bus);
    // st intentionally leaked: in-flight lyrics thread idle-callback may still reference it
    // (it checks closed/track_key). One small struct per media popup open.
}
void build_media_popup(PopupCtx *ctx) {
    auto *st = new MediaState();
    st->ctx = ctx; st->bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    gtk_box_pack_start(GTK_BOX(ctx->content), heading_new("Media"), FALSE, FALSE, 0);
    GtkWidget *player_card = card_new(10);
    gtk_orientable_set_orientation(GTK_ORIENTABLE(player_card), GTK_ORIENTATION_HORIZONTAL);
    gtk_box_pack_start(GTK_BOX(ctx->content), player_card, FALSE, FALSE, 0);
    st->art = gtk_image_new();
    gtk_image_set_pixel_size(GTK_IMAGE(st->art), 78);
    gtk_widget_set_size_request(st->art, 80, 80);
    gtk_box_pack_start(GTK_BOX(player_card), st->art, FALSE, FALSE, 0);
    GtkWidget *details = box_new(3);
    gtk_box_pack_start(GTK_BOX(player_card), details, TRUE, TRUE, 0);
    st->track = label_new("", "heading");
    st->artist = label_new("", "muted");
    for (GtkWidget *w : {st->track, st->artist}) {
        gtk_label_set_ellipsize(GTK_LABEL(w), PANGO_ELLIPSIZE_END);
        gtk_label_set_max_width_chars(GTK_LABEL(w), 23);
        gtk_box_pack_start(GTK_BOX(details), w, FALSE, FALSE, 0);
    }
    st->clock = label_new("", "muted");
    gtk_box_pack_start(GTK_BOX(details), st->clock, FALSE, FALSE, 0);
    st->seek = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 1, 1);
    gtk_scale_set_draw_value(GTK_SCALE(st->seek), FALSE);
    AtkObject *atk = gtk_widget_get_accessible(st->seek);
    atk_object_set_name(atk, "Playback position");
    g_signal_connect(st->seek, "change-value", G_CALLBACK(media_seek), st);
    gtk_box_pack_start(GTK_BOX(details), st->seek, FALSE, FALSE, 0);
    GtkWidget *controls = box_new(4, true);
    const std::pair<const char*,const char*> btns[] = {
        {"Previous", "skip-backward"}, {"PlayPause", "playback-start"}, {"Next", "skip-forward"}};
    for (auto &b : btns) {
        std::string icon = std::string("media-") + b.second + "-symbolic";
        GtkWidget *button = gtk_button_new_from_icon_name(icon.c_str(), GTK_ICON_SIZE_MENU);
        gtk_widget_set_tooltip_text(button, b.first);
        gtk_style_context_add_class(gtk_widget_get_style_context(button), "footer");
        auto *bd = new MediaBtn{st, b.first};
        g_signal_connect_data(button, "clicked", G_CALLBACK(media_btn_clicked), bd,
                              [](gpointer d, GClosure *) { delete static_cast<MediaBtn*>(d); }, (GConnectFlags)0);
        gtk_box_pack_start(GTK_BOX(controls), button, TRUE, TRUE, 0);
        st->buttons[b.first] = button;
    }
    gtk_box_pack_start(GTK_BOX(details), controls, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(ctx->content), heading_new("Lyrics"), FALSE, FALSE, 0);
    st->lyrics = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(st->lyrics), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(st->lyrics), FALSE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(st->lyrics), GTK_WRAP_WORD_CHAR);
    gtk_widget_set_name(st->lyrics, "media-lyrics");
    gtk_text_view_set_pixels_below_lines(GTK_TEXT_VIEW(st->lyrics), 5);
    GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(st->lyrics));
    gtk_text_buffer_create_tag(buf, "current", "weight", PANGO_WEIGHT_BOLD, nullptr);
    GtkWidget *scroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(scroll), 134);
    gtk_container_add(GTK_CONTAINER(scroll), st->lyrics);
    gtk_box_pack_start(GTK_BOX(ctx->content), scroll, TRUE, TRUE, 0);

    g_signal_connect(ctx->win, "destroy", G_CALLBACK(media_destroy), st);
    popup_action(ctx, [&](std::string &err) { return media_refresh(st, err); });
    st->timer = g_timeout_add_seconds(1, media_update, st);
}
