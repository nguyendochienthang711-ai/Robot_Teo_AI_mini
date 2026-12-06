use crate::auth::{verify_packet, PacketSigner, ReplayGuard};
use crate::protocol::{now_ms, ServerEvent, Target};
use serde_json::{Map, Value};
use std::net::SocketAddr;
use std::sync::{Arc, Mutex};
use tokio::net::UdpSocket;
use tokio::sync::{broadcast, mpsc};
use tracing::{debug, info, warn};

/// High-priority hardware cliff alert signal routed directly to the safety watchdog.
#[derive(Debug, Clone)]
pub struct CliffSignal {
    pub source: String,
    pub sensor_mask: u8,
    pub ts_ms: u64,
}

#[derive(Debug, Clone)]
pub struct UdpTargets {
    pub sim_addr: SocketAddr,
    pub esp32_addr: Option<SocketAddr>,
}

/// Shared UDP bridge handling signed outgoing commands and verified incoming robot telemetry.
pub struct UdpBridge {
    socket: Arc<UdpSocket>,
    targets: Mutex<UdpTargets>,
    signer: Arc<PacketSigner>,
    replay_guard: Arc<Mutex<ReplayGuard>>,
    event_tx: broadcast::Sender<ServerEvent>,
    cliff_tx: mpsc::UnboundedSender<CliffSignal>,
}

impl UdpBridge {
    pub async fn bind(
        bind_addr: SocketAddr,
        sim_addr: SocketAddr,
        esp32_addr: Option<SocketAddr>,
        signer: Arc<PacketSigner>,
        event_tx: broadcast::Sender<ServerEvent>,
        cliff_tx: mpsc::UnboundedSender<CliffSignal>,
    ) -> Result<Arc<Self>, String> {
        let socket = UdpSocket::bind(bind_addr)
            .await
            .map_err(|e| format!("failed to bind UDP socket {bind_addr}: {e}"))?;
        let local = socket.local_addr().map_err(|e| e.to_string())?;
        info!(%local, %sim_addr, ?esp32_addr, "UDP bridge bound");

        let bridge = Arc::new(Self {
            socket: Arc::new(socket),
            targets: Mutex::new(UdpTargets {
                sim_addr,
                esp32_addr,
            }),
            signer,
            replay_guard: Arc::new(Mutex::new(ReplayGuard::new())),
            event_tx,
            cliff_tx,
        });

        let rx_bridge = Arc::clone(&bridge);
        tokio::spawn(async move {
            rx_bridge.recv_loop().await;
        });

        Ok(bridge)
    }

    pub fn local_addr(&self) -> Result<SocketAddr, String> {
        self.socket.local_addr().map_err(|e| e.to_string())
    }

    pub fn targets(&self) -> UdpTargets {
        self.targets
            .lock()
            .map(|g| g.clone())
            .unwrap_or(UdpTargets {
                sim_addr: SocketAddr::from(([127, 0, 0, 1], 5555)),
                esp32_addr: None,
            })
    }

    /// Sign a `laptop_controller` packet and transmit it to the selected target(s).
    pub async fn send_signed(
        &self,
        payload: Map<String, Value>,
        target: Target,
    ) -> Result<(), String> {
        let signed = self.signer.sign(payload, "laptop_controller")?;
        let bytes = serde_json::to_vec(&Value::Object(signed))
            .map_err(|e| format!("serialize UDP packet failed: {e}"))?;

        let tgts = self.targets();
        let mut addrs = Vec::with_capacity(2);
        match target {
            Target::Sim => addrs.push(tgts.sim_addr),
            Target::Esp32 => {
                if let Some(esp) = tgts.esp32_addr {
                    addrs.push(esp);
                } else {
                    return Err("esp32_target_not_configured".to_string());
                }
            }
            Target::Both => {
                addrs.push(tgts.sim_addr);
                if let Some(esp) = tgts.esp32_addr {
                    addrs.push(esp);
                }
            }
        }

        for addr in addrs {
            self.socket
                .send_to(&bytes, addr)
                .await
                .map_err(|e| format!("UDP send_to {addr} failed: {e}"))?;
        }
        Ok(())
    }

    /// Send a Kiwi Drive velocity command (`cmd: "vel"`).
    pub async fn send_vel(
        &self,
        vx: f64,
        vy: f64,
        omega: f64,
        ttl_ms: u64,
        target: Target,
    ) -> Result<(), String> {
        let mut payload = Map::new();
        payload.insert("cmd".into(), Value::String("vel".into()));
        payload.insert("type".into(), Value::String("motion_cmd".into()));
        payload.insert("vx".into(), serde_json::json!(round4(vx)));
        payload.insert("vy".into(), serde_json::json!(round4(vy)));
        payload.insert("w".into(), serde_json::json!(round4(omega)));
        payload.insert("ttl_ms".into(), serde_json::json!(ttl_ms));
        self.send_signed(payload, target).await
    }

