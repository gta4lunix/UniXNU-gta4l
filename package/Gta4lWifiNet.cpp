// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from UniXNU-sheng package/WifiNet.cpp and Trogdor-ipadOS
// CoachzWifiNet.cpp (BSD-2-Clause). The network side: the Ethernet interface
// the system routes through, the registry entries by which the wireless daemon
// and the network configuration find a wireless interface, and the Apple80211
// requests (ioctls on that interface) the daemon uses to scan, join and read
// state. Nothing here talks to the radio: it calls the module's station
// interface (Gta4lWifiNet.h). Names of networks, addresses and keys are never
// logged here.
//
// The registry classes derive from the original IONetworkingFamily (prelinked
// in 21H461 and 22H390; its own IONetworkStack personality is removed before
// IOBSD): OriginalIONetworkingABI.h and the profile's network-original*.S
// bindings, written by scripts/record-gta4l-network-bindings.py. The interface
// is not made by the family and its ifnet is this file's own.
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/OSAtomic.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSerialize.h>
#include <sys/kern_event.h>
#include <sys/kern_control.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_media.h>
#include <net/if_ether.h>
#include <net/kpi_interface.h>
extern "C" {
#include <net/bpf.h>
}
#include <net/if_types.h>
#include <netinet/in.h>
#include <sys/kpi_mbuf.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <sys/systm.h>
#include <stdarg.h>
#include <mach/kmod.h>
#include "Gta4lWifiNet.h"
#include "Gta4lWifiControl.h"
#include "OriginalIONetworkingABI.h"

extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void gta4l_wifi_net_static_init(void) __asm__("__GLOBAL__sub_I_Gta4lWifiNet.cpp");

#define SIOCSA80211 0x802869c8UL   // _IOW('i', 200, struct apple80211req)
#define SIOCGA80211 0xc02869c9UL   // _IOWR('i', 201, struct apple80211req)

// (the header declares it without C linkage; the symbol is the C one)
extern "C" int gta4l_kev_post(struct kev_msg *) __asm__("_kev_post_msg");

