#include "splash.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <libudev.h>

#define REVEAL_TIMEOUT_MS 15000
#define POINTER_HIDE_MS 3000

uint64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

typedef struct {
  SplashState ui;
  DrmState drm;
  Renderer *renderer;
  InputState *input;

  int inotify_fd;
  int sig_fd;
  int run_dirfd;
  struct udev *udev;
  struct udev_monitor *udev_mon;
  int udev_fd;

  int request_id;
  int submitted_id;
  int unlocked_id;
  char request_cmd[1024];

  pid_t unlock_pid;
  bool dirty;
  bool running;
  bool dismissed;
  bool init_failed;
  bool ready_written;
} App;

static void write_file_atomic(const char *path, const char *content) {
  char tmp[512];
  snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
  int fd = open(tmp, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) {
    fd = open(path, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    ssize_t unused = write(fd, content, strlen(content));
    (void)unused;
    close(fd);
    return;
  }
  ssize_t unused = write(fd, content, strlen(content));
  (void)unused;
  close(fd);
  rename(tmp, path);
}

static bool read_file_small(const char *path, char *buf, size_t cap) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  ssize_t n = read(fd, buf, cap - 1);
  close(fd);
  if (n < 0) return false;
  buf[n] = '\0';
  return true;
}

/* Parse Layouts.qml labels from comma-separated XKBLAYOUT and XKBVARIANT */
static void parse_layouts(SplashState *ui, const char *layout_env, const char *variant_env) {
  char names[MAX_LAYOUTS][24];
  char vars[MAX_LAYOUTS][24];
  memset(names, 0, sizeof(names));
  memset(vars, 0, sizeof(vars));

  const char *src = (layout_env && *layout_env) ? layout_env : "us";
  int count = 0;
  const char *p = src;
  while (*p && count < MAX_LAYOUTS) {
    const char *c = strchr(p, ',');
    size_t len = c ? (size_t)(c - p) : strlen(p);
    if (len >= sizeof(names[0])) len = sizeof(names[0]) - 1;
    memcpy(names[count], p, len);
    names[count][len] = '\0';
    count++;
    if (!c) break;
    p = c + 1;
  }
  if (count == 0) {
    strcpy(names[0], "us");
    count = 1;
  }

  if (variant_env && *variant_env) {
    int vi = 0;
    p = variant_env;
    while (*p && vi < count) {
      const char *c = strchr(p, ',');
      size_t len = c ? (size_t)(c - p) : strlen(p);
      if (len >= sizeof(vars[0])) len = sizeof(vars[0]) - 1;
      memcpy(vars[vi], p, len);
      vars[vi][len] = '\0';
      vi++;
      if (!c) break;
      p = c + 1;
    }
  }

  ui->layout_count = count;
  ui->layout_index = 0;
  for (int i = 0; i < count; i++) {
    bool shared = false;
    for (int j = 0; j < count; j++) {
      if (j != i && strcmp(names[i], names[j]) == 0) {
        shared = true;
        break;
      }
    }
    char raw[64];
    if (shared && vars[i][0]) {
      snprintf(raw, sizeof(raw), "%.23s %.23s", names[i], vars[i]);
    } else {
      snprintf(raw, sizeof(raw), "%.23s", names[i]);
    }
    for (size_t k = 0; raw[k]; k++) raw[k] = (char)toupper((unsigned char)raw[k]);
    snprintf(ui->layout_labels[i], sizeof(ui->layout_labels[i]), "%.31s", raw);
  }
}

static void touch_reveal_timer(App *app) {
  if (app->ui.password_revealed && !app->ui.password_reveal_held) {
    app->ui.reveal_deadline_ms = now_ms() + REVEAL_TIMEOUT_MS;
  }
}

static void set_revealed(App *app, bool shown, bool held) {
  bool active = shown && app->ui.phase == PHASE_PASSWORD;
  app->ui.password_reveal_held = held && active;
  app->ui.password_revealed = active;
  app->ui.reveal_deadline_ms = (active && !app->ui.password_reveal_held)
                                 ? (now_ms() + REVEAL_TIMEOUT_MS) : 0;
  app->dirty = true;
}

