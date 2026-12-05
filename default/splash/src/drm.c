#include "splash.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/kd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <drm/drm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#ifndef DRM_IOCTL_MODE_CLOSEFB
struct drm_mode_closefb {
  uint32_t fb_id;
  uint32_t pad;
};
#define DRM_IOCTL_MODE_CLOSEFB DRM_IOWR(0xD0, struct drm_mode_closefb)
#endif

_Static_assert(sizeof(drmModeModeInfo) <= sizeof(((DrmOutput *)0)->mode_storage),
               "mode_storage too small for drmModeModeInfo");

static void vt_take(DrmState *drm) {
  drm->tty_fd = open("/dev/tty1", O_RDWR | O_CLOEXEC | O_NOCTTY);
  if (drm->tty_fd < 0) drm->tty_fd = open("/dev/tty0", O_RDWR | O_CLOEXEC | O_NOCTTY);
  if (drm->tty_fd < 0) return;

  drm->saved_kd_mode = KD_TEXT;
  drm->saved_kb_mode = K_UNICODE;
  ioctl(drm->tty_fd, KDGETMODE, &drm->saved_kd_mode);
  ioctl(drm->tty_fd, KDGKBMODE, &drm->saved_kb_mode);

  if (ioctl(drm->tty_fd, KDSETMODE, KD_GRAPHICS) == 0) {
    drm->vt_taken = true;
  }
  ioctl(drm->tty_fd, KDSKBMODE, K_OFF);
}

static void vt_restore(DrmState *drm) {
  if (drm->tty_fd < 0) return;
  if (drm->vt_taken) {
    long kb = drm->saved_kb_mode;
    if (kb == K_OFF) {
      kb = (access("/keymap.bin", F_OK) == 0 && access("/keymap.utf8", F_OK) != 0)
             ? K_XLATE : K_UNICODE;
    }
    ioctl(drm->tty_fd, KDSKBMODE, kb);
    ioctl(drm->tty_fd, KDSETMODE, KD_TEXT);
    drm->vt_taken = false;
  }
  close(drm->tty_fd);
  drm->tty_fd = -1;
}

static bool is_aspect_ratio_placeholder(uint32_t mm_w, uint32_t mm_h) {
  static const uint32_t ratios[][2] = {
    { 1600, 900 }, { 1600, 1000 },
    { 160, 90 },   { 160, 100 },
    { 16, 9 },     { 16, 10 },
  };
  for (size_t i = 0; i < sizeof(ratios) / sizeof(ratios[0]); i++) {
    if (mm_w == ratios[i][0] && mm_h == ratios[i][1]) return true;
  }
  return false;
}

static int pick_scale(const drmModeConnector *conn, const drmModeModeInfo *mode, int forced_scale) {
  if (forced_scale >= 1 && forced_scale <= 4) return forced_scale;
  /* Mirror shell/startup-cover.qml splashScale() (and sway compute_default_scale):
   * 2 for a mode at least 1200 px tall at >192 DPI on both axes, else 1. */
  uint32_t w = mode->hdisplay;
  uint32_t h = mode->vdisplay;
  if (h < 1200 || conn->mmWidth == 0 || conn->mmHeight == 0 ||
      is_aspect_ratio_placeholder(conn->mmWidth, conn->mmHeight)) {
    return 1;
  }
  double dpi_x = (double)w / ((double)conn->mmWidth / 25.4);
  double dpi_y = (double)h / ((double)conn->mmHeight / 25.4);
  return (dpi_x > 192.0 && dpi_y > 192.0) ? 2 : 1;
}

static bool alloc_dumb_buf(int fd, uint32_t w, uint32_t h,
                           uint32_t *fb_id, uint32_t *handle,
                           uint32_t *pitch, uint64_t *size, uint32_t **map) {
  struct drm_mode_create_dumb creq = { 0 };
  creq.width = w;
  creq.height = h;
  creq.bpp = 32;
  if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) return false;

  uint32_t fb = 0;
  if (drmModeAddFB(fd, w, h, 24, 32, creq.pitch, creq.handle, &fb) < 0) {
    struct drm_mode_destroy_dumb dreq = { .handle = creq.handle };
    drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
    return false;
  }

  struct drm_mode_map_dumb mreq = { 0 };
  mreq.handle = creq.handle;
  if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) {
    drmModeRmFB(fd, fb);
    struct drm_mode_destroy_dumb dreq = { .handle = creq.handle };
    drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
    return false;
  }

  void *addr = mmap(NULL, creq.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mreq.offset);
  if (addr == MAP_FAILED) {
    drmModeRmFB(fd, fb);
    struct drm_mode_destroy_dumb dreq = { .handle = creq.handle };
    drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
    return false;
  }

  *fb_id = fb;
  *handle = creq.handle;
  *pitch = creq.pitch;
  *size = creq.size;
  *map = (uint32_t *)addr;
  return true;
}

