/*
 * pcap.h — PCAP wire format helpers.
 *
 * We emit *libpcap* records (LinkType 105 = IEEE 802.11). The on-wire stream
 * differs from a normal .pcap file in one detail: every record is prefixed
 * with a 4-byte sync marker (0xA1B2C3D4, little-endian on the wire) so the
 * PC-side splitter can resynchronise after USB stalls or hot-plugs.
 *
 * The 24-byte global header is sent once at boot. The host writes its own
 * global header to disk and discards the firmware's copy if it sees one —
 * see the disambiguation rule in host_capture.py.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>

#define PCAP_LINKTYPE_IEEE802_11      105
#define PCAP_SNAPLEN                  2500

/* Sync marker that prefixes every record on the wire. The value matches
 * libpcap's own magic so a stuck stream still "looks like" pcap data, but
 * the host treats it purely as a delimiter — see README. */
#define PCAP_WIRE_SYNC                0xA1B2C3D4u

#define PCAP_GLOBAL_HEADER_SIZE       24
#define PCAP_RECORD_HEADER_SIZE       16
#define PCAP_WIRE_RECORD_PREFIX_SIZE  (4 + PCAP_RECORD_HEADER_SIZE)

/* Fill `out` (>= PCAP_GLOBAL_HEADER_SIZE bytes) with the standard pcap
 * global header in little-endian. */
void pcap_write_global_header(uint8_t *out);

/* Fill `out` (>= PCAP_WIRE_RECORD_PREFIX_SIZE bytes) with the 4-byte sync
 * marker followed by the 16-byte record header. */
void pcap_write_record_prefix(uint8_t *out,
                              uint32_t ts_sec,
                              uint32_t ts_usec,
                              uint32_t incl_len,
                              uint32_t orig_len);
