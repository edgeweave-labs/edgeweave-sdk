/* The status bar's Wi-Fi mark: which of the five pictures to draw (portable, pure: no clock, no radio, no state of its own; the caller keeps the one previous level).
 *
 * One owner per thing. The platform owns the facts (is there an IP, the signal strength in dBm, is the radio off on purpose); prov_net.c owns the system layer's copy of them (ew_net_*);
 * this file owns only the two rules that turn them into a picture: the signal level with a hysteresis, and the picture itself. The thresholds are the shell's (ew_shell.h, `wifi`): the SDK knows
 * no board number. The six pictures are one definition, runtime/icons/wifi.art.
 *
 * Signal level: GOOD, FAIR or WEAK from the strength. A level changes only after the strength crossed the threshold by `hyst_db` (going up: at least threshold + hyst; going down: below threshold - hyst),
 * so a strength that jitters around a threshold keeps its level and the bar is not redrawn. Without a strength (0: this platform cannot measure it) or without thresholds (a shell that gives none) the level is
 * always GOOD. A level of NONE as the previous one means "no earlier answer" (a new connection): the first answer then uses the plain thresholds. */
#ifndef EW_WIFI_LEVEL_H
#define EW_WIFI_LEVEL_H

#ifdef __cplusplus
extern "C" {
#endif

/* The shell's numbers (dBm are negative): GOOD at good_dbm or stronger, FAIR at fair_dbm or stronger, WEAK below. All 0 = the shell gives none (the mark is always GOOD). */
typedef struct {
    int good_dbm;
    int fair_dbm;
    int hyst_db;
} ew_wifi_profile;

enum { EW_WIFI_LEVEL_NONE = 0, EW_WIFI_LEVEL_WEAK, EW_WIFI_LEVEL_FAIR, EW_WIFI_LEVEL_GOOD };

/* The pictures, in the order of the states in runtime/icons/wifi.art. */
enum { EW_WIFI_ICON_GOOD = 0, EW_WIFI_ICON_FAIR, EW_WIFI_ICON_WEAK, EW_WIFI_ICON_NONE, EW_WIFI_ICON_SLEEP, EW_WIFI_ICON_BORROW, EW_WIFI_ICON_COUNT };

/* The level after a new strength reading. prev is the level it had (EW_WIFI_LEVEL_NONE = none yet); rssi_dbm 0 = not measurable. */
int ew_wifi_level_next(const ew_wifi_profile *p, int prev, int rssi_dbm);

/* The picture for the network state. link_wifi: Wi-Fi has an IP (its level applies, and it beats every other link); link_borrow: the network is the host's (BORROW: the arrow);
 * neither: no network, and asleep decides between SLEEP (the radio is off on purpose, the next sync window connects by itself) and NONE (it should be connected and is not).
 * A cellular link is not a picture of this mark (the status bar writes `4G`), so it is not a parameter. */
int ew_wifi_icon(int link_wifi, int link_borrow, int asleep, int level);

#ifdef __cplusplus
}
#endif
#endif
