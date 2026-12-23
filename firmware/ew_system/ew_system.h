/* ew_system：裝置端系統層（可攜 C）。
 *
 * 在 node_core 之上：裝置端 app host（能力解析：本機 → Hub 來源 → 離線）、前景 app 管理（HOME 攔截）、按鍵路由、
 * 本機專用能力（raster.text、sys.apps、sys.status）。不 include ESP-IDF、FreeRTOS、Molt；平台的事（記憶體、時鐘、鎖、字型、
 * 電量與連線狀態）全經 ew_sysplat 這張函式表交進來，所以 Linux 上的 edgeweave-sys-host 與韌體編的是同一份原始碼。
 *
 * 執行緒模型（裝置上）：
 *   ui task   呼叫 ew_system_step：唯一碰 Lua state 與 node_local_call 的執行緒。
 *   輸入 task 呼叫 ew_system_post_key／post_touch；net task 經 node_core 的 hook 呼叫 ew_system_on_publish、scene_gate、scene_stash。
 *   這些「投遞」函式只做很短的事（放進佇列、設旗子），經 plat.lock 互斥；不碰 Lua，也不呼叫 node_local_*。
 *   HOME 一定回得來：左鍵點一下，投遞當下就對前景 app 的 runtime 呼叫 rt_request_abort（不用等 ui task 空下來），
 *   這一輪事件的下一次計數 hook（最多 1000 條指令）就會丟錯結束；就算 app 吃掉這個錯，每輪事件還有指令數上限擋著。
 *
 * app 的寫法和 Hub 上的 app 一樣（weave.need、weave.layout、:show()）；裝置上新的東西一律是能力（contract/capabilities.toml），
 * 不新增只有裝置能用的 Lua API。runtime 遇到不認識的方法回 not_supported，不當機。
 */
#ifndef EW_SYSTEM_H
#define EW_SYSTEM_H

#include <stddef.h>
#include <stdint.h>

#include "ew_apps.h"
#include "ew_shell.h"
#include "ew_font.h"
#include "ew_http.h"         /* net.http 的請求與回覆（Wi-Fi 與借網路的提供者共用）*/
#include "borrow_net.h"      /* ew_borrow_cfg：借網路的提供者（net.http 的第三條路）*/
#include "power_policy.h"   /* EW_BOOT_*、ew_boot_locked（開機鎖定的規則）*/
#include "wifi_select.h"    /* ew_wifi_ap、ew_wifi_known、EW_WIFI_*：掃描合併與「先連哪一個已知網路」的純函式（板子層與系統層共用）*/
#include "node_core.h"
#include "rt_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- 按鍵 */

/* 實體鍵是一個編號（0 到 shell 的 nkeys-1）：有哪幾顆、各叫什麼，是 shell 的資料（ew_shell.h），系統層不認識任何一顆鍵的名字。電源鍵不在這裡（它只給電源政策，永遠到不了 app）。 */

/* 事件碼（和 node_core 的 poll_key、板子層的 keys_poll 同數字） */
enum { EW_KEY_DOWN = 1, EW_KEY_UP = 2, EW_KEY_CLICK = 3, EW_KEY_LONG = 4 };

/* 實體鍵 → 語意的對照表（資料：T9 的按鍵設定與 T10 的關機畫面都讀同一份） */
typedef struct {
    int8_t role[EW_KEYS_MAX];      /* nkeys 之後的項目是 EW_ROLE_NONE */
} ew_keymap;

/* 預設的對照表（shell 的 role_default；HOME 鍵與 ASSISTANT 鍵是固定的，沒有設定項）。 */
void ew_keymap_default(const ew_keys *keys, ew_keymap *km);
/* 系統設定的按鍵設定轉成對照表：vol_own＝音量鍵當自己的鍵。 */
void ew_keymap_from_settings(const ew_keys *keys, ew_keymap *km, int vol_own);
/* 音量鍵當自己的鍵（shell 的 role_vol_own；app 綁得到 VOL+／VOL-），不再翻頁。 */
void ew_keymap_vol_own(const ew_keys *keys, ew_keymap *km);
/* 路由結果 */
enum {
    EW_KACT_NONE = 0,
    EW_KACT_HOME,     /* 回首頁（系統攔截） */
    EW_KACT_NOTIFY,   /* 左鍵長按：通知中心 */
    EW_KACT_ASSISTANT,/* The side key (the shell's assistant key), every event of it (code): the app that owns it is the shell's data (ew_keys.assistant_app); the system decides what the event does (overlay.c); the app is not installed = one log line, no foreground change, no redraw */
    EW_KACT_APP,      /* 把 role 的 code 事件送給前景 app（全域的上一頁／下一頁、音量鍵） */
    EW_KACT_SOFTKEY   /* app 自訂了這顆鍵（sys.softkeys）：click／long 當 press 送給前景 app，不是上一頁／下一頁 */
};
typedef struct {
    int act;
    int role;
    int code;
    int pkey;                 /* 是哪一顆實體鍵（編號）：App 自訂的軟鍵（softkeys）要知道是哪一顆 */
} ew_kact;

/* 只有全域的上一頁／下一頁：長按沒有系統層的額外功能（不再有「跳到第一頁」與「連續翻頁」），細節操作由 app 自己定義（softkeys） */
typedef struct {
    const ew_keys *keys;      /* shell 的按鍵描述（有幾顆鍵、哪顆是 HOME、哪顆是助理）；活到系統層結束 */
    ew_keymap map;
    uint8_t held[EW_KEYS_MAX];
    unsigned soft;            /* 被前景 app 自訂的實體鍵（位元 1 << 鍵的編號）：由系統層在每次路由前設（ew_keyroute_set_soft） */
} ew_keyroute;

void ew_keyroute_init(ew_keyroute *kr, const ew_keys *keys, const ew_keymap *km);
/* 換對照表（設定改了）：按著的鍵的狀態保留；HOME 鍵與助理鍵還是永遠屬於系統。 */
void ew_keyroute_set_map(ew_keyroute *kr, const ew_keymap *km);
/* 哪些實體鍵現在被前景 app 自訂了（App 設了標籤、也訂閱了 press）：路由只有這一條，鍵不是全域功能就是 app 的軟鍵。 */
void ew_keyroute_set_soft(ew_keyroute *kr, unsigned mask);
/* 一個實體鍵事件 → 0 到 max 個動作（回傳個數）。 */
int ew_keyroute_key(ew_keyroute *kr, int pkey, int code, ew_kact out[], int max);

