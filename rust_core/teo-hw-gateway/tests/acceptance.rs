use futures_util::{SinkExt, StreamExt};
use jpeg_encoder::{ColorType, Encoder};
use serde_json::{Map, Value};
use std::net::SocketAddr;
use std::time::{Duration, Instant};
use teo_hw_gateway::auth::sign_packet_with_seq;
use teo_hw_gateway::cam_client::CamClient;
use teo_hw_gateway::protocol::ServerEvent;
use teo_hw_gateway::{start_gateway, GatewayConfig};
use tokio::io::AsyncWriteExt;
use tokio::net::{TcpListener, UdpSocket};
use tokio_tungstenite::connect_async;
use tokio_tungstenite::tungstenite::Message;

const TEST_SECRET: &str = "teo-acceptance-test-secret";

fn make_test_cfg(sim_addr: SocketAddr, capture_url: String, stream_url: String) -> GatewayConfig {
    GatewayConfig {
        ws_bind: SocketAddr::from(([127, 0, 0, 1], 0)),
        udp_bind: SocketAddr::from(([127, 0, 0, 1], 0)),
        sim_addr,
        esp32_addr: None,
        shared_secret: TEST_SECRET.to_string(),
        cam_capture_url: capture_url,
        cam_stream_url: stream_url,
    }
}

fn sign_robot_event(event: &str, nonce: &str, seq: u64) -> Vec<u8> {
    let mut payload = Map::new();
    payload.insert("event".into(), Value::String(event.to_string()));
    payload.insert("nonce".into(), Value::String(nonce.to_string()));
    payload.insert("sensor_mask".into(), serde_json::json!(2));
    payload.insert("source".into(), Value::String("sim".to_string()));
    let signed = sign_packet_with_seq(payload, "robot_node", TEST_SECRET, seq).expect("sign");
    serde_json::to_vec(&Value::Object(signed)).expect("serialize")
}

#[tokio::test]
async fn test_criterion_1_auth_and_replay() {
    let mock_sim = UdpSocket::bind("127.0.0.1:0").await.unwrap();
    let sim_addr = mock_sim.local_addr().unwrap();
    let gw = start_gateway(make_test_cfg(
        sim_addr,
        "http://127.0.0.1:1/capture".into(),
        "http://127.0.0.1:1/stream".into(),
    ))
    .await
    .unwrap();

    let mut evt_rx = gw.event_tx.subscribe();
    let sender = UdpSocket::bind("127.0.0.1:0").await.unwrap();

    // 1. Invalid HMAC signature must be rejected 100%
    let mut bad_payload = Map::new();
    bad_payload.insert("event".into(), Value::String("touch_confirm".into()));
    bad_payload.insert("sig".into(), Value::String("00".repeat(32)));
    let bad_bytes = serde_json::to_vec(&Value::Object(bad_payload)).unwrap();
    sender.send_to(&bad_bytes, gw.udp_addr).await.unwrap();

    tokio::time::sleep(Duration::from_millis(40)).await;
    assert!(
        evt_rx.try_recv().is_err(),
        "forged HMAC packet must not produce an event"
    );

    // 2. Valid signed robot_node packet must be accepted
    let good_bytes = sign_robot_event("touch_confirm", "nonce_ok_1", 1);
    sender.send_to(&good_bytes, gw.udp_addr).await.unwrap();

    let evt = tokio::time::timeout(Duration::from_millis(200), evt_rx.recv())
        .await
        .expect("expected touch_confirm event")
        .unwrap();
    match evt {
        ServerEvent::HwEvent { event, .. } => assert_eq!(event, "touch_confirm"),
        other => panic!("unexpected event: {other:?}"),
    }

    // 3. Replaying the exact same nonce & seq must be rejected 100%
    sender.send_to(&good_bytes, gw.udp_addr).await.unwrap();
    tokio::time::sleep(Duration::from_millis(40)).await;
    assert!(
        evt_rx.try_recv().is_err(),
        "replayed packet must be rejected"
    );
}

