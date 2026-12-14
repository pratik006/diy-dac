#include <Arduino.h>
#include <ESP_I2S.h>
#include "BluetoothA2DPSink.h"
#include "esp_a2dp_api.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/ringbuf.h"

#define SKETCH_VERSION "DAC_RING_TASK_V1"

// =====================================================
// I2S PIN CONFIGURATION
// =====================================================
static const int PIN_BCK = 26;
static const int PIN_LCK = 25;
static const int PIN_DIN = 22;

// =====================================================
// AUDIO CONFIGURATION
// =====================================================
static const uint32_t SAMPLE_RATE = 44100;
static const i2s_data_bit_width_t BIT_WIDTH = I2S_DATA_BIT_WIDTH_16BIT;
static const i2s_slot_mode_t SLOT_MODE = I2S_SLOT_MODE_STEREO;

// Ring buffer between the Bluetooth callback and the I2S playback task
static constexpr size_t RING_SIZE = 24 * 1024;  // ~140 ms at 44.1 kHz
static constexpr size_t PREBUFFER = 8 * 1024;   // ~46 ms before playback starts
static constexpr size_t CHUNK_BYTES = 1024;
static constexpr size_t SILENCE_BYTES = 512;

// =====================================================
// AUDIO OBJECTS
// =====================================================
I2SClass i2s;
BluetoothA2DPSink a2dp_sink(i2s);
RingbufHandle_t audioRing = nullptr;

// =====================================================
// DIAGNOSTIC DATA
// =====================================================
portMUX_TYPE diagMux = portMUX_INITIALIZER_UNLOCKED;

volatile uint32_t pcm_bytes = 0;
volatile uint32_t pcm_callbacks = 0;
volatile uint32_t max_callback_gap_ms = 0;
volatile uint32_t last_callback_ms = 0;
volatile uint32_t last_audio_ms = 0;
volatile uint32_t ring_drop_bytes = 0;
volatile uint32_t underrun_count = 0;
volatile uint32_t i2s_written_bytes = 0;
volatile uint16_t current_sample_rate = SAMPLE_RATE;
volatile int connection_state = -1;
volatile int audio_state = -1;

// Sample-rate handling: callback writes pending, only i2sTask touches I2S
volatile uint16_t pending_sample_rate = SAMPLE_RATE;
uint16_t applied_sample_rate = SAMPLE_RATE;

// =====================================================
// MAIN LOOP STATE
// =====================================================
uint32_t previous_report_ms = 0;
int previous_connection_state = -1;
int previous_audio_state = -1;

// =====================================================
// HELPERS
// =====================================================
static size_t ringUsed() {
  if (!audioRing) return 0;
  size_t freeBytes = xRingbufferGetCurFreeSize(audioRing);
  return (freeBytes <= RING_SIZE) ? (RING_SIZE - freeBytes) : 0;
}

// =====================================================
// PCM CALLBACK (Bluetooth task): copy only, never block
// =====================================================
void onPcmData(const uint8_t *data, uint32_t len) {
  bool pushed = (audioRing != nullptr) &&
                (xRingbufferSend(audioRing, data, len, 0) == pdTRUE);

  uint32_t now = millis();

  portENTER_CRITICAL(&diagMux);
  uint32_t previous = last_callback_ms;
  if (previous != 0) {
    uint32_t gap = now - previous;
    if (gap > max_callback_gap_ms) {
      max_callback_gap_ms = gap;
    }
  }
  last_callback_ms = now;
  last_audio_ms = now;
  pcm_bytes += len;
  pcm_callbacks++;
  if (!pushed) {
    ring_drop_bytes += len;
  }
  portEXIT_CRITICAL(&diagMux);
}

// =====================================================
// SAMPLE RATE CALLBACK: record the request only
// =====================================================
void onSampleRate(uint16_t rate) {
  portENTER_CRITICAL(&diagMux);
  current_sample_rate = rate;
  pending_sample_rate = rate;
  portEXIT_CRITICAL(&diagMux);
}

// =====================================================
// BLUETOOTH CALLBACKS
// =====================================================
void onConnectionState(esp_a2d_connection_state_t state, void *ptr) {
  portENTER_CRITICAL(&diagMux);
  connection_state = (int)state;
  portEXIT_CRITICAL(&diagMux);
}

void onAudioState(esp_a2d_audio_state_t state, void *ptr) {
  portENTER_CRITICAL(&diagMux);
  audio_state = (int)state;
  portEXIT_CRITICAL(&diagMux);
}

// =====================================================
// I2S PLAYBACK TASK: the only code that touches I2S
// =====================================================
void i2sTask(void *param) {
  (void)param;
  static uint8_t silence[SILENCE_BYTES] = {0};
  bool playing = false;

  while (true) {
    // Apply sample-rate change requested by the source
    uint16_t wanted = pending_sample_rate;
    if (wanted != applied_sample_rate && wanted >= 8000) {
      i2s.end();
      i2s.setPins(PIN_BCK, PIN_LCK, PIN_DIN);
      if (i2s.begin(I2S_MODE_STD, wanted, BIT_WIDTH, SLOT_MODE, I2S_STD_SLOT_BOTH)) {
        Serial.printf("[I2S] Re-init %u -> %u Hz\n", applied_sample_rate, wanted);
        applied_sample_rate = wanted;
      } else {
        Serial.printf("[I2S] begin(%u) failed\n", wanted);
      }
      playing = false;
    }

    // Wait for the cushion; keep the clock fed with silence meanwhile
    if (!playing) {
      if (ringUsed() >= PREBUFFER) {
        playing = true;
      } else {
        i2s.write(silence, sizeof(silence));
        vTaskDelay(1);
        continue;
      }
    }

    size_t n = 0;
    uint8_t *item = (uint8_t *)xRingbufferReceiveUpTo(
        audioRing, &n, pdMS_TO_TICKS(20), CHUNK_BYTES);

    if (item != nullptr && n > 0) {
      size_t written = i2s.write(item, n);
      vRingbufferReturnItem(audioRing, item);
      portENTER_CRITICAL(&diagMux);
      if (written != (size_t)-1) i2s_written_bytes += written;
      portEXIT_CRITICAL(&diagMux);
    } else {
      // Ring ran dry: go back to prebuffering
      playing = false;
      portENTER_CRITICAL(&diagMux);
      underrun_count++;
      portEXIT_CRITICAL(&diagMux);
    }
  }
}

