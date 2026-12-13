# DIY Wi-Fi DAC — Project Notes

## Goal

Build a DIY wireless audio receiver/DAC that can play audio from a computer over Wi-Fi and feed the existing Altec Lansing speaker system through an I²S DAC.

The current working test path uses UDP audio streaming from Rhythmbox on Ubuntu to an ESP32. The target PCM format is **44.1 kHz, 16-bit, stereo**.

## Operating environment

- **Host OS:** Ubuntu (Pop!_OS desktop environment)
- **Music player:** Rhythmbox
- **Audio server:** PipeWire with PulseAudio-compatible interface (`pipewire-pulse`)
- **Audio routing/capture:** `pactl` and PulseAudio-compatible monitor source
- **Transport:** UDP over Wi-Fi
- **Sender:** FFmpeg
- **Receiver:** ESP32

Note: Although we use PulseAudio-compatible commands, the actual audio server reported by `pactl` is PipeWire. No `pavucontrol` GUI is required.

## Hardware

| Component | Details |
|---|---|
| Microcontroller | ESP32-WROOM-32 development board |
| DAC module | CJMCU-5102 I²S DAC module |
| Speaker system | Existing Altec Lansing 5.1 speaker system; current test uses stereo audio |
| I²S BCK | GPIO 26 |
| I²S WS/LCK | GPIO 25 |
| I²S DIN | GPIO 22 |

## ESP32 audio configuration

- Sample rate: 44,100 Hz
- Sample format: signed 16-bit little-endian PCM
- Channels: 2 (stereo)
- I²S format: standard I²S
- AudioTools `I2SStream` configured in transmit mode
- I²S buffer configuration:
  - `buffer_count = 24`
  - `buffer_size = 512`
- UDP listening port: `1234`
- ESP32 IP observed during the test: `192.168.1.57`

Required uncompressed PCM data rate:

```text
44,100 samples/sec × 2 channels × 2 bytes/sample = 176,400 bytes/sec
```

With 1,400-byte UDP payloads, this is approximately 126 full-sized packets/sec, with additional smaller packets depending on FFmpeg's packetization.

## Changes and experiments completed

### 1. ESP32 UDP audio receiver

The ESP32 sketch was changed from the Bluetooth A2DP test path to a Wi-Fi UDP receiver.

The sketch:
- Connects to the 2.4 GHz Wi-Fi network.
- Listens for UDP packets on port `1234`.
- Reads incoming PCM data into a packet buffer.
- Writes received data to the I²S output using `I2SStream`.
- Reports UDP and I²S write diagnostics over Serial.

The diagnostic output includes:
- UDP packets/sec and bytes/sec
- Bytes accepted by `i2s.write()`
- Short-write and zero-write counts
- Maximum observed I²S write duration
- Maximum interval between packet reads
- Minimum and maximum packet sizes
- Free and minimum heap
- Wi-Fi RSSI

Note: The I²S byte count measures bytes accepted by the software write call. It does not independently prove that every sample was played by the I²S hardware without underruns.

### 2. Wi-Fi signal-strength investigation

The ESP32 initially reported:

```text
WiFi RSSI: -82 dBm
WiFi RSSI: -81 dBm
```

This was a weak signal at the intended test position.

The ESP32 was moved close to the Wi-Fi router. RSSI improved to:

```text
WiFi RSSI: -24 dBm
```

The reported link-rate diagnostic remained `78 Mbps`; this is a link-rate figure, not actual UDP audio throughput.

After moving the ESP32 close to the router, music became audible through the DAC/speaker path.

**Conclusion:** Wi-Fi signal strength was a major contributor to the earlier poor/fragmented playback. The final installation position still needs to be tested.

### 3. UDP sender tests with FFmpeg

Test PCM file:

```text
/tmp/test-audio.pcm
```

The file was identified by FFmpeg as:
- Raw signed 16-bit PCM (`s16le`)
- 44,100 Hz
- Stereo
- 10 seconds
- Approximately 1,411 kb/s

#### Real-time paced file test

Command used:

```bash
ffmpeg -re \
  -stream_loop -1 \
  -f s16le -ar 44100 -ac 2 \
  -i /tmp/test-audio.pcm \
  -c:a copy \
  -f s16le \
  "udp://192.168.1.57:1234?pkt_size=1400"
```

