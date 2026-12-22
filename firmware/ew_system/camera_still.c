/* camera.still: one still picture (JPEG) from a camera on the board, delivered as a blob (blob.c).
 *
 * Only compiled for a board that declares the capability (CAPGATE.toml, docs/design/capability-gating.md): a board declares it only when its driver exists, and gives the driver (ew_sysplat.camera) on a boot
 * only when the camera was found (a boot without one leaves the capability out). The driver is the board layer's and it is slow (a picture takes seconds, the line to the camera is shared with something
 * else), so nothing here waits: `take` starts it, the ui task asks the driver for its state on every turn, and the app is told with `done`. The app never handles the bytes: `get` returns the handle.
 * One shot at a time, and it belongs to the session (app or overlay) that started it: when that session stops the shot and its blob go (ew_blob_session_end), and an overlay that opens over a shooting app
 * drops that shot (overlay.c). */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

#if EW_CAP_CAMERA_STILL

#define POLL_MS 100                         /* how often the ui task looks at the driver while a shot goes on */

static const ew_cap *cam_cap(const ew_system *s)
{
    unsigned i;

    for (i = 0; i < s->nlcaps; ++i) {
        if (strcmp(s->lcaps[i].kind, "camera.still") == 0) {
            return &s->lcaps[i];
        }
    }
    return NULL;
}

/* The running session started what is kept here (a shot, a picture that waits, or why it failed). Another session, an overlay or the app of a widget pass, sees an idle camera at most. */
static int mine(const ew_system *s)
{
    return s->cam.phase != EW_CAMP_IDLE && s->cam.gen == s->fg_gen;
}

static const char *why_text(int state)
{
    switch (state) {
    case EW_CAM_NO_CAMERA: return "no_camera";
    case EW_CAM_TIMEOUT: return "timeout";
    case EW_CAM_ABORTED: return "aborted";
    case EW_CAM_NO_MEMORY: return "no_memory";
    default: return "error";
    }
}

static void deliver(ew_system *s, const uint8_t *cbor, size_t n)
{
    const ew_cap *cap = cam_cap(s);

    if (cap != NULL && s->fg_gen == s->cam.gen && s->fg_kind == EW_FG_APP && s->rt != NULL && ew_apphost_subscribed_data(s, "camera.still", "done")) {
        ew_apphost_deliver_data(s, cap, "done", cbor, n);
        ew_fg_after_turn(s);
    }
}

/* The driver has a picture: copy it into a blob (the driver keeps its own buffer until `release`). NULL, or why there is none. */
static const char *take_picture(ew_system *s)
{
    const uint8_t *jpeg = NULL;
    uint32_t len = 0;
    uint16_t w = 0, h = 0;
    const char *why = "";
    ew_blob *b;

    if (s->p.camera->result(s->p.ctx, &jpeg, &len, &w, &h) != 0 || jpeg == NULL || len == 0u) {
        return "error";
    }
    b = ew_blob_new(s, len, "image/jpeg", &why);
    if (b == NULL) {
        return "no_memory";
    }
    memcpy(b->data, jpeg, len);
    ew_blob_seal(s, b, len);
    s->cam.id = b->id;
    s->cam.bytes = len;
    s->cam.w = w;
    s->cam.h = h;
    s->cam.phase = EW_CAMP_READY;
    return NULL;
}

/* Like ew_mic_step: everything that ends the shot is done first, the driver included, and the app is told last. In its turn it may take the picture and start the next shot, or its session may end; a
 * `release` after that would have ended a shot that is not this one. */
void ew_camera_step(ew_system *s)
{
    uint8_t buf[64];
    ncbor_w w;
    const char *why;
    int st;

    if (s->cam.phase != EW_CAMP_WORKING || s->p.camera == NULL) {
        return;
    }
    st = s->p.camera->state(s->p.ctx);
    if (st == EW_CAM_WORKING) {
        return;
    }
    why = st == EW_CAM_DONE ? take_picture(s) : why_text(st);
    s->p.camera->release(s->p.ctx);                      /* the driver is idle again (it has given the line back before it said so) */
    ncbor_w_init(&w, buf, sizeof(buf));
    ncbor_w_map(&w, why == NULL ? 4u : 2u);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, why == NULL);
    if (why == NULL) {
        ncbor_w_text(&w, "bytes");
        ncbor_w_uint(&w, s->cam.bytes);
        ncbor_w_text(&w, "width");
        ncbor_w_uint(&w, s->cam.w);
        ncbor_w_text(&w, "height");
        ncbor_w_uint(&w, s->cam.h);
    } else {
        snprintf(s->cam.why, sizeof(s->cam.why), "%s", why);
        s->cam.phase = EW_CAMP_FAILED;
        ncbor_w_text(&w, "why");
        ncbor_w_text(&w, why);
    }
    deliver(s, buf, w.len);
}

