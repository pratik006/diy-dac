
#include <Arduino.h>
#include <ESP_I2S.h>
#include "BluetoothA2DPSink.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/ringbuf.h"

// I2S pins
constexpr int PIN_BCK = 26;
constexpr int PIN_LCK = 25;
constexpr int PIN_DIN = 19;  // Confirmed working DataPin

// Audio configuration
constexpr uint32_t SAMPLE_RATE = 44100;
constexpr i2s_data_bit_width_t BIT_WIDTH = I2S_DATA_BIT_WIDTH_16BIT;
constexpr i2s_slot_mode_t SLOT_MODE = I2S_SLOT_MODE_STEREO;

// Buffer configuration
constexpr size_t RING_SIZE = 24 * 1024;
constexpr size_t PREBUFFER = 8 * 1024;
constexpr size_t CHUNK_BYTES = 1024;
constexpr size_t SILENCE_BYTES = 512;

// Audio objects
I2SClass i2s;
BluetoothA2DPSink a2dp_sink(i2s);

RingbufHandle_t audioRing = nullptr;

// Sample rate management
volatile uint16_t pending_sample_rate = SAMPLE_RATE;
uint16_t applied_sample_rate = SAMPLE_RATE;

// Bluetooth PCM callback
void onPcmData(const uint8_t *data, uint32_t len) {
    if (audioRing) {
        xRingbufferSend(audioRing, data, len, 0);
    }
}

// Sample rate callback
void onSampleRate(uint16_t rate) {
    pending_sample_rate = rate;
}

// Get ring buffer occupancy
static size_t ringUsed() {
    if (!audioRing) return 0;

    size_t freeBytes = xRingbufferGetCurFreeSize(audioRing);
    return (freeBytes <= RING_SIZE) ? RING_SIZE - freeBytes : 0;
}

// Dedicated I2S playback task
void i2sTask(void *param) {
    static uint8_t silence[SILENCE_BYTES] = {0};
    bool playing = false;

    while (true) {

        // Handle sample rate changes
        uint16_t wanted = pending_sample_rate;

        if (wanted != applied_sample_rate && wanted >= 8000) {
            i2s.end();
            i2s.setPins(PIN_BCK, PIN_LCK, PIN_DIN);

            if (i2s.begin(
                    I2S_MODE_STD,
                    wanted,
                    BIT_WIDTH,
                    SLOT_MODE,
                    I2S_STD_SLOT_BOTH)) {
                applied_sample_rate = wanted;
            }

            playing = false;
        }

        // Wait for prebuffer
        if (!playing) {
            if (ringUsed() >= PREBUFFER) {
                playing = true;
            } else {
                i2s.write(silence, sizeof(silence));
                vTaskDelay(1);
                continue;
            }
        }

        // Read PCM data
        size_t n = 0;

        uint8_t *item = (uint8_t *)xRingbufferReceiveUpTo(
            audioRing,
            &n,
            pdMS_TO_TICKS(20),
            CHUNK_BYTES
        );

        if (item && n > 0) {
            i2s.write(item, n);
            vRingbufferReturnItem(audioRing, item);
        } else {
            playing = false;
        }
    }
}

void setup() {
    Serial.begin(115200);

    // Initialize I2S
    i2s.setPins(PIN_BCK, PIN_LCK, PIN_DIN);

    if (!i2s.begin(
            I2S_MODE_STD,
            SAMPLE_RATE,
            BIT_WIDTH,
            SLOT_MODE,
            I2S_STD_SLOT_BOTH)) {
        while (true) delay(1000);
    }

    // Create PCM ring buffer
    audioRing = xRingbufferCreate(
        RING_SIZE,
        RINGBUF_TYPE_BYTEBUF
    );

    if (!audioRing) {
        while (true) delay(1000);
    }

    // Start playback task
    xTaskCreatePinnedToCore(
        i2sTask,
        "i2sTask",
        4096,
        nullptr,
        5,
        nullptr,
        1
    );

    // Configure Bluetooth A2DP
    a2dp_sink.set_stream_reader(onPcmData, false);
    a2dp_sink.set_sample_rate_callback(onSampleRate);
    a2dp_sink.set_auto_reconnect(false);

    a2dp_sink.set_volume(50);
    a2dp_sink.start("Altec_BT_DAC");
}

void loop() {
    delay(1000);
}
