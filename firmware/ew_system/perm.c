/* App 的權限：連網路（net）、發通知（notify）、控制其他裝置（control）、疊在畫面上並看畫面（overlay；sys.overlay、sys.inspect、sys.capture）、麥克風（mic，預留，還沒有提供者）；每項 自動／先問我／不允許。
 *
 * 規則：內建的系統 app（app.toml 的 system＝true）一律自動、不能改；其他 app（SD 卡、Hub 推來的）預設「先問我」。
 * 「先問我」的 app 第一次用到那一類能力時，呼叫回 ask 錯誤、同時系統排好詢問頁（系統 app ask）：答案寫回這裡，之後照答案走（自動或不允許）。
 * 因為裝置同一時間只有一個前景 app，詢問頁會取代它；答完詢問頁把那個 app 重新啟動，它再試一次就過了（文件：docs/reference/app-api.md）。
 * 存放：平台的 kv，鍵 perm.<app id>，內容是 CBOR map { net, notify, control, overlay, mic }（只存改過的）；app 被移除時一起刪（ew_system_app_removed）。 */
#include <stdio.h>
#include <string.h>

#include "ew_sys_priv.h"

static const char *const k_key[EW_PERM_COUNT] = {"net", "notify", "control", "overlay", "mic", "speaker", "camera"};

const char *ew_perm_name(int perm)
{
    return perm >= 0 && perm < EW_PERM_COUNT ? k_key[perm] : "";
}

int ew_perm_key(const char *key, size_t n)
{
    int i;
    for (i = 0; i < EW_PERM_COUNT; ++i) {
        if (strlen(k_key[i]) == n && memcmp(k_key[i], key, n) == 0) {
            return i;
        }
    }
    return -1;
}

const char *ew_perm_state_label(int state)
{
    return state == EW_PERM_AUTO ? "自動" : (state == EW_PERM_ASK ? "先問我" : "不允許");
}

static void kv_name(char *out, size_t cap, const char *app)
{
    snprintf(out, cap, "perm.%s", app);
}

static void read_states(ew_system *s, const ew_app_def *def, uint8_t out[EW_PERM_COUNT])
{
    uint8_t blob[96];
    size_t bn = 0;
    char key[64];
    int i;

    for (i = 0; i < EW_PERM_COUNT; ++i) {
        out[i] = def->system ? EW_PERM_AUTO : EW_PERM_ASK;
    }
    if (def->system || s->p.kv_get == NULL) {
        return;
    }
    kv_name(key, sizeof(key), def->id);
    if (s->p.kv_get(s->p.ctx, key, blob, sizeof(blob), &bn) == 0 && bn > 0) {
        ncbor_r r;
        uint64_t pairs, j;
        ncbor_r_init(&r, blob, bn);
        if (ncbor_r_map(&r, &pairs) == 0) {
            for (j = 0; j < pairs; ++j) {
                const char *k;
                size_t kl;
                uint64_t v;
                if (ew_r_str(&r, &k, &kl) != 0 || ncbor_r_uint(&r, &v) != 0) {
                    break;
                }
                if (ew_perm_key(k, kl) >= 0 && v <= EW_PERM_DENY) {
                    out[ew_perm_key(k, kl)] = (uint8_t)v;
                }
            }
        }
    }
}

int ew_perm_state(ew_system *s, const ew_app_def *def, int perm)
{
    uint8_t st[EW_PERM_COUNT];

    if (def == NULL || perm < 0 || perm >= EW_PERM_COUNT) {
        return EW_PERM_DENY;
    }
    read_states(s, def, st);
    return st[perm];
}

int ew_perm_set(ew_system *s, const ew_app_def *def, int perm, int state)
{
    uint8_t st[EW_PERM_COUNT], blob[96];
    ncbor_w w;
    char key[64];
    int i;

    if (def == NULL || def->system || perm < 0 || perm >= EW_PERM_COUNT || state < EW_PERM_AUTO || state > EW_PERM_DENY || s->p.kv_put == NULL) {
        return -1;
    }
    read_states(s, def, st);
    st[perm] = (uint8_t)state;
    ncbor_w_init(&w, blob, sizeof(blob));
    ncbor_w_map(&w, EW_PERM_COUNT);
    for (i = 0; i < EW_PERM_COUNT; ++i) {
        ncbor_w_text(&w, k_key[i]);
        ncbor_w_uint(&w, st[i]);
    }
    kv_name(key, sizeof(key), def->id);
    if (s->p.kv_put(s->p.ctx, key, blob, w.len) != 0) {
        return -1;
    }
    if (s->fg_def == def) {
        memcpy(s->fg_perm, st, sizeof(st));
    }
    return 0;
}

