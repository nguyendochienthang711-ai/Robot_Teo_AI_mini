pub mod auth;
pub mod cam_client;
pub mod protocol;
pub mod udp_bridge;
pub mod visual_nav;
pub mod ws_server;

use auth::PacketSigner;
use cam_client::CamClient;
use protocol::ServerEvent;
use std::net::SocketAddr;
use std::sync::Arc;
use tokio::sync::{broadcast, mpsc};
use udp_bridge::{CliffSignal, UdpBridge};
use visual_nav::{spawn_visual_nav_loop, NavControlMsg};
use ws_server::{start_ws_server, GatewayHandle};

#[derive(Debug, Clone)]
pub struct GatewayConfig {
    pub ws_bind: SocketAddr,
    pub udp_bind: SocketAddr,
    pub sim_addr: SocketAddr,
    pub esp32_addr: Option<SocketAddr>,
    pub shared_secret: String,
    pub cam_capture_url: String,
    pub cam_stream_url: String,
}

impl GatewayConfig {
    pub fn from_env() -> Result<Self, String> {
        let ws_bind: SocketAddr = std::env::var("TEO_GW_WS_ADDR")
            .unwrap_or_else(|_| "127.0.0.1:8765".to_string())
            .parse()
            .map_err(|e| format!("invalid TEO_GW_WS_ADDR: {e}"))?;
        let udp_bind: SocketAddr = std::env::var("TEO_GW_UDP_BIND")
            .unwrap_or_else(|_| "0.0.0.0:0".to_string())
            .parse()
            .map_err(|e| format!("invalid TEO_GW_UDP_BIND: {e}"))?;
        let sim_addr: SocketAddr = std::env::var("TEO_SIM_UDP_ADDR")
            .unwrap_or_else(|_| "127.0.0.1:5555".to_string())
            .parse()
            .map_err(|e| format!("invalid TEO_SIM_UDP_ADDR: {e}"))?;
        let esp32_addr = match std::env::var("TEO_ESP32_UDP_ADDR") {
            Ok(raw) if !raw.trim().is_empty() => Some(
                raw.parse()
                    .map_err(|e| format!("invalid TEO_ESP32_UDP_ADDR: {e}"))?,
            ),
            _ => None,
        };
        let base_ip = std::env::var("TEO_CAM_HOST").unwrap_or_else(|_| "192.168.4.1".to_string());
        let cam_capture_url = std::env::var("TEO_CAM_CAPTURE_URL")
            .unwrap_or_else(|_| format!("http://{base_ip}:80/capture"));
        let cam_stream_url = std::env::var("TEO_CAM_STREAM_URL")
            .unwrap_or_else(|_| format!("http://{base_ip}:81/stream"));

        Ok(Self {
            ws_bind,
            udp_bind,
            sim_addr,
            esp32_addr,
            shared_secret: auth::resolve_shared_secret(),
            cam_capture_url,
            cam_stream_url,
        })
    }
}

/// Start all background tasks for `teo-hw-gateway` and return a handle with bound ports.
pub async fn start_gateway(cfg: GatewayConfig) -> Result<GatewayHandle, String> {
    let signer = Arc::new(PacketSigner::new(cfg.shared_secret));
    let (event_tx, _) = broadcast::channel::<ServerEvent>(128);
    let (cliff_tx, cliff_rx) = mpsc::unbounded_channel::<CliffSignal>();
    let (nav_tx, nav_rx) = mpsc::unbounded_channel::<NavControlMsg>();

    let udp = UdpBridge::bind(
        cfg.udp_bind,
        cfg.sim_addr,
        cfg.esp32_addr,
        signer,
        event_tx.clone(),
        cliff_tx,
    )
    .await?;
    let udp_addr = udp.local_addr()?;

    let cam = Arc::new(CamClient::new(cfg.cam_capture_url, cfg.cam_stream_url));
    spawn_visual_nav_loop(Arc::clone(&udp), event_tx.clone(), nav_rx, cliff_rx);

    let ws_addr = start_ws_server(
        cfg.ws_bind,
        Arc::clone(&udp),
        Arc::clone(&cam),
        nav_tx,
        event_tx.clone(),
    )
    .await?;

    Ok(GatewayHandle {
        ws_addr,
        udp_addr,
        event_tx,
        udp,
        cam,
    })
}
