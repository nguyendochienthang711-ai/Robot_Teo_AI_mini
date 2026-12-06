use base64::engine::general_purpose::STANDARD as B64;
use base64::Engine;
use futures_util::StreamExt;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};
use zune_jpeg::JpegDecoder;

#[derive(Debug, Clone)]
pub struct DecodedFrame {
    pub width: u16,
    pub height: u16,
    pub rgb: Vec<u8>,
    pub jpeg_bytes: Vec<u8>,
    pub decode_us: u64,
}

#[derive(Debug, Default, Clone)]
pub struct CamStats {
    pub frames_decoded: u64,
    pub total_decode_us: u64,
    pub last_width: u16,
    pub last_height: u16,
}

/// Decode a single JPEG frame into RGB888 using `zune-jpeg` and return timing in microseconds.
pub fn decode_jpeg_rgb(jpeg_bytes: &[u8]) -> Result<DecodedFrame, String> {
    let t0 = Instant::now();
    let mut decoder = JpegDecoder::new(jpeg_bytes);
    let rgb = decoder
        .decode()
        .map_err(|e| format!("zune-jpeg decode failed: {e:?}"))?;
    let info = decoder
        .info()
        .ok_or_else(|| "missing JPEG image info".to_string())?;
    let decode_us = t0.elapsed().as_micros() as u64;

    Ok(DecodedFrame {
        width: info.width,
        height: info.height,
        rgb,
        jpeg_bytes: jpeg_bytes.to_vec(),
        decode_us,
    })
}

/// Find the next complete JPEG slice (`0xFF 0xD8` .. `0xFF 0xD9`) in a multipart MJPEG buffer.
pub fn extract_next_jpeg(buf: &mut Vec<u8>) -> Option<Vec<u8>> {
    let start = buf.windows(2).position(|w| w == [0xFF, 0xD8])?;
    if start > 0 {
        buf.drain(..start);
    }

    // Prefer EOI marker `FF D9`; note JPEG entropy stream uses byte stuffing (`FF 00`) so `FF D9` is reliable for EOI.
    let end_rel = buf[2..].windows(2).position(|w| w == [0xFF, 0xD9])?;
    let end = 2 + end_rel + 2;
    let frame = buf[..end].to_vec();
    buf.drain(..end);
    Some(frame)
}

/// On-demand ESP32-CAM HTTP client (`:80/capture` and `:81/stream`).
pub struct CamClient {
    http: reqwest::Client,
    capture_url: String,
    stream_url: String,
    latest_jpeg: Arc<Mutex<Option<Vec<u8>>>>,
    stats: Arc<Mutex<CamStats>>,
}

impl CamClient {
    pub fn new(capture_url: impl Into<String>, stream_url: impl Into<String>) -> Self {
        let http = reqwest::Client::builder()
            .connect_timeout(Duration::from_secs(2))
            .build()
            .unwrap_or_else(|_| reqwest::Client::new());
        Self {
            http,
            capture_url: capture_url.into(),
            stream_url: stream_url.into(),
            latest_jpeg: Arc::new(Mutex::new(None)),
            stats: Arc::new(Mutex::new(CamStats::default())),
        }
    }

    pub fn from_env() -> Self {
        let base_ip = std::env::var("TEO_CAM_HOST").unwrap_or_else(|_| "192.168.4.1".to_string());
        let capture_url = std::env::var("TEO_CAM_CAPTURE_URL")
            .unwrap_or_else(|_| format!("http://{base_ip}:80/capture"));
        let stream_url = std::env::var("TEO_CAM_STREAM_URL")
            .unwrap_or_else(|_| format!("http://{base_ip}:81/stream"));
        Self::new(capture_url, stream_url)
    }

    pub fn stats(&self) -> CamStats {
        self.stats.lock().map(|g| g.clone()).unwrap_or_default()
    }