/* ---------------------------------------------------------------- 平台 */

typedef struct {
    int wifi;                     /* Wi-Fi 已拿到 IP */
    char wifi_ssid[EW_WIFI_SSID_MAX + 1];   /* 目前連著的網路名稱（net.wifi 標出「目前連著的」用）；沒連上或這台沒有就是空字串。只有名稱，密碼永遠不在這裡 */
    int wifi_rssi;                /* Wi-Fi 訊號強度（dBm，負數；ESP-IDF：esp_wifi_sta_get_ap_info 的 rssi）；0＝這台量不到或還沒連上。狀態列分好／普通／弱用它，門檻在 shell（ew_shell.h 的 wifi） */
    int wifi_asleep;              /* 1＝電源政策刻意把 Wi-Fi 關著（下次同步窗口會自己連上；電源迴圈是這件事的唯一主人，這裡只讀它）；0＝開著，或這台沒有這個概念。開著但連不上不算休眠 */
    int cellular;                 /* 4G 可以上網（模組已註冊、它的網路介面有 IP）；這台沒有 4G 或它還沒好＝0。擁有者是平台（模組與它的網路介面是板子層的，cell_modem.c 是通用的那一半），系統層只讀；net.status 的 link 與 net.http 的路都用它，順序在 net_route.c */
    int cellular_state;           /* 4G 模組現在的狀態（EW_CELLST_*）：只有宣告了 ew_sysplat.cellular 的平台才有意義；設定 › 網路的 4G 區塊從 net.status 的 cell 讀它，頁面自己不記 */
    int cellular_roaming;         /* 4G 現在登記在漫遊的網路上（CEREG 5）＝1；只在 cellular 為 1 時有意義。擁有者同 cellular（板子層）；net.status 與設定頁讀它，漫遊會有費用 */
    char cellular_carrier[32];    /* 4G 的電信商名稱（AT+COPS?，不是卡的身分）；沒有或不知道＝空字串。只在 cellular 為 1 時有意義 */
    int borrow_fault;             /* 借網路的 BLE 起不來（記憶體不夠、藍牙堆疊失敗）＝1：設定 › 網路的借網路那一列說「不能用」，而不是裝作可以借。擁有者是平台（它知道 BLE 有沒有起來過），系統層只讀；好了（之後起得來）就清回 0 */
    int borrow_paired;            /* 這台和主機配過對了（BLE 的 bond 還在）＝1；沒有或讀不到＝0（設定 › 網路的借網路那一列；沒有借網路的平台不看它）。擁有者是平台（bond 在它的 NVS），系統層只讀 */
    int borrowed;                 /* 借主機的網路：連到主機的那條線現在起來了（NET-3；平台自己知道，沒有借網路的平台一律 0） */
    int battery;                  /* 百分比；讀不到＝-1 */
    int charging;                 /* 有外部供電（充電中，或充滿了還插著）＝1；沒有＝0；這台沒有偵測＝-1。只填平台已經在用的那個判斷，系統層不另算（狀態列的充電線、sys.status.get 的 charging 讀的都是它） */
    unsigned boots;               /* 第幾次開機；不知道＝0 */
    const char *reset;            /* 這次開機的原因（ResetReason 名字）；不知道＝NULL */
    int heap_free_kb;             /* 內部 RAM 剩餘；不知道＝-1 */
    int heap_min_kb;              /* 開機以來內部 RAM 最低的剩餘；不知道＝-1 */
    int psram_free_kb;            /* PSRAM 剩餘；沒有 PSRAM 或不知道＝-1 */
} ew_status;

/* 4G 模組的狀態（net.status 的 cell，契約 CellState，同順序）：沒有模組、待命（有模組、現在不用：Wi-Fi 在、鎖著或無線電關著）、沒有卡、註冊中、被拒絕、漫遊被關掉而擋下、已連上 */
enum { EW_CELLST_ABSENT = 0, EW_CELLST_IDLE, EW_CELLST_NO_SIM, EW_CELLST_SEARCHING, EW_CELLST_DENIED, EW_CELLST_ROAMING_OFF, EW_CELLST_UP };

/* 現在用哪條網路出去（net.status 的 link）：優先順序 Wi-Fi → 4G → 借網路；都沒有＝NONE */
enum { EW_LINK_NONE = 0, EW_LINK_WIFI, EW_LINK_CELLULAR, EW_LINK_BORROW };

/* ---------------------------------------------------------------- Wi-Fi 的選擇與加入（net.wifi）
 * 平台層（板子）擁有已知網路的清單（最多 EW_WIFI_KNOWN_MAX 組：名稱、密碼、加密方式、最後成功時間）與無線電；系統層只是把它交給設定 app：
 * 掃描要等無線電、加入要等連線結果，兩個都在 ui task 裡阻塞地呼叫（和 http 一樣；系統層讓 app 的呼叫晚一點才回覆）。密碼只經 join 的參數進平台，
 * 平台不寫 log、不經任何函式傳回。NULL＝這台沒有 Wi-Fi 可以選：net.wifi 能力不出現。 */
