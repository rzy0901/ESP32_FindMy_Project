// XIAO ESP32S3 — UART → LoRa bridge (Step 2: 加上 LoRa 转发)
//
// 物理连线：
//   XIAO GPIO43 (UART1 RX) ←─ WROVER TX 引脚         ← FindMy 扫描数据从这里进来
//   XIAO GPIO44 (UART1 TX) ─→ WROVER RX 引脚         (本固件未使用)
//   GND ↔ GND（务必共地）
//   Wio-SX1262 通过 XIAO 底部 B2B 连接器, 沿用 ESP32_FindMy_BLE_LoRa_Scanner 同套引脚
//
// 行为:
//   1) 把 UART1 收到的字节实时透传到 USB CDC, 心跳里报 rx_bytes/rx_lines, 方便观察
//   2) 按 '\n' 切行, 只把"数据行"(以数字开头的扫描行)入队, 跳过 [boot]/[alive]/表头
//   3) 一个轻量队列把行缓存起来, 主循环再从队列里取一行用 LoRa 发出去
//   4) Serial1 RX FIFO 调大到 4096, 防止 LoRa 发送阻塞期间 (≈200ms) UART 丢字节
//   5) 每条数据行前拼一个全局 seq 计数器:  "<seq>,<原始 WROVER 行>"
//      接收端通过 seq 间隙直接看出 LoRa 链路丢包
//   6) 每 5s 入队一帧心跳:
//        "HB,<next_seq>,<lostDrops>,<nearbyDrops>,<txerr>,<throttled>,<uptime_s>"
//      lostDrops / nearbyDrops 分开报: 用户只关心 lostDrops (=lostQueue 满, 真丢)
//   7) Lost beacon (payload 含 FF4C001219) 全转;
//      其他 FindMy ad 按 MAC 节流, 同一 MAC 每 NEARBY_THROTTLE_MS 最多 1 条
//      被节流抑制的事件 *不* 消耗 seq (避免被算作丢包)

#include <Arduino.h>
#include <RadioLib.h>
#include "freertos/queue.h"

// ── UART (来自 WROVER) ───────────────────────────────────────────
#define UART_RX_PIN    44      // XIAO GPIO43 (silkscreen D6)  ← WROVER TX
#define UART_TX_PIN    43      // XIAO GPIO44 (silkscreen D7)  → WROVER RX
#define UART_BAUD      115200

// ── Wio-SX1262 引脚（与 ESP32_FindMy_BLE_LoRa_Scanner 完全一致）────
#define LORA_SCK       7
#define LORA_MISO      8
#define LORA_MOSI      9
#define LORA_NSS       41
#define LORA_DIO1      39
#define LORA_NRST      42
#define LORA_BUSY      40
#define LORA_RF_SW     38      // HIGH=TX, LOW=RX/Idle

// ── LoRa RF 参数（与接收端 ESP32_FindMy_LoRa_Receiver 完全一致）────
#define LORA_FREQ      868.0f
#define LORA_BW        125.0f
#define LORA_SF        7
#define LORA_CR        5
#define LORA_POWER     22

// ── 行缓冲 / 队列 ────────────────────────────────────────────────
#define LINE_BUF            220     // 单行最长 (WROVER 行 ≈ 100~150) + 至多 11 字节 seq 前缀
#define UART_RX_FIFO        4096    // 加大 Serial1 RX 缓冲
#define HB_PERIOD_MS        5000    // LoRa 心跳周期

// 双队列设计: lost beacon 走优先队列, nearby 走次要队列, 主循环先抽 lost.
// 队列大小直接换算成"最坏排队延迟"(LoRa ~200ms/帧):
//   LOST_QUEUE_SIZE   = 10  →  lost 最坏延迟 2.0s
//   NEARBY_QUEUE_SIZE = 4   →  nearby 独立缓冲, 不抢 lost 资源
// burst 超出 LoRa 物理上限时, 宁可丢 (依赖 FindMy 协议层 2s 重广播补偿),
// 也不接受 > 2s 的排队延迟.
#define LOST_QUEUE_SIZE     10
#define NEARBY_QUEUE_SIZE   4

