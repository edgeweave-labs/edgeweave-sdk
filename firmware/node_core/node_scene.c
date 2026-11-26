#include "node_scene.h"

#include <stdio.h>
#include <string.h>

static const char *const KIND_NAMES[] = {"text", "rect", "polyline", "mask", "image"};   /* 同契約的 ElementKind 順序 */

static int32_t sat32(int64_t v)
{
    return v > INT32_MAX ? INT32_MAX : (v < INT32_MIN ? INT32_MIN : (int32_t)v);
}

static const char *pool_dup(const node_scene_ws *n, size_t *used, const char *s, size_t len)
{
    char *p;

    if (*used + len + 1u > n->pool_cap) {
        return NULL;
    }
    p = n->pool + *used;
    memcpy(p, s, len);
    p[len] = '\0';
    *used += len + 1u;
    return p;
}

static int bad(char *err, size_t cap, const char *msg)
{
    snprintf(err, cap, "%s", msg);
    return -1;
}

static int read_element(const node_scene_ws *n, ncbor_r *r, weave_element *e, size_t *pool_used, size_t *pts_used, char *err, size_t errcap)
{
    uint64_t pairs, i;

    memset(e, 0, sizeof(*e));
    e->kind = WEAVE_KIND_UNKNOWN;
    if (ncbor_r_map(r, &pairs) != 0) {
        return bad(err, errcap, "scene: element is not a map");
    }
    for (i = 0; i < pairs; ++i) {
        const char *k, *v;
        size_t kl, vl;

        if (ncbor_r_text(r, &k, &kl) != 0) {
            return bad(err, errcap, "scene: bad element key");
        }
        if (ncbor_text_is(k, kl, "kind")) {
            unsigned j;
            if (ncbor_r_text(r, &v, &vl) != 0) { return bad(err, errcap, "scene: bad kind"); }
            e->kind = WEAVE_KIND_UNKNOWN;
            for (j = 0; j < sizeof(KIND_NAMES) / sizeof(KIND_NAMES[0]); ++j) {
                if (ncbor_text_is(v, vl, KIND_NAMES[j])) { e->kind = (uint8_t)j; }
            }
        } else if (ncbor_text_is(k, kl, "color") || ncbor_text_is(k, kl, "tier")) {
            int is_color = ncbor_text_is(k, kl, "color");
            if (ncbor_r_text(r, &v, &vl) != 0) { return bad(err, errcap, "scene: bad text field"); }
            if (is_color) {
                e->color = pool_dup(n, pool_used, v, vl);
                if (e->color == NULL) { return bad(err, errcap, "scene: too many strings for this node"); }
            } else {
                e->tier = pool_dup(n, pool_used, v, vl);
                if (e->tier == NULL) { return bad(err, errcap, "scene: too many strings for this node"); }
            }
        } else if (ncbor_text_is(k, kl, "text")) {
            if (ncbor_r_text(r, &v, &vl) != 0) { return bad(err, errcap, "scene: bad text"); }
            e->text = v;
            e->text_len = (uint32_t)vl;
        } else if (ncbor_text_is(k, kl, "x") || ncbor_text_is(k, kl, "y") || ncbor_text_is(k, kl, "w") ||
                   ncbor_text_is(k, kl, "h") || ncbor_text_is(k, kl, "stroke") || ncbor_text_is(k, kl, "radius") ||
                   ncbor_text_is(k, kl, "bpp")) {
            int64_t iv;
            if (ncbor_r_int(r, &iv) != 0) { return bad(err, errcap, "scene: bad integer field"); }
            if (ncbor_text_is(k, kl, "x")) { e->x = sat32(iv); e->has |= WEAVE_HAS_X; }
            else if (ncbor_text_is(k, kl, "y")) { e->y = sat32(iv); e->has |= WEAVE_HAS_Y; }
            else if (ncbor_text_is(k, kl, "w")) { e->w = sat32(iv); e->has |= WEAVE_HAS_W; }
            else if (ncbor_text_is(k, kl, "h")) { e->h = sat32(iv); e->has |= WEAVE_HAS_H; }
            else if (ncbor_text_is(k, kl, "stroke")) { e->stroke = sat32(iv); e->has |= WEAVE_HAS_STROKE; }
            else if (ncbor_text_is(k, kl, "radius")) { e->radius = sat32(iv); e->has |= WEAVE_HAS_RADIUS; }
            else { e->bpp = sat32(iv); e->has |= WEAVE_HAS_BPP; }
        } else if (ncbor_text_is(k, kl, "filled")) {
            int b;
            if (ncbor_r_bool(r, &b) != 0) { return bad(err, errcap, "scene: bad filled"); }
            e->filled = b ? 1u : 0u;
        } else if (ncbor_text_is(k, kl, "points")) {
            uint64_t cnt, j;
            if (ncbor_r_array(r, &cnt) != 0) { return bad(err, errcap, "scene: bad points"); }
            if (*pts_used + cnt > n->pts_cap) { return bad(err, errcap, "scene: too many polyline points for this node"); }
            e->points = n->pts + *pts_used;
            for (j = 0; j < cnt; ++j) {
                int64_t iv;
                if (ncbor_r_int(r, &iv) != 0) { return bad(err, errcap, "scene: bad point"); }
                n->pts[(*pts_used)++] = sat32(iv);
            }
            e->point_ints = (uint32_t)cnt;
        } else if (ncbor_text_is(k, kl, "bits")) {
            const uint8_t *b;
            size_t bl;
            if (ncbor_r_bytes(r, &b, &bl) != 0) { return bad(err, errcap, "scene: bad bits"); }
            e->bits = b;
            e->bits_len = (uint32_t)bl;
        } else if (ncbor_r_skip(r) != 0) {
            return bad(err, errcap, "scene: unreadable field");
        }
    }
    return 0;
}