The ESP32 initially showed very low receive rates, around 7–21 packets/sec and approximately 10–28 KB/sec.

Packet-read gaps reached roughly 127–337 ms. I²S writes that did occur were full-length, with observed write durations around 29–45 μs.

FFmpeg also reported lag/resume messages and finished at approximately `0.618x` speed in that run.

#### Unpaced file throughput test

The `-re` option was removed:

```bash
ffmpeg \
  -stream_loop -1 \
  -f s16le -ar 44100 -ac 2 \
  -i /tmp/test-audio.pcm \
  -c:a copy \
  -f s16le \
  "udp://192.168.1.57:1234?pkt_size=1400"
```

FFmpeg reported:

```text
size=96272KiB time=00:09:19.69 bitrate=1409.1kbits/s speed=65.8x elapsed=0:00:08.50
```

This showed that the host could send the file much faster than real time. It was a throughput test, not a valid real-time playback test. Unpaced transmission can overwhelm the ESP32's UDP receive queue.

### 4. Previous PulseAudio monitor-source experiment

A previous attempt used the monitor source of a Jabra USB audio output:

```bash
ffmpeg -re \
  -f pulse \
  -i alsa_output.usb-GN_Netcom_A_S_Jabra_EVOLVE_LINK_MS_0008858B79620A-00.iec958-stereo.monitor \
  -ac 2 -ar 44100 \
  -c:a pcm_s16le \
  -f s16le \
  "udp://192.168.1.57:1234?pkt_size=1400"
```

This captures audio from the specified output device's monitor source and sends converted PCM to the ESP32.

For live capture, `-re` is unnecessary because the audio capture source is already real-time.

This was not the final working Rhythmbox routing method.

## 5. Working Rhythmbox → ESP32 audio routing

**Status: Successfully tested on 13 December 2026.**

The working configuration uses a virtual sink managed by PipeWire, accessed through the PulseAudio-compatible `pactl` interface.

No GUI volume-control application is required.

### Step 1: Create the virtual sink

Run:

```bash
pactl load-module module-null-sink \
  sink_name=udp_dac \
  sink_properties=device.description=ESP32_DAC
```

This returns a module ID.

The virtual sink is named:

```text
udp_dac
```

Its corresponding monitor source is:

```text
udp_dac.monitor
```

Important: The module ID and sink ID are dynamically assigned. Do not assume they will remain the same after a reboot or when recreating the sink.

### Step 2: Verify the virtual sink

```bash
pactl list short sinks
```

Example output from the successful session:

```text
57  alsa_output.usb-GN_Netcom_A_S_Jabra_EVOLVE_LINK_MS_0008858B79620A-00.iec958-stereo  PipeWire  s16le 2ch 48000Hz  RUNNING
322 alsa_output.pci-0000_26_00.1.hdmi-stereo  PipeWire  s32le 2ch 48000Hz  SUSPENDED
425 udp_dac  PipeWire  float32le 2ch 48000Hz  SUSPENDED
```

Verify the monitor source:

```bash
pactl list short sources | grep udp_dac
```

### Step 3: Start Rhythmbox and identify its audio stream

Start Rhythmbox and play a song.

List active sink inputs:

```bash
pactl list short sink-inputs
```

For detailed information:

```bash
pactl list sink-inputs
```

Find the entry with:

```text
application.name = "Rhythmbox"
```

Identify its:
- Sink Input ID
- Current Sink ID

Example from the successful test:

```text
Sink Input #196
    Sink: 439
    Sample Specification: s16le 2ch 44100Hz
```

The Rhythmbox stream was initially routed to sink `439`, not the virtual sink `425`.

This was the reason the ESP32 was receiving audio data but not necessarily the intended Rhythmbox music.

### Step 4: Move Rhythmbox to the virtual sink

Use:

```bash
pactl move-sink-input 196 udp_dac
```

Replace `196` with the current Rhythmbox sink-input ID.

Verify:

```bash
pactl list short sink-inputs
```

The output should now show the Rhythmbox stream associated with the `udp_dac` sink ID.

Alternatively, check:

