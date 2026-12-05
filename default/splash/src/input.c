#include "splash.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <libinput.h>
#include <libudev.h>
#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon.h>

#define REPEAT_DELAY_MS 250
#define REPEAT_INTERVAL_MS 33
#define MAX_KEYBOARDS 32

struct InputState {
  struct udev *udev;
  struct libinput *li;

  struct xkb_context *xkb_ctx;
  struct xkb_keymap *xkb_keymap;
  struct xkb_state *xkb_state;
  struct xkb_compose_table *compose_table;
  struct xkb_compose_state *compose_state;

  struct libinput_device *keyboards[MAX_KEYBOARDS];
  int keyboard_count;

  InputCallbacks cbs;
  void *cb_ctx;

  bool repeat_active;
  uint32_t repeat_keycode;
  uint64_t repeat_next_ms;
  bool alt_f8_held;
};

static enum libinput_led compute_leds(struct xkb_state *state) {
  enum libinput_led leds = 0;
  if (!state) return leds;
  if (xkb_state_led_name_is_active(state, XKB_LED_NAME_CAPS) > 0) leds |= LIBINPUT_LED_CAPS_LOCK;
  if (xkb_state_led_name_is_active(state, XKB_LED_NAME_NUM) > 0) leds |= LIBINPUT_LED_NUM_LOCK;
  if (xkb_state_led_name_is_active(state, XKB_LED_NAME_SCROLL) > 0) leds |= LIBINPUT_LED_SCROLL_LOCK;
  return leds;
}

static void sync_keyboard_leds(InputState *in) {
  enum libinput_led leds = compute_leds(in->xkb_state);
  for (int i = 0; i < in->keyboard_count; i++) {
    libinput_device_led_update(in->keyboards[i], leds);
  }
}

static int open_restricted(const char *path, int flags, void *user_data) {
  (void)user_data;
  int fd = open(path, flags | O_CLOEXEC);
  return fd < 0 ? -errno : fd;
}

static void close_restricted(int fd, void *user_data) {
  (void)user_data;
  close(fd);
}

static const struct libinput_interface li_iface = {
  .open_restricted = open_restricted,
  .close_restricted = close_restricted,
};

static bool sys_led_lit(const char *suffix) {
  DIR *d = opendir("/sys/class/leds");
  if (!d) return false;
  size_t slen = strlen(suffix);
  struct dirent *de;
  bool lit = false;
  while ((de = readdir(d)) != NULL) {
    if (strncmp(de->d_name, "input", 5) != 0) continue;
    size_t nlen = strlen(de->d_name);
    if (nlen < slen + 2) continue;
    if (strcmp(de->d_name + nlen - slen, suffix) != 0) continue;
    if (de->d_name[nlen - slen - 1] != ':' || de->d_name[nlen - slen - 2] != ':') continue;
    char path[320];
    snprintf(path, sizeof(path), "/sys/class/leds/%s/brightness", de->d_name);
    FILE *f = fopen(path, "r");
    if (f) {
      int v = 0;
      if (fscanf(f, "%d", &v) == 1 && v != 0) lit = true;
      fclose(f);
    }
    if (lit) break;
  }
  closedir(d);
  return lit;
}

