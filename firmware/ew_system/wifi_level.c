#include <stddef.h>

#include "wifi_level.h"

int ew_wifi_level_next(const ew_wifi_profile *p, int prev, int rssi_dbm)
{
    int level;

    if (p == NULL || p->good_dbm == 0 || p->fair_dbm == 0 || rssi_dbm == 0) {
        return EW_WIFI_LEVEL_GOOD;
    }
    if (prev < EW_WIFI_LEVEL_WEAK || prev > EW_WIFI_LEVEL_GOOD) {                       /* first answer of a connection: the plain thresholds */
        return rssi_dbm >= p->good_dbm ? EW_WIFI_LEVEL_GOOD : (rssi_dbm >= p->fair_dbm ? EW_WIFI_LEVEL_FAIR : EW_WIFI_LEVEL_WEAK);
    }
    level = prev;
    while (level < EW_WIFI_LEVEL_GOOD && rssi_dbm >= (level == EW_WIFI_LEVEL_WEAK ? p->fair_dbm : p->good_dbm) + p->hyst_db) {
        ++level;
    }
    while (level > EW_WIFI_LEVEL_WEAK && rssi_dbm < (level == EW_WIFI_LEVEL_GOOD ? p->good_dbm : p->fair_dbm) - p->hyst_db) {
        --level;
    }
    return level;
}

int ew_wifi_icon(int link_wifi, int link_borrow, int asleep, int level)
{
    if (link_wifi) {
        return level == EW_WIFI_LEVEL_WEAK ? EW_WIFI_ICON_WEAK : (level == EW_WIFI_LEVEL_FAIR ? EW_WIFI_ICON_FAIR : EW_WIFI_ICON_GOOD);
    }
    if (link_borrow) {
        return EW_WIFI_ICON_BORROW;
    }
    return asleep ? EW_WIFI_ICON_SLEEP : EW_WIFI_ICON_NONE;
}
