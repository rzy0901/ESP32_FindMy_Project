// XIAO ESP32S3 — UART → LoRa bridge, *LOST-ONLY* VARIANT
//
// 跟原 ESP32_FindMy_UART_LoRa_Bridge_seeed_xiao_esp32s3 同硬件、同接线、同 LoRa
// RF 参数、同 LoRa payload 格式. 唯一区别: 这版**只转发 FindMy lost beacon**,
// 所有 nearby ad 在入口处直接丢弃, 既不进队列也不消耗 seq.
//
// 用途: 把 LoRa airtime 100% 留给 lost beacon, 进一步压低 lostDrop.
//       Receiver 端 / Dashboard 不用换 — HB 字段格式与原 Bridge 完全一致.
//
// 物理连线:
//   XIAO GPIO43 (UART1 RX) ←─ WROVER TX (GPIO22)
//   XIAO GPIO44 (UART1 TX) ─→ WROVER RX (GPIO21, 本固件未使用)
//   GND ↔ GND
//   Wio-SX1262 通过 XIAO 底部 B2B 连接器

#include <Arduino.h>
#include <RadioLib.h>
#include "freertos/queue.h"

// ── UART ─────────────────────────────────────────────────────────
#define UART_RX_PIN    44
#define UART_TX_PIN    43
#define UART_BAUD      115200

// ── Wio-SX1262 引脚 (与原 Bridge / Receiver 完全一致) ─────────────
#define LORA_SCK       7
#define LORA_MISO      8
#define LORA_MOSI      9
#define LORA_NSS       41
#define LORA_DIO1      39
#define LORA_NRST      42
#define LORA_BUSY      40
#define LORA_RF_SW     38

// ── LoRa RF 参数 (与 Receiver 完全一致) ─────────────────────────
#define LORA_FREQ      868.0f
#define LORA_BW        125.0f
#define LORA_SF        7
#define LORA_CR        5
#define LORA_POWER     22

// ── 队列 ────────────────────────────────────────────────────────
// 单队列容纳 lost beacons + HB.
//   QUEUE_SIZE=10 → 最坏排队延迟 = 10 × 200ms = 2.0s (跟原 Bridge 的 lostQueue
//   设定一致). HB 偶尔在 burst 时被挤掉无所谓, 下次 5s 又会来一帧.
#define LINE_BUF       220
#define QUEUE_SIZE     10
#define UART_RX_FIFO   4096
#define HB_PERIOD_MS   5000

SX1262 radio = new Module(LORA_NSS, LORA_DIO1, LORA_NRST, LORA_BUSY, SPI);
static QueueHandle_t s_loraQueue;

// ── 计数器 ──────────────────────────────────────────────────────
static volatile uint32_t g_bytes      = 0; // UART 总字节
static volatile uint32_t g_lines      = 0; // UART 切出的总行
static volatile uint32_t g_lost       = 0; // 通过过滤入队的 lost beacon 数
static volatile uint32_t g_discarded  = 0; // 非 lost 数据行被静默丢弃 (诊断)
static volatile uint32_t g_sent       = 0; // LoRa 成功 TX 行
static volatile uint32_t g_txerr      = 0; // LoRa TX 错误
static volatile uint32_t g_lostDrops  = 0; // 队列满 / HB 入队失败 (任何东西丢)
static uint32_t          g_seq        = 0; // 全局 seq, 与原 Bridge 兼容

// ── 行缓冲 (仅主循环访问) ────────────────────────────────────────
static char    s_lineBuf[LINE_BUF];
static size_t  s_lineLen = 0;

static inline bool isDataLine(const char* line) {
    return line[0] >= '0' && line[0] <= '9';
}

// FindMy lost beacon = payload 含 0x4C 0x00 0x12 0x19 (manufacturer 苹果 +
// subtype FindMy + status lost). WROVER 已过 FindMy 大过滤, 仅需在 hex 里找
// "FF4C001219".
static inline bool isLostBeacon(const char* line) {
    return strstr(line, "FF4C001219") != nullptr;
}

static void loraSend(const char* msg, size_t len) {
    digitalWrite(LORA_RF_SW, HIGH);            // → TX
    int state = radio.transmit((uint8_t*)msg, len);
    digitalWrite(LORA_RF_SW, LOW);             // ← Idle/RX

    if (state == RADIOLIB_ERR_NONE) {
        g_sent++;
    } else {
        g_txerr++;
        Serial.printf("\n[LoRa] TX err code=%d (line=%u bytes)\n",
                      state, (unsigned)len);
    }
}

