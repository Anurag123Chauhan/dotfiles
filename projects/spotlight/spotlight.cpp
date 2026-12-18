#include "calculator.hpp"

#include <gio/gdesktopappinfo.h>
#include <gtk/gtk.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <string_view>
#include <tuple>
#include <vector>

namespace fs = std::filesystem;

struct Unref {
    template<class T>
    void operator()(T* object) const { g_object_unref(object); }
};

template<class T>
using Object = std::unique_ptr<T, Unref>;

struct Free {
    void operator()(void* buffer) const { g_free(buffer); }
};

using Buffer = std::unique_ptr<char, Free>;

std::string fold(const char* value) {
    return Buffer(g_utf8_casefold(value, -1)).get();
}

std::vector<std::string_view> words(std::string_view text) {
    std::vector<std::string_view> result;
    for (std::size_t pos = 0; pos < text.size();) {
        const auto start = pos;
        const bool space = g_unichar_isspace(g_utf8_get_char(text.data() + pos));
        do {
            pos = g_utf8_next_char(text.data() + pos) - text.data();
        } while (pos < text.size() &&
                 space == bool(g_unichar_isspace(g_utf8_get_char(text.data() + pos))));
        if (!space)
            result.push_back(text.substr(start, pos - start));
    }
    return result;
}

struct Query {
    std::string folded;
    std::vector<std::string_view> terms;

    explicit Query(const std::string& text) : folded(fold(text.c_str())), terms(words(folded)) {}

    int rank(std::string_view name, std::string_view searchable) const {
        if (name == folded)
            return 0;
        if (name.substr(0, folded.size()) == folded)
            return 1;
        if (name.find(folded) != std::string_view::npos)
            return 2;
        for (auto term : terms)
            if (searchable.find(term) == std::string_view::npos)
                return 4;
        return 3;
    }
};

enum class Mode { Search, Apps, Files, Actions, Clipboard };

constexpr const char* mode_titles[] = {
    "Spotlight Search", "Search apps", "Search files",
    "Calculate or search the web", "Search clipboard history",
};
constexpr const char* mode_icons[] = {"", "apps", "files", "actions", "clipboard"};
constexpr const char* mode_labels[] = {"", "Apps", "Files", "Actions", "Clipboard"};

struct App {
    std::string name;
    std::string terms;
    Object<GAppInfo> info;
};

struct FileIndex {
    struct Path {
        std::size_t offset;
        std::size_t length;
    };
    struct File {
        Path relative;
        Path folded;
        bool folder;
    };

    // Paths share one allocation, avoiding a pair of heap allocations per file.
    std::string paths;
    std::vector<File> files;

    Path store(std::string_view path) {
        const Path location{paths.size(), path.size()};
        paths.append(path);
        return location;
    }

    std::string_view get(Path path) const {
        return std::string_view(paths).substr(path.offset, path.length);
    }
};

FileIndex index_home(const fs::path& home) {
    FileIndex index;
    std::error_code error;
    fs::recursive_directory_iterator it(home, fs::directory_options::skip_permission_denied, error);
    const fs::recursive_directory_iterator end;
    const auto prefix = home.native().size() + (home.native().back() == '/' ? 0 : 1);
    while (it != end) {
        const auto& entry = *it;
        const auto name = entry.path().filename().native();
        const bool folder = entry.is_directory(error);
        if (name.front() == '.' || (folder && name == "node_modules")) {
            it.disable_recursion_pending();
        } else {
            const char* relative = entry.path().c_str() + prefix;
            if (g_utf8_validate(relative, -1, nullptr)) {
                const auto folded = fold(relative);
                const auto path = index.store(relative);
                index.files.push_back({path, folded == relative ? path : index.store(folded), folder});
            } else {
                it.disable_recursion_pending();
            }
        }
        it.increment(error);
    }
    return index;
}

std::string image_checksum(GdkPixbuf* image) {
    auto* checksum = g_checksum_new(G_CHECKSUM_SHA256);
    const auto* pixels = gdk_pixbuf_read_pixels(image);
    const int stride = gdk_pixbuf_get_rowstride(image);
    const int row_bytes = gdk_pixbuf_get_width(image) * gdk_pixbuf_get_n_channels(image);
    for (int row = 0; row < gdk_pixbuf_get_height(image); ++row)
        g_checksum_update(checksum, pixels + row * stride, row_bytes);
    std::string result = g_checksum_get_string(checksum);
    g_checksum_free(checksum);
    return result;
}

struct Clip {
    std::string title;
    std::string text;
    std::string image_key;
    Buffer png;
    std::size_t png_size = 0;
    Object<GdkPixbuf> thumbnail;
};

