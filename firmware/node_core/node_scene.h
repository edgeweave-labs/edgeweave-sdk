#ifndef NODE_SCENE_H
#define NODE_SCENE_H
/* CBOR 的 Scene（contract 的 Scene／Element）→ weave_scene（scene/weave_scene.h）。只做資料轉換，
 * 規則（座標、顏色、字級…）全在 weave_validate／weave_render。 */
#include "node_cbor.h"
#include "node_core.h"

/* 讀一個 Scene map，結果放在 n 的工作區（els／pts／pool）。成功回 0 並填 *out；
 * 太大（元素、折線點、字串池）或 CBOR 壞掉回 -1，err 有說明。字串指向 r 的輸入，輸入要保留到渲染完。 */
int node_scene_decode(node *n, ncbor_r *r, weave_scene *out, char *err, size_t errcap);

/* The same decoding into a workspace of the caller's (the system layer decodes a scene it keeps, apart from the one the node is showing: sys.inspect, sys.capture). The counts are the capacities. */
typedef struct {
    weave_element *els;
    uint32_t els_cap;
    int32_t *pts;
    uint32_t pts_cap;
    char *pool;
    size_t pool_cap;
} node_scene_ws;

int node_scene_decode_ws(const node_scene_ws *ws, ncbor_r *r, weave_scene *out, char *err, size_t errcap);

#endif
