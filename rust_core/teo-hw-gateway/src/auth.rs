use crate::protocol::now_sec_rounded;
use hmac::{Hmac, Mac};
use serde_json::{Map, Value};
use sha2::Sha256;
use std::collections::{BTreeMap, VecDeque};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Mutex;
use uuid::Uuid;

type HmacSha256 = Hmac<Sha256>;

pub const DEFAULT_WIFI_SECRET: &str = "teo-local-hmac-secret-2026";
pub const TIMESTAMP_TOLERANCE_SEC: f64 = 5.0;
pub const REPLAY_WINDOW_SIZE: usize = 32;

/// Resolve shared secret: `TEO_WIFI_SECRET` -> `TEO_SHARED_SECRET` -> default constant.
pub fn resolve_shared_secret() -> String {
    std::env::var("TEO_WIFI_SECRET")
        .ok()
        .filter(|s| !s.is_empty())
        .or_else(|| {
            std::env::var("TEO_SHARED_SECRET")
                .ok()
                .filter(|s| !s.is_empty())
        })
        .unwrap_or_else(|| DEFAULT_WIFI_SECRET.to_string())
}

/// Role permissions mirroring `tools/guardrails.py`.
pub fn role_has_permission(role: &str, permission: &str) -> bool {
    match role {
        "laptop_controller" => matches!(permission, "motion_cmd" | "state_sync"),
        "robot_node" => matches!(permission, "ack" | "telemetry" | "touch_confirm"),
        _ => false,
    }
}

/// Recursively convert a JSON value so every object uses sorted `BTreeMap` keys.
fn sort_json_value(val: &Value) -> Value {
    match val {
        Value::Object(map) => {
            let mut sorted = BTreeMap::new();
            for (k, v) in map {
                sorted.insert(k.clone(), sort_json_value(v));
            }
            let mut out = Map::new();
            for (k, v) in sorted {
                out.insert(k, v);
            }
            Value::Object(out)
        }
        Value::Array(arr) => Value::Array(arr.iter().map(sort_json_value).collect()),
        other => other.clone(),
    }
}

/// Build deterministic compact UTF-8 JSON bytes excluding `"sig"`, matching Python's
/// `json.dumps({k: v for k, v in sorted(packet.items()) if k != "sig"}, separators=(",", ":"), ensure_ascii=False)`.
pub fn canonical_message(packet: &Map<String, Value>) -> Result<Vec<u8>, String> {
    let mut sorted_top = BTreeMap::new();
    for (k, v) in packet {
        if k != "sig" {
            sorted_top.insert(k.clone(), sort_json_value(v));
        }
    }
    let mut obj = Map::new();
    for (k, v) in sorted_top {
        obj.insert(k, v);
    }
    serde_json::to_vec(&Value::Object(obj)).map_err(|e| format!("canonical serialize failed: {e}"))
}

/// Compute lowercase hex HMAC-SHA256 signature for a packet map.
pub fn compute_packet_hmac(packet: &Map<String, Value>, secret: &str) -> Result<String, String> {
    let msg = canonical_message(packet)?;
    let mut mac = HmacSha256::new_from_slice(secret.as_bytes())
        .map_err(|e| format!("hmac key error: {e}"))?;
    mac.update(&msg);
    Ok(hex::encode(mac.finalize().into_bytes()))
}

/// Verify HMAC signature in constant time.
fn verify_hmac_hex(msg: &[u8], sig_hex: &str, secret: &str) -> bool {
    let Ok(sig_bytes) = hex::decode(sig_hex) else {
        return false;
    };
    let Ok(mut mac) = HmacSha256::new_from_slice(secret.as_bytes()) else {
        return false;
    };
    mac.update(msg);
    mac.verify_slice(&sig_bytes).is_ok()
}

/// Attach `ts`, `role`, `seq`, `nonce`, and `sig` to a JSON object payload.
pub fn sign_packet_with_seq(
    mut payload: Map<String, Value>,
    role: &str,
    secret: &str,
    seq: u64,
) -> Result<Map<String, Value>, String> {
    payload
        .entry("ts".to_string())
        .or_insert_with(|| serde_json::json!(now_sec_rounded()));
    payload
        .entry("role".to_string())
        .or_insert_with(|| Value::String(role.to_string()));
    payload
        .entry("seq".to_string())
        .or_insert_with(|| serde_json::json!(seq));
    payload.entry("nonce".to_string()).or_insert_with(|| {
        let short = Uuid::new_v4().simple().to_string();
        Value::String(short[..8].to_string())
    });
    let sig = compute_packet_hmac(&payload, secret)?;
    payload.insert("sig".to_string(), Value::String(sig));
    Ok(payload)
}

/// Monotonic sequence generator for outgoing signed packets.
#[derive(Debug, Default)]
pub struct PacketSigner {
    secret: String,
    seq: AtomicU64,
}

impl PacketSigner {
    pub fn new(secret: impl Into<String>) -> Self {
        Self {
            secret: secret.into(),
            seq: AtomicU64::new(1),
        }
    }

    pub fn from_env() -> Self {
        Self::new(resolve_shared_secret())
    }

    pub fn secret(&self) -> &str {
        &self.secret
    }

    pub fn sign(
        &self,
        payload: Map<String, Value>,
        role: &str,
    ) -> Result<Map<String, Value>, String> {
        let seq = self.seq.fetch_add(1, Ordering::Relaxed);
        sign_packet_with_seq(payload, role, &self.secret, seq)
    }
}

