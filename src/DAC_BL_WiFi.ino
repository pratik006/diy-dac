#include <Arduino.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include "ESP_I2S.h"
#include "BluetoothA2DPSink.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/ringbuf.h"

// --- Wi-Fi & Bluetooth Config ---
static const char* WIFI_SSID = "TODO";
static const char* WIFI_PASSWORD = "TODO";
static const char* BT_DEVICE_NAME = "Altec_BT_DAC";

// --- UDP & Audio / Ring Buffer Constants ---
static constexpr uint16_t UDP_PORT = 1234;
static constexpr size_t MAX_PKT_BYTES = 1500;
static constexpr size_t RING_SIZE = 16384;          // 16 KB (~93 ms at 176.4 kB/s) to fit BT+WiFi heap
static constexpr size_t PREBUFFER_BYTES = 44100;     // ~50 ms cushion before UDP I2S starts
static constexpr size_t I2S_CHUNK_BYTES = 1024;

// Hardware I2S configuration (44.1 kHz, 16-bit stereo, BCK=26, WS=25, DIN=22)
static constexpr uint32_t DAC_SAMPLE_RATE = 44100;
static constexpr uint8_t DAC_PIN_BCK = 26;
static constexpr uint8_t DAC_PIN_WS = 25;
static constexpr uint8_t DAC_PIN_DIN = 22;

WiFiUDP udp;
I2SClass i2s;
BluetoothA2DPSink a2dp_sink(i2s);
RingbufHandle_t audioRing = nullptr;
portMUX_TYPE diagMux = portMUX_INITIALIZER_UNLOCKED;

static volatile bool udpI2sActive = false;

// --- Diagnostics ---
volatile uint32_t lastReport = 0;
volatile uint64_t lifetimeBytes = 0;
volatile uint32_t firstPacketMs = 0;
volatile uint32_t packets = 0;
volatile uint32_t totalBytes = 0;
volatile uint32_t i2sWrittenBytes = 0;
volatile uint32_t shortWrites = 0;
volatile uint32_t zeroWrites = 0;
volatile uint32_t droppedBytes = 0;
volatile uint32_t maxWriteTimeUs = 0;
volatile uint32_t maxPacketGapUs = 0;
volatile uint32_t minPacketSize = UINT32_MAX;
volatile uint32_t maxPacketSize = 0;
volatile uint32_t missingPackets = 0;
volatile uint32_t underrunEvents = 0;
volatile uint32_t silenceBytes = 0;
volatile uint32_t minRingBytes = RING_SIZE;

static bool haveSeq = false;
static uint32_t expectedSeq = 0;
static uint32_t lastPktUs = 0;

static size_t ringCount() {
    if (!audioRing) return 0;
    size_t freeBytes = xRingbufferGetCurFreeSize(audioRing);
    return (freeBytes <= RING_SIZE) ? (RING_SIZE - freeBytes) : 0;
}

static void flushAudioRing() {
    if (!audioRing) return;
    size_t itemSize = 0;
    while (true) {
        void* item = xRingbufferReceiveUpTo(audioRing, &itemSize, 0, RING_SIZE);
        if (!item) break;
        vRingbufferReturnItem(audioRing, item);
    }
    haveSeq = false;
}

static bool ensureUdpI2S() {
    if (udpI2sActive) return true;
    i2s.setPins(DAC_PIN_BCK, DAC_PIN_WS, DAC_PIN_DIN);
    if (!i2s.begin(I2S_MODE_STD, DAC_SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT,
                   I2S_SLOT_MODE_STEREO, I2S_STD_SLOT_BOTH)) {
        Serial.println("[ERR] Failed to initialize I2S for UDP");
        return false;
    }
    udpI2sActive = true;
    return true;
}

static size_t writeToI2S(const uint8_t* data, size_t len) {
    if (!data || len == 0) return 0;
    if (!ensureUdpI2S()) return 0;
    size_t written = i2s.write(data, len);
    return (written == (size_t)-1) ? 0 : written;
}

void onBtConnectionState(esp_a2d_connection_state_t state, void* ptr) {
    (void)ptr;
    if (state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
        udpI2sActive = false;
        flushAudioRing();
        Serial.println("[BT] Connected");
    } else if (state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
        if (udpI2sActive) {
            i2s.end();
            udpI2sActive = false;
        }
        flushAudioRing();
        Serial.println("[BT] Disconnected");
    }
}