enum { EW_WIFI_JOINED = 0, EW_WIFI_WRONG_PASSWORD, EW_WIFI_NOT_FOUND, EW_WIFI_TIMEOUT, EW_WIFI_BUSY, EW_WIFI_FAILED };   /* join 的結果，和契約 WifiResult 同順序 */
typedef struct {
    void *ctx;
    /* 掃描：把附近的存取點（原始的，同名可重複）寫進 out（最多 max 筆），回傳筆數；回 -1＝做不到（無線電被電源政策關著、忙著）。阻塞到掃完（數秒）。 */
    int (*scan)(void *ctx, ew_wifi_ap *out, int max);
    /* 已知網路：寫進 out（最多 max 筆），依最後成功時間新的在前，回傳組數。只有名稱、時間與是不是隱藏網路，沒有密碼。 */
    int (*saved)(void *ctx, ew_wifi_known *out, int max);
    /* 加入並連上：password 為 NULL 或 "" 且這個名稱在已知清單裡＝用存著的那一組。成功（EW_WIFI_JOINED）就存進清單並成為目前的網路；失敗不存。阻塞到有結果（最多十幾秒），cancel 變非 0＝使用者按了 HOME，盡快放棄（回 EW_WIFI_FAILED）。 */
    int (*join)(void *ctx, const char *ssid, const char *password, int hidden, volatile const int *cancel);
    /* 忘記：回 0＝刪了；-1＝清單裡沒有它。忘的是目前連著的就斷線，平台照規則找下一個已知網路。 */
    int (*forget)(void *ctx, const char *ssid);
} ew_wifi_ops;

/* ---------------------------------------------------------------- 4G 的設定（net.cellular）
 * 4G 的主人是平台層（板子）：模組、它的網路介面、與設定「漫遊」（預設開）。設定存在平台自己的地方（NVS），只有 4G 的主人讀它；系統層只是把「改它」交給設定 app（只有系統 app 能用）。
 * 現在的狀態、電信商與是否漫遊不經這裡：它們在 ew_status（cellular_*）與 net.status。NULL＝這台沒有 4G：net.cellular 與 net.status 的 cell 都不出現。 */
typedef struct {
    void *ctx;
    int (*roaming_get)(void *ctx);                      /* 1＝漫遊中的註冊算連上（預設），0＝不算 */
    int (*roaming_set)(void *ctx, int on);              /* 存起來（重開機還在）；回 0＝存了。4G 的主人下一次問規則時就照新值（漫遊中而且改成關：連線結束，照退避表再試） */
} ew_cell_ops;

/* ---------------------------------------------------------------- 儲存（SD 卡、內建儲存）
 * app 放在 <根>/apps/<id>/。系統層只用相對於根的路徑（"apps/<id>/app.cbor"，斜線分隔、不以斜線開頭、沒有 ".."），根怎麼對到實際的
 * 檔案系統（例如 SD 掛在哪、內建儲存是哪個分區）是平台的事。兩個儲存的介面一樣；SD 可能不在（present 回 0），內建儲存一直在（掛不上就沒有）。
 * 讀的函式在 ui task 與 net task 都會被呼叫（安裝在 net task 寫暫存、ui task 換上），平台的實作要能同時用。 */
enum { EW_STORE_SD = 0, EW_STORE_INTERNAL = 1, EW_STORE_COUNT = 2 };
typedef int (*ew_fs_visit)(void *user, const char *name, int is_dir);      /* 回非 0＝停止 */
typedef struct {
    void *ctx;
    int (*present)(void *ctx);                                              /* 1＝掛著、可以用 */
    int (*list)(void *ctx, const char *dir, ew_fs_visit visit, void *user);  /* 列出資料夾裡每個項目的名字（不含 . 與 ..）；0＝成功，-1＝沒有這個資料夾 */
    int (*stat)(void *ctx, const char *path, int *is_dir, size_t *len);     /* 0＝存在（檔案給大小，資料夾 len＝0）；-1＝不存在 */
    int (*read)(void *ctx, const char *path, size_t offset, void *buf, size_t cap, size_t *len);   /* 從 offset 讀最多 cap 個位元組；0＝成功 */
    int (*mkdir)(void *ctx, const char *path);                              /* 0＝建好了（本來就有也是 0） */
    int (*write)(void *ctx, const char *path, size_t offset, const void *data, size_t len);        /* offset 0＝建立（有就清空）；其他＝接在檔尾（offset 要等於現在的大小）；0＝成功 */
    int (*rename)(void *ctx, const char *from, const char *to);             /* 目標不存在時才保證成功；0＝成功 */
    int (*remove)(void *ctx, const char *path);                             /* 一個檔案或一個空資料夾；0＝成功 */
    int (*space)(void *ctx, uint32_t *total_kb, uint32_t *used_kb);         /* 這個儲存的總量與已用（KB）；0＝成功。可為 NULL（不知道）。由系統層在背景量，不在 app 的呼叫裡呼叫 */
} ew_fs;

/* The microphone of the board (audio.mic; only a board that declares the kind and has the driver gives it): 16 kHz, 16 bit, mono. The driver does not wait: `read` returns what has been captured since the
 * last call (0 = nothing yet), so the ui task can take it on its own turns. All three run on the ui task. */
typedef struct {
    int (*open)(void *ctx);                                  /* start capturing; 0 = it runs, other = the microphone cannot be opened */
    int (*read)(void *ctx, int16_t *pcm, size_t max_samples);   /* the samples captured since the last call (at most max_samples), 0 = none yet, < 0 = the driver failed */
    void (*close)(void *ctx);                                /* stop capturing and let the hardware go */
} ew_mic_ops;

/* The speaker of the board (audio.speaker; only a board that declares the kind and has the driver gives it): 16 kHz, 16 bit, mono, little endian. All of it runs on the ui task and none of it waits for the sound.
 * `play` starts the playback of `samples` samples at `pcm` (the buffer stays valid until `stop` returns or `state` has said the playback is over) at `volume` (0 to 100); 0 = it plays, EW_SPK_BUSY = the board's line is in use
 * (a recording), other < 0 = it cannot start. `stop` ends it and returns when nothing reads the buffer any more. `volume` changes the volume of what plays now. `state` says what the playback is doing: EW_SPK_PLAYING
 * while it goes; once it has ended, the reason (EW_SPK_DONE, EW_SPK_PREEMPTED when the board's line was taken by a recording, EW_SPK_ERROR), told once, then EW_SPK_IDLE. */
