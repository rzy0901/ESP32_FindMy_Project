# FindMy LoRa Range-Test Pipeline

End-to-end stack for tracking Apple FindMy "lost device" beacons over a
LoRa link, with ground-truth measurement so we can quantify exactly where
each packet is lost (drone-side BLE coverage vs LoRa air loss vs bridge
queue overflow). Built for drone-based 拉锯 (range) testing.

---

## System architecture

```
┌─────────────── DRONE (flying / mobile) ────────────────┐
│                                                         │
│  ESP32-WROVER             XIAO ESP32-S3                 │
│  (BLE scanner)  ──UART──► (UART→LoRa bridge)            │
│  GPIO22 TX        ───►    GPIO43 RX                     │
│  GND       ──────────►    GND                           │
│                                                         │
│  All-FindMy scan          Adds seq, throttles nearby    │
│  output format:           Outputs LoRa frame:           │
│  ts,mac,rssi,0xhex,…      <seq>,<ts>,<mac>,<rssi>,…    │
│                                                         │
└──────────────────────────────┬──────────────────────────┘
                               │ LoRa 868 MHz, SF7/BW125
                               ▼
┌──────────── BASE (next to lost device, USB to PC) ─────┐
│                                                         │
│  XIAO ESP32-S3            ESP32-WROVER                  │
│  (LoRa Receiver) ──USB──► PC ◄──USB── (Ground Truth)   │
│  COM7 @ 921600                COM21 @ 115200            │
│  Prints "[RX] rssi=… |        Prints raw scanner        │
│   <bridge payload>"           lines (no seq, no [RX])   │
│                                                         │
│              [LOST FINDMY DEVICE sits in BLE range      │
│               of GT WROVER — GT is the broadcast        │
│               baseline / ground truth]                  │
│                                                         │
└─────────────────────────────────────────────────────────┘
                               │ both USBs
                               ▼
                       index.html dashboard
                       (Web Serial, Chrome/Edge)
```

**Why GT next to the lost device, not next to the drone**: GT is the
"how many broadcasts were emitted" reference. RX shows how many made
it through BLE + LoRa. The two minus each other is total end-to-end
loss. Co-locating GT with the lost device guarantees GT hears 100%
of broadcasts, making it a clean denominator.

---

## Repo map

```
Projects/                          ← git root (rzy0901/ESP32_FindMy_Project)
│
├── ESP32_FindMy_WROVER_BLE_Scanner/
│     ESP-WROVER-Kit firmware. BLE scans all FindMy ads (manufacturer
│     0x004C + subtype 0x12, includes nearby and lost). Output mirrored
│     to USB CDC (115200) AND UART2 (GPIO22 TX). Same firmware is used
│     for both the *drone* WROVER (UART → S3 bridge) and the *base* GT
│     WROVER (USB only). Output format:
│       <ts_us>,<mac>,<rssi>,0x<hex>,<len>,<scan_rsp>,<connectable>,<addr_type>,<event_type>,
│
├── ESP32_FindMy_UART_LoRa_Bridge_seeed_xiao_esp32s3/
│     "Full" bridge firmware for the drone-side S3. Reads UART from
│     WROVER, prepends global seq, throttles nearby per-MAC (LRU 256)
│     + globally (1/s), drops un-throttled lost beacons into a dedicated
│     queue (size 10, ≤2s latency), transmits to base via LoRa. Also
│     emits a heartbeat HB frame every 5s carrying cumulative counters.
│
├── ESP32_FindMy_UART_LoRa_Bridge_LostOnly_seeed_xiao_esp32s3/
│     Stripped-down variant: only forwards lost beacons (payload
│     containing FF 4C 00 12 19). All nearby ads are discarded at the
│     UART boundary, no throttle / no MAC table / single queue. Use
│     this when you only care about lost-beacon delivery and want
│     maximum LoRa airtime / minimum lostDrop. Receiver and dashboard
│     do NOT need to change — HB format is identical.
│
├── ESP32_FindMy_LoRa_Receiver_seeed_xiao_esp32s3/
│     Base-station S3 firmware. Pure RX: prints every received LoRa
│     frame to USB as `[RX] rssi=X snr=Y | <payload>`. Plus the
│     dashboard (`index.html`) sits in this same folder.
│
├── ESP32_FindMy_BLE_LoRa_Scanner_seeed_xiao_esp32s3/
│     Earlier single-board design (one S3 doing BLE + LoRa together).
│     Kept around for reference; not used in current setup.
│
├── ESP32_FindMy_BLE_Scanner_seeed_xiao_esp32s3/
│     Early experiment, ignore for current pipeline.
│
└── ESP32_FindMy_BLE_Scanner_heltec_wireless_stick_lite_v3/
      Same BLE-only scanner code as above, ported to the Heltec
      Wireless Stick Lite V3 (ESP32-S3, *no PSRAM*). Uses
      board = heltec_wifi_lora_32_V3: the installed espressif32
      platform has no dedicated wireless_stick_lite_v3 profile, and
      that profile (same MCU / 8MB partitions) does not enable PSRAM
      — fixing the "PSRAM ID read error: 0x00000000" seen when the
      XIAO config (which forces Octal PSRAM) is flashed to this board.
      No -DARDUINO_USB_CDC_ON_BOOT: Heltec V3 has an onboard CP2102
      USB-UART, so Serial must stay on UART0.
```

