#include <Arduino.h>
#include <RadioLib.h>

// ── XIAO ESP32S3 + Wio-SX1262 引脚（B2B 连接器）─────────────────
#define LORA_SCK    7
#define LORA_MISO   8
#define LORA_MOSI   9
#define LORA_NSS    41
#define LORA_DIO1   39
#define LORA_NRST   42
#define LORA_BUSY   40
#define LORA_RF_SW  38   // LOW = RX, HIGH = TX

// ── LoRa RF 参数（与发送端一致）──────────────────────────────────
#define LORA_FREQ   868.0f
#define LORA_BW     125.0f
#define LORA_SF     7
#define LORA_CR     5
#define LORA_POWER  14

SX1262 radio = new Module(LORA_NSS, LORA_DIO1, LORA_NRST, LORA_BUSY, SPI);

volatile bool rxFlag = false;

void IRAM_ATTR onDio1() {
    rxFlag = true;
}

void setup() {
    Serial.begin(921600);
    delay(2000);
    Serial.println("[boot] receiver");

    pinMode(LORA_RF_SW, OUTPUT);
    digitalWrite(LORA_RF_SW, LOW);  // RX mode

    SPI.begin(LORA_SCK, LORA_MISO, LORA_MOSI, LORA_NSS);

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

    radio.setDio1Action(onDio1);

    state = radio.startReceive();
    if (state != RADIOLIB_ERR_NONE) {
        Serial.printf("[LoRa] startReceive FAIL code=%d\n", state);
    } else {
        Serial.println("[LoRa] listening...");
    }
}

void loop() {
    if (!rxFlag) return;
    rxFlag = false;

    size_t len = radio.getPacketLength();
    if (len == 0 || len > 254) {
        radio.startReceive();
        return;
    }

    uint8_t buf[255];
    int state = radio.readData(buf, len);
    buf[len] = '\0';

    if (state == RADIOLIB_ERR_NONE) {
        Serial.printf("[RX] rssi=%.0f snr=%.1f | %s\n",
                      radio.getRSSI(), radio.getSNR(), (char*)buf);
    } else {
        Serial.printf("[RX] err %d\n", state);
    }

    radio.startReceive();
}