```bash
pactl list sink-inputs
```

Confirm that the Rhythmbox stream's `Sink:` field matches the current `udp_dac` sink ID.

### Step 5: Start FFmpeg UDP streaming

Run this in another terminal:

```bash
ffmpeg \
  -f pulse \
  -i udp_dac.monitor \
  -ac 2 \
  -ar 44100 \
  -c:a pcm_s16le \
  -f s16le \
  "udp://192.168.1.57:1234?pkt_size=1400"
```

Expected FFmpeg input:

```text
Audio: pcm_s16le, 48000 Hz, stereo
```

Expected output:

```text
Audio: pcm_s16le, 44100 Hz, stereo
```

FFmpeg automatically resamples the PipeWire virtual sink's 48 kHz audio to the ESP32's required 44.1 kHz format.

Do not add `-re` to this live capture command.

### Step 6: Listen

Play music in Rhythmbox.

Expected signal path:

```text
Rhythmbox
    |
    v
udp_dac (virtual sink)
    |
    v
udp_dac.monitor
    |
    v
FFmpeg (48 kHz -> 44.1 kHz)
    |
    v
UDP port 1234
    |
    v
ESP32
    |
    v
I2S
    |
    v
CJMCU-5102
    |
    v
Altec Lansing speakers
```

### Step 7: Stop and clean up

Stop FFmpeg:

```text
Ctrl+C
```

To restore Rhythmbox to its normal audio output, identify its current sink-input ID and move it back to the desired physical sink:

```bash
pactl move-sink-input SINK_INPUT_ID SINK_NAME
```

For example:

```bash
pactl move-sink-input 196 \
  alsa_output.usb-GN_Netcom_A_S_Jabra_EVOLVE_LINK_MS_0008858B79620A-00.iec958-stereo
```

To remove the virtual sink:

First identify the module ID:

```bash
pactl list short modules | grep null-sink
```

Then unload it:

```bash
pactl unload-module MODULE_ID
```

### Useful commands

Check audio server:

```bash
pactl info | grep "Server Name"
```

List sinks:

```bash
pactl list short sinks
```

List monitor sources:

```bash
pactl list short sources
```

List active audio streams:

```bash
pactl list short sink-inputs
```

Inspect Rhythmbox routing:

```bash
pactl list sink-inputs
```

The virtual sink and Rhythmbox stream routing may need to be recreated after a restart. Repeat the steps above when starting a new session.

## 6. Successful live music playback test

**Date: 13 December 2026**

Real music from Rhythmbox was successfully played through the ESP32 DAC and Altec Lansing speaker system after correcting the Rhythmbox sink routing.

Song used during the test:

```text
Jaane Nahin Denge - Sonu Nigam
```

### FFmpeg diagnostics

FFmpeg reported:

```text
Input #0, pulse, from 'udp_dac.monitor':
Audio: pcm_s16le, 48000 Hz, stereo

Output #0, s16le:
Audio: pcm_s16le, 44100 Hz, stereo

size=15780KiB time=00:01:31.59 bitrate=1411.3kbits/s speed=1x elapsed=0:01:31.60
```

This confirms that the live audio capture and resampling were operating at approximately real-time speed.

### ESP32 diagnostics

Representative output:

```text
UDP: 140 packets/s | 176400 bytes/s
I2S: 176400 bytes/s | Short writes: 0 | Zero writes: 0
Max I2S write: 31 us | Max UDP gap: 83135 us
Packet size: min=420 | max=1400
Free heap: 176704 | Minimum heap: 123184
```

Across the supplied diagnostic samples:

| Metric | Observed |
|---|---:|
| UDP throughput | ~170–182 KB/s |
| Typical UDP throughput | 176,400 bytes/s |
| UDP packets/sec | 135–145 |
| I²S accepted bytes | Matched UDP bytes |
| Short writes | 0 |
| Zero writes | 0 |
| Maximum I²S write duration | 31–39 μs |
| Maximum UDP packet-read gap | Approximately 81–84 ms |
| Minimum packet size | 420 bytes |
| Maximum packet size | 1,400 bytes |
| Minimum heap observed | 123,184 bytes |

### Current conclusion

