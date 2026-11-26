/* net.http 的請求與回覆（系統層與提供者共用：Wi-Fi 的 plat.http、借網路的 borrow_net.c 收同一個 ew_http_req、填同一個 ew_http_resp）。 */
#ifndef EW_HTTP_H
#define EW_HTTP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* net.http 的一個請求（系統層檢查過、排進同步窗口之後才交給平台；字串都以 \0 結尾） */
#define EW_HTTP_HEADERS_MAX 1024u
#define EW_HTTP_BODY_MAX 8192u
#define EW_HTTP_RESP_DEFAULT 8192u
#define EW_HTTP_RESP_MAX 32768u
#define EW_HTTP_TIMEOUT_DEFAULT_S 10u
#define EW_HTTP_TIMEOUT_MAX_S 30u
typedef struct {
    const char *method;           /* GET、POST、PUT、PATCH、DELETE、HEAD */
    const char *url;              /* http:// 或 https:// */
    const char *headers;          /* 一行一個 "Name: value"（換行分隔）；可為 ""  */
    const uint8_t *body;          /* 可為 NULL */
    size_t body_len;
    uint32_t timeout_ms;          /* 整個請求最多這麼久 */
    size_t max_bytes;             /* 回覆內容最多收這麼多（body_buf 的容量）；超過的丟掉並標 truncated */
    volatile const int *cancel;   /* 變成非 0＝使用者按了 HOME，盡快放棄（回 "cancelled"） */
    const char *app;              /* 提出請求的 app 的 id（系統層填；借網路時 Hub 以 app 為單位判斷權限，Wi-Fi 的提供者用不到） */
} ew_http_req;
typedef struct {
    int status;                   /* HTTP 狀態碼 */
    size_t body_len;
    int truncated;
    char headers[512];            /* Content-Type、Content-Length、ETag、Last-Modified，一行一個 */
    char err[48];                 /* 失敗時（回 -1）：以代碼開頭，例如 "timeout: no answer in 10 s"（代碼：offline、timeout、dns、tls、too_large、cancelled、busy） */
} ew_http_resp;

#ifdef __cplusplus
}
#endif
#endif
