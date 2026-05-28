#include "usb_out.h"

#include "pcap.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/ringbuf.h"
#include "driver/usb_serial_jtag.h"
#include "esp_err.h"
#include "esp_log.h"

#include <string.h>

static RingbufHandle_t s_rb;
static volatile uint32_t s_drops;
static volatile uint32_t s_sent;

/* Sender task — pulls items from the ring buffer and writes them straight
 * to the USB-Serial-JTAG driver. Priority is intentionally low (2) so the
 * WiFi RX task (typically prio 23) always wins CPU; we'd rather queue
 * frames than miss them. */
static void usb_sender_task(void *arg)
{
    (void)arg;
    for (;;) {
        size_t item_size = 0;
        uint8_t *item = (uint8_t *)xRingbufferReceive(s_rb, &item_size, portMAX_DELAY);
        if (item == NULL) {
            continue;
        }
        /* usb_serial_jtag_write_bytes may return a short count when its
         * internal TX ring is full. Loop until the whole item is queued. */
        const uint8_t *p = item;
        size_t remaining = item_size;
        while (remaining > 0) {
            int n = usb_serial_jtag_write_bytes(p, remaining, portMAX_DELAY);
            if (n <= 0) {
                break;
            }
            p += n;
            remaining -= (size_t)n;
        }
        vRingbufferReturnItem(s_rb, item);
        s_sent++;
    }
}

void usb_out_init(void)
{
    /* Belt-and-braces: even though CONFIG_LOG_MAXIMUM_LEVEL_NONE strips log
     * call sites at compile time, also lower the runtime threshold so any
     * library that calls esp_log_write() directly is silenced. */
    esp_log_level_set("*", ESP_LOG_NONE);

    /* Install the interrupt-driven USB-Serial-JTAG driver. Without this,
     * writes fall back to a 64-byte hardware FIFO polled by the CPU and
     * the wire bandwidth is far too low for promiscuous capture. */
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    cfg.tx_buffer_size = 4096;
    cfg.rx_buffer_size = 256;
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&cfg));

    /* RINGBUF_TYPE_NOSPLIT: each Send is delivered to Receive as one whole
     * item. We need this because a PCAP record has an internal length field
     * (incl_len) that the host parser uses to find the next sync — splitting
     * across reads would not desync the host, but receiving partial items
     * here would complicate the sender. */
    s_rb = xRingbufferCreate(USB_OUT_RINGBUF_SIZE, RINGBUF_TYPE_NOSPLIT);
    configASSERT(s_rb != NULL);

    /* Send the pcap global header exactly once at boot. Host script will
     * write its own copy and discard this one (see disambiguation in
     * tools/host_capture.py). */
    uint8_t gh[PCAP_GLOBAL_HEADER_SIZE];
    pcap_write_global_header(gh);
    usb_serial_jtag_write_bytes(gh, sizeof(gh), portMAX_DELAY);

    xTaskCreate(usb_sender_task, "usb_tx", 4096, NULL, 2, NULL);
}

bool usb_out_enqueue(const uint8_t *item, size_t len)
{
    /* Zero-wait Send: if the buffer is full we drop. Blocking here would
     * stall the WiFi task and cause far worse downstream loss. */
    BaseType_t ok = xRingbufferSend(s_rb, item, len, 0);
    if (ok != pdTRUE) {
        s_drops++;
        return false;
    }
    return true;
}

uint32_t usb_out_drops(void)        { return s_drops; }
uint32_t usb_out_frames_sent(void)  { return s_sent; }
