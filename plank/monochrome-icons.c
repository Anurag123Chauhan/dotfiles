#define _GNU_SOURCE
#include <cairo.h>
#include <dlfcn.h>
#include <stddef.h>

/* Keep the dock filter buildable with the installed GTK runtime libraries. */
typedef struct _GdkPixbuf GdkPixbuf;
typedef struct _GdkWindow GdkWindow;

extern GdkPixbuf *gdk_pixbuf_copy(const GdkPixbuf *pixbuf);
extern void gdk_pixbuf_saturate_and_pixelate(const GdkPixbuf *source,
                                             GdkPixbuf *destination,
                                             float saturation, int pixelate);
extern void g_object_unref(void *object);

static GdkPixbuf *grayscale_copy(const GdkPixbuf *pixbuf)
{
    /* Plank can share icon pixbufs across draws. Preserve the original. */
    GdkPixbuf *gray = pixbuf != NULL ? gdk_pixbuf_copy(pixbuf) : NULL;
    if (gray != NULL)
        gdk_pixbuf_saturate_and_pixelate(pixbuf, gray, 0.0f, 0);
    return gray;
}

void gdk_cairo_set_source_pixbuf(cairo_t *context, const GdkPixbuf *pixbuf,
                                double x, double y)
{
    static void (*set_source)(cairo_t *, const GdkPixbuf *, double, double);
    if (set_source == NULL)
        set_source = dlsym(RTLD_NEXT, "gdk_cairo_set_source_pixbuf");

    GdkPixbuf *gray = grayscale_copy(pixbuf);
    set_source(context, gray != NULL ? gray : pixbuf, x, y);
    if (gray != NULL)
        g_object_unref(gray);
}

cairo_surface_t *gdk_cairo_surface_create_from_pixbuf(const GdkPixbuf *pixbuf,
                                                     int scale, GdkWindow *window)
{
    static cairo_surface_t *(*create_surface)(const GdkPixbuf *, int, GdkWindow *);
    if (create_surface == NULL)
        create_surface = dlsym(RTLD_NEXT, "gdk_cairo_surface_create_from_pixbuf");

    GdkPixbuf *gray = grayscale_copy(pixbuf);
    cairo_surface_t *surface = create_surface(gray != NULL ? gray : pixbuf, scale, window);
    if (gray != NULL)
        g_object_unref(gray);
    return surface;
}

static int is_plank_indicator(cairo_pattern_t *pattern)
{
    const double offsets[] = {0.0, 0.1, 0.2, 0.25, 0.5, 1.0};
    const double alphas[] = {1.0, 1.0, 0.6, 0.25, 0.15, 0.0};
    int count;

    if (cairo_pattern_get_type(pattern) != CAIRO_PATTERN_TYPE_RADIAL ||
        cairo_pattern_get_color_stop_count(pattern, &count) != CAIRO_STATUS_SUCCESS ||
        count != 6)
        return 0;

    /* Match DockTheme.create_indicator's gradient, leaving other gradients alone. */
    for (int i = 0; i < count; i++) {
        double offset, red, green, blue, alpha;
        if (cairo_pattern_get_color_stop_rgba(pattern, i, &offset, &red, &green,
                                              &blue, &alpha) != CAIRO_STATUS_SUCCESS ||
            offset != offsets[i] || alpha != alphas[i])
            return 0;
    }
    return 1;
}

void cairo_set_source(cairo_t *context, cairo_pattern_t *pattern)
{
    static void (*set_source)(cairo_t *, cairo_pattern_t *);
    if (set_source == NULL)
        set_source = dlsym(RTLD_NEXT, "cairo_set_source");

    double x0, y0, r0, x1, y1, r1;
    if (!is_plank_indicator(pattern) ||
        cairo_pattern_get_radial_circles(pattern, &x0, &y0, &r0,
                                         &x1, &y1, &r1) != CAIRO_STATUS_SUCCESS ||
        x0 != x1 || y0 != y1 || r0 != 0.0 || r1 <= 0.0) {
        set_source(context, pattern);
        return;
    }

    /* Keep Plank's single/double placement and replace the glow with a crisp dot. */
    cairo_pattern_t *dot = cairo_pattern_create_radial(x0, y0, 0, x1, y1, r1);
    const double red = 0xB4 / 255.0, green = 0x78 / 255.0, blue = 0xE6 / 255.0;
    cairo_pattern_add_color_stop_rgba(dot, 0.0, red, green, blue, 1.0);
    cairo_pattern_add_color_stop_rgba(dot, 0.42, red, green, blue, 1.0);
    cairo_pattern_add_color_stop_rgba(dot, 0.62, red, green, blue, 0.0);
    set_source(context, cairo_pattern_status(dot) == CAIRO_STATUS_SUCCESS ? dot : pattern);
    cairo_pattern_destroy(dot);
}