void udpRxTask(void* param) {
    (void)param;
    uint8_t rxBuf[MAX_PKT_BYTES];

    while (true) {
        int pktSize = udp.parsePacket();
        if (pktSize <= 0) {
            vTaskDelay(pdMS_TO_TICKS(1));
            continue;
        }
        if (pktSize > (int)sizeof(rxBuf)) {
            pktSize = sizeof(rxBuf);
        }

        int readLen = udp.read(rxBuf, pktSize);
        if (readLen <= 4) continue;  // 4-byte sequence header + PCM payload

        uint32_t seq = ((uint32_t)rxBuf[0] << 24) |
                       ((uint32_t)rxBuf[1] << 16) |
                       ((uint32_t)rxBuf[2] << 8)  |
                       ((uint32_t)rxBuf[3]);
        const uint8_t* pcm = rxBuf + 4;
        size_t pcmLen = (size_t)(readLen - 4);
        if (pcmLen % 4) pcmLen -= (pcmLen % 4);
        if (pcmLen == 0) continue;

        if (a2dp_sink.is_connected()) {
            continue;
        }

        uint32_t nowUs = micros();
        uint32_t nowMs = millis();
        uint32_t missed = 0;
        uint32_t gapUs = 0;

        if (!haveSeq) {
            haveSeq = true;
            expectedSeq = seq;
        } else {
            gapUs = nowUs - lastPktUs;
            if (seq != expectedSeq) {
                missed = (uint32_t)(seq - expectedSeq);
                if (missed > 1000) missed = 1;
            }
        }
        lastPktUs = nowUs;
        expectedSeq = (seq + 1) & 0xFFFFFFFFUL;

        bool pushed = (xRingbufferSend(audioRing, pcm, pcmLen, 0) == pdTRUE);
        size_t curRing = ringCount();

        portENTER_CRITICAL(&diagMux);
        if (firstPacketMs == 0) firstPacketMs = nowMs;
        lifetimeBytes += pcmLen;
        packets++;
        totalBytes += pcmLen;
        if (!pushed) {
            droppedBytes += pcmLen;
        }
        if (gapUs > maxPacketGapUs) maxPacketGapUs = gapUs;
        if (pcmLen < minPacketSize) minPacketSize = pcmLen;
        if (pcmLen > maxPacketSize) maxPacketSize = pcmLen;
        missingPackets += missed;
        if (curRing < minRingBytes) minRingBytes = curRing;
        portEXIT_CRITICAL(&diagMux);
    }
}