enum { EW_SPK_IDLE = 0, EW_SPK_PLAYING = 1, EW_SPK_DONE = 2, EW_SPK_PREEMPTED = 3, EW_SPK_ERROR = 4, EW_SPK_BUSY = -1 };
typedef struct {
    int (*play)(void *ctx, const uint8_t *pcm, uint32_t samples, unsigned volume);
    void (*stop)(void *ctx);
    void (*volume)(void *ctx, unsigned volume);
    int (*state)(void *ctx);
} ew_speaker_ops;
/* The camera of the board (camera.still; only a board that declares the kind and has found a camera on this boot gives it): one JPEG picture at a time. A picture takes seconds and the line to the camera is shared
 * with something else (on Metalio the USB port that is also the flashing and log port), so the driver works on its own and nothing here waits: `start` begins a shot, `state` says how it goes (asked on the ui task's turns),
 * `result` gives the picture once the state is EW_CAM_DONE (the buffer is the driver's and stays valid until `release`), `release` lets the picture go and returns the driver to idle; on a shot that is still going it asks the driver
 * to stop, and the driver says EW_CAM_BUSY to `start` until it has given the line back. The driver gives the line back on every way out of a shot before it reports any state but EW_CAM_WORKING. */
enum { EW_CAM_IDLE = 0, EW_CAM_WORKING = 1, EW_CAM_DONE = 2, EW_CAM_NO_CAMERA = 3, EW_CAM_TIMEOUT = 4, EW_CAM_ERROR = 5, EW_CAM_ABORTED = 6, EW_CAM_NO_MEMORY = 7, EW_CAM_BUSY = -1 };
typedef struct {
    int (*start)(void *ctx);                                 /* 0 = a shot began; EW_CAM_BUSY = the line is in use; other < 0 = it cannot start */
    int (*state)(void *ctx);                                 /* EW_CAM_IDLE, EW_CAM_WORKING, or how the last shot ended (DONE or a reason) */
    int (*result)(void *ctx, const uint8_t **jpeg, uint32_t *len, uint16_t *width, uint16_t *height);   /* 0 = the picture of a DONE shot */
    void (*release)(void *ctx);                              /* let the picture go / stop the shot; the driver is idle when the line is back */
} ew_camera_ops;

/* Debug Mode as the system layer sees it (usb_remote.c, debug_mark.c; only in the build of a board that declares sys.debug). The platform owns the state (ew_debugmode.c); nothing here changes it but "off". */
enum { EW_DBG_OFF = 0, EW_DBG_LOG = 1, EW_DBG_USB = 2 };     /* off / on, the log only (it was opened from the Hub) / on, and the computer on the USB cable may drive the device (it was opened on the device) */
typedef struct {
    int (*state)(void *ctx);                                 /* EW_DBG_* now; any task may ask */
    int (*nap)(void *ctx, int seconds);                      /* let the power policy work as if Debug Mode were off and no cable were in, for so long, then come back; 0 = noted. NULL = this device cannot */
    const char *const *key_names;                            /* the physical keys as the device's makers call them, by key number (the shell's nkeys of them): `key` takes a name */
} ew_debug_ops;