// ── nearby ad 节流 ───────────────────────────────────────────────
//   lost beacon 100% bypass 节流, 直接进 lost 队列.
//   nearby 要同时通过两层节流, 然后进它自己的小队列:
//     1. per-MAC throttle: 同 MAC 5s 一条; 首次见到 → 也挡, 只登记时间戳
//        (上一版"首次见放行"被 Apple MAC 随机化绕过, 改成阻塞)
//     2. 全局 nearby cap: 整体 1/s, 不管 MAC 多丰富
//   (旧的 NEARBY_QUEUE_RESERVE 三层防护已不需要 — nearby 有独立队列了)
#define NEARBY_THROTTLE_MS         5000    // 同一 MAC nearby 最快多少 ms 转一次
#define NEARBY_GLOBAL_INTERVAL_MS  1000    // 所有 nearby 合计最快多少 ms 一条
#define MAC_TABLE_SIZE             256     // LRU 表槽数 (10 字节/槽 → 2.5 KB)

SX1262 radio = new Module(LORA_NSS, LORA_DIO1, LORA_NRST, LORA_BUSY, SPI);
static QueueHandle_t s_lostQueue;     // 优先队列: lost beacon
static QueueHandle_t s_nearbyQueue;   // 次要队列: nearby ad (含心跳)

// ── 统计 ─────────────────────────────────────────────────────────
static volatile uint32_t g_bytes  = 0;   // UART 收到的总字节
static volatile uint32_t g_lines  = 0;   // UART 切出的总行数
static volatile uint32_t g_data   = 0;   // 通过过滤入队的"数据行"数
static volatile uint32_t g_sent   = 0;   // LoRa 成功发出的行数
static volatile uint32_t g_txerr  = 0;   // LoRa 发送错误次数
static volatile uint32_t g_lostDrops   = 0; // lostQueue 满 → lost beacon 丢 (用户唯一在意的)
static volatile uint32_t g_nearbyDrops = 0; // nearbyQueue 满 / 心跳入队失败 / 行超长
static volatile uint32_t g_throttled   = 0; // 被 nearby 节流主动丢弃的行数
static uint32_t          g_seq         = 0; // 下一帧 LoRa 数据包的序列号 (写入 payload 首段)

// ── nearby 节流: MAC LRU 表 + 全局速率计 ────────────────────────
struct MacEntry {
    uint8_t  mac[6];
    uint32_t lastMs;       // 0 表示槽空闲
};
static MacEntry  s_macTable[MAC_TABLE_SIZE] = {};
static uint32_t  s_lastNearbyMs = 0;   // 上一次放行 nearby 的 millis()

// ── 行内累积缓冲（仅主循环 task 访问）──────────────────────────────
static char    s_lineBuf[LINE_BUF];
static size_t  s_lineLen = 0;

// 只把扫描数据行通过 LoRa 发出去 — 跳过 [boot]/[alive]/表头
static inline bool isDataLine(const char* line) {
    return line[0] >= '0' && line[0] <= '9';
}

// Lost beacon = payload 内含 Apple FindMy lost marker (manufacturer 0x004C
// + subtype 0x12 + status 0x19)。WROVER 已经做过 FindMy 大过滤, 只需在 hex
// 段里找 "FF4C001219" 即可, 不需要再校验长度。
static inline bool isLostBeacon(const char* line) {
    return strstr(line, "FF4C001219") != nullptr;
}

