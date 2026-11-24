#include <string.h>

#include "ew_latency.h"

static const uint32_t BOUNDS_MS[WEAVE_LAT_BUCKETS - 1] = WEAVE_LAT_BOUNDS_MS;

void ew_latency_init(ew_latency *l)
{
    memset(l, 0, sizeof(*l));
}

unsigned ew_latency_bucket(uint32_t ms)
{
    unsigned i;

    for (i = 0; i < WEAVE_LAT_BUCKETS - 1; ++i) {
        if (ms < BOUNDS_MS[i]) {
            return i;
        }
    }
    return WEAVE_LAT_BUCKETS - 1;
}

void ew_latency_add(ew_latency *l, int kind, int phase, uint32_t ms)
{
    node_lat_stat *st;

    if (kind < 0 || kind >= WEAVE_LATKIND__COUNT || phase < 0 || phase >= WEAVE_LATPHASE__COUNT) {
        return;
    }
    st = &l->fresh.stat[kind][phase];
    ++st->hist[ew_latency_bucket(ms)];
    if (ms > st->max) {
        st->max = ms;
    }
}

static uint32_t span(uint32_t from, uint32_t to)
{
    const int32_t d = (int32_t)(to - from);

    return d > 0 ? (uint32_t)d : 0u;
}

void ew_latency_add_interaction(ew_latency *l, int kind, uint32_t t_in, uint32_t t_drawn, uint32_t t_start, uint32_t t_end)
{
    ew_latency_add(l, kind, WEAVE_LATPHASE_DRAW, span(t_in, t_drawn));
    ew_latency_add(l, kind, WEAVE_LATPHASE_QUEUE, span(t_drawn, t_start));
    ew_latency_add(l, kind, WEAVE_LATPHASE_EPD, span(t_start, t_end));
}

void ew_latency_take(ew_latency *l, node_lat_record *out)
{
    unsigned k, p, b;

    for (k = 0; k < WEAVE_LATKIND__COUNT; ++k) {
        for (p = 0; p < WEAVE_LATPHASE__COUNT; ++p) {
            node_lat_stat *dst = &l->sent.stat[k][p];
            const node_lat_stat *src = &l->fresh.stat[k][p];

            for (b = 0; b < WEAVE_LAT_BUCKETS; ++b) {
                dst->hist[b] += src->hist[b];
            }
            if (src->max > dst->max) {
                dst->max = src->max;
            }
        }
    }
    memset(&l->fresh, 0, sizeof(l->fresh));
    *out = l->sent;
}

void ew_latency_commit(ew_latency *l)
{
    memset(&l->sent, 0, sizeof(l->sent));
}
