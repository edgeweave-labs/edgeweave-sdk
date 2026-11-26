#pragma once
/* The memory plan of the BLE carriage, as pure functions (no ESP-IDF, so the host tests run them): what NimBLE and its controller need, where it goes, and whether the heap has it.
 *
 * Why this exists (2026-11-27, Metalio v0.2.31): NimBLE's host takes its memory with bt_osi_mem_malloc, which ends in assert(mem != NULL). With CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_INTERNAL every
 * pool (mbufs, ACL and event buffers, the host's tables) comes out of the internal RAM, and when the heap was short the first allocation that failed (ble_gatts_start) aborted the whole
 * device, the Wi-Fi, the screen and the Hub session with it. An assert cannot be caught, so the only way to fail cleanly is to know the need before the stack starts and refuse when the heap does not have it.
 *
 * Numbers. The host's pools are computed from the build's own NimBLE options (the caller passes them), so a change of a pool size moves the plan with it. Three numbers are estimates that
 * nobody has measured on a board yet (each says so): the controller's heap, NimBLE's own small internal objects and the room that must stay free for everybody else. The first on-device
 * run reports the real figures (ew_ble_mem_report) and these constants are then replaced by the measured ones. */
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EW_BLE_MBUF_OVERHEAD 24u        /* an os_mbuf header (with its packet header for the first mbuf of a chain) in front of every pool block */
#define EW_BLE_BLOCK_OVERHEAD 8u        /* os_mempool bookkeeping per block */
#define EW_BLE_HOST_TABLES 8192u        /* the host's own tables with one connection, three bonds, 64 prepared writes and the one GATT service (estimate) */
#define EW_BLE_CTRL_INTERNAL 32768u     /* the controller's heap in internal DMA-capable RAM (estimate: nothing measured; BT_CTRL_BLE_MAX_ACT costs 828 bytes each, the rest is the blob's) */
#define EW_BLE_NPL_INTERNAL 4096u       /* NimBLE's events, mutexes, semaphores and callouts: always internal, whatever the allocation mode (estimate) */
#define EW_BLE_KEEP_INTERNAL 16384u     /* internal RAM that must stay free after the start for the Wi-Fi, lwIP and the tasks that run while BLE is on (default of ew_ble_cfg.keep_internal) */
#define EW_BLE_EXTERNAL_MARGIN 65536u   /* PSRAM kept free on top of the host's pools */

typedef struct {
    unsigned msys1_count, msys1_size;        /* CONFIG_BT_NIMBLE_MSYS_1_BLOCK_COUNT, _SIZE */
    unsigned msys2_count, msys2_size;        /* CONFIG_BT_NIMBLE_MSYS_2_BLOCK_COUNT, _SIZE */
    unsigned acl_count, acl_size;            /* CONFIG_BT_NIMBLE_TRANSPORT_ACL_FROM_LL_COUNT, _ACL_SIZE */
    unsigned evt_count, evt_size;            /* CONFIG_BT_NIMBLE_TRANSPORT_EVT_COUNT, _EVT_SIZE */
    unsigned evt_discard_count;              /* CONFIG_BT_NIMBLE_TRANSPORT_EVT_DISCARD_COUNT (same block size as an event) */
} ew_ble_pools;

typedef struct {
    size_t host;                 /* the host's memory (pools and tables), wherever the allocation mode puts it */
    size_t need_internal;        /* internal RAM that must be free before the stack starts */
    size_t need_external;        /* PSRAM that must be free before the stack starts */
} ew_ble_need;

static inline size_t ew_ble_host_bytes(const ew_ble_pools *p)
{
    const size_t blk = EW_BLE_BLOCK_OVERHEAD;
    return (size_t)p->msys1_count * (p->msys1_size + EW_BLE_MBUF_OVERHEAD + blk) + (size_t)p->msys2_count * (p->msys2_size + EW_BLE_MBUF_OVERHEAD + blk) +
           (size_t)p->acl_count * (p->acl_size + EW_BLE_MBUF_OVERHEAD + blk) + ((size_t)p->evt_count + p->evt_discard_count) * (p->evt_size + blk) + EW_BLE_HOST_TABLES;
}

/* host_external: the host's memory is allocated from PSRAM (CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL); keep_internal 0 = EW_BLE_KEEP_INTERNAL. The controller and NimBLE's small objects are always internal. */
static inline ew_ble_need ew_ble_need_calc(const ew_ble_pools *p, int host_external, size_t keep_internal)
{
    ew_ble_need n;

    n.host = ew_ble_host_bytes(p);
    n.need_internal = EW_BLE_CTRL_INTERNAL + EW_BLE_NPL_INTERNAL + (keep_internal != 0u ? keep_internal : EW_BLE_KEEP_INTERNAL) + (host_external ? 0u : n.host);
    n.need_external = host_external ? n.host + EW_BLE_EXTERNAL_MARGIN : 0u;
    return n;
}

/* 1 = the heap has it. */
static inline int ew_ble_need_met(const ew_ble_need *n, size_t free_internal, size_t free_external)
{
    return free_internal >= n->need_internal && free_external >= n->need_external;
}

#ifdef __cplusplus
}
#endif