static void hide_pointer(App *app) {
  if (app->ui.pointer_visible) {
    app->ui.pointer_visible = false;
    app->ui.pointer_hide_ms = 0;
    app->dirty = true;
  }
}

static void clear_password(App *app) {
  explicit_bzero(app->ui.password, sizeof(app->ui.password));
  app->ui.password_len = 0;
  input_reset_compose(app->input);
}

/* Spawn /usr/lib/omarchy-splash/answer <id> <args...> with password on stdin */
static void submit_password(App *app) {
  if (app->ui.phase != PHASE_PASSWORD || app->request_id == app->submitted_id) return;
  if (!app->request_cmd[0]) return;

  char pw[MAX_PASSWORD_BYTES];
  size_t pw_len = app->ui.password_len;
  memcpy(pw, app->ui.password, pw_len);
  pw[pw_len] = '\0';

  /* Split request_cmd on spaces without a shell, matching Plymouth & shell.qml */
  char cmd_copy[1024];
  snprintf(cmd_copy, sizeof(cmd_copy), "%s", app->request_cmd);
  char *argv[64];
  char id_str[32];
  snprintf(id_str, sizeof(id_str), "%d", app->request_id);
  int argc = 0;
  argv[argc++] = SPLASH_ANSWER_BIN;
  argv[argc++] = id_str;

  char *save = NULL;
  for (char *tok = strtok_r(cmd_copy, " ", &save); tok && argc < 63; tok = strtok_r(NULL, " ", &save)) {
    if (*tok) argv[argc++] = tok;
  }
  argv[argc] = NULL;

  int pipefd[2];
  if (pipe2(pipefd, O_CLOEXEC) != 0) {
    explicit_bzero(pw, sizeof(pw));
    app->ui.password_failed = true;
    app->ui.phase = PHASE_PASSWORD;
    app->dirty = true;
    return;
  }

  pid_t pid = fork();
  if (pid < 0) {
    close(pipefd[0]);
    close(pipefd[1]);
    explicit_bzero(pw, sizeof(pw));
    app->ui.password_failed = true;
    app->ui.phase = PHASE_PASSWORD;
    app->dirty = true;
    return;
  }

  if (pid == 0) {
    close(pipefd[1]);
    dup2(pipefd[0], STDIN_FILENO);
    close(pipefd[0]);
    sigset_t empty;
    sigemptyset(&empty);
    sigprocmask(SIG_SETMASK, &empty, NULL);
    signal(SIGPIPE, SIG_DFL);
    execv(SPLASH_ANSWER_BIN, argv);
    _exit(127);
  }

  app->submitted_id = app->request_id;
  app->unlock_pid = pid;
  clear_password(app);
  app->ui.password_failed = false;
  set_revealed(app, false, false);
  hide_pointer(app);
  app->ui.pointer_centered = false;
  app->ui.phase = PHASE_PROGRESS;
  app->dirty = true;

  close(pipefd[0]);
  size_t off = 0;
  while (off < pw_len) {
    ssize_t w = write(pipefd[1], pw + off, pw_len - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (w == 0) break;
    off += (size_t)w;
  }
  close(pipefd[1]);
  explicit_bzero(pw, sizeof(pw));
}

static void read_request_file(App *app) {
  char buf[1536];
  if (!read_file_small(SPLASH_RUN_DIR "/request", buf, sizeof(buf))) return;

  int id = 0;
  char cmd[1024] = { 0 };
  char *save = NULL;
  for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
    if (strncmp(line, "id=", 3) == 0) {
      id = atoi(line + 3);
    } else if (strncmp(line, "command=", 8) == 0) {
      snprintf(cmd, sizeof(cmd), "%s", line + 8);
    }
  }
  if (id <= app->request_id || !cmd[0]) return;
  app->request_id = id;
  snprintf(app->request_cmd, sizeof(app->request_cmd), "%s", cmd);

  if (app->unlock_pid > 0) return;

  char ans[64];
  if (read_file_small(SPLASH_RUN_DIR "/answering", ans, sizeof(ans)) && atoi(ans) == id) {
    app->submitted_id = id;
    app->ui.phase = PHASE_PROGRESS;
    app->dirty = true;
  } else {
    app->ui.phase = PHASE_PASSWORD;
    app->dirty = true;
  }
}

