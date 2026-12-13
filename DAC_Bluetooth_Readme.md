# DIY ESP32 Bluetooth DAC --- Debug Handoff

**Last verified: 13 Dec 2026** · Keep this as the baseline for a new
debugging session. Change one variable per test.

## Goal

Build a Bluetooth audio receiver/DAC for an **Altec Lansing 5.1 speaker
system**, currently connected through its **stereo-in** input (front
three speakers in use). Accept audio from Android, Windows PC and
MacBook; deliver clean stereo analog audio through an external I²S DAC.

## Hardware and environment

  -----------------------------------------------------------------------
  Item                                Current setup
  ----------------------------------- -----------------------------------
  ESP32                               ESP-WROOM-32 development board,
                                      Robu SKU 835800

  Arduino board package               **ESP32 core 4.0.0**

  DAC                                 CJMCU-5102 / PCM5102-family I²S DAC
                                      module, Robu SKU R263881

  Amplifier/speakers                  Altec Lansing 5.1, stereo input

  Bluetooth                           A2DP Sink; advertised name
                                      `Altec_BT_DAC`

  Libraries/APIs seen in project      `BluetoothA2DPSink`,
                                      `BluetoothA2DPSinkQueued.h`,
                                      `AudioTools.h`, `esp_a2dp_api.h`,
                                      `ESP_I2S.h`

  Exact A2DP / AudioTools library     latest version from github zip
  versions                            

  Wi-Fi / Bluetooth sleep             Wi-Fi disabled; Bluetooth sleep
                                      disabled
  -----------------------------------------------------------------------

### I²S wiring

  ESP32     DAC signal
  --------- ------------------------------------
  GPIO 26   BCK / BCLK
  GPIO 25   WS / LCK
  GPIO 22   DIN / ESP32 data out → DAC data in

GPIO22 is the current working data pin. GPIO19 was mentioned only as a
possible controlled experiment; no confirmed pin-related fault.

## What works / successful tests

-   ESP32 advertises, pairs/connects and receives A2DP audio.
-   **Android playback has been consistently clean** in the recorded
    tests.
-   DAC → amplifier/speaker path can produce clean audio; an
    ESP32-generated sine test was clean (this bypassed Bluetooth, so it
    does not validate A2DP).
-   A PC/Mac sample-rate mismatch caused a pitch problem: the source
    negotiated **48 kHz** while I²S was fixed at **44.1 kHz**. Changing
    I²S to **48 kHz** fixed the pitch issue.
-   MacBook audio does play, but still has intermittent sharp
    crackles/stutters.
-   MacBook CoreAudio UI showed 44.1 kHz, 2-channel, 32-bit float. This
    is the macOS output format and does **not** prove the Bluetooth A2DP
    negotiated format.

## Tests and outcomes

  -----------------------------------------------------------------------
  I²S buffer_count /      Android                 MacBook
  buffer_size (AudioTools                         
  configuration)                                  
  ----------------------- ----------------------- -----------------------
  8 / 512                 Clean                   Noticeable crackling,
                                                  about every 0.5 s

  16 / 1024               Not reliably            Not a useful comparison
                          discoverable; DMA       
                          warning                 

  16 / 512                Clean                   Crackling improved
                                                  slightly, not fixed

  24 / 512                Not fully characterized Plays; occasional
                                                  crackles/fractional
                                                  delays remain
  -----------------------------------------------------------------------

These are tests from the earlier **AudioTools-based configuration**. The
current diagnostic sketch below uses Arduino-ESP32 `ESP_I2S.h`; do not
assume the two configurations or their buffer parameters map directly to
each other.

A warning was seen even with AudioTools `buffer_count=24`,
`buffer_size=512`:

``` text
dma_frame_num 1024 exceeds max 1023: limited
```

Origin of `1024` is unknown. Do not assume it is directly derived from
`buffer_size=512`. Investigate the active I²S initialization path,
library defaults, calculated DMA parameters and whether the flashed
build matches the sketch. Avoid increasing buffers until understood.

## Diagnostic evidence

-   Earlier MacBook capture: roughly **32--41 KB per 250 ms** in some
    periods, with callback gaps commonly around **53--120 ms**
    (occasionally higher).
-   Later MacBook capture: approximately **45--49 KB per 250 ms** (about
    180--197 KB/s), near the 44.1 kHz/16-bit/stereo expectation of
    **176,400 B/s**; callback timing also became more regular in parts
    of the capture.