InputState *input_create(const char *model, const char *layout,
                         const char *variant, const char *options,
                         const InputCallbacks *cbs, void *ctx) {
  InputState *in = calloc(1, sizeof(*in));
  if (!in) return NULL;
  if (cbs) in->cbs = *cbs;
  in->cb_ctx = ctx;

  in->udev = udev_new();
  if (!in->udev) goto fail;
  in->li = libinput_udev_create_context(&li_iface, NULL, in->udev);
  if (!in->li) goto fail;
  if (libinput_udev_assign_seat(in->li, "seat0") != 0) goto fail;

  in->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  if (!in->xkb_ctx) goto fail;

  struct xkb_rule_names names = {
    .rules = NULL,
    .model = (model && *model) ? model : NULL,
    .layout = (layout && *layout) ? layout : NULL,
    .variant = (variant && *variant) ? variant : NULL,
    .options = (options && *options) ? options : NULL,
  };
  in->xkb_keymap = xkb_keymap_new_from_names(in->xkb_ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
  if (!in->xkb_keymap) {
    struct xkb_rule_names def = { 0 };
    in->xkb_keymap = xkb_keymap_new_from_names(in->xkb_ctx, &def, XKB_KEYMAP_COMPILE_NO_FLAGS);
  }
  if (!in->xkb_keymap) goto fail;

  in->xkb_state = xkb_state_new(in->xkb_keymap);
  if (!in->xkb_state) goto fail;

  /* Mirror console CapsLock / NumLock LED state as Plymouth and session did */
  xkb_mod_mask_t locked = 0;
  xkb_mod_index_t caps = xkb_keymap_mod_get_index(in->xkb_keymap, XKB_MOD_NAME_CAPS);
  xkb_mod_index_t num = xkb_keymap_mod_get_index(in->xkb_keymap, XKB_MOD_NAME_NUM);
  if (caps != XKB_MOD_INVALID && sys_led_lit("capslock")) locked |= (1u << caps);
  if (num != XKB_MOD_INVALID && sys_led_lit("numlock")) locked |= (1u << num);
  if (locked) {
    xkb_state_update_mask(in->xkb_state, 0, 0, locked, 0, 0, 0);
  }

  in->compose_table = xkb_compose_table_new_from_locale(in->xkb_ctx, "C", XKB_COMPOSE_COMPILE_NO_FLAGS);
  if (in->compose_table) {
    in->compose_state = xkb_compose_state_new(in->compose_table, XKB_COMPOSE_STATE_NO_FLAGS);
  }

  return in;

fail:
  input_destroy(in);
  return NULL;
}

void input_destroy(InputState *in) {
  if (!in) return;
  for (int i = 0; i < in->keyboard_count; i++) {
    libinput_device_unref(in->keyboards[i]);
  }
  in->keyboard_count = 0;
  if (in->compose_state) xkb_compose_state_unref(in->compose_state);
  if (in->compose_table) xkb_compose_table_unref(in->compose_table);
  if (in->xkb_state) xkb_state_unref(in->xkb_state);
  if (in->xkb_keymap) xkb_keymap_unref(in->xkb_keymap);
  if (in->xkb_ctx) xkb_context_unref(in->xkb_ctx);
  if (in->li) libinput_unref(in->li);
  if (in->udev) udev_unref(in->udev);
  free(in);
}

int input_get_fd(InputState *in) {
  return in && in->li ? libinput_get_fd(in->li) : -1;
}

void input_set_layout_index(InputState *in, int index) {
  if (!in || !in->xkb_state) return;
  xkb_layout_index_t num = xkb_keymap_num_layouts(in->xkb_keymap);
  if (num == 0) return;
  xkb_layout_index_t idx = (xkb_layout_index_t)(index % (int)num);
  xkb_mod_mask_t depressed = xkb_state_serialize_mods(in->xkb_state, XKB_STATE_MODS_DEPRESSED);
  xkb_mod_mask_t latched = xkb_state_serialize_mods(in->xkb_state, XKB_STATE_MODS_LATCHED);
  xkb_mod_mask_t locked = xkb_state_serialize_mods(in->xkb_state, XKB_STATE_MODS_LOCKED);
  xkb_state_update_mask(in->xkb_state, depressed, latched, locked, 0, 0, idx);
}

void input_reset_compose(InputState *in) {
  if (in && in->compose_state) {
    xkb_compose_state_reset(in->compose_state);
  }
}

static bool has_printable_text(const char *s) {
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    if (*p >= 0x20 && *p != 0x7f) return true;
  }
  return false;
}

