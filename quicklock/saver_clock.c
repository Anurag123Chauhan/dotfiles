#define _POSIX_C_SOURCE 200809L

#include <X11/Xlib.h>
#include <cairo-xlib.h>
#include <gdk/gdk.h>
#include <locale.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void text(cairo_t *cr, const char *value, const char *font,
                 int width, double scale, double center_y, double opacity)
{
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *description = pango_font_description_from_string(font);
    int height;

    pango_font_description_set_absolute_size(
        description, pango_font_description_get_size(description) * scale);
    pango_layout_set_font_description(layout, description);
    pango_layout_set_text(layout, value, -1);
    pango_layout_set_width(layout, width * PANGO_SCALE);
    pango_layout_set_alignment(layout, PANGO_ALIGN_CENTER);
    pango_layout_get_pixel_size(layout, NULL, &height);
    cairo_set_source_rgba(cr, 1, 1, 1, opacity);
    cairo_move_to(cr, 0, center_y - height / 2.0);
    pango_cairo_show_layout(cr, layout);

    pango_font_description_free(description);
    g_object_unref(layout);
}

/* XSecureLock places the authentication window beside the multiplexed saver. */
static Window parent_of(Display *display, Window window)
{
    Window root, parent, *children = NULL;
    unsigned int count;
    if (!window || !XQueryTree(display, window, &root, &parent, &children, &count))
        return None;
    XFree(children);
    return parent;
}

static Window find_prompt(Display *display, Window window)
{
    Window background = parent_of(display, parent_of(display, window));
    Window root, parent, *children = NULL, prompt = None;
    unsigned int count;
    if (!background || !XQueryTree(display, background, &root, &parent, &children, &count))
        return None;
    for (unsigned int i = 0; i < count; ++i) {
        char *name = NULL;
        if (XFetchName(display, children[i], &name) && name && !strcmp(name, "auth"))
            prompt = children[i];
        XFree(name);
    }
    XFree(children);
    return prompt;
}

static cairo_surface_t *make_background(cairo_surface_t *surface, GdkPixbuf *wallpaper,
                                        int width, int height)
{
    cairo_surface_t *background = cairo_surface_create_similar(
        surface, CAIRO_CONTENT_COLOR, width, height);
    cairo_t *cr = cairo_create(background);

    cairo_set_source_rgb(cr, 0.04, 0.05, 0.06);
    cairo_paint(cr);
    if (wallpaper) {
        int image_width = gdk_pixbuf_get_width(wallpaper);
        int image_height = gdk_pixbuf_get_height(wallpaper);
        double cover = MAX((double)width / image_width, (double)height / image_height);

        cairo_save(cr);
        cairo_translate(cr, (width - image_width * cover) / 2,
                        (height - image_height * cover) / 2);
        cairo_scale(cr, cover, cover);
        gdk_cairo_set_source_pixbuf(cr, wallpaper, 0, 0);
        cairo_paint_with_alpha(cr, 0.43);
        cairo_restore(cr);
    }

    cairo_destroy(cr);
    return background;
}

static void draw(cairo_surface_t *frame, cairo_surface_t *background,
                 int width, int height, time_t now, gboolean unlocking)
{
    cairo_t *cr = cairo_create(frame);
    struct tm local;
    char date[128];
    char clock[16];
    double scale = CLAMP(MIN(width / 1440.0, height / 900.0), 0.45, 2.5);
    double clock_y = unlocking ? height * 0.19 : height / 2.0;
    cairo_set_source_surface(cr, background, 0, 0);
    cairo_paint(cr);
    if (localtime_r(&now, &local)) {
        if (strftime(date, sizeof(date), "%A, %B %e, %Y", &local)) {
            text(cr, date, "Sans 24", width, scale, clock_y - 57 * scale, 0.78);
        }
        if (strftime(clock, sizeof(clock), "%H:%M", &local)) {
            text(cr, clock, "Sans Light 100", width, scale, clock_y + 21 * scale, 0.96);
        }
    }
    text(cr, unlocking ? "Esc to cancel" :
         "Click or press any key to unlock", "Sans 15", width, scale,
         height - 54 * scale, 0.72);

    cairo_destroy(cr);
}

static void present(cairo_surface_t *surface, cairo_surface_t *frame)
{
    cairo_t *cr = cairo_create(surface);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_surface(cr, frame, 0, 0);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_flush(surface);
}

int main(void)
{
    const char *window_id = getenv("XSCREENSAVER_WINDOW");
    const char *image = getenv("QUICKLOCK_WALLPAPER");
    char *end;
    Window window = window_id ? strtoul(window_id, &end, 0) : None;

    if (!window || *end) {
        return EXIT_FAILURE;
    }

    Display *display = XOpenDisplay(NULL);
    XWindowAttributes attributes;
    if (!display || !XGetWindowAttributes(display, window, &attributes)) {
        return EXIT_FAILURE;
    }

    setlocale(LC_TIME, "");
    GdkPixbuf *wallpaper = image ? gdk_pixbuf_new_from_file(image, NULL) : NULL;
    int width = attributes.width;
    int height = attributes.height;
    cairo_surface_t *surface = cairo_xlib_surface_create(
        display, window, attributes.visual, width, height);
    cairo_surface_t *background = NULL;
    cairo_surface_t *frame = NULL;
    struct pollfd connection = { .fd = ConnectionNumber(display), .events = POLLIN };
    time_t last_minute = -1;
    gboolean redraw = TRUE;
    Window prompt = find_prompt(display, window);
    gboolean unlocking = FALSE;
    if (prompt) {
        XSelectInput(display, prompt, StructureNotifyMask);
        XWindowAttributes auth;
        unlocking = XGetWindowAttributes(display, prompt, &auth) && auth.map_state == IsViewable;
    }

    XSelectInput(display, window, ExposureMask | StructureNotifyMask);
    for (;;) {
        gboolean exposed = FALSE;
        while (XPending(display)) {
            XEvent event;
            XNextEvent(display, &event);
            if (prompt && event.xany.window == prompt) {
                if (event.type == MapNotify || event.type == UnmapNotify) {
                    unlocking = event.type == MapNotify;
                    redraw = TRUE;
                }
                continue;
            }
            switch (event.type) {
            case DestroyNotify:
                goto done;
            case ConfigureNotify:
                if (width == event.xconfigure.width && height == event.xconfigure.height)
                    break;
                width = event.xconfigure.width;
                height = event.xconfigure.height;
                cairo_xlib_surface_set_size(surface, width, height);
                g_clear_pointer(&background, cairo_surface_destroy);
                g_clear_pointer(&frame, cairo_surface_destroy);
                redraw = TRUE;
                break;
            case Expose:
                exposed = TRUE;
                break;
            }
        }
        time_t now = time(NULL);
        if (redraw || now / 60 != last_minute) {
            if (!background) {
                background = make_background(surface, wallpaper, width, height);
                frame = cairo_surface_create_similar(surface, CAIRO_CONTENT_COLOR, width, height);
            }
            draw(frame, background, width, height, now, unlocking);
            exposed = TRUE;
            last_minute = now / 60;
            redraw = FALSE;
        }
        if (exposed) {
            present(surface, frame);
            XFlush(display);
        }
        if (poll(&connection, 1, 1000) < 0 ||
            (connection.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            break;
        }
    }

done:
    g_clear_pointer(&frame, cairo_surface_destroy);
    g_clear_pointer(&background, cairo_surface_destroy);
    cairo_surface_destroy(surface);
    g_clear_object(&wallpaper);
    XCloseDisplay(display);
    return EXIT_SUCCESS;
}
