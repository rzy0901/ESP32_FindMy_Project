// ESP32-WROVER-E — Apple FindMy BLE scanner
// 设备端只按 Apple FindMy 制造商前缀过滤，把 FindMy 广播打到串口，
// 输出格式与 ESP32_FindMy_BLE_Scanner_seeed_xiao_esp32s3 完全一致。
//   Time (us),Address,RSSI (dBm),Raw Data,adv_data_len,scan_rsp_len,Connectable,Addr Type,Adv Event Type,
//
// 输出走两路（同样的内容同时镜像到两个 UART）：
//   ① Serial  (USB CDC / UART0, GPIO1=TX, GPIO3=RX) — 给 PC COM11 看
//   ② Serial2 (UART2, 重映射到 GPIO22=TX, GPIO21=RX)  — 给 XIAO ESP32S3 抓
//   选 GPIO22 是因为它在 WROVER-Kit 排针上独立引出, 不与 PSRAM/Flash/FT2232 共线,
//   可以避开 silkscreen TX/RX 走向不确定的坑。
//   接线:  WROVER GPIO22 ─→ XIAO GPIO6 (UART1 RX) ;  GND ↔ GND

#include <Arduino.h>
#include <BLEDevice.h>
#include <BLEScan.h>
#include <BLEAdvertisedDevice.h>

#define UART2_TX_PIN  22
#define UART2_RX_PIN  21

static volatile uint32_t g_seen = 0;   // BLE 回调触发次数
static volatile uint32_t g_kept = 0;   // 通过 FindMy 过滤后的条数

// 把同一段格式化文本同时写到 Serial 和 Serial2 (单次 vsnprintf, 不重复格式化)
static void printfBoth(const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    size_t len = (n < (int)sizeof(buf)) ? (size_t)n : sizeof(buf);
    Serial.write ((const uint8_t*)buf, len);
    Serial2.write((const uint8_t*)buf, len);
}
static void printlnBoth(const char* s) {
    Serial.println(s);
    Serial2.println(s);
}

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

        // 一行一条广播 — 先在内存里拼好整行, 再一次性写到两个 UART
        char line[256];
        int  len = snprintf(line, sizeof(line), "%lu,%s,%d,0x",
                            (unsigned long)micros(),
                            dev.getAddress().toString().c_str(),
                            rssi);
        for (size_t i = 0; i < n && len < (int)sizeof(line) - 3; i++) {
            len += snprintf(line + len, sizeof(line) - len, "%02X", p[i]);
        }
        len += snprintf(line + len, sizeof(line) - len, ",%u,0,0,%d,0\n",
                        (unsigned)n, (int)dev.getAddressType());

        Serial.write ((const uint8_t*)line, len);
        Serial2.write((const uint8_t*)line, len);
    }
};

void setup() {
    Serial.begin(115200);
    Serial2.begin(115200, SERIAL_8N1, UART2_RX_PIN, UART2_TX_PIN);
    delay(1500);                       // 给串口监视器/test.py 时间打开
    printlnBoth("");
    printlnBoth("[boot] ESP32-WROVER FindMy BLE scanner starting");
    printfBoth("[boot] mirror UART2: TX=GPIO%d  RX=GPIO%d  baud=115200\n",
               UART2_TX_PIN, UART2_RX_PIN);
    printfBoth("[boot] free heap = %u\n", (unsigned)ESP.getFreeHeap());

    BLEDevice::init("");
    printlnBoth("[boot] BLEDevice::init OK");

    BLEScan* scan = BLEDevice::getScan();
    scan->setAdvertisedDeviceCallbacks(new ScanCB(), /*wantDuplicates=*/true);
    scan->setActiveScan(true);
    scan->setInterval(160);            // 单位 ms（库内部转换为 BLE 单位）
    scan->setWindow(160);              // window=interval → 100% 占空比

    // 表头（test.py 里也有写死，多发一遍无害）
    printlnBoth("Time (us),Address,RSSI (dBm),Raw Data,adv_data_len,scan_rsp_len,Connectable,Addr Type,Adv Event Type,");

    bool ok = scan->start(0, nullptr, false);   // duration=0 → 持续扫描
    printfBoth("[boot] scan->start() = %s\n", ok ? "OK" : "FAIL");
}

void loop() {
    static uint32_t last = 0;
    uint32_t now = millis();
    if (now - last >= 5000) {
        last = now;
        printfBoth("[alive] uptime=%lus  seen=%u  kept=%u  heap=%u\n",
                   (unsigned long)(now / 1000),
                   (unsigned)g_seen,
                   (unsigned)g_kept,
                   (unsigned)ESP.getFreeHeap());
    }
    delay(100);
}
