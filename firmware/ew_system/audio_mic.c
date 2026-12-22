/* audio.mic: the microphone, recording into a blob (blob.c).
 *
 * Only compiled for a board that declares the capability (CAPGATE.toml, docs/design/capability-gating.md): a board declares it only when its driver exists. The driver is the board layer's:
 * ew_sysplat.mic (ew_mic_ops: open, read, close; 16 kHz, 16 bit, mono). This file reads what the driver has captured on every turn of the ui task into a blob it reserved when the recording started,
 * so the app never handles samples: `start`, `stop` (the handle of the recording), `cancel` (it is not wanted), `level` and `ended` are all it sees, and a screen need not be redrawn while someone speaks.
 * One recording at a time, and it belongs to the session (app or overlay) that started it: when that session stops the recording and its blob go (ew_blob_session_end), and an overlay that opens over a
 * recording app stops that recording (overlay.c). */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

#if EW_CAP_AUDIO_MIC

#define POLL_MS 100                         /* how often the ui task looks at the driver while a recording goes on */
#define READ_SAMPLES 1600                   /* at most 100 ms of samples per read */

static unsigned max_seconds(const ew_system *s)
{
    return s->p.shell->mic.max_seconds != 0 ? s->p.shell->mic.max_seconds : EW_MIC_DEFAULT_SECONDS;
}

static const ew_cap *mic_cap(const ew_system *s)
{
    unsigned i;

    for (i = 0; i < s->nlcaps; ++i) {
        if (strcmp(s->lcaps[i].kind, "audio.mic") == 0) {
            return &s->lcaps[i];
        }
    }
    return NULL;
}

static int parse_max(const uint8_t *args, size_t n, int64_t *out)
{
    const uint8_t *v;
    size_t vn;
    ncbor_r r;

    *out = 0;
    if (n == 0 || ew_cbor_map_find(args, n, "max_seconds", &v, &vn) != 0) {
        return 0;
    }
    ncbor_r_init(&r, v, vn);
    if (v[0] == 0xf6) {                                  /* nil: the default */
        return 0;
    }
    return ncbor_r_int(&r, out) == 0 ? 0 : -1;
}

/* `b` is NULL when nothing was recorded: then there is no blob (the contract's `blob` is optional) */
static size_t put_handle_result(ew_system *s, const ew_blob *b, unsigned samples)
{
    ncbor_w w;

    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, b != NULL ? 5 : 4);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    if (b != NULL) {
        ncbor_w_text(&w, "blob");
        (void)ew_blob_put_handle(&w, b);
    }
    ncbor_w_text(&w, "seconds");
    ncbor_w_f64(&w, (double)samples / (double)EW_MIC_RATE);
    ncbor_w_text(&w, "samples");
    ncbor_w_uint(&w, samples);
    ncbor_w_text(&w, "rate");
    ncbor_w_uint(&w, EW_MIC_RATE);
    return w.overflow ? ew_result_error(s, "internal: the result did not fit") : w.len;
}

/* Take what the driver has: into the blob, the loudest sample noted. Returns 0, or -1 when the driver failed. */
static int pull(ew_system *s, ew_blob *b)
{
    int16_t pcm[READ_SAMPLES];

    while (s->mic.samples < s->mic.max_samples) {
        uint32_t room = s->mic.max_samples - s->mic.samples, i;
        int got = s->p.mic->read(s->p.ctx, pcm, room < READ_SAMPLES ? room : READ_SAMPLES);

        if (got < 0) {
            return -1;
        }
        if (got == 0) {
            break;
        }
        for (i = 0; i < (uint32_t)got; ++i) {            /* little endian bytes, whatever the CPU is */
            const int v = pcm[i], a = v < 0 ? -v : v;
            uint8_t *d = b->data + 2u * (s->mic.samples + i);

            d[0] = (uint8_t)((unsigned)v & 0xffu);
            d[1] = (uint8_t)(((unsigned)v >> 8) & 0xffu);
            s->mic.peak = a > s->mic.peak ? a : s->mic.peak;
        }
        s->mic.samples += (uint32_t)got;
    }
    return 0;
}

