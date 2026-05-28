#include "sniffer.h"

#include "pcap.h"
#include "usb_out.h"

#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_err.h"

#include <string.h>
#include <sys/time.h>

#ifndef SNIFFER_CHANNEL
#define SNIFFER_CHANNEL 6
#endif

/* PCAP_SNAPLEN (2500) covers AWDL action frames; probe requests are far
 * smaller. The static scratch buffer is safe because esp_wifi calls the
 * promiscuous callback from a single internal task. */
static uint8_t s_scratch[PCAP_WIRE_RECORD_PREFIX_SIZE + PCAP_SNAPLEN];

static volatile uint32_t s_probe_count;
static volatile uint32_t s_awdl_count;
static sniffer_led_cb_t s_led_cb;

static inline bool is_awdl_action(const uint8_t *payload, uint32_t len)
{
    /* Vendor-specific action body: Category(1) + OUI(3) + payload.
     * We need at least header (24) + 4 bytes of body, plus FCS (4) on top
     * of that to even classify safely. */
    if (len < IEEE80211_MGMT_HEADER_LEN + 4) {
        return false;
    }
    const uint8_t *body = payload + IEEE80211_MGMT_HEADER_LEN;
    return body[0] == ACTION_CATEGORY_VENDOR_SPECIFIC
        && body[1] == AWDL_OUI_BYTE_0
        && body[2] == AWDL_OUI_BYTE_1
        && body[3] == AWDL_OUI_BYTE_2;
}

static void IRAM_ATTR sniffer_cb(void *buf, wifi_promiscuous_pkt_type_t type)
{
    /* First-line defence: even though we set the radio filter to MGMT-only,
     * a misconfigured filter or future API change shouldn't leak frames. */
    if (type != WIFI_PKT_MGMT) {
        return;
    }

    wifi_promiscuous_pkt_t *pkt = (wifi_promiscuous_pkt_t *)buf;
    uint32_t len = pkt->rx_ctrl.sig_len;
    if (len < IEEE80211_MGMT_HEADER_LEN) {
        return;
    }

    /* Frame Control is 2 bytes, little-endian.
     *   bits 2..3 = Type (00=management, 01=control, 10=data)
     *   bits 4..7 = Subtype */
    uint16_t fc = (uint16_t)pkt->payload[0] | ((uint16_t)pkt->payload[1] << 8);
    uint8_t ftype   = (fc >> 2) & 0x03;
    uint8_t subtype = (fc >> 4) & 0x0F;
    if (ftype != 0) {
        return;
    }

    bool accept = false;
    bool is_probe = false;
    bool is_awdl = false;
    if (subtype == 4) {                       /* Probe Request */
        accept = true;
        is_probe = true;
    } else if (subtype == 13) {               /* Action */
        if (is_awdl_action(pkt->payload, len)) {
            accept = true;
            is_awdl = true;
        }
    }
    if (!accept) {
        return;
    }

    /* Truncate to snaplen if needed — pcap convention is that orig_len
     * may exceed incl_len and Wireshark will mark the frame as truncated. */
    uint32_t incl = len;
    if (incl > PCAP_SNAPLEN) {
        incl = PCAP_SNAPLEN;
    }

    /* Build the wire record in one contiguous buffer so we can push it to
     * the ring buffer atomically. */
    struct timeval tv;
    gettimeofday(&tv, NULL);
    pcap_write_record_prefix(s_scratch,
                             (uint32_t)tv.tv_sec,
                             (uint32_t)tv.tv_usec,
                             incl, len);
    memcpy(s_scratch + PCAP_WIRE_RECORD_PREFIX_SIZE, pkt->payload, incl);

    if (usb_out_enqueue(s_scratch, PCAP_WIRE_RECORD_PREFIX_SIZE + incl)) {
        if (is_probe) s_probe_count++;
        if (is_awdl)  s_awdl_count++;
        if (s_led_cb) s_led_cb();
    }
}

void sniffer_start(void)
{
    /* WiFi must be initialised in NULL mode for promiscuous capture —
     * STA mode also works but pulls in extra state machines we don't need. */
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_NULL));
    ESP_ERROR_CHECK(esp_wifi_start());

    /* Layer-1 filter: only management frames reach our callback. */
    wifi_promiscuous_filter_t mgmt_only = {
        .filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT,
    };
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous_filter(&mgmt_only));

    /* Explicitly drop all control frames. filter_mask=0 means "no
     * control-frame subtypes pass". Redundant with the MGMT-only filter
     * above but kept for explicit documentation. */
    wifi_promiscuous_filter_t no_ctrl = { .filter_mask = 0 };
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous_ctrl_filter(&no_ctrl));

    ESP_ERROR_CHECK(esp_wifi_set_promiscuous_rx_cb(&sniffer_cb));
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous(true));

    /* Channel must be set *after* promiscuous is enabled; before, the WiFi
     * stack will refuse the call in MODE_NULL. */
    ESP_ERROR_CHECK(esp_wifi_set_channel(SNIFFER_CHANNEL, WIFI_SECOND_CHAN_NONE));
}

void sniffer_set_led_cb(sniffer_led_cb_t cb) { s_led_cb = cb; }

uint32_t sniffer_probe_count(void) { return s_probe_count; }
uint32_t sniffer_awdl_count(void)  { return s_awdl_count;  }