static void free_dumb_buf(int fd, uint32_t fb_id, uint32_t handle, uint64_t size, uint32_t *map) {
  if (map && size > 0) munmap(map, size);
  if (fb_id) drmModeRmFB(fd, fb_id);
  if (handle) {
    struct drm_mode_destroy_dumb dreq = { .handle = handle };
    drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
  }
}

static void set_obj_prop_by_name(int fd, uint32_t obj_id, uint32_t obj_type,
                                 const char *name, uint64_t val) {
  drmModeObjectProperties *props = drmModeObjectGetProperties(fd, obj_id, obj_type);
  if (!props) return;
  for (uint32_t i = 0; i < props->count_props; i++) {
    drmModePropertyRes *p = drmModeGetProperty(fd, props->props[i]);
    if (!p) continue;
    if (strcmp(p->name, name) == 0 && !(p->flags & DRM_MODE_PROP_IMMUTABLE)) {
      uint64_t v = val;
      if ((p->flags & DRM_MODE_PROP_RANGE) && p->count_values >= 2) {
        if (v < p->values[0]) v = p->values[0];
        if (v > p->values[1]) v = p->values[1];
      }
      drmModeObjectSetProperty(fd, obj_id, obj_type, p->prop_id, v);
      drmModeFreeProperty(p);
      break;
    }
    drmModeFreeProperty(p);
  }
  drmModeFreeObjectProperties(props);
}

static bool crtc_used_on_card(const DrmState *drm, int card_idx, uint32_t crtc_id) {
  for (int i = 0; i < drm->output_count; i++) {
    if (drm->outputs[i].card_idx == card_idx && drm->outputs[i].crtc_id == crtc_id) return true;
  }
  return false;
}

static bool conn_used_on_card(const DrmState *drm, int card_idx, uint32_t conn_id) {
  for (int i = 0; i < drm->output_count; i++) {
    if (drm->outputs[i].card_idx == card_idx && drm->outputs[i].conn_id == conn_id) return true;
  }
  return false;
}