- Rhythmbox routing to `udp_dac` is working.
- FFmpeg captures actual music from `udp_dac.monitor`.
- FFmpeg converts 48 kHz audio to 44.1 kHz stereo PCM.
- ESP32 receives approximately the expected audio data rate.
- I²S software writes are completing without reported short or zero writes.
- Actual music is audible through the Altec Lansing speakers.

**Remaining issue:** Minor audible crackles and stutters occur intermittently.

The approximately 81–84 ms maximum UDP read gap deserves further investigation. Average throughput being correct does not guarantee continuous playback.

The current receiver still processes UDP packets and writes them to I²S in the same loop.

## Current state (13 December 2026)

### Working

- ESP32 joins Wi-Fi successfully.
- ESP32 listens on UDP port `1234`.
- I²S DAC initializes successfully.
- UDP packets are received and written to I²S.
- Real music from Rhythmbox is audible through the speaker system.
- PulseAudio-compatible virtual sink creation works through `pactl`.
- Rhythmbox can be routed to `udp_dac` using `pactl move-sink-input`.
- FFmpeg captures the virtual sink monitor and converts 48 kHz audio to 44.1 kHz S16LE stereo.
- Live FFmpeg streaming maintains approximately real-time speed.
- ESP32 receives approximately 176,400 bytes/sec.
- No short or zero I²S writes were observed in the supplied diagnostic samples.
- Moving the ESP32 near the router improved RSSI from approximately -82 dBm to -24 dBm.

### Not yet fully resolved

- Minor audible crackles/stutters remain during music playback.
- Maximum observed UDP packet-read gaps are approximately 81–84 ms.
- No independent confirmation of I²S DMA underrun-free playback exists.
- The ESP32's final installation position may have much weaker Wi-Fi signal than the near-router test.
- The current single-loop receiver may be sensitive to irregular UDP arrival timing.
- A separate UDP receive task and bounded PCM ring buffer may be needed.
- Actual I²S hardware/DMA playback continuity still needs investigation.

## Suggested next steps

1. Measure Wi-Fi RSSI at the intended final installation position.
2. Investigate the relationship between audible crackles and UDP packet-read gaps.
3. Add a bounded ring buffer between UDP reception and I²S playback.
4. Separate UDP reception and I²S playback into independent tasks.
5. Investigate I²S DMA underruns and playback buffering.
6. Once stable, consider adding an automatic startup script or service for the host-side virtual sink and FFmpeg sender.

## Important distinction

This document describes the **Wi-Fi UDP audio experiment**.

It is separate from the earlier Bluetooth A2DP path. The Bluetooth-specific MacBook crackling investigation and its callback diagnostics are not evidence about the UDP receiver's current performance.

## Analysis

Your live playback log confirms two clear patterns even with a strong signal (rssi: -26 to -37 dBm) and a wired sender:Most 4-second windows stay near target (123–125/s, ~172–176 KB/s), with m:6–10 missing packets, g around 83–91 ms, d:0 (zero ring-buffer drops), and u:3–7 underruns.Occasional spike windows (m:23–32, g: 177–216 ms) still pull UDP rate down to 119–120/s (~167–168 KB/s) and push u up to 10 (20,480 B silence) in one window, though the running average stays around ~171.5–172.8 KB/s (close to the 176,400 B/s target for 44.1 kHz / 16-bit stereo PCM).   Notice r (ring bytes) jumps up and down (4,428 to 43,276 B): Packets sometimes arrive in small bursts (r: 26,524 or 43,276), followed by a gap that drains the ring buffer before the next burst arrives.Why m Is Still 6–32 Even at -26 to -37 dBmLive PipeWire + FFmpeg pacing vs. steady stream: Earlier, the steady Python tone test had m:0 on clean windows, whereas live udp_dac.monitor -> ffmpeg (aresample=44100:async=1000:first_pts=0) -> UDP shows m > 0 every window. PipeWire/FFmpeg buffering or async resampling can produce uneven packet intervals or occasional bursts.   2.4 GHz channel / airtime contention: Even with strong RSSI (-26 to -37 dBm), co-channel interference or router/2.4 GHz airtime delays can cause occasional packet loss bursts (m:23–32, g: 177–216 ms).