typedef struct {
    void *ctx;
    uint32_t (*now_ms)(void *ctx);                           /* 單調時間（毫秒，會繞回） */
    void *(*alloc)(void *ctx, void *ptr, size_t n);          /* realloc 語意（NULL＝配置、n＝0 釋放回 NULL）；裝置版配 PSRAM */
    void (*log)(void *ctx, const char *line);                /* 寫遠端 log；可為 NULL。不要把金鑰或密碼寫進去 */
    const ew_font *(*font_for_px)(void *ctx, int px);        /* 本機 raster.text 用的字型（依 px 取最接近的）；NULL 回傳＝沒有字型 */
    void (*status)(void *ctx, ew_status *out);               /* 可為 NULL */
    void (*lock)(void *ctx);                                 /* 保護投遞佇列與 runtime 指標的互斥鎖；可為 NULL（單執行緒的測試） */
    void (*unlock)(void *ctx);
    void (*wake)(void *ctx);                                 /* 投遞之後叫醒 ui task；可為 NULL */
    void (*sleep_ms)(void *ctx, int ms);                     /* 讓出 CPU 一下（ui task 等 Hub 的綁定回覆時用；最多等 EW_BIND_WAIT_MS）；NULL＝不等：沒辦法問 Hub，向 Hub 借的能力一開始就是離線 */
    uint64_t instr_limit;                                    /* 每輪事件的指令數上限；0＝EW_SYS_DEFAULT_INSTR_LIMIT */
    size_t heap_limit;                                       /* 每個 app 的 Lua heap 上限；0＝EW_SYS_DEFAULT_HEAP_LIMIT */
    const char *home_id;                                     /* 首頁 app 的 id；NULL＝"home" */
    const ew_shell *shell;                                   /* 這台裝置的描述（鍵、鎖定畫面的版面、電源的數字、救援組合鍵；ew_shell.h）：必填，NULL 建不起來 */
    /* ---- 小工具快照的持久化與時間（T8 的小工具快照與 T9 的設定共用；全部可為 NULL＝只活到重開機、時間不知道。T9 的鍵：set.sys、set.boots、set.app.<app id>；一筆最多 EW_KV_MAX 位元組） */
    int (*kv_get)(void *ctx, const char *key, uint8_t *buf, size_t cap, size_t *len);   /* 0＝讀到；EW_KV_UNREADABLE＝有這一筆但讀不出來（讀到一半壞掉、比 cap 大）：系統當成沒有、留一行 log；其他＝沒有。不是 0 的時候 buf 裡可以是任何東西 */
    int (*kv_put)(void *ctx, const char *key, const uint8_t *buf, size_t len);           /* 0＝寫好 */
    int (*kv_del)(void *ctx, const char *key);
    int (*epoch)(void *ctx, int64_t *epoch_s);               /* 現在的 UTC 秒；時間還不可信回非 0 */
    /* ---- 鎖定畫面（待機頁）的開機規則（ew_boot_locked）：這次開機的原因，以及重開機前最後的鎖定狀態。不給（0、NULL）＝原因不明＝開機就鎖著。 */
    int boot;                                                /* EW_BOOT_*（power_policy.h）：這次開機的原因，平台從晶片的重置原因換算 */
    int (*lock_load)(void *ctx);                             /* 重開機前最後的鎖定狀態：1＝鎖著、0＝沒鎖、-1＝不知道（沒存過、存的東西不可信）；可為 NULL */
    void (*lock_store)(void *ctx, int locked);               /* 鎖定狀態每變一次就存起來（要撐過軟體重開機、深睡、當機）；可為 NULL */
    /* ---- net.http（App 的網路請求）：NULL＝這台沒有網路提供者，net.http 能力不出現。
     * 阻塞（在 ui task 裡呼叫）：呼叫端保證 rq 的欄位合法；平台負責把網路帶起來（Wi-Fi 沒開就開、必要時 4G、借網路），收到回覆或超時才回。
     * 成功回 0（rs->status、rs->body_len、rs->truncated、rs->headers 有值，內容寫進 body_buf，最多 rq->max_bytes）；失敗回 -1（rs->err 以代碼開頭）。 */
    int (*http)(void *ctx, const ew_http_req *rq, uint8_t *body_buf, ew_http_resp *rs);
    /* ---- 借網路（net.http 的第三個提供者，順序 Wi-Fi → 4G → 借網路只在 net_route.c 一處）：NULL＝這台不能借（沒有藍牙之類）。
     * 沒有 Wi-Fi（也沒有 4G）時系統層自己呼叫 ew_borrow_http（borrow_net.c）：請求經 BorrowLink 的 HTTP profile 交給主機代送，回覆與錯誤和 Wi-Fi 的路一樣。
     * 平台只給「連到主機的那條線」（ew_borrow_link）和這台裝置的名字與金鑰；窗口怎麼開、線什麼時候起來是平台的事（link->open）。
     * http 和 borrow 兩個都是 NULL＝沒有網路提供者，net.http 能力不出現。 */
    const ew_borrow_cfg *borrow;
    /* 震動一下 ms 毫秒（haptic.pulse）；NULL＝這台板子沒有馬達，能力不出現。回 0＝成功 */
    int (*haptic)(void *ctx, int ms);
    /* ---- 儲存（下標是 EW_STORE_*）：NULL＝這個儲存不存在（沒有 SD 插槽的板子）。app 從這裡載入、安裝到這裡。 */
    const ew_fs *fs[EW_STORE_COUNT];
    /* ---- 電源紀錄（和 node_platform.power_record 同一份：woke.power 送的就是它）：填 mv、pct、vbus、awake_ms、asleep_ms、ticks、syncs、wakes、wifi_ms（自開機起的累計值），回 0；
     * 不要碰 lat（互動延遲歸 ew_latency.c，取走有副作用，這裡只讀）。NULL＝這台沒有電源紀錄：sys.status.power 沒有 24 小時資料，只有現在的電量。系統層每 5 分鐘讀一次（powerlog.c）。 */
    int (*power)(void *ctx, node_power_record *out);
    /* ---- 電池的放電電流（每個 App 的耗電，resources.c）：*ma 是現在從電池流出去的電流（mA，不是負數），平台自己把電量計的正負號與「有外部供電」的判斷處理掉。
     * 回 0＝量到了；1＝外部供電中（電池沒有在放電，沒有電流可量）；-1＝讀不到。NULL＝這台沒有電量計：沒有耗電占比。
     * 系統層沒鎖定時每秒讀一次、鎖著時每次醒來讀一次（ui task 呼叫，一次 I2C 讀取）；它不知道電量計是什麼，也不知道電池有多大。 */
    int (*discharge_ma)(void *ctx, int *ma);
    /* ---- 在裝置上選 Wi-Fi（net.wifi）：NULL＝這台沒有，能力不出現（只有系統 app 能用，一般 app 看不到也叫不到）。 */
    const ew_wifi_ops *wifi;
    /* ---- 4G 的設定（net.cellular）：NULL＝這台沒有 4G，能力不出現（只有系統 app 能用）。 */
    const ew_cell_ops *cellular;
    /* ---- the microphone (audio.mic): NULL = none on this boot (a board whose hardware may be missing, like a module that does not answer, leaves it NULL): the capability does not appear in the local pool. Only used when the board declares the kind. */
    const ew_mic_ops *mic;
    /* ---- the speaker (audio.speaker): NULL = none on this boot: the capability does not appear in the local pool. Only used when the board declares the kind. */
    const ew_speaker_ops *speaker;
    /* ---- the camera (camera.still): NULL = none on this boot: the capability does not appear in the local pool. Only used when the board declares the kind. */
    const ew_camera_ops *camera;
    /* ---- the accelerometer (sense.motion): one reading of the three axes in milli-g (1000 = 1 g), 0 = ok, -1 = could not read. NULL = the board has no such chip (or it did not answer at boot): the
     * capability does not appear. Only used when the board declares the kind. The platform owns the chip's power: this is called from the ui task, one call per app request, never in a loop. */
    int (*motion)(void *ctx, int *x_mg, int *y_mg, int *z_mg);
    /* ---- Debug Mode (sys.debug): NULL = none on this boot: no mark, no USB control. */
    const ew_debug_ops *debug;
} ew_sysplat;

#define EW_KV_UNREADABLE (-2)
#define EW_KV_MAX 1024u

/* 每輪事件的指令數上限（約 2 秒；數字在 rt_core.h：真機量到 instr_per_s＝2,584,386，500 萬條） */
#define EW_SYS_DEFAULT_INSTR_LIMIT RT_DEFAULT_INSTR_LIMIT
#define EW_SYS_DEFAULT_HEAP_LIMIT (2u * 1024u * 1024u)       /* SPEC §4.1-5 */
#define EW_SYS_MAX_HEAP_LIMIT (4u * 1024u * 1024u)           /* 系統允許的最大值 */

typedef struct ew_system ew_system;

/* 建立。node 要先 node_init 過（本機能力表從它的板子描述來）。配不到記憶體回 NULL。 */
ew_system *ew_system_new(const ew_sysplat *plat, node *n);
/* 開機：開首頁。回 0；找不到首頁 app 回 -1。 */
int ew_system_start(ew_system *s);
void ew_system_free(ew_system *s);