static void read_unlocked_file(App *app) {
  char buf[64];
  if (!read_file_small(SPLASH_RUN_DIR "/unlocked", buf, sizeof(buf))) return;
  int id = atoi(buf);
  if (id <= 0 || id != app->request_id || id == app->unlocked_id) return;

  app->unlocked_id = id;
  if (app->unlock_pid > 0) return;

  app->submitted_id = id;
  clear_password(app);
  app->ui.password_failed = false;
  set_revealed(app, false, false);
  hide_pointer(app);
  app->ui.pointer_centered = false;
  app->ui.phase = PHASE_PROGRESS;
  app->dirty = true;
}

static void read_message_file(App *app) {
  char buf[MAX_MESSAGE_BYTES];
  if (!read_file_small(SPLASH_RUN_DIR "/message", buf, sizeof(buf))) return;
  size_t len = strlen(buf);
  while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' || buf[len - 1] == ' ')) {
    buf[--len] = '\0';
  }
  if (strcmp(app->ui.message, buf) != 0) {
    snprintf(app->ui.message, sizeof(app->ui.message), "%s", buf);
    app->dirty = true;
  }
}

/* Input callbacks */
static void cb_append(void *ctx, const char *utf8) {
  App *app = ctx;
  if (app->ui.phase != PHASE_PASSWORD) return;
  hide_pointer(app);
  /* Filter C0, DEL, C1 (U+0080..U+009F = 0xC2 0x80..0x9F) */
  const unsigned char *p = (const unsigned char *)utf8;
  bool changed = false;
  while (*p && app->ui.password_len + 4 < MAX_PASSWORD_BYTES) {
    if (*p < 0x20 || *p == 0x7f) { p++; continue; }
    if (p[0] == 0xc2 && p[1] >= 0x80 && p[1] <= 0x9f) { p += 2; continue; }
    app->ui.password[app->ui.password_len++] = (char)*p++;
    changed = true;
  }
  app->ui.password[app->ui.password_len] = '\0';
  if (changed) {
    app->ui.password_failed = false;
    touch_reveal_timer(app);
    app->dirty = true;
  }
}

static void cb_remove_last(void *ctx) {
  App *app = ctx;
  if (app->ui.phase != PHASE_PASSWORD) return;
  hide_pointer(app);
  if (app->ui.password_len > 0) {
    size_t len = app->ui.password_len - 1;
    while (len > 0 && ((unsigned char)app->ui.password[len] & 0xc0) == 0x80) len--;
    app->ui.password[len] = '\0';
    app->ui.password_len = len;
    app->dirty = true;
  }
  touch_reveal_timer(app);
}

static void cb_clear(void *ctx) {
  App *app = ctx;
  if (app->ui.phase != PHASE_PASSWORD) return;
  hide_pointer(app);
  if (app->ui.password_len > 0) {
    clear_password(app);
    app->dirty = true;
  }
  touch_reveal_timer(app);
}

static void cb_submit(void *ctx) {
  submit_password((App *)ctx);
}

static void cb_dismiss(void *ctx) {
  App *app = ctx;
  app->dismissed = true;
  write_file_atomic(SPLASH_RUN_DIR "/dismissed", "1\n");
  app->running = false;
}

static void cb_toggle_reveal(void *ctx) {
  App *app = ctx;
  set_revealed(app, !app->ui.password_revealed, false);
}

static void cb_hold_reveal(void *ctx, bool down) {
  App *app = ctx;
  if (down) {
    set_revealed(app, true, true);
  } else if (app->ui.password_reveal_held) {
    set_revealed(app, false, false);
  }
}

static void cb_next_layout(void *ctx) {
  App *app = ctx;
  if (app->ui.layout_count <= 1) return;
  app->ui.layout_index = (app->ui.layout_index + 1) % app->ui.layout_count;
  app->ui.layout_flash_start_ms = now_ms();
  input_set_layout_index(app->input, app->ui.layout_index);
  input_reset_compose(app->input);
  touch_reveal_timer(app);
  app->dirty = true;
}