Using a steady sender with python script here is the log

Python script

```
import math
import socket
import struct
import time

ESP32_IP = "192.168.1.57"
PORT = 1234
AUDIO_BYTES_PER_PACKET = 1396  # divisible by 4 (16-bit stereo = 4 bytes/sample frame)

SAMPLE_RATE = 44100
CHANNELS = 2
BYTES_PER_FRAME = CHANNELS * 2  # 4 bytes per stereo frame
FRAMES_PER_PACKET = AUDIO_BYTES_PER_PACKET // BYTES_PER_FRAME  # 349 stereo frames
BYTES_PER_SEC = SAMPLE_RATE * BYTES_PER_FRAME  # 176,400 B/s
PKT_INTERVAL_SEC = AUDIO_BYTES_PER_PACKET / BYTES_PER_SEC  # ~0.00791383 s (7.914 ms)
TONE_FREQ_HZ = 440.0
AMPLITUDE = 0.25  # keep modest (-12 dBFS) to avoid clipping on speakers

sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

seq = 0
phase = 0.0
phase_step = (2.0 * math.pi * TONE_FREQ_HZ) / SAMPLE_RATE
start_time = time.perf_counter()
next_send = start_time
last_report = start_time
sent_pkts_window = 0

print(f"Sending steady 44.1kHz 16-bit stereo to {ESP32_IP}:{PORT} (~{1.0 / PKT_INTERVAL_SEC:.1f} pkt/s)")

try:
    while True:
        now = time.perf_counter()
        if now < next_send:
            sleep_for = next_send - now
            # Sleep most of the way, then spin briefly for tighter packet spacing
            if sleep_for > 0.002:
                time.sleep(sleep_for - 0.001)
            continue

        # Build 349 stereo s16le frames (1396 bytes) with continuous phase
        samples = []
        for _ in range(FRAMES_PER_PACKET):
            val = int(AMPLITUDE * 32767.0 * math.sin(phase))
            samples.append(val)  # Left
            samples.append(val)  # Right
            phase += phase_step
            if phase >= 2.0 * math.pi:
                phase -= 2.0 * math.pi

        pcm = struct.pack(f"<{FRAMES_PER_PACKET * CHANNELS}h", *samples)
        packet = struct.pack("!I", seq) + pcm
        sock.sendto(packet, (ESP32_IP, PORT))

        seq = (seq + 1) & 0xFFFFFFFF
        sent_pkts_window += 1
        next_send += PKT_INTERVAL_SEC

        # If host ever fell far behind, resync rather than bursting catch-up packets
        if time.perf_counter() - next_send > 0.05:
            next_send = time.perf_counter() + PKT_INTERVAL_SEC

        if now - last_report >= 4.0:
            elapsed = now - start_time
            window_dt = now - last_report
            pps = sent_pkts_window / window_dt
            bps = (sent_pkts_window * AUDIO_BYTES_PER_PACKET) / window_dt
            print(f"[HOST] sent {pps:.1f} pkt/s | {bps:.0f} B/s | total_seq={seq} | elapsed={elapsed:.1f}s")
            sent_pkts_window = 0
            last_report = now

except KeyboardInterrupt:
    print("\nStopped.")
finally:
    sock.close()

```

