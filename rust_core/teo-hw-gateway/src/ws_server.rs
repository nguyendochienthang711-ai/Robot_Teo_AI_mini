use crate::cam_client::CamClient;
use crate::protocol::{now_ms, ClientCommand, ServerEvent};
use crate::udp_bridge::UdpBridge;
use crate::visual_nav::NavControlMsg;
use futures_util::{SinkExt, StreamExt};
use serde_json::{Map, Value};
use std::net::SocketAddr;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::{broadcast, mpsc};
use tokio_tungstenite::accept_async;
use tokio_tungstenite::tungstenite::Message;
use tracing::{info, warn};

pub struct GatewayHandle {
    pub ws_addr: SocketAddr,
    pub udp_addr: SocketAddr,
    pub event_tx: broadcast::Sender<ServerEvent>,
    pub udp: Arc<UdpBridge>,
    pub cam: Arc<CamClient>,
}

static NEXT_CONN_ID: AtomicU64 = AtomicU64::new(1);

/// Bind the local loopback WebSocket server and start dispatching commands and events.
pub async fn start_ws_server(
    ws_bind: SocketAddr,
    udp: Arc<UdpBridge>,
    cam: Arc<CamClient>,
    nav_tx: mpsc::UnboundedSender<NavControlMsg>,
    event_tx: broadcast::Sender<ServerEvent>,
) -> Result<SocketAddr, String> {
    if !ws_bind.ip().is_loopback()
        && std::env::var("TEO_GW_ALLOW_NON_LOOPBACK").as_deref() != Ok("1")
    {
        return Err(format!(
            "refusing non-loopback WebSocket bind {ws_bind} without TEO_GW_ALLOW_NON_LOOPBACK=1"
        ));
    }

    let listener = TcpListener::bind(ws_bind)
        .await
        .map_err(|e| format!("failed to bind WS listener {ws_bind}: {e}"))?;
    let local_addr = listener.local_addr().map_err(|e| e.to_string())?;
    info!(%local_addr, "Local WebSocket gateway listening");

    tokio::spawn(async move {
        loop {
            match listener.accept().await {
                Ok((stream, peer)) => {
                    let conn_id = NEXT_CONN_ID.fetch_add(1, Ordering::Relaxed);
                    let udp_c = Arc::clone(&udp);
                    let cam_c = Arc::clone(&cam);
                    let nav_c = nav_tx.clone();
                    let evt_tx = event_tx.clone();
                    tokio::spawn(async move {
                        handle_ws_connection(conn_id, stream, peer, udp_c, cam_c, nav_c, evt_tx)
                            .await;
                    });
                }
                Err(err) => {
                    warn!(%err, "WS accept error");
                    tokio::time::sleep(std::time::Duration::from_millis(25)).await;
                }
            }
        }
    });

    Ok(local_addr)
}

async fn handle_ws_connection(
    conn_id: u64,
    stream: TcpStream,
    peer: SocketAddr,
    udp: Arc<UdpBridge>,
    cam: Arc<CamClient>,
    nav_tx: mpsc::UnboundedSender<NavControlMsg>,
    event_tx: broadcast::Sender<ServerEvent>,
) {
    let ws = match accept_async(stream).await {
        Ok(ws) => ws,
        Err(err) => {
            warn!(%peer, %err, "WS handshake failed");
            return;
        }
    };
    info!(conn_id, %peer, "WS client connected");

    let (mut ws_sink, mut ws_stream) = ws.split();
    let mut evt_rx = event_tx.subscribe();
    let (direct_tx, mut direct_rx) = mpsc::unbounded_channel::<ServerEvent>();

    loop {
        tokio::select! {
            msg_opt = ws_stream.next() => {
                match msg_opt {
                    Some(Ok(Message::Text(text))) => {
                        dispatch_text_cmd(conn_id, text.as_str(), &udp, &cam, &nav_tx, &direct_tx).await;
                    }
                    Some(Ok(Message::Binary(bin))) => {
                        if let Ok(text) = std::str::from_utf8(&bin) {
                            dispatch_text_cmd(conn_id, text, &udp, &cam, &nav_tx, &direct_tx).await;
                        }
                    }
                    Some(Ok(Message::Ping(p))) => {
                        let _ = ws_sink.send(Message::Pong(p)).await;
                    }
                    Some(Ok(Message::Close(_))) | None => break,
                    Some(Ok(_)) => {}
                    Some(Err(err)) => {
                        warn!(conn_id, %err, "WS read error");
                        break;
                    }
                }
            }

            Ok(evt) = evt_rx.recv() => {
                if let Ok(json_str) = serde_json::to_string(&evt) {
                    if ws_sink.send(Message::Text(json_str.into())).await.is_err() {
                        break;
                    }
                }
            }

            Some(direct_evt) = direct_rx.recv() => {
                if let Ok(json_str) = serde_json::to_string(&direct_evt) {
                    if ws_sink.send(Message::Text(json_str.into())).await.is_err() {
                        break;
                    }
                }
            }
        }
    }

    // Notify safety watchdog immediately so active velocities stop within <= 400ms.
    let _ = nav_tx.send(NavControlMsg::ClientDisconnected { conn_id });
    info!(conn_id, %peer, "WS client disconnected");
}