namespace {

struct apple80211req {
  char req_if_name[16];
  int32_t req_type;
  int32_t req_val;
  uint32_t req_len;
  user_addr_t req_data __attribute__((aligned(8)));
};

// request types
enum {
  kSsid = 1, kAuthType = 2, kCipherKey = 3, kChannel = 4, kPowerSave = 5, kTxPower = 7, kRate = 8, kBssid = 9, kScanReq = 10, kScanResult = 11,
  kCardCaps = 12, kState = 13, kPhyMode = 14, kOpMode = 15, kRssi = 16, kNoise = 17, kPower = 19, kAssociate = 20, kAssociateResult = 21,
  kDisassociate = 22, kSupportedChannels = 27, kLocale = 28, kDeauth = 29, kDriverVersion = 43, kHardwareVersion = 44, kCountryCode = 51,
  kRadioInfo = 54, kScanReqMultiple = 86, kScanCacheClear = 90, kCurrentNetwork = 103, kRssiBounds = 106, kChannelsInfo = 207, kHwSupportedChannels = 254,
};
// events
enum { kEvPowerChanged = 1, kEvSsidChanged = 2, kEvBssidChanged = 3, kEvLinkChanged = 4, kEvAssocDone = 9, kEvScanDone = 10, kEvRssiChanged = 39 /* the link quality report */ };
// results of an association, as the framework numbers them
enum { kAssocOk = 1, kAssocFailed = 2, kAssocTimeout = 9, kAssocBadKey = 21 };

struct channel { uint32_t version, channel, flags; };
struct channels_list { uint32_t version, count; channel list[401]; uint32_t unused; };           // 4824 bytes
struct scan_result {                                                                              // 1164 bytes
  uint32_t version; channel ch; uint16_t noise_known; int16_t noise, snr, rssi; uint16_t beacon_interval, capability; uint8_t bssid[6];
  uint8_t rate_count, unused0; uint32_t rates[15]; uint8_t ssid_length, ssid[32], unused1[3]; uint32_t age_ms; uint8_t flags, unused2;
  uint16_t elements_length; uint8_t elements[1024];
};
struct assoc_parameters {
  uint32_t ssid_length; uint8_t ssid[32]; uint8_t bssid[6], unused[2];
  uint32_t key_version, key_length, key_cipher; uint16_t key_flags, key_index; uint8_t key[64];
};
struct assoc_request {                                                                            // legacy: 592 bytes
  uint32_t version; uint16_t mode, auth_lower, auth_upper, unused;
  assoc_parameters network; uint8_t rest[0x250 - 0x88];
};
// 24A446 IO80211 __performAssociation uses 32-bit authentication fields. The network
// prefix moves by four bytes; the trailing fields also grow. Both requests use version 1.
struct assoc_request27 {                                                                          // 656 bytes
  uint32_t version; uint16_t mode, unused; uint32_t auth_lower, auth_upper;
  assoc_parameters network; uint8_t rest[0x290 - 0x8c];
};
struct link_event { uint8_t down, unused0[3]; int32_t rssi; uint16_t snr, noise; uint8_t unused1[4]; uint8_t involuntary, unused2[3]; uint32_t reason, subreason; uint8_t unused3[4]; };
static_assert(sizeof(scan_result) == 1164 && __builtin_offsetof(scan_result, ssid_length) == 0x60 && __builtin_offsetof(scan_result, age_ms) == 0x84 &&
              __builtin_offsetof(scan_result, elements) == 0x8c, "scan result layout");
static_assert(sizeof(assoc_parameters) == 0x7c && __builtin_offsetof(assoc_parameters, key) == 0x3c &&
              __builtin_offsetof(assoc_parameters, key_length) == 0x30 &&
              __builtin_offsetof(assoc_parameters, key_cipher) == 0x34, "association network prefix");
static_assert(sizeof(assoc_request) == 592 && __builtin_offsetof(assoc_request, network) == 0x0c, "legacy association layout");
static_assert(sizeof(assoc_request27) == 656 && __builtin_offsetof(assoc_request27, network) == 0x10, "24A446 association layout");
static_assert(sizeof(channels_list) == 4824, "channel list layout");
static_assert(sizeof(link_event) == 32, "link event layout");

ifnet_t gIf;
uint8_t gMac[6];
lck_grp_t *gGrp;
lck_mtx_t *gLock;
bool gPower = true;
bool gLinkSuppressed;   // hide the old station snapshot while an explicit disconnect drains
bool gKeyed;   // the last join used a passphrase
uint32_t gRxFrames, gRxErrors; int gRxLastError;
uint32_t gRxNoBuffer, gRxChains, gRxLongest;   // frames dropped for want of a buffer, frames that took a chain, the longest frame
int gAssocResult = kAssocOk;
unsigned gScanCursor, gScanning;
uint32_t gLogged[256 / 32];

void log(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void log(int level, const char *fmt, ...) {
  char line[160]; va_list ap; va_start(ap, fmt); vsnprintf(line, sizeof line, fmt, ap); va_end(ap);
  char full[200]; snprintf(full, sizeof full, "GTA4L-WIFI-NET %s", line);
  (void)level;
  gta4l_wifi_net_log(full);
}

// ---- events to the framework: class IEEE 802.11 (6), subclass 1, data starting with the interface name ----
// 16 bytes of interface name and up to the 184-byte link quality record: kev_post_msg refuses more than MLEN (224 bytes with the
// 24-byte header), so this is also the largest event the kernel takes.
void post_event(uint32_t code, const void *payload, size_t length) {
  uint8_t data[16 + 0xb8]; if (length > sizeof data - 16) length = sizeof data - 16;
  memset(data, 0, 16); snprintf(reinterpret_cast<char *>(data), 16, "en0"); if (length) memcpy(data + 16, payload, length);
  struct kev_msg msg; memset(&msg, 0, sizeof msg);
  msg.vendor_code = KEV_VENDOR_APPLE; msg.kev_class = 6; msg.kev_subclass = 1; msg.event_code = code;
  msg.dv[0].data_length = static_cast<uint32_t>(16 + length); msg.dv[0].data_ptr = data;
  const int error = gta4l_kev_post(&msg);
  if ((code != kEvScanDone && code != kEvRssiChanged) || error) log(6, "wifi-net: event %u bytes %u -> %d", code, static_cast<unsigned>(length), error);
}
// link state for the network configuration: the interface's flags and the stack's own link events
void post_link(bool up) {
  if (!gIf) return;
  ifnet_set_flags(gIf, up ? IFF_RUNNING : 0, IFF_RUNNING);
  struct { struct net_event_data data; } payload; memset(&payload, 0, sizeof payload);
  payload.data.if_family = IFNET_FAMILY_ETHERNET; payload.data.if_unit = 0; snprintf(payload.data.if_name, sizeof payload.data.if_name, "en");
  struct kev_msg msg; memset(&msg, 0, sizeof msg);
  msg.vendor_code = KEV_VENDOR_APPLE; msg.kev_class = KEV_NETWORK_CLASS; msg.kev_subclass = KEV_DL_SUBCLASS; msg.event_code = up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF;
  msg.dv[0].data_length = sizeof payload; msg.dv[0].data_ptr = &payload;
  gta4l_kev_post(&msg);
}

void post_link_down(bool involuntary, int reason) {
  post_link(false);
  link_event ev{}; ev.down = 1; ev.involuntary = involuntary; ev.reason = static_cast<uint32_t>(reason);
  post_event(kEvLinkChanged, &ev, sizeof ev);
  post_event(kEvSsidChanged, nullptr, 0); post_event(kEvBssidChanged, nullptr, 0);
}
void disconnect_user() {
  gLinkSuppressed = true; gAssocResult = kAssocFailed;
  nw_wifi_disconnect();
  // A requested disconnect suppresses the station's link_lost callback. Notify
  // both BSD and Apple80211 here, before asynchronous firmware teardown completes.
  log(6, "wifi-net: explicit link down");
  post_link_down(false, 0);
}
int drain_disconnect() {
  disconnect_user();
  // Ioctls run on the requesting process, independently of the station worker.
  // Do not replace its one-slot DISCONNECT request with CONNECT before teardown.
  for (unsigned waited = 0; waited < 2000; waited += 10) {
    nw_wifi_status current; nw_wifi_status_get(&current);
    if (current.state < NW_STA_AUTH) return 0;
    IOSleep(10);
  }
  log(4, "wifi-net: disconnect did not drain within 2000 ms");
  return ETIMEDOUT;
}
void visible_status(nw_wifi_status &st) {
  nw_wifi_status_get(&st);
  if (!gPower || gLinkSuppressed) {
    st.state = NW_STA_IDLE; st.ssid_len = 0; memset(st.ssid, 0, sizeof st.ssid);
    memset(st.bssid, 0, sizeof st.bssid); st.freq_mhz = 0; st.signal_dbm = 0;
  }
}

// ---- what the module tells us ----
void on_scan_done() { __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE); gScanCursor = 0; post_event(kEvScanDone, nullptr, 0); }
// A scan answered from the cache finishes after the time a short scan takes: answered at once, the daemon asks again straight away.
// Event 39 is the link quality report, not a bare RSSI: IO80211's __eventRead hands it to __dispatchlqmChangedEvent, which drops
// anything shorter than 0xb8 bytes and otherwise builds the dictionary wifid's __WiFiDeviceProcessRSSIEvent feeds to LQM. The
// record as that function reads it: valid byte 0x00 and RSSI (s32) 0x04; SNR valid 0x0b, s16 0x0c; noise valid 0x0e, s16 0x10.
thread_call_t gRssiCall;
void post_rssi(thread_call_param_t, thread_call_param_t) {
  nw_wifi_status st; nw_wifi_status_get(&st);
  if (st.state != NW_STA_UP) return;
  uint8_t lqm[0xb8] = {};
  const int32_t rssi = st.signal_dbm; const int16_t snr = static_cast<int16_t>(st.signal_dbm > -95 ? st.signal_dbm + 95 : 0), noise = -95;
  lqm[0x00] = 1; memcpy(lqm + 0x04, &rssi, sizeof rssi);
  lqm[0x0b] = 1; memcpy(lqm + 0x0c, &snr, sizeof snr);
  lqm[0x0e] = 1; memcpy(lqm + 0x10, &noise, sizeof noise);
  post_event(kEvRssiChanged, lqm, sizeof lqm);
  uint64_t at; clock_interval_to_deadline(5000, kMillisecondScale, &at); thread_call_enter_delayed(gRssiCall, at);
}
thread_call_t gCachedScan;
void cached_scan_done(thread_call_param_t, thread_call_param_t) { on_scan_done(); }
void on_connect_done(int result) {
  if (!gPower || gLinkSuppressed) {
    log(6, "wifi-net: ignore join completion after explicit disconnect: %d", result);
    return;
  }
  gAssocResult = result == NW_RES_OK ? kAssocOk : result == NW_RES_BAD_KEY ? kAssocBadKey : result == NW_RES_TIMEOUT ? kAssocTimeout : kAssocFailed;
  log(6, "wifi-net: join finished: module result %d", result);
  if (result == NW_RES_OK) { post_link(true); }
  // Retain the original event contract: consumers query kAssociateResult.
  // Repeated joins must preserve this result until another attempt really starts.
  post_event(kEvAssocDone, nullptr, 0);
  if (result == NW_RES_OK) {
    post_event(kEvSsidChanged, nullptr, 0); post_event(kEvBssidChanged, nullptr, 0);
    nw_wifi_status st; nw_wifi_status_get(&st);
    link_event ev; memset(&ev, 0, sizeof ev); ev.rssi = st.signal_dbm; ev.noise = static_cast<uint16_t>(-95); ev.snr = static_cast<uint16_t>(st.signal_dbm + 95);
    post_event(kEvLinkChanged, &ev, sizeof ev);
    if (!gRssiCall) gRssiCall = thread_call_allocate(post_rssi, nullptr);
    if (gRssiCall) thread_call_enter(gRssiCall);
  }
}
void on_link_lost(int reason) {
  log(6, "wifi-net: link lost: reason %d", reason);
  gAssocResult = kAssocFailed;
  post_link_down(true, reason);
}
void on_rx(const uint8_t *eth, size_t length) {
  if (!gIf || length < 14) return;
  // Two bytes ahead of the Ethernet header put the IP header on a 4-byte boundary. The packet may come back as a chain (a frame larger
  // than one cluster, or no large cluster free): each buffer gets only what fits in it. Setting the whole length on the first one (as
  // before) let the stack read past that buffer's end.
  enum : size_t { Align = 2 };
  mbuf_t m = nullptr;
  if (mbuf_allocpacket(MBUF_DONTWAIT, length + Align, nullptr, &m) || !m) { gRxNoBuffer++; return; }
  if (length > gRxLongest) gRxLongest = static_cast<uint32_t>(length);
  if (mbuf_next(m)) gRxChains++;
  size_t done = 0; bool first = true;
  for (mbuf_t n = m; n; n = mbuf_next(n)) {
    size_t room = mbuf_maxlen(n) - mbuf_leadingspace(n);
    if (first) { if (room < Align + 14) break; mbuf_setdata(n, static_cast<uint8_t *>(mbuf_datastart(n)) + mbuf_leadingspace(n) + Align, 0); room -= Align; }
    const size_t take = length - done < room ? length - done : room;
    memcpy(mbuf_data(n), eth + done, take); mbuf_setlen(n, take); done += take; first = false;
  }
  if (done != length) { gRxNoBuffer++; mbuf_freem(m); return; }
  mbuf_pkthdr_setlen(m, length); mbuf_pkthdr_setrcvif(m, gIf);
  const void *header = mbuf_data(m);
  mbuf_pkthdr_setheader(m, const_cast<void *>(header)); mbuf_adj(m, 14);   // the stack wants the Ethernet header apart from the payload
  // XNU leaves the packet filter's taps to each driver; IPConfiguration's ARP client reads the router's and any conflicting reply only through it.
  bpf_tap_in(gIf, DLT_EN10MB, m, const_cast<void *>(header), 14);
  struct ifnet_stat_increment_param inc; memset(&inc, 0, sizeof inc); inc.packets_in = 1; inc.bytes_in = static_cast<uint32_t>(length);
  const errno_t e = ifnet_input(gIf, m, &inc);
  if (e) { gRxErrors++; gRxLastError = e; } else gRxFrames++;
}
const struct nw_wifi_events gEvents = { on_scan_done, on_connect_done, on_link_lost, on_rx };

// ---- the interface ----
errno_t if_output(ifnet_t, mbuf_t m) {
  size_t length = mbuf_pkthdr_len(m);
  bpf_tap_out(gIf, DLT_EN10MB, m, nullptr, 0);
  if (length >= 14 && length <= 2000) {
    uint8_t frame[2000]; mbuf_copydata(m, 0, length, frame);
    if (!nw_wifi_tx(frame, length)) ifnet_stat_increment_out(gIf, 1, static_cast<uint32_t>(length), 0);
  }
  mbuf_freem(m);
  return 0;
}
void if_event_stub(ifnet_t, const struct kev_msg *) {}

// ---- Apple80211 ----
void fill_channel(channel &c, uint32_t mhz) {
  c.version = 1;
  if (mhz >= 4900) { c.channel = (mhz - 5000) / 5; c.flags = 0x2 | 0x10; } else { c.channel = mhz == 2484 ? 14 : (mhz - 2407) / 5; c.flags = 0x2 | 0x8; }
}
void fill_result(scan_result &r, const nw_bss_info &b) {
  memset(&r, 0, sizeof r); r.version = 1; fill_channel(r.ch, b.freq_mhz); r.noise_known = 1; r.noise = -95; r.rssi = b.signal_dbm; r.snr = b.signal_dbm + 95;
  r.beacon_interval = b.beacon_int; r.capability = b.caps; memcpy(r.bssid, b.bssid, 6); r.ssid_length = b.ssid_len; memcpy(r.ssid, b.ssid, 32);
  r.age_ms = b.age_ms; r.elements_length = b.ie_len > sizeof r.elements ? sizeof r.elements : b.ie_len; memcpy(r.elements, b.ie, r.elements_length);
  r.rate_count = 0;
}
int copy_out(const apple80211req &rq, const void *src, size_t size) {
  if (rq.req_len == 0 || !rq.req_data) return EINVAL;
  return copyout(src, rq.req_data, rq.req_len < size ? rq.req_len : size);
}
// A get that gives no buffer takes a single value in req_val; one with a buffer gets {version, value}.
int answer_value(apple80211req &rq, uint32_t value) {
  if (rq.req_len == 0 || !rq.req_data) { rq.req_val = static_cast<int32_t>(value); return 0; }
  const uint32_t w[2] = { 1, value }; return copyout(w, rq.req_data, rq.req_len < sizeof w ? rq.req_len : sizeof w);
}
// The raw bytes, their length in req_len.
int answer_bytes(apple80211req &rq, const void *src, uint32_t size) {
  if (!rq.req_data) return EINVAL;
  const uint32_t n = rq.req_len < size ? rq.req_len : size; rq.req_len = size; return copyout(src, rq.req_data, n);
}
int copy_in(const apple80211req &rq, void *dst, size_t size) {
  if (!rq.req_data) return EINVAL;
  memset(dst, 0, size);
  return copyin(rq.req_data, dst, rq.req_len < size ? rq.req_len : size);
}
int copy_association(const apple80211req &rq, assoc_parameters &out) {
  // Select only an observed wire layout, never infer it from credential contents.
  // 22H390 __performAssociation sends 900 bytes with the 32-bit authentication prefix (network at 0x10).
  if (rq.req_len != sizeof(assoc_request) && rq.req_len != sizeof(assoc_request27) &&
      rq.req_len != 856 && rq.req_len != 900) {
    log(4, "wifi-net: unsupported association layout: %u bytes", rq.req_len);
    return EINVAL;
  }
  union { assoc_request legacy; assoc_request27 current; uint8_t os17[856]; } wire;
  int error = copy_in(rq, &wire, sizeof wire);
  if (!error) {
    if (rq.req_len == sizeof(assoc_request27) || rq.req_len == 900) {
      if (wire.current.version != 1) error = EINVAL;
      else { out = wire.current.network; log(6, "wifi-net: join auth lower %x upper %x", wire.current.auth_lower, wire.current.auth_upper); }
    } else {
      if (wire.legacy.version != 1) error = EINVAL;
      else { out = wire.legacy.network; log(6, "wifi-net: join auth lower %x upper %x", wire.legacy.auth_lower, wire.legacy.auth_upper); }
      // IO80211 __performAssociation: bit 3 at 0x1d0 with a locally administered address at 0x1fc is the private MAC it asks for.
      if (rq.req_len == sizeof wire.os17) log(6, "wifi-net: join: private address asked %d, local bit %d", (wire.os17[0x1d0] >> 3) & 1, (wire.os17[0x1fc] & 3) == 2);
    }
  }
  memset(&wire, 0, sizeof wire);
  return error;
}
unsigned gResultsShown;
// The regulatory country as the access points announce it (802.11d: the Country element, id 7, of the strongest network that has one), else "XX".
void country(char cc[3]) {
  cc[0] = 'X'; cc[1] = 'X'; cc[2] = 0; int best = -200; nw_bss_info b;
  for (int i = 0, n = nw_wifi_bss_count(); i < n; ++i) {
    if (nw_wifi_bss_get(i, &b) || b.signal_dbm <= best) continue;
    for (unsigned o = 0; o + 2 <= b.ie_len && o + 2 + b.ie[o + 1] <= b.ie_len; o += 2 + b.ie[o + 1])
      if (b.ie[o] == 7 && b.ie[o + 1] >= 2 && b.ie[o + 2] >= 'A' && b.ie[o + 2] <= 'Z' && b.ie[o + 3] >= 'A' && b.ie[o + 3] <= 'Z') {
        cc[0] = static_cast<char>(b.ie[o + 2]); cc[1] = static_cast<char>(b.ie[o + 3]); best = b.signal_dbm; break; }
  }
}
int map_state(unsigned s) { switch (s) { case NW_STA_SCANNING: return 1; case NW_STA_AUTH: return 2; case NW_STA_ASSOC: case NW_STA_KEYS: return 3; case NW_STA_UP: return 4; default: return 0; } }

int apple80211(bool set, apple80211req &rq) {
  nw_wifi_status st; visible_status(st);
  const int type = rq.req_type;
  // (not on the stack: the largest answer is 4824 bytes)
  union Out { uint8_t raw[5120]; channels_list chans; scan_result res; };
  Out *outp = static_cast<Out *>(IOMallocData(sizeof(Out)));
  if (!outp) return ENOMEM;
  memset(outp, 0, sizeof(Out));
  struct Free { Out *p; ~Free() { IOFreeData(p, sizeof(Out)); } } freeOut{outp};
  Out &out = *outp;
  uint32_t *w = reinterpret_cast<uint32_t *>(out.raw);
  if (set) {
    switch (type) {
    case kPower: { uint32_t in[6]; if (copy_in(rq, in, sizeof in)) return EFAULT; gPower = in[2] != 0; log(6, "wifi-net: power set %u", in[2]); nw_wifi_power(gPower ? 1 : 0); if (!gPower) disconnect_user(); post_event(kEvPowerChanged, nullptr, 0); return 0; }
    case kScanReq: case kScanReqMultiple: {
      if (!gPower) return ENETDOWN;
      if (gLinkSuppressed) {
        nw_wifi_status current; nw_wifi_status_get(&current);
        if (current.state >= NW_STA_AUTH) return EBUSY; // preserve pending teardown
      }
      uint8_t buf[0x80]; if (copy_in(rq, buf, sizeof buf)) return EFAULT;
      uint32_t ssidLength; memcpy(&ssidLength, buf + 16, 4); const uint8_t *ssid = buf + 20;
      // joining or joined: a scan takes the radio off channel for seconds and the access point's beacons and handshake frames are missed, so
      // the daemon gets the last results instead
      if (st.state >= NW_STA_AUTH && nw_wifi_bss_count() > 0) {
        if (!gCachedScan) gCachedScan = thread_call_allocate(cached_scan_done, nullptr);
        static unsigned answered; if (++answered <= 8 || answered % 64 == 0) log(6, "wifi-net: scan %u while joined: answered from the cache", answered);
        gScanning = 1; gScanCursor = 0; gResultsShown = 24; uint64_t at; clock_interval_to_deadline(2000, kMillisecondScale, &at); thread_call_enter_delayed(gCachedScan, at); return 0; }
      gScanning = 1; gScanCursor = 0; gResultsShown = 0; nw_wifi_scan(ssidLength && ssidLength <= 32 ? ssid : nullptr, ssidLength <= 32 ? ssidLength : 0); return 0; }
    case kAssociate: {
      assoc_parameters a{};
      struct Clear { assoc_parameters &p; ~Clear() { memset(&p, 0, sizeof p); } } clear{a};
      int error = copy_association(rq, a); if (error) return error;
      if (!a.ssid_length || a.ssid_length > 32 || a.key_length > 64) return EINVAL;
      // The station accepts open networks, WPA passphrases and a 32-byte PMK.
      // Do not silently interpret an unknown cipher as a password or an open network.
      if (a.key_length && !((a.key_cipher == 6 && a.key_length == 32) ||
                            (a.key_cipher == 10 && a.key_length >= 8 && a.key_length <= 64))) return EINVAL;
      const bool hasBssid = (a.bssid[0] | a.bssid[1] | a.bssid[2] | a.bssid[3] | a.bssid[4] | a.bssid[5]) != 0;
      const bool hasKey = a.key_length != 0 && a.key_length <= 64;
      if (!gPower) return ENETDOWN;
      // Consult the physical snapshot too: a just-requested disconnect may not
      // have drained yet, even though getters already report the link as down.
      nw_wifi_status current; nw_wifi_status_get(&current);
      if (current.state >= NW_STA_AUTH) {
        const bool same = !gLinkSuppressed && current.ssid_len == a.ssid_length &&
            !memcmp(current.ssid, a.ssid, a.ssid_length) && hasKey == gKeyed &&
            (!hasBssid || !memcmp(current.bssid, a.bssid, sizeof a.bssid));
        if (same) {
          if (current.state == NW_STA_UP) {
            log(6, "wifi-net: join already connected: completing request");
            on_connect_done(NW_RES_OK);
          } else log(6, "wifi-net: duplicate join awaits existing completion");
          return 0;
        }
        log(6, "wifi-net: switching network: draining state %u", current.state);
        int error = drain_disconnect(); if (error) return error;
        if (!gPower) return ENETDOWN;
      }
      char pass[65]; memset(pass, 0, sizeof pass); if (hasKey) memcpy(pass, a.key, a.key_length);
      // cipher 6: the daemon already derived the pairwise master key (32 bytes); the module takes it as 64 hex digits
      unsigned keyLength = a.key_length;
      if (hasKey && a.key_cipher == 6 && a.key_length == 32) { static const char hex[] = "0123456789abcdef"; for (int i = 0; i < 32; i++) { pass[2 * i] = hex[a.key[i] >> 4]; pass[2 * i + 1] = hex[a.key[i] & 15]; } keyLength = 64; }
      gAssocResult = kAssocFailed; gLinkSuppressed = false;
      log(6, "wifi-net: join request: layout %u, name length %u, target given %d, credential length %u cipher %u", rq.req_len, a.ssid_length, hasBssid, a.key_length, a.key_cipher);
      gKeyed = hasKey; int r = nw_wifi_connect(a.ssid, a.ssid_length, hasBssid ? a.bssid : nullptr, hasKey ? pass : nullptr, hasKey ? keyLength : 0);
      memset(pass, 0, sizeof pass); memset(&a, 0, sizeof a);
      return r ? EINVAL : 0; }
    case kDisassociate: case kDeauth: log(6, "wifi-net: leave"); disconnect_user(); return 0;
    case kScanCacheClear: case kLocale: case kCountryCode: case kPowerSave: case kAuthType: case kCipherKey: return 0;
    default: return EOPNOTSUPP;
    }
  }
  switch (type) {
  case kPower: w[0] = 1; w[1] = 1; w[2] = gPower ? 1 : 0; return copy_out(rq, w, 24);
  case kState: return answer_value(rq, static_cast<uint32_t>(gPower ? map_state(st.state) : 0));
  case kOpMode: return answer_value(rq, 1);   // station
  case kAuthType: w[0] = 1; w[1] = 1; w[2] = gKeyed ? 0x10 : 0; w[3] = 0; return copy_out(rq, w, 16);   // {version, lower: open system, upper: WPA2 personal, extension}
  case kPowerSave: return answer_value(rq, 0);
  case kCardCaps: {   // bitmap, bit n in byte n / 8; 22H390 requests 19 bytes: TKIP (1), AES (2), AES-CCM (3), power mgmt (6), short slot/preamble (9,10), WPA1 (13), WPA2 (14), WME (17), short GI (19), named scan (22), scan-done event (46), 802.11w MFP (48,49), WPA3-SAE (75,76); WEP bit 0 stays off
    static const uint8_t has[] = { 1, 2, 3, 6, 9, 10, 13, 14, 17, 19, 22, 46, 48, 49, 75, 76 };
    for (uint8_t b : has) out.raw[b / 8] |= static_cast<uint8_t>(1u << (b % 8));
    return answer_bytes(rq, out.raw, 19); }
  case kPhyMode: w[0] = 1; w[1] = 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40; w[2] = st.state == NW_STA_UP ? 0x8 : 0; return copy_out(rq, w, 12);
  case kSsid: if (st.state < NW_STA_ASSOC) return ENOENT; return answer_bytes(rq, st.ssid, st.ssid_len);
  case kBssid: if (st.state < NW_STA_ASSOC) return ENOENT; return answer_bytes(rq, st.bssid, 6);
  case kChannel: if (st.state < NW_STA_AUTH) return ENOENT; w[0] = 1; fill_channel(*reinterpret_cast<channel *>(out.raw + 4), st.freq_mhz); return copy_out(rq, w, 16);
  // wifid's RSSI_MIN, RSSI_MAX and RSSI_THRESHOLD. Without them all three stay 0: it scales every signal to no bars and calls
  // every known network "Below minimum RSSI threshold", so nothing auto-joins and the status bar icon stays empty.
  case kRssiBounds: { const uint32_t w[4] = {1, static_cast<uint32_t>(-95), static_cast<uint32_t>(-40), static_cast<uint32_t>(-85)}; return answer_bytes(rq, w, sizeof w); }
  case kRssi: case kNoise: {   // {version, radios, unit (0: dBm), per chain[4], aggregate, extension per chain[4], its aggregate}
    if (type == kRssi && st.state != NW_STA_UP) return ENOENT;
    const uint32_t v = static_cast<uint32_t>(type == kRssi ? static_cast<int32_t>(st.signal_dbm) : -95);
    w[0] = 1; w[1] = 1; w[2] = 0; for (int i = 3; i < 13; i++) w[i] = v; return copy_out(rq, w, 13 * 4); }
  case kRate: return answer_value(rq, st.state == NW_STA_UP ? 54 : 0);
  case kTxPower: return answer_value(rq, 15);
  case kDriverVersion: case kHardwareVersion: { const char *v = type == kDriverVersion ? "gta4l 1" : "WCN3990"; strlcpy(reinterpret_cast<char *>(out.raw), v, 256); return copy_out(rq, out.raw, 256); }
  case kCountryCode: { char cc[3]; country(cc); return answer_bytes(rq, cc, 3); }   // the two letters and a NUL (the daemon asks with a 3-byte buffer)
  case kAssociateResult: return answer_value(rq, static_cast<uint32_t>(gAssocResult));
  case kSupportedChannels: case kHwSupportedChannels: {
    out.chans.version = 1; unsigned n = 0;
    // ath10k's channels. wifid's auto-join skips a known network on a channel missing here ("BSS channel ... is not supported"),
    // so a network on a DFS channel only ever joined by hand. DFS channels and 12-13 are passive: flag 0x100 is DFS, 0x80 active scan.
    static const uint16_t known[] = { 2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 5180, 5200, 5220, 5240, 5745, 5765, 5785, 5805, 5825 };
    static const uint16_t passive[] = { 2467, 2472 };
    static const uint16_t dfs[] = { 5260, 5280, 5300, 5320, 5500, 5520, 5540, 5560, 5580, 5600, 5620, 5640, 5660, 5680, 5700, 5720 };
    for (uint16_t f : known) { fill_channel(*reinterpret_cast<channel *>(&out.chans.list[n]), f); out.chans.list[n].flags |= 0x80; n++; }
    for (uint16_t f : passive) { fill_channel(*reinterpret_cast<channel *>(&out.chans.list[n]), f); n++; }
    for (uint16_t f : dfs) { fill_channel(*reinterpret_cast<channel *>(&out.chans.list[n]), f); out.chans.list[n].flags |= 0x100; n++; }
    out.chans.count = n; return copy_out(rq, &out.chans, sizeof out.chans); }
  case kScanResult: {
    nw_bss_info b; const int count = nw_wifi_bss_count();
    if (gScanCursor >= static_cast<unsigned>(count) || nw_wifi_bss_get(static_cast<int>(gScanCursor), &b)) { gScanCursor = 0; return EIO; }   // after the last record
    gScanCursor++; fill_result(out.res, b);
    if (gResultsShown < 24) { ++gResultsShown; log(6, "wifi-net: scan result %u: %u MHz, %d dBm", gScanCursor, b.freq_mhz, b.signal_dbm); }
    return copy_out(rq, &out.res, sizeof out.res); }
  case kCurrentNetwork: {
    if (st.state < NW_STA_ASSOC) return ENOENT;
    nw_bss_info b; const int count = nw_wifi_bss_count();
    for (int i = 0; i < count; i++) if (!nw_wifi_bss_get(i, &b) && !memcmp(b.bssid, st.bssid, 6)) { fill_result(out.res, b); return copy_out(rq, &out.res, sizeof out.res); }
    return ENOENT; }
  case kChannelsInfo: {
    // IO80211 passes a 0x2720-byte buffer and reads the channel count at offset 0xc; version 1, count 0 is an empty list.
    const uint32_t hdr[4] = { 1, 0, 0, 0 };
    return copy_out(rq, hdr, sizeof hdr); }
  default: return EOPNOTSUPP;
  }
}

errno_t if_ioctl(ifnet_t, unsigned long cmd, void *data) {
  switch (cmd) {
  case SIOCGA80211: case SIOCSA80211: {
    apple80211req *rq = static_cast<apple80211req *>(data);
    const uint32_t len = rq->req_len; const int32_t val = rq->req_val;
    int e = apple80211(cmd == SIOCSA80211, *rq);
    // every request with its answer, for the first few hundred; then a type's first one only
    static unsigned shown; const int type = rq->req_type; const bool first = type >= 0 && type < 256 && !(gLogged[type / 32] & (1u << (type % 32)));
    if (type >= 0 && type < 256) gLogged[type / 32] |= 1u << (type % 32);
    const bool joinState = type == kAssociate || type == kAssociateResult || type == kAuthType || type == kState || type == kDisassociate;
    if (shown < 180 || first || joinState) { ++shown; log(6, "wifi-net: request %u: type %d set %d len %u val %d -> %d (len %u val %d)", shown, type, cmd == SIOCSA80211, len, val, e, rq->req_len, rq->req_val); }
    return e;
  }
  case SIOCGIFMEDIA: {
    struct ifmediareq *m = static_cast<struct ifmediareq *>(data);
    nw_wifi_status st; visible_status(st);
    // the framework lists wireless interfaces by this media type
    m->ifm_current = IFM_IEEE80211 | IFM_AUTO; m->ifm_mask = 0; m->ifm_status = IFM_AVALID | (st.state == NW_STA_UP ? IFM_ACTIVE : 0);
    m->ifm_active = IFM_IEEE80211 | IFM_AUTO; m->ifm_count = 1;
    return 0;
  }
  case SIOCSIFFLAGS: case SIOCSIFMTU: case SIOCADDMULTI: case SIOCDELMULTI: case SIOCSIFADDR: case SIOCSIFMEDIA: return 0;
  default: { static unsigned said; if (said++ < 16) log(6, "wifi-net: interface request %lx not handled", cmd); return EOPNOTSUPP; }
  }
}

// ---- registry entries (classes are registered late) ----
}  // namespace

