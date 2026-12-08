# Adaptive ROI Video Streamer

A real-time, low-latency C++20 adaptive video streaming pipeline powered by FFmpeg (`libavcodec`, `libavutil`, `libswscale`, `libavformat`, `libavdevice`), `libx264`, ONNX Runtime (`YOLOv8n`), and POSIX UDP sockets.

The sender runs in-process AI object detection (zero Python IPC), maps detected bounding boxes into per-frame FFmpeg `AV_FRAME_DATA_REGIONS_OF_INTEREST` side data (`libx264` macroblock `quant_offsets`), streams framed H.264 NAL packets over UDP, and adapts target bitrate and background QP dynamically using a closed-loop receiver telemetry channel.

## Architecture

```text
SyntheticFrameGenerator / VideoInputReader (MP4, V4L2 /dev/videoN)
        │  YUV420P AVFrame
        ▼
ObjectDetector (ONNX Runtime C++ / YOLOv8n 640x640, pure C++20 NMS)
        │  Detections
        ▼
RoiProcessor (AV_FRAME_DATA_REGIONS_OF_INTEREST + optional --roi-debug overlay)
        │  index 0: background (+6..+22 QP), index 1..N: foreground (-10 QP)
        ▼
X264Encoder (ultrafast / zerolatency / AQ variance / quant_offsets / live reconfig)
        │  16-byte MediaPacketHeader + Annex-B H.264 NALs (UDP :5000)
        ▼
Receiver (H264Decoder + ReceiverTelemetryTracker)
        │  40-byte TelemetryPacket every 200 ms (UDP :5001)
        ▼
CongestionController ──► live bitrate & background QP adaptation + MetricsLogger (CSV)
```

### Key Engineering Highlights
- **Modern C++20 & Strict RAII:** Custom deleters (`std::unique_ptr`) manage all FFmpeg (`AVFrame`, `AVPacket`, `AVCodecContext`, `AVCodecParserContext`, `SwsContext`, `AVFormatContext`, `AVDictionary`), `x264_t`, and POSIX socket resources.
- **Zero-Latency Encoding:** `ultrafast` preset, `zerolatency` tune, `b_repeat_headers = 1`, `i_bframe = 0`, MTU-friendly `i_slice_max_size`, and `X264_AQ_VARIANCE` for per-macroblock `quant_offsets` with live `x264_encoder_reconfig`.
- **Hardened & Sanitizer-Verified:** Compiled with `-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -fstack-protector-strong -Wl,-z,relro,-z,now -Wl,-z,noexecstack`, FFmpeg `protocol_whitelist=file` sandboxing, strict finite/bounds validation, feedback peer filtering, and verified under AddressSanitizer + UndefinedBehaviorSanitizer.

## Prerequisites

- C++20 compiler (GCC / Clang)
- CMake >= 3.20 and Ninja
- `pkg-config`
- FFmpeg development libraries (`libavcodec`, `libavutil`, `libswscale`, `libavformat`, `libavdevice`)
- `libx264` development library
- ONNX Runtime C++ SDK (Linux x64) placed under `third_party/onnxruntime/` (`include/` and `lib/libonnxruntime.so`)
- Exported YOLOv8n ONNX model (`imgsz=640`, `opset=17`) placed at `models/yolov8n.onnx`

### System Libraries

On Arch Linux / CachyOS:
```bash
sudo pacman -S cmake ninja pkgconf ffmpeg x264
```

On Debian / Ubuntu:
```bash
sudo apt install cmake ninja-build pkg-config libavcodec-dev libavutil-dev libswscale-dev libavformat-dev libavdevice-dev libx264-dev
```

### Local AI Dependencies (Ignored by Git)

1. Place the Linux x64 ONNX Runtime C++ SDK headers in `third_party/onnxruntime/include/` and shared libraries (`libonnxruntime.so` / `libonnxruntime.so.1`) in `third_party/onnxruntime/lib/`.
2. Export `yolov8n.onnx` (input `[1, 3, 640, 640]`, output `[1, 84, 8400]`):
   ```bash
   python3 -m venv /tmp/yolo_export
   /tmp/yolo_export/bin/pip install ultralytics onnx
   /tmp/yolo_export/bin/yolo export model=yolov8n.pt format=onnx imgsz=640 opset=17
   mkdir -p models && mv yolov8n.onnx models/yolov8n.onnx
   rm -rf /tmp/yolo_export yolov8n.pt
   ```

## Build

Standard build:
```bash
cmake -B build -G Ninja
cmake --build build
```

Optimized Release build:
```bash
cmake -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-release
```

ASan + UBSan sanitizer build:
```bash
cmake -B build-san -G Ninja -DENABLE_SANITIZERS=ON
cmake --build build-san
```

Builds two executables:
- `build/sender` (links ONNX Runtime via `$ORIGIN` `RUNPATH`, FFmpeg, `x264`)
- `build/receiver` (lightweight: FFmpeg + POSIX UDP only, no ONNX Runtime dependency)

## Usage

### 1. Closed-Loop Streaming with Telemetry & CSV Metrics

Terminal 1 (receiver):
```bash
./build/receiver --port 5000 --feedback-port 5001 --telemetry-interval-ms 200
```

