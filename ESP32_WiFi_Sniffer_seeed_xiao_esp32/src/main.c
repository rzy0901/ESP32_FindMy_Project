/*
 * main.c — XIAO ESP32-S3 WiFi sniffer entry point.
 *
 * Boot sequence:
 *   1. NVS init (required by esp_wifi).
 *   2. LED init on GPIO 21 (lit solid = ready, briefly off on each frame).
 *   3. USB-Serial-JTAG driver + sender task + pcap global header.
 *   4. WiFi promiscuous mode locked to channel SNIFFER_CHANNEL.
 *
 * After app_main returns, the WiFi RX task and the USB sender task run the
 * data path entirely. The main task is left idle.
 */
#include "sniffer.h"
#include "usb_out.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "nvs_flash.h"

#define LED_GPIO        GPIO_NUM_21
#define LED_BLINK_US    (50 * 1000)   /* 50 ms off-pulse per accepted frame */

static esp_timer_handle_t s_led_timer;

/* Restore the LED to solid-on when the one-shot timer fires. */
static void led_restore_cb(void *arg)
{
    (void)arg;
    gpio_set_level(LED_GPIO, 1);
}

/* Called from the sniffer callback on every accepted frame. We pulse the
 * LED *off* (rather than on) because the ready-state is solid-on per spec.
 * esp_timer is used instead of vTaskDelay so the callback returns quickly. */
static void led_pulse(void)
{
    gpio_set_level(LED_GPIO, 0);
    esp_timer_stop(s_led_timer);                /* cheap if not running */
    esp_timer_start_once(s_led_timer, LED_BLINK_US);
}

static void led_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << LED_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    gpio_set_level(LED_GPIO, 0);                /* off until boot complete */

    const esp_timer_create_args_t targs = {
        .callback = led_restore_cb,
        .name = "led_restore",
    };
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_led_timer));
}

void app_main(void)
{
    esp_err_t r = nvs_flash_init();
    if (r == ESP_ERR_NVS_NO_FREE_PAGES || r == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    led_init();
    usb_out_init();                    /* sends pcap global header */
    sniffer_set_led_cb(led_pulse);
    sniffer_start();                   /* WiFi up + promiscuous on ch 6 */

    /* Boot complete — LED solid on. */
    gpio_set_level(LED_GPIO, 1);

    /* Hand off to the data-path tasks. app_main can return on ESP-IDF but
     * leaving it parked here is harmless and clearer than returning. */
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
