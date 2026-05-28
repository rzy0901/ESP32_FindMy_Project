# ESP32_WiFi_Sniffer_seeed_xiao_esp32

A focused 802.11 sniffer firmware for the **Seeed Studio XIAO ESP32-S3**, built
with **PlatformIO + ESP-IDF**. It captures only what is interesting for Apple
ecosystem research:

| Frame                  | Type / Subtype | Extra check                |
|------------------------|----------------|----------------------------|
| Probe Request          | Mgmt / 4       | —                          |
| AWDL Action Frame      | Mgmt / 13      | Category 0x7F + OUI 00:17:F2 |

Everything else is dropped in the radio MAC (`esp_wifi_set_promiscuous_filter`)
or in the callback, so USB bandwidth and host CPU stay free for the frames
you care about.

The board streams standard libpcap records over its on-board USB-Serial-JTAG
port; a small Python script on the host writes a `.pcap` file or pipes it
into a live Wireshark session.

```
[Wi-Fi] → ESP32-S3 (promisc, Ch 6)
              │
              │ ring buffer (16 KB)
              ▼
       [USB-Serial-JTAG]
              │
              ▼
        host_capture.py
         ┌──────┴──────┐
       .pcap    \\.\pipe → Wireshark
```

## Hardware

- **Seeed Studio XIAO ESP32-S3** (board id `seeed_xiao_esp32s3`)
- USB-C cable to host PC
- On-board user LED on **GPIO 21**

## Build & flash

```bash
pio run                    # compile
pio run -t upload          # flash
pio device monitor         # optional: see ROM banner only (logs are stripped)
```

> Log output is compiled out (`CONFIG_LOG_MAXIMUM_LEVEL_NONE=y`) — the USB
> stream is pure binary PCAP. Don't expect any text on `pio device monitor`
> after boot. The LED is your status indicator.

## LED behaviour

| State                  | LED (GPIO 21) |
|------------------------|---------------|
| Booting                | Off           |
| Ready / streaming      | Solid on      |
| Accepted frame         | ~50 ms off blip |

## PC-side: install dependencies

```bash
cd tools
pip install -r requirements.txt
# Windows live mode also needs:  pip install pywin32
```

## Mode A — offline capture

```bash
python host_capture.py --port COM37 --output capture.pcap
# Linux/macOS:  --port /dev/ttyACM0  or  /dev/cu.usbmodem...
```

Hit `Ctrl+C` when you've collected enough. Then:

```bash
wireshark capture.pcap
```

## Mode B — live to Wireshark

### Linux / macOS

```bash
python host_capture.py --port /dev/ttyACM0 --live
# also archive at the same time:
python host_capture.py --port /dev/ttyACM0 --live --output session.pcap
```

The script creates `/tmp/xiao_sniffer.pcap` as a FIFO and launches
`wireshark -k -i /tmp/xiao_sniffer.pcap` automatically.

### Windows

```powershell
python host_capture.py --port COM3 --live
```

This creates `\\.\pipe\xiao_sniffer` (requires **pywin32**) and tries to
launch the standard Wireshark install at
`C:\Program Files\Wireshark\Wireshark.exe`. Override with
`--wireshark-path "...\Wireshark.exe"` if you installed it elsewhere.

If Wireshark isn't found, the script prints the pipe path so you can add it
under **Capture → Manage Interfaces → Pipes** and start manually.

## Useful Wireshark filters

| Goal                              | Display filter                                                                  |
|-----------------------------------|---------------------------------------------------------------------------------|
| Only Probe Requests               | `wlan.fc.type_subtype == 0x04`                                                  |
| Only AWDL                         | `wlan.fc.type_subtype == 0x0d and wlan.fixed.category_code == 127 and wlan.tag.oui == 0x0017f2` |
| Probe Requests for one SSID       | `wlan.ssid == "MyWiFi"`                                                         |
| Frames from a specific MAC        | `wlan.sa == aa:bb:cc:dd:ee:ff`                                                  |