using Action = std::function<bool(GError**)>;

class Spotlight {
public:
    explicit Spotlight(const char* id) :
        application_(gtk_application_new(id, G_APPLICATION_HANDLES_COMMAND_LINE)),
        home_(g_get_home_dir()), assets_(fs::path(g_get_user_data_dir()) / "spotlight") {
        g_signal_connect(application_.get(), "startup", G_CALLBACK(+[](GApplication*, gpointer data) {
            static_cast<Spotlight*>(data)->startup();
        }), this);
        g_signal_connect(application_.get(), "command-line", G_CALLBACK(+[](
            GApplication*, GApplicationCommandLine* command, gpointer data) -> int {
            return static_cast<Spotlight*>(data)->command_line(command);
        }), this);
    }

    int run(int argc, char** argv) { return g_application_run(G_APPLICATION(application_.get()), argc, argv); }

private:
    Object<GtkApplication> application_;
    const fs::path home_;
    const fs::path assets_;
    GtkClipboard* clipboard_ = nullptr;
    Object<GAppInfoMonitor> app_monitor_;
    std::vector<App> apps_;
    FileIndex files_;
    std::vector<std::shared_ptr<Clip>> history_;
    std::size_t history_bytes_ = 0;
    unsigned clipboard_generation_ = 0;
    bool indexing_ = false;
    gint64 indexed_at_ = 0;
    guint render_source_ = 0;
    guint expire_index_source_ = 0;
    Mode mode_ = Mode::Search;
    Object<GtkCssProvider> style_;
    fs::file_time_type stylesheet_revision_{};
    GtkWidget* window_ = nullptr;
    GtkWidget* entry_ = nullptr;
    GtkWidget* hint_ = nullptr;
    GtkWidget* islands_ = nullptr;
    GtkWidget* search_icon_ = nullptr;
    GtkWidget* back_ = nullptr;
    GtkWidget* panel_ = nullptr;
    GtkWidget* scroller_ = nullptr;
    GtkWidget* results_ = nullptr;
    GtkWidget* footer_ = nullptr;
    GtkWidget* status_ = nullptr;
    GtkWidget* clear_ = nullptr;

    void startup() {
        g_application_hold(G_APPLICATION(application_.get()));
        clipboard_ = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
        g_signal_connect(clipboard_, "owner-change", G_CALLBACK(+[](
            GtkClipboard*, GdkEvent*, gpointer data) {
            static_cast<Spotlight*>(data)->capture_clipboard();
        }), this);
        capture_clipboard();
    }

    int command_line(GApplicationCommandLine* command) {
        int argc = 0;
        char** argv = g_application_command_line_get_arguments(command, &argc);
        const std::string option = argc == 2 ? argv[1] : "";
        g_strfreev(argv);
        if (option == "--serve")
            return 0;
        if (argc != 1 && option != "--clipboard")
            return 2;
        const Mode mode = option == "--clipboard" ? Mode::Clipboard : Mode::Search;
        if (!visible() || mode_ != mode)
            show_launcher(mode);
        return 0;
    }

    bool visible() const { return window_ && gtk_widget_get_visible(window_); }

    void refresh_apps() {
        apps_.clear();
        GList* all = g_app_info_get_all();
        for (auto node = all; node; node = node->next) {
            Object<GAppInfo> info(G_APP_INFO(node->data));
            if (!g_app_info_should_show(info.get()))
                continue;
            std::string terms;
            const auto append = [&terms](const char* term) {
                if (term && *term) {
                    if (!terms.empty())
                        terms += ' ';
                    terms += term;
                }
            };
            const char* name = g_app_info_get_display_name(info.get());
            append(name);
            append(g_app_info_get_name(info.get()));
            append(g_app_info_get_description(info.get()));
            append(g_app_info_get_executable(info.get()));
            if (G_IS_DESKTOP_APP_INFO(info.get()))
                for (auto keyword = g_desktop_app_info_get_keywords(G_DESKTOP_APP_INFO(info.get()));
                     keyword && *keyword; ++keyword)
                    append(*keyword);
            apps_.push_back({fold(name), fold(terms.c_str()), std::move(info)});
        }
        g_list_free(all);
        queue_render();
    }

