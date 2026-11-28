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
 * The order of the networks to try is wifi_select.c's; the window's end is the platform's power rule. This file only says when the wait is over, and (ew_wifi_wait_step) how far the connection had got when it was not.
 *
 * How far it got is a claim about the network, and the claim is the connection cycle's, not the waiter's: the step is JOIN or IP (which a trial image's rollback counts as "the network was there and the image could not use it")
 * only when the cycle has seen the access point it tried (its scan listed it) or has been associated with one. An attempt at the remembered access point has no scan: it is a candidate (the wait need not look for
 * one), but nobody has seen it, so a window that ends in the middle of it says SCAN ("do not know whether it is there"), however long it ran. */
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
    int scan_done;       /* the cycle knows its candidates: the scan has its result, or could not be made (then every known network is a candidate), or the remembered access point is tried directly (no scan is needed to try it).
                          * It says "the wait need not look for a scan", NOT "the network is there": that is `seen` */
    int candidates;      /* the networks the order (ew_wifi_order) gave: the known ones the scan saw, the hidden ones, or every known one without a scan result; meaningful once scan_done */
    int untried;         /* candidates not yet tried (not counting the attempt that is running) */
    int attempting;      /* an attempt is running: the join was started and has neither an IP nor a failure yet */
    int seen;            /* this window's scan listed an access point the cycle then tried (a hidden network, a scan that could not be made and a direct attempt are not seen: nobody looked) */
    int associated;      /* an attempt of this window got as far as being associated with the access point (the radio's connected event), whether or not an IP followed */
} ew_wifi_view;

/* How far the connection got when there is no IP (the platform maps these to its failure steps). */
enum { EW_WIFI_AT_SCAN = 0, EW_WIFI_AT_JOIN, EW_WIFI_AT_IP };

int ew_wifi_wait_verdict(const ew_wifi_view *v);

/* Where a window that has no IP stopped, for the failure record: associated means it was waiting for an IP; else an access point the scan saw that would not take us is JOIN; else nobody has seen anything
 * to join (nothing in range, a scan not done, a direct attempt that was cut off before it was confirmed), SCAN. */
int ew_wifi_wait_step(const ew_wifi_view *v);

#ifdef __cplusplus
}
#endif
#endif
