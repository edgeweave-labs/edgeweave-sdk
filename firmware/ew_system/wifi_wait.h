/* What ends the wait for Wi-Fi in a sync window (portable, pure: no radio, no clock, no state).
 *
 * The wait ends with a fact, not with a number of seconds. A normal connection takes 5 to 6.6 s (scan, join, IP) and a fixed wait of 6 s sat on that edge: an access point that was slow by one second wasted the whole
 * window, and one that was not there at all was found out only after the full 6 s. The platform's connection cycle knows what it has done; it fills in the view below and asks for the verdict, as often as it likes
 * (nothing here depends on how long it has been):
 *   EW_WIFI_IP              the network gave an IP: go on to the Hub
 *   EW_WIFI_NONE_IN_RANGE   there is nothing to join: no known network at all, or the scan saw none of them. Known after the scan (about 2.4 s), so the next way in (Bluetooth) starts then
 *   EW_WIFI_ALL_TRIED       every candidate was tried and failed (the last attempt is over): the next way in starts; the reason is the platform's (wrong password, no IP, ...)
 *   EW_WIFI_WINDOW_OVER     the window's radio is over (stopped, or stopped and started again since the wait began): this round has no window left, it is not a failure of Wi-Fi
 *   EW_WIFI_WAIT            none of the above yet: a slow access point is waited for as long as the window is open
 * The order of the networks to try is wifi_select.c's; the window's end is the platform's power rule. This file only says when the wait is over. */
#ifndef EW_WIFI_WAIT_H
#define EW_WIFI_WAIT_H

#ifdef __cplusplus
extern "C" {
#endif

enum { EW_WIFI_WAIT = 0, EW_WIFI_IP, EW_WIFI_NONE_IN_RANGE, EW_WIFI_ALL_TRIED, EW_WIFI_WINDOW_OVER };

/* The facts of this window's connection cycle; every field is what the platform has seen so far (0 until it has). */
typedef struct {
    int got_ip;          /* the network gave an IP */
    int window_over;     /* the radio's window is over */
    int known;           /* known networks the platform has (0: nothing to join) */
    int scan_done;       /* the cycle's scan has its result, or could not be made (then every known network is a candidate) */
    int candidates;      /* the networks the order (ew_wifi_order) gave: the known ones the scan saw, the hidden ones, or every known one without a scan result; meaningful once scan_done */
    int untried;         /* candidates not yet tried (not counting the attempt that is running) */
    int attempting;      /* an attempt is running: the join was started and has neither an IP nor a failure yet */
} ew_wifi_view;

int ew_wifi_wait_verdict(const ew_wifi_view *v);

#ifdef __cplusplus
}
#endif
#endif