int ew_camera_wait_ms(const ew_system *s)
{
    return s->cam.phase == EW_CAMP_WORKING ? POLL_MS : -1;
}

void ew_camera_drop(ew_system *s)
{
    if (!mine(s)) {
        return;
    }
    if (s->cam.phase == EW_CAMP_WORKING && s->p.camera != NULL) {
        s->p.camera->release(s->p.ctx);                  /* ask the driver to stop; it gives the line back by itself and says busy until it has */
    }
    if (s->cam.phase == EW_CAMP_READY) {
        ew_blob_release(s, s->cam.id);
    }
    memset(&s->cam, 0, sizeof(s->cam));
}

size_t ew_prov_camera(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    if (strcmp(method, "take") == 0) {
        const char *gate;
        int r;
        ncbor_w w;

        gate = ew_perm_gate(s, EW_PERM_CAMERA);
        if (gate != NULL) {
            return ew_result_error(s, gate);
        }
        if (s->cam.phase == EW_CAMP_WORKING || s->cam.phase == EW_CAMP_READY || (s->cam.phase == EW_CAMP_FAILED && !mine(s))) {
            return ew_result_error(s, "busy: a shot is going on or waits for `get`");
        }
        if (s->p.camera == NULL || s->p.camera->start == NULL || s->p.camera->state == NULL || s->p.camera->result == NULL || s->p.camera->release == NULL) {
            return ew_result_error(s, "unavailable: this device has no camera driver");
        }
        r = s->p.camera->start(s->p.ctx);
        if (r == EW_CAM_BUSY) {
            return ew_result_error(s, "busy: the camera line is in use");
        }
        if (r != 0) {
            return ew_result_error(s, "unavailable: the camera cannot be started");
        }
        memset(&s->cam, 0, sizeof(s->cam));
        s->cam.phase = EW_CAMP_WORKING;
        s->cam.gen = s->fg_gen;
        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, 1);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
        return w.len;
    }
    if (strcmp(method, "get") == 0) {
        ew_blob *b;
        ncbor_w w;

        if (!mine(s)) {
            return ew_result_error(s, "not_ready: no shot was started");
        }
        if (s->cam.phase == EW_CAMP_WORKING) {
            return ew_result_error(s, "not_ready: the shot is still going on");
        }
        if (s->cam.phase == EW_CAMP_FAILED) {
            char msg[40];

            snprintf(msg, sizeof(msg), "failed: %s", s->cam.why);
            memset(&s->cam, 0, sizeof(s->cam));
            return ew_result_error(s, msg);
        }
        b = ew_blob_get(s, s->cam.id);
        if (b == NULL) {
            memset(&s->cam, 0, sizeof(s->cam));
            return ew_result_error(s, "not_ready: the picture is gone");
        }
        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, 5);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
        ncbor_w_text(&w, "blob");
        (void)ew_blob_put_handle(&w, b);
        ncbor_w_text(&w, "bytes");
        ncbor_w_uint(&w, s->cam.bytes);
        ncbor_w_text(&w, "width");
        ncbor_w_uint(&w, s->cam.w);
        ncbor_w_text(&w, "height");
        ncbor_w_uint(&w, s->cam.h);
        memset(&s->cam, 0, sizeof(s->cam));              /* the blob is the app's now (it goes with the app, when it has been sent, or with `discard`) */
        return w.overflow ? ew_result_error(s, "internal: the result did not fit") : w.len;
    }
    if (strcmp(method, "cancel") == 0) {
        ncbor_w w;

        ew_camera_drop(s);
        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, 1);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
        return w.len;
    }
    if (strcmp(method, "discard") == 0) {
        return ew_blob_discard(s, args, n);
    }
    return ew_result_not_supported(s, "camera.still", method);
}

#else
typedef int ew_camera_still_not_compiled;   /* the board does not declare camera.still (CAPGATE.toml keeps this file out of its build) */
#endif