static void cb_pointer_move(void *ctx, double dx, double dy) {
  App *app = ctx;
  if (app->ui.phase != PHASE_PASSWORD || app->drm.output_count <= 0) return;
  DrmOutput *out = &app->drm.outputs[0];
  double lw = (double)out->mode_w / out->scale;
  double lh = (double)out->mode_h / out->scale;
  if (!app->ui.pointer_centered) {
    app->ui.pointer_x = lw * 0.5;
    app->ui.pointer_y = lh * 0.5;
    app->ui.pointer_centered = true;
  }
  app->ui.pointer_x += dx;
  app->ui.pointer_y += dy;
  if (app->ui.pointer_x < 0) app->ui.pointer_x = 0;
  if (app->ui.pointer_y < 0) app->ui.pointer_y = 0;
  if (app->ui.pointer_x > lw - 1) app->ui.pointer_x = lw - 1;
  if (app->ui.pointer_y > lh - 1) app->ui.pointer_y = lh - 1;
  app->ui.pointer_visible = true;
  app->ui.pointer_hide_ms = now_ms() + POINTER_HIDE_MS;
  app->dirty = true;
}

static void cb_pointer_move_abs(void *ctx, double nx, double ny) {
  App *app = ctx;
  if (app->ui.phase != PHASE_PASSWORD || app->drm.output_count <= 0) return;
  DrmOutput *out = &app->drm.outputs[0];
  double lw = (double)out->mode_w / out->scale;
  double lh = (double)out->mode_h / out->scale;
  double x = nx * lw;
  double y = ny * lh;
  if (x < 0) x = 0;
  if (y < 0) y = 0;
  if (x > lw - 1) x = lw - 1;
  if (y > lh - 1) y = lh - 1;
  app->ui.pointer_x = x;
  app->ui.pointer_y = y;
  app->ui.pointer_centered = true;
  app->ui.pointer_visible = true;
  app->ui.pointer_hide_ms = now_ms() + POINTER_HIDE_MS;
  app->dirty = true;
}

static bool point_in_rect(double x, double y, Rect r) {
  return r.w > 0 && r.h > 0 && x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h;
}

static void handle_hit_output(App *app, DrmOutput *out, double lx, double ly) {
  if (app->ui.phase != PHASE_PASSWORD || !out) return;
  if (point_in_rect(lx, ly, out->eye_rect)) {
    cb_toggle_reveal(app);
  } else if (point_in_rect(lx, ly, out->layout_rect)) {
    cb_next_layout(app);
  }
}

static void cb_pointer_click(void *ctx) {
  App *app = ctx;
  if (!app->ui.pointer_visible || app->drm.output_count <= 0) return;
  handle_hit_output(app, &app->drm.outputs[0], app->ui.pointer_x, app->ui.pointer_y);
}

static void cb_touch_tap(void *ctx, double nx, double ny) {
  App *app = ctx;
  if (app->drm.output_count <= 0) return;
  /* Prefer an internal panel (eDP/DSI/LVDS) for laptop touchscreens when an
   * external monitor is first in the output list; otherwise fall back to 0. */
  DrmOutput *target = &app->drm.outputs[0];
  for (int i = 0; i < app->drm.output_count; i++) {
    if (app->drm.outputs[i].is_internal) {
      target = &app->drm.outputs[i];
      break;
    }
  }
  double lw = (double)target->mode_w / target->scale;
  double lh = (double)target->mode_h / target->scale;
  handle_hit_output(app, target, nx * lw, ny * lh);
}

static void cb_power_button(void *ctx) {
  (void)ctx;
  pid_t pid = fork();
  if (pid == 0) {
    sigset_t empty;
    sigemptyset(&empty);
    sigprocmask(SIG_SETMASK, &empty, NULL);
    execl(SPLASH_POWER_BIN, SPLASH_POWER_BIN, (char *)NULL);
    _exit(127);
  }
}

static bool step_animations(App *app, uint64_t now) {
  bool animating = false;
  app->ui.now_ms = now;

  if (app->ui.layout_flash_start_ms > 0) {
    if (now - app->ui.layout_flash_start_ms >= 450) {
      app->ui.layout_flash_start_ms = 0;
    } else {
      animating = true;
    }
    app->dirty = true;
  }

  if (app->ui.reveal_deadline_ms > 0 && now >= app->ui.reveal_deadline_ms) {
    set_revealed(app, false, false);
  }

  if (app->ui.pointer_hide_ms > 0 && now >= app->ui.pointer_hide_ms) {
    hide_pointer(app);
  }

  return animating;
}