    void refresh_files() {
        constexpr gint64 ttl = 60 * G_USEC_PER_SEC;
        if (indexing_ || (indexed_at_ && g_get_monotonic_time() - indexed_at_ < ttl))
            return;
        indexing_ = true;
        // The worker owns its input and only hands off the finished index on the GTK thread.
        Object<GTask> task(g_task_new(application_.get(), nullptr, +[](
            GObject*, GAsyncResult* result, gpointer data) {
            auto& self = *static_cast<Spotlight*>(data);
            std::unique_ptr<FileIndex> index(static_cast<FileIndex*>(
                g_task_propagate_pointer(G_TASK(result), nullptr)));
            if (index)
                self.files_ = std::move(*index);
            self.indexed_at_ = g_get_monotonic_time();
            self.indexing_ = false;
            self.queue_render();
        }, this));
        g_task_set_task_data(task.get(), new fs::path(home_), +[](gpointer data) {
            delete static_cast<fs::path*>(data);
        });
        g_task_run_in_thread(task.get(), +[](GTask* task, gpointer, gpointer data, GCancellable*) {
            auto* files = new FileIndex(index_home(*static_cast<fs::path*>(data)));
            g_task_return_pointer(task, files, +[](gpointer result) {
                delete static_cast<FileIndex*>(result);
            });
        });
    }

    struct ClipboardRequest {
        Spotlight& app;
        unsigned generation;
        bool current() const { return generation == app.clipboard_generation_; }
    };

    void capture_clipboard() {
        gtk_clipboard_request_targets(clipboard_, +[](
            GtkClipboard* clipboard, GdkAtom* targets, gint count, gpointer data) {
            std::unique_ptr<ClipboardRequest> request(static_cast<ClipboardRequest*>(data));
            if (!request->current())
                return;
            bool image = false;
            bool text = false;
            for (int i = 0; i < count; ++i) {
                Buffer name(gdk_atom_name(targets[i]));
                if (!name)
                    continue;
                Buffer lower(g_ascii_strdown(name.get(), -1));
                std::string_view target(lower.get());
                if (target == "x-kde-passwordmanagerhint" || target == "application/x-keepassxc")
                    return;
                image |= target.substr(0, 6) == "image/";
                text |= target == "utf8_string" || target == "text" || target == "string" ||
                        target == "compound_text" || target.substr(0, 10) == "text/plain";
            }
            if (image) {
                gtk_clipboard_request_image(clipboard, +[](GtkClipboard*, GdkPixbuf* pixbuf, gpointer data) {
                    std::unique_ptr<ClipboardRequest> request(static_cast<ClipboardRequest*>(data));
                    if (request->current() && pixbuf)
                        request->app.receive_image(pixbuf);
                }, request.release());
            } else if (text) {
                gtk_clipboard_request_text(clipboard, +[](GtkClipboard*, const gchar* text, gpointer data) {
                    std::unique_ptr<ClipboardRequest> request(static_cast<ClipboardRequest*>(data));
                    if (request->current() && text && *text && g_utf8_strlen(text, -1) <= 65536)
                        request->app.receive_text(text);
                }, request.release());
            }
        }, new ClipboardRequest{*this, ++clipboard_generation_});
    }

    void receive_text(const char* text) {
        auto clip = std::make_shared<Clip>();
        clip->text = text;
        for (auto word : words(clip->text)) {
            if (!clip->title.empty())
                clip->title += ' ';
            clip->title += word;
            if (clip->title.size() >= 140 && g_utf8_strlen(clip->title.c_str(), -1) >= 140) {
                clip->title.resize(g_utf8_offset_to_pointer(clip->title.c_str(), 140) - clip->title.c_str());
                break;
            }
        }
        if (clip->title.empty())
            clip->title = "Whitespace";
        remember(std::move(clip));
    }

    void receive_image(GdkPixbuf* image) {
        const auto size = gdk_pixbuf_get_byte_length(image);
        if (size > 8'000'000)
            return;
        const int width = gdk_pixbuf_get_width(image);
        const int height = gdk_pixbuf_get_height(image);
        const std::string title = "Image · " + std::to_string(width) + " × " + std::to_string(height);
        const std::string key = title + image_checksum(image);
        if (!history_.empty() && history_.front()->image_key == key)
            return;
        gchar* buffer = nullptr;
        gsize length = 0;
        const bool encoded = gdk_pixbuf_save_to_buffer(image, &buffer, &length, "png", nullptr,
                                                       "compression", "3", nullptr);
        Buffer png(buffer);
        if (!encoded || length > 8 * 1024 * 1024)
            return;
        auto clip = std::make_shared<Clip>();
        clip->title = title;
        clip->image_key = key;
        clip->png = std::move(png);
        clip->png_size = length;
        const double scale = std::min(1.0, 24.0 / std::max(width, height));
        clip->thumbnail.reset(gdk_pixbuf_scale_simple(image,
            std::max(1, int(std::lround(width * scale))),
            std::max(1, int(std::lround(height * scale))), GDK_INTERP_BILINEAR));
        remember(std::move(clip));
    }