void setup() {
    Serial.begin(115200);
    delay(1500);
    Serial.println();
    Serial.println("[boot] XIAO ESP32S3 UART → LoRa bridge — LOST-ONLY variant");
    Serial.printf ("[boot] UART1: RX=GPIO%d TX=GPIO%d baud=%d 8N1 rxFifo=%d\n",
                   UART_RX_PIN, UART_TX_PIN, UART_BAUD, UART_RX_FIFO);

    Serial1.setRxBufferSize(UART_RX_FIFO);
    Serial1.begin(UART_BAUD, SERIAL_8N1, UART_RX_PIN, UART_TX_PIN);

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
    Serial.printf("OK freq=%.1fMHz BW=%.0fkHz SF%d CR4/%d Pwr=%ddBm\n",
                  LORA_FREQ, LORA_BW, LORA_SF, LORA_CR, LORA_POWER);

    s_loraQueue = xQueueCreate(QUEUE_SIZE, LINE_BUF);
    if (!s_loraQueue) {
        Serial.println("[boot] FATAL: queue create failed");
        while (true) delay(1000);
    }

    Serial.printf("[boot] queue size=%d (≤%dms latency); all non-lost ads discarded\n",
                  QUEUE_SIZE, QUEUE_SIZE * 200);
}

void loop() {
    // ── 1) UART 入字节, 切行 → lost-only 过滤 → 入队 ──
    while (Serial1.available()) {
        int c = Serial1.read();
        Serial.write(c);                        // mirror → USB
        g_bytes++;

        if (c == '\r') continue;
        if (c == '\n') {
            g_lines++;
            if (s_lineLen > 0) {
                s_lineBuf[s_lineLen] = '\0';
                if (isDataLine(s_lineBuf)) {
                    if (isLostBeacon(s_lineBuf)) {
                        // 拼帧:  "<seq>,<原 WROVER 行>"
                        char framed[LINE_BUF];
                        int  n = snprintf(framed, LINE_BUF, "%lu,%s",
                                          (unsigned long)g_seq, s_lineBuf);
                        g_seq++;                // 不论 enqueue 成败 seq 都消耗
                        bool ok = (n > 0 && n < (int)LINE_BUF);
                        if (ok && xQueueSend(s_loraQueue, framed, 0) == pdTRUE) {
                            g_lost++;
                        } else {
                            g_lostDrops++;
                        }
                    } else {
                        // 非 lost — 静默丢, 不消耗 seq
                        g_discarded++;
                    }
                }
                s_lineLen = 0;
            }
        } else if (s_lineLen < LINE_BUF - 1) {
            s_lineBuf[s_lineLen++] = (char)c;
        } else {
            // 行超长 — 归到 discarded
            s_lineLen = 0;
            g_discarded++;
        }
    }

    // ── 2) 抽队列发 LoRa ──
    char line[LINE_BUF];
    if (xQueueReceive(s_loraQueue, line, 0) == pdTRUE) {
        loraSend(line, strlen(line));
    }

    // ── 3) 每 5s 入队一帧 HB + USB 打 alive 诊断 ──
    static uint32_t lastHB = 0;
    uint32_t now = millis();
    if (now - lastHB >= HB_PERIOD_MS) {
        lastHB = now;

        // HB 格式与原 Bridge 完全一致 (7 字段), nearbyDrops=0 / throttled=0
        // 因为本固件没有 nearby 路径. Dashboard 不用改解析逻辑.
        char hb[LINE_BUF];
        snprintf(hb, LINE_BUF, "HB,%lu,%u,0,%u,0,%lu",
                 (unsigned long)g_seq,
                 (unsigned)g_lostDrops,
                 (unsigned)g_txerr,
                 (unsigned long)(now / 1000));
        if (xQueueSend(s_loraQueue, hb, 0) != pdTRUE) {
            g_lostDrops++;                      // HB 也喂不进 → 队列拥堵信号
        }

        Serial.printf("\n[alive] uptime=%lus rx=%uB/%uL lost=%u disc=%u sent=%u txerr=%u lostDrop=%u seq=%lu qlen=%u heap=%u\n",
                      (unsigned long)(now / 1000),
                      (unsigned)g_bytes,
                      (unsigned)g_lines,
                      (unsigned)g_lost,
                      (unsigned)g_discarded,
                      (unsigned)g_sent,
                      (unsigned)g_txerr,
                      (unsigned)g_lostDrops,
                      (unsigned long)g_seq,
                      (unsigned)uxQueueMessagesWaiting(s_loraQueue),
                      (unsigned)ESP.getFreeHeap());
    }
}