class IO80211Controller : public IOService { OSDeclareDefaultStructors(IO80211Controller); };
OSDefineMetaClassAndStructors(IO80211Controller, IOService);
// The system's network configuration and wireless daemon tell a wireless interface by its class name, IO80211Interface, and find it
// as an IONetworkInterface. That base is the original IONetworkingFamily's: the interface is not made by the family and its ifnet is
// this file's own, so every IOService slot the original overrides is replaced by the IOService one and no original
// IONetworkInterface method runs on this object; the build checks that in the compiled table.
class IO80211Interface : public IONetworkInterface {
  OSDeclareDefaultStructors(IO80211Interface);
 public:
  void free() APPLE_KEXT_OVERRIDE { IOService::free(); }
  bool serializeProperties(OSSerialize *s) const APPLE_KEXT_OVERRIDE { return IOService::serializeProperties(s); }
  bool requestTerminate(IOService *provider, IOOptionBits options) APPLE_KEXT_OVERRIDE { return IOService::requestTerminate(provider, options); }
  bool willTerminate(IOService *provider, IOOptionBits options) APPLE_KEXT_OVERRIDE { return IOService::willTerminate(provider, options); }
  bool handleOpen(IOService *client, IOOptionBits options, void *arg) APPLE_KEXT_OVERRIDE { return IOService::handleOpen(client, options, arg); }
  void handleClose(IOService *client, IOOptionBits options) APPLE_KEXT_OVERRIDE { IOService::handleClose(client, options); }
  bool handleIsOpen(const IOService *client) const APPLE_KEXT_OVERRIDE { return IOService::handleIsOpen(client); }
  IOReturn message(UInt32 type, IOService *provider, void *argument) APPLE_KEXT_OVERRIDE { return IOService::message(type, provider, argument); }
  IOReturn newUserClient(task_t, void *, UInt32 type, IOUserClient **) APPLE_KEXT_OVERRIDE { return refuse(type); }
  IOReturn newUserClient(task_t, void *, UInt32 type, OSDictionary *, IOUserClient **) APPLE_KEXT_OVERRIDE { return refuse(type); }
  IOReturn powerStateWillChangeTo(IOPMPowerFlags flags, unsigned long state, IOService *device) APPLE_KEXT_OVERRIDE {
    return IOService::powerStateWillChangeTo(flags, state, device);
  }
  IOReturn powerStateDidChangeTo(IOPMPowerFlags flags, unsigned long state, IOService *device) APPLE_KEXT_OVERRIDE {
    return IOService::powerStateDidChangeTo(flags, state, device);
  }
  // Pure in the original; only the family's own code would call it, and none of it holds this object.
  void original178() APPLE_KEXT_OVERRIDE { log(3, "wifi-net: an original IONetworkInterface method was called on the Wi-Fi interface"); }
 private:
  static IOReturn refuse(UInt32 type) {
    static unsigned said; if (said++ < 4) log(6, "wifi-net: a user client of type %u was asked for: none offered (ioctl path)", static_cast<unsigned>(type));
    return kIOReturnUnsupported;
  }
};
OSDefineMetaClassAndStructors(IO80211Interface, IONetworkInterface);