/* ---- 投遞（輸入 task、net task 呼叫；不碰 Lua）。code 是 EW_KEY_*；kind 是契約 TouchKind 的 1 tap、2 down、3 move、4 up。 */
void ew_system_post_key(ew_system *s, int pkey, int code);
void ew_system_post_touch(ew_system *s, int kind, int x, int y);
/* 目前的按鍵對照表（實體鍵 → 語意）：板子層的畫面（例如關機畫面）印每顆鍵的用途就讀這一份，所以改了用途畫面跟著變。任何 task 都可以呼叫（經 plat.lock）。 */
void ew_system_keymap_get(ew_system *s, ew_keymap *out);
/* Hub 連線可以用了或沒了（node_platform.hub_link；net task 呼叫）：向 Hub 借來的能力會收到 lost（呼叫回 offline）；回來時前景 app 重新綁定、收到 found。
 * 「可以用」是 BorrowLink 連上、認證過、宣告被 Hub 接受之後，不是 TCP 連上而已。 */
void ew_system_hub_changed(ew_system *s, int connected);
/* Wi-Fi 狀態變了（Wi-Fi 事件的 task 呼叫；up＝已拿到 IP）。和 ew_system_hub_changed 一樣：旗標真的翻轉時，系統層（1）向前景 app 發 sys.status 的 changed 資料點
 * （{wifi, hub}，app 用 status:on("changed", fn) 訂閱），（2）把「小工具快照已過期」記下來，下一次回首頁的快照更新（pass）不受 20 秒間隔限制。沒有翻轉就什麼都不做。 */
void ew_system_wifi_changed(ew_system *s, int up);

/* 外部供電插上或拔掉了（平台自己的偵測邊緣時呼叫；ew_status.charging 就是那個判斷）：狀態列的充電線跟著畫上去或拿掉，只重畫狀態列那一塊，沒有變就不重畫（墨水屏）。任何 task 都可以呼叫。 */
void ew_system_charging_changed(ew_system *s);

/* 4G 或借來的網路連上／斷了（NET-1、NET-3 的平台呼叫；Wi-Fi 用 ew_system_wifi_changed）：下一次讀 ew_status 時 cellular／borrowed 有新值，系統層向前景 app 發 net.status 的 changed、狀態列的網路圖示跟著重畫。 */
void ew_system_link_changed(ew_system *s);

/* ---- node_core 的 hook（node_platform.on_publish／scene_gate／scene_stash 的 ctx 都給 ew_system 指標） */
void ew_system_on_publish(void *s, const char *cap_id, const char *data_name, const uint8_t *cbor, size_t len);
int ew_system_scene_gate(void *s, int origin);
void ew_system_scene_stash(void *s, const uint8_t *cbor, size_t len);

/* ---- 向 Hub 借能力（裝置上的 app 用別的節點與 Hub 的能力；remote.c）：node_platform.remote_next／remote_done／remote_data 的 ctx 給 ew_system 指標。
 * 規則都在 Hub（hub.bind 綁定、以 app 為單位的權限）；這裡只做：把 app 的呼叫與訂閱排好交給 node_core、把回覆與數據點在 ui task 交還 app、連不上 Hub 時回 offline。 */
int ew_system_remote_next(void *s, node_remote_req *out);
void ew_system_remote_done(void *s, uint32_t token, int ok, const uint8_t *result, size_t len, const char *error);
void ew_system_remote_data(void *s, uint64_t source, uint16_t topic, const uint8_t *cbor, size_t len);

/* ---- 前景是「遠端」（Hub 上的 app 借這塊螢幕）時，輸入照舊經 node_core 發給 Hub：node_platform.poll_key／poll_touch 從這裡取。
 * poll_key 回 1 並填 role（EW_ROLE_*，不含 HOME）與 code；沒有回 0。 */
int ew_system_poll_key(ew_system *s, int *role, int *code);
int ew_system_poll_touch(ew_system *s, int *kind, int *x, int *y);

/* ---- Standby = the lock screen (T8). The system layer is the only owner of the lock; the power loop only asks and only requests.
 * Two things lock the device: the idle timeout (the power policy calls ew_system_request_lock) and a short press of the power key (ew_system_power_click). The screen becomes the lock screen. Then the device accepts exactly two things:
 *   - the slider: a drag of the knob at the bottom of the lock screen to the right end (ew_swipe.c: the first point in the left part of the track, to a share of the track width, a minimum travel to the right, more horizontal than vertical; the numbers are the shell's slider).
 *     Anything else on the screen (a tap, a short drag, a drag elsewhere) is eaten and draws nothing;
 *   - the power key: a short press is ew_system_power_click; a long press shuts down (the power loop).
 * Every other key (every key of the shell) is dropped in ew_system_post_key, before it is queued: no event, no redraw. The key that unlocks is gone; the rule is in ew_system.c.
 * The unlock puts back whatever was in the foreground before the standby, including a remote app (`~remote`); the contact (or press) that unlocked is not sent to it.
 * ew_system_power_click: a short press of the power key. It is queued like every other input and means "lock" when the lock is off and "unlock, back to the previous page" when the lock is requested or on, judged
 * when it is handled (after everything queued before it), never from a snapshot the caller took. It always toggles: keep_awake and OTA do not veto it (they only keep the device from sleeping, power_policy.h rule 1).
 * ew_system_power_wake: the power key woke the CPU from light sleep (the board layer swallows that press's click): unlock if locked, never lock.
 * ew_system_request_lock: the idle timeout of the power policy; nothing happens when it is locked or already requested. All three are callable from any task (they only queue).
 * ew_system_lock_state: EW_LOCK_OFF, EW_LOCK_PENDING (requested, the lock screen is not drawn yet: do not sleep), EW_LOCK_ON (the lock screen is on the screen); *since_ms (may be NULL) = when this lock began
 * (meaningful for PENDING and ON; the now_ms time line of the platform). A boot that lands locked has it too (ew_boot_locked).
 * ew_system_timer_wake: the power loop woke the CPU at a minute boundary (or for a sync window): the ui task runs its step, and the step draws the minute of the lock screen (lockscreen.c; no Lua, no radio).
 * ew_system_lock_redraw: a sync window ended: the lock screen app is started again so its widgets and battery are drawn from the new data (invisible when nothing changed). A window that reached the Hub counts as a sync:
 * the time on the lock screen (last_sync of net.status) moves to now.
 * ew_system_lock_pause_clock: the lock screen shows --:-- instead of the time (paused = 1; a partial refresh, no app runs) or the time again (0). The power loop asks for it before a deep sleep, when the clock cannot tick.
 * ew_system_lock_clock_paused: whether it is paused now (the lock ending clears it: the system layer owns the state, the power loop only asks).
 * ew_system_busy: something the wakes asked for is not finished (the tick is not drawn, the redraw is not drawn) or input is queued: the power loop must not sleep yet.
 * ew_system_lock_ticks: the minute ticks of the lock screen since boot (the T0 count of the power record). */
