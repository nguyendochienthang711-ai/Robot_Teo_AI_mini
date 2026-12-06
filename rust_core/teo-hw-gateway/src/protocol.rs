use serde::{Deserialize, Serialize};
use std::time::{SystemTime, UNIX_EPOCH};

/// Target destination for outgoing hardware commands.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum Target {
    #[default]
    Sim,
    Esp32,
    Both,
}

/// Incoming JSON-RPC commands sent from Python (`127.0.0.1:8765`).
#[derive(Debug, Clone, Deserialize)]
#[serde(tag = "type", rename_all = "snake_case")]
pub enum ClientCommand {
    CmdVel {
        #[serde(default)]
        vx: f64,
        #[serde(default)]
        vy: f64,
        #[serde(default)]
        omega: f64,
        #[serde(default = "default_vel_duration_ms")]
        duration_ms: u64,
        #[serde(default)]
        target: Target,
    },
    MotionBundle {
        name: String,
        #[serde(default = "default_bundle_duration")]
        duration: f64,
        #[serde(default = "default_bpm")]
        bpm: u16,
        #[serde(default)]
        target: Target,
        #[serde(default)]
        req_id: Option<String>,
    },
    VisualNavStart {
        #[serde(default = "default_nav_mode")]
        mode: String,
        #[serde(default = "default_target_xy")]
        target_norm_xy: [f64; 2],
        #[serde(default)]
        bbox_norm: Option<[f64; 4]>,
        #[serde(default = "default_stop_y_bottom")]
        stop_y_bottom: f64,
        #[serde(default = "default_nav_timeout_ms")]
        timeout_ms: u64,
        #[serde(default)]
        target: Target,
    },
    VisualNavStop {
        #[serde(default = "default_stop_reason")]
        reason: String,
    },
    CaptureFrame {
        #[serde(default = "default_req_id")]
        req_id: String,
        #[serde(default = "default_res")]
        res: String,
    },
    StateSync {
        state: String,
        #[serde(default)]
        eye_mood: Option<String>,
        #[serde(default)]
        eye_rgba: Option<[f64; 4]>,
        #[serde(default)]
        arm_pose: Option<[f64; 2]>,
        #[serde(default)]
        wheel_locked: bool,
        #[serde(default)]
        target: Target,
    },
}

fn default_vel_duration_ms() -> u64 {
    400
}
fn default_bundle_duration() -> f64 {
    3.0
}
fn default_bpm() -> u16 {
    120
}
fn default_nav_mode() -> String {
    "track_bbox".to_string()
}
fn default_target_xy() -> [f64; 2] {
    [0.5, 0.5]
}
fn default_stop_y_bottom() -> f64 {
    0.85
}
fn default_nav_timeout_ms() -> u64 {
    15_000
}
fn default_stop_reason() -> String {
    "user_stop".to_string()
}
fn default_req_id() -> String {
    "cap_001".to_string()
}
fn default_res() -> String {
    "vga".to_string()
}

/// Outgoing JSON-RPC events pushed from Rust Gateway to Python.
#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(tag = "type", rename_all = "snake_case")]
pub enum ServerEvent {
    HwEvent {
        event: String,
        source: String,
        #[serde(skip_serializing_if = "Option::is_none")]
        sensor_mask: Option<u8>,
        #[serde(skip_serializing_if = "Option::is_none")]
        present: Option<bool>,
        #[serde(skip_serializing_if = "Option::is_none")]
        distance_cm: Option<u16>,
        ts_ms: u64,
    },
    NavStatus {
        state: String,
        reason: String,
        elapsed_ms: u64,
        ts_ms: u64,
    },
    CaptureResult {
        req_id: String,
        ok: bool,
        #[serde(skip_serializing_if = "Option::is_none")]
        width: Option<u16>,
        #[serde(skip_serializing_if = "Option::is_none")]
        height: Option<u16>,
        #[serde(skip_serializing_if = "Option::is_none")]
        jpeg_b64: Option<String>,
        #[serde(skip_serializing_if = "Option::is_none")]
        decode_us: Option<u64>,
        #[serde(skip_serializing_if = "Option::is_none")]
        error: Option<String>,
        ts_ms: u64,
    },
    Ack {
        #[serde(skip_serializing_if = "Option::is_none")]
        req_id: Option<String>,
        ok: bool,
        detail: String,
        ts_ms: u64,
    },
    Error {
        error: String,
        ts_ms: u64,
    },
}

/// Return current Unix epoch milliseconds.
pub fn now_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0)
}

/// Return current Unix epoch seconds rounded to 3 decimal places (matches Python `round(time.time(), 3)`).
pub fn now_sec_rounded() -> f64 {
    let ms = now_ms();
    (ms as f64) / 1000.0
}