/* An event is a turn of the app, and what the app does in that turn is done when this returns: it may have taken the recording (stop), dropped it (cancel), started another one, or its session may have
 * ended (an error in the handler, quit, a HOME that waited), which takes the recording and its blob away (ew_mic_drop). Returns 1 when the recording that was told about is still the one that is kept here. */
static int deliver(ew_system *s, const char *name, const uint8_t *cbor, size_t n)
{
    const ew_cap *cap = mic_cap(s);
    const uint32_t id = s->mic.id;

    if (cap != NULL && s->fg_gen == s->mic.gen && s->fg_kind == EW_FG_APP && s->rt != NULL && ew_apphost_subscribed_data(s, "audio.mic", name)) {
        ew_apphost_deliver_data(s, cap, name, cbor, n);
        ew_fg_after_turn(s);
    }
    return (s->mic.active || s->mic.ended) && s->mic.id == id;
}

/* One look at the driver. What changes for the recording is done first, with nothing of the app's in between; the app is told last (deliver), and after it had a turn nothing here touches the recording
 * unless it is still the same one. The other order let the app's turn pull the recording away under the rest of the step: a `stop` in the handler of `level` got a blob that was emptied right after,
 * and a session that ended there left a place of the store taken until the next boot. */
void ew_mic_step(ew_system *s)
{
    ew_blob *b;
    uint8_t level_ev[40], ended_ev[24];
    size_t level_n = 0, ended_n = 0;
    ncbor_w w;
    int failed;

    if (!s->mic.active || s->p.mic == NULL) {
        return;
    }
    b = ew_blob_get(s, s->mic.id);
    if (b == NULL) {                                     /* its blob went (cannot happen while the session lives): stop */
        s->mic.active = 0;
        s->p.mic->close(s->p.ctx);
        return;
    }
    failed = pull(s, b) != 0;
    if (!failed && s->mic.samples - s->mic.level_at >= EW_MIC_RATE) {          /* a second of sound: one level event */
        const int level = (int)(((int64_t)s->mic.peak * 100) / 32768);

        s->mic.level_at = s->mic.samples;
        s->mic.peak = 0;
        ncbor_w_init(&w, level_ev, sizeof(level_ev));
        ncbor_w_map(&w, 2);
        ncbor_w_text(&w, "level");
        ncbor_w_int(&w, level > 100 ? 100 : level);
        ncbor_w_text(&w, "seconds");
        ncbor_w_f64(&w, (double)s->mic.samples / (double)EW_MIC_RATE);
        level_n = w.len;
    }
    if (failed || s->mic.samples >= s->mic.max_samples) {
        s->mic.active = 0;
        s->mic.ended = 1;
        s->p.mic->close(s->p.ctx);
        ew_blob_seal(s, b, 2u * s->mic.samples);
        ncbor_w_init(&w, ended_ev, sizeof(ended_ev));
        ncbor_w_map(&w, 1);
        ncbor_w_text(&w, "why");
        ncbor_w_text(&w, failed ? "error" : "max");
        ended_n = w.len;
    }
    if (level_n != 0 && !deliver(s, "level", level_ev, level_n)) {
        return;
    }
    if (ended_n != 0) {
        (void)deliver(s, "ended", ended_ev, ended_n);
    }
}

int ew_mic_wait_ms(const ew_system *s)
{
    return s->mic.active ? POLL_MS : -1;
}

/* The running session started the recording that is kept here. Another session, an overlay or the app of a widget pass, neither takes nor ends it. */
static int mine(const ew_system *s)
{
    return (s->mic.active || s->mic.ended) && s->mic.gen == s->fg_gen;
}