-   A separate MacBook diagnostic capture showed callback gaps commonly
    around **97--170 ms** while audio was active, with throughput
    varying from **24,576 to 49,152 bytes per 250 ms**. This is below
    the 48 kHz/16-bit/stereo expectation of **192,000 B/s** for many
    intervals.
-   Android capture at 44.1 kHz showed mostly **171--182 KB/s**, around
    67--71 callbacks/s, with clean playback.
-   These counters measure **decoded PCM callback delivery to the
    sketch**, not raw Bluetooth packet arrival, packet loss, or I²S DMA
    underruns. A callback gap alone does not prove the transport is
    dropping packets.

## Current diagnostic sketch (Arduino-ESP32 `ESP_I2S.h`)

This is the current test baseline supplied on 13 Dec 2026. It fixes I²S
at 48 kHz for the PC test, counts decoded PCM callbacks/bytes and
records the maximum callback gap. `set_stream_reader(..., true)` keeps
normal I²S output active while observing PCM.

``` cpp
#include <Arduino.h>
#include "ESP_I2S.h"
#include "BluetoothA2DPSink.h"

const uint8_t I2S_SCK   = 26;
const uint8_t I2S_WS    = 25;
const uint8_t I2S_SDOUT = 22;
static const uint32_t SAMPLE_RATE = 48000;

I2SClass i2s;
BluetoothA2DPSink a2dp_sink(i2s);

portMUX_TYPE statsMux = portMUX_INITIALIZER_UNLOCKED;
volatile uint32_t pcmBytes = 0, pcmCallbacks = 0;
volatile uint32_t lastCallbackUs = 0, maxCallbackGapUs = 0;
volatile uint16_t callbackSampleRate = 0;

void onSampleRate(uint16_t rate) {
  callbackSampleRate = rate;
}

void onPcmData(const uint8_t *data, uint32_t len) {
  uint32_t now = micros();
  portENTER_CRITICAL(&statsMux);
  pcmBytes += len;
  pcmCallbacks++;
  if (lastCallbackUs != 0) {
    uint32_t gap = now - lastCallbackUs;
    if (gap > maxCallbackGapUs) maxCallbackGapUs = gap;
  }
  lastCallbackUs = now;
  portEXIT_CRITICAL(&statsMux);
}

void setup() {
  Serial.begin(115200);
  delay(1000);

  Serial.printf("Configured sample rate: %lu Hz\n",
                (unsigned long)SAMPLE_RATE);
  Serial.println("Configured PCM: 16-bit stereo");
  Serial.printf("I2S BCLK: GPIO %d\n", I2S_SCK);
  Serial.printf("I2S WS: GPIO %d\n", I2S_WS);
  Serial.printf("I2S DIN: GPIO %d\n", I2S_SDOUT);

  i2s.setPins(I2S_SCK, I2S_WS, I2S_SDOUT);
  if (!i2s.begin(I2S_MODE_STD, SAMPLE_RATE,
                 I2S_DATA_BIT_WIDTH_16BIT,
                 I2S_SLOT_MODE_STEREO, I2S_STD_SLOT_BOTH)) {
    Serial.println("ERROR: I2S initialization failed!");
    while (true) delay(1000);
  }

  a2dp_sink.set_sample_rate_callback(onSampleRate);
  a2dp_sink.set_stream_reader(onPcmData, true);
  Serial.println("[BT] Starting Bluetooth A2DP sink...");
  a2dp_sink.start("Altec_BT_DAC");
  Serial.println("[BT] Started");
}

void loop() {
  static uint32_t lastReportMs = 0;
  static uint16_t previousRate = 0;

  if (millis() - lastReportMs >= 1000) {
    lastReportMs = millis();
    uint32_t bytes, callbacks, maxGap, lastAudio;
    uint16_t rateFromCallback;

    portENTER_CRITICAL(&statsMux);
    bytes = pcmBytes; callbacks = pcmCallbacks;
    maxGap = maxCallbackGapUs;
    pcmBytes = 0; pcmCallbacks = 0; maxCallbackGapUs = 0;
    lastAudio = lastCallbackUs;
    rateFromCallback = callbackSampleRate;
    portEXIT_CRITICAL(&statsMux);

    uint16_t sinkRate = a2dp_sink.sample_rate();
    uint16_t channels = a2dp_sink.channels();

    Serial.println("--------------------------------");
    Serial.printf("PCM throughput: %lu bytes/sec\n", (unsigned long)bytes);
    Serial.printf("PCM callbacks: %lu/sec\n", (unsigned long)callbacks);
    Serial.printf("Maximum callback gap: %lu ms\n", (unsigned long)(maxGap / 1000));
    if (lastAudio == 0) Serial.println("Last audio: No PCM received yet");
    else Serial.printf("Last audio: %lu ms ago\n",
                       (unsigned long)((micros() - lastAudio) / 1000));
    Serial.printf("A2DP sink sample rate: %u Hz\n", sinkRate);
    Serial.printf("Sample-rate callback: %u Hz\n", rateFromCallback);
    Serial.printf("A2DP channels: %u\n", channels);

    if (sinkRate > 0 && channels > 0) {
      uint32_t expected = (uint32_t)sinkRate * channels * 2;
      Serial.printf("Expected PCM throughput: %lu bytes/sec\n",
                    (unsigned long)expected);
    }
    if (rateFromCallback != previousRate) {
      Serial.printf("[RATE CHANGE] %u -> %u Hz\n",
                    previousRate, rateFromCallback);
      previousRate = rateFromCallback;
    }
  }
  delay(10);
}
```