// The network configuration's interface namer waits for an IONetworkStack, opens it and only then publishes that IOKit is quiet;
// everything that lists interfaces (the wireless daemon among them) waits for that. Interfaces here are named when they are made, so
// the commands it sends (as properties of its connection) are only logged. The stack class is the original family's; its own
// personality is removed before IOBSD (gta4l-wifi-network-family.patch), and every IOService slot the original
// overrides is replaced here. This class supplies the user client's methods; the client itself is an original
// IONetworkStackUserClient (gta4l_stack_client below).
class Gta4lNetworkStackUserClient : public IOUserClient {
  OSDeclareDefaultStructors(Gta4lNetworkStackUserClient);
 public:
  IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE {
    static unsigned said;
    if (said++ < 16) log(6, "wifi-net: network stack command received (properties %d)", properties != nullptr);
    return kIOReturnSuccess;
  }
  IOReturn clientClose() APPLE_KEXT_OVERRIDE { terminate(); return kIOReturnSuccess; }
};
OSDefineMetaClassAndStructors(Gta4lNetworkStackUserClient, IOUserClient);

// The configuration daemon's sandbox lets it open a user client of the class IONetworkStackUserClient only (a client of another name
// failed MACF in configd, the interface namer never finished and the wireless daemon waited for it). That class is the original
// family's, so the client is an original instance allocated by name, whose table is a copy of its own with the IOUserClient slots the
// original overrides (OriginalIONetworkingABI.h) taken from Gta4lNetworkStackUserClient's: setProperties and clientClose are this
// file's, start, initWithTask and clientDied the native IOUserClient ones. Its destructors and getMetaClass stay the original's.
// Every other slot must already be the same in both tables, or no client is made.
extern "C" void *gta4l_stack_client_table[] __asm__("__ZTV27Gta4lNetworkStackUserClient");
static IOUserClient *gta4l_stack_client() {
  static void **table;
  static bool refused;
  OSObject *object = refused ? nullptr : OSMetaClass::allocClassWithName("IONetworkStackUserClient");
  IOUserClient *client = OSDynamicCast(IOUserClient, object);
  if (!client) { OSSafeReleaseNULL(object); return nullptr; }
  void **original = *reinterpret_cast<void ***>(client);
  if (!table) {
    void **ours = gta4l_stack_client_table + 2;
    bool replaced[kIONetworkStackUserClientSlots] = {};
    for (unsigned slot : kIONetworkStackUserClientReplaced) replaced[slot] = true;
    for (unsigned slot = 0; slot < kIONetworkStackUserClientSlots; ++slot) {
      if (slot == 0 || slot == 1 || slot == 7 || replaced[slot] || original[slot] == ours[slot]) continue;
      log(3, "wifi-net: the original stack client's slot %u differs from IOUserClient; no client is made", slot);
      refused = true; client->release(); return nullptr;
    }
    void **copy = static_cast<void **>(IOMalloc(kIONetworkStackUserClientSlots * sizeof(void *)));
    if (!copy) { client->release(); return nullptr; }
    memcpy(copy, original, kIONetworkStackUserClientSlots * sizeof(void *));
    for (unsigned slot : kIONetworkStackUserClientReplaced) copy[slot] = ours[slot];
    table = copy;
  }
  *reinterpret_cast<void ***>(client) = table;
  return client;
}

