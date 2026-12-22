/* ew_shell：系統層跑在哪一台裝置上的描述（"shell"）。系統層（firmware/ew_system 的 SDK 檔案）不認識任何一塊板子：實體鍵有哪幾顆、各是什麼用途、
 * 鎖定畫面的版面、電源政策的數字、救援組合鍵，全是這份資料，由裝置自己給（板子層在 ew_system_new 之前準備一份 const 的 ew_shell，經 ew_sysplat.shell 交進來）。
 *
 * 一件事一個主人：
 *   - 機制在系統層：按鍵路由（keyroute.c）、救援組合鍵的判斷（rescue.c）、鎖定畫面的時鐘區塊（lockscreen.c）、滑桿手勢（ew_swipe.c）、電源政策（power_policy.c）。
 *   - 數字在 shell：這台裝置有哪幾顆鍵、哪顆鍵屬於系統、救援鍵與秒數、時鐘區塊與滑桿的座標、電池與休眠的門檻、Wi-Fi 訊號好／普通／弱的門檻。
 * 換一台裝置只換這份資料，不改系統層的任何一個檔案。shell 的內容在 ew_system_new 之後不會變，指標要活到 ew_system_free。 */
#ifndef EW_SHELL_H
#define EW_SHELL_H

#include <stdint.h>

#include "ew_swipe.h"
#include "power_policy.h"
#include "wifi_level.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- 實體鍵 */

#define EW_KEYS_MAX 8        /* 系統層最多認得幾顆實體鍵（編號 0 到 nkeys-1；電源鍵不在其中，它只給電源政策，永遠到不了 app） */
#define EW_SK_KEYS 2         /* App 自訂軟鍵（sys.softkeys）的鍵數：契約的 press.key 是 2 和 3 */

/* 語意（app 看到的鍵）：HOME 屬於系統，沒有任何 app 綁得到；ASSISTANT（shell 指定的那顆鍵）也屬於系統：固定打開個人助理，不能改、app 也拿不到。 */
enum { EW_ROLE_NONE = -1, EW_ROLE_HOME = 0, EW_ROLE_PREV, EW_ROLE_NEXT, EW_ROLE_VOL_UP, EW_ROLE_VOL_DOWN, EW_ROLE_ASSISTANT, EW_ROLE_COUNT };

typedef struct {
    int nkeys;                          /* 板子層會回報幾顆實體鍵（編號 0 到 nkeys-1），最多 EW_KEYS_MAX */
    int8_t role_default[EW_KEYS_MAX];   /* 預設的對照表：每顆鍵的語意（EW_ROLE_*；nkeys 之後的項目不看） */
    int8_t role_vol_own[EW_KEYS_MAX];   /* 「音量鍵當自己的鍵」時的對照表（app 綁得到 VOL+／VOL-，不再翻頁） */
    int8_t home_pkey;                   /* 永遠屬於系統的 HOME 鍵（對照表改不了；click 回首頁、long 開通知中心；app 拿不到它的任何事件）；-1＝沒有 */
    const char *home_name;              /* 畫面上怎麼稱呼 HOME 鍵（給「按○○回到首頁」那種提示用） */
    int8_t assistant_pkey;              /* 固定是個人助理的鍵（對照表改不了；app 看不到）；-1＝沒有 */
    const char *assistant_app;          /* The app that owns that key (an app id, data of the device, never written in the system layer): a click opens it as an overlay (sys.overlay), a long press starts it in the foreground;
                                         * while that app is the overlay or the foreground app it gets every event of the key (sys.overlay `key`). NULL = the key opens nothing and no app gets it. */
    const char *assistant_long_mode;    /* The `mode` launch argument of a long press (sys.app.get: launch.mode); NULL = a long press starts the app without arguments. */
    int8_t overlay_close_pkey;          /* A key besides HOME that closes an open overlay (a click on it); -1 = none. The HOME key always closes it. */
    int8_t soft_pkey[EW_SK_KEYS];       /* 軟鍵 2、3 各是哪顆實體鍵（app 設了標籤、也訂閱了 press 才算被 app 自訂）；-1＝沒有 */
    int16_t soft_x[EW_SK_KEYS];         /* 軟鍵標籤的中心 x（正對著那顆實體鍵） */
    int8_t rescue_pkey;                 /* 救援組合鍵：開機後 rescue_window_ms 之內按下這顆鍵、連續按住 rescue_hold_ms 就切到救援映像；-1＝沒有救援組合鍵 */
    uint32_t rescue_window_ms;
    uint32_t rescue_hold_ms;
} ew_keys;

/* ---------------------------------------------------------------- 鎖定畫面 */

typedef struct {
    int16_t x, y;                       /* 文字區塊的左上角 */
    int16_t px;                         /* 字的大小（px） */
} ew_text_pos;