### Earlier AudioTools I²S configuration tested

``` cpp
auto cfg = i2s.defaultConfig(TX_MODE);
cfg.pin_bck = PIN_BCK;       // GPIO 26
cfg.pin_ws = PIN_LCK;        // GPIO 25
cfg.pin_data = PIN_DIN;      // GPIO 22
cfg.sample_rate = 44100;
cfg.bits_per_sample = 16;
cfg.channels = 2;
cfg.i2s_format = I2S_STD_FORMAT;
cfg.buffer_count = 24;       // tested values also included 8 and 16
cfg.buffer_size = 512;       // 1024 tested with buffer_count=16
if (!i2s.begin(cfg)) {
  // initialization error handling
}
```

## Most likely areas to investigate (not yet proven)

1.  **PCM delivery / task scheduling jitter:** MacBook callback
    intervals and short-window throughput have been irregular in some
    captures. Could reflect A2DP decode/task scheduling or callback
    batching; not proof of over-the-air packet loss.
2.  **I²S starvation / DMA behaviour:** If the I²S consumer is not
    supplied with data in time, it can produce crackles even if
    Bluetooth reception is healthy.
3.  **Bluetooth-to-I²S coupling / output lifecycle:** A2DP reception and
    I²S output may be too tightly coupled; an intermediate queue can
    absorb bursty delivery.
4.  **MacBook-specific A2DP negotiation/transmission or host
    scheduling:** Android is clean, so compare sources under identical
    firmware and playback conditions.
5.  **Unexpected DMA frame warning:** Resolve why `dma_frame_num=1024`
    appears despite AudioTools `buffer_size=512`.

A library discussion reports similar ESP32-WROOM + PCM5102A behaviour
where Android worked but iOS audio quality was poor. The ESP32-A2DP
maintainer discussed I²S output activation/deactivation and suggested
testing `set_output_active_by_state(false)`; verify the installed
library version and current default before treating this as a meaningful
change. The library also offers `BluetoothA2DPSinkQueued`, with a
separate I²S task and ring buffer/prefetch, as a possible way to
decouple Bluetooth PCM delivery from I²S consumption. These are
candidate experiments, not confirmed fixes.

## Next debugging sequence

1.  Record exact **ESP32-A2DP** and **AudioTools** library versions;
    keep Arduino ESP32 core at the recorded **4.0.0** baseline.
2.  Play a continuous 1 kHz sine **over Bluetooth from the MacBook**;
    note whether the crackle is audible. The previous ESP32-generated
    sine test bypassed Bluetooth.
3.  Correlate audible crackles with callback gaps and throughput; add
    per-callback `len` and interval logging if needed.
4.  Test I²S output lifecycle (`set_output_active_by_state(false)`) only
    after checking the installed library's default/implementation.
5.  If needed, test `BluetoothA2DPSinkQueued` to decouple A2DP reception
    from I²S writes.
6.  Investigate the `dma_frame_num=1024` warning and identify which I²S
    driver/configuration emits it.
7.  Only then test GPIO19 in place of GPIO22, changing no other
    variable.
8.  For final firmware, use the A2DP sample-rate callback to configure
    I²S dynamically for the negotiated **44.1/48 kHz** rate. The current
    diagnostic sketch only records the rate; it does **not** reconfigure
    I²S dynamically.

**Working conclusion:** The DAC/speaker path is capable of clean output
and Android is clean. The remaining fault is source-dependent (currently
most evident with the MacBook), somewhere in the A2DP decode/callback →
buffering/task scheduling → I²S output path. The exact cause is not
established. Do not label it "Bluetooth packet loss" until packet-level
statistics or equivalent evidence confirms that.