class Gta4lNetworkStack : public IONetworkStack {
  OSDeclareDefaultStructors(Gta4lNetworkStack);
 public:
  void free() APPLE_KEXT_OVERRIDE { IOService::free(); }
  IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE { return IOService::setProperties(properties); }
  bool didTerminate(IOService *provider, IOOptionBits options, bool *defer) APPLE_KEXT_OVERRIDE { return IOService::didTerminate(provider, options, defer); }
  bool start(IOService *provider) APPLE_KEXT_OVERRIDE { return IOService::start(provider); }
  void stop(IOService *provider) APPLE_KEXT_OVERRIDE { IOService::stop(provider); }
  bool finalize(IOOptionBits options) APPLE_KEXT_OVERRIDE { return IOService::finalize(options); }
  IOReturn newUserClient(task_t task, void *security, UInt32 type, IOUserClient **handler) APPLE_KEXT_OVERRIDE {
    return newUserClient(task, security, type, nullptr, handler);
  }
  IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *, IOUserClient **handler) APPLE_KEXT_OVERRIDE {
    IOUserClient *client = gta4l_stack_client();
    if (!client || !client->initWithTask(task, security, type)) { OSSafeReleaseNULL(client); return kIOReturnNoMemory; }
    if (!client->attach(this)) { client->release(); return kIOReturnError; }
    if (!client->start(this)) { client->detach(this); client->release(); return kIOReturnError; }
    log(6, "wifi-net: the network stack was opened (type %u)", static_cast<unsigned>(type));
    *handler = client; return kIOReturnSuccess;
  }
};
OSDefineMetaClassAndStructors(Gta4lNetworkStack, IONetworkStack);