#[tokio::test]
async fn test_criterion_2_watchdog_on_ws_disconnect() {
    let mock_sim = UdpSocket::bind("127.0.0.1:0").await.unwrap();
    let sim_addr = mock_sim.local_addr().unwrap();
    let gw = start_gateway(make_test_cfg(
        sim_addr,
        "http://127.0.0.1:1/capture".into(),
        "http://127.0.0.1:1/stream".into(),
    ))
    .await
    .unwrap();

    let ws_url = format!("ws://{}", gw.ws_addr);
    let (mut ws, _) = connect_async(&ws_url).await.unwrap();

    // Send cmd_vel with vy > 0
    ws.send(Message::Text(
        r#"{"type":"cmd_vel","vx":0.0,"vy":0.25,"omega":0.0,"duration_ms":3000,"target":"sim"}"#
            .into(),
    ))
    .await
    .unwrap();

    let mut buf = [0u8; 2048];
    let mut saw_positive_vy = false;
    let deadline = Instant::now() + Duration::from_secs(1);
    while Instant::now() < deadline {
        if let Ok(Ok((n, _))) =
            tokio::time::timeout(Duration::from_millis(100), mock_sim.recv_from(&mut buf)).await
        {
            let v: Value = serde_json::from_slice(&buf[..n]).unwrap();
            if v.get("cmd").and_then(Value::as_str) == Some("vel")
                && v.get("vy").and_then(Value::as_f64).unwrap_or(0.0) > 0.0
            {
                saw_positive_vy = true;
                break;
            }
        }
    }
    assert!(saw_positive_vy, "mock sim must receive positive vy packet");

    // Abruptly close WebSocket -> watchdog must emit vel(0,0,0) in <= 400ms
    let t_disconnect = Instant::now();
    drop(ws);

    let mut stopped_in_ms: Option<u128> = None;
    let stop_deadline = Instant::now() + Duration::from_millis(450);
    while Instant::now() < stop_deadline {
        if let Ok(Ok((n, _))) =
            tokio::time::timeout(Duration::from_millis(50), mock_sim.recv_from(&mut buf)).await
        {
            let v: Value = serde_json::from_slice(&buf[..n]).unwrap();
            if v.get("cmd").and_then(Value::as_str) == Some("vel") {
                let vx = v.get("vx").and_then(Value::as_f64).unwrap_or(1.0);
                let vy = v.get("vy").and_then(Value::as_f64).unwrap_or(1.0);
                let w = v.get("w").and_then(Value::as_f64).unwrap_or(1.0);
                if vx == 0.0 && vy == 0.0 && w == 0.0 {
                    stopped_in_ms = Some(t_disconnect.elapsed().as_millis());
                    break;
                }
            }
        }
    }

    let ms = stopped_in_ms.expect("watchdog must send vel(0,0,0) on WS disconnect");
    println!("[Acceptance #2] Watchdog stop latency on WS disconnect: {ms} ms (limit <= 400 ms)");
    assert!(ms <= 400, "watchdog took {ms}ms (> 400ms)");
}