static int run_preview(int argc, char **argv) {
  int w = 1280, h = 800, scale = 1;
  const char *out_path = NULL;
  const char *phase_str = "splash";
  const char *pw = "";
  const char *layouts = "us";
  const char *variants = "";
  const char *msg = "";
  const char *colors_path = NULL;
  bool revealed = false, failed = false, cursor = false, flash = false;

  for (int i = 2; i < argc; i++) {
    if (strcmp(argv[i], "--phase") == 0 && i + 1 < argc) phase_str = argv[++i];
    else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) out_path = argv[++i];
    else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) w = atoi(argv[++i]);
    else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) h = atoi(argv[++i]);
    else if (strcmp(argv[i], "--scale") == 0 && i + 1 < argc) scale = atoi(argv[++i]);
    else if (strcmp(argv[i], "--password") == 0 && i + 1 < argc) pw = argv[++i];
    else if (strcmp(argv[i], "--layouts") == 0 && i + 1 < argc) layouts = argv[++i];
    else if (strcmp(argv[i], "--variants") == 0 && i + 1 < argc) variants = argv[++i];
    else if (strcmp(argv[i], "--message") == 0 && i + 1 < argc) msg = argv[++i];
    else if (strcmp(argv[i], "--colors") == 0 && i + 1 < argc) colors_path = argv[++i];
    else if (strcmp(argv[i], "--progress") == 0 && i + 1 < argc) i++;
    else if (strcmp(argv[i], "--revealed") == 0) revealed = true;
    else if (strcmp(argv[i], "--failed") == 0) failed = true;
    else if (strcmp(argv[i], "--cursor") == 0) cursor = true;
    else if (strcmp(argv[i], "--flash") == 0) flash = true;
  }

  if (!out_path) {
    fprintf(stderr, "usage: omarchy-splashd --render-preview --out file.ppm [options]\n");
    return 1;
  }

  SplashState ui;
  memset(&ui, 0, sizeof(ui));
  splash_colors_load(&ui.colors, colors_path);
  parse_layouts(&ui, layouts, variants);
  if (strcmp(phase_str, "password") == 0) ui.phase = PHASE_PASSWORD;
  else if (strcmp(phase_str, "progress") == 0) ui.phase = PHASE_PROGRESS;
  else ui.phase = PHASE_SPLASH;
  snprintf(ui.password, sizeof(ui.password), "%s", pw);
  ui.password_len = strlen(ui.password);
  ui.password_revealed = revealed;
  ui.password_failed = failed;
  snprintf(ui.message, sizeof(ui.message), "%s", msg);
  ui.now_ms = 1000;
  if (flash) ui.layout_flash_start_ms = 900;
  if (cursor) {
    ui.pointer_visible = true;
    ui.pointer_x = (double)w / scale * 0.5 + 115.0;
    ui.pointer_y = (double)h / scale * 0.5 + 135.0;
  }

  Renderer *r = renderer_create(SPLASH_FONT_PATH);
  uint32_t *buf = calloc((size_t)w * (size_t)h, sizeof(uint32_t));
  if (!r || !buf) return 1;

  renderer_draw(r, buf, w, h, w, scale, &ui, true, NULL, NULL);
  bool ok = renderer_write_ppm(out_path, buf, w, h);
  free(buf);
  renderer_destroy(r);
  return ok ? 0 : 1;
}

static void handle_udev_events(App *app) {
  if (!app->udev_mon) return;
  struct udev_device *dev;
  while ((dev = udev_monitor_receive_device(app->udev_mon)) != NULL) {
    const char *action = udev_device_get_action(dev);
    dev_t devnum = udev_device_get_devnum(dev);
    const char *devnode = udev_device_get_devnode(dev);
    if (action && strcmp(action, "remove") == 0) {
      if (drm_remove_card(&app->drm, devnum, devnode)) {
        if (app->drm.device_lost) {
          app->running = false;
        } else {
          app->dirty = true;
        }
      }
    } else if (action && strcmp(action, "change") == 0) {
      if (drm_reprobe_card(&app->drm, devnum, devnode)) {
        app->dirty = true;
      }
    }
    udev_device_unref(dev);
  }
}

