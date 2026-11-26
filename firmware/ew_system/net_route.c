#include "net_route.h"

/* the values of EW_LINK_* (ew_system.h); this file stays free of the rest of the system layer so that it compiles alone */
enum { LINK_NONE = 0, LINK_WIFI, LINK_CELLULAR, LINK_BORROW };

int ew_net_pick(int wifi, int cellular, int borrow)
{
    if (wifi) {
        return LINK_WIFI;
    }
    if (cellular) {
        return LINK_CELLULAR;
    }
    return borrow ? LINK_BORROW : LINK_NONE;
}
