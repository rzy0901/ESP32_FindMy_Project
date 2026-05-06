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

#include <Arduino.h>
#include <RadioLib.h>
#include "freertos/queue.h"

// ── UART (来自 WROVER) ───────────────────────────────────────────
#define UART_RX_PIN    43      // XIAO GPIO43 (silkscreen D6)  ← WROVER TX
#define UART_TX_PIN    44      // XIAO GPIO44 (silkscreen D7)  → WROVER RX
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
#define LORA_POWER     14

// ── 行缓冲 / 队列 ────────────────────────────────────────────────
#define LINE_BUF       200    // 单行最长字节数 (FindMy 行 ≈ 100~150)
#define QUEUE_SIZE     16     // 待发送行数上限
#define UART_RX_FIFO   4096   // 加大 Serial1 RX 缓冲

SX1262 radio = new Module(LORA_NSS, LORA_DIO1, LORA_NRST, LORA_BUSY, SPI);
static QueueHandle_t s_loraQueue;

// ── 统计 ─────────────────────────────────────────────────────────
static volatile uint32_t g_bytes  = 0;   // UART 收到的总字节
static volatile uint32_t g_lines  = 0;   // UART 切出的总行数
static volatile uint32_t g_data   = 0;   // 通过过滤入队的"数据行"数
static volatile uint32_t g_sent   = 0;   // LoRa 成功发出的行数
static volatile uint32_t g_txerr  = 0;   // LoRa 发送错误次数
static volatile uint32_t g_drops  = 0;   // 因队列满 / 行超长丢弃的行数

// ── 行内累积缓冲（仅主循环 task 访问）──────────────────────────────
static char    s_lineBuf[LINE_BUF];
static size_t  s_lineLen = 0;

// 只把扫描数据行通过 LoRa 发出去 — 跳过 [boot]/[alive]/表头
static inline bool isDataLine(const char* line) {
    return line[0] >= '0' && line[0] <= '9';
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

    s_loraQueue = xQueueCreate(QUEUE_SIZE, LINE_BUF);
    if (!s_loraQueue) {
        Serial.println("[boot] FATAL: queue create failed");
        while (true) delay(1000);
    }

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
                    if (xQueueSend(s_loraQueue, s_lineBuf, 0) == pdTRUE) {
                        g_data++;
                    } else {
                        g_drops++;             // 队列满 — LoRa 喂不过来
                    }
                }
                s_lineLen = 0;
            }
        } else if (s_lineLen < LINE_BUF - 1) {
            s_lineBuf[s_lineLen++] = (char)c;
        } else {
            // 行超长 — 丢弃整行, 等下一个 '\n' 重新开始
            s_lineLen = 0;
            g_drops++;
        }
    }

    // ── 2) 队列里有行就发一条 LoRa (transmit 是阻塞的, 一次发一行)──
    char line[LINE_BUF];
    if (xQueueReceive(s_loraQueue, line, 0) == pdTRUE) {
        size_t len = strlen(line);
        loraSend(line, len);
    }

    // ── 3) 5 秒一次心跳 ──
    static uint32_t last = 0;
    uint32_t now = millis();
    if (now - last >= 5000) {
        last = now;
        Serial.printf("\n[alive] uptime=%lus  rx=%uB/%uL  data=%u  sent=%u  txerr=%u  drops=%u  qlen=%u  heap=%u\n",
                      (unsigned long)(now / 1000),
                      (unsigned)g_bytes,
                      (unsigned)g_lines,
                      (unsigned)g_data,
                      (unsigned)g_sent,
                      (unsigned)g_txerr,
                      (unsigned)g_drops,
                      (unsigned)uxQueueMessagesWaiting(s_loraQueue),
                      (unsigned)ESP.getFreeHeap());
    }
}