namespace {

IOService *publish(IOService *service, IOService *provider, const char *name) {
  if (!service || !service->attach(provider)) { OSSafeReleaseNULL(service); return nullptr; }
  service->setName(name);
  if (!service->start(provider)) { service->detach(provider); service->release(); return nullptr; }
  service->registerService();
  return service;
}
void publish_registry(const char *ifname) {
  IOService *platform = IOService::getPlatform();
  if (Gta4lNetworkStack *stack = OSTypeAlloc(Gta4lNetworkStack)) {
    if (!stack->init()) { stack->release(); }
    else {
      /* configd's sandbox opens the stack by its original class name; this service's metaclass is Gta4lNetworkStack. */
      stack->setProperty("NativeSandboxGrantProcess", "configd");
      if (!publish(stack, platform, "IONetworkStack")) log(3, "wifi-net: the network stack service did not start"); else { log(6, "wifi-net: network stack published"); stack->release(); }
    }
  }
  IO80211Controller *controller = OSTypeAlloc(IO80211Controller);
  IO80211Interface *wlan = OSTypeAlloc(IO80211Interface);
  if (!platform || !controller || !wlan || !controller->init() || !wlan->init()) { OSSafeReleaseNULL(controller); OSSafeReleaseNULL(wlan); log(3, "wifi-net: registry objects not made"); return; }
  if (OSData *mac = OSData::withBytes(gMac, 6)) { controller->setProperty("IOMACAddress", mac); mac->release(); }
  controller->setProperty("IOBuiltin", true);
  controller = static_cast<IO80211Controller *>(publish(controller, platform, "Gta4lWLANController"));
  if (!controller) { wlan->release(); log(3, "wifi-net: the controller did not start"); return; }
  log(6, "wifi-net: controller published");
  wlan->setProperty("IOInterfaceName", ifname); wlan->setProperty("BSD Name", ifname); wlan->setProperty("IOInterfaceNamePrefix", "en");
  if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(IFT_ETHER), 32)) { wlan->setProperty("IOInterfaceType", n); n->release(); }
  if (OSNumber *n = OSNumber::withNumber(0ULL, 32)) { wlan->setProperty("IOInterfaceUnit", n); n->release(); }
  wlan->setProperty("IOBuiltin", true); wlan->setProperty("IOPrimaryInterface", true); wlan->setProperty("IO80211InterfaceRole", "Infrastructure");
  if (!publish(wlan, controller, "Gta4lWLAN")) log(3, "wifi-net: the interface service did not start"); else { log(6, "wifi-net: interface published en0"); wlan->release(); }
  controller->release();
}