static int probe_card_outputs(DrmState *drm, int card_idx, int fd, drmModeRes *res, int forced_scale) {
  int added = 0;

  for (int ci = 0; ci < res->count_connectors && drm->output_count < MAX_OUTPUTS; ci++) {
    if (conn_used_on_card(drm, card_idx, res->connectors[ci])) continue;
    drmModeConnector *conn = drmModeGetConnector(fd, res->connectors[ci]);
    if (!conn) continue;
    if (conn->connection != DRM_MODE_CONNECTED || conn->count_modes <= 0) {
      drmModeFreeConnector(conn);
      continue;
    }

    uint32_t crtc_id = 0;
    drmModeModeInfo mode = conn->modes[0];
    bool have_active_mode = false;
    drmModeModeInfo active_mode;
    memset(&active_mode, 0, sizeof(active_mode));

    /* Reuse the currently bound CRTC when available. */
    if (conn->encoder_id) {
      drmModeEncoder *enc = drmModeGetEncoder(fd, conn->encoder_id);
      if (enc) {
        if (enc->crtc_id && !crtc_used_on_card(drm, card_idx, enc->crtc_id)) {
          crtc_id = enc->crtc_id;
          drmModeCrtc *cur = drmModeGetCrtc(fd, crtc_id);
          if (cur) {
            if (cur->mode_valid && cur->mode.hdisplay > 0 && cur->mode.vdisplay > 0) {
              active_mode = cur->mode;
              have_active_mode = true;
            }
            drmModeFreeCrtc(cur);
          }
        }
        drmModeFreeEncoder(enc);
      }
    }

    /* Match Hyprland/aquamarine's default preferred-mode selection (highest
     * refresh rate among preferred modes, e.g. 120Hz on dual-rate eDP panels)
     * so Hyprland adopts the splash scanout buffer without a full modeset. */
    bool found_preferred = false;
    for (int mi = 0; mi < conn->count_modes; mi++) {
      const drmModeModeInfo *cand = &conn->modes[mi];
      if (!(cand->type & DRM_MODE_TYPE_PREFERRED)) continue;
      if (!found_preferred) {
        mode = *cand;
        found_preferred = true;
      } else {
        uint64_t cand_px = (uint64_t)cand->hdisplay * cand->vdisplay;
        uint64_t cur_px = (uint64_t)mode.hdisplay * mode.vdisplay;
        if (cand_px > cur_px ||
            (cand_px == cur_px && (cand->vrefresh > mode.vrefresh ||
                                   (cand->vrefresh == mode.vrefresh && cand->clock > mode.clock)))) {
          mode = *cand;
        }
      }
    }
    if (!found_preferred && have_active_mode) {
      mode = active_mode;
    }

    if (!crtc_id) {
      for (int ei = 0; ei < conn->count_encoders && !crtc_id; ei++) {
        drmModeEncoder *enc = drmModeGetEncoder(fd, conn->encoders[ei]);
        if (!enc) continue;
        for (int ki = 0; ki < res->count_crtcs; ki++) {
          if (!(enc->possible_crtcs & (1u << ki))) continue;
          if (!crtc_used_on_card(drm, card_idx, res->crtcs[ki])) {
            crtc_id = res->crtcs[ki];
            break;
          }
        }
        drmModeFreeEncoder(enc);
      }
    }

    if (!crtc_id) {
      drmModeFreeConnector(conn);
      continue;
    }

    DrmOutput *out = &drm->outputs[drm->output_count];
    memset(out, 0, sizeof(*out));
    out->card_idx = card_idx;
    out->fd = fd;
    out->conn_id = conn->connector_id;
    out->crtc_id = crtc_id;
    out->mode_w = mode.hdisplay;
    out->mode_h = mode.vdisplay;
    out->scale = pick_scale(conn, &mode, forced_scale);
    out->is_internal = (conn->connector_type == DRM_MODE_CONNECTOR_eDP ||
                        conn->connector_type == DRM_MODE_CONNECTOR_DSI ||
                        conn->connector_type == DRM_MODE_CONNECTOR_LVDS);
    memcpy(out->mode_storage, &mode, sizeof(mode));

    bool ok0 = alloc_dumb_buf(fd, mode.hdisplay, mode.vdisplay,
                              &out->bufs[0].fb_id, &out->bufs[0].handle,
                              &out->bufs[0].pitch, &out->bufs[0].size, &out->bufs[0].map);
    bool ok1 = ok0 && alloc_dumb_buf(fd, mode.hdisplay, mode.vdisplay,
                                     &out->bufs[1].fb_id, &out->bufs[1].handle,
                                     &out->bufs[1].pitch, &out->bufs[1].size, &out->bufs[1].map);
    drmModeFreeConnector(conn);

    if (!ok1) {
      if (ok0) {
        free_dumb_buf(fd, out->bufs[0].fb_id, out->bufs[0].handle,
                      out->bufs[0].size, out->bufs[0].map);
      }
      continue;
    }

    drm->output_count++;
    added++;
  }
  return added;
}

static bool init_card(DrmState *drm, const char *path, int forced_scale) {
  if (drm->card_count >= MAX_CARDS) return false;
  int fd = open(path, O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    fprintf(stderr, "omarchy-splashd: cannot open %s: %s\n", path, strerror(errno));
    return false;
  }

  uint64_t has_dumb = 0;
  if (drmGetCap(fd, DRM_CAP_DUMB_BUFFER, &has_dumb) < 0 || !has_dumb) {
    close(fd);
    return false;
  }

  drmModeRes *res = drmModeGetResources(fd);
  if (!res) {
    close(fd);
    return false;
  }

  int card_idx = drm->card_count;
  int has_conns = res->count_connectors;
  probe_card_outputs(drm, card_idx, fd, res, forced_scale);

  drmModeFreeResources(res);
  if (has_conns <= 0) {
    close(fd);
    return false;
  }

  struct stat st;
  drm->card_rdevs[drm->card_count] = (fstat(fd, &st) == 0) ? st.st_rdev : 0;
  snprintf(drm->card_paths[drm->card_count], sizeof(drm->card_paths[0]), "%s", path);
  drm->card_fds[drm->card_count++] = fd;
  return true;
}

bool drm_init(DrmState *drm, const char *devices_colon_list, int forced_scale) {
  memset(drm, 0, sizeof(*drm));
  drm->tty_fd = -1;
  drm->forced_scale = forced_scale;

  if (!devices_colon_list || !*devices_colon_list) return false;

  vt_take(drm);

  char *copy = strdup(devices_colon_list);
  if (!copy) {
    vt_restore(drm);
    return false;
  }

  char *save = NULL;
  for (char *tok = strtok_r(copy, ":", &save); tok; tok = strtok_r(NULL, ":", &save)) {
    if (*tok) init_card(drm, tok, forced_scale);
  }
  free(copy);

  if (drm->output_count == 0) {
    drm_shutdown(drm, true);
    return false;
  }
  return true;
}