// 从 "ts,mac,..." 行里解析第二个字段 (MAC) 成 6 字节。失败返回 false。
static bool extractMac(const char* line, uint8_t out[6]) {
    const char* p = strchr(line, ',');
    if (!p) return false;
    unsigned m[6];
    if (sscanf(p + 1, "%x:%x:%x:%x:%x:%x",
               &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6) return false;
    for (int i = 0; i < 6; i++) out[i] = (uint8_t)m[i];
    return true;
}

// 节流: 同一 MAC 距上次转发不到 NEARBY_THROTTLE_MS 就返回 false (抑制)
// 否则更新表并返回 true (放行)。表满时替换最老一槽。
// 注意: 首次见到的 MAC 也返回 false (只登记时间戳), 第二次距首次 ≥5s 才放行。
// 这是为了对抗 Apple BLE 地址随机化 — 上一版"首次见放行"被 MAC 轮换绕过。
static bool throttlePass(const uint8_t mac[6], uint32_t nowMs) {
    int      oldestIdx = 0;
    uint32_t oldestMs  = UINT32_MAX;
    for (int i = 0; i < MAC_TABLE_SIZE; i++) {
        if (s_macTable[i].lastMs != 0 &&
            memcmp(s_macTable[i].mac, mac, 6) == 0) {
            if (nowMs - s_macTable[i].lastMs >= NEARBY_THROTTLE_MS) {
                s_macTable[i].lastMs = nowMs;
                return true;
            }
            return false;
        }
        if (s_macTable[i].lastMs < oldestMs) {
            oldestMs  = s_macTable[i].lastMs;
            oldestIdx = i;
        }
    }
    // 首次见这个 MAC — 占用最老槽, 登记时间, 但 *不* 放行
    memcpy(s_macTable[oldestIdx].mac, mac, 6);
    s_macTable[oldestIdx].lastMs = (nowMs == 0) ? 1 : nowMs;  // 0 是空闲哨兵
    return false;
}

static void loraSend(const char* msg, size_t len) {
    digitalWrite(LORA_RF_SW, HIGH);            // → TX
    int state = radio.transmit((uint8_t*)msg, len);
    digitalWrite(LORA_RF_SW, LOW);             // ← Idle/RX

    if (state == RADIOLIB_ERR_NONE) {
        g_sent++;
    } else {
        g_txerr++;
        Serial.printf("\n[LoRa] TX err code=%d  (line=%u bytes)\n", state, (unsigned)len);
    }
}

void setup() {
    Serial.begin(115200);     // USB CDC → PC
    delay(1500);
    Serial.println();
    Serial.println("[boot] XIAO ESP32S3 UART → LoRa bridge");
    Serial.printf ("[boot] UART1: RX=GPIO%d  TX=GPIO%d  baud=%d  8N1  rxFifo=%d\n",
                   UART_RX_PIN, UART_TX_PIN, UART_BAUD, UART_RX_FIFO);

    Serial1.setRxBufferSize(UART_RX_FIFO);     // 必须在 begin() 之前
    Serial1.begin(UART_BAUD, SERIAL_8N1, UART_RX_PIN, UART_TX_PIN);

    // ── LoRa 初始化 ──
    pinMode(LORA_RF_SW, OUTPUT);
    digitalWrite(LORA_RF_SW, LOW);
    SPI.begin(LORA_SCK, LORA_MISO, LORA_MOSI, LORA_NSS);

    Serial.print("[LoRa] init... ");
    int state = radio.begin(LORA_FREQ, LORA_BW, LORA_SF, LORA_CR,
                            RADIOLIB_SX126X_SYNC_WORD_PRIVATE, LORA_POWER,
                            8, 1.8f, true);
    if (state != RADIOLIB_ERR_NONE) {
        while (true) {
            Serial.printf("FAIL code=%d\n", state);
            delay(3000);
        }
    }
    Serial.printf("OK  freq=%.1fMHz  BW=%.0fkHz  SF%d  CR4/%d  Pwr=%ddBm\n",
                  LORA_FREQ, LORA_BW, LORA_SF, LORA_CR, LORA_POWER);

    s_lostQueue   = xQueueCreate(LOST_QUEUE_SIZE,   LINE_BUF);
    s_nearbyQueue = xQueueCreate(NEARBY_QUEUE_SIZE, LINE_BUF);
    if (!s_lostQueue || !s_nearbyQueue) {
        Serial.println("[boot] FATAL: queue create failed");
        while (true) delay(1000);
    }
    Serial.printf("[boot] queues: lost=%d (≤%dms latency) nearby=%d\n",
                  LOST_QUEUE_SIZE, LOST_QUEUE_SIZE * 200, NEARBY_QUEUE_SIZE);

    Serial.println("[boot] ready, waiting for WROVER scanner data...");
}

void loop() {
    // ── 1) 把 UART1 进来的字节切成行, 数据行入队, 全部透传到 USB ──
    while (Serial1.available()) {
        int c = Serial1.read();
        Serial.write(c);                       // mirror → USB (诊断用)
        g_bytes++;

        if (c == '\r') continue;               // 吃掉 CR, 只看 LF
        if (c == '\n') {
            g_lines++;
            if (s_lineLen > 0) {
                s_lineBuf[s_lineLen] = '\0';
                if (isDataLine(s_lineBuf)) {
                    bool         lost = isLostBeacon(s_lineBuf);
                    QueueHandle_t targetQ;
                    bool         forward;

                    if (lost) {
                        // ── lost beacon: bypass 节流, 直接进 lost 队列 ──
                        targetQ = s_lostQueue;
                        forward = true;
                    } else {
                        // ── nearby: 两层节流, 进 nearby 队列 ──
                        //   a. per-MAC: 同 MAC 5s 限一条 (首次见也挡)
                        //   b. 全局 cap: 所有 nearby 合计 1/s
                        uint32_t nowMs = millis();
                        uint8_t  mac[6];

                        bool perMacOk = true;
                        if (extractMac(s_lineBuf, mac)) {
                            perMacOk = throttlePass(mac, nowMs);
                        }
                        bool globalOk = (nowMs - s_lastNearbyMs >=
                                         NEARBY_GLOBAL_INTERVAL_MS);

                        targetQ = s_nearbyQueue;
                        forward = perMacOk && globalOk;
                        if (forward) s_lastNearbyMs = nowMs;
                    }

                    if (!forward) {
                        g_throttled++;         // 主动抑制, 不消耗 seq
                    } else {
                        // 拼帧:  "<seq>,<WROVER 原行>"
                        char framed[LINE_BUF];
                        int  n = snprintf(framed, LINE_BUF, "%lu,%s",
                                          (unsigned long)g_seq, s_lineBuf);
                        g_seq++;               // 队列满时 seq 仍消耗
                                               // → 接收端看 seq 间隙 = burst 溢出
                        bool ok = (n > 0 && n < (int)LINE_BUF);
                        if (ok && xQueueSend(targetQ, framed, 0) == pdTRUE) {
                            g_data++;
                        } else {
                            // 目标队列满 — burst 超过 LoRa 能力. 分开计数:
                            if (lost) g_lostDrops++;
                            else      g_nearbyDrops++;
                        }
                    }
                }
                s_lineLen = 0;
            }
        } else if (s_lineLen < LINE_BUF - 1) {
            s_lineBuf[s_lineLen++] = (char)c;
        } else {
            // 行超长 — 丢弃整行, 等下一个 '\n' 重新开始
            // 归到 nearby_drops (不知道是 lost 还是 nearby, lost beacon 行 ~120 字
            // 远低于 LINE_BUF, 实际几乎不会触发)
            s_lineLen = 0;
            g_nearbyDrops++;
        }
    }

    // ── 2) 优先抽 lost 队列, 空了再抽 nearby 队列 (transmit 阻塞 ~200ms)──
    char line[LINE_BUF];
    if (xQueueReceive(s_lostQueue,   line, 0) == pdTRUE ||
        xQueueReceive(s_nearbyQueue, line, 0) == pdTRUE) {
        size_t len = strlen(line);
        loraSend(line, len);
    }

    // ── 3) 每 5s: (a) 入队一帧 LoRa 心跳; (b) USB 打一行 alive 诊断 ──
    static uint32_t lastHB = 0;
    uint32_t now = millis();
    if (now - lastHB >= HB_PERIOD_MS) {
        lastHB = now;

        // (a) LoRa 心跳走 nearby 队列(它不属于 lost):
        //     "HB,<next_seq>,<lostDrops>,<nearbyDrops>,<txerr>,<throttled>,<uptime_s>"
        //     全是累计值, dashboard 取相邻两帧差 = 窗口变化
        char hb[LINE_BUF];
        snprintf(hb, LINE_BUF, "HB,%lu,%u,%u,%u,%u,%lu",
                 (unsigned long)g_seq,
                 (unsigned)g_lostDrops,
                 (unsigned)g_nearbyDrops,
                 (unsigned)g_txerr,
                 (unsigned)g_throttled,
                 (unsigned long)(now / 1000));
        if (xQueueSend(s_nearbyQueue, hb, 0) != pdTRUE) {
            g_nearbyDrops++;                    // 心跳自己也喂不进队列 — 计入 nearby
        }

        // (b) USB 诊断行 — 分别报两类 drops 和两个队列的水位
        Serial.printf("\n[alive] uptime=%lus  rx=%uB/%uL  data=%u  sent=%u  txerr=%u  lostDrop=%u  nbDrop=%u  thr=%u  seq=%lu  qL=%u  qN=%u  heap=%u\n",
                      (unsigned long)(now / 1000),
                      (unsigned)g_bytes,
                      (unsigned)g_lines,
                      (unsigned)g_data,
                      (unsigned)g_sent,
                      (unsigned)g_txerr,
                      (unsigned)g_lostDrops,
                      (unsigned)g_nearbyDrops,
                      (unsigned)g_throttled,
                      (unsigned long)g_seq,
                      (unsigned)uxQueueMessagesWaiting(s_lostQueue),
                      (unsigned)uxQueueMessagesWaiting(s_nearbyQueue),
                      (unsigned)ESP.getFreeHeap());
    }
}
