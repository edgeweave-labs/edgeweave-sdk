/* 互動延遲的累計器（可攜純函式，沒有時間來源、沒有鎖）：系統層每次量到一次互動（ew_system.c 的 lat log 那一處）就把三個階段的毫秒記進直方圖；
 * 電源紀錄（契約 PowerRecord.lat）發 woke 時把「自上一次成功回報以來」的直方圖取走，送成功之後才歸零。這裡是這份資料唯一的主人。
 * 桶界、種類與階段的名字都來自契約（weave_contract.h：WEAVE_LAT_BOUNDS_MS、WEAVE_LATKIND_*、WEAVE_LATPHASE_*），這裡不抄數字。
 * 取走與歸零分兩步：取走時把新量的併進「已取走、還沒確認送出」的那一份再交出去；確認之後才清掉；沒送成功的下一次會連同新量的一起帶，不會掉資料也不會算兩次。
 * 百分位不在裝置上算：直方圖可以跨紀錄相加，百分位不行；Hub 合併各筆之後才算（hub/nodehealth.py）。 */
#ifndef EW_LATENCY_H
#define EW_LATENCY_H

#include <stdint.h>

#include "node_core.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    node_lat_record fresh;               /* 自上一次取走以來新量的 */
    node_lat_record sent;                /* 已經交出去、還沒確認送出的（沒送成功就留著） */
} ew_latency;

void ew_latency_init(ew_latency *l);
/* ms 落在第幾桶（0 到 WEAVE_LAT_BUCKETS-1）：第 i 桶放 [bounds[i-1], bounds[i]) 毫秒，最後一桶沒有上界。 */
unsigned ew_latency_bucket(uint32_t ms);
/* 記一個樣本；kind 是 WEAVE_LATKIND_*，phase 是 WEAVE_LATPHASE_*；超出範圍的 kind／phase 忽略。 */
void ew_latency_add(ew_latency *l, int kind, int phase, uint32_t ms);
/* 一次互動的三個時間點（平台毫秒，uint32 會繞回，所以用差）：in、drawn、epd_start、epd_end；某個階段的差是負的（時間點亂序）就記 0。 */
void ew_latency_add_interaction(ew_latency *l, int kind, uint32_t t_in, uint32_t t_drawn, uint32_t t_start, uint32_t t_end);
/* The class (contract LatWhy) of a refresh, for the counters of PowerRecord.lat_why: partial; or, of a full one, why it had to be full. why is NODE_WHY_*. The one place that knows which reasons are "the page needed it" (the user was
 * waiting for the content to change anyway: asked by the app, no old picture, the whole page changed, no partial refresh on this panel), which one is "it rode along with a big update" (piggyback), and that the rest (debt)
 * is a flash that happened in the middle of use. */
int ew_latency_why_class(int partial, int why);
/* Count one refresh of an interaction kind in a class (WEAVE_LATKIND_*, WEAVE_LATWHY_*; out of range is ignored). */
void ew_latency_add_why(ew_latency *l, int kind, int why_class);
/* 把 fresh 併進 sent，清掉 fresh，回傳 sent（要送的那一份）。 */
void ew_latency_take(ew_latency *l, node_lat_record *out);
/* 確認 take 的那一份已經送出：清掉 sent。 */
void ew_latency_commit(ew_latency *l);

#ifdef __cplusplus
}
#endif

#endif