/// 32-entry sliding-window anti-replay guard on `nonce`/`id`/`ack` and `seq`.
#[derive(Debug, Default)]
pub struct ReplayGuard {
    nonces: VecDeque<String>,
    seqs: VecDeque<(String, u64)>,
    max_seq_by_role: BTreeMap<String, u64>,
}

impl ReplayGuard {
    pub fn new() -> Self {
        Self::default()
    }

    /// Check and record replay tokens; returns `Ok(())` or `Err(reason)`.
    pub fn check_and_record(
        &mut self,
        role: &str,
        nonce_token: Option<&str>,
        seq: Option<u64>,
    ) -> Result<(), String> {
        if let Some(token) = nonce_token {
            let key = format!("{role}:{token}");
            if self.nonces.iter().any(|existing| existing == &key) {
                return Err("replayed_packet_nonce".to_string());
            }
            if self.nonces.len() >= REPLAY_WINDOW_SIZE {
                self.nonces.pop_front();
            }
            self.nonces.push_back(key);
        }

        if let Some(seq_val) = seq {
            let role_key = role.to_string();
            if let Some(&max_seq) = self.max_seq_by_role.get(&role_key) {
                if seq_val + (REPLAY_WINDOW_SIZE as u64) <= max_seq {
                    return Err("stale_sequence_number".to_string());
                }
            }
            if self.seqs.iter().any(|(r, s)| r == role && *s == seq_val) {
                return Err("replayed_sequence_number".to_string());
            }
            if self.seqs.len() >= REPLAY_WINDOW_SIZE {
                self.seqs.pop_front();
            }
            self.seqs.push_back((role_key.clone(), seq_val));
            let entry = self.max_seq_by_role.entry(role_key).or_insert(seq_val);
            if seq_val > *entry {
                *entry = seq_val;
            }
        }

        Ok(())
    }
}

/// Verify an incoming packet's HMAC signature, timestamp freshness, RBAC role/permission,
/// and anti-replay sliding window.
pub fn verify_packet(
    packet: &Value,
    expected_role: &str,
    required_permission: &str,
    secret: &str,
    replay_guard: Option<&Mutex<ReplayGuard>>,
) -> Result<(), String> {
    let Some(map) = packet.as_object() else {
        return Err("invalid_packet_type".to_string());
    };

    let Some(sig) = map.get("sig").and_then(Value::as_str) else {
        return Err("missing_signature".to_string());
    };
    if sig.is_empty() {
        return Err("missing_signature".to_string());
    }

    let msg = canonical_message(map)?;
    if !verify_hmac_hex(&msg, sig, secret) {
        return Err("invalid_hmac_signature".to_string());
    }

    let ts = map
        .get("ts")
        .and_then(|v| v.as_f64().or_else(|| v.as_i64().map(|i| i as f64)))
        .ok_or_else(|| "invalid_timestamp".to_string())?;
    let now = now_sec_rounded();
    if (now - ts).abs() > TIMESTAMP_TOLERANCE_SEC {
        return Err("expired_timestamp".to_string());
    }

    let role = map.get("role").and_then(Value::as_str).unwrap_or("");
    if role != expected_role {
        return Err(format!("unauthorized_role:{role}"));
    }

    if !role_has_permission(role, required_permission) {
        return Err(format!("permission_denied:{required_permission}"));
    }

    if let Some(guard_mtx) = replay_guard {
        let nonce_token = map
            .get("nonce")
            .and_then(Value::as_str)
            .or_else(|| map.get("id").and_then(Value::as_str))
            .or_else(|| map.get("ack").and_then(Value::as_str));
        let seq = map.get("seq").and_then(Value::as_u64);
        let mut guard = guard_mtx
            .lock()
            .map_err(|_| "replay_guard_poisoned".to_string())?;
        guard.check_and_record(role, nonce_token, seq)?;
    }

    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_sign_verify_and_replay_window() {
        let signer = PacketSigner::new("test-secret");
        let guard = Mutex::new(ReplayGuard::new());

        let mut payload = Map::new();
        payload.insert("event".into(), Value::String("cliff_alert".into()));
        let signed = signer.sign(payload, "robot_node").expect("sign");
        let val = Value::Object(signed.clone());

        assert!(
            verify_packet(&val, "robot_node", "telemetry", "test-secret", Some(&guard)).is_ok()
        );

        // Replay exact same packet -> rejected
        let err = verify_packet(&val, "robot_node", "telemetry", "test-secret", Some(&guard))
            .expect_err("replay must fail");
        assert!(err.contains("replayed"));

        // Tamper payload -> rejected
        let mut tampered = signed;
        tampered.insert("event".into(), Value::String("touch_confirm".into()));
        let err = verify_packet(
            &Value::Object(tampered),
            "robot_node",
            "telemetry",
            "test-secret",
            None,
        )
        .expect_err("tamper must fail");
        assert_eq!(err, "invalid_hmac_signature");
    }

    #[test]
    fn test_sliding_window_evicts_after_32() {
        let mut guard = ReplayGuard::new();
        for i in 1..=33u64 {
            let n = format!("n{i}");
            guard
                .check_and_record("robot_node", Some(&n), Some(i))
                .unwrap();
        }
        // seq 1 is older than window (33 - 32 = 1) -> stale_sequence_number
        let err = guard
            .check_and_record("robot_node", Some("n1"), Some(1))
            .expect_err("stale seq must fail");
        assert_eq!(err, "stale_sequence_number");
    }
}