#[tokio::test]
async fn test_criterion_3_cliff_override_sub_5ms() {
    let mock_sim = UdpSocket::bind("127.0.0.1:0").await.unwrap();
    let sim_addr = mock_sim.local_addr().unwrap();
    let gw = start_gateway(make_test_cfg(
        sim_addr,
        "http://127.0.0.1:1/capture".into(),
        "http://127.0.0.1:1/stream".into(),
    ))
    .await
    .unwrap();

    let ws_url = format!("ws://{}", gw.ws_addr);
    let (mut ws, _) = connect_async(&ws_url).await.unwrap();

    ws.send(Message::Text(
        r#"{"type":"visual_nav_start","mode":"track_bbox","target_norm_xy":[0.5,0.5],"stop_y_bottom":0.85,"timeout_ms":10000,"target":"sim"}"#
            .into(),
    ))
    .await
    .unwrap();

    // Wait for initial tracking status
    loop {
        let msg = tokio::time::timeout(Duration::from_millis(500), ws.next())
            .await
            .unwrap()
            .unwrap()
            .unwrap();
        if let Message::Text(txt) = msg {
            if txt.contains("tracking") {
                break;
            }
        }
    }

    // Drain any buffered non-zero vel packets before cliff trigger
    let mut buf = [0u8; 2048];
    while let Ok(Ok(_)) =
        tokio::time::timeout(Duration::from_millis(60), mock_sim.recv_from(&mut buf)).await
    {}

    // Inject signed cliff_alert from mock_sim
    let cliff_pkt = sign_robot_event("cliff_alert", "cliff_now_1", 10);
    let t_cliff = Instant::now();
    mock_sim.send_to(&cliff_pkt, gw.udp_addr).await.unwrap();

    let mut aborted_elapsed_us: Option<u128> = None;
    let evt_deadline = Instant::now() + Duration::from_millis(200);
    while Instant::now() < evt_deadline {
        if let Ok(Some(Ok(Message::Text(txt)))) =
            tokio::time::timeout(Duration::from_millis(50), ws.next()).await
        {
            if txt.contains("aborted_cliff") {
                aborted_elapsed_us = Some(t_cliff.elapsed().as_micros());
                break;
            }
        }
    }
    let us = aborted_elapsed_us.expect("WS client must receive aborted_cliff event");
    println!(
        "[Acceptance #3] Cliff override WS aborted_cliff latency: {:.3} ms ({} us, limit < 5 ms)",
        (us as f64) / 1000.0,
        us
    );
    assert!(us < 5000, "cliff override took {us} us (>= 5000 us)");

    // Confirm 3 emergency brake vel(0,0,0) packets arrived at mock_sim
    let mut zero_brakes = 0usize;
    let udp_deadline = Instant::now() + Duration::from_millis(150);
    while Instant::now() < udp_deadline && zero_brakes < 3 {
        if let Ok(Ok((n, _))) =
            tokio::time::timeout(Duration::from_millis(30), mock_sim.recv_from(&mut buf)).await
        {
            let v: Value = serde_json::from_slice(&buf[..n]).unwrap();
            if v.get("cmd").and_then(Value::as_str) == Some("vel")
                && v.get("vx").and_then(Value::as_f64) == Some(0.0)
                && v.get("vy").and_then(Value::as_f64) == Some(0.0)
                && v.get("w").and_then(Value::as_f64) == Some(0.0)
            {
                zero_brakes += 1;
            }
        }
    }
    assert!(
        zero_brakes >= 3,
        "expected >= 3 zero-brake UDP packets on cliff_alert, got {zero_brakes}"
    );

    // Confirm forward velocity (vy > 0) is blocked during the 1.5s lockout
    ws.send(Message::Text(
        r#"{"type":"cmd_vel","vx":0.0,"vy":0.2,"omega":0.0,"duration_ms":500,"target":"sim"}"#
            .into(),
    ))
    .await
    .unwrap();
    let err_msg = tokio::time::timeout(Duration::from_millis(200), ws.next())
        .await
        .unwrap()
        .unwrap()
        .unwrap();
    let err_txt = err_msg.into_text().unwrap();
    assert!(
        err_txt.contains("cliff_lockout_active"),
        "expected cliff_lockout_active error, got: {err_txt}"
    );
}

fn generate_test_vga_jpeg() -> Vec<u8> {
    let w = 640u16;
    let h = 480u16;
    let mut rgb = Vec::with_capacity((w as usize) * (h as usize) * 3);
    for y in 0..h {
        for x in 0..w {
            let r = ((u32::from(x) * 255) / u32::from(w)) as u8;
            let g = ((u32::from(y) * 255) / u32::from(h)) as u8;
            let b = ((x ^ y) & 0xFF) as u8;
            rgb.push(r);
            rgb.push(g);
            rgb.push(b);
        }
    }
    let mut jpeg = Vec::with_capacity(64 * 1024);
    let encoder = Encoder::new(&mut jpeg, 80);
    encoder
        .encode(&rgb, w, h, ColorType::Rgb)
        .expect("encode 640x480 JPEG");
    jpeg
}

