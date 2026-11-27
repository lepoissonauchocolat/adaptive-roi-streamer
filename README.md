# Adaptive ROI Video Streamer

A low-latency C++20 video streaming pipeline built with FFmpeg (`libavcodec`, `libavutil`, `libswscale`), `libx264`, and POSIX UDP sockets. Designed to evolve toward AI-driven Region-of-Interest (ROI) adaptive quantization and closed-loop congestion control.

## Roadmap

- **v0.1 (Current):** Synthetic moving YUV420P frame generator -> zero-latency `libx264` encoder -> UDP Annex-B NAL sender & `libavcodec` H.264 receiver.
- **v0.2 (Planned):** ONNX Runtime C++ inference (YOLOv8n) with dynamic `libx264` `quant_offsets` QP map generation for ROI-aware encoding.
- **v0.3 (Planned):** Lightweight RTCP-like receiver feedback (RTT, packet loss %) driving a closed-loop congestion controller to dynamically adjust background QP.

## Architecture (v0.1)

```text
SyntheticFrameGenerator (YUV420P AVFrame)
        │
        ▼
X264Encoder (ultrafast / zerolatency / Annex-B / slice-max-size)
        │  H.264 NAL packets
        ▼
UdpSocket (127.0.0.1:5000)
        │
        ▼
H264Decoder (av_parser_parse2 + libavcodec low-delay)
```

### Key Design Choices
- **Modern C++20 & Strict RAII:** Custom deleters (`std::unique_ptr`) manage all FFmpeg (`AVFrame`, `AVPacket`, `AVCodecContext`, `AVCodecParserContext`, `SwsContext`), `x264_t`, and POSIX socket resources.
- **Zero-Latency Encoding:** Configured with `ultrafast` preset, `zerolatency` tune, `b_repeat_headers = 1`, `i_bframe = 0`, single-threaded slice splitting (`i_slice_max_size`) for MTU-friendly UDP NAL packets with zero frame-buffering delay.
- **Minimal Dependencies:** Uses system `pkg-config` for FFmpeg and `x264`.

## Prerequisites

- C++20 compiler (GCC / Clang)
- CMake >= 3.20 and Ninja
- `pkg-config`
- FFmpeg development libraries (`libavcodec`, `libavutil`, `libswscale`)
- `libx264` development library

On Arch Linux:
```bash
sudo pacman -S cmake ninja pkgconf ffmpeg x264
```

On Debian / Ubuntu:
```bash
sudo apt install cmake ninja-build pkg-config libavcodec-dev libavutil-dev libswscale-dev libx264-dev
```

## Build

```bash
cmake -B build -G Ninja
cmake --build build
```

This builds two executables inside `build/`:
- `build/sender`
- `build/receiver`

## Usage

Start the receiver in one terminal:
```bash
./build/receiver --port 5000
```

Start the sender in another terminal:
```bash
./build/sender --host 127.0.0.1 --port 5000 --width 640 --height 480 --fps 30 --bitrate 1000
```

### CLI Options

**Sender (`./build/sender`)**
| Flag | Default | Description |
| --- | --- | --- |
| `--host` | `127.0.0.1` | Destination IPv4 address |
| `--port` | `5000` | Destination UDP port |
| `--width` | `640` | Frame width (even integer) |
| `--height` | `480` | Frame height (even integer) |
| `--fps` | `30` | Target frame rate |
| `--bitrate` | `1000` | Target bitrate in kbps |
| `--frames` | `0` | Number of frames to send (`0` = stream until interrupted) |

**Receiver (`./build/receiver`)**
| Flag | Default | Description |
| --- | --- | --- |
| `--bind` | `127.0.0.1` | Local IPv4 bind address |
| `--port` | `5000` | Local UDP port to listen on |
| `--max-frames` | `0` | Stop after decoding N frames (`0` = run until interrupted) |
| `--idle-timeout-ms` | `0` | Exit after N ms of inactivity (`0` = wait indefinitely) |

## Quick Smoke Test

```bash
./build/receiver --port 5000 --idle-timeout-ms 1000 &
sleep 0.2
./build/sender --host 127.0.0.1 --port 5000 --frames 60 --fps 30
wait
```

## Project Layout

```text
.
├── CMakeLists.txt
├── include/
│   ├── ffmpeg_raii.hpp
│   ├── frame_generator.hpp
│   ├── h264_decoder.hpp
│   ├── udp_socket.hpp
│   └── x264_encoder.hpp
├── src/
│   ├── frame_generator.cpp
│   ├── h264_decoder.cpp
│   ├── receiver_main.cpp
│   ├── sender_main.cpp
│   ├── udp_socket.cpp
│   └── x264_encoder.cpp
├── scripts/
└── third_party/
```
