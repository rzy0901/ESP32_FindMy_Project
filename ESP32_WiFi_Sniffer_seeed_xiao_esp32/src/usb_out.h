/*
 * usb_out.h — Ring-buffered USB-Serial-JTAG output.
 *
 * The promiscuous callback runs in the WiFi RX task context. We *must not*
 * call blocking I/O there (USB writes can stall for several ms when the
 * host isn't draining), so we hand frames off via a FreeRTOS ring buffer
 * to a low-priority sender task that owns the USB driver.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Size of the inter-task ring buffer (bytes). 16 KB matches the spec —
 * roughly 6 worst-case AWDL action frames or ~60 probe requests in flight. */
#define USB_OUT_RINGBUF_SIZE  (16 * 1024)

/* Initialise the USB-Serial-JTAG driver, allocate the ring buffer, send the
 * one-shot pcap global header, and spawn the sender task. */
void usb_out_init(void);

/* Enqueue one wire-frame for transmission. `item` is the full byte sequence
 * (sync + record header + frame data). Non-blocking: returns false if the
 * ring buffer is full (caller can increment a drop counter). */
bool usb_out_enqueue(const uint8_t *item, size_t len);

/* Statistics — read from any task. */
uint32_t usb_out_drops(void);
uint32_t usb_out_frames_sent(void);