static bool has_pending_stop_signal(App *app) {
  if (app->sig_fd < 0) return false;
  struct signalfd_siginfo si;
  while (read(app->sig_fd, &si, sizeof(si)) == (ssize_t)sizeof(si)) {
    if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT || si.ssi_signo == SIGHUP) {
      app->running = false;
    }
  }
  return !app->running;
}

static void cleanup_app(App *app, bool restore_vt) {
  drm_shutdown(&app->drm, restore_vt);

  if (app->input) {
    input_destroy(app->input);
    app->input = NULL;
  }
  if (app->renderer) {
    renderer_destroy(app->renderer);
    app->renderer = NULL;
  }
  if (app->udev_mon) {
    udev_monitor_unref(app->udev_mon);
    app->udev_mon = NULL;
  }
  if (app->udev) {
    udev_unref(app->udev);
    app->udev = NULL;
  }
  if (app->inotify_fd >= 0) {
    close(app->inotify_fd);
    app->inotify_fd = -1;
  }
  if (app->sig_fd >= 0) {
    close(app->sig_fd);
    app->sig_fd = -1;
  }
  if (app->run_dirfd >= 0) {
    close(app->run_dirfd);
    app->run_dirfd = -1;
  }
}

int main(int argc, char **argv) {
  if (argc >= 2 && strcmp(argv[1], "--render-preview") == 0) {
    return run_preview(argc, argv);
  }

  signal(SIGPIPE, SIG_IGN);

  App app;
  memset(&app, 0, sizeof(app));
  app.inotify_fd = -1;
  app.sig_fd = -1;
  app.run_dirfd = -1;
  app.udev_fd = -1;
  app.running = true;
  app.dirty = true;

  splash_colors_load(&app.ui.colors, SPLASH_RUN_DIR "/colors");
  parse_layouts(&app.ui, getenv("OMARCHY_SPLASH_XKBLAYOUT"), getenv("OMARCHY_SPLASH_XKBVARIANT"));

  const char *devices = getenv("OMARCHY_SPLASH_DRM_DEVICES");
  if (!devices || !*devices) devices = getenv("WLR_DRM_DEVICES");
  if (!devices || !*devices) devices = "/dev/dri/card0";

  int forced_scale = 0;
  const char *scale_env = getenv("OMARCHY_SPLASH_SCALE");
  if (scale_env && *scale_env) forced_scale = atoi(scale_env);

  /* Block termination signals before drm_init() switches the VT to graphics mode
   * so an early TERM/INT/HUP still runs cleanup_app() and restores the console. */
  sigset_t mask;
  sigemptyset(&mask);
  sigaddset(&mask, SIGTERM);
  sigaddset(&mask, SIGINT);
  sigaddset(&mask, SIGHUP);
  sigaddset(&mask, SIGCHLD);
  sigprocmask(SIG_BLOCK, &mask, NULL);
  app.sig_fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);

  /* Pre-open /run before switch_root empties / */
  app.run_dirfd = open("/run", O_RDONLY | O_DIRECTORY | O_CLOEXEC);

  if (!drm_init(&app.drm, devices, forced_scale)) {
    fprintf(stderr, "omarchy-splashd: no usable DRM outputs on %s\n", devices);
    cleanup_app(&app, true);
    return 1;
  }

  if (has_pending_stop_signal(&app)) {
    cleanup_app(&app, true);
    return 0;
  }

  app.renderer = renderer_create(SPLASH_FONT_PATH);
  if (!app.renderer) {
    cleanup_app(&app, true);
    return 1;
  }

  /* Watch /run/omarchy-splash for request, unlocked and message files */
  app.inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
  if (app.inotify_fd >= 0) {
    inotify_add_watch(app.inotify_fd, SPLASH_RUN_DIR, IN_MOVED_TO | IN_CLOSE_WRITE | IN_CREATE);
  }

  /* Watch DRM udev remove events so late KMS unbinding simpledrm wakes us even while idle */
  app.udev = udev_new();
  if (app.udev) {
    app.udev_mon = udev_monitor_new_from_netlink(app.udev, "udev");
    if (app.udev_mon) {
      if (udev_monitor_filter_add_match_subsystem_devtype(app.udev_mon, "drm", NULL) >= 0 &&
          udev_monitor_enable_receiving(app.udev_mon) >= 0) {
        app.udev_fd = udev_monitor_get_fd(app.udev_mon);
        if (app.udev_fd >= 0) {
          int fl = fcntl(app.udev_fd, F_GETFL, 0);
          if (fl >= 0) fcntl(app.udev_fd, F_SETFL, fl | O_NONBLOCK);
          fcntl(app.udev_fd, F_SETFD, FD_CLOEXEC);
        }
      } else {
        udev_monitor_unref(app.udev_mon);
        app.udev_mon = NULL;
      }
    }
  }

  /* Input (libinput + xkbcommon) */
  InputCallbacks cbs = {
    .on_append = cb_append,
    .on_remove_last = cb_remove_last,
    .on_clear = cb_clear,
    .on_submit = cb_submit,
    .on_dismiss = cb_dismiss,
    .on_toggle_reveal = cb_toggle_reveal,
    .on_hold_reveal = cb_hold_reveal,
    .on_next_layout = cb_next_layout,
    .on_pointer_move = cb_pointer_move,
    .on_pointer_move_abs = cb_pointer_move_abs,
    .on_pointer_click = cb_pointer_click,
    .on_touch_tap = cb_touch_tap,
    .on_power_button = cb_power_button,
  };
  app.input = input_create(getenv("OMARCHY_SPLASH_XKBMODEL"),
                           getenv("OMARCHY_SPLASH_XKBLAYOUT"),
                           getenv("OMARCHY_SPLASH_XKBVARIANT"),
                           getenv("OMARCHY_SPLASH_XKBOPTIONS"),
                           &cbs, &app);
  if (!app.input) {
    fprintf(stderr, "omarchy-splashd: failed to initialize input\n");
    cleanup_app(&app, true);
    return 1;
  }

  /* Pick up any request, unlocked notification or message written before we started */
  read_request_file(&app);
  read_unlocked_file(&app);
  read_message_file(&app);

  /* If a stop signal arrived during startup, restore VT without advertising ready */
  if (has_pending_stop_signal(&app)) {
    cleanup_app(&app, true);
    return 0;
  }

  while (app.running) {
    uint64_t now = now_ms();
    bool animating = step_animations(&app, now);

    if (app.dirty) {
      app.ui.now_ms = now;
      bool presented = drm_present(&app.drm, app.renderer, &app.ui);
      if (!presented) {
        if (app.drm.device_lost) {
          break;
        }
        if (!app.ready_written) {
          fprintf(stderr, "omarchy-splashd: initial drmModeSetCrtc failed on all outputs\n");
          app.init_failed = true;
          break;
        }
      }
      app.dirty = false;
      if (presented && !app.ready_written) {
        char pidbuf[32];
        snprintf(pidbuf, sizeof(pidbuf), "%d\n", (int)getpid());
        write_file_atomic(SPLASH_RUN_DIR "/splashd.pid", pidbuf);
        write_file_atomic(SPLASH_RUN_DIR "/ready", "1\n");
        app.ready_written = true;
      }
    }

    int timeout_ms = -1;
    if (animating) {
      timeout_ms = 16; /* ~60 fps while layout switch flash animates */
    }
    uint64_t next_deadline = 0;
    uint64_t rep = input_next_repeat_ms(app.input);
    if (rep > 0 && (next_deadline == 0 || rep < next_deadline)) next_deadline = rep;
    if (app.ui.reveal_deadline_ms > 0 && (next_deadline == 0 || app.ui.reveal_deadline_ms < next_deadline)) {
      next_deadline = app.ui.reveal_deadline_ms;
    }
    if (app.ui.pointer_hide_ms > 0 && (next_deadline == 0 || app.ui.pointer_hide_ms < next_deadline)) {
      next_deadline = app.ui.pointer_hide_ms;
    }
    if (next_deadline > 0) {
      int delta = next_deadline > now ? (int)(next_deadline - now) : 0;
      if (timeout_ms < 0 || delta < timeout_ms) timeout_ms = delta;
    }

    struct pollfd pfds[4];
    int nfds = 0;
    int idx_sig = -1, idx_ino = -1, idx_in = -1, idx_udev = -1;

    if (app.sig_fd >= 0) {
      idx_sig = nfds;
      pfds[nfds++] = (struct pollfd){ .fd = app.sig_fd, .events = POLLIN };
    }
    if (app.inotify_fd >= 0) {
      idx_ino = nfds;
      pfds[nfds++] = (struct pollfd){ .fd = app.inotify_fd, .events = POLLIN };
    }
    int in_fd = input_get_fd(app.input);
    if (in_fd >= 0) {
      idx_in = nfds;
      pfds[nfds++] = (struct pollfd){ .fd = in_fd, .events = POLLIN };
    }
    if (app.udev_fd >= 0) {
      idx_udev = nfds;
      pfds[nfds++] = (struct pollfd){ .fd = app.udev_fd, .events = POLLIN };
    }

    int prc = poll(pfds, (nfds_t)nfds, timeout_ms);
    if (prc < 0) {
      if (errno == EINTR) continue;
      break;
    }

    if (idx_sig >= 0 && (pfds[idx_sig].revents & POLLIN)) {
      struct signalfd_siginfo si;
      while (read(app.sig_fd, &si, sizeof(si)) == (ssize_t)sizeof(si)) {
        if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT || si.ssi_signo == SIGHUP) {
          app.running = false;
        } else if (si.ssi_signo == SIGCHLD) {
          int wstatus = 0;
          pid_t wpid;
          while ((wpid = waitpid(-1, &wstatus, WNOHANG)) > 0) {
            if (wpid == app.unlock_pid) {
              app.unlock_pid = 0;
              int code = WIFEXITED(wstatus) ? WEXITSTATUS(wstatus) : 1;
              if ((code == 0 || app.unlocked_id == app.request_id) && app.request_id == app.submitted_id) {
                app.dirty = true;
              } else {
                app.ui.password_failed = (code != 0);
                app.ui.phase = PHASE_PASSWORD;
                app.dirty = true;
              }
            }
          }
        }
      }
    }

    if (idx_udev >= 0 && (pfds[idx_udev].revents & POLLIN)) {
      handle_udev_events(&app);
    }

    if (!app.running) break;

    if (idx_ino >= 0 && (pfds[idx_ino].revents & POLLIN)) {
      char ibuf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
      while (read(app.inotify_fd, ibuf, sizeof(ibuf)) > 0) {
        /* Re-read request, unlocked and message on any directory update */
        read_request_file(&app);
        read_unlocked_file(&app);
        read_message_file(&app);
      }
    }

    if (idx_in >= 0 && (pfds[idx_in].revents & POLLIN)) {
      input_dispatch(app.input, app.ui.phase == PHASE_PASSWORD, app.ui.layout_count);
    }

    input_handle_repeat(app.input, now_ms(), app.ui.phase == PHASE_PASSWORD, app.ui.layout_count);
  }

  clear_password(&app);

  /* Keep console in graphics mode if omarchy-splash-hold is adopting the display */
  bool adopting = (app.run_dirfd >= 0)
    ? (faccessat(app.run_dirfd, "omarchy-splash-hold/adopt", F_OK, 0) == 0)
    : (access(SPLASH_ADOPT_PATH, F_OK) == 0);
  bool restore_vt = app.dismissed || app.drm.device_lost || app.init_failed || !app.ready_written || !adopting;
  if (!restore_vt) {
    /* Fast graphical handoff: release active FB via CLOSEFB, drop DRM master,
     * signal omarchy-splash-stop via pre-opened /run dirfd (survives switch_root),
     * and let the kernel reclaim remaining memory/fds immediately. */
    drm_shutdown(&app.drm, false);
    if (app.run_dirfd >= 0) {
      int rfd = openat(app.run_dirfd, "omarchy-splash/released", O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
      if (rfd >= 0) close(rfd);
    }
    _exit(0);
  }
  cleanup_app(&app, restore_vt);

  if (app.drm.device_lost) return 2;
  if (app.init_failed) return 1;
  return 0;
}