fn current_process_cpu_ns() -> u64 {
    use windows_sys::Win32::Foundation::FILETIME;
    use windows_sys::Win32::System::Threading::{GetCurrentProcess, GetProcessTimes};

    let mut creation = FILETIME {
        dwLowDateTime: 0,
        dwHighDateTime: 0,
    };
    let mut exit = FILETIME {
        dwLowDateTime: 0,
        dwHighDateTime: 0,
    };
    let mut kernel = FILETIME {
        dwLowDateTime: 0,
        dwHighDateTime: 0,
    };
    let mut user = FILETIME {
        dwLowDateTime: 0,
        dwHighDateTime: 0,
    };
    // SAFETY: GetCurrentProcess returns a valid pseudo-handle and all 4 FILETIME out-pointers are valid stack variables.
    let ok = unsafe {
        GetProcessTimes(
            GetCurrentProcess(),
            &mut creation,
            &mut exit,
            &mut kernel,
            &mut user,
        )
    };
    if ok == 0 {
        return 0;
    }
    let k_100ns = ((kernel.dwHighDateTime as u64) << 32) | (kernel.dwLowDateTime as u64);
    let u_100ns = ((user.dwHighDateTime as u64) << 32) | (user.dwLowDateTime as u64);
    (k_100ns + u_100ns) * 100
}

#[tokio::test]
async fn test_criterion_4_mjpeg_640x480_15fps_cpu_under_3pct() {
    let jpeg = generate_test_vga_jpeg();
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let cam_addr = listener.local_addr().unwrap();

    let total_frames = 45u64; // 3.0s at 15 FPS
    let jpeg_clone = jpeg.clone();
    tokio::spawn(async move {
        if let Ok((mut stream, _)) = listener.accept().await {
            let mut req_buf = [0u8; 1024];
            let _ = tokio::io::AsyncReadExt::read(&mut stream, &mut req_buf).await;
            let hdr = concat!(
                "HTTP/1.1 200 OK\r\n",
                "Content-Type: multipart/x-mixed-replace;boundary=123456789000000000000987654321\r\n",
                "Connection: close\r\n\r\n"
            );
            let _ = stream.write_all(hdr.as_bytes()).await;

            let mut ticker = tokio::time::interval(Duration::from_micros(66_667));
            for _ in 0..total_frames {
                ticker.tick().await;
                let part_hdr = format!(
                    "\r\n--123456789000000000000987654321\r\nContent-Type: image/jpeg\r\nContent-Length: {}\r\n\r\n",
                    jpeg_clone.len()
                );
                if stream.write_all(part_hdr.as_bytes()).await.is_err() {
                    break;
                }
                if stream.write_all(&jpeg_clone).await.is_err() {
                    break;
                }
            }
        }
    });

    let cam = CamClient::new(
        format!("http://{cam_addr}/capture"),
        format!("http://{cam_addr}/stream"),
    );

    let cpu_before = current_process_cpu_ns();
    let wall_start = Instant::now();
    let timeout_dur = if cfg!(debug_assertions) {
        Duration::from_secs(15)
    } else {
        Duration::from_secs(6)
    };
    let stats = cam
        .consume_mjpeg_stream(Some(total_frames), Some(timeout_dur), |frame| {
            assert_eq!(frame.width, 640);
            assert_eq!(frame.height, 480);
            assert_eq!(frame.rgb.len(), 640 * 480 * 3);
        })
        .await
        .expect("MJPEG stream decode must succeed");
    let wall_ns = wall_start.elapsed().as_nanos().max(1) as f64;
    let cpu_delta_ns = current_process_cpu_ns().saturating_sub(cpu_before) as f64;
    let logical_cpus = std::thread::available_parallelism()
        .map(|n| n.get() as f64)
        .unwrap_or(1.0);
    let cpu_pct = (cpu_delta_ns / (wall_ns * logical_cpus)) * 100.0;
    let avg_decode_ms =
        (stats.total_decode_us as f64) / (stats.frames_decoded.max(1) as f64) / 1000.0;

    println!(
        "[Acceptance #4] Decoded {} frames (640x480 @ 15 FPS): avg_decode={:.3} ms/frame, process_cpu={:.3}% (cores={})",
        stats.frames_decoded, avg_decode_ms, cpu_pct, logical_cpus
    );
    assert_eq!(stats.frames_decoded, total_frames);
    assert_eq!(stats.last_width, 640);
    assert_eq!(stats.last_height, 480);

    // Enforce strict < 3% CPU & < 5ms decode/frame threshold in release builds
    #[cfg(not(debug_assertions))]
    {
        assert!(
            cpu_pct < 3.0,
            "release CPU usage {cpu_pct:.3}% exceeded 3.0% limit"
        );
        assert!(
            avg_decode_ms < 5.0,
            "average zune-jpeg decode {avg_decode_ms:.3} ms exceeded 5.0 ms"
        );
    }
}