```
UDP 126/s 176457B/s m:0 d:0 g:15993us p:1396-1396 | I2S 176712B/s s:0 z:0 w:11619us r:4280 u:0(0B) h:98504/56048
AVG 27503992B / 191s = 143604B/s
UDP 126/s 176457B/s m:0 d:0 g:13022us p:1396-1396 | I2S 176180B/s s:0 z:0 w:11623us r:5392 u:0(0B) h:98504/56048
AVG 28211764B / 195s = 144278B/s
UDP 126/s 176457B/s m:0 d:0 g:13339us p:1396-1396 | I2S 176757B/s s:0 z:0 w:11614us r:4188 u:0(0B) h:98504/56048
AVG 28919536B / 199s = 144925B/s
UDP 122/s 170889B/s m:15 d:0 g:154131us p:1396-1396 | I2S 174203B/s s:0 z:0 w:11611us r:5228 u:7(14336B) h:98504/56048
AVG 29604972B / 203s = 145436B/s
UDP 126/s 176457B/s m:0 d:0 g:13841us p:1396-1396 | I2S 176666B/s s:0 z:0 w:11620us r:4392 u:0(0B) h:98504/56048
AVG 30312744B / 207s = 146036B/s
UDP 126/s 176457B/s m:0 d:0 g:14926us p:1396-1396 | I2S 176155B/s s:0 z:0 w:11611us r:5604 u:0(0B) h:98504/56048
AVG 31020516B / 211s = 146612B/s
UDP 126/s 176457B/s m:0 d:0 g:14543us p:1396-1396 | I2S 176666B/s s:0 z:0 w:11611us r:4768 u:0(0B) h:98504/56048
AVG 31728288B / 215s = 147168B/s
UDP 126/s 176457B/s m:0 d:0 g:12161us p:1396-1396 | I2S 176155B/s s:0 z:0 w:11612us r:5980 u:0(0B) h:98504/56048
AVG 32436060B / 219s = 147703B/s
UDP 126/s 176457B/s m:0 d:0 g:14144us p:1396-1396 | I2S 176666B/s s:0 z:0 w:11618us r:5144 u:0(0B) h:98504/56048
AVG 33143832B / 223s = 148218B/s
UDP 126/s 176109B/s m:0 d:0 g:13996us p:1396-1396 | I2S 176155B/s s:0 z:0 w:11617us r:4960 u:0(0B) h:96836/56048
AVG 33850208B / 227s = 148710B/s
UDP 119/s 166364B/s m:29 d:0 g:177515us p:1396-1396 | I2S 169643B/s s:0 z:0 w:11611us r:0 u:4(8192B) h:98504/56048
AVG 34517496B / 231s = 149016B/s
UDP 125/s 174717B/s m:5 d:0 g:170694us p:1396-1396 | I2S 175901B/s s:0 z:0 w:11610us r:1396 u:3(6144B) h:98504/56048
AVG 35218288B / 235s = 149453B/s
UDP 126/s 176457B/s m:0 d:0 g:14456us p:1396-1396 | I2S 176457B/s s:0 z:0 w:11611us r:1396 u:0(0B) h:98504/56048
AVG 35926060B / 239s = 149905B/s
---
Sending steady 44.1kHz 16-bit stereo to 192.168.1.57:1234 (~126.4 pkt/s)
[HOST] sent 126.6 pkt/s | 176749 B/s | total_seq=507 | elapsed=4.0s
[HOST] sent 126.4 pkt/s | 176400 B/s | total_seq=1013 | elapsed=8.0s
[HOST] sent 126.4 pkt/s | 176400 B/s | total_seq=1519 | elapsed=12.0s
[HOST] sent 126.4 pkt/s | 176400 B/s | total_seq=2025 | elapsed=16.0s
[HOST] sent 126.4 pkt/s | 176400 B/s | total_seq=2531 | elapsed=20.0s
[HOST] sent 126.4 pkt/s | 176400 B/s | total_seq=3037 | elapsed=24.0s
[HOST] sent 126.4 pkt/s | 176400 B/s | total_seq=3543 | elapsed=28.0s
[HOST] sent 126.4 pkt/s | 176400 B/s | total_seq=4049 | elapsed=32.0s
[HOST] sent 126.4 pkt/s | 176400 B/s | total_seq=4555 | elapsed=36.0s
[HOST] sent 126.4 pkt/s | 176400 B/s | total_seq=5061 | elapsed=40.0s
[HOST] sent 126.4 pkt/s | 176400 B/s | total_seq=5567 | elapsed=44.0s
[HOST] sent 126.4 pkt/s | 176400 B/s | total_seq=6073 | elapsed=48.1s
[HOST] sent 126.4 pkt/s | 176400 B/s | total_seq=6579 | elapsed=52.1s
[HOST] sent 126.4 pkt/s | 176400 B/s | total_seq=7085 | elapsed=56.1s
[HOST] sent 126.4 pkt/s | 176400 B/s | total_seq=7591 | elapsed=60.1s
[HOST] sent 126.4 pkt/s | 176400 B/s | total_seq=8097 | elapsed=64.1s
```