enum { EW_LOCK_OFF = 0, EW_LOCK_PENDING = 1, EW_LOCK_ON = 2 };
void ew_system_request_lock(ew_system *s);
void ew_system_power_click(ew_system *s);
void ew_system_power_wake(ew_system *s);
int ew_system_lock_state(ew_system *s, uint32_t *since_ms);
void ew_system_lock_pause_clock(ew_system *s, int paused);
int ew_system_lock_clock_paused(ew_system *s);
void ew_system_timer_wake(ew_system *s);
void ew_system_lock_redraw(ew_system *s);
int ew_system_busy(ew_system *s);
/* When the last input was posted (now_ms; 0 = none since the boot): a finger, a key, or one that came over the debug line. "Is somebody using it" is asked with this and not with what the board's pins saw. Any task. */
uint32_t ew_system_input_ms(ew_system *s);
unsigned ew_system_lock_ticks(const ew_system *s);
/* 互動延遲（電源紀錄的 lat，契約 PowerRecord.lat）：take 取走自上一次成功回報以來的直方圖（沒送成功的下一次會連同新量的一起帶）；commit 在 woke 送出之後呼叫，歸零。任何 task 都可以呼叫。 */
void ew_system_latency_take(ew_system *s, node_lat_record *out);
void ew_system_latency_commit(ew_system *s);

/* ---- 小工具與通知（T8） */
/* Hub 經節點發來的呼叫：node_platform.ext_call 的 ctx 給 ew_system 指標。kind 認兩個：ui.widget（Hub 上的 app 發布首頁小工具）與 sys.install（Hub 推送安裝、更新、退回、移除 app；install.c）。 */
int ew_system_ext_call(void *s, const char *kind, const char *method, const uint8_t *args, size_t args_len, uint8_t *out, size_t out_cap, size_t *out_len);
/* 系統自己發一則通知（kind：decide／remind／info／update）。 */
void ew_system_notify_post(ew_system *s, const char *kind, const char *title, const char *detail);

/* ---- ui task */
/* 把某個 app 換成前景（只能從 ui task 呼叫）。 */
/* ---- Debug Mode (only in the build of a board that declares sys.debug)
 * ew_system_debug_changed: the platform opened, closed or widened Debug Mode (any task): the mark on the screen follows in the next step of the ui task.
 * ew_system_scene_drawn: node_platform.scene_drawn; puts the mark into every picture.
 * ew_system_scene_lift: node_platform.scene_lift; takes it off (up = 1) and puts it back (up = 0) for a read-back of the scene itself. */
void ew_system_debug_changed(ew_system *s);
void ew_system_scene_drawn(void *s, uint8_t *fb, int w, int h);
int ew_system_scene_lift(void *s, uint8_t *fb, int w, int h, int up);
/* The computer on the USB cable. One task owns the line (the transport) and calls these three; the calls themselves run in the ui task, except keys and touches, which go the way of the real ones at once (so HOME
 * works while an app is busy). While ew_debug_ops.state is not EW_DBG_USB everything that comes in is thrown away unread.
 *   usb_open: the line was opened; -1 = no memory for it (it is not open then). usb_rx: bytes that came in. usb_tx: the next line to send, whole (cap at least EW_UD_REPLY_LINE of ew_usbdbg.h); 0 = nothing now.
 *   usb_close: the transport stopped: the memory of the line goes. */
int ew_system_usb_open(ew_system *s);
void ew_system_usb_close(ew_system *s);
void ew_system_usb_rx(ew_system *s, const uint8_t *data, size_t n);
size_t ew_system_usb_tx(ew_system *s, char *line, size_t cap);

void ew_system_launch(ew_system *s, const char *id);
void ew_system_step(ew_system *s);
/* How many blobs the system layer holds and the bytes they reserve (sys.capture pictures, recordings; 0, 0 on a board without them): for tests and the log. */
void ew_system_blob_stats(ew_system *s, unsigned *count, uint32_t *bytes);

/* ui task 最久可以睡多久（毫秒）：有 app 的睡眠要到期、欠著的洗殘影到期（互動中延後的）、救援組合鍵的時間等等；沒有事回 -1（等 plat.wake）。 */
int ew_system_wait_ms(ew_system *s);

/* ---- 同步與保持清醒（net.status、sys.app） */
/* 一個同步窗口結束了（net.http 的排隊請求送完時系統層自己呼叫；電源迴圈的 T1 窗口結束走 ew_system_lock_redraw）：記下最後同步時間、向前景 app 發 net.status 的 synced。requests、failed 是這個窗口送了幾個請求、幾個失敗。任何 task 都可以呼叫。 */
void ew_system_sync_done(ew_system *s, int requests, int failed);
/* 前景 app 要求保持清醒（sys.app.keep_awake，還沒到期）：電源迴圈餵給 ew_power_input.keep_awake。任何 task 都可以呼叫。 */
int ew_system_keep_awake(ew_system *s);
/* 某個 app 被移除了（裝置的 SD／Hub 安裝移除它的時候呼叫）：它的 weave.store、App 設定與權限一起刪掉（App 的資料跟著 App 走）。要在 ui task 呼叫。 */
void ew_system_app_removed(ew_system *s, const char *app_id);

/* ---- 設定（prov_settings.c）
 * 系統設定只有幾個大選項，值是選項的編號；改了立刻生效並存起來。能力 sys.settings 是設定 app 用的入口，下面是韌體其他部分（電源迴圈等）讀值用的。 */
