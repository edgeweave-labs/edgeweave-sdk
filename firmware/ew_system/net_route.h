/* Which network a request goes out on: the order of the providers, in ONE place (portable, pure: no state, no clock).
 *
 * Wi-Fi first, then 4G (the cellular module of a device that has one), then the host's network borrowed over BorrowLink. The system layer uses the same
 * function twice: for what net.status reports (`link`: which of them is up now) and for where the next net.http request goes (which of them can carry it);
 * the platform never repeats the order, and an app never sees it. */
#ifndef EW_NET_ROUTE_H
#define EW_NET_ROUTE_H

#ifdef __cplusplus
extern "C" {
#endif

/* The result is one of ew_system.h's EW_LINK_*: EW_LINK_WIFI, EW_LINK_CELLULAR, EW_LINK_BORROW, or EW_LINK_NONE. Each argument is 0 or non-zero. */
int ew_net_pick(int wifi, int cellular, int borrow);

#ifdef __cplusplus
}
#endif
#endif
