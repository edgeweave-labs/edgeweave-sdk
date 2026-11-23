/* ew_font 的壞檔測試驅動：讀一個 .ewf，對它的每一種截斷長度與一批位元組翻轉，呼叫 ew_font_open；通過的再查字、斷行、點陣化。
 * 每一份輸入都複製到「緊貼 PROT_NONE 保護頁」的位置（前後各一次），輸出緩衝也一樣：只要多讀或多寫一個位元組就會 SIGSEGV
 * （不依賴 ASan；有 ASan 的機器上測試也會另外用 -fsanitize 編一次）。跑完印 OK。 */
#include <stdio.h>
#include <sys/mman.h>
#include <stdlib.h>
#include <string.h>

#include "ew_font.h"

#define PAGE 4096u

/* 配 n 個位元組，放在兩個保護頁的其中一側（tail＝1：緊貼後面的保護頁；0：緊貼前面的）。 */
static uint8_t *guarded(size_t n, int tail, void **base, size_t *total)
{
    const size_t body = ((n + PAGE - 1) / PAGE + 1) * PAGE;
    *total = body + 2 * PAGE;
    uint8_t *m = mmap(NULL, *total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) {
        exit(3);
    }
    mprotect(m, PAGE, PROT_NONE);
    mprotect(m + PAGE + body, PAGE, PROT_NONE);
    *base = m;
    return tail ? m + PAGE + body - n : m + PAGE;
}

static unsigned long exercise_in(const uint8_t *d, size_t n, uint8_t *bits, size_t bits_cap)
{
    ew_font f;
    ew_glyph g;
    int w, h, miss;
    static const char text[] = "電子紙 abc 中文\n第二行 \xe9\x9b \xff end";
    unsigned long opened = 0;
    if (ew_font_open(&f, d, n) != EW_FONT_OK) {
        return 0;
    }
    opened = 1;
    ew_font_find(&f, 0x96FB, &g);
    ew_font_find(&f, 'A', &g);
    ew_text_render(&f, text, sizeof(text) - 1, 120, bits, bits_cap, &w, &h, &miss);
    ew_text_render(&f, text, sizeof(text) - 1, 120, bits, bits_cap < 3 ? bits_cap : 3, &w, &h, &miss);
    return opened;
}

/* 一份輸入：前後各一次；輸出緩衝固定 600 bytes、緊貼保護頁。 */
static unsigned long exercise(const uint8_t *src, size_t n)
{
    unsigned long opened = 0;
    for (int tail = 0; tail < 2; tail++) {
        void *base, *obase;
        size_t total, ototal;
        uint8_t *d = guarded(n, tail, &base, &total);
        uint8_t *bits = guarded(600, 1, &obase, &ototal);
        memcpy(d, src, n);
        opened += exercise_in(d, n, bits, 600);
        munmap(base, total);
        munmap(obase, ototal);
    }
    return opened;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        return 2;
    }
    FILE *fp = fopen(argv[1], "rb");
    if (fp == NULL) {
        return 2;
    }
    fseek(fp, 0, SEEK_END);
    const size_t n = (size_t)ftell(fp);
    fseek(fp, 0, SEEK_SET);
    uint8_t *buf = malloc(n);
    if (buf == NULL || fread(buf, 1, n, fp) != n) {
        return 2;
    }
    fclose(fp);
    unsigned long opened = 0;
    for (size_t len = 0; len <= n && len < 400; len++) {          /* 每個短長度各配一塊剛好大小的堆積（越界立刻被 ASan 抓） */
        opened += exercise(buf, len);
    }
    for (size_t len = n - 40; len < n; len++) {                    /* 尾端截斷 */
        opened += exercise(buf, len);
    }
    srand(7);
    for (int i = 0; i < 1500; i++) {                                /* 隨機翻轉幾個位元組（偏重檔頭與字表前段） */
        uint8_t *c = malloc(n);
        memcpy(c, buf, n);
        for (int k = 0; k < 1 + (i % 4); k++) {
            const size_t pos = (i % 2) ? (size_t)rand() % (n < 200 ? n : 200) : (size_t)rand() % n;
            c[pos] ^= (uint8_t)(1u << (rand() % 8));
        }
        opened += exercise(c, n);
        free(c);
    }
    printf("OK opened=%lu\n", opened);
    free(buf);
    return 0;
}