enum { EW_SYSSET_VOL = 0, EW_SYSSET_AFTERIMAGE, EW_SYSSET_STANDBY, EW_SYSSET_SYNC, EW_SYSSET_NOTIFY, EW_SYSSET_UPDATE, EW_SYSSET_LOCKSHOW, EW_SYSSET_QUICK, EW_SYSSET_COUNT };
/* 鎖定畫面顯示（EW_SYSSET_LOCKSHOW 的選項編號）：時鐘＝系統每分鐘重畫大時鐘（預設）；省電＝不畫時鐘、畫面不持續更新（只在同步窗口後重畫，見 lockscreen.c 與 power_policy 的待機睡眠計時）。 */
enum { EW_LOCKSHOW_CLOCK = 0, EW_LOCKSHOW_STATIC = 1, EW_LOCKSHOW_MODES = 2 };
/* 換頁反應（EW_SYSSET_QUICK 的選項編號）：快＝面板先開始刷、一停就收尾（預設）；原本＝照以前的先後（node_set_quick_start(n, 0)）。畫出來的東西一樣，差在按下去到畫面開始動的時間。 */
enum { EW_QUICK_ON = 0, EW_QUICK_OFF = 1, EW_QUICK_MODES = 2 };
/* 更新方式（EW_SYSSET_UPDATE 的選項編號）：自動＝條件允許就裝；先問我＝Hub 公告新版時只通知，使用者在裝置上按「現在更新」才收。 */
enum { EW_UPDATE_AUTO = 0, EW_UPDATE_ASK = 1 };
/* node_core 的 ota_ask 鉤子（網路 task 呼叫）：「先問我」而使用者還沒按（confirmed＝0）就回 1（node_core 回 ota_deferred、defer＝ask），並替這個版本發一則「有新版」通知（每個版本這次開機一次）；否則 0。電量不在這裡，是 ota_gate 的事。 */
int ew_system_ota_ask(ew_system *s, const char *version, uint32_t size, int confirmed);
/* 某項系統設定目前選的選項編號（任何 task 都可以呼叫：一個位元組）。 */
int ew_system_setting(const ew_system *s, int which);
/* 待機分鐘（設定頁的選項）：電源政策（power_policy）的 standby_min。 */
unsigned ew_system_standby_min(const ew_system *s);
/* 同步頻率（即時／每 15 分鐘／每小時）：EW_SYNC_*（power_policy.h），電源政策（power_policy）的 sync_mode；週期的數字只在政策裡（ew_power_sync_period_ms）。 */
int ew_system_sync_mode(const ew_system *s);
/* 鎖定畫面顯示（設定頁「顯示 › 鎖定畫面」）：EW_LOCKSHOW_*。鎖屏時鐘區塊與電源政策的待機睡眠計時讀它。 */
int ew_system_lockshow(const ew_system *s);
/* 殘影債門檻的比例（殘影清除 少／平衡／多＝200／100／50％）：開機與改設定時已經交給 node_core（node_set_ghost_scale），這裡只給測試與顯示用。 */
unsigned ew_system_ghost_scale_pct(const ew_system *s);

/* 裝置名稱（給板子層的畫面用）：節點的顯示名稱（cfg.name，Hub 上看到的那個）；沒有名稱時 shell 的 title_default。平台不寫死任何人的稱呼。指標活到 ew_system_free。 */
const char *ew_system_device_title(const ew_system *s);

/* ---- app 的儲存與安裝（appcat.c、install.c）
 * SD 卡插入或拔出、內建儲存的內容被改了（平台偵測到 SD 狀態變化時呼叫；任何 task）：下一輪 ew_system_step 重新掃描 app。前景的 app 不受影響（它的 def 內容沒變）；
 * 它沒了或變了就回首頁。 */
void ew_system_storage_changed(ew_system *s);

/* ---- 觀察（測試與關於頁用） */
/* 目錄裡第 i 個 app（依 order、id；內建與各儲存的都有，被蓋掉的不在）；沒有第 i 個回 0 */
typedef struct {
    const char *id;
    const char *version;
    const char *rev;
    int src;                      /* EW_SRC_* */
    int system;
    int hidden;
    int has_prev;
} ew_app_info;
int ew_system_app_info(const ew_system *s, unsigned i, ew_app_info *out);
enum { EW_FG_NONE = 0, EW_FG_APP = 1, EW_FG_REMOTE = 2 };
typedef struct {
    int fg_kind;
    const char *fg_id;            /* 前景 app 的 id（遠端＝"~remote"；沒有＝""）；有 overlay 時是被它蓋住的那個 app */
    const char *overlay_id;       /* the app that runs as the overlay now; "" = no overlay is open (also on a board that does not declare sys.overlay) */
    char notice[160];             /* 最近一次 app 停下來的說明（空＝沒有） */
    unsigned launches;
    unsigned failures;
    unsigned rt_limit_hits;
    int stash;                    /* 有遠端畫面存著 */
    unsigned full_refreshes;      /* 系統發起的整頁刷新次數（設定頁「清除殘影」） */
    unsigned rescues;             /* 救援組合鍵觸發的次數 */
    int hub;
    int standby;                  /* 目前在待機頁 */
    unsigned notify_unread;       /* 通知中心的未讀數 */
    unsigned widget_passes;       /* 小工具快照更新（pass）跑完幾輪 */
    int64_t last_sync;            /* net.status 的 last_sync（最後一次同步的 Unix 秒；0＝沒有） */
    int lock_clock_paused;        /* 鎖定畫面的時鐘暫停了（顯示 --:--） */
    unsigned lat_inputs;          /* 造成面板刷新的互動次數（log 的 lat 行；延遲的分佈走 ew_system_latency_take） */
    unsigned lat_partial, lat_full;   /* 其中局部與整頁的次數 */
    unsigned lat_full_in_use;     /* 整頁，但不是頁面自己需要的、也沒搭著大更新（forced_full／no_baseline／over_half／no_partial／piggyback 以外，也就是 why＝debt：小更新碰到債太高的格子）：使用中多出來的一次閃，越少越好 */
} ew_system_info;
void ew_system_info_get(const ew_system *s, ew_system_info *out);
/* 目前前景 app 的 runtime 統計（沒有前景 app 時全 0）。 */
void ew_system_rt_stats(const ew_system *s, rt_stats *out);

#ifdef __cplusplus
}
#endif
#endif
