# Đặc tả Kỹ thuật: Tối ưu hóa bằng Rust & Kiến trúc Giao tiếp cho Robot AI "Tèo"

> **Mục đích tài liệu:** Dùng làm đặc tả đầu vào (Specification) theo chuẩn SDD (`ANTIGRAVITY.md`) để giao cho Coding Agent triển khai các thành phần tối ưu bằng Rust, đồng bộ hoàn toàn với hệ thống Python hiện có (`teo_sim_AI/`) và phần cứng `ESP32-S3 N16R8` + `ESP32-CAM OV3660`.

---

## 1. Phạm vi & Nguyên tắc Tối ưu bằng Rust

Hệ thống giữ nguyên **Python** cho tầng trí tuệ (`brain.py`, 12–14 Tool Schemas, `teo_sim_runner.py`, `build_teo_cad.py`) và bổ sung **Rust** vào 3 nút thắt thời gian thực / tài nguyên nền trên laptop **HP Victus 15**:

1. **Module 1 — `teo-hw-gateway` (Rust Sidecar Binary - Ưu tiên 1):** Cầu nối mạng LAN 2 chiều (UDP HMAC-SHA256) với `ESP32-S3` & `teo_sim_runner.py`, đọc & giải mã luồng MJPEG từ `ESP32-CAM`, chạy vòng lặp điều khiển Kiwi Drive (Visual Servoing) và bộ bảo vệ an toàn (Dead-man's Switch + Cliff Reflex).
2. **Module 2 — `teo-audio-daemon` (Rust Daemon - Ưu tiên 2):** Thay thế vòng lặp nền `audio_io.py` (Auto-VAD, `barge-in` cắt âm WASAPI, Auto-Ducking thay `pycaw`, phím tắt toàn cục `Alt + Space`) để giữ laptop nhàn rỗi ở mức 8–12W.
3. **Module 3 — `teo_fast_core` (PyO3 Extension - Ưu tiên 3):** Thư viện Rust biên dịch thành module Python (`maturin`) tăng tốc tìm kiếm RAG cục bộ (`BM25` + Cosine SIMD) và phân tích log `logs/agent_traces.jsonl`.

---

## 2. Ước lượng Chỉ số Thay đổi (Trước vs. Sau khi dùng Rust trên Laptop)

> *Lưu ý: Các con số dưới đây là ước lượng kỹ thuật dựa trên benchmark chuẩn của Python `asyncio`/OpenCV/`pycaw` so với Rust `tokio`/`zune-jpeg`/WASAPI trên phần cứng tương đương HP Victus 15.*

| Hạng mục đo lường | Stack Python hiện tại | Sau khi tối ưu bằng Rust | Mức cải thiện ước lượng |
| :--- | :--- | :--- | :--- |
| **Độ trễ xác thực HMAC + phản xạ `cliff_alert`** | $5\text{ – }25\text{ ms}$ (có gai trễ do GIL/GC) | **$< 0.5\text{ ms}$** (ổn định tuyệt đối) | Nhanh hơn **10x – 50x**, triệt tiêu jitter |
| **Giải mã 1 khung hình MJPEG (QVGA/VGA)** | $4\text{ – }10\text{ ms}$ (PIL/OpenCV + copy RAM) | **$0.5\text{ – }1.5\text{ ms}$** (`zune-jpeg`) | Nhanh hơn **5x – 8x**, không nghẽn GIL |
| **Nhịp vòng lặp điều khiển Kiwi Drive** | $10\text{ – }15\text{ Hz}$ (dễ khựng khi LLM stream) | **$20\text{ – }50\text{ Hz}$** (đều đặn) | Mượt hơn rõ rệt, không kích nhầm watchdog |
| **Độ trễ ngắt lời (`barge-in` cắt loa)** | $80\text{ – }250\text{ ms}$ (`pygame`/`mpv` IPC) | **$5\text{ – }15\text{ ms}$** (WASAPI trực tiếp) | Nhanh hơn **10x – 15x** |
| **CPU & RAM chạy nền (Chế độ chờ - Idle)** | $3\%\text{ – }7\%$ CPU, $180\text{ – }300\text{ MB}$ RAM | **$0.2\%\text{ – }0.8\%$ CPU**, **$15\text{ – }30\text{ MB}$ RAM** | Giảm **~85% tải nền**, giữ quạt ở chế độ `Quiet` |
| **Độ ổn định Auto-Ducking chạy nhiều ngày** | Dễ rò rỉ COM handle (`pycaw`) | Gọi thẳng `windows-rs` Core Audio | Triệt tiêu lỗi treo âm thanh sau nhiều giờ |
| **Truy vấn RAG cục bộ (1.000 đoạn) & Parse Trace** | $50\text{ – }200\text{ ms}$ | **$1\text{ – }5\text{ ms}$** (`tantivy` + `serde_json`) | Nhanh hơn **20x – 40x** trên CPU |

---

## 3. Kiến trúc Giao tiếp Chi tiết (`teo-hw-gateway`)

### 3.1. Sơ đồ Luồng Dữ liệu

```text
                       [HP Victus 15 - Localhost]
 ┌─────────────────────────────────────────────────────────────────────────┐
 │  [Python: main.py / brain.py / tools/]                                  │
 │   - LLM DeepSeek Streaming, 14 Tools, Piper TTS, SQLite Memory          │
 │   - Chỉ gửi lệnh cấp cao (goal / bundle) & nhận sự kiện đã chuẩn hóa    │
 └───────────────────────────────▲─────────────────────────────────────────┘
                                 │ Local WebSocket (ws://127.0.0.1:8765)
                                 │ JSON-RPC (không cần HMAC vì chỉ bind 127.0.0.1)
 ┌───────────────────────────────▼─────────────────────────────────────────┐
 │  [Rust Sidecar: teo-hw-gateway (tokio async runtime)]                   │
 │   ├─ Task 1: UDP Socket Server/Client (HMAC-SHA256 + Nonce Window)      │
 │   ├─ Task 2: MJPEG Stream Client + zune-jpeg Decoder (On-Demand)        │
 │   ├─ Task 3: Visual Servoing Loop (P-Controller Kiwi Drive + Smoothing) │
 │   └─ Task 4: Safety Watchdog (Dead-man's Switch 400ms + Cliff Override) │
 └──────────▲─────────────────────────▲─────────────────────────▲──────────┘
            │ UDP :5555 (Local)       │ UDP :5555 (Wi-Fi LAN)   │ HTTP :81/stream
            │                         │ (Ký HMAC-SHA256)        │ HTTP :80/capture
 ┌──────────▼──────────┐   ┌──────────▼──────────┐   ┌──────────▼──────────┐
 │ teo_sim_runner.py   │   │ ESP32-S3 N16R8      │   │ ESP32-CAM OV3660    │
 │ (MuJoCo 3D Sim)     │   │ (PCA9685, 5 Servo,  │   │ (WIFI_STA IP tĩnh,  │
 │                     │   │  TTP223, IR, LD2410)│   │  QVGA/VGA On-Demand)│
 └─────────────────────┘   └─────────────────────┘   └─────────────────────┘
```

### 3.2. Giao thức Nội bộ: Python $\leftrightarrow$ Rust Gateway (`ws://127.0.0.1:8765`)

Mọi gói tin đều là JSON một dòng (UTF-8), có trường `type` và `ts_ms`.

#### A. Lệnh từ Python gửi xuống Rust Gateway (`Python -> Rust`)
1. **Điều khiển vận tốc trực tiếp (Kiwi Drive):**
   ```json
   {
     "type": "cmd_vel",
     "vx": 0.0,
     "vy": 0.25,
     "omega": -0.1,
     "duration_ms": 500,
     "target": "esp32"
   }
   ```
   *(Giá trị `target`: `"esp32"` | `"sim"` | `"both"`)*
2. **Chạy gói cử chỉ (`Motion Bundle`):**
   ```json
   {
     "type": "motion_bundle",
     "name": "wave_greeting",
     "target": "both"
   }
   ```
3. **Bắt đầu / Dừng điều hướng bằng thị giác (`Visual Servoing`):**
   ```json
   {
     "type": "visual_nav_start",
     "mode": "track_bbox",
     "target_norm_xy": [0.52, 0.48],
     "bbox_norm": [0.40, 0.30, 0.64, 0.66],
     "stop_y_bottom": 0.85,
     "timeout_ms": 15000
   }
   ```
   ```json
   {
     "type": "visual_nav_stop",
     "reason": "user_barge_in"
   }
   ```
4. **Chụp ảnh tĩnh mới nhất cho tool `nhin_qua_camera_teo`:**
   ```json
   {
     "type": "capture_frame",
     "req_id": "cap_001",
     "res": "vga"
   }
   ```

#### B. Sự kiện từ Rust Gateway đẩy lên Python (`Rust -> Python`)
1. **Sự kiện phần cứng thời gian thực (Gói 2):**
   ```json
   { "type": "hw_event", "event": "touch_confirm", "source": "esp32", "ts_ms": 1730000123 }
   { "type": "hw_event", "event": "cliff_alert", "sensor_mask": 2, "source": "esp32", "ts_ms": 1730000124 }
   { "type": "hw_event", "event": "presence_changed", "present": true, "distance_cm": 65 }
   ```
2. **Trạng thái điều hướng:**
   ```json
   { "type": "nav_status", "state": "arrived", "reason": "target_reached", "elapsed_ms": 4200 }
   ```
   *(Các trạng thái `state`: `"searching"` | `"tracking"` | `"arrived"` | `"aborted_cliff"` | `"aborted_timeout"`)*

### 3.3. Giao thức Mạng LAN: Rust Gateway $\leftrightarrow$ `ESP32-S3` (UDP + HMAC-SHA256)

* **Định dạng gói tin UDP:**
  ```json
  {
    "seq": 1042,
    "nonce": "a9f3c21b",
    "payload": { "cmd": "vel", "vx": 0.0, "vy": 0.2, "w": 0.0, "ttl_ms": 400 },
    "sig": "<hex_hmac_sha256(TEO_SHARED_SECRET, seq + nonce + raw_payload)>"
  }
  ```
* **Quy tắc bảo mật & an toàn bắt buộc:**
  1. **Chống Replay Attack:** Rust Gateway và ESP32-S3 lưu cửa sổ trượt 32 `nonce`/`seq` gần nhất; gói trùng hoặc `seq` cũ hơn cửa sổ bị loại bỏ ngay.
  2. **Dead-man's Switch ($400\text{ ms}$):** Khi đang chạy `visual_nav` hoặc `cmd_vel`, Rust Gateway bắn gói tin ở tần số $20\text{ Hz}$ (mỗi $50\text{ ms}$) kèm `ttl_ms = 400`. Nếu mất mạng quá $400\text{ ms}$, ESP32-S3 tự phanh về $0$.
  3. **Cliff Override:** Ngay khi nhận `cliff_alert`, Rust Gateway lập tức chuyển trạng thái sang `aborted_cliff`, gửi lệnh `vel(0, 0, 0)` liên tục 3 lần và chặn mọi lệnh tiến trong $1.5\text{ s}$.
  4. **Bộ lọc làm mượt ($\alpha = 0.15$):** Áp dụng công thức $\theta_{\text{target}}(t) = (1 - \alpha)\theta_{\text{curr}} + \alpha\theta_{\text{cmd}}$ trước khi xuất xung để tránh giật nảy thân robot.

---

## 4. Đặc tả Triển khai cho Coding Agent

### 4.1. Cấu trúc thư mục đề xuất trong repo `teo_sim_AI/`

```text
teo_sim_AI/
├── rust_core/
│   ├── Cargo.toml                 # Workspace chứa 3 crates
│   ├── teo-hw-gateway/            # Binary sidecar (Ưu tiên 1)
│   │   ├── src/main.rs
│   │   ├── src/auth.rs            # HMAC-SHA256 + Nonce sliding window
│   │   ├── src/udp_bridge.rs      # Giao tiếp ESP32-S3 & MuJoCo UDP :5555
│   │   ├── src/cam_client.rs      # HTTP MJPEG reader + zune-jpeg
│   │   ├── src/visual_nav.rs      # P-Controller Kiwi Drive + Safety Watchdog
│   │   └── src/ws_server.rs       # Local WebSocket :8765 cho Python
│   ├── teo-audio-daemon/          # Binary daemon (Ưu tiên 2 - Windows WASAPI)
│   └── teo-fast-core/             # PyO3 cdylib (Ưu tiên 3 - tantivy RAG & Trace)
└── ... (giữ nguyên các file Python hiện tại)
```

### 4.2. Crates chuẩn khuyên dùng (`Cargo.toml`)
* **Async & Network:** `tokio` (`full`), `tokio-tungstenite`, `reqwest` (stream), `serde`, `serde_json`.
* **Security:** `hmac`, `sha2`, `hex`.
* **Image/Vision:** `zune-jpeg` (giải mã JPEG thuần Rust siêu nhanh).
* **Audio/Windows (Phase 2):** `cpal`, `windows` (WASAPI `IAudioSessionControl2` cho Auto-Ducking), `global-hotkey`.
* **Python Binding (Phase 3):** `pyo3`, `tantivy`.

---

## 5. Phân tích Định lượng: Nếu bỏ `xiaozhi-esp32` (C++) chuyển sang Rust trên `ESP32-S3`?

Đây là câu hỏi đánh đổi giữa **hiệu năng kỹ thuật** và **chi phí thời gian phát triển**. Dưới đây là bảng so sánh ước lượng khi chạy cùng một bộ phần cứng (`ESP32-S3 N16R8`, `INMP441`, `MAX98357A`, `ST7789`, `PCA9685`, `TTP223`, `LD2410C`, `3x IR`, Wake Word `"Ê Tèo"`):

### 5.1. Bảng ước lượng so sánh `xiaozhi-esp32` (C++ ESP-IDF) vs. Rust (`esp-hal` / `embassy` `no_std`)

| Tiêu chí | Giữ `xiaozhi-esp32` (C++ ESP-IDF) | Bỏ `xiaozhi`, viết lại bằng Rust (`esp-hal` + `embassy`) | Đánh giá thực tế |
| :--- | :--- | :--- | :--- |
| **Thời gian khởi động (Cold Boot $\rightarrow$ Wi-Fi)** | $1.5\text{ – }2.5\text{ s}$ | **$0.6\text{ – }1.2\text{ s}$** | Rust nhanh hơn ~50% |
| **SRAM trống (Internal RAM)** | Nặng hơn do FreeRTOS tasks & stack tĩnh (~$150\text{ – }220\text{ KB}$ đã dùng) | **Tiết kiệm hơn ~30% – 45% RAM** nhờ `embassy` stackless async | Rust thắng rõ về RAM |
| **Độ trễ phanh chống rơi IR (`cliff_alert`)** | $1\text{ – }3\text{ ms}$ (FreeRTOS task/ISR) | **$0.1\text{ – }0.5\text{ ms}$** (Hardware interrupt + async) | Cả hai đều dư sức phanh kịp trên bàn |
| **Độ trễ Audio I2S + WebSocket Streaming** | $15\text{ – }25\text{ ms}$ | **$10\text{ – }18\text{ ms}$** | Khác biệt ~5–7 ms (tai người không nhận ra) |
| **Độ mượt màn hình LCD `ST7789` (DMA)** | 30–60 FPS | 30–60 FPS | Ngang nhau (nghẽn ở SPI clock) |
| **Tích hợp Wake Word `"Ê Tèo"` (Edge Impulse)** | **Cắm là chạy** (xuất thẳng thư viện C++) | **Rất khó** (phải tự viết C-wrapper + FFI `bindgen` + link C++ runtime trong `no_std`) | Rào cản kỹ thuật lớn nhất |
| **Thời gian phát triển & debug ước lượng** | **1 – 2 tuần** (tận dụng sẵn nền `xiaozhi`) | **5 – 8 tuần** (tự viết lại I2S audio, Opus/PCM stream, LCD mắt, Wi-Fi, FFI) | Tốn công gấp **3x – 4x** |

### 5.2. Kết luận & Khuyến nghị cho dự án Tèo
* **Có tốt hơn nhiều không?** Về mặt cảm nhận sử dụng thực tế (tốc độ Tèo trả lời, độ mượt chuyển động bánh Omni, độ nét màn hình), **sự khác biệt chỉ khoảng 5% – 10%** (vì nút thắt chính nằm ở mạng API DeepSeek ~1.000 ms và tốc độ cơ khí của servo `MG90S`, không phải CPU 240MHz của `ESP32-S3`).
* **Điểm Rust thực sự vượt trội trên ESP32-S3** là **tính an toàn bộ nhớ tuyệt đối** (không bị crash/panic ngẫu nhiên vì tràn stack hay null pointer khi chạy nhiều ngày) và **tiết kiệm RAM**.
* **Lộ trình tối ưu nhất:**
  1. **Giai đoạn hiện tại:** Giữ **C++ ESP-IDF** (tinh gọn từ `xiaozhi-esp32`) trên `ESP32-S3` để ghép nhanh Edge Impulse `"Ê Tèo"` và tập trung viết **Rust ở phía Laptop (`teo-hw-gateway`)** — nơi Rust mang lại hiệu quả thực tế cao nhất (giảm tải CPU nền 85%, giải mã camera nhanh hơn 5–8x, phản xạ < 1 ms).
  2. **Giai đoạn nâng cao (nếu muốn học/làm chuẩn công nghiệp):** Chỉ chuyển `ESP32-S3` sang Rust (`esp-hal` + `embassy`) khi bạn muốn **bỏ Wake Word chạy trên ESP32-S3** (đẩy Wake Word/VAD về `teo-audio-daemon` trên laptop qua luồng PCM liên tục) — lúc đó bỏ được hoàn toàn gánh nặng FFI với C++ của Edge Impulse.

---

## 6. Tiêu chí Nghiệm thu cho Coding Agent (Acceptance Criteria)

Khi triển khai `teo-hw-gateway`, agent cần đảm bảo vượt qua các bài kiểm thử sau trước khi bàn giao:
1. **Auth & Replay Test:** Gửi gói UDP sai chữ ký HMAC hoặc trùng `nonce` phải bị từ chối 100% và ghi log cảnh báo.
2. **Watchdog Test:** Ngắt kết nối WebSocket từ Python khi robot đang có lệnh `vy > 0` $\rightarrow$ Gateway phải tự động gửi lệnh `vel(0, 0, 0)` xuống `teo_sim_runner.py` trong vòng $\le 400\text{ ms}$.
3. **Cliff Override Test:** Giả lập gói `cliff_alert` từ `teo_sim_runner.py` $\rightarrow$ Gateway phải cắt lệnh di chuyển trong $< 5\text{ ms}$ và đẩy sự kiện `aborted_cliff` lên Python.
4. **Camera Decode Benchmark:** Đọc luồng MJPEG giả lập (640×480) ở 15 FPS với mức chiếm CPU $< 3\%$ trên laptop.
5. **Backward Compatibility:** Chạy toàn bộ 24/24 unit & integration tests hiện có (`test_tools.py`, `test_sim_integration.py`) phải pass 100%.