Terminal 2 (sender with video file or webcam):
```bash
./build/sender --input <path/to/video.mp4> --loop --model models/yolov8n.onnx --roi-debug --csv benchmark.csv
```

Webcam (`/dev/video0`):
```bash
./build/sender --input /dev/video0 --width 640 --height 480 --fps 30 --model models/yolov8n.onnx --roi-debug
```

### 2. Live Visual Preview with `ffplay`

Use `--raw-udp` to stream raw Annex-B H.264 NAL units directly into `ffplay`:
```bash
ffplay -fflags nobuffer -flags low_delay -framedrop -f h264 udp://127.0.0.1:5000
```
```bash
./build/sender --input <path/to/video.mp4> --loop --raw-udp --model models/yolov8n.onnx --roi-debug
```

### 3. `tc netem` Congestion Benchmark

```bash
sudo tc qdisc add dev lo root netem delay 40ms 10ms loss 4%
./build/receiver --port 5000 --feedback-port 5001 --telemetry-interval-ms 200 --idle-timeout-ms 1500 &
sleep 0.2
./build/sender --input <path/to/video.mp4> --loop --frames 300 --model models/yolov8n.onnx --csv netem_benchmark.csv
wait
sudo tc qdisc del dev lo root
```

## CLI Options

### Sender (`./build/sender`)
| Flag | Default | Description |
| --- | --- | --- |
| `--host` | `127.0.0.1` | Destination IPv4 address |
| `--port` | `5000` | Destination media UDP port |
| `--feedback-bind` | `127.0.0.1` | Local bind address for telemetry listener |
| `--feedback-port` | `port + 1` | Local UDP port for receiver telemetry (`0` disables) |
| `--width` | `640` / native | Frame width (even integer) |
| `--height` | `480` / native | Frame height (even integer) |
| `--fps` | `30` / native | Target frame rate (`1..240`) |
| `--bitrate` | `1000` | Base target bitrate in kbps |
| `--min-bitrate` | `max(50, bitrate/4)` | Minimum adaptive bitrate floor in kbps |
| `--min-bg-qp` | `6` | Minimum background QP offset (`0..51`) |
| `--max-bg-qp` | `22` | Maximum background QP offset (`0..51`) |
| `--fg-qp` | `-10` | Foreground ROI QP offset (`-51..0`) |
| `--frames` | `0` | Number of frames to send (`0` = stream until interrupted) |
| `--input` | *(synthetic)* | Local video file path or `/dev/videoN` V4L2 device |
| `--loop` | `false` | Loop local video file input |
| `--model` | `models/yolov8n.onnx` | ONNX model path (`none` disables inference) |
| `--conf` | `0.45` | Detection confidence threshold (`0.01..0.99`) |
| `--roi-debug` | `false` | Draw green ROI boxes on frames and log every frame |
| `--csv` | *(disabled)* | Write per-frame benchmark metrics to a CSV file |
| `--raw-udp` | `false` | Send raw Annex-B NALs without 16-byte media header |
| `-h`, `--help` | - | Print CLI usage |

### Receiver (`./build/receiver`)
| Flag | Default | Description |
| --- | --- | --- |
| `--bind` | `127.0.0.1` | Local IPv4 bind address |
| `--port` | `5000` | Local media UDP port |
| `--feedback-port` | `port + 1` | Telemetry feedback destination UDP port (`0` disables) |
| `--feedback-host` | *(auto)* | Override telemetry destination IP (defaults to media sender IP) |
| `--telemetry-interval-ms` | `200` | Telemetry report interval in milliseconds (`50..5000`) |
| `--max-frames` | `0` | Stop after decoding N frames (`0` = run until interrupted) |
| `--idle-timeout-ms` | `0` | Exit after N ms of inactivity (`0` = wait indefinitely) |
| `-h`, `--help` | - | Print CLI usage |

## CSV Metrics Columns

When `--csv <path>` is enabled, each frame records:
`elapsed_ms,frame_index,fps,inference_latency_ms,encode_latency_ms,target_bitrate_kbps,actual_bitrate_kbps,foreground_qp_offset,background_qp_offset,detections,packet_loss_percent,jitter_ms,rtt_ms,congestion_state`

## Project Layout

```text
.
├── CMakeLists.txt
├── include/
│   ├── congestion_controller.hpp
│   ├── ffmpeg_raii.hpp
│   ├── frame_generator.hpp
│   ├── h264_decoder.hpp
│   ├── metrics_logger.hpp
│   ├── object_detector.hpp
│   ├── roi_processor.hpp
│   ├── telemetry_protocol.hpp
│   ├── udp_socket.hpp
│   ├── video_input.hpp
│   └── x264_encoder.hpp
├── src/
│   ├── congestion_controller.cpp
│   ├── frame_generator.cpp
│   ├── h264_decoder.cpp
│   ├── metrics_logger.cpp
│   ├── object_detector.cpp
│   ├── receiver_main.cpp
│   ├── roi_processor.cpp
│   ├── sender_main.cpp
│   ├── telemetry_protocol.cpp
│   ├── udp_socket.cpp
│   ├── video_input.cpp
│   └── x264_encoder.cpp
├── models/
├── scripts/
└── third_party/
```
