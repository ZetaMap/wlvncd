#include <stdlib.h>
#include <string.h>

#include "frontend.h"


static const uint32_t themes[][COLORS] = {
  {0x10141c, 0x1b212d, 0x10141c, 0xf2f4f8, 0x9aa5b8, 0x5b9dff, 0xffb454, 0x2b3547, 0x4a5568}, // dark
  {0xdfe3ea, 0xffffff, 0xeef1f6, 0x1a2030, 0x5c6678, 0x1f66e0, 0xb3530a, 0xdce7fb, 0xaeb7c6}, // light
};
uint32_t colors[COLORS];

static cairo_t *cairo;
static PangoLayout *pango;
static PangoFontDescription *font;


// region panel

void setTheme(const char *value) {
  memcpy(colors, themes[value && !strcmp(value, "light")], sizeof colors);
  if (!value || !strchr(value, ',')) return;

  // Custom theme. The missing colors are those of the dark one.
  for (int i=0; i<COLORS && *value; i++) {
    colors[i] = strtoul(value, (char**)&value, 16) & 0xffffff;
    if (*value == ',') value++;
  }
}

void initPanel(void) {
  if (screen->width < PANEL_W || screen->height < PANEL_H) setSize(1280, 720);
  int stride = screen->width * 4;
  char *panel = screen->frameBuffer + (screen->height - PANEL_H) / 2 * stride + (screen->width - PANEL_W) / 2 * 4;
  cairo_surface_t *surface = cairo_image_surface_create_for_data((uint8_t*)panel, CAIRO_FORMAT_RGB24, PANEL_W, PANEL_H,
                                                                 stride);
  if (!font) font = pango_font_description_from_string("sans-serif");
  if (cairo) {
    g_object_unref(pango);
    cairo_destroy(cairo);
  }
  cairo = cairo_create(surface);
  cairo_surface_destroy(surface);
  pango = pango_cairo_create_layout(cairo);
  rfbFillRect(screen, 0, 0, screen->width, screen->height, colors[BACKGROUND]);
}

// end region
// region drawing

static void setColor(uint32_t c) {
  cairo_set_source_rgb(cairo, (c >> 16) / 255.0, (c >> 8 & 0xff) / 255.0, (c & 0xff) / 255.0);
  cairo_new_path(cairo); // Drawing text leaves a current point, that would be linked to the shape
}

void fillRect(double x, double y, double w, double h, uint32_t color) {
  setColor(color);
  cairo_rectangle(cairo, x, y, w, h);
  cairo_fill(cairo);
}

void fillCircle(double x, double y, double radius, uint32_t color) {
  setColor(color);
  cairo_arc(cairo, x, y, radius, 0, 2 * G_PI);
  cairo_fill(cairo);
}

PangoRectangle drawText(int x, int y, int width, int mode, int size, uint32_t color, const char *text) {
  PangoRectangle area;
  pango_font_description_set_absolute_size(font, size * PANGO_SCALE);
  pango_layout_set_font_description(pango, font);
  pango_layout_set_width(pango, width * PANGO_SCALE);
  pango_layout_set_alignment(pango, mode == CENTERED ? PANGO_ALIGN_CENTER : PANGO_ALIGN_LEFT);
  pango_layout_set_ellipsize(pango, mode == WRAP ? PANGO_ELLIPSIZE_NONE : mode == TYPED ? PANGO_ELLIPSIZE_START :
                                                                                          PANGO_ELLIPSIZE_END);
  pango_layout_set_text(pango, text, -1);
  pango_layout_get_pixel_extents(pango, NULL, &area);
  setColor(color);
  cairo_move_to(cairo, x, y);
  pango_cairo_show_layout(cairo, pango);
  return area;
}

void showPanel(void) {
  cairo_surface_flush(cairo_get_target(cairo));
  int x = (screen->width - PANEL_W) / 2, y = (screen->height - PANEL_H) / 2;
  rfbMarkRectAsModified(screen, x, y, x + PANEL_W, y + PANEL_H);
}

// end region
