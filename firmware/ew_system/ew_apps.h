/* app 與契約目錄的資料型別。可攜 C：沒有任何平台標頭。
 *
 * 一個 app 是一份「清單」（app.cbor，runtime/app_manifest.py 寫的）加它的檔案。清單有三個來源，用同一支解析器（appcat.c）讀成 ew_app_def，之後走同一條啟動路徑：
 *   - 內建（EW_SRC_BUILTIN）：runtime/embed_apps.py 從 firmware/sysapps/ 與 contract/capabilities.toml 產生 sysapps_table.c，編進韌體映像（ew_builtin_apps），
 *     跟著韌體 OTA 一起更新、一起回滾；
 *   - SD 卡（EW_SRC_SD）與內建儲存（EW_SRC_INTERNAL）：<根>/apps/<id>/app.cbor，檔案在同一個資料夾（ew_fs，見 ew_system.h）。
 * 同名的 app 只有一個贏：外部的版本比內建的新才蓋過內建；SD 與內建儲存都有時版本新的贏、一樣新就 SD。 */
#ifndef EW_APPS_H
#define EW_APPS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *path;            /* app 目錄裡的相對路徑，例如 "main.lua"、"ui/keys.lua" */
    const uint8_t *data;
    size_t len;
} ew_app_file;

typedef struct {
    const char *name;            /* weave.need(name) 的名字 */
    const char *kind;            /* 能力種類 */
    uint8_t all;                 /* 1＝count "all"，0＝"one" */
    uint8_t optional;
    const uint8_t *where;        /* 規格條件（CBOR map；欄位 → 值，值是 map 時支援 min／max／has）；NULL＝沒有條件 */
    size_t where_len;
} ew_app_need;

/* app.toml 的 [settings.<鍵>] 宣告（規則在 hub/settingsdecl.py，這裡是它的 C 版本；兩邊用 tests/data/settings_vectors.json 比對） */
enum { EW_SET_CHOICE = 0, EW_SET_TOGGLE = 1, EW_SET_NUMBER = 2, EW_SET_TEXT = 3 };
typedef struct {
    const char *key;
    const char *label;
    const char *unit;            /* number 的單位（沒有＝""） */
    uint8_t kind;                /* EW_SET_* */
    uint8_t nopts;               /* choice 的選項數 */
    uint8_t max_len;             /* text 的字數上限 */
    const char *const *opts;     /* choice 的選項 */
    int32_t def_i;               /* choice：預設選項的編號；toggle：0 或 1；number：預設值 */
    int32_t min_i, max_i, step_i;   /* number */
    const char *def_s;           /* text 的預設值 */
} ew_setting_decl;

typedef struct {
    const char *id;
    const char *name;            /* 顯示名稱（繁體中文） */
    const char *mark;            /* 圖示上的一個字（UTF-8） */
    int order;                   /* 清單順序，小的在前 */
    int system;                  /* 1＝內建的系統 app */
    int hidden;                  /* 1＝不列在 sys.apps.list（首頁本身） */
    uint32_t heap_limit;         /* Lua heap 上限（位元組）；0＝系統預設 */
    const uint8_t *settings;     /* init 訊息的 settings（CBOR map） */
    size_t settings_len;
    const ew_app_need *needs;
    unsigned nneeds;
    const ew_app_file *files;
    unsigned nfiles;
    uint8_t widget_sizes;        /* app.toml 的 [widget] sizes：EW_WSIZE_* 的位元組合；0＝沒有小工具 */
    uint8_t widget_pass;         /* [widget] pass：系統可以讓它安靜地跑一下（開首頁之前，或首頁在畫面上的時候），只發布快照不畫整頁（widget_pass.c） */
    const ew_setting_decl *decls;   /* 宣告式設定（設定頁依它畫）；值的預設在 settings 裡 */
    unsigned ndecls;
    uint8_t chrome;              /* app.toml 的 [ui] chrome：EW_CHROME_*（狀態列與標題列的預設，ui.chrome.set 可以在執行中改） */
    uint32_t refresh_min_s;      /* app.toml 的 [refresh] min_seconds（0＝沒宣告）：只記下，排程（PWR-4）之後才用 */
    uint32_t refresh_max_s;      /* [refresh] max_seconds（0＝沒宣告） */
    const uint8_t *icon;         /* app.toml 的 icon 轉成的 48×48、1 bit 點陣（288 位元組：每列 6 位元組、最高位元在左、1＝黑；直接就是 mask 元素的 bits）；NULL＝沒有，系統畫預設圖示 */
    uint16_t icon_len;
    const char *version;         /* app.toml 的 version（給人看的版本，"" ＝沒寫）；比新舊用它 */
    const char *rev;             /* 安裝來源的版本識別（例如 commit）；"" ＝內建或手動複製的 */
    uint8_t src;                 /* EW_SRC_* ：這個 app 從哪裡來 */
    uint8_t has_prev;            /* 有上一版可以退回（<id>.prev 在同一個儲存） */
} ew_app_def;

/* app 的來源（ew_app_def.src）；SD 與內建儲存的編號是 EW_SRC_SD、EW_SRC_INTERNAL ＝ ew_fs 的索引 + 1 */
#define EW_SRC_BUILTIN 0
#define EW_SRC_SD 1
#define EW_SRC_INTERNAL 2

/* 內嵌的 app：清單（app.cbor 的位元組）與它的檔案（只有 .lua；內嵌檔跟著映像，不用讀儲存） */
typedef struct {
    const uint8_t *manifest;
    size_t manifest_len;
    const ew_app_file *files;
    unsigned nfiles;
} ew_app_pkg;

/* app 的外框（ui.chrome）：狀態列與標題列由系統畫 */
#define EW_CHROME_FULL 0u        /* 狀態列＋app 標題列 */
#define EW_CHROME_BARE 1u        /* 只有狀態列 */
#define EW_CHROME_FULLSCREEN 2u  /* 都不畫 */

#define EW_WSIZE_SMALL 1u        /* 半寬 214×120 */
#define EW_WSIZE_WIDE 2u         /* 整排 440 寬 */

/* 契約目錄：數據點名稱與方法的參數名稱（照契約檔的順序；init 訊息要給 weave.lua） */
typedef struct {
    const char *name;
    const char *const *args;
    unsigned nargs;
} ew_method_def;

typedef struct {
    const char *kind;
    const char *const *data;
    unsigned ndata;
    const ew_method_def *methods;
    unsigned nmethods;
    const char *permission;      /* 契約的 permission（read／control／capture／network） */
    uint8_t local;               /* 契約的 local：只有裝置的系統層提供（或系統層能自己提供）的種類：本機有就不用問 Hub */
} ew_kind_def;

extern const ew_kind_def ew_catalog[];
extern const unsigned ew_catalog_count;
/* 契約裡型別是 bytes 的欄位名稱（其餘欄位的 Lua 字串送進節點前要轉成 text） */
extern const char *const ew_bytes_fields[];
extern const unsigned ew_bytes_fields_count;
extern const ew_app_pkg ew_builtin_apps[];
extern const unsigned ew_builtin_apps_count;

#ifdef __cplusplus
}
#endif
#endif