    /// Blast `vel(0, 0, 0)` three times immediately for emergency stop / cliff override.
    pub async fn emergency_brake_3x(&self, target: Target) {
        for _ in 0..3 {
            if let Err(err) = self.send_vel(0.0, 0.0, 0.0, 400, target).await {
                warn!(%err, "emergency brake UDP send error");
            }
        }
    }

    /// Process one raw UDP datagram from `robot_node` (public for deterministic unit testing).
    pub fn handle_incoming_datagram(&self, raw: &[u8], from: SocketAddr) -> Result<(), String> {
        let val: Value =
            serde_json::from_slice(raw).map_err(|e| format!("invalid_json_datagram: {e}"))?;
        let Some(obj) = val.as_object() else {
            return Err("invalid_packet_type".to_string());
        };

        let event_name = obj
            .get("event")
            .or_else(|| obj.get("type"))
            .and_then(Value::as_str)
            .unwrap_or_else(|| {
                if obj.contains_key("ack") {
                    "ack"
                } else {
                    "telemetry"
                }
            });

        let required_perm = match event_name {
            "touch_confirm" => "touch_confirm",
            "ack" => "ack",
            _ => "telemetry",
        };

        if let Err(reason) = verify_packet(
            &val,
            "robot_node",
            required_perm,
            self.signer.secret(),
            Some(&self.replay_guard),
        ) {
            warn!(%from, %event_name, %reason, "Security blocked invalid/replayed UDP packet");
            return Err(reason);
        }

        let source = self.classify_source(from, obj);
        let ts_ms = now_ms();

        match event_name {
            "ack" => {
                let ack_id = obj.get("ack").and_then(Value::as_str).map(str::to_string);
                debug!(%from, ?ack_id, "Verified robot_node ACK");
                let _ = self.event_tx.send(ServerEvent::Ack {
                    req_id: ack_id,
                    ok: true,
                    detail: format!("ack_from_{source}"),
                    ts_ms,
                });
            }
            "cliff_alert" => {
                let sensor_mask = obj
                    .get("sensor_mask")
                    .and_then(Value::as_u64)
                    .unwrap_or(1)
                    .min(255) as u8;
                let _ = self.cliff_tx.send(CliffSignal {
                    source: source.clone(),
                    sensor_mask,
                    ts_ms,
                });
                let _ = self.event_tx.send(ServerEvent::HwEvent {
                    event: "cliff_alert".to_string(),
                    source,
                    sensor_mask: Some(sensor_mask),
                    present: None,
                    distance_cm: None,
                    ts_ms,
                });
            }
            "touch_confirm" => {
                let _ = self.event_tx.send(ServerEvent::HwEvent {
                    event: "touch_confirm".to_string(),
                    source,
                    sensor_mask: None,
                    present: None,
                    distance_cm: None,
                    ts_ms,
                });
            }
            "presence_changed" => {
                let present = obj.get("present").and_then(Value::as_bool);
                let distance_cm = obj
                    .get("distance_cm")
                    .and_then(Value::as_u64)
                    .map(|v| v.min(u16::MAX as u64) as u16);
                let _ = self.event_tx.send(ServerEvent::HwEvent {
                    event: "presence_changed".to_string(),
                    source,
                    sensor_mask: None,
                    present,
                    distance_cm,
                    ts_ms,
                });
            }
            other => {
                let _ = self.event_tx.send(ServerEvent::HwEvent {
                    event: other.to_string(),
                    source,
                    sensor_mask: None,
                    present: None,
                    distance_cm: None,
                    ts_ms,
                });
            }
        }

        Ok(())
    }

    fn classify_source(&self, from: SocketAddr, obj: &Map<String, Value>) -> String {
        if let Some(src) = obj.get("source").and_then(Value::as_str) {
            return src.to_string();
        }
        let tgts = self.targets();
        if tgts.esp32_addr.is_some_and(|esp| esp.ip() == from.ip()) {
            "esp32".to_string()
        } else if from.ip().is_loopback() {
            "sim".to_string()
        } else {
            from.ip().to_string()
        }
    }

    async fn recv_loop(self: Arc<Self>) {
        let mut buf = [0u8; 2048];
        loop {
            match self.socket.recv_from(&mut buf).await {
                Ok((len, addr)) => {
                    let _ = self.handle_incoming_datagram(&buf[..len], addr);
                }
                Err(err) => {
                    // On Windows, ICMP Port Unreachable after send_to to a closed local port surfaces as WSAECONNRESET (10054).
                    // Ignore transient connection-reset errors and keep listening.
                    if err.raw_os_error() == Some(10054) {
                        continue;
                    }
                    warn!(%err, "UDP recv_from error");
                    tokio::time::sleep(std::time::Duration::from_millis(20)).await;
                }
            }
        }
    }
}

fn round4(val: f64) -> f64 {
    if !val.is_finite() {
        return 0.0;
    }
    (val * 10_000.0).round() / 10_000.0
}