typedef struct {
    ew_text_pos date;                   /* 時鐘區塊的日期那一行 */
    ew_text_pos time;                   /* 時鐘區塊的時間 */
    ew_text_pos sync;                   /* 日期那一行右邊的「同步 hh:mm」：x 是右緣（靠右對齊），y 與字大小另給 */
    ew_slider slider;                   /* 解鎖的滑桿（待機 app 照同一組數字畫） */
} ew_lock_geom;

/* ---------------------------------------------------------------- the status bar (chrome.c) */

#define EW_CHROME_DEFAULT_BAR_H 38      /* the height of the status bar when the shell gives none */
#define EW_CHROME_DEFAULT_BAR_PX 16     /* the size of its text when the shell gives none */

typedef struct {
    int16_t bar_h;                      /* the height of the status bar with its 2 px rule; 0 = EW_CHROME_DEFAULT_BAR_H. The title row, the banner, the tap areas and the rectangle an app may draw in
                                         * (ui.chrome `rect`) all start below it, so an app that draws from `rect` needs no change. */
    int16_t bar_px;                     /* the size of the text in it; 0 = EW_CHROME_DEFAULT_BAR_PX. Give a size the device embeds (font_for_px takes the nearest font, the smaller one on a tie) whose
                                         * line fits: line height + 6 <= bar_h. */
} ew_chrome_geom;

/* ---------------------------------------------------------------- overlay (sys.overlay) */

#define EW_OVERLAY_DEFAULT_HEAP (512u * 1024u)    /* the Lua heap of an overlay when the shell gives none */
#define EW_OVERLAY_DEFAULT_ELEMENTS 32u           /* the elements an overlay may draw when the shell gives none */

typedef struct {
    uint32_t heap_limit;                /* the Lua heap of the overlay's own Lua state (bytes); 0 = EW_OVERLAY_DEFAULT_HEAP. Smaller than a normal app's, it lives next to the paused foreground app. */
    uint16_t max_elements;              /* the scene elements an overlay may draw, counted apart from the foreground scene's: the node takes this many more than the app-visible spec.max_elements
                                         * (the board profile's `system_elements`, capability-gating.md); 0 = EW_OVERLAY_DEFAULT_ELEMENTS; never more than the room the board gives (overlay.c) */
} ew_overlay_cfg;

/* ---------------------------------------------------------------- blobs (blob.c) and the microphone (audio_mic.c) */

#define EW_BLOB_DEFAULT_COUNT 4u                  /* the blobs that may exist at once when the shell gives none */
#define EW_BLOB_DEFAULT_BYTES (1024u * 1024u)     /* and their bytes together */
#define EW_MIC_DEFAULT_SECONDS 10u                /* the longest recording when the shell gives none */

typedef struct {
    uint16_t max_blobs;                 /* blobs (sys.capture pictures, recordings) that may exist at once, all apps together; 0 = EW_BLOB_DEFAULT_COUNT; at most EW_BLOBS_MAX (ew_sys_priv.h) */
    uint32_t max_bytes;                 /* the bytes of all blobs together (they live in PSRAM); 0 = EW_BLOB_DEFAULT_BYTES. A recording reserves its longest size when it starts. */
} ew_blob_cfg;

typedef struct {
    uint16_t max_seconds;               /* the longest recording of audio.mic (16 kHz, 16 bit, mono: 32,000 bytes a second); 0 = EW_MIC_DEFAULT_SECONDS. Only used when the board declares audio.mic. */
} ew_mic_cfg;

#define EW_SPEAKER_DEFAULT_VOLUME 70u            /* the volume a boot starts with when the shell gives none (the factory firmware's output_volume default) */

typedef struct {
    uint8_t volume;                     /* the volume a boot starts with, 1 to 100; 0 = EW_SPEAKER_DEFAULT_VOLUME. Only used when the board declares audio.speaker. */
} ew_speaker_cfg;

/* ---------------------------------------------------------------- 整份描述 */

typedef struct {
    ew_keys keys;
    ew_lock_geom lock;
    ew_chrome_geom chrome;              /* the status bar; all zero = the defaults */
    ew_power_profile power;
    ew_overlay_cfg overlay;             /* the overlay's limits; all zero = the defaults (only used when the board declares sys.overlay) */
    ew_blob_cfg blob;                   /* how many blobs and how many bytes of them at once; all zero = the defaults (only used when the board declares sys.capture or audio.mic) */
    ew_mic_cfg mic;                     /* the longest recording; zero = the default (only used when the board declares audio.mic) */
    ew_speaker_cfg speaker;             /* the volume a boot starts with; zero = the default (only used when the board declares audio.speaker) */
    ew_wifi_profile wifi;               /* 狀態列 Wi-Fi 圖示的訊號門檻（dBm）與遲滯（wifi_level.h）；全 0＝這台沒有給門檻，圖示一律是「好」 */
    uint8_t recent_apps;                /* how many apps the system remembers in RAM: the picture a launch shows at once and the place of an app (recent.c); 0 = none. A picture is a few KB. */
    const char *title_default;          /* 節點沒有顯示名稱時，ew_system_device_title 回這個 */
} ew_shell;

#ifdef __cplusplus
}
#endif

#endif
