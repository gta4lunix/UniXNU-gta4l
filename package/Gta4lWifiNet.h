/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * The station interface between the radio (Gta4lWifiMpss.c) and the
 * system's network side (Gta4lWifiNet.cpp). Names and layouts follow the
 * UniXNU Ath12kWifi nw_abi.h boundary used by the Trogdor-ipadOS Coachz
 * port (BSD-2-Clause). Names, addresses and keys never appear in logs.
 */
#ifndef GTA4L_WIFI_NET_H
#define GTA4L_WIFI_NET_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
struct nw_bss_info {
    uint8_t bssid[6]; uint8_t ssid_len; uint8_t ssid[32];
    uint32_t freq_mhz; int8_t signal_dbm; uint16_t caps, beacon_int; uint32_t age_ms;
    uint16_t ie_len; uint8_t ie[768];   /* the information elements as the access point sent them */
};
enum { NW_STA_OFF, NW_STA_IDLE, NW_STA_SCANNING, NW_STA_AUTH, NW_STA_ASSOC, NW_STA_KEYS, NW_STA_UP };
enum { NW_RES_OK = 0, NW_RES_NOT_FOUND = 1, NW_RES_TIMEOUT = 2, NW_RES_REJECTED = 3, NW_RES_BAD_KEY = 4, NW_RES_UNSUPPORTED = 5, NW_RES_FAILED = 6 };
struct nw_wifi_status { uint32_t state; int32_t result; uint8_t bssid[6]; uint8_t ssid_len; uint8_t ssid[32]; uint32_t freq_mhz; int8_t signal_dbm; uint8_t mac[6]; };
struct nw_wifi_events {
    void (*scan_done)(void);
    void (*connect_done)(int result);   /* NW_RES_* */
    void (*link_lost)(int reason);
    void (*rx)(const uint8_t *eth, size_t len);   /* a frame for the host network stack: Ethernet header and payload */
};
void nw_wifi_set_events(const struct nw_wifi_events *ev);
int nw_wifi_scan(const uint8_t *ssid, size_t len);   /* every scan here is passive and sees all networks */
int nw_wifi_bss_count(void);
int nw_wifi_bss_get(int i, struct nw_bss_info *out);   /* 0 on success */
int nw_wifi_connect(const uint8_t *ssid, size_t len, const uint8_t *bssid, const char *pass, size_t plen);
void nw_wifi_disconnect(void);
void nw_wifi_power(int on);
int nw_wifi_tx(const uint8_t *eth, size_t len);   /* 0 queued */
void nw_wifi_status_get(struct nw_wifi_status *st);
int nw_wifi_control_bind_mpss(void);   /* Gta4lWifiMpss.c: bind control dispatch */
int gta4l_wifi_board_mac(uint8_t mac[6]);   /* Gta4lWifiNet.cpp */
void gta4l_wifi_net_start(const uint8_t mac[6]);   /* Gta4lWifiNet.cpp */
void gta4l_wifi_net_log(const char *line);   /* Gta4lWifiMpss.c log sink */
#ifdef __cplusplus
}
#endif
#endif