static void handle_key_action(InputState *in, uint32_t xkb_kc, bool is_repeat,
                              bool field_visible, int layout_count) {
  xkb_keysym_t sym = xkb_state_key_get_one_sym(in->xkb_state, xkb_kc);
  bool ctrl = xkb_state_mod_name_is_active(in->xkb_state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
  bool alt = xkb_state_mod_name_is_active(in->xkb_state, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0;
  bool meta = xkb_state_mod_name_is_active(in->xkb_state, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0;
  bool shift = xkb_state_mod_name_is_active(in->xkb_state, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0;
  bool extra_mod = ctrl || alt || meta;

  /* Backtab / Shift+Tab -> cycle layout */
  if ((sym == XKB_KEY_ISO_Left_Tab || (sym == XKB_KEY_Tab && shift)) && !extra_mod) {
    if (!is_repeat && field_visible && layout_count > 1 && in->cbs.on_next_layout) {
      in->cbs.on_next_layout(in->cb_ctx);
    }
    return;
  }

  /* Tab -> toggle reveal */
  if (sym == XKB_KEY_Tab && !extra_mod) {
    if (!is_repeat && field_visible && in->cbs.on_toggle_reveal) {
      in->cbs.on_toggle_reveal(in->cb_ctx);
    }
    return;
  }

  /* Alt+F8 -> hold reveal */
  if (sym == XKB_KEY_F8 && alt) {
    if (!is_repeat && field_visible && in->cbs.on_hold_reveal) {
      in->alt_f8_held = true;
      in->cbs.on_hold_reveal(in->cb_ctx, true);
    }
    return;
  }

  unsigned char ctrl_byte = 0;
  if (ctrl) {
    char cbuf[8] = { 0 };
    if (xkb_state_key_get_utf8(in->xkb_state, xkb_kc, cbuf, sizeof(cbuf)) == 1) {
      ctrl_byte = (unsigned char)cbuf[0];
    }
  }

  /* Escape or Ctrl+[ -> dismiss to console (including on non-Latin layouts) */
  if (sym == XKB_KEY_Escape || (ctrl && (sym == XKB_KEY_bracketleft || ctrl_byte == 0x1b))) {
    if (!is_repeat && in->cbs.on_dismiss) in->cbs.on_dismiss(in->cb_ctx);
    return;
  }

  /* Enter -> submit */
  if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
    if (!is_repeat && field_visible) {
      input_reset_compose(in);
      if (in->cbs.on_submit) in->cbs.on_submit(in->cb_ctx);
    }
    return;
  }

  /* Backspace / Delete -> remove last codepoint */
  if (sym == XKB_KEY_BackSpace || sym == XKB_KEY_Delete || sym == XKB_KEY_KP_Delete) {
    if (field_visible) {
      input_reset_compose(in);
      if (in->cbs.on_remove_last) in->cbs.on_remove_last(in->cb_ctx);
    }
    return;
  }

  /* Ctrl+U / Ctrl+W / Ctrl+C / Ctrl+D -> clear (including on non-Latin layouts) */
  if (ctrl && (sym == XKB_KEY_u || sym == XKB_KEY_U ||
               sym == XKB_KEY_w || sym == XKB_KEY_W ||
               sym == XKB_KEY_c || sym == XKB_KEY_C ||
               sym == XKB_KEY_d || sym == XKB_KEY_D ||
               ctrl_byte == 0x15 || ctrl_byte == 0x17 ||
               ctrl_byte == 0x03 || ctrl_byte == 0x04)) {
    if (field_visible) {
      input_reset_compose(in);
      if (in->cbs.on_clear) in->cbs.on_clear(in->cb_ctx);
    }
    return;
  }

  if (!field_visible || ctrl || alt || meta) return;

  /* Compose dead keys + UTF-8 translation */
  char buf[64] = { 0 };
  if (in->compose_state) {
    enum xkb_compose_feed_result fr = xkb_compose_state_feed(in->compose_state, sym);
    if (fr == XKB_COMPOSE_FEED_ACCEPTED) {
      enum xkb_compose_status st = xkb_compose_state_get_status(in->compose_state);
      if (st == XKB_COMPOSE_COMPOSING) return;
      if (st == XKB_COMPOSE_COMPOSED) {
        xkb_compose_state_get_utf8(in->compose_state, buf, sizeof(buf));
        xkb_compose_state_reset(in->compose_state);
      } else if (st == XKB_COMPOSE_CANCELLED) {
        xkb_compose_state_reset(in->compose_state);
        return;
      } else {
        xkb_state_key_get_utf8(in->xkb_state, xkb_kc, buf, sizeof(buf));
      }
    } else {
      xkb_state_key_get_utf8(in->xkb_state, xkb_kc, buf, sizeof(buf));
    }
  } else {
    xkb_state_key_get_utf8(in->xkb_state, xkb_kc, buf, sizeof(buf));
  }

  if (has_printable_text(buf) && in->cbs.on_append) {
    in->cbs.on_append(in->cb_ctx, buf);
  }
}

void input_dispatch(InputState *in, bool field_visible, int layout_count) {
  if (!in || !in->li) return;
  libinput_dispatch(in->li);

  struct libinput_event *ev;
  while ((ev = libinput_get_event(in->li)) != NULL) {
    enum libinput_event_type type = libinput_event_get_type(ev);

    if (type == LIBINPUT_EVENT_DEVICE_ADDED) {
      struct libinput_device *dev = libinput_event_get_device(ev);
      if (libinput_device_config_tap_get_finger_count(dev) > 0) {
        libinput_device_config_tap_set_enabled(dev, LIBINPUT_CONFIG_TAP_ENABLED);
      }
      if (libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_KEYBOARD)) {
        if (in->keyboard_count < MAX_KEYBOARDS) {
          in->keyboards[in->keyboard_count++] = libinput_device_ref(dev);
        }
        libinput_device_led_update(dev, compute_leds(in->xkb_state));
      }
    } else if (type == LIBINPUT_EVENT_DEVICE_REMOVED) {
      struct libinput_device *dev = libinput_event_get_device(ev);
      for (int i = 0; i < in->keyboard_count; i++) {
        if (in->keyboards[i] == dev) {
          libinput_device_unref(in->keyboards[i]);
          in->keyboards[i] = in->keyboards[--in->keyboard_count];
          break;
        }
      }
    } else if (type == LIBINPUT_EVENT_KEYBOARD_KEY) {
      struct libinput_event_keyboard *kev = libinput_event_get_keyboard_event(ev);
      uint32_t evdev_code = libinput_event_keyboard_get_key(kev);
      enum libinput_key_state state = libinput_event_keyboard_get_key_state(kev);
      uint32_t xkb_kc = evdev_code + 8;

      if (evdev_code == KEY_POWER && state == LIBINPUT_KEY_STATE_PRESSED) {
        if (in->cbs.on_power_button) in->cbs.on_power_button(in->cb_ctx);
        libinput_event_destroy(ev);
        continue;
      }

      if (state == LIBINPUT_KEY_STATE_PRESSED) {
        enum xkb_state_component changed = xkb_state_update_key(in->xkb_state, xkb_kc, XKB_KEY_DOWN);
        if (changed & XKB_STATE_LEDS) sync_keyboard_leds(in);
        handle_key_action(in, xkb_kc, false, field_visible, layout_count);
        if (xkb_keymap_key_repeats(in->xkb_keymap, xkb_kc)) {
          in->repeat_active = true;
          in->repeat_keycode = xkb_kc;
          in->repeat_next_ms = now_ms() + REPEAT_DELAY_MS;
        }
      } else {
        xkb_keysym_t sym = xkb_state_key_get_one_sym(in->xkb_state, xkb_kc);
        enum xkb_state_component changed = xkb_state_update_key(in->xkb_state, xkb_kc, XKB_KEY_UP);
        if (changed & XKB_STATE_LEDS) sync_keyboard_leds(in);
        if (in->repeat_active && in->repeat_keycode == xkb_kc) {
          in->repeat_active = false;
        }
        if (sym == XKB_KEY_F8 && in->alt_f8_held) {
          in->alt_f8_held = false;
          if (in->cbs.on_hold_reveal) in->cbs.on_hold_reveal(in->cb_ctx, false);
        }
      }
    } else if (type == LIBINPUT_EVENT_POINTER_MOTION) {
      struct libinput_event_pointer *pev = libinput_event_get_pointer_event(ev);
      double dx = libinput_event_pointer_get_dx(pev);
      double dy = libinput_event_pointer_get_dy(pev);
      if ((dx != 0.0 || dy != 0.0) && in->cbs.on_pointer_move) {
        in->cbs.on_pointer_move(in->cb_ctx, dx, dy);
      }
    } else if (type == LIBINPUT_EVENT_POINTER_MOTION_ABSOLUTE) {
      struct libinput_event_pointer *pev = libinput_event_get_pointer_event(ev);
      double nx = libinput_event_pointer_get_absolute_x_transformed(pev, 10000) / 10000.0;
      double ny = libinput_event_pointer_get_absolute_y_transformed(pev, 10000) / 10000.0;
      if (in->cbs.on_pointer_move_abs) {
        in->cbs.on_pointer_move_abs(in->cb_ctx, nx, ny);
      }
    } else if (type == LIBINPUT_EVENT_POINTER_BUTTON) {
      struct libinput_event_pointer *pev = libinput_event_get_pointer_event(ev);
      if (libinput_event_pointer_get_button(pev) == BTN_LEFT &&
          libinput_event_pointer_get_button_state(pev) == LIBINPUT_BUTTON_STATE_PRESSED) {
        if (in->cbs.on_pointer_click) in->cbs.on_pointer_click(in->cb_ctx);
      }
    } else if (type == LIBINPUT_EVENT_TOUCH_DOWN) {
      struct libinput_event_touch *tev = libinput_event_get_touch_event(ev);
      double nx = libinput_event_touch_get_x_transformed(tev, 10000) / 10000.0;
      double ny = libinput_event_touch_get_y_transformed(tev, 10000) / 10000.0;
      if (in->cbs.on_touch_tap) in->cbs.on_touch_tap(in->cb_ctx, nx, ny);
    }

    libinput_event_destroy(ev);
  }
}

uint64_t input_next_repeat_ms(InputState *in) {
  return (in && in->repeat_active) ? in->repeat_next_ms : 0;
}

void input_handle_repeat(InputState *in, uint64_t now, bool field_visible, int layout_count) {
  if (!in || !in->repeat_active || now < in->repeat_next_ms) return;
  in->repeat_next_ms = now + REPEAT_INTERVAL_MS;
  handle_key_action(in, in->repeat_keycode, true, field_visible, layout_count);
}