    /// Capture one still JPEG frame on demand (`:80/capture`) or fallback to the latest stream frame,
    /// verify & measure via `zune-jpeg`, and return `(width, height, base64_jpeg, decode_us)`.
    pub async fn capture_frame_b64(&self, res: &str) -> Result<(u16, u16, String, u64), String> {
        let url = if self.capture_url.contains('?') {
            format!("{}&res={res}", self.capture_url)
        } else {
            format!("{}?res={res}", self.capture_url)
        };

        let jpeg_bytes = match self
            .http
            .get(&url)
            .timeout(Duration::from_secs(3))
            .send()
            .await
        {
            Ok(resp) if resp.status().is_success() => resp
                .bytes()
                .await
                .map_err(|e| format!("capture body error: {e}"))?
                .to_vec(),
            Ok(resp) => {
                if let Some(cached) = self.latest_jpeg.lock().ok().and_then(|g| g.clone()) {
                    cached
                } else {
                    return Err(format!("camera capture HTTP {}", resp.status()));
                }
            }
            Err(err) => {
                if let Some(cached) = self.latest_jpeg.lock().ok().and_then(|g| g.clone()) {
                    cached
                } else {
                    return Err(format!("camera unreachable: {err}"));
                }
            }
        };

        let decoded = decode_jpeg_rgb(&jpeg_bytes)?;
        if let Ok(mut guard) = self.latest_jpeg.lock() {
            *guard = Some(jpeg_bytes.clone());
        }
        if let Ok(mut st) = self.stats.lock() {
            st.frames_decoded += 1;
            st.total_decode_us += decoded.decode_us;
            st.last_width = decoded.width;
            st.last_height = decoded.height;
        }
        Ok((
            decoded.width,
            decoded.height,
            B64.encode(&jpeg_bytes),
            decoded.decode_us,
        ))
    }

    /// Read and decode an HTTP MJPEG multipart stream until `max_frames` frames (or `max_duration`)
    /// have been decoded, calling `on_frame` on each frame. Useful for both on-demand visual servoing
    /// and release-mode streaming benchmarks.
    pub async fn consume_mjpeg_stream<F>(
        &self,
        max_frames: Option<u64>,
        max_duration: Option<Duration>,
        mut on_frame: F,
    ) -> Result<CamStats, String>
    where
        F: FnMut(&DecodedFrame),
    {
        let resp = self
            .http
            .get(&self.stream_url)
            .send()
            .await
            .map_err(|e| format!("MJPEG stream connect failed: {e}"))?;

        if !resp.status().is_success() {
            return Err(format!("MJPEG stream HTTP {}", resp.status()));
        }

        let mut stream = resp.bytes_stream();
        let mut buf: Vec<u8> = Vec::with_capacity(64 * 1024);
        let started = Instant::now();
        let mut count = 0u64;
        let mut total_us = 0u64;
        let mut last_w = 0u16;
        let mut last_h = 0u16;

        while let Some(chunk_res) = stream.next().await {
            if max_duration.is_some_and(|d| started.elapsed() >= d) {
                break;
            }
            let chunk = chunk_res.map_err(|e| format!("MJPEG stream read error: {e}"))?;
            buf.extend_from_slice(&chunk);

            // Prevent unbounded memory growth if stream contains noise without SOI/EOI markers.
            if buf.len() > 2 * 1024 * 1024 {
                buf.drain(..buf.len() - 512 * 1024);
            }

            while let Some(jpeg) = extract_next_jpeg(&mut buf) {
                let frame = decode_jpeg_rgb(&jpeg)?;
                count += 1;
                total_us += frame.decode_us;
                last_w = frame.width;
                last_h = frame.height;
                if let Ok(mut guard) = self.latest_jpeg.lock() {
                    *guard = Some(jpeg);
                }
                if let Ok(mut st) = self.stats.lock() {
                    st.frames_decoded += 1;
                    st.total_decode_us += frame.decode_us;
                    st.last_width = frame.width;
                    st.last_height = frame.height;
                }
                on_frame(&frame);
                if max_frames.is_some_and(|m| count >= m) {
                    return Ok(CamStats {
                        frames_decoded: count,
                        total_decode_us: total_us,
                        last_width: last_w,
                        last_height: last_h,
                    });
                }
            }
        }

        Ok(CamStats {
            frames_decoded: count,
            total_decode_us: total_us,
            last_width: last_w,
            last_height: last_h,
        })
    }
}
