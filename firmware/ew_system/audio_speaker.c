/* audio.speaker: the speaker, playing a blob that the running app holds (blob.c).
 *
 * Only compiled for a board that declares the capability (CAPGATE.toml, docs/design/capability-gating.md): a board declares it only when its driver exists. The driver is the board layer's
 * (ew_sysplat.speaker: play, stop, volume, state; 16 kHz, 16 bit, mono). `play` takes the blob's bytes over (the handle is single use, as after an upload): the playback reads them from PSRAM until it ends,
 * and nothing that happens to the table of blobs (a release, an upload, the end of the session) can free them under it. The bytes are freed here when the playback is over: it ended, `stop` was called,
 * the session stopped (ew_blob_session_end calls ew_speaker_drop), or the driver said it failed.
 * One playback at a time, and it belongs to the session (app or overlay) that started it. The ui task asks the driver how it goes on every turn while it plays (ew_speaker_step) and tells the app
 * `ended` when the playback was not stopped by the app itself. The board's one line is shared with the microphone: the driver refuses (EW_SPK_BUSY) while a recording goes on and reports EW_SPK_PREEMPTED
 * when a recording took the line; the rule is the board layer's, this file only passes it on. */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

#if EW_CAP_AUDIO_SPEAKER

#define POLL_MS 100                         /* how often the ui task asks the driver while a playback goes on */

static const ew_cap *spk_cap(const ew_system *s)
{
    unsigned i;

    for (i = 0; i < s->nlcaps; ++i) {
        if (strcmp(s->lcaps[i].kind, "audio.speaker") == 0) {
            return &s->lcaps[i];
        }
    }
    return NULL;
}

static unsigned volume_of(ew_system *s)
{
    if (!s->spk.volume_set) {
        const unsigned v = s->p.shell->speaker.volume;

        s->spk.volume = v != 0u && v <= 100u ? v : EW_SPEAKER_DEFAULT_VOLUME;
        s->spk.volume_set = 1;
    }
    return s->spk.volume;
}

static void finish(ew_system *s)                    /* the playback is over for whatever reason: its bytes go */
{
    ew_free(s, s->spk.data);
    s->spk.data = NULL;
    s->spk.active = 0;
}

static int parse_play(const uint8_t *args, size_t n, uint32_t *id, int64_t *volume)
{
    const uint8_t *v;
    size_t vn;
    ncbor_r r;
    uint64_t pairs, i;
    int found = 0;

    *volume = -1;
    if (n == 0 || ew_cbor_map_find(args, n, "blob", &v, &vn) != 0) {
        return -1;
    }
    ncbor_r_init(&r, v, vn);
    if (ncbor_r_map(&r, &pairs) != 0) {
        return -1;
    }
    for (i = 0; i < pairs; ++i) {
        const char *key;
        size_t klen;

        if (ncbor_r_text(&r, &key, &klen) != 0) {
            return -1;
        }
        if (klen == 5 && memcmp(key, "$blob", 5) == 0) {
            uint64_t u;

            if (ncbor_r_uint(&r, &u) != 0 || u > 0xffffffffu) {
                return -1;
            }
            *id = (uint32_t)u;
            found = 1;
        } else if (ncbor_r_skip(&r) != 0) {
            return -1;
        }
    }
    if (!found) {
        return -1;
    }
    if (ew_cbor_map_find(args, n, "volume", &v, &vn) == 0 && v[0] != 0xf6) {
        ncbor_r_init(&r, v, vn);
        if (ncbor_r_int(&r, volume) != 0 || *volume < 0 || *volume > 100) {
            return -1;
        }
    }
    return 0;
}

static size_t ok_result(ew_system *s, const char *extra_key, double extra)
{
    ncbor_w w;

    ncbor_w_init(&w, s->outbuf, EW_OUT_MAX);
    ncbor_w_map(&w, extra_key != NULL ? 2 : 1);
    ncbor_w_text(&w, "ok");
    ncbor_w_bool(&w, 1);
    if (extra_key != NULL) {
        ncbor_w_text(&w, extra_key);
        ncbor_w_f64(&w, extra);
    }
    return w.overflow ? ew_result_error(s, "internal: the result did not fit") : w.len;
}