async fn dispatch_text_cmd(
    conn_id: u64,
    raw: &str,
    udp: &UdpBridge,
    cam: &CamClient,
    nav_tx: &mpsc::UnboundedSender<NavControlMsg>,
    direct_tx: &mpsc::UnboundedSender<ServerEvent>,
) {
    let cmd: ClientCommand = match serde_json::from_str(raw) {
        Ok(c) => c,
        Err(err) => {
            let _ = direct_tx.send(ServerEvent::Error {
                error: format!("invalid_command_json: {err}"),
                ts_ms: now_ms(),
            });
            return;
        }
    };

    match cmd {
        ClientCommand::CmdVel {
            vx,
            vy,
            omega,
            duration_ms,
            target,
        } => {
            let _ = nav_tx.send(NavControlMsg::CmdVel {
                conn_id,
                vx,
                vy,
                omega,
                duration_ms,
                target,
            });
        }
        ClientCommand::MotionBundle {
            name,
            duration,
            bpm,
            target,
            req_id,
        } => {
            let clamped_dur = if duration.is_finite() {
                duration.clamp(0.5, 8.0)
            } else {
                3.0
            };
            let clamped_bpm = bpm.clamp(60, 160);
            let msg_id = req_id.unwrap_or_else(|| {
                let s = uuid::Uuid::new_v4().simple().to_string();
                s[..8].to_string()
            });
            let mut payload = Map::new();
            payload.insert("id".into(), Value::String(msg_id.clone()));
            payload.insert("type".into(), Value::String("motion_cmd".into()));
            payload.insert("motion".into(), Value::String(name));
            payload.insert("duration".into(), serde_json::json!(clamped_dur));
            payload.insert("bpm".into(), serde_json::json!(clamped_bpm));

            match udp.send_signed(payload, target).await {
                Ok(()) => {
                    let _ = direct_tx.send(ServerEvent::Ack {
                        req_id: Some(msg_id),
                        ok: true,
                        detail: "motion_bundle_dispatched".to_string(),
                        ts_ms: now_ms(),
                    });
                }
                Err(err) => {
                    let _ = direct_tx.send(ServerEvent::Error {
                        error: err,
                        ts_ms: now_ms(),
                    });
                }
            }
        }
        ClientCommand::VisualNavStart {
            mode,
            target_norm_xy,
            bbox_norm,
            stop_y_bottom,
            timeout_ms,
            target,
        } => {
            let _ = nav_tx.send(NavControlMsg::VisualNavStart {
                conn_id,
                mode,
                target_norm_xy,
                bbox_norm,
                stop_y_bottom,
                timeout_ms,
                target,
            });
        }
        ClientCommand::VisualNavStop { reason } => {
            let _ = nav_tx.send(NavControlMsg::VisualNavStop { reason });
        }
        ClientCommand::CaptureFrame { req_id, res } => {
            let evt = match cam.capture_frame_b64(&res).await {
                Ok((width, height, jpeg_b64, decode_us)) => ServerEvent::CaptureResult {
                    req_id,
                    ok: true,
                    width: Some(width),
                    height: Some(height),
                    jpeg_b64: Some(jpeg_b64),
                    decode_us: Some(decode_us),
                    error: None,
                    ts_ms: now_ms(),
                },
                Err(err) => ServerEvent::CaptureResult {
                    req_id,
                    ok: false,
                    width: None,
                    height: None,
                    jpeg_b64: None,
                    decode_us: None,
                    error: Some(err),
                    ts_ms: now_ms(),
                },
            };
            let _ = direct_tx.send(evt);
        }
        ClientCommand::StateSync {
            state,
            eye_mood,
            eye_rgba,
            arm_pose,
            wheel_locked,
            target,
        } => {
            let id = format!("st_{}", &uuid::Uuid::new_v4().simple().to_string()[..8]);
            let mut payload = Map::new();
            payload.insert("id".into(), Value::String(id.clone()));
            payload.insert("type".into(), Value::String("state_sync".into()));
            payload.insert("state".into(), Value::String(state));
            payload.insert("wheel_locked".into(), Value::Bool(wheel_locked));
            if let Some(m) = eye_mood {
                payload.insert("eye_mood".into(), Value::String(m));
            }
            if let Some(rgba) = eye_rgba {
                payload.insert("eye_rgba".into(), serde_json::json!(rgba));
            }
            if let Some(pose) = arm_pose {
                payload.insert("arm_pose".into(), serde_json::json!(pose));
            }
            match udp.send_signed(payload, target).await {
                Ok(()) => {
                    let _ = direct_tx.send(ServerEvent::Ack {
                        req_id: Some(id),
                        ok: true,
                        detail: "state_sync_dispatched".to_string(),
                        ts_ms: now_ms(),
                    });
                }
                Err(err) => {
                    let _ = direct_tx.send(ServerEvent::Error {
                        error: err,
                        ts_ms: now_ms(),
                    });
                }
            }
        }
    }
}
