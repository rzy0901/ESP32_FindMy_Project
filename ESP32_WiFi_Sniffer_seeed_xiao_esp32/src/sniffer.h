/*
 * sniffer.h — 802.11 promiscuous capture.
 *
 * Hard-filters at two layers before any frame reaches the host:
 *   1. esp_wifi_set_promiscuous_filter(MGMT)  — radio MAC only delivers
 *      management frames to our callback.
 *   2. Callback-side subtype + AWDL OUI check — only Probe Requests
 *      (subtype 4) and Apple AWDL action frames (subtype 13, vendor
 *      OUI 00:17:F2) are forwarded to the host.
 *
 * Control frames are also explicitly excluded via
 * esp_wifi_set_promiscuous_ctrl_filter() — redundant given the MGMT-only
 * filter above, but it documents intent.
 */
#pragma once

#include <stdint.h>

/* AWDL Apple OUI used to identify AWDL action frames. */
#define AWDL_OUI_BYTE_0  0x00
#define AWDL_OUI_BYTE_1  0x17
#define AWDL_OUI_BYTE_2  0xF2

/* Vendor-specific Action category — first byte of the action body. */
#define ACTION_CATEGORY_VENDOR_SPECIFIC  0x7F

/* 802.11 management header is fixed at 24 bytes for probe requests and
 * action frames (HT Control present only if FC.order=1 — not seen in the
 * frame classes we care about). */
#define IEEE80211_MGMT_HEADER_LEN  24

/* Configure radio, install promiscuous callback, lock to the configured
 * channel and start capture. Called once from app_main. */
void sniffer_start(void);

/* Notification target for the LED — set by main.c via sniffer_set_led_cb().
 * The sniffer callback calls this synchronously on every accepted frame. */
typedef void (*sniffer_led_cb_t)(void);
void sniffer_set_led_cb(sniffer_led_cb_t cb);

/* Stats — accepted-frame counters. */
uint32_t sniffer_probe_count(void);
uint32_t sniffer_awdl_count(void);