void ew_mic_drop(ew_system *s)
{
    if (!mine(s)) {
        return;
    }
    if (s->mic.active && s->p.mic != NULL) {
        s->p.mic->close(s->p.ctx);
    }
    ew_blob_release(s, s->mic.id);
    memset(&s->mic, 0, sizeof(s->mic));
}

size_t ew_prov_mic(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    if (strcmp(method, "start") == 0) {
        const char *gate, *why = "";
        int64_t want;
        unsigned secs = max_seconds(s);
        ew_blob *b;

        gate = ew_perm_gate(s, EW_PERM_MIC);
        if (gate != NULL) {
            return ew_result_error(s, gate);
        }
        if (parse_max(args, n, &want) != 0 || want < 0) {
            return ew_result_error(s, "bad_args: max_seconds is a whole number of seconds");
        }
        if (want > 0 && (uint64_t)want < secs) {
            secs = (unsigned)want;
        } else if (want > (int64_t)secs) {
            return ew_result_error(s, "bad_args: max_seconds is more than this device records at a time");
        }
        if (s->mic.active || s->mic.ended) {
            return ew_result_error(s, "busy: a recording is going on (stop it first)");
        }
        if (s->p.mic == NULL || s->p.mic->open == NULL || s->p.mic->read == NULL || s->p.mic->close == NULL) {
            return ew_result_error(s, "unavailable: this device has no microphone driver");
        }
        b = ew_blob_new(s, secs * EW_MIC_RATE * 2u, "audio/pcm16", &why);
        if (b == NULL) {
            return ew_result_error(s, why);
        }
        if (s->p.mic->open(s->p.ctx) != 0) {
            ew_blob_release(s, b->id);
            return ew_result_error(s, "unavailable: the microphone cannot be opened");
        }
        memset(&s->mic, 0, sizeof(s->mic));
        s->mic.active = 1;
        s->mic.id = b->id;
        s->mic.gen = s->fg_gen;
        s->mic.max_samples = secs * EW_MIC_RATE;
        {
            ncbor_w w;

            ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
            ncbor_w_map(&w, 2);
            ncbor_w_text(&w, "ok");
            ncbor_w_bool(&w, 1);
            ncbor_w_text(&w, "max_seconds");
            ncbor_w_uint(&w, secs);
            return w.len;
        }
    }
    if (strcmp(method, "stop") == 0) {
        ew_blob *b;
        unsigned samples;

        if (!mine(s)) {
            return ew_result_error(s, "not_recording: no recording was started");
        }
        b = ew_blob_get(s, s->mic.id);
        if (b == NULL) {
            memset(&s->mic, 0, sizeof(s->mic));
            return ew_result_error(s, "not_recording: the recording is gone");
        }
        if (s->mic.active) {
            (void)pull(s, b);                            /* what the driver still holds */
            s->p.mic->close(s->p.ctx);
            ew_blob_seal(s, b, 2u * s->mic.samples);
        }
        samples = s->mic.samples;
        if (samples == 0u) {                             /* nothing was recorded: an empty blob would only keep a place in the store */
            ew_blob_release(s, b->id);
            b = NULL;
        }
        memset(&s->mic, 0, sizeof(s->mic));              /* the blob is the app's now (it goes with the app, when it has been sent, or with `discard`) */
        return put_handle_result(s, b, samples);
    }
    if (strcmp(method, "cancel") == 0) {
        ncbor_w w;

        ew_mic_drop(s);
        ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
        ncbor_w_map(&w, 1);
        ncbor_w_text(&w, "ok");
        ncbor_w_bool(&w, 1);
        return w.len;
    }
    if (strcmp(method, "discard") == 0) {
        return ew_blob_discard(s, args, n);
    }
    return ew_result_not_supported(s, "audio.mic", method);
}

#else
typedef int ew_audio_mic_not_compiled;      /* the board does not declare audio.mic (CAPGATE.toml keeps this file out of its build) */
#endif