void ew_speaker_step(ew_system *s)
{
    const ew_cap *cap;
    uint8_t buf[24];
    ncbor_w w;
    const char *why;
    int st;

    if (!s->spk.active || s->p.speaker == NULL) {
        return;
    }
    st = s->p.speaker->state(s->p.ctx);
    if (st == EW_SPK_PLAYING) {
        return;
    }
    why = st == EW_SPK_DONE ? "done" : (st == EW_SPK_PREEMPTED ? "preempted" : "error");
    s->p.speaker->stop(s->p.ctx);                    /* whatever ended it, nothing reads the buffer after this */
    finish(s);
    cap = spk_cap(s);
    if (cap != NULL && s->fg_gen == s->spk.gen && s->fg_kind == EW_FG_APP && s->rt != NULL && ew_apphost_subscribed_data(s, "audio.speaker", "ended")) {
        ncbor_w_init(&w, buf, sizeof(buf));
        ncbor_w_map(&w, 1);
        ncbor_w_text(&w, "why");
        ncbor_w_text(&w, why);
        ew_apphost_deliver_data(s, cap, "ended", buf, w.len);
        ew_fg_after_turn(s);
    }
}

int ew_speaker_wait_ms(const ew_system *s)
{
    return s->spk.active ? POLL_MS : -1;
}

void ew_speaker_drop(ew_system *s)
{
    if (s->spk.active) {
        if (s->p.speaker != NULL) {
            s->p.speaker->stop(s->p.ctx);
        }
        finish(s);
    }
}

size_t ew_prov_speaker(ew_system *s, const char *method, const uint8_t *args, size_t n)
{
    if (strcmp(method, "play") == 0) {
        const char *gate, *err;
        const uint8_t *data;
        uint32_t id = 0, len = 0;
        int64_t volume;
        unsigned use;
        int rc;

        gate = ew_perm_gate(s, EW_PERM_SPEAKER);
        if (gate != NULL) {
            return ew_result_error(s, gate);
        }
        if (parse_play(args, n, &id, &volume) != 0) {
            return ew_result_error(s, "bad_args: blob is a handle, volume a whole number from 0 to 100");
        }
        if (s->spk.active) {
            return ew_result_error(s, "busy: something is playing (stop it first)");
        }
        if (s->p.speaker == NULL || s->p.speaker->play == NULL || s->p.speaker->stop == NULL || s->p.speaker->state == NULL || s->p.speaker->volume == NULL) {
            return ew_result_error(s, "unavailable: this device has no speaker driver");
        }
        err = ew_blob_check_take(s, id, "audio/pcm16", 2u, &data, &len);
        if (err != NULL) {
            return ew_result_error(s, err);
        }
        use = volume >= 0 ? (unsigned)volume : volume_of(s);
        rc = s->p.speaker->play(s->p.ctx, data, len / 2u, use);
        if (rc == EW_SPK_BUSY) {
            return ew_result_error(s, "busy: a recording is going on");
        }
        if (rc != 0) {
            return ew_result_error(s, "unavailable: the speaker cannot start");
        }
        s->spk.volume = use;                         /* what was asked for stays until the next set_volume */
        s->spk.volume_set = 1;
        s->spk.data = (uint8_t *)data;
        s->spk.samples = len / 2u;
        s->spk.gen = s->fg_gen;
        s->spk.active = 1;
        ew_blob_take(s, id);                         /* last: from here the bytes are the playback's, not the table's */
        return ok_result(s, "seconds", (double)(len / 2u) / (double)EW_MIC_RATE);
    }
    if (strcmp(method, "stop") == 0) {
        if (s->spk.active && s->spk.gen == s->fg_gen) {
            ew_speaker_drop(s);
        }
        return ok_result(s, NULL, 0.0);
    }
    if (strcmp(method, "set_volume") == 0) {
        const uint8_t *v;
        size_t vn;
        int64_t pct;
        ncbor_r r;

        if (n == 0 || ew_cbor_map_find(args, n, "percent", &v, &vn) != 0) {
            return ew_result_error(s, "bad_args: percent is a whole number from 0 to 100");
        }
        ncbor_r_init(&r, v, vn);
        if (ncbor_r_int(&r, &pct) != 0 || pct < 0 || pct > 100) {
            return ew_result_error(s, "bad_args: percent is a whole number from 0 to 100");
        }
        s->spk.volume = (unsigned)pct;
        s->spk.volume_set = 1;
        if (s->spk.active && s->p.speaker != NULL) {
            s->p.speaker->volume(s->p.ctx, (unsigned)pct);
        }
        return ok_result(s, NULL, 0.0);
    }
    return ew_result_not_supported(s, "audio.speaker", method);
}

#else
typedef int ew_audio_speaker_not_compiled;      /* the board does not declare audio.speaker (CAPGATE.toml keeps this file out of its build) */
#endif