static void remove_card_by_index(DrmState *drm, int card_idx) {
  if (card_idx < 0 || card_idx >= drm->card_count) return;

  for (int i = 0; i < drm->output_count; ) {
    DrmOutput *out = &drm->outputs[i];
    if (out->card_idx == card_idx) {
      for (int b = 0; b < 2; b++) {
        if (out->bufs[b].map && out->bufs[b].size > 0) {
          munmap(out->bufs[b].map, out->bufs[b].size);
        }
      }
      if (i + 1 < drm->output_count) {
        memmove(&drm->outputs[i], &drm->outputs[i + 1],
                (size_t)(drm->output_count - i - 1) * sizeof(DrmOutput));
      }
      drm->output_count--;
      continue;
    }
    if (out->card_idx > card_idx) {
      out->card_idx--;
    }
    i++;
  }

  if (drm->card_fds[card_idx] >= 0) {
    close(drm->card_fds[card_idx]);
  }
  for (int c = card_idx; c + 1 < drm->card_count; c++) {
    drm->card_fds[c] = drm->card_fds[c + 1];
    drm->card_rdevs[c] = drm->card_rdevs[c + 1];
    memcpy(drm->card_paths[c], drm->card_paths[c + 1], sizeof(drm->card_paths[c]));
  }
  drm->card_count--;

  if (drm->output_count == 0) {
    drm->device_lost = true;
  }
}

bool drm_present(DrmState *drm, Renderer *r, const SplashState *state) {
  bool any_ok = false;
  for (int i = 0; i < drm->output_count; ) {
    DrmOutput *out = &drm->outputs[i];
    int next = out->front ^ 1;
    int stride_px = (int)(out->bufs[next].pitch / 4);

    renderer_draw(r, out->bufs[next].map, (int)out->mode_w, (int)out->mode_h,
                  stride_px, out->scale, state, i == 0,
                  &out->eye_rect, &out->layout_rect);

    drmModeModeInfo mode;
    memcpy(&mode, out->mode_storage, sizeof(mode));

    /* Match Hyprland/aquamarine's default 8-bpc SDR non-VRR connector/CRTC
     * properties before the initial modeset so Intel xe / amdgpu take the
     * fastset path at handoff instead of flashing black for a 1.2s eDP/DSC
     * modeset after the user unlocks LUKS. */
    if (!out->mode_set) {
      set_obj_prop_by_name(out->fd, out->conn_id, DRM_MODE_OBJECT_CONNECTOR, "max bpc", 8);
      set_obj_prop_by_name(out->fd, out->conn_id, DRM_MODE_OBJECT_CONNECTOR, "Colorspace", 0);
      set_obj_prop_by_name(out->fd, out->conn_id, DRM_MODE_OBJECT_CONNECTOR, "HDR_OUTPUT_METADATA", 0);
      set_obj_prop_by_name(out->fd, out->crtc_id, DRM_MODE_OBJECT_CRTC, "VRR_ENABLED", 0);
    }

    if (drmModeSetCrtc(out->fd, out->crtc_id, out->bufs[next].fb_id,
                       0, 0, &out->conn_id, 1, &mode) < 0) {
      if (errno == ENODEV || errno == EIO) {
        remove_card_by_index(drm, out->card_idx);
        if (drm->device_lost) return false;
        /* Restart from i=0 since output indices shifted */
        i = 0;
        continue;
      }
      i++;
      continue;
    }

    drmModeClip clip = { 0, 0, (unsigned short)out->mode_w, (unsigned short)out->mode_h };
    drmModeDirtyFB(out->fd, out->bufs[next].fb_id, &clip, 1);

    out->front = next;
    out->mode_set = true;
    any_ok = true;
    i++;
  }
  return any_ok;
}

static int find_card_index(const DrmState *drm, dev_t devnum, const char *devnode) {
  for (int i = 0; i < drm->card_count; i++) {
    if (devnum != 0 && drm->card_rdevs[i] != 0 && drm->card_rdevs[i] == devnum) {
      return i;
    }
    if (devnode && drm->card_paths[i][0] && strcmp(drm->card_paths[i], devnode) == 0) {
      return i;
    }
  }
  return -1;
}

bool drm_owns_card(const DrmState *drm, dev_t devnum, const char *devnode) {
  return find_card_index(drm, devnum, devnode) >= 0;
}