---

## LoRa wire format

All LoRa frames are ASCII strings, comma-separated, terminated by an
implicit length (no `\n` over the air). The Receiver wraps each frame
in a USB line: `[RX] rssi=<dB> snr=<dB> | <payload>\n`.

Two payload types:

```
Data frame:
  <seq>,<ts_us>,<mac>,<rssi>,0x<hex>,<adv_data_len>,<scan_rsp_len>,<connectable>,<addr_type>,<event_type>,
  │     │       │     │      │
  │     │       │     │      └─ Full BLE advertisement payload (hex). Lost
  │     │       │     │         beacons contain "FF4C001219" and are 31
  │     │       │     │         bytes (62 hex chars).
  │     │       │     └─ Drone WROVER's BLE RSSI for this advertisement
  │     │       └─ AA:BB:CC:DD:EE:FF lowercase
  │     └─ Drone-side micros since boot (NOT comparable across boards)
  └─ Bridge-assigned monotonic seq number. Consumed for every event the
     bridge tried to forward (lost OR nearby that passed throttle).
     Receiver sees gaps in seq → LoRa link loss + bridge queue overflow.

Heartbeat frame (every 5s):
  HB,<next_seq>,<lostDrops>,<nearbyDrops>,<txerr>,<throttled>,<uptime_s>
  │  │          │            │              │       │           │
  │  │          │            │              │       │           └─ since boot
  │  │          │            │              │       └─ nearby ads suppressed
  │  │          │            │              │           by throttle (LostOnly
  │  │          │            │              │           variant: always 0)
  │  │          │            │              └─ LoRa radio.transmit() errors
  │  │          │            └─ nearby queue overflow (LostOnly: includes HB
  │  │          │                drops too; always 0 for genuine nearby drops)
  │  │          └─ lost queue overflow (the metric to watch — should be 0
  │  │              in steady state)
  │  └─ The next seq the bridge will use. Diffs between consecutive HBs
  │      tell you how many events the drone-side processed in that window.
  └─ Literal marker so the dashboard can distinguish from data frames.
```

Dashboard parsing lives in `parsePayload()` inside `index.html`. The HB
field count check (`p.length < 7`) is the format version — if you ever
add/remove a counter, bump that check.

---

## Dashboard concepts (`index.html`)

### Streams

Two independent Web Serial ports, each with its own reader and buffer:

- `rx` slot — Receiver USB. Provides RX data frames (`devs[mac].pkts`)
  and HB frames (`hbState`).
- `gt` slot — GT WROVER USB. Provides ground-truth BLE detections
  (`gt[mac].pkts`). Never sees HB.

Connections are independent: GT may be off while RX is on, vice versa.

### Recording gate (`recording` boolean)

Live data passes through `parseLine()` regardless of recording state,
so the bridge HB indicator stays alive while you're setting up. But
data ingestion into `devs[]`/`gt[]` is gated at the dispatcher
(`handleParsed`) until **▶ Start** is pressed. **Start also wipes prior
session data** so RX and GT both begin counting from the same instant
— this prevents `deliv > 100%` (which happens when one stream had a
head start).

