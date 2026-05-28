#include "pcap.h"

#include <string.h>

/* All multi-byte fields are little-endian on the wire. ESP32 is LE, so
 * memcpy of a uint32_t is identical to a manual byte layout — but we go
 * through explicit shifts here so the format is correct on any compiler
 * regardless of host endianness assumptions. */
static inline void wr_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v      );
    p[1] = (uint8_t)(v >>  8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static inline void wr_u16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v     );
    p[1] = (uint8_t)(v >> 8);
}

void pcap_write_global_header(uint8_t *out)
{
    wr_u32_le(out +  0, 0xa1b2c3d4u);     /* magic_number */
    wr_u16_le(out +  4, 2);                /* version_major */
    wr_u16_le(out +  6, 4);                /* version_minor */
    wr_u32_le(out +  8, 0);                /* thiszone */
    wr_u32_le(out + 12, 0);                /* sigfigs */
    wr_u32_le(out + 16, PCAP_SNAPLEN);     /* snaplen */
    wr_u32_le(out + 20, PCAP_LINKTYPE_IEEE802_11); /* network */
}

void pcap_write_record_prefix(uint8_t *out,
                              uint32_t ts_sec,
                              uint32_t ts_usec,
                              uint32_t incl_len,
                              uint32_t orig_len)
{
    wr_u32_le(out +  0, PCAP_WIRE_SYNC);  /* sync marker (delimiter only) */
    wr_u32_le(out +  4, ts_sec);
    wr_u32_le(out +  8, ts_usec);
    wr_u32_le(out + 12, incl_len);
    wr_u32_le(out + 16, orig_len);
}