void publish_mac(const uint8_t mac[6]) {
  int chosen_seen = 0;
  int chosen_set = 0;
  int wlan_seen = 0;
  int wlan_set = 0;
  if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
    chosen_seen = 1;
    if (!chosen->getProperty("mac-address-wifi0")) {
      if (OSData *data = OSData::withBytes(mac, 6)) { chosen->setProperty("mac-address-wifi0", data); chosen_set = 1; data->release(); }
    }
    chosen->release();
  }
  if (IORegistryEntry *wlan = IORegistryEntry::fromPath("/arm-io/wlan", gIODTPlane)) {
    wlan_seen = 1;
    if (!wlan->getProperty("local-mac-address")) {
      if (OSData *data = OSData::withBytes(mac, 6)) { wlan->setProperty("local-mac-address", data); wlan_set = 1; data->release(); }
    }
    wlan->release();
  }
  log(6, "wifi-net: address properties chosen=%d/%d wlan=%d/%d", chosen_seen, chosen_set, wlan_seen, wlan_set);
}

// ---- org.unixnu.wifi.control kernel control socket ----
struct Gta4lControlClient {
  uint64_t session;
  uint32_t unit;
};
kern_ctl_ref gControlRef;
IOLock *gControlLock;
IOLock *gControlBrokerLock;
Gta4lControlClient *gControlClient;

void ctlPlatLock(void *) { if (gControlBrokerLock) IOLockLock(gControlBrokerLock); }
void ctlPlatUnlock(void *) { if (gControlBrokerLock) IOLockUnlock(gControlBrokerLock); }
void *ctlPlatAlloc(void *, size_t size) { return IOMallocData(size); }
void ctlPlatFree(void *, void *ptr, size_t size) { if (ptr) IOFreeData(ptr, size); }

errno_t ctlError(int status) {
  switch (status) {
  case NW_CONTROL_OK: return 0;
  case NW_CONTROL_INVALID: return EINVAL;
  case NW_CONTROL_BUSY: return EWOULDBLOCK;
  case NW_CONTROL_NOT_READY: return ENXIO;
  case NW_CONTROL_AUTH_FAILED: return EACCES;
  case NW_CONTROL_TIMED_OUT: return ETIMEDOUT;
  case NW_CONTROL_UNSUPPORTED: return EOPNOTSUPP;
  case NW_CONTROL_NO_MEMORY: return ENOBUFS;
  case NW_CONTROL_NOT_FOUND: return ENOENT;
  case NW_CONTROL_STALE: return ESTALE;
  default: return EIO;
  }
}

errno_t ctlConnect(kern_ctl_ref, sockaddr_ctl *address, void **information) {
  auto *owner = static_cast<Gta4lControlClient *>(IOMallocData(sizeof(Gta4lControlClient)));
  if (!owner) return ENOMEM;
  const int status = gta4l_wifi_ctl_attach(&owner->session);
  if (status) { IOFreeData(owner, sizeof(*owner)); return ctlError(status); }
  owner->unit = address->sc_unit;
  IOLockLock(gControlLock); gControlClient = owner; IOLockUnlock(gControlLock);
  *information = owner;
  log(6, "wifi-ctl: client attached session %llu unit %u", static_cast<unsigned long long>(owner->session), owner->unit);
  return 0;
}

errno_t ctlDisconnect(kern_ctl_ref, uint32_t, void *information) {
  if (!information) return 0;
  auto *owner = static_cast<Gta4lControlClient *>(information);
  const uint64_t session = owner->session;
  gta4l_wifi_ctl_detach(session);
  IOLockLock(gControlLock); if (gControlClient == owner) gControlClient = nullptr; IOLockUnlock(gControlLock);
  IOFreeData(owner, sizeof(*owner));
  log(6, "wifi-ctl: client detached session %llu", static_cast<unsigned long long>(session));
  return 0;
}

int ctlReadMbuf(void *source, void *destination, size_t length) {
  return mbuf_copydata(static_cast<mbuf_t>(source), 0, length, destination);
}

errno_t ctlReceive(kern_ctl_ref, uint32_t, void *information, mbuf_t packet, int) {
  auto *owner = static_cast<Gta4lControlClient *>(information);
  const int status = gta4l_wifi_ctl_receive(owner->session, mbuf_pkthdr_len(packet), ctlReadMbuf, packet);
  mbuf_freem(packet);
  return ctlError(status);
}

void ctlReceived(kern_ctl_ref, uint32_t, void *information, int) {
  gta4l_wifi_ctl_writable(static_cast<Gta4lControlClient *>(information)->session);
}