int node_scene_decode(node *n, ncbor_r *r, weave_scene *out, char *err, size_t errcap)
{
    node_scene_ws ws;

    ws.els = n->els;
    ws.els_cap = NODE_MAX_ELEMENTS;
    ws.pts = n->pts;
    ws.pts_cap = WEAVE_MAX_POINT_INTS;
    ws.pool = n->pool;
    ws.pool_cap = NODE_POOL_BYTES;
    return node_scene_decode_ws(&ws, r, out, err, errcap);
}

int node_scene_decode_ws(const node_scene_ws *n, ncbor_r *r, weave_scene *out, char *err, size_t errcap)
{
    uint64_t pairs, i;
    size_t pool_used = 0, pts_used = 0;

    memset(out, 0, sizeof(*out));
    out->elements = n->els;
    if (ncbor_r_map(r, &pairs) != 0) {
        return bad(err, errcap, "scene: not a map");
    }
    for (i = 0; i < pairs; ++i) {
        const char *k, *v;
        size_t kl, vl;

        if (ncbor_r_text(r, &k, &kl) != 0) {
            return bad(err, errcap, "scene: bad key");
        }
        if (ncbor_text_is(k, kl, "background")) {
            if (ncbor_r_text(r, &v, &vl) != 0) { return bad(err, errcap, "scene: bad background"); }
            out->background = pool_dup(n, &pool_used, v, vl);
            if (out->background == NULL) { return bad(err, errcap, "scene: too many strings for this node"); }
        } else if (ncbor_text_is(k, kl, "elements")) {
            uint64_t cnt, j;
            if (ncbor_r_array(r, &cnt) != 0) { return bad(err, errcap, "scene: bad elements"); }
            if (cnt > n->els_cap) { return bad(err, errcap, "scene: more elements than this node can hold"); }
            for (j = 0; j < cnt; ++j) {
                if (read_element(n, r, &n->els[j], &pool_used, &pts_used, err, errcap) != 0) {
                    return -1;
                }
            }
            out->count = (uint32_t)cnt;
        } else if (ncbor_r_skip(r) != 0) {
            return bad(err, errcap, "scene: unreadable field");
        }
    }
    return 0;
}
