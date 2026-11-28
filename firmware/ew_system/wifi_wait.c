#include "wifi_wait.h"

int ew_wifi_wait_verdict(const ew_wifi_view *v)
{
    if (v->got_ip) {
        return EW_WIFI_IP;                       /* an IP that is there wins, even when the window has just ended */
    }
    if (v->window_over) {
        return EW_WIFI_WINDOW_OVER;
    }
    if (v->known <= 0) {
        return EW_WIFI_NONE_IN_RANGE;            /* nothing is known: no scan will change that */
    }
    if (!v->scan_done) {
        return EW_WIFI_WAIT;                     /* the scan is what tells whether the networks are there: 2.4 s */
    }
    if (v->candidates <= 0) {
        return EW_WIFI_NONE_IN_RANGE;            /* scanned, and none of the known networks (hidden ones included) is a candidate */
    }
    if (v->attempting || v->untried > 0) {
        return EW_WIFI_WAIT;                     /* an attempt is running or another is left: a slow one is waited for */
    }
    return EW_WIFI_ALL_TRIED;
}

int ew_wifi_wait_step(const ew_wifi_view *v)
{
    if (v->associated) {
        return EW_WIFI_AT_IP;
    }
    if (v->seen) {
        return EW_WIFI_AT_JOIN;
    }
    return EW_WIFI_AT_SCAN;
}

int ew_wifi_attempt_verdict(const ew_wifi_attempt *a)
{
    if (a->got_ip || !a->associated || a->dhcp_sent_limit <= 0) {
        return EW_WIFI_ATTEMPT_ON;
    }
    return a->dhcp_sent >= a->dhcp_sent_limit ? EW_WIFI_ATTEMPT_NO_LEASE : EW_WIFI_ATTEMPT_ON;
}