void ew_perm_load(ew_system *s, const ew_app_def *def)
{
    read_states(s, def, s->fg_perm);
}

void ew_perm_drop(ew_system *s, const char *app_id)
{
    char key[64];

    if (s->p.kv_del != NULL) {
        kv_name(key, sizeof(key), app_id);
        (void)s->p.kv_del(s->p.ctx, key);
    }
}

const char *ew_perm_gate(ew_system *s, int perm)
{
    if (s->fg_def == NULL || perm < 0 || perm >= EW_PERM_COUNT) {
        return "denied: no foreground app";
    }
    if (s->fg_perm[perm] == EW_PERM_AUTO) {
        return NULL;
    }
    if (s->fg_perm[perm] == EW_PERM_DENY) {
        return "denied: the owner did not allow this app to do that (settings > App)";
    }
    if (ew_app_find(s, "ask") == NULL) {
        return "denied: this app has to be allowed first (settings > App)";
    }
    ew_perm_ask(s, perm);
    return "ask: asking the owner first; the app restarts after the answer";
}

/* The permission class that using a kind asks for (the contract's category of the kind: control, network, overlay, mic, speaker; reading data asks for nothing): -1 = none. One table for the device and the Hub (hub/devbind.py). */
int ew_perm_of_kind(const char *kind)
{
    unsigned i;

    for (i = 0; i < ew_catalog_count; ++i) {
        if (strcmp(ew_catalog[i].kind, kind) == 0) {
            const char *c = ew_catalog[i].permission;

            return strcmp(c, "control") == 0 ? EW_PERM_CONTROL : (strcmp(c, "network") == 0 ? EW_PERM_NET : (strcmp(c, "overlay") == 0 ? EW_PERM_OVERLAY : (strcmp(c, "mic") == 0 ? EW_PERM_MIC : (strcmp(c, "speaker") == 0 ? EW_PERM_SPEAKER : (strcmp(c, "camera") == 0 ? EW_PERM_CAMERA : -1)))));
        }
    }
    return -1;
}

static int has_local_kind(const ew_system *s, const char *kind)
{
    unsigned i;

    for (i = 0; i < s->nlcaps; ++i) {
        if (strcmp(s->lcaps[i].kind, kind) == 0) {
            return 1;
        }
    }
    return 0;
}

/* The classes one question covers: the one that was just refused, and every other class that the app's declared needs will ask for and that still says "ask" (so the owner answers once, not once per class).
 * Which needs count: overlay, mic and speaker are classes of the device's own providers (the need counts when the device has the kind), control is the class of what the Hub lends (the need counts when the kind is not
 * a local one: drawing on the device's own screen asks for nothing), network counts either way. */
static unsigned ask_mask(ew_system *s, int first)
{
    const ew_app_def *def = s->fg_def;
    unsigned mask = 1u << first, i;

    for (i = 0; def != NULL && i < def->nneeds; ++i) {
        const char *kind = def->needs[i].kind;
        const int cls = ew_perm_of_kind(kind), local = has_local_kind(s, kind);

        if (cls < 0 || cls == first || ew_perm_state(s, def, cls) != EW_PERM_ASK) {
            continue;
        }
        if (((cls == EW_PERM_OVERLAY || cls == EW_PERM_MIC || cls == EW_PERM_SPEAKER || cls == EW_PERM_CAMERA) && local) || (cls == EW_PERM_CONTROL && !local) || cls == EW_PERM_NET) {
            mask |= 1u << cls;
        }
    }
    return mask;
}

/* 排好詢問頁：這一輪處理完才換前景；答案寫回 kv（ew_perm_set）之後 app 重啟，下一次綁定與呼叫就照答案走（遠端能力：Hub 回 ask 時也走這裡）。
 * An overlay that asks is remembered (overlay.c): after the answer the app under it comes back and the overlay opens again. */
void ew_perm_ask(ew_system *s, int perm)
{
    if (s->fg_def == NULL || perm < 0 || perm >= EW_PERM_COUNT || ew_app_find(s, "ask") == NULL) {
        return;
    }
    snprintf(s->ask_app, sizeof(s->ask_app), "%s", s->fg_def->id);
    s->ask_perms = (uint8_t)ask_mask(s, perm);
    ew_overlay_note_ask(s);
    snprintf(s->pending_launch, sizeof(s->pending_launch), "ask");
}
