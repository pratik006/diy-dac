#include <Arduino.h>
#include <ESP_I2S.h>
#include "BluetoothA2DPSinkQueued.h"
#include "esp_a2dp_api.h"

// =====================================================
// BUILD IDENTIFICATION
// =====================================================
#define SKETCH_VERSION "DAC_NO_AUDIOTOOLS_V1"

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

// =====================================================
// AUDIO OBJECTS (NO AUDIOTOOLS)
// =====================================================
I2SClass i2s;
BluetoothA2DPSinkQueued a2dp_sink(i2s);

// =====================================================
// DIAGNOSTIC DATA
// =====================================================
portMUX_TYPE diagMux = portMUX_INITIALIZER_UNLOCKED;

volatile uint32_t pcm_bytes = 0;
volatile uint32_t pcm_callbacks = 0;
volatile uint32_t max_callback_gap_ms = 0;
volatile uint32_t last_callback_ms = 0;
volatile uint32_t last_audio_ms = 0;
volatile uint16_t current_sample_rate = SAMPLE_RATE;
volatile uint16_t pending_sample_rate = SAMPLE_RATE;
uint16_t applied_sample_rate = SAMPLE_RATE;

volatile int connection_state = -1;
volatile int audio_state = -1;

// =====================================================
// MAIN LOOP STATE
// =====================================================
uint32_t previous_report_ms = 0;
int previous_connection_state = -1;
int previous_audio_state = -1;

// =====================================================
// PCM CALLBACK
// =====================================================
void onPcmData(const uint8_t *data, uint32_t len) {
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
  portEXIT_CRITICAL(&diagMux);
}

// =====================================================
// SAMPLE RATE CALLBACK
// =====================================================
void onSampleRate(uint16_t rate) {
  portENTER_CRITICAL(&diagMux);
  current_sample_rate = rate;
  pending_sample_rate = rate;
  portEXIT_CRITICAL(&diagMux);
}

// =====================================================
// BLUETOOTH CONNECTION CALLBACK
// =====================================================
void onConnectionState(esp_a2d_connection_state_t state, void *ptr) {
  portENTER_CRITICAL(&diagMux);
  connection_state = (int)state;
  portEXIT_CRITICAL(&diagMux);
}

// =====================================================
// BLUETOOTH AUDIO STATE CALLBACK
// =====================================================
void onAudioState(esp_a2d_audio_state_t state, void *ptr) {
  portENTER_CRITICAL(&diagMux);
  audio_state = (int)state;
  portEXIT_CRITICAL(&diagMux);
}

// =====================================================
// SETUP
// =====================================================
void setup() {
  Serial.begin(115200);
  delay(1500);

  Serial.println();
  Serial.println("==========================================");
  Serial.println("     ESP32 BLUETOOTH DAC (NO AUDIOTOOLS)");
  Serial.println("==========================================");
  Serial.printf("Build: %s\n", SKETCH_VERSION);
  Serial.printf("SDK: %s\n", ESP.getSdkVersion());
  Serial.printf("Initial free heap: %lu bytes\n", (unsigned long)ESP.getFreeHeap());

  // Configure native Arduino ESP32 I2S pins and standard mode
  i2s.setPins(PIN_BCK, PIN_LCK, PIN_DIN);
  if (!i2s.begin(I2S_MODE_STD, SAMPLE_RATE, BIT_WIDTH, SLOT_MODE, I2S_STD_SLOT_BOTH)) {
    Serial.println("[ERROR] Native I2S initialization failed!");
    while (true) {
      delay(1000);
    }
  }

  Serial.println("[I2S] Native I2SClass initialized successfully");

  // Keep I2S output active while observing PCM callbacks
  a2dp_sink.set_stream_reader(onPcmData, true);
  a2dp_sink.set_sample_rate_callback(onSampleRate);
  a2dp_sink.set_on_connection_state_changed(onConnectionState);
  a2dp_sink.set_on_audio_state_changed(onAudioState);
  a2dp_sink.set_auto_reconnect(false);

  a2dp_sink.set_task_core(1);
  a2dp_sink.set_task_priority(5);
  a2dp_sink.set_i2s_ringbuffer_size(48 * 1024);
  a2dp_sink.set_i2s_ringbuffer_prefetch_percent(60);

  a2dp_sink.start("Altec_BT_DAC");
  Serial.println("[BT] Started as Altec_BT_DAC");

  previous_report_ms = millis();
}

// =====================================================
// LOOP
// =====================================================
void loop() {
  uint32_t now = millis();

  uint16_t wanted = pending_sample_rate;
  if (wanted != applied_sample_rate && wanted >= 8000) {
    if (i2s.configureTX(wanted, BIT_WIDTH, SLOT_MODE)) {
      Serial.printf("[I2S] Sample rate %u -> %u Hz\n", applied_sample_rate, wanted);
      applied_sample_rate = wanted;
    } else {
      Serial.printf("[I2S] configureTX(%u) failed\n", wanted);
    }
  }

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

  if (now - previous_report_ms >= 3000) {
    uint32_t interval = now - previous_report_ms;
    previous_report_ms = now;

    uint32_t bytes;
    uint32_t callbacks;
    uint32_t max_gap;
    uint32_t last_audio;
    uint16_t sample_rate;

    portENTER_CRITICAL(&diagMux);
    bytes = pcm_bytes;
    callbacks = pcm_callbacks;
    max_gap = max_callback_gap_ms;
    last_audio = last_audio_ms;
    sample_rate = current_sample_rate;

    pcm_bytes = 0;
    pcm_callbacks = 0;
    max_callback_gap_ms = 0;
    portEXIT_CRITICAL(&diagMux);

    uint32_t bytes_per_second = 0;
    if (interval > 0) {
      bytes_per_second = (uint32_t)(((uint64_t)bytes * 1000) / interval);
    }

    uint32_t audio_age = 0xFFFFFFFF;
    if (last_audio != 0) {
      audio_age = now - last_audio;
    }

    Serial.printf(
        "[PCM] %lu B/%lums | %lu B/s | "
        "Callbacks: %lu | Max gap: %lu ms | "
        "Last audio: %lu ms ago | "
        "Rate: %u Hz | BT: %d | Audio: %d | "
        "Heap: %lu | Min heap: %lu\n",
        (unsigned long)bytes,
        (unsigned long)interval,
        (unsigned long)bytes_per_second,
        (unsigned long)callbacks,
        (unsigned long)max_gap,
        (unsigned long)audio_age,
        sample_rate,
        conn,
        audio,
        (unsigned long)ESP.getFreeHeap(),
        (unsigned long)ESP.getMinFreeHeap()
    );
  }

  delay(20);
}