void i2sTxTask(void* param) {
    (void)param;
    uint8_t silence[I2S_CHUNK_BYTES] = {0};
    bool prebuffered = false;

    while (true) {
        if (a2dp_sink.is_connected()) {
            prebuffered = false;
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        size_t curRing = ringCount();

        if (!prebuffered) {
            if (curRing >= PREBUFFER_BYTES) {
                prebuffered = true;
            } else {
                vTaskDelay(pdMS_TO_TICKS(5));
                continue;
            }
        }

        size_t itemSize = 0;
        uint8_t* item = static_cast<uint8_t*>(
            xRingbufferReceiveUpTo(audioRing, &itemSize, pdMS_TO_TICKS(10), I2S_CHUNK_BYTES)
        );

        if (item != nullptr && itemSize > 0) {
            uint32_t t0 = micros();
            size_t written = writeToI2S(item, itemSize);
            uint32_t elapsedUs = micros() - t0;
            vRingbufferReturnItem(audioRing, item);

            portENTER_CRITICAL(&diagMux);
            i2sWrittenBytes += written;
            if (written == 0) {
                zeroWrites++;
            } else if (written < itemSize) {
                shortWrites++;
            }
            if (elapsedUs > maxWriteTimeUs) maxWriteTimeUs = elapsedUs;
            portEXIT_CRITICAL(&diagMux);
        } else {
            prebuffered = false;
            uint32_t t0 = micros();
            size_t written = writeToI2S(silence, sizeof(silence));
            uint32_t elapsedUs = micros() - t0;

            portENTER_CRITICAL(&diagMux);
            i2sWrittenBytes += written;
            silenceBytes += sizeof(silence);
            underrunEvents++;
            if (elapsedUs > maxWriteTimeUs) maxWriteTimeUs = elapsedUs;
            portEXIT_CRITICAL(&diagMux);
        }
    }
}

void printDiagnostics() {
    static constexpr uint32_t REPORT_INTERVAL_MS = 4000;
    uint32_t now = millis();
    if (now - lastReport < REPORT_INTERVAL_MS) return;

    uint32_t dtMs = now - lastReport;
    lastReport = now;

    uint64_t bytesSnapshot;
    uint32_t startSnapshot;
    uint32_t reportPackets, reportTotalBytes, reportI2sWrittenBytes;
    uint32_t reportShortWrites, reportZeroWrites, reportDroppedBytes;
    uint32_t reportMaxWriteTimeUs, reportMaxPacketGapUs;
    uint32_t reportMinPacketSize, reportMaxPacketSize;
    uint32_t reportMissingPackets, reportUnderruns, reportSilenceBytes;

    portENTER_CRITICAL(&diagMux);
    bytesSnapshot         = lifetimeBytes;
    startSnapshot         = firstPacketMs;
    reportPackets         = packets;
    reportTotalBytes      = totalBytes;
    reportI2sWrittenBytes = i2sWrittenBytes;
    reportShortWrites     = shortWrites;
    reportZeroWrites      = zeroWrites;
    reportDroppedBytes    = droppedBytes;
    reportMaxWriteTimeUs  = maxWriteTimeUs;
    reportMaxPacketGapUs  = maxPacketGapUs;
    reportMinPacketSize   = minPacketSize;
    reportMaxPacketSize   = maxPacketSize;
    reportMissingPackets  = missingPackets;
    reportUnderruns       = underrunEvents;
    reportSilenceBytes    = silenceBytes;

    packets = totalBytes = i2sWrittenBytes = 0;
    shortWrites = zeroWrites = droppedBytes = 0;
    maxWriteTimeUs = maxPacketGapUs = 0;
    minPacketSize = UINT32_MAX;
    maxPacketSize = 0;
    missingPackets = underrunEvents = silenceBytes = 0;
    minRingBytes = RING_SIZE;
    portEXIT_CRITICAL(&diagMux);

    uint32_t udpPps = (reportPackets * 1000UL) / dtMs;
    uint32_t udpBps = (reportTotalBytes * 1000UL) / dtMs;
    uint32_t i2sBps = (reportI2sWrittenBytes * 1000UL) / dtMs;
    uint32_t minPkt = reportPackets ? reportMinPacketSize : 0;

    int rssi = (WiFi.status() == WL_CONNECTED) ? WiFi.RSSI() : 0;
    const char* modeStr = a2dp_sink.is_connected() ? "BT" : "UDP";

    char buf[272];
    int len = snprintf(
        buf, sizeof(buf),
        "[%s] UDP %lu/s %luB/s m:%lu d:%lu g:%luus p:%lu-%lu | "
        "I2S %luB/s s:%lu z:%lu w:%luus r:%lu u:%lu(%luB) h:%u/%u rssi:%d",
        modeStr,
        (unsigned long)udpPps,
        (unsigned long)udpBps,
        (unsigned long)reportMissingPackets,
        (unsigned long)reportDroppedBytes,
        (unsigned long)reportMaxPacketGapUs,
        (unsigned long)minPkt,
        (unsigned long)reportMaxPacketSize,
        (unsigned long)i2sBps,
        (unsigned long)reportShortWrites,
        (unsigned long)reportZeroWrites,
        (unsigned long)reportMaxWriteTimeUs,
        (unsigned long)ringCount(),
        (unsigned long)reportUnderruns,
        (unsigned long)reportSilenceBytes,
        ESP.getFreeHeap(),
        ESP.getMinFreeHeap(),
        rssi
    );
    if (len > 0) {
        if (len >= (int)sizeof(buf)) len = (int)sizeof(buf) - 1;
        buf[len++] = '\n';
        Serial.write(reinterpret_cast<const uint8_t*>(buf), len);
    }

    if (startSnapshot != 0) {
        uint32_t elapsedMs = now - startSnapshot;
        if (elapsedMs >= 10000) {
            uint32_t avgBps = (uint32_t)((bytesSnapshot * 1000ULL) / elapsedMs);
            char avgBuf[96];
            int avgLen = snprintf(
                avgBuf, sizeof(avgBuf),
                "AVG %lluB / %lus = %luB/s\n",
                (unsigned long long)bytesSnapshot,
                (unsigned long)(elapsedMs / 1000),
                (unsigned long)avgBps
            );
            if (avgLen > 0) {
                if (avgLen >= (int)sizeof(avgBuf)) avgLen = (int)sizeof(avgBuf) - 1;
                Serial.write(reinterpret_cast<const uint8_t*>(avgBuf), avgLen);
            }
        }
    }
}

void startAudioTasks() {
    audioRing = xRingbufferCreate(RING_SIZE, RINGBUF_TYPE_BYTEBUF);
    if (!audioRing) {
        Serial.printf("[ERR] Failed to create audioRing (free=%u, largest=%u)\n",
                      ESP.getFreeHeap(), heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        return;
    }
    udp.begin(UDP_PORT);
    xTaskCreatePinnedToCore(udpRxTask, "udpRx", 4096, nullptr, 3, nullptr, 0);
    xTaskCreatePinnedToCore(i2sTxTask, "i2sTx", 4096, nullptr, 4, nullptr, 1);
}

void setup() {
    Serial.begin(115200);
    delay(200);
    Serial.printf("[BOOT] Free heap: %u\n", ESP.getFreeHeap());

    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    while (WiFi.status() != WL_CONNECTED) {
        delay(250);
    }
    WiFi.setSleep(false);
    Serial.printf("[WIFI] Connected, IP: %s, RSSI: %d, heap: %u\n",
                  WiFi.localIP().toString().c_str(), WiFi.RSSI(), ESP.getFreeHeap());

    i2s.setPins(DAC_PIN_BCK, DAC_PIN_WS, DAC_PIN_DIN);
    a2dp_sink.set_on_connection_state_changed(onBtConnectionState);
    Serial.println("[BT] Starting A2DP sink...");
    a2dp_sink.start(BT_DEVICE_NAME);

    delay(500);
    Serial.printf("[TASK] Starting UDP/I2S tasks, heap: %u\n", ESP.getFreeHeap());
    startAudioTasks();
    Serial.println("[READY]");
}

void loop() {
    printDiagnostics();
    vTaskDelay(pdMS_TO_TICKS(200));
}