    void remember(std::shared_ptr<Clip> clip) {
        const auto duplicate = std::find_if(history_.begin(), history_.end(), [&clip](const auto& existing) {
            return existing->text == clip->text && existing->image_key == clip->image_key;
        });
        if (duplicate != history_.end()) {
            if (duplicate == history_.begin())
                return;
            history_bytes_ -= (*duplicate)->png_size;
            history_.erase(duplicate);
        }
        history_bytes_ += clip->png_size;
        history_.insert(history_.begin(), std::move(clip));
        while (history_.size() > 30 || history_bytes_ > 16 * 1024 * 1024) {
            history_bytes_ -= history_.back()->png_size;
            history_.pop_back();
        }
        if (mode_ == Mode::Clipboard)
            queue_render();
    }

    bool restore(const Clip& clip, GError** error) {
        if (!clip.png) {
            gtk_clipboard_set_text(clipboard_, clip.text.c_str(), -1);
            return true;
        }
        Object<GInputStream> stream(g_memory_input_stream_new_from_data(clip.png.get(), clip.png_size, nullptr));
        Object<GdkPixbuf> image(gdk_pixbuf_new_from_stream(stream.get(), nullptr, error));
        if (!image)
            return false;
        gtk_clipboard_set_image(clipboard_, image.get());
        return true;
    }

    static void named(GtkWidget* widget, const char* name) { gtk_widget_set_name(widget, name); }

    std::string mode_icon(Mode mode) const {
        return (assets_ / "icons" / (std::string(mode_icons[static_cast<int>(mode)]) + ".svg")).string();
    }