`loadCSV` calls `addPkt` *directly*, bypassing the gate — so loading
an offline file works regardless of recording state.

### Device aliases

Persistent `mac → deviceName` map in `localStorage['findmy_aliases']`.
The "Devices" section of the sidebar aggregates stats across a device's
member MACs — when the FindMy MAC rotates every ~15 min and you assign
the new MAC to the same device name, the delivery curve continues
seamlessly across the rotation.

Devices section also supports:
- `⭐ / ☆` per-device focus (puts the dashboard in focus mode: hides
  non-focused devices and their MACs; aggregate stats only count
  focused devices; unassigned MACs stay visible because they might be
  the next MAC rotation to assign)
- `✕` delete (unassigns member MACs but keeps their raw packet data)

### MAC list controls

- Search box: substring match on MAC address (case-insensitive)
- Sort dropdown: first-seen / LoRa-RSSI / Drone-BLE / GT-BLE × asc/desc.
  Useful for "find the strongest GT signal" → likely the new rotation
  for your target device. Re-sort is debounced at 500 ms so live packet
  inflow doesn't make rows jump constantly.

### Detail view

Selecting a MAC shows that MAC's data. Selecting a *device* shows the
**union** of its member MACs' packets, time-sorted by wall-clock, so a
device's signal trajectory is continuous across MAC rotations.

Stat cards: RX/GT count, Delivery %, Lost pkts, LoRa RSSI avg, LoRa
SNR avg, Drone BLE avg, GT BLE avg, Selected MAC.

Four charts (2×2 grid):
- **Row 1 (LoRa)**: LoRa RSSI and LoRa SNR
- **Row 2 (BLE-side)**: BLE RSSI (Drone vs GT overlaid) and Delivery %
  (10s buckets)

All time-series x-axes use wall-clock (Date.now() ms), so RX and GT
data align even though their on-device `ts_us` is each board's own
boot clock.

---

## Key design decisions and trade-offs

### Why prepend seq at the bridge, not the WROVER

The WROVER is intentionally kept unmodified — flashing it is annoying
and its firmware is shared between drone-WROVER and base-GT-WROVER. The
S3 bridge already touches every event before LoRa TX, so seq lives
there. Side effect: seq counts events the *drone* heard via BLE; events
the drone missed entirely don't get a seq, so per-MAC LoRa-only loss
attribution from the receiver is not possible (only aggregate).

### Why two queues in the full Bridge

Lost beacons go into `s_lostQueue` (size 10 → ≤2 s max latency) and
nearby ads into `s_nearbyQueue` (size 4). Main loop drains lost queue
first. This guarantees nearby traffic can never fill the queue and
block lost beacons. Queue size on the lost side is deliberately small:
under burst the user accepts dropping rather than buffering > 2 s.
Apple re-broadcasts lost beacons every ~2 s, so a dropped beacon is
naturally re-emitted shortly anyway.

### Why the LostOnly variant exists

Even with throttle + dual queue, the full Bridge spends ~20-30% of
LoRa airtime on nearby ads (the user wanted some visibility into the
environment). For tests where you don't care about nearby at all, the
LostOnly variant gives ~100% airtime to lost beacons; in measurement
this dropped lostDrop from "occasional under burst" to "0 across many
minutes" with ~70% LoRa headroom.

### Why nearby ads have first-sight-block throttling

The naïve per-MAC throttle was undermined by Apple BLE address
randomization (RPA rotates every ~15 min). A "first sight = forward"
rule let every new MAC pass through, defeating the limit. Current
behavior: a never-seen MAC is registered with `now` but blocked; only
after `NEARBY_THROTTLE_MS` (5 s) elapses since first sight will the
next event from that MAC be forwarded.

### Why bridge counters split into `lostDrops` vs `nearbyDrops`

Single `drops` is ambiguous: most non-lost drops are inevitable side
effect of throttle + LoRa pacing and don't matter; lost drops are
mission-critical. Splitting lets the dashboard show only the metric
the user actually cares about (`lostDrop`) and hide the noise.

### Why GT at base, not on the drone

