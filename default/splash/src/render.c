#include "splash.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ft2build.h>
#include FT_FREETYPE_H

/* Exact 81x19 pixel grid of the Omarchy wordmark from default/splash/ui/Logo.qml */
static const char *const LOGO_GRID[19] = {
  ".................###.............................................................",
  "..#####......###########......#######....#######....#######....#...#......#...#..",
  ".#######....#############....########...########...########...##...##....##...##.",
  "###...###..###...###...###..###...###..###...###..###...###..###...###..###...###",
  "###...###..###...###...###..###...###..###...###..###...###..###...###..###...###",
  "###...###..###...###...###..###...###..###...###..###...##...###...###..###...###",
  "###...###..###...###...###..###...###..###...###..###...#....###...###..###...###",
  "###...###..###...###...###..###...###..###...###..###........###...###..###...###",
  "###...###..###...###...###.##########.#########...###.......###########.#########",
  "###...###..###...###...###.##########.########....###......###########..#########",
  "###...###..###...###...###..###...###..###........###........###...###........###",
  "###...###..###...###...###..###...###.##########..###...#....###...###...##...###",
  "###...###..###...###...###..###...###.##########..###...##...###...###..###...###",
  "###...###..###...###...###..###...###..###...###..###...###..###...###..###...###",
  "###...###..###...###...###..###...###..###...###..###...###..###...###..###...###",
  ".#######....##...###...##...###...##...###...###..########...###...##....#######.",
  "..#####......#...###...#....###...#....###...###..#######....###...#......#####..",
  ".......................................###...##..................................",
  ".......................................###...#..................................."
};

struct Renderer {
  FT_Library ft;
  FT_Face face;
  bool has_font;
};