## Wire format

Per-frame on USB:

```
+--------------------+--------------------+-----------------------+
| 4 B  0xA1B2C3D4    | 16 B record header | N B raw 802.11 frame  |
| (sync, LE on wire) | ts_sec, ts_usec,   | (matches incl_len)    |
|                    | incl_len, orig_len |                       |
+--------------------+--------------------+-----------------------+
```

On boot the firmware also sends a single 24-byte pcap global header (LinkType
105, snaplen 2500). `host_capture.py` writes its own global header to the
output file and skips the firmware's copy if it arrives — that way you can
plug the host in *after* the device booted and still recover a valid
`.pcap`.

## Architecture (firmware)

| File         | Responsibility                                                              |
|--------------|-----------------------------------------------------------------------------|
| `main.c`     | NVS init, LED, app_main entry                                               |
| `sniffer.c`  | Promiscuous config, hardware MGMT-only filter, subtype + AWDL OUI check     |
| `pcap.c`     | LE-safe encoders for the global header and the per-record prefix             |
| `usb_out.c`  | USB-Serial-JTAG driver install, 16 KB FreeRTOS ring buffer, sender task     |

Two FreeRTOS tasks own the data path:

- **WiFi RX task** (created by `esp_wifi_start`) — calls `sniffer_cb`, which
  filters frames and pushes the wire record into the ring buffer with
  `xRingbufferSend(..., 0)`. **No blocking I/O here.** Buffer full ⇒ drop.
- **USB sender task** (priority 2, 4 KB stack) — pops items and writes them
  through the interrupt-driven USB-Serial-JTAG driver. Low priority by design
  so WiFi never starves.

## Optional extension: Radiotap

The current build emits LinkType 105 (`LINKTYPE_IEEE802_11`) — no per-frame
RSSI / channel / rate. To add Radiotap (LinkType 127):

1. Change `PCAP_LINKTYPE_IEEE802_11` in `pcap.h` to `127`.
2. In `sniffer.c`, build a small Radiotap header (8 B Radiotap base + your
   chosen present-mask + fields populated from `pkt->rx_ctrl`) and prepend
   it to the frame data before copying into `s_scratch`.
3. Update `orig_len` / `incl_len` to include the Radiotap header length.

The host script is Radiotap-agnostic — it'll forward whatever LinkType the
global header advertises and Wireshark will dissect accordingly.

## Troubleshooting

**No frames captured.**
- Confirm channel 6 actually has traffic — sniff with another tool (e.g.
  `airodump-ng -c 6 wlan0mon`) for a baseline.
- Apple AWDL hops fast across 6, 44, 149. If you're after AWDL only, expect
  long quiet intervals on ch 6 between Probe Request bursts.
- Check the LED: solid on means we got past `sniffer_start()`. Steady blips
  mean frames *are* arriving — if you see blips but no pcap data, the host
  script is the problem.

**Host script reports "device disconnected" / serial error.**
- On Linux check `dmesg`; the XIAO may renumerate to `/dev/ttyACM1` after
  reboot.
- On macOS the device shows up as `/dev/cu.usbmodem<serial>` — `ls /dev/cu.*`.

**Wireshark complains about the pcap.**
- Open it with `tshark -r capture.pcap -V` to see the first malformed
  record. If everything past byte N is garbage, the host probably crashed
  mid-record — check `stderr` for tracebacks.

**Wireshark can't open the named pipe (Windows).**
- Confirm `pywin32` is installed (`python -c "import win32pipe"`).
- The pipe is created with one max instance; only one Wireshark may attach.
- If Wireshark is already running, use **Capture → Options → Manage
  Interfaces → Pipes → New** and type `\\.\pipe\xiao_sniffer`.

**Drops counter climbing.**
- Increase `USB_OUT_RINGBUF_SIZE` in `usb_out.h` (32 KB is fine).
- The host is reading too slowly — close other apps or reduce `--output`'s
  destination to a local SSD (avoid network shares for live capture).