bool drm_remove_card(DrmState *drm, dev_t devnum, const char *devnode) {
  int card_idx = find_card_index(drm, devnum, devnode);
  if (card_idx < 0) return false;
  remove_card_by_index(drm, card_idx);
  return true;
}

bool drm_reprobe_card(DrmState *drm, dev_t devnum, const char *devnode) {
  int card_idx = find_card_index(drm, devnum, devnode);
  if (card_idx < 0) return false;
  int fd = drm->card_fds[card_idx];
  if (fd < 0) return false;

  drmModeRes *res = drmModeGetResources(fd);
  if (!res) return false;

  bool changed = false;

  /* Drop outputs on this card that are no longer connected */
  for (int i = 0; i < drm->output_count; ) {
    DrmOutput *out = &drm->outputs[i];
    if (out->card_idx != card_idx) {
      i++;
      continue;
    }
    drmModeConnector *conn = drmModeGetConnector(fd, out->conn_id);
    bool still_ok = conn && conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0;
    if (conn) drmModeFreeConnector(conn);

    if (still_ok) {
      i++;
      continue;
    }

    for (int b = 0; b < 2; b++) {
      free_dumb_buf(out->fd, out->bufs[b].fb_id, out->bufs[b].handle,
                    out->bufs[b].size, out->bufs[b].map);
    }
    if (i + 1 < drm->output_count) {
      memmove(&drm->outputs[i], &drm->outputs[i + 1],
              (size_t)(drm->output_count - i - 1) * sizeof(DrmOutput));
    }
    drm->output_count--;
    changed = true;
  }

  if (probe_card_outputs(drm, card_idx, fd, res, drm->forced_scale) > 0) {
    changed = true;
  }

  drmModeFreeResources(res);
  return changed;
}

void drm_drop_master_all(DrmState *drm) {
  for (int i = 0; i < drm->card_count; i++) {
    if (drm->card_fds[i] >= 0) {
      drmDropMaster(drm->card_fds[i]);
    }
  }
}

void drm_shutdown(DrmState *drm, bool restore_vt) {
  if (restore_vt) {
    for (int i = 0; i < drm->output_count; i++) {
      DrmOutput *out = &drm->outputs[i];
      for (int b = 0; b < 2; b++) {
        free_dumb_buf(out->fd, out->bufs[b].fb_id, out->bufs[b].handle,
                      out->bufs[b].size, out->bufs[b].map);
      }
    }
  } else {
    /* Fast graphical handoff: detach the scanning-out framebuffer via CLOSEFB
     * so exiting does not tear down the active plane before Hyprland adopts it
     * (AQ_SPLASH_ADOPT=1), then immediately drop DRM master. Skip explicit
     * munmap/drmModeRmFB/DESTROY_DUMB/close before _exit(0): the kernel reclaims
     * remaining dumb buffers and fds on exit without stalling handoff. */
    struct timespec ts0, ts1, ts2;
    clock_gettime(CLOCK_MONOTONIC, &ts0);
    for (int i = 0; i < drm->output_count; i++) {
      DrmOutput *out = &drm->outputs[i];
      int front = out->front;
      if (out->mode_set && front >= 0 && front < 2 && out->bufs[front].fb_id) {
        struct drm_mode_closefb creq = { .fb_id = out->bufs[front].fb_id, .pad = 0 };
        drmIoctl(out->fd, DRM_IOCTL_MODE_CLOSEFB, &creq);
      }
    }
    clock_gettime(CLOCK_MONOTONIC, &ts1);
    drm_drop_master_all(drm);
    clock_gettime(CLOCK_MONOTONIC, &ts2);
    fprintf(stderr, "omarchy-splashd: fast handoff closefb=%.2fms dropmaster=%.2fms\n",
            (double)(ts1.tv_sec - ts0.tv_sec) * 1000.0 + (double)(ts1.tv_nsec - ts0.tv_nsec) / 1e6,
            (double)(ts2.tv_sec - ts1.tv_sec) * 1000.0 + (double)(ts2.tv_nsec - ts1.tv_nsec) / 1e6);
    fflush(stderr);
    drm->output_count = 0;
    drm->card_count = 0;
    return;
  }
  drm->output_count = 0;

  drm_drop_master_all(drm);

  for (int i = 0; i < drm->card_count; i++) {
    if (drm->card_fds[i] >= 0) {
      close(drm->card_fds[i]);
      drm->card_fds[i] = -1;
    }
  }
  drm->card_count = 0;

  if (restore_vt) {
    vt_restore(drm);
  } else if (drm->tty_fd >= 0) {
    close(drm->tty_fd);
    drm->tty_fd = -1;
  }
}