static inline double clampd(double v, double lo, double hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

static inline uint32_t pack_xrgb(Color c) {
  return ((uint32_t)c.r << 16) | ((uint32_t)c.g << 8) | (uint32_t)c.b;
}

static inline Color blend_color(Color bg, Color fg, double a) {
  a = clampd(a, 0.0, 1.0);
  double inv = 1.0 - a;
  Color out;
  out.r = (uint8_t)lround(bg.r * inv + fg.r * a);
  out.g = (uint8_t)lround(bg.g * inv + fg.g * a);
  out.b = (uint8_t)lround(bg.b * inv + fg.b * a);
  return out;
}

Color color_from_hex(const char *hex, Color fallback) {
  if (!hex || hex[0] != '#' || strlen(hex) != 7) return fallback;
  for (int i = 1; i < 7; i++) {
    if (!isxdigit((unsigned char)hex[i])) return fallback;
  }
  unsigned int r = 0, g = 0, b = 0;
  if (sscanf(hex + 1, "%2x%2x%2x", &r, &g, &b) != 3) return fallback;
  return (Color){ (uint8_t)r, (uint8_t)g, (uint8_t)b };
}

void splash_colors_defaults(SplashColors *c) {
  c->background = (Color){ 0x00, 0x00, 0x00 };
  c->foreground = (Color){ 0xc0, 0xca, 0xf5 };
  c->accent = (Color){ 0xa8, 0xcd, 0x76 };
  c->error = (Color){ 0xf7, 0x76, 0x8e };
}

void splash_colors_load(SplashColors *c, const char *path) {
  splash_colors_defaults(c);
  if (!path) return;
  FILE *f = fopen(path, "r");
  if (!f) return;
  char line[128];
  while (fgets(line, sizeof(line), f)) {
    char *nl = strpbrk(line, "\r\n");
    if (nl) *nl = '\0';
    char *eq = strchr(line, '=');
    if (!eq) continue;
    *eq = '\0';
    const char *key = line;
    const char *val = eq + 1;
    if (strcmp(key, "foreground") == 0) c->foreground = color_from_hex(val, c->foreground);
    else if (strcmp(key, "accent") == 0) c->accent = color_from_hex(val, c->accent);
    else if (strcmp(key, "error") == 0) c->error = color_from_hex(val, c->error);
  }
  fclose(f);
}

/* RGB <-> HSL matching Qt's QColor HSL model (h in [0,1), s in [0,1], l in [0,1]) */
static void rgb_to_hsl(Color c, double *h_out, double *s_out, double *l_out) {
  double r = c.r / 255.0, g = c.g / 255.0, b = c.b / 255.0;
  double mx = fmax(r, fmax(g, b));
  double mn = fmin(r, fmin(g, b));
  double l = (mx + mn) * 0.5;
  double d = mx - mn;
  double h = 0.0, s = 0.0;
  if (d > 1e-9) {
    s = l > 0.5 ? d / (2.0 - mx - mn) : d / (mx + mn);
    if (mx == r) h = (g - b) / d + (g < b ? 6.0 : 0.0);
    else if (mx == g) h = (b - r) / d + 2.0;
    else h = (r - g) / d + 4.0;
    h /= 6.0;
  }
  *h_out = h;
  *s_out = s;
  *l_out = l;
}

static double hue_to_rgb(double p, double q, double t) {
  if (t < 0.0) t += 1.0;
  if (t > 1.0) t -= 1.0;
  if (t < 1.0 / 6.0) return p + (q - p) * 6.0 * t;
  if (t < 0.5) return q;
  if (t < 2.0 / 3.0) return p + (q - p) * (2.0 / 3.0 - t) * 6.0;
  return p;
}

static Color hsl_to_rgb(double h, double s, double l) {
  double r, g, b;
  if (s <= 1e-9) {
    r = g = b = l;
  } else {
    double q = l < 0.5 ? l * (1.0 + s) : l + s - l * s;
    double p = 2.0 * l - q;
    r = hue_to_rgb(p, q, h + 1.0 / 3.0);
    g = hue_to_rgb(p, q, h);
    b = hue_to_rgb(p, q, h - 1.0 / 3.0);
  }
  return (Color){
    (uint8_t)lround(clampd(r, 0.0, 1.0) * 255.0),
    (uint8_t)lround(clampd(g, 0.0, 1.0) * 255.0),
    (uint8_t)lround(clampd(b, 0.0, 1.0) * 255.0),
  };
}

/* Pixel surface helper */
typedef struct {
  uint32_t *px;
  int w;
  int h;
  int stride;
  int clip_x0, clip_y0, clip_x1, clip_y1;
} Canvas;

static inline void blend_pixel(Canvas *cv, int x, int y, Color fg, double a) {
  if (x < cv->clip_x0 || x >= cv->clip_x1 || y < cv->clip_y0 || y >= cv->clip_y1) return;
  if (a <= 0.001) return;
  uint32_t *dst = &cv->px[y * cv->stride + x];
  if (a >= 0.999) {
    *dst = pack_xrgb(fg);
    return;
  }
  uint32_t bgp = *dst;
  Color bg = { (uint8_t)((bgp >> 16) & 0xff), (uint8_t)((bgp >> 8) & 0xff), (uint8_t)(bgp & 0xff) };
  *dst = pack_xrgb(blend_color(bg, fg, a));
}

static void fill_rect(Canvas *cv, double x, double y, double w, double h, Color c, double alpha) {
  int x0 = (int)floor(x), y0 = (int)floor(y);
  int x1 = (int)ceil(x + w), y1 = (int)ceil(y + h);
  if (x0 < cv->clip_x0) x0 = cv->clip_x0;
  if (y0 < cv->clip_y0) y0 = cv->clip_y0;
  if (x1 > cv->clip_x1) x1 = cv->clip_x1;
  if (y1 > cv->clip_y1) y1 = cv->clip_y1;
  for (int py = y0; py < y1; py++) {
    double cov_y = fmin((double)(py + 1), y + h) - fmax((double)py, y);
    if (cov_y <= 0.0) continue;
    for (int px = x0; px < x1; px++) {
      double cov_x = fmin((double)(px + 1), x + w) - fmax((double)px, x);
      if (cov_x <= 0.0) continue;
      blend_pixel(cv, px, py, c, alpha * cov_x * cov_y);
    }
  }
}

/* SDF rounded rectangle (r = corner radius) */
static double sdf_rrect(double px, double py, double x, double y, double w, double h, double r) {
  double cx = x + w * 0.5;
  double cy = y + h * 0.5;
  double hx = w * 0.5 - r;
  double hy = h * 0.5 - r;
  if (hx < 0.0) hx = 0.0;
  if (hy < 0.0) hy = 0.0;
  double dx = fabs(px - cx) - hx;
  double dy = fabs(py - cy) - hy;
  double ox = dx > 0.0 ? dx : 0.0;
  double oy = dy > 0.0 ? dy : 0.0;
  double inside = fmin(fmax(dx, dy), 0.0);
  return hypot(ox, oy) + inside - r;
}

static void fill_rrect(Canvas *cv, double x, double y, double w, double h, double r, Color c) {
  int x0 = (int)floor(x - 1.0), y0 = (int)floor(y - 1.0);
  int x1 = (int)ceil(x + w + 1.0), y1 = (int)ceil(y + h + 1.0);
  if (x0 < cv->clip_x0) x0 = cv->clip_x0;
  if (y0 < cv->clip_y0) y0 = cv->clip_y0;
  if (x1 > cv->clip_x1) x1 = cv->clip_x1;
  if (y1 > cv->clip_y1) y1 = cv->clip_y1;
  for (int py = y0; py < y1; py++) {
    for (int px = x0; px < x1; px++) {
      double d = sdf_rrect(px + 0.5, py + 0.5, x, y, w, h, r);
      double cov = clampd(0.5 - d, 0.0, 1.0);
      if (cov > 0.0) blend_pixel(cv, px, py, c, cov);
    }
  }
}

static void stroke_rrect_inside(Canvas *cv, double x, double y, double w, double h,
                                double r, double bw, Color c) {
  int x0 = (int)floor(x - 1.0), y0 = (int)floor(y - 1.0);
  int x1 = (int)ceil(x + w + 1.0), y1 = (int)ceil(y + h + 1.0);
  if (x0 < cv->clip_x0) x0 = cv->clip_x0;
  if (y0 < cv->clip_y0) y0 = cv->clip_y0;
  if (x1 > cv->clip_x1) x1 = cv->clip_x1;
  if (y1 > cv->clip_y1) y1 = cv->clip_y1;
  double ir = fmax(0.0, r - bw);
  for (int py = y0; py < y1; py++) {
    for (int px = x0; px < x1; px++) {
      double d_out = sdf_rrect(px + 0.5, py + 0.5, x, y, w, h, r);
      double d_in = sdf_rrect(px + 0.5, py + 0.5, x + bw, y + bw, w - 2.0 * bw, h - 2.0 * bw, ir);
      double cov = clampd(0.5 - fmax(d_out, -d_in), 0.0, 1.0);
      if (cov > 0.0) blend_pixel(cv, px, py, c, cov);
    }
  }
}

static void fill_circle(Canvas *cv, double cx, double cy, double r, Color c) {
  int x0 = (int)floor(cx - r - 1.0), y0 = (int)floor(cy - r - 1.0);
  int x1 = (int)ceil(cx + r + 1.0), y1 = (int)ceil(cy + r + 1.0);
  if (x0 < cv->clip_x0) x0 = cv->clip_x0;
  if (y0 < cv->clip_y0) y0 = cv->clip_y0;
  if (x1 > cv->clip_x1) x1 = cv->clip_x1;
  if (y1 > cv->clip_y1) y1 = cv->clip_y1;
  for (int py = y0; py < y1; py++) {
    double dy = (py + 0.5) - cy;
    for (int px = x0; px < x1; px++) {
      double dx = (px + 0.5) - cx;
      double d = hypot(dx, dy) - r;
      double cov = clampd(0.5 - d, 0.0, 1.0);
      if (cov > 0.0) blend_pixel(cv, px, py, c, cov);
    }
  }
}

static double dist_segment(double px, double py, double ax, double ay, double bx, double by) {
  double vx = bx - ax, vy = by - ay;
  double wx = px - ax, wy = py - ay;
  double len2 = vx * vx + vy * vy;
  double t = len2 > 1e-12 ? clampd((wx * vx + wy * vy) / len2, 0.0, 1.0) : 0.0;
  return hypot(px - (ax + t * vx), py - (ay + t * vy));
}

static void stroke_segment_round(Canvas *cv, double ax, double ay, double bx, double by,
                                 double width, Color c) {
  double r = width * 0.5;
  int x0 = (int)floor(fmin(ax, bx) - r - 1.0);
  int y0 = (int)floor(fmin(ay, by) - r - 1.0);
  int x1 = (int)ceil(fmax(ax, bx) + r + 1.0);
  int y1 = (int)ceil(fmax(ay, by) + r + 1.0);
  if (x0 < cv->clip_x0) x0 = cv->clip_x0;
  if (y0 < cv->clip_y0) y0 = cv->clip_y0;
  if (x1 > cv->clip_x1) x1 = cv->clip_x1;
  if (y1 > cv->clip_y1) y1 = cv->clip_y1;
  for (int py = y0; py < y1; py++) {
    for (int px = x0; px < x1; px++) {
      double d = dist_segment(px + 0.5, py + 0.5, ax, ay, bx, by) - r;
      double cov = clampd(0.5 - d, 0.0, 1.0);
      if (cov > 0.0) blend_pixel(cv, px, py, c, cov);
    }
  }
}

/* Draw Omarchy 5-band wordmark matching Logo.qml */
static void draw_logo(Canvas *cv, double x, double y, double w, double h, Color accent) {
  double hh, ss, ll;
  rgb_to_hsl(accent, &hh, &ss, &ll);
  double mid = clampd(ll, 0.45, 0.72);
  double l0 = fmin(0.92, mid + (1.0 - mid) * 0.62);
  double l1 = fmin(0.84, mid + (1.0 - mid) * 0.30);
  double l3 = fmax(0.28, mid * 0.66);
  double l4 = fmax(0.18, mid * 0.38);

  Color bands[5] = {
    hsl_to_rgb(hh, ss, l0),
    hsl_to_rgb(hh, ss, l1),
    hsl_to_rgb(hh, ss, mid),
    hsl_to_rgb(hh, ss * 0.65, l3),
    hsl_to_rgb(hh, ss * 0.50, l4),
  };

  for (int row = 0; row < 19; row++) {
    int band = 4;
    if (row < 5) band = 0;
    else if (row < 7) band = 1;
    else if (row < 11) band = 2;
    else if (row < 14) band = 3;
    Color col = bands[band];

    double ry0 = y + h * row / 19.0;
    double ry1 = y + h * (row + 1) / 19.0;

    int c = 0;
    while (c < 81) {
      if (LOGO_GRID[row][c] != '#') { c++; continue; }
      int start = c;
      while (c < 81 && LOGO_GRID[row][c] == '#') c++;
      double rx0 = x + w * start / 81.0;
      double rx1 = x + w * c / 81.0;
      fill_rect(cv, rx0, ry0, rx1 - rx0, ry1 - ry0, col, 1.0);
    }
  }
}

/* Padlock on 84x96 grid matching Lock.qml */
static void draw_lock(Canvas *cv, double x, double y, double height, Color color, Color cutout) {
  double u = height / 96.0;
  double w = 84.0 * u;

  /* Shackle: legs x=20 & x=64 from y=28..46, top semicircle center (42,28) r=22, stroke=12 */
  double cx = x + 42.0 * u;
  double cy = y + 28.0 * u;
  double rad = 22.0 * u;
  double half_sw = 6.0 * u;
  int x0 = (int)floor(x + 12.0 * u), y0 = (int)floor(y);
  int x1 = (int)ceil(x + 72.0 * u), y1 = (int)ceil(y + 48.0 * u);
  if (x0 < cv->clip_x0) x0 = cv->clip_x0;
  if (y0 < cv->clip_y0) y0 = cv->clip_y0;
  if (x1 > cv->clip_x1) x1 = cv->clip_x1;
  if (y1 > cv->clip_y1) y1 = cv->clip_y1;
  for (int py = y0; py < y1; py++) {
    double sy = py + 0.5;
    for (int px = x0; px < x1; px++) {
      double sx = px + 0.5;
      double d = 1e9;
      if (sy <= cy) {
        d = fabs(hypot(sx - cx, sy - cy) - rad) - half_sw;
      } else if (sy <= y + 46.0 * u) {
        double dl = fabs(sx - (x + 20.0 * u)) - half_sw;
        double dr = fabs(sx - (x + 64.0 * u)) - half_sw;
        d = fmin(dl, dr);
      }
      double cov = clampd(0.5 - d, 0.0, 1.0);
      if (cov > 0.0) blend_pixel(cv, px, py, color, cov);
    }
  }

  /* Body */
  fill_rrect(cv, x, y + 40.0 * u, w, 56.0 * u, 12.0 * u, color);
  /* Keyhole cutout */
  fill_rrect(cv, x + 38.0 * u, y + 58.0 * u, 8.0 * u, 22.0 * u, 4.0 * u, cutout);
}

/* Distance to quadratic Bezier via polyline approximation (24 segments) */
static double dist_quad_bezier(double px, double py,
                               double x0, double y0, double cx, double cy, double x1, double y1) {
  const int N = 24;
  double best = 1e9;
  double ax = x0, ay = y0;
  for (int i = 1; i <= N; i++) {
    double t = (double)i / N;
    double it = 1.0 - t;
    double bx = it * it * x0 + 2.0 * it * t * cx + t * t * x1;
    double by = it * it * y0 + 2.0 * it * t * cy + t * t * y1;
    double d = dist_segment(px, py, ax, ay, bx, by);
    if (d < best) best = d;
    ax = bx;
    ay = by;
  }
  return best;
}

/* Eye icon on 96x64 grid matching Eye.qml */
static void draw_eye(Canvas *cv, double x, double y, double height,
                     Color color, Color cutout, bool crossed) {
  double u = height / 64.0;
  double w = 96.0 * u;
  double half_sw = 4.0 * u;

  int bx0 = (int)floor(x - 2.0), by0 = (int)floor(y - 2.0);
  int bx1 = (int)ceil(x + w + 2.0), by1 = (int)ceil(y + height + 2.0);
  if (bx0 < cv->clip_x0) bx0 = cv->clip_x0;
  if (by0 < cv->clip_y0) by0 = cv->clip_y0;
  if (bx1 > cv->clip_x1) bx1 = cv->clip_x1;
  if (by1 > cv->clip_y1) by1 = cv->clip_y1;

  double p0x = x + 4.0 * u, p0y = y + 32.0 * u;
  double p1x = x + 92.0 * u, p1y = y + 32.0 * u;
  double ctop_x = x + 48.0 * u, ctop_y = y - 14.0 * u;
  double cbot_x = x + 48.0 * u, cbot_y = y + 78.0 * u;

  for (int py = by0; py < by1; py++) {
    for (int px = bx0; px < bx1; px++) {
      double d1 = dist_quad_bezier(px + 0.5, py + 0.5, p0x, p0y, ctop_x, ctop_y, p1x, p1y);
      double d2 = dist_quad_bezier(px + 0.5, py + 0.5, p0x, p0y, cbot_x, cbot_y, p1x, p1y);
      double d = fmin(d1, d2) - half_sw;
      double cov = clampd(0.5 - d, 0.0, 1.0);
      if (cov > 0.0) blend_pixel(cv, px, py, color, cov);
    }
  }

  /* Pupil */
  fill_circle(cv, x + 48.0 * u, y + 32.0 * u, 13.0 * u, color);

  if (crossed) {
    stroke_segment_round(cv, x + 16.0 * u, y + 60.0 * u, x + 80.0 * u, y + 4.0 * u, 20.0 * u, cutout);
    stroke_segment_round(cv, x + 16.0 * u, y + 60.0 * u, x + 80.0 * u, y + 4.0 * u, 8.0 * u, color);
  }
}

/* Keyboard icon on 20x14 grid matching Keyboard.qml */
static void draw_keyboard(Canvas *cv, double x, double y, double height, Color color) {
  double u = height / 14.0;
  double w = 20.0 * u;
  stroke_rrect_inside(cv, x, y, w, height, 2.0 * u, 2.0 * u, color);
  for (int idx = 0; idx < 10; idx++) {
    double kx = x + (3.0 + (idx % 5) * 3.0) * u;
    double ky = y + (3.0 + (idx / 5) * 3.0) * u;
    fill_rect(cv, kx, ky, 2.0 * u, 2.0 * u, color, 1.0);
  }
  fill_rect(cv, x + 6.0 * u, y + 9.0 * u, 8.0 * u, 2.0 * u, color, 1.0);
}

/* Simple crisp arrow cursor */
static void draw_cursor_arrow(Canvas *cv, double x, double y, int scale) {
  static const double pts[7][2] = {
    { 0, 0 }, { 0, 17 }, { 4.2, 13.0 }, { 7.5, 19.5 }, { 10.2, 18.2 }, { 7.0, 11.8 }, { 12.2, 11.8 }
  };
  double s = (double)scale;
  double poly[7][2];
  double minx = 1e9, miny = 1e9, maxx = -1e9, maxy = -1e9;
  for (int i = 0; i < 7; i++) {
    poly[i][0] = x + pts[i][0] * s;
    poly[i][1] = y + pts[i][1] * s;
    if (poly[i][0] < minx) minx = poly[i][0];
    if (poly[i][1] < miny) miny = poly[i][1];
    if (poly[i][0] > maxx) maxx = poly[i][0];
    if (poly[i][1] > maxy) maxy = poly[i][1];
  }
  Color outline = { 0x10, 0x10, 0x16 };
  Color white = { 0xf5, 0xf5, 0xfa };
  int x0 = (int)floor(minx - 2.0 * s), y0 = (int)floor(miny - 2.0 * s);
  int x1 = (int)ceil(maxx + 2.0 * s), y1 = (int)ceil(maxy + 2.0 * s);
  if (x0 < cv->clip_x0) x0 = cv->clip_x0;
  if (y0 < cv->clip_y0) y0 = cv->clip_y0;
  if (x1 > cv->clip_x1) x1 = cv->clip_x1;
  if (y1 > cv->clip_y1) y1 = cv->clip_y1;

  for (int py = y0; py < y1; py++) {
    double sy = py + 0.5;
    for (int px = x0; px < x1; px++) {
      double sx = px + 0.5;
      bool inside = false;
      double edge_d = 1e9;
      for (int i = 0, j = 6; i < 7; j = i++) {
        double xi = poly[i][0], yi = poly[i][1];
        double xj = poly[j][0], yj = poly[j][1];
        if ((yi > sy) != (yj > sy) && sx < (xj - xi) * (sy - yi) / (yj - yi) + xi) {
          inside = !inside;
        }
        double d = dist_segment(sx, sy, xi, yi, xj, yj);
        if (d < edge_d) edge_d = d;
      }
      double sd = inside ? -edge_d : edge_d;
      double out_cov = clampd(0.5 - (sd - 1.1 * s), 0.0, 1.0);
      if (out_cov > 0.0) blend_pixel(cv, px, py, outline, out_cov);
      double in_cov = clampd(0.5 - sd, 0.0, 1.0);
      if (in_cov > 0.0) blend_pixel(cv, px, py, white, in_cov);
    }
  }
}

/* UTF-8 decoder */
static uint32_t utf8_next(const char **p) {
  const unsigned char *s = (const unsigned char *)*p;
  if (!*s) return 0;
  uint32_t cp;
  if (s[0] < 0x80) {
    cp = s[0];
    *p += 1;
  } else if ((s[0] & 0xe0) == 0xc0 && s[1]) {
    cp = ((uint32_t)(s[0] & 0x1f) << 6) | (s[1] & 0x3f);
    *p += 2;
  } else if ((s[0] & 0xf0) == 0xe0 && s[1] && s[2]) {
    cp = ((uint32_t)(s[0] & 0x0f) << 12) | ((uint32_t)(s[1] & 0x3f) << 6) | (s[2] & 0x3f);
    *p += 3;
  } else if ((s[0] & 0xf8) == 0xf0 && s[1] && s[2] && s[3]) {
    cp = ((uint32_t)(s[0] & 0x07) << 18) | ((uint32_t)(s[1] & 0x3f) << 12) |
         ((uint32_t)(s[2] & 0x3f) << 6) | (s[3] & 0x3f);
    *p += 4;
  } else {
    cp = 0xfffd;
    *p += 1;
  }
  return cp;
}

static size_t utf8_count(const char *s) {
  size_t n = 0;
  while (*s) {
    utf8_next(&s);
    n++;
  }
  return n;
}

static double measure_text_px(Renderer *r, const char *text, int px_size) {
  if (!r || !r->has_font || !text || !*text) return 0.0;
  FT_Set_Pixel_Sizes(r->face, 0, (FT_UInt)px_size);
  double pen = 0.0;
  const char *p = text;
  while (*p) {
    uint32_t cp = utf8_next(&p);
    if (FT_Load_Char(r->face, cp, FT_LOAD_DEFAULT) == 0) {
      pen += r->face->glyph->advance.x / 64.0;
    }
  }
  return pen;
}

static void draw_text_px(Renderer *r, Canvas *cv, const char *text, int px_size,
                         double x, double cy, Color color) {
  if (!r || !r->has_font || !text || !*text) return;
  FT_Set_Pixel_Sizes(r->face, 0, (FT_UInt)px_size);
  /* Vertically center cap height on cy */
  double asc = r->face->size->metrics.ascender / 64.0;
  double desc = r->face->size->metrics.descender / 64.0;
  double baseline = cy + (asc + desc) * 0.5 - desc * 0.15;
  double pen_x = x;

  const char *p = text;
  while (*p) {
    uint32_t cp = utf8_next(&p);
    if (FT_Load_Char(r->face, cp, FT_LOAD_RENDER | FT_LOAD_TARGET_NORMAL) != 0) continue;
    FT_GlyphSlot g = r->face->glyph;
    FT_Bitmap *bm = &g->bitmap;
    int gx = (int)lround(pen_x) + g->bitmap_left;
    int gy = (int)lround(baseline) - g->bitmap_top;
    for (unsigned int row = 0; row < bm->rows; row++) {
      int py = gy + (int)row;
      if (py < cv->clip_y0 || py >= cv->clip_y1) continue;
      for (unsigned int col = 0; col < bm->width; col++) {
        int px = gx + (int)col;
        if (px < cv->clip_x0 || px >= cv->clip_x1) continue;
        uint8_t v = bm->buffer[row * (unsigned int)bm->pitch + col];
        if (v > 0) blend_pixel(cv, px, py, color, v / 255.0);
      }
    }
    pen_x += g->advance.x / 64.0;
  }
}

Renderer *renderer_create(const char *font_path) {
  Renderer *r = calloc(1, sizeof(*r));
  if (!r) return NULL;
  if (FT_Init_FreeType(&r->ft) == 0) {
    if (font_path && FT_New_Face(r->ft, font_path, 0, &r->face) == 0) {
      r->has_font = true;
    }
  }
  return r;
}

void renderer_destroy(Renderer *r) {
  if (!r) return;
  if (r->has_font) FT_Done_Face(r->face);
  if (r->ft) FT_Done_FreeType(r->ft);
  free(r);
}

void renderer_draw(Renderer *r, uint32_t *pixels, int width, int height,
                   int stride_px, int scale, const SplashState *state,
                   bool draw_cursor, Rect *out_eye_rect, Rect *out_layout_rect) {
  if (scale < 1) scale = 1;
  Canvas cv = {
    .px = pixels,
    .w = width,
    .h = height,
    .stride = stride_px,
    .clip_x0 = 0, .clip_y0 = 0, .clip_x1 = width, .clip_y1 = height,
  };

  /* Clear to background */
  uint32_t bg_packed = pack_xrgb(state->colors.background);
  for (int y = 0; y < height; y++) {
    uint32_t *row = pixels + y * stride_px;
    for (int x = 0; x < width; x++) row[x] = bg_packed;
  }

  double s = (double)scale;
  double lw = width / s;
  double lh = height / s;

  /* Logo */
  double logo_w = fmin(810.0, lw - 80.0);
  if (logo_w < 81.0) logo_w = 81.0;
  double logo_h = logo_w * 19.0 / 81.0;
  double logo_x = (lw - logo_w) * 0.5;
  double logo_y = (lh - logo_h) * 0.5;
  draw_logo(&cv, logo_x * s, logo_y * s, logo_w * s, logo_h * s, state->colors.accent);

  /* Password field coordinates (shared with progress bar & message) */
  double field_w = 286.0;
  double field_h = 48.0;
  double field_x = (lw - field_w) * 0.5;
  double field_y = logo_y + logo_h + 40.0;

  if (out_eye_rect) *out_eye_rect = (Rect){ 0, 0, 0, 0 };
  if (out_layout_rect) *out_layout_rect = (Rect){ 0, 0, 0, 0 };

  if (state->phase == PHASE_PASSWORD) {
    Color field_col = state->password_failed ? state->colors.error : state->colors.foreground;
    Color field_bg = blend_color(state->colors.background, (Color){ 0, 0, 0 }, 0.05);

    /* Lock icon */
    double lock_h = field_h * 0.8;
    double lock_w = lock_h * 84.0 / 96.0;
    double lock_x = field_x - 15.0 - lock_w;
    double lock_y = field_y + (field_h - lock_h) * 0.5;
    draw_lock(&cv, lock_x * s, lock_y * s, lock_h * s, field_col, state->colors.background);

    /* Field fill + 2px border */
    fill_rect(&cv, field_x * s, field_y * s, field_w * s, field_h * s, field_bg, 1.0);
    stroke_rrect_inside(&cv, field_x * s, field_y * s, field_w * s, field_h * s, 0.0, 2.0 * s, field_col);

    /* Eye icon */
    double eye_h = 14.0;
    double eye_w = eye_h * 96.0 / 64.0;
    double eye_x = field_x + field_w - 16.0 - eye_w;
    double eye_y = field_y + (field_h - eye_h) * 0.5;
    draw_eye(&cv, eye_x * s, eye_y * s, eye_h * s, field_col, field_bg, !state->password_revealed);
    if (out_eye_rect) {
      *out_eye_rect = (Rect){ eye_x - 8.0, eye_y - 8.0, eye_w + 16.0, eye_h + 16.0 };
    }

    double content_end = field_w - 16.0 - eye_w - 8.0;
    if (state->password_revealed) {
      int clip_x0 = (int)floor((field_x + 18.0) * s);
      int clip_x1 = (int)ceil((field_x + content_end) * s);
      int clip_y0 = (int)floor((field_y + 2.0) * s);
      int clip_y1 = (int)ceil((field_y + field_h - 2.0) * s);
      Canvas tcv = cv;
      if (clip_x0 > tcv.clip_x0) tcv.clip_x0 = clip_x0;
      if (clip_x1 < tcv.clip_x1) tcv.clip_x1 = clip_x1;
      if (clip_y0 > tcv.clip_y0) tcv.clip_y0 = clip_y0;
      if (clip_y1 < tcv.clip_y1) tcv.clip_y1 = clip_y1;

      int font_px = (int)lround(20.0 * s);
      double tw = measure_text_px(r, state->password, font_px);
      double box_w = (content_end - 18.0) * s;
      double tx = (field_x + 18.0) * s + fmin(0.0, box_w - tw);
      draw_text_px(r, &tcv, state->password, font_px, tx, (field_y + field_h * 0.5) * s,
                   state->colors.foreground);
    } else {
      int max_dots = (int)floor((content_end - 27.0) / 12.0) + 1;
      if (max_dots < 0) max_dots = 0;
      int n = (int)utf8_count(state->password);
      if (n > max_dots) n = max_dots;
      for (int i = 0; i < n; i++) {
        double cx = (field_x + 20.0 + i * 12.0 + 3.5) * s;
        double cy = (field_y + field_h * 0.5) * s;
        fill_circle(&cv, cx, cy, 3.5 * s, state->colors.foreground);
      }
    }

    /* Bottom-right layout switcher */
    if (state->layout_count > 1) {
      Color tint = state->colors.foreground;
      if (state->layout_flash_start_ms > 0 && state->now_ms >= state->layout_flash_start_ms) {
        double elapsed = (double)(state->now_ms - state->layout_flash_start_ms);
        if (elapsed < 450.0) {
          double t = elapsed / 450.0;
          double eased = 1.0 - (1.0 - t) * (1.0 - t); /* OutQuad */
          tint = blend_color(state->colors.accent, state->colors.foreground, eased);
        }
      }
      const char *label = state->layout_labels[state->layout_index];
      int font_px = (int)lround(16.0 * s);
      double label_w = measure_text_px(r, label, font_px) / s;
      double kb_h = 14.0;
      double kb_w = 20.0;
      double row_w = label_w + 10.0 + kb_w;
      double row_h = 18.0;
      double rx = lw - 32.0 - row_w;
      double ry = lh - 32.0 - row_h;

      draw_text_px(r, &cv, label, font_px, rx * s, (ry + row_h * 0.5) * s, tint);
      draw_keyboard(&cv, (rx + label_w + 10.0) * s, (ry + (row_h - kb_h) * 0.5) * s, kb_h * s, tint);
      if (out_layout_rect) {
        *out_layout_rect = (Rect){ rx - 8.0, ry - 8.0, row_w + 16.0, row_h + 16.0 };
      }
    }
  }

  /* Boot hook message under field/logo */
  if (state->message[0]) {
    int font_px = (int)lround(16.0 * s);
    double max_w = (lw - 80.0) * s;
    char buf[MAX_MESSAGE_BYTES];
    snprintf(buf, sizeof(buf), "%s", state->message);
    double tw = measure_text_px(r, buf, font_px);
    if (tw > max_w && max_w > 40.0) {
      size_t len = strlen(buf);
      while (len > 3) {
        len--;
        while (len > 0 && ((unsigned char)buf[len] & 0xc0) == 0x80) len--;
        buf[len] = '\0';
        char tmp[MAX_MESSAGE_BYTES];
        snprintf(tmp, sizeof(tmp), "%s...", buf);
        if (measure_text_px(r, tmp, font_px) <= max_w) {
          snprintf(buf, sizeof(buf), "%s", tmp);
          tw = measure_text_px(r, buf, font_px);
          break;
        }
      }
    }
    double mx = (width - tw) * 0.5;
    double my = (field_y + field_h + 24.0 + 8.0) * s;
    draw_text_px(r, &cv, buf, font_px, mx, my, state->colors.foreground);
  }

  /* Pointer cursor */
  if (draw_cursor && state->pointer_visible && state->phase == PHASE_PASSWORD) {
    draw_cursor_arrow(&cv, state->pointer_x * s, state->pointer_y * s, scale);
  }
}

bool renderer_write_ppm(const char *path, const uint32_t *pixels, int width, int height) {
  FILE *f = fopen(path, "wb");
  if (!f) return false;
  fprintf(f, "P6\n%d %d\n255\n", width, height);
  uint8_t *row = malloc((size_t)width * 3);
  if (!row) {
    fclose(f);
    return false;
  }
  for (int y = 0; y < height; y++) {
    for (int x = 0; x < width; x++) {
      uint32_t p = pixels[y * width + x];
      row[x * 3 + 0] = (uint8_t)((p >> 16) & 0xff);
      row[x * 3 + 1] = (uint8_t)((p >> 8) & 0xff);
      row[x * 3 + 2] = (uint8_t)(p & 0xff);
    }
    fwrite(row, 1, (size_t)width * 3, f);
  }
  free(row);
  fclose(f);
  return true;
}