    void refresh_style() {
        const auto path = assets_ / "spotlight.css";
        std::error_code error;
        const auto revision = fs::last_write_time(path, error);
        if (error || (style_ && revision == stylesheet_revision_))
            return;
        Object<GtkCssProvider> style(gtk_css_provider_new());
        GError* css_error = nullptr;
        if (!gtk_css_provider_load_from_path(style.get(), path.c_str(), &css_error)) {
            g_clear_error(&css_error);
            return;
        }
        auto* screen = gdk_screen_get_default();
        gtk_style_context_add_provider_for_screen(screen, GTK_STYLE_PROVIDER(style.get()),
                                                  GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
        if (style_)
            gtk_style_context_remove_provider_for_screen(screen, GTK_STYLE_PROVIDER(style_.get()));
        style_ = std::move(style);
        stylesheet_revision_ = revision;
    }

    void build_window() {
        window_ = gtk_application_window_new(application_.get());
        named(window_, "spotlight");
        auto* window = GTK_WINDOW(window_);
        gtk_window_set_title(window, "Spotlight");
        gtk_window_set_decorated(window, false);
        gtk_window_set_resizable(window, false);
        gtk_window_set_keep_above(window, true);
        gtk_window_stick(window);
        gtk_window_set_skip_taskbar_hint(window, true);
        gtk_window_set_skip_pager_hint(window, true);
        gtk_widget_set_app_paintable(window_, true);
        auto* screen = gtk_widget_get_screen(window_);
        auto* rgba = gdk_screen_get_rgba_visual(screen);
        if (rgba && gdk_screen_is_composited(screen))
            gtk_widget_set_visual(window_, rgba);
        else
            gtk_style_context_add_class(gtk_widget_get_style_context(window_), "opaque");
        g_signal_connect(window_, "delete-event", G_CALLBACK(gtk_widget_hide_on_delete), nullptr);
        g_signal_connect(window_, "focus-out-event", G_CALLBACK(+[](
            GtkWidget* widget, GdkEventFocus*, gpointer) -> gboolean {
            gtk_widget_hide(widget);
            return GDK_EVENT_PROPAGATE;
        }), nullptr);
        g_signal_connect(window_, "hide", G_CALLBACK(+[](GtkWidget*, gpointer data) {
            static_cast<Spotlight*>(data)->on_hide();
        }), this);
        g_signal_connect(window_, "key-press-event", G_CALLBACK(+[](
            GtkWidget*, GdkEventKey* event, gpointer data) -> gboolean {
            return static_cast<Spotlight*>(data)->key_pressed(event->keyval);
        }), this);

        auto* shell = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
        named(shell, "spotlight-shell");
        gtk_container_add(GTK_CONTAINER(window_), shell);
        auto* toolbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_box_pack_start(GTK_BOX(shell), toolbar, false, false, 0);
        auto* header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        named(header, "spotlight-header");
        gtk_box_pack_start(GTK_BOX(toolbar), header, true, true, 0);
        search_icon_ = gtk_image_new_from_icon_name("system-search-symbolic", GTK_ICON_SIZE_MENU);
        named(search_icon_, "spotlight-search-icon");
        gtk_box_pack_start(GTK_BOX(header), search_icon_, false, false, 0);

        auto* field = gtk_overlay_new();
        entry_ = gtk_entry_new();
        gtk_widget_set_hexpand(entry_, true);
        gtk_container_add(GTK_CONTAINER(field), entry_);
        hint_ = gtk_label_new(nullptr);
        named(hint_, "spotlight-search-hint");
        gtk_widget_set_halign(hint_, GTK_ALIGN_START);
        gtk_widget_set_valign(hint_, GTK_ALIGN_CENTER);
        gtk_overlay_add_overlay(GTK_OVERLAY(field), hint_);
        gtk_overlay_set_overlay_pass_through(GTK_OVERLAY(field), hint_, true);
        gtk_box_pack_start(GTK_BOX(header), field, true, true, 0);
        g_signal_connect(entry_, "changed", G_CALLBACK(+[](GtkEditable*, gpointer data) {
            static_cast<Spotlight*>(data)->entry_changed();
        }), this);
        g_signal_connect(entry_, "activate", G_CALLBACK(+[](GtkEntry*, gpointer data) {
            auto& self = *static_cast<Spotlight*>(data);
            self.activate(gtk_list_box_get_selected_row(GTK_LIST_BOX(self.results_)));
        }), this);

        back_ = gtk_button_new_from_icon_name("go-previous-symbolic", GTK_ICON_SIZE_MENU);
        gtk_widget_set_focus_on_click(back_, false);
        gtk_widget_set_tooltip_text(back_, "Return to Spotlight Search (Tab)");
        atk_object_set_name(gtk_widget_get_accessible(back_), "Back to Spotlight Search");
        gtk_box_pack_start(GTK_BOX(header), back_, false, false, 0);
        g_signal_connect(back_, "clicked", G_CALLBACK(+[](GtkButton*, gpointer data) {
            static_cast<Spotlight*>(data)->toggle_mode();
        }), this);

        islands_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        gtk_widget_set_valign(islands_, GTK_ALIGN_CENTER);
        gtk_box_pack_start(GTK_BOX(toolbar), islands_, false, false, 0);
        for (int i = 1; i <= static_cast<int>(Mode::Clipboard); ++i) {
            auto* button = gtk_button_new();
            gtk_button_set_image(GTK_BUTTON(button), gtk_image_new_from_file(mode_icon(static_cast<Mode>(i)).c_str()));
            gtk_style_context_add_class(gtk_widget_get_style_context(button), "spotlight-island");
            gtk_widget_set_focus_on_click(button, false);
            gtk_widget_set_tooltip_text(button, i == static_cast<int>(Mode::Clipboard) ? "Clipboard (Tab)" : mode_labels[i]);
            atk_object_set_name(gtk_widget_get_accessible(button), mode_labels[i]);
            g_object_set_data(G_OBJECT(button), "spotlight-mode", GINT_TO_POINTER(i));
            g_signal_connect(button, "clicked", G_CALLBACK(+[](GtkButton* widget, gpointer data) {
                const auto mode = static_cast<Mode>(GPOINTER_TO_INT(g_object_get_data(G_OBJECT(widget), "spotlight-mode")));
                static_cast<Spotlight*>(data)->set_mode(mode);
            }), this);
            gtk_box_pack_start(GTK_BOX(islands_), button, false, false, 0);
        }

        panel_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        named(panel_, "spotlight-panel");
        gtk_box_pack_start(GTK_BOX(shell), panel_, false, false, 0);
        results_ = gtk_list_box_new();
        named(results_, "spotlight-results");
        gtk_widget_set_can_focus(results_, false);
        g_signal_connect(results_, "row-activated", G_CALLBACK(+[](
            GtkListBox*, GtkListBoxRow* row, gpointer data) {
            static_cast<Spotlight*>(data)->activate(row);
        }), this);
        scroller_ = gtk_scrolled_window_new(nullptr, nullptr);
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller_), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
        gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroller_), 285);
        gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroller_), true);
        gtk_container_add(GTK_CONTAINER(scroller_), results_);
        gtk_box_pack_start(GTK_BOX(panel_), scroller_, false, false, 0);

        footer_ = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        named(footer_, "spotlight-footer");
        status_ = gtk_label_new(nullptr);
        gtk_label_set_xalign(GTK_LABEL(status_), 0);
        gtk_label_set_ellipsize(GTK_LABEL(status_), PANGO_ELLIPSIZE_END);
        gtk_box_pack_start(GTK_BOX(footer_), status_, true, true, 0);
        clear_ = gtk_button_new_with_label("Clear history");
        gtk_widget_set_focus_on_click(clear_, false);
        g_signal_connect(clear_, "clicked", G_CALLBACK(+[](GtkButton*, gpointer data) {
            auto& self = *static_cast<Spotlight*>(data);
            ++self.clipboard_generation_;
            self.history_.clear();
            self.history_bytes_ = 0;
            self.render();
        }), this);
        gtk_box_pack_start(GTK_BOX(footer_), clear_, false, false, 0);
        gtk_box_pack_start(GTK_BOX(panel_), footer_, false, false, 0);
        gtk_widget_show_all(shell);
    }

    void show_launcher(Mode mode) {
        if (expire_index_source_)
            g_clear_handle_id(&expire_index_source_, g_source_remove);
        if (!window_)
            build_window();
        refresh_style();
        auto* display = gtk_widget_get_display(window_);
        int x = 0, y = 0;
        auto* seat = gdk_display_get_default_seat(display);
        if (seat)
            if (auto* pointer = gdk_seat_get_pointer(seat))
                gdk_device_get_position(pointer, nullptr, &x, &y);
        auto* monitor = gdk_display_get_monitor_at_point(display, x, y);
        GdkRectangle area{0, 0, 680, 500};
        if (monitor)
            gdk_monitor_get_workarea(monitor, &area);
        const int width = std::min(680, area.width);
        gtk_widget_set_size_request(window_, width, -1);
        gtk_window_move(GTK_WINDOW(window_), area.x + (area.width - width) / 2, area.y + area.height / 5);
        set_mode(mode);
        gtk_window_present(GTK_WINDOW(window_));
        gtk_widget_grab_focus(entry_);
    }

    void set_mode(Mode mode) {
        if ((mode == Mode::Apps || mode == Mode::Search) && !app_monitor_) {
            app_monitor_.reset(g_app_info_monitor_get());
            g_signal_connect(app_monitor_.get(), "changed", G_CALLBACK(+[](GAppInfoMonitor*, gpointer data) {
                static_cast<Spotlight*>(data)->refresh_apps();
            }), this);
            refresh_apps();
        }
        mode_ = mode;
        const char* title = mode_titles[static_cast<int>(mode)];
        gtk_label_set_text(GTK_LABEL(hint_), title);
        atk_object_set_name(gtk_widget_get_accessible(entry_), title);
        if (mode == Mode::Search)
            gtk_image_set_from_icon_name(GTK_IMAGE(search_icon_), "system-search-symbolic", GTK_ICON_SIZE_MENU);
        else
            gtk_image_set_from_file(GTK_IMAGE(search_icon_), mode_icon(mode).c_str());
        gtk_widget_set_visible(back_, mode != Mode::Search);
        gtk_entry_set_text(GTK_ENTRY(entry_), "");
        entry_changed();
        gtk_widget_grab_focus(entry_);
        if (mode == Mode::Search || mode == Mode::Files)
            refresh_files();
        render();
    }

    void toggle_mode() { set_mode(mode_ == Mode::Search ? Mode::Clipboard : Mode::Search); }

    void entry_changed() {
        const bool empty = !*gtk_entry_get_text(GTK_ENTRY(entry_));
        gtk_widget_set_visible(hint_, empty);
        gtk_widget_set_visible(islands_, empty && mode_ == Mode::Search);
        queue_render();
    }

    void on_hide() {
        if (render_source_)
            g_clear_handle_id(&render_source_, g_source_remove);
        clear_rows();
        if (!expire_index_source_)
            expire_index_source_ = g_timeout_add_seconds(60, +[](gpointer data) -> gboolean {
                auto& self = *static_cast<Spotlight*>(data);
                if (self.indexing_)
                    return G_SOURCE_CONTINUE;
                self.files_ = FileIndex{};
                self.indexed_at_ = 0;
                self.expire_index_source_ = 0;
                return G_SOURCE_REMOVE;
            }, this);
    }

    bool key_pressed(guint key) {
        switch (key) {
        case GDK_KEY_Escape:
            gtk_widget_hide(window_);
            return true;
        case GDK_KEY_Tab:
        case GDK_KEY_ISO_Left_Tab:
            toggle_mode();
            return true;
        case GDK_KEY_Up:
        case GDK_KEY_Down: {
            auto* selected = gtk_list_box_get_selected_row(GTK_LIST_BOX(results_));
            const int index = selected ? gtk_list_box_row_get_index(selected) : -1;
            auto* row = gtk_list_box_get_row_at_index(GTK_LIST_BOX(results_), index + (key == GDK_KEY_Down ? 1 : -1));
            if (row) {
                gtk_list_box_select_row(GTK_LIST_BOX(results_), row);
                GtkAllocation bounds;
                gtk_widget_get_allocation(GTK_WIDGET(row), &bounds);
                gtk_adjustment_clamp_page(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller_)),
                                          bounds.y, bounds.y + bounds.height);
            }
            return true;
        }
        default:
            return false;
        }
    }

    void queue_render() {
        if (visible() && !render_source_)
            render_source_ = g_idle_add(+[](gpointer data) -> gboolean {
                auto& self = *static_cast<Spotlight*>(data);
                self.render_source_ = 0;
                self.render();
                return G_SOURCE_REMOVE;
            }, this);
    }

    void clear_rows() {
        gtk_container_foreach(GTK_CONTAINER(results_), +[](GtkWidget* row, gpointer) {
            gtk_widget_destroy(row);
        }, nullptr);
    }

    void render() {
        if (render_source_)
            g_clear_handle_id(&render_source_, g_source_remove);
        clear_rows();
        const std::string raw = gtk_entry_get_text(GTK_ENTRY(entry_));
        const auto tokens = words(raw);
        const auto query = tokens.empty() ? std::string{} : raw.substr(tokens.front().data() - raw.data(),
            tokens.back().data() + tokens.back().size() - tokens.front().data());
        const Query matching(query);
        const bool clipboard = mode_ == Mode::Clipboard;
        const char* status;
        if (clipboard) {
            for (const auto& clip : history_) {
                if (!query.empty() && fold(clip->text.empty() ? clip->title.c_str() : clip->text.c_str())
                        .find(matching.folded) == std::string::npos)
                    continue;
                add_row(clip->title, clip->png ? "Image" : "Text", "edit-paste",
                        [this, clip](GError** error) { return restore(*clip, error); },
                        nullptr, clip->thumbnail.get());
            }
            status = first_row() ? "↑ ↓ Select   ·   ↵ Copy   ·   Esc Close" :
                query.empty() ? "Copy text or an image to start your history" : "No matching clips";
        } else {
            search(query, matching);
            status = "↑ ↓ Select   ·   ↵ Open   ·   Esc Close";
            if (indexing_ && (mode_ == Mode::Files || (mode_ == Mode::Search && !query.empty())))
                status = "Indexing home folders…";
            else if (mode_ == Mode::Search && query.empty())
                status = "";
            else if (mode_ == Mode::Actions && query.empty())
                status = "Type a calculation or search the web";
            else if (!first_row())
                status = "No matches";
        }
        auto* first = first_row();
        gtk_widget_set_visible(scroller_, first != nullptr);
        if (first) {
            gtk_list_box_select_row(GTK_LIST_BOX(results_), first);
            gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller_)), 0);
        }
        gtk_label_set_text(GTK_LABEL(status_), status);
        gtk_widget_set_visible(clear_, clipboard && !history_.empty());
        gtk_widget_set_visible(footer_, *status);
        gtk_widget_set_visible(panel_, first || *status);
    }

    GtkListBoxRow* first_row() const { return gtk_list_box_get_row_at_index(GTK_LIST_BOX(results_), 0); }

    void add_row(const std::string& title, const std::string& detail, const char* fallback, Action action,
                 GIcon* icon = nullptr, GdkPixbuf* thumbnail = nullptr) {
        auto* row = gtk_list_box_row_new();
        gtk_widget_set_can_focus(row, false);
        g_object_set_data_full(G_OBJECT(row), "spotlight-action", new Action(std::move(action)),
                               +[](gpointer data) { delete static_cast<Action*>(data); });
        auto* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        auto* image = thumbnail ? gtk_image_new_from_pixbuf(thumbnail) :
            icon ? gtk_image_new_from_gicon(icon, GTK_ICON_SIZE_DND) :
            gtk_image_new_from_icon_name(fallback, GTK_ICON_SIZE_DND);
        if (!thumbnail)
            gtk_image_set_pixel_size(GTK_IMAGE(image), 24);
        gtk_widget_set_size_request(image, 28, -1);
        gtk_box_pack_start(GTK_BOX(box), image, false, false, 0);
        auto* labels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        const auto append = [labels](const std::string& text, const char* style) {
            auto* label = gtk_label_new(text.c_str());
            gtk_label_set_xalign(GTK_LABEL(label), 0);
            gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
            gtk_style_context_add_class(gtk_widget_get_style_context(label), style);
            gtk_box_pack_start(GTK_BOX(labels), label, false, false, 0);
        };
        append(title, "result-title");
        append(detail, "result-detail");
        gtk_box_pack_start(GTK_BOX(box), labels, true, true, 0);
        gtk_container_add(GTK_CONTAINER(row), box);
        gtk_container_add(GTK_CONTAINER(results_), row);
        gtk_widget_show_all(row);
    }

    void activate(GtkListBoxRow* row) {
        if (render_source_) {
            render();
            row = gtk_list_box_get_selected_row(GTK_LIST_BOX(results_));
        }
        if (!row)
            return;
        // Clipboard ownership changes can queue another render during activation.
        const auto action = *static_cast<Action*>(g_object_get_data(G_OBJECT(row), "spotlight-action"));
        GError* error = nullptr;
        if (action(&error)) {
            gtk_widget_hide(window_);
        } else {
            gtk_label_set_text(GTK_LABEL(status_), error ? error->message : "Could not open the result");
        }
        g_clear_error(&error);
    }

    void search(const std::string& query, const Query& matching) {
        const bool web_available = mode_ == Mode::Search || mode_ == Mode::Actions;
        if (web_available && query.empty())
            return;
        const auto answer = web_available ? Calculator::evaluate(query) : "";
        if (!answer.empty())
            add_row(answer, "Calculator · Return to copy", "accessories-calculator", [this, answer](GError**) {
                gtk_clipboard_set_text(clipboard_, answer.c_str(), -1);
                return true;
            });

        struct Candidate {
            int rank;
            bool file;
            std::string_view name;
            std::size_t index;
            auto order() const { return std::tie(rank, file, name, index); }
        };
        const auto order = [](const Candidate& left, const Candidate& right) { return left.order() < right.order(); };
        const std::size_t limit = mode_ == Mode::Search ? (answer.empty() ? 7 : 6) :
                                  mode_ == Mode::Files ? 50 : apps_.size();
        std::vector<Candidate> candidates;
        candidates.reserve(limit);
        const auto consider = [&](Candidate candidate) {
            if (candidate.rank == 4 || !limit)
                return;
            if (candidates.size() == limit) {
                if (!order(candidate, candidates.front()))
                    return;
                std::pop_heap(candidates.begin(), candidates.end(), order);
                candidates.back() = candidate;
            } else {
                candidates.push_back(candidate);
            }
            std::push_heap(candidates.begin(), candidates.end(), order);
        };
        if (mode_ == Mode::Search || mode_ == Mode::Apps)
            for (std::size_t i = 0; i < apps_.size(); ++i)
                consider({matching.rank(apps_[i].name, apps_[i].terms), false, apps_[i].name, i});
        if (mode_ == Mode::Search || mode_ == Mode::Files)
            for (std::size_t i = 0; i < files_.files.size(); ++i) {
                const auto& file = files_.files[i];
                const auto relative = files_.get(file.folded);
                const auto slash = relative.rfind('/');
                if (!query.empty() || slash == std::string_view::npos)
                    consider({matching.rank(relative.substr(slash + 1), relative), true, relative, i});
            }
        std::sort_heap(candidates.begin(), candidates.end(), order);
        for (const auto& candidate : candidates) {
            if (candidate.file) {
                const auto& file = files_.files[candidate.index];
                const std::string relative(files_.get(file.relative));
                const auto path = home_ / relative;
                add_row(path.filename().string(), "~/" + relative,
                        file.folder ? "folder" : "text-x-generic", [path](GError** error) {
                    Buffer uri(g_filename_to_uri(path.c_str(), nullptr, error));
                    return uri && g_app_info_launch_default_for_uri(uri.get(), nullptr, error);
                });
            } else {
                auto* info = apps_[candidate.index].info.get();
                std::shared_ptr<GAppInfo> app(G_APP_INFO(g_object_ref(info)), Unref{});
                add_row(g_app_info_get_display_name(info), "Application", "application-x-executable",
                        [this, app](GError** error) {
                    Object<GdkAppLaunchContext> context(gdk_display_get_app_launch_context(gtk_widget_get_display(window_)));
                    return g_app_info_launch(app.get(), nullptr, G_APP_LAUNCH_CONTEXT(context.get()), error);
                }, g_app_info_get_icon(info));
            }
        }
        if (web_available && answer.empty()) {
            Buffer escaped(g_uri_escape_string(query.c_str(), nullptr, false));
            const std::string url = std::string("https://duckduckgo.com/?q=") + escaped.get();
            add_row("Search the web for “" + query + "”", "DuckDuckGo", "web-browser", [url](GError** error) {
                return g_app_info_launch_default_for_uri(url.c_str(), nullptr, error);
            });
        }
    }
};

int main(int argc, char** argv) {
    return Spotlight("io.local.Spotlight").run(argc, argv);
}
