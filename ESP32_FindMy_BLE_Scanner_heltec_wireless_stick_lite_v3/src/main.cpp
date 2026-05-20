// Heltec Wireless Stick Lite V3 — Apple FindMy BLE scanner (BLE-only, no LoRa)
//
// 扫描逻辑与板子无关, 代码与 ESP32_FindMy_BLE_Scanner_seeed_xiao_esp32s3 逐字
// 相同 (仅 boot 打印的板名不同). 板级差异 —— 无 PSRAM、Serial 走 CP2102 而非
// 原生 USB —— 全部在 platformio.ini 里处理.
//
// 设备端只按 Apple FindMy 制造商前缀过滤，把 FindMy 广播打到串口，
// 输出格式与 ESP32_WROVER_FindMy_BLE_Scanner 完全一致，可直接用同一份 test.py / 网页解析。
//   Time (us),Address,RSSI (dBm),Raw Data,adv_data_len,scan_rsp_len,Connectable,Addr Type,Adv Event Type,

#include <Arduino.h>
#include <BLEDevice.h>
#include <BLEScan.h>
#include <BLEAdvertisedDevice.h>

static volatile uint32_t g_seen = 0;   // BLE 回调触发次数
static volatile uint32_t g_kept = 0;   // 通过 FindMy 过滤后的条数

// ── Apple FindMy 过滤（与 ESP32_FindMy_BLE_LoRa_Scanner 保持一致）────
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

class ScanCB : public BLEAdvertisedDeviceCallbacks {
    void onResult(BLEAdvertisedDevice dev) override {
        g_seen++;

        int rssi = dev.getRSSI();
        if (!isFindMyDevice(dev)) return;   // 只送 FindMy 广播；HTML 端再细分 lost
        g_kept++;

        uint8_t* p = dev.getPayload();
        size_t   n = dev.getPayloadLength();

        // 一行一条广播
        Serial.printf("%lu,%s,%d,0x",
                      (unsigned long)micros(),
                      dev.getAddress().toString().c_str(),
                      rssi);
        for (size_t i = 0; i < n; i++) {
            Serial.printf("%02X", p[i]);
        }
        Serial.printf(",%u,0,0,%d,0\n", (unsigned)n, (int)dev.getAddressType());
    }
};

void setup() {
    Serial.begin(115200);
    delay(1500);                       // 给串口监视器/test.py 时间打开
    Serial.println();
    Serial.println("[boot] Heltec Wireless Stick Lite V3 FindMy BLE scanner starting");
    Serial.printf("[boot] free heap = %u\n", (unsigned)ESP.getFreeHeap());

    BLEDevice::init("");
    Serial.println("[boot] BLEDevice::init OK");

    BLEScan* scan = BLEDevice::getScan();
    scan->setAdvertisedDeviceCallbacks(new ScanCB(), /*wantDuplicates=*/true);
    scan->setActiveScan(true);
    scan->setInterval(160);            // 单位 ms（库内部转换为 BLE 单位）
    scan->setWindow(160);              // window=interval → 100% 占空比

    // 表头（test.py 里也有写死，多发一遍无害）
    Serial.println("Time (us),Address,RSSI (dBm),Raw Data,adv_data_len,scan_rsp_len,Connectable,Addr Type,Adv Event Type,");

    bool ok = scan->start(0, nullptr, false);   // duration=0 → 持续扫描
    Serial.printf("[boot] scan->start() = %s\n", ok ? "OK" : "FAIL");
}

void loop() {
    static uint32_t last = 0;
    uint32_t now = millis();
    if (now - last >= 5000) {
        last = now;
        Serial.printf("[alive] uptime=%lus  seen=%u  kept=%u  heap=%u\n",
                      (unsigned long)(now / 1000),
                      (unsigned)g_seen,
                      (unsigned)g_kept,
                      (unsigned)ESP.getFreeHeap());
    }
    delay(100);
}