errno_t ctlGetOption(kern_ctl_ref, uint32_t, void *information, int option, void *bytes, size_t *length) {
  if (option != NW_CONTROL_GET_SESSION) return ENOPROTOOPT;
  if (!length) return EINVAL;
  if (!bytes || *length < sizeof(uint64_t)) { *length = sizeof(uint64_t); return EMSGSIZE; }
  const uint64_t session = static_cast<Gta4lControlClient *>(information)->session;
  memcpy(bytes, &session, sizeof(session));
  *length = sizeof(session);
  return 0;
}

int ctlSend(void *, uint64_t session, const void *bytes, size_t length) {
  IOLockLock(gControlLock);
  const bool active = gControlClient && gControlClient->session == session;
  const uint32_t unit = active ? gControlClient->unit : 0;
  IOLockUnlock(gControlLock);
  if (!active) return NW_CONTROL_SEND_CLOSED;
  const errno_t result = ctl_enqueuedata(gControlRef, unit, const_cast<void *>(bytes), length, CTL_DATA_EOR);
  if (!result) return NW_CONTROL_SEND_OK;
  if (result == ENOBUFS || result == EWOULDBLOCK) return NW_CONTROL_SEND_AGAIN;
  return NW_CONTROL_SEND_CLOSED;
}

void ctlWake(void *) {}

int controlStart() {
  if (gControlRef) return 0;
  if (!gControlLock) gControlLock = IOLockAlloc();
  if (!gControlBrokerLock) gControlBrokerLock = IOLockAlloc();
  if (!gControlLock || !gControlBrokerLock) return ENOMEM;
  const gta4l_wifi_ctl_platform plat{nullptr, ctlPlatLock, ctlPlatUnlock, ctlPlatAlloc, ctlPlatFree};
  gta4l_wifi_ctl_init(&plat);
  const gta4l_wifi_ctl_transport transport{nullptr, ctlSend, ctlWake};
  int status = gta4l_wifi_ctl_transport_set(&transport);
  if (status) return ctlError(status);
  status = nw_wifi_control_bind_mpss();
  if (status) return ctlError(status);
  kern_ctl_reg registration{};
  snprintf(registration.ctl_name, sizeof(registration.ctl_name), "%s", NW_CONTROL_NAME);
  registration.ctl_flags = CTL_FLAG_PRIVILEGED | CTL_FLAG_REG_EXTENDED;
  registration.ctl_sendsize = 256 * 1024;
  registration.ctl_recvsize = 512 * 1024;
  registration.ctl_connect = ctlConnect;
  registration.ctl_disconnect = ctlDisconnect;
  registration.ctl_send = ctlReceive;
  registration.ctl_getopt = ctlGetOption;
  registration.ctl_rcvd = ctlReceived;
  const errno_t result = ctl_register(&registration, &gControlRef);
  if (result) {
    gta4l_wifi_ctl_shutdown();
    return result;
  }
  log(6, "wifi-ctl: registered " NW_CONTROL_NAME);
  return 0;
}

}  // namespace

// Locally administered, unicast, stable per device: FNV-1a of /chosen/unique-chip-id.
extern "C" int gta4l_wifi_board_mac(uint8_t mac[6]) {
  if (!mac) return 0;
  IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
  uint64_t seed = 0;
  if (id && id->getLength() >= sizeof seed) memcpy(&seed, id->getBytesNoCopy(), sizeof seed);
  OSSafeReleaseNULL(chosen);
  if (!seed) return 0;
  uint64_t h = 0xcbf29ce484222325ull;
  for (unsigned i = 0; i < 8; ++i) h = (h ^ ((seed >> (8 * i)) & 0xff)) * 0x100000001b3ull;
  for (unsigned i = 0; i < 6; ++i) mac[i] = static_cast<uint8_t>(h >> (8 * i));
  mac[0] = static_cast<uint8_t>((mac[0] & 0xfe) | 0x02);
  return 1;
}

extern "C" void gta4l_wifi_net_start(const uint8_t mac[6]) {
  if (gIf) return;
  // The registry classes derive from the original family's; its metaclasses exist once the family is loaded. Nothing else loads it
  // at this point: its own IONetworkStack personality is removed before IOBSD.
  const OSReturn family = OSKextLoadKextWithIdentifier("com.apple.iokit.IONetworkingFamily");
  if (family != kOSReturnSuccess) {
    log(3, "wifi-net: the original IONetworkingFamily did not load: 0x%x", static_cast<unsigned>(family)); return;
  }
  void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
  if (!handle) { log(3, "wifi-net: network classes: no module handle"); return; }
  gta4l_wifi_net_static_init();
  const OSReturn registered = OSMetaClass::postModLoad(handle);
  if (registered) { log(3, "wifi-net: network classes not registered: %d", static_cast<int>(registered)); return; }
  memcpy(gMac, mac, 6);
  publish_mac(mac);
  gGrp = lck_grp_alloc_init("gta4l-wifi-net", LCK_GRP_ATTR_NULL); gLock = lck_mtx_alloc_init(gGrp, LCK_ATTR_NULL);
  struct ifnet_init_eparams p; memset(&p, 0, sizeof p);
  p.ver = IFNET_INIT_CURRENT_VERSION; p.len = sizeof p; p.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO; p.name = "en"; p.unit = 0; p.family = IFNET_FAMILY_ETHERNET; p.subfamily = IFNET_SUBFAMILY_WIFI; p.type = IFT_ETHER;
  p.output = if_output; p.demux = ether_demux; p.add_proto = ether_add_proto; p.del_proto = ether_del_proto; p.check_multi = ether_check_multi; p.framer = ether_frameout;
  p.ioctl = if_ioctl; p.event = if_event_stub; static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff }; p.broadcast_addr = bcast; p.broadcast_len = 6;
  // Without NX_NOAUTO the stack puts a compatibility nexus in front of a Wi-Fi "en" interface, and its input no longer goes through the
  // interface's own input thread.
  ifnet_t ifp = nullptr; errno_t e = ifnet_allocate_extended(&p, &ifp);
  if (e || !ifp) { log(3, "wifi-net: ifnet allocation failed: %d", e); return; }
  ifnet_set_mtu(ifp, 1500); ifnet_set_flags(ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xffff); ifnet_set_baudrate(ifp, 54000000ULL);
  ifnet_set_hdrlen(ifp, 14); ifnet_set_addrlen(ifp, 6); ifnet_set_eflags(ifp, IFEF_ENQUEUE_MULTI, IFEF_ENQUEUE_MULTI);
  e = ifnet_attach(ifp, nullptr);
  if (e) { log(3, "wifi-net: ifnet attach failed: %d", e); ifnet_release(ifp); return; }
  ifnet_set_lladdr(ifp, mac, 6);
  // A driver of its own interface attaches the packet filter itself: the DHCP client sends through it while the interface has no address.
  e = bpf_attach(ifp, DLT_EN10MB, 14, nullptr, nullptr); if (e) log(3, "wifi-net: packet filter attach failed: %d", e);
  gIf = ifp; ifnet_set_flags(ifp, IFF_UP, IFF_UP);
  nw_wifi_set_events(&gEvents);
  const int ctlErr = controlStart();
  if (ctlErr) log(3, "wifi-ctl: registration failed: %d", ctlErr);
  publish_registry("en0");
  log(6, "wifi-net: en0 is up, capabilities 0x%x", ifnet_capabilities_enabled(ifp));
}