If GT were on the drone (co-located with the source scanner), it
would just duplicate that scanner's coverage — they'd hear (or miss)
the same broadcasts together, so the GT signal would be useless as a
"what was broadcast" reference. Putting GT next to the lost device
guarantees ~100% capture rate, which is what makes it a usable
denominator for the delivery rate.

---

## Operating workflow

```
0.  Flash three boards (one-time):
    - WROVER → ESP32_FindMy_WROVER_BLE_Scanner  (×2: drone + base GT)
    - Drone S3 → either full Bridge or LostOnly Bridge
    - Base S3  → ESP32_FindMy_LoRa_Receiver

1.  Plug Receiver (COM7) and GT WROVER (COM21) into the PC USB.

2.  Open ESP32_FindMy_LoRa_Receiver_seeed_xiao_esp32s3/index.html in
    Chrome or Edge.

3.  [Connect RX] → pick COM7. [Connect GT] → pick COM21.
    Wait until "● bridge alive Ns ago" turns green in the header.

4.  Position the drone at start, target FindMy device near the GT.

5.  [▶ Start] — both streams now count from t=0.

6.  Fly the range test. Watch:
    - Header `deliv X% (N/M)` — overall delivery
    - Per-MAC `lost N` in sidebar — total drops per MAC
    - Delivery % chart in detail view — drone-position-vs-coverage

7.  Hit [■ Recording] to stop. Export CSV, label it, run another pass.

8.  When the target MAC rotates (every ~15 min):
    - In the MACs sidebar pick `sort: GT BLE ↓` — strongest GT signal
      will be the new MAC, since GT sits right next to the target.
    - Click 📎 next to that MAC, type the existing device name. The
      device's delivery curve in the Devices section now continues
      across the rotation.
```

---

## Tunables (search these in code)

| Variable / `#define`        | Where                  | What it controls |
|-----------------------------|------------------------|------------------|
| `LORA_FREQ / BW / SF / CR`  | every firmware         | RF parameters; all four must agree |
| `LORA_POWER`                | every firmware         | TX power dBm |
| `LOST_QUEUE_SIZE`           | full Bridge            | Lost queue depth → max latency (200 ms × N) |
| `NEARBY_QUEUE_SIZE`         | full Bridge            | Nearby queue depth |
| `NEARBY_THROTTLE_MS`        | full Bridge            | Per-MAC nearby rate cap |
| `NEARBY_GLOBAL_INTERVAL_MS` | full Bridge            | Global nearby rate cap |
| `MAC_TABLE_SIZE`            | full Bridge            | LRU table for per-MAC throttle |
| `HB_PERIOD_MS`              | both Bridges           | Heartbeat cadence |
| `QUEUE_SIZE`                | LostOnly Bridge        | Single-queue depth |
| `MAX_PKT / MAX_CHART / MAX_ROWS` | dashboard         | In-memory packet retention per MAC |
| `DELIV_BUCKET_MS`           | dashboard              | Delivery-rate chart bucket size |

---

## CSV format (post-task-7)

```
wall_time,ts_us,mac,lora_rssi,lora_snr,ble_rssi,raw_hex,seq
1715693201234,275750415,d2:14:2e:4e:8e:b6,-58,12.8,-73,0x1EFF4C…,2281
```

- `seq` column appears at the end; older 7-column CSVs still load
  cleanly (seq stays NaN for those rows).
- Currently only the RX stream is exported. GT data is NOT in the
  CSV. If offline GT analysis becomes important, we'd need a second
  CSV format or a stream column.

---

## Known limitations / open questions

- **Per-MAC LoRa-only loss** cannot be computed: a missing seq on the
  Receiver side belongs to *some* MAC that the bridge processed, but
  without per-MAC counters on the bridge we can't tell which. Per-MAC
  *end-to-end* loss (GT count − RX count) is what we report.
- **MAC rotation detection** is fully manual. The dashboard surfaces
  candidates via the GT-RSSI sort but doesn't auto-merge. By design
  per the user's preference (false positives are worse than friction).
- **WROVER `ts_us` is per-board boot time**, so it's never directly
  comparable across the drone WROVER and base GT WROVER. Dashboard
  charts therefore use wall-clock `Date.now()` as the x-axis.
- **Web Serial requires Chrome/Edge**. No Firefox/Safari support.