// =====================================================
// SETUP
// =====================================================
void setup() {
  Serial.begin(115200);
  delay(1500);

  Serial.println();
  Serial.println("==========================================");
  Serial.println(" ESP32 BLUETOOTH DAC (RING + I2S TASK)");
  Serial.println("==========================================");
  Serial.printf("Build: %s\n", SKETCH_VERSION);
  Serial.printf("SDK: %s\n", ESP.getSdkVersion());
  Serial.printf("Initial free heap: %lu bytes\n", (unsigned long)ESP.getFreeHeap());

  i2s.setPins(PIN_BCK, PIN_LCK, PIN_DIN);
  if (!i2s.begin(I2S_MODE_STD, SAMPLE_RATE, BIT_WIDTH, SLOT_MODE, I2S_STD_SLOT_BOTH)) {
    Serial.println("[ERROR] Native I2S initialization failed!");
    while (true) {
      delay(1000);
    }
  }
  Serial.println("[I2S] Native I2SClass initialized successfully");

  audioRing = xRingbufferCreate(RING_SIZE, RINGBUF_TYPE_BYTEBUF);
  if (!audioRing) {
    Serial.printf("[ERROR] Ring buffer allocation failed (free heap %lu)\n",
                  (unsigned long)ESP.getFreeHeap());
    while (true) {
      delay(1000);
    }
  }

  xTaskCreatePinnedToCore(i2sTask, "i2sTask", 4096, nullptr, 5, nullptr, 1);

  // false = library does NOT write to I2S; our task does
  a2dp_sink.set_stream_reader(onPcmData, false);
  a2dp_sink.set_sample_rate_callback(onSampleRate);
  a2dp_sink.set_on_connection_state_changed(onConnectionState);
  a2dp_sink.set_on_audio_state_changed(onAudioState);
  a2dp_sink.set_auto_reconnect(false);

  a2dp_sink.start("Altec_BT_DAC");
  Serial.println("[BT] Started as Altec_BT_DAC");

  previous_report_ms = millis();
}

// =====================================================
// LOOP: diagnostics only
// =====================================================
void loop() {
  uint32_t now = millis();

  int conn;
  int audio;
  portENTER_CRITICAL(&diagMux);
  conn = connection_state;
  audio = audio_state;
  portEXIT_CRITICAL(&diagMux);

  if (conn != previous_connection_state) {
    Serial.printf("[BT EVENT] Connection state: %d\n", conn);
    previous_connection_state = conn;
  }
  if (audio != previous_audio_state) {
    Serial.printf("[BT EVENT] Audio state: %d\n", audio);
    previous_audio_state = audio;
  }

  if (now - previous_report_ms >= 1000) {
    uint32_t interval = now - previous_report_ms;
    previous_report_ms = now;

    uint32_t bytes, callbacks, max_gap, last_audio, drops, underruns, i2s_bytes;
    uint16_t sample_rate;

    portENTER_CRITICAL(&diagMux);
    bytes = pcm_bytes;
    callbacks = pcm_callbacks;
    max_gap = max_callback_gap_ms;
    last_audio = last_audio_ms;
    drops = ring_drop_bytes;
    underruns = underrun_count;
    i2s_bytes = i2s_written_bytes;
    sample_rate = current_sample_rate;
    pcm_bytes = 0;
    pcm_callbacks = 0;
    max_callback_gap_ms = 0;
    ring_drop_bytes = 0;
    underrun_count = 0;
    i2s_written_bytes = 0;
    portEXIT_CRITICAL(&diagMux);

    uint32_t in_bps = (uint32_t)(((uint64_t)bytes * 1000) / interval);
    uint32_t out_bps = (uint32_t)(((uint64_t)i2s_bytes * 1000) / interval);
    uint32_t audio_age = (last_audio != 0) ? (now - last_audio) : 0xFFFFFFFF;

    Serial.printf(
        "[PCM] in %lu B/s | out %lu B/s | Callbacks: %lu | Max gap: %lu ms | "
        "Last audio: %lu ms ago | Rate: %u Hz | Ring: %lu | Drops: %lu B | "
        "Underruns: %lu | BT: %d | Audio: %d | Heap: %lu | Min heap: %lu\n",
        (unsigned long)in_bps,
        (unsigned long)out_bps,
        (unsigned long)callbacks,
        (unsigned long)max_gap,
        (unsigned long)audio_age,
        sample_rate,
        (unsigned long)ringUsed(),
        (unsigned long)drops,
        (unsigned long)underruns,
        conn,
        audio,
        (unsigned long)ESP.getFreeHeap(),
        (unsigned long)ESP.getMinFreeHeap());
  }

  delay(20);
}
