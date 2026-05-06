#include <Arduino.h>
#include <BLEDevice.h>
#include <BLEScan.h>
#include <BLEAdvertisedDevice.h>
#include <RadioLib.h>
#include "esp_timer.h"
#include "freertos/queue.h"

// ── XIAO ESP32S3 + Wio-SX1262 引脚（B2B 连接器，来自 RadioLib #1361）────
#define LORA_SCK    7    // GPIO7  = XIAO D8  SPI SCK
#define LORA_MISO   8    // GPIO8  = XIAO D9  SPI MISO
#define LORA_MOSI   9    // GPIO9  = XIAO D10 SPI MOSI
#define LORA_NSS    41   // GPIO41  chip select
#define LORA_DIO1   39   // GPIO39  IRQ / TxDone
#define LORA_NRST   42   // GPIO42  reset
#define LORA_BUSY   40   // GPIO40  BUSY
#define LORA_RF_SW  38   // GPIO38  RF switch: HIGH=TX, LOW=RX/Idle

// ── LoRa RF 参数（保持不变）──────────────────────────────────────
#define LORA_FREQ   868.0f
#define LORA_BW     125.0f
#define LORA_SF     7
#define LORA_CR     5
#define LORA_POWER  14

// ── BLE 扫描参数 ──────────────────────────────────────────────────
#define QUEUE_SIZE  32
#define LINE_BUF    160

static QueueHandle_t s_printQueue;
static uint64_t      s_scanStart;

SX1262 radio = new Module(LORA_NSS, LORA_DIO1, LORA_NRST, LORA_BUSY, SPI);

// ── BLE 过滤函数 ──────────────────────────────────────────────────

static bool isFindMyDevice(BLEAdvertisedDevice& dev) {
    if (!dev.haveManufacturerData()) return false;
    std::string mf = dev.getManufacturerData();
    if (mf.length() < 3) return false;
    return (uint8_t)mf[0] == 0x4C &&
           (uint8_t)mf[1] == 0x00 &&
           (uint8_t)mf[2] == 0x12;
}

static bool isFindMyLostDevice(BLEAdvertisedDevice& dev) {
    if (!dev.haveManufacturerData()) return false;
    if (dev.getPayloadLength() != 31) return false;
    std::string mf = dev.getManufacturerData();
    if (mf.length() < 4) return false;
    return (uint8_t)mf[0] == 0x4C &&
           (uint8_t)mf[1] == 0x00 &&
           (uint8_t)mf[2] == 0x12 &&
           (uint8_t)mf[3] == 0x19;
}

// ── BLE 回调（只入队，不打印） ────────────────────────────────────

class FindMyScanCallbacks : public BLEAdvertisedDeviceCallbacks {
    void onResult(BLEAdvertisedDevice dev) override {
        if (!isFindMyLostDevice(dev)) return;

        char line[LINE_BUF];
        char* p   = line;
        int   rem = LINE_BUF - 1;

        int n = snprintf(p, rem, "%llu,%s,%d,0x",
                         esp_timer_get_time() - s_scanStart,
                         dev.getAddress().toString().c_str(),
                         dev.getRSSI());
        p += n; rem -= n;

        uint8_t* payload    = dev.getPayload();
        size_t   payloadLen = dev.getPayloadLength();
        for (size_t i = 0; i < payloadLen && rem > 2; i++) {
            n = snprintf(p, rem, "%02X", payload[i]);
            p += n; rem -= n;
        }

        if (rem > 0) { *p++ = '\n'; *p = '\0'; }

        xQueueSend(s_printQueue, line, 0);
    }
};

// ── LoRa 发送（含 RF switch 切换） ───────────────────────────────

static void loraSend(const char* msg, size_t len) {
    digitalWrite(LORA_RF_SW, HIGH);          // 切到 TX
    int state = radio.transmit((uint8_t*)msg, len);
    digitalWrite(LORA_RF_SW, LOW);           // 回到 RX/Idle

    if (state != RADIOLIB_ERR_NONE) {
        Serial.printf("[LoRa] TX err %d\n", state);
    }
}

// ── Setup ─────────────────────────────────────────────────────────

void setup() {
    Serial.begin(921600);
    delay(2000);
    Serial.println("[boot]");

    // RF switch 默认低（Idle/RX 模式）
    pinMode(LORA_RF_SW, OUTPUT);
    digitalWrite(LORA_RF_SW, LOW);

    SPI.begin(LORA_SCK, LORA_MISO, LORA_MOSI, LORA_NSS);

    // LoRa 初始化（TCXO=1.8V, LDO，参考 code.py.ref）
    Serial.print("[LoRa] init... ");
    int state = radio.begin(LORA_FREQ, LORA_BW, LORA_SF, LORA_CR,
                            RADIOLIB_SX126X_SYNC_WORD_PRIVATE, LORA_POWER,
                            8, 1.8f, true);
    if (state != RADIOLIB_ERR_NONE) {
        while (true) {
            Serial.printf("[LoRa] FAIL code=%d\n", state);
            delay(3000);
        }
    }
    Serial.println("OK");

    // BLE 扫描初始化
    s_printQueue = xQueueCreate(QUEUE_SIZE, LINE_BUF);
    Serial.println("Time(us),Address,RSSI,RawData");

    BLEDevice::init("");
    BLEScan* pScan = BLEDevice::getScan();
    pScan->setAdvertisedDeviceCallbacks(new FindMyScanCallbacks(), true);
    pScan->setActiveScan(false);
    pScan->setInterval(0x100);
    pScan->setWindow(0x100);

    s_scanStart = esp_timer_get_time();
    pScan->start(0, nullptr, false);
}

// ── Loop ──────────────────────────────────────────────────────────

void loop() {
    static uint32_t lastBeat = 0;
    if (millis() - lastBeat >= 5000) {
        Serial.printf("[alive] t=%llus\n", (esp_timer_get_time() - s_scanStart) / 1000000ULL);
        lastBeat = millis();
    }

    char line[LINE_BUF];
    if (xQueueReceive(s_printQueue, line, pdMS_TO_TICKS(20)) != pdTRUE) return;

    Serial.print(line);

    size_t len = strlen(line);
    if (len > 0 && line[len - 1] == '\n') { line[--len] = '\0'; }
    loraSend(line, len);
}
