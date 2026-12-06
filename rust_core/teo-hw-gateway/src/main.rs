use teo_hw_gateway::{start_gateway, GatewayConfig};
use tracing::info;
use tracing_subscriber::EnvFilter;

#[tokio::main]
async fn main() {
    if std::env::args().any(|a| a == "--help" || a == "-h") {
        println!(
            "teo-hw-gateway v{}\n\
             Real-time hardware gateway sidecar for Robot AI 'Teo'.\n\n\
             Environment variables:\n\
               TEO_GW_WS_ADDR       Loopback WS bind (default: 127.0.0.1:8765)\n\
               TEO_GW_UDP_BIND      Local UDP bind (default: 0.0.0.0:0)\n\
               TEO_SIM_UDP_ADDR     MuJoCo sim UDP target (default: 127.0.0.1:5555)\n\
               TEO_ESP32_UDP_ADDR   Optional ESP32-S3 UDP target (e.g. 192.168.4.2:5555)\n\
               TEO_WIFI_SECRET      Shared HMAC-SHA256 secret (fallback: TEO_SHARED_SECRET)\n\
               TEO_CAM_HOST         ESP32-CAM host IP (default: 192.168.4.1)\n\
               TEO_CAM_CAPTURE_URL  Override HTTP capture URL\n\
               TEO_CAM_STREAM_URL   Override HTTP MJPEG stream URL",
            env!("CARGO_PKG_VERSION")
        );
        return;
    }

    let _ = dotenvy::dotenv();
    let filter = EnvFilter::try_from_default_env().unwrap_or_else(|_| EnvFilter::new("info"));
    tracing_subscriber::fmt().with_env_filter(filter).init();

    let cfg = match GatewayConfig::from_env() {
        Ok(c) => c,
        Err(err) => {
            eprintln!("ERROR gateway_config: {err}");
            std::process::exit(2);
        }
    };

    let handle = match start_gateway(cfg).await {
        Ok(h) => h,
        Err(err) => {
            eprintln!("ERROR gateway_start: {err}");
            std::process::exit(1);
        }
    };

    info!(
        ws = %handle.ws_addr,
        udp = %handle.udp_addr,
        "teo-hw-gateway ready"
    );

    if let Err(err) = tokio::signal::ctrl_c().await {
        eprintln!("signal error: {err}");
    }
    info!("teo-hw-gateway shutting down");
}
