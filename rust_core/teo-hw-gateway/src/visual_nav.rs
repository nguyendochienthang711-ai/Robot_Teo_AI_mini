use crate::protocol::{now_ms, ServerEvent, Target};
use crate::udp_bridge::{CliffSignal, UdpBridge};
use std::sync::Arc;
use std::time::{Duration, Instant};
use tokio::sync::{broadcast, mpsc};
use tracing::{info, warn};

const TICK_INTERVAL: Duration = Duration::from_millis(50); // 20 Hz Kiwi Drive loop
const DEADMAN_TTL_MS: u64 = 400;
const CLIFF_LOCKOUT_DURATION: Duration = Duration::from_millis(1500);
const SMOOTH_ALPHA: f64 = 0.15;
const MAX_LINEAR_MPS: f64 = 0.5;
const MAX_OMEGA_RPS: f64 = 3.0;
const MAX_BASE_DURATION_MS: u64 = 3000;
const MIN_BASE_DURATION_MS: u64 = 50;

#[derive(Debug)]
pub enum NavControlMsg {
    CmdVel {
        conn_id: u64,
        vx: f64,
        vy: f64,
        omega: f64,
        duration_ms: u64,
        target: Target,
    },
    VisualNavStart {
        conn_id: u64,
        mode: String,
        target_norm_xy: [f64; 2],
        bbox_norm: Option<[f64; 4]>,
        stop_y_bottom: f64,
        timeout_ms: u64,
        target: Target,
    },
    VisualNavStop {
        reason: String,
    },
    ClientDisconnected {
        conn_id: u64,
    },
}

#[derive(Debug, Clone)]
enum ActiveMode {
    Idle,
    ManualVel {
        owner_conn_id: u64,
        target_vx: f64,
        target_vy: f64,
        target_omega: f64,
        expires_at: Instant,
        target: Target,
    },
    Tracking {
        owner_conn_id: u64,
        _mode: String,
        target_norm_xy: [f64; 2],
        bbox_norm: Option<[f64; 4]>,
        stop_y_bottom: f64,
        started_at: Instant,
        expires_at: Instant,
        target: Target,
    },
}

struct NavRuntime {
    mode: ActiveMode,
    smoothed_vx: f64,
    smoothed_vy: f64,
    smoothed_omega: f64,
    cliff_block_until: Option<Instant>,
}

impl NavRuntime {
    fn new() -> Self {
        Self {
            mode: ActiveMode::Idle,
            smoothed_vx: 0.0,
            smoothed_vy: 0.0,
            smoothed_omega: 0.0,
            cliff_block_until: None,
        }
    }

    fn zero_smoothed(&mut self) {
        self.smoothed_vx = 0.0;
        self.smoothed_vy = 0.0;
        self.smoothed_omega = 0.0;
    }

    fn is_cliff_locked(&self) -> bool {
        self.cliff_block_until
            .is_some_and(|until| Instant::now() < until)
    }

    fn current_target(&self) -> Target {
        match &self.mode {
            ActiveMode::Idle => Target::Sim,
            ActiveMode::ManualVel { target, .. } | ActiveMode::Tracking { target, .. } => *target,
        }
    }

    fn owner_conn_id(&self) -> Option<u64> {
        match &self.mode {
            ActiveMode::Idle => None,
            ActiveMode::ManualVel { owner_conn_id, .. }
            | ActiveMode::Tracking { owner_conn_id, .. } => Some(*owner_conn_id),
        }
    }
}

/// Spawn the 20 Hz Visual Servoing & Safety Watchdog loop.
pub fn spawn_visual_nav_loop(
    udp: Arc<UdpBridge>,
    event_tx: broadcast::Sender<ServerEvent>,
    mut nav_rx: mpsc::UnboundedReceiver<NavControlMsg>,
    mut cliff_rx: mpsc::UnboundedReceiver<CliffSignal>,
) {
    tokio::spawn(async move {
        let mut rt = NavRuntime::new();
        let mut tick = tokio::time::interval(TICK_INTERVAL);
        tick.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);

        loop {
            tokio::select! {
                biased;

                // Highest priority: hardware/sim IR cliff override (< 5ms response)
                Some(cliff) = cliff_rx.recv() => {
                    let elapsed_ms = match &rt.mode {
                        ActiveMode::Tracking { started_at, .. } => started_at.elapsed().as_millis() as u64,
                        _ => 0,
                    };
                    let target = rt.current_target();
                    rt.mode = ActiveMode::Idle;
                    rt.zero_smoothed();
                    rt.cliff_block_until = Some(Instant::now() + CLIFF_LOCKOUT_DURATION);

                    udp.emergency_brake_3x(target).await;

                    let _ = event_tx.send(ServerEvent::NavStatus {
                        state: "aborted_cliff".to_string(),
                        reason: format!("cliff_alert:{}:mask_{}", cliff.source, cliff.sensor_mask),
                        elapsed_ms,
                        ts_ms: now_ms(),
                    });
                    warn!(source = %cliff.source, mask = cliff.sensor_mask, "Cliff override engaged: 3x brake + 1.5s lockout");
                }

                // Client commands & WS disconnect dead-man switch
                Some(msg) = nav_rx.recv() => {
                    handle_nav_msg(&mut rt, msg, &udp, &event_tx).await;
                }

                // Steady 20 Hz Kiwi Drive control & timeout watchdog
                _ = tick.tick() => {
                    step_control_tick(&mut rt, &udp, &event_tx).await;
                }
            }
        }
    });
}

async fn handle_nav_msg(
    rt: &mut NavRuntime,
    msg: NavControlMsg,
    udp: &UdpBridge,
    event_tx: &broadcast::Sender<ServerEvent>,
) {
    match msg {
        NavControlMsg::CmdVel {
            conn_id,
            vx,
            vy,
            omega,
            duration_ms,
            target,
        } => {
            let safe_vx = clamp_finite(vx, -MAX_LINEAR_MPS, MAX_LINEAR_MPS);
            let safe_vy = clamp_finite(vy, -MAX_LINEAR_MPS, MAX_LINEAR_MPS);
            let safe_w = clamp_finite(omega, -MAX_OMEGA_RPS, MAX_OMEGA_RPS);

            if safe_vy > 0.0 && rt.is_cliff_locked() {
                let _ = event_tx.send(ServerEvent::Error {
                    error: "cliff_lockout_active: forward velocity blocked for 1.5s".to_string(),
                    ts_ms: now_ms(),
                });
                return;
            }

            let clamped_dur = duration_ms.clamp(MIN_BASE_DURATION_MS, MAX_BASE_DURATION_MS);
            if safe_vx == 0.0 && safe_vy == 0.0 && safe_w == 0.0 {
                rt.mode = ActiveMode::Idle;
                rt.zero_smoothed();
                let _ = udp.send_vel(0.0, 0.0, 0.0, DEADMAN_TTL_MS, target).await;
                return;
            }

            rt.mode = ActiveMode::ManualVel {
                owner_conn_id: conn_id,
                target_vx: safe_vx,
                target_vy: safe_vy,
                target_omega: safe_w,
                expires_at: Instant::now() + Duration::from_millis(clamped_dur),
                target,
            };

            // Emit immediately on command receipt so first packet latency is sub-millisecond.
            rt.smoothed_vx += (safe_vx - rt.smoothed_vx) * SMOOTH_ALPHA;
            rt.smoothed_vy += (safe_vy - rt.smoothed_vy) * SMOOTH_ALPHA;
            rt.smoothed_omega += (safe_w - rt.smoothed_omega) * SMOOTH_ALPHA;
            if let Err(err) = udp
                .send_vel(
                    rt.smoothed_vx,
                    rt.smoothed_vy,
                    rt.smoothed_omega,
                    DEADMAN_TTL_MS,
                    target,
                )
                .await
            {
                let _ = event_tx.send(ServerEvent::Error {
                    error: err,
                    ts_ms: now_ms(),
                });
            }
        }
        NavControlMsg::VisualNavStart {
            conn_id,
            mode,
            target_norm_xy,
            bbox_norm,
            stop_y_bottom,
            timeout_ms,
            target,
        } => {
            if rt.is_cliff_locked() {
                let _ = event_tx.send(ServerEvent::Error {
                    error: "cliff_lockout_active: cannot start visual_nav during 1.5s lockout"
                        .to_string(),
                    ts_ms: now_ms(),
                });
                return;
            }
            let now = Instant::now();
            let timeout = Duration::from_millis(timeout_ms.clamp(500, 60_000));
            rt.mode = ActiveMode::Tracking {
                owner_conn_id: conn_id,
                _mode: mode,
                target_norm_xy,
                bbox_norm,
                stop_y_bottom: clamp_finite(stop_y_bottom, 0.1, 1.0),
                started_at: now,
                expires_at: now + timeout,
                target,
            };
            let _ = event_tx.send(ServerEvent::NavStatus {
                state: "tracking".to_string(),
                reason: "started".to_string(),
                elapsed_ms: 0,
                ts_ms: now_ms(),
            });
            info!(conn_id, "Visual servoing started");
        }
        NavControlMsg::VisualNavStop { reason } => {
            let target = rt.current_target();
            let elapsed_ms = match &rt.mode {
                ActiveMode::Tracking { started_at, .. } => started_at.elapsed().as_millis() as u64,
                _ => 0,
            };
            rt.mode = ActiveMode::Idle;
            rt.zero_smoothed();
            let _ = udp.send_vel(0.0, 0.0, 0.0, DEADMAN_TTL_MS, target).await;
            let _ = event_tx.send(ServerEvent::NavStatus {
                state: "stopped".to_string(),
                reason,
                elapsed_ms,
                ts_ms: now_ms(),
            });
        }
        NavControlMsg::ClientDisconnected { conn_id } => {
            if rt.owner_conn_id() == Some(conn_id) {
                let target = rt.current_target();
                let elapsed_ms = match &rt.mode {
                    ActiveMode::Tracking { started_at, .. } => {
                        started_at.elapsed().as_millis() as u64
                    }
                    _ => 0,
                };
                rt.mode = ActiveMode::Idle;
                rt.zero_smoothed();
                let _ = udp.send_vel(0.0, 0.0, 0.0, DEADMAN_TTL_MS, target).await;
                let _ = event_tx.send(ServerEvent::NavStatus {
                    state: "stopped".to_string(),
                    reason: "watchdog_ws_disconnect".to_string(),
                    elapsed_ms,
                    ts_ms: now_ms(),
                });
                info!(
                    conn_id,
                    "Dead-man switch triggered on WS disconnect: vel(0,0,0) sent"
                );
            }
        }
    }
}

async fn step_control_tick(
    rt: &mut NavRuntime,
    udp: &UdpBridge,
    event_tx: &broadcast::Sender<ServerEvent>,
) {
    let now = Instant::now();

    match &rt.mode {
        ActiveMode::Idle => {}
        ActiveMode::ManualVel {
            target_vx,
            target_vy,
            target_omega,
            expires_at,
            target,
            ..
        } => {
            let tgt = *target;
            if now >= *expires_at {
                rt.mode = ActiveMode::Idle;
                rt.zero_smoothed();
                let _ = udp.send_vel(0.0, 0.0, 0.0, DEADMAN_TTL_MS, tgt).await;
                return;
            }
            let cmd_vy = if *target_vy > 0.0 && rt.is_cliff_locked() {
                0.0
            } else {
                *target_vy
            };
            rt.smoothed_vx += (*target_vx - rt.smoothed_vx) * SMOOTH_ALPHA;
            rt.smoothed_vy += (cmd_vy - rt.smoothed_vy) * SMOOTH_ALPHA;
            rt.smoothed_omega += (*target_omega - rt.smoothed_omega) * SMOOTH_ALPHA;
            let _ = udp
                .send_vel(
                    rt.smoothed_vx,
                    rt.smoothed_vy,
                    rt.smoothed_omega,
                    DEADMAN_TTL_MS,
                    tgt,
                )
                .await;
        }
        ActiveMode::Tracking {
            target_norm_xy,
            bbox_norm,
            stop_y_bottom,
            started_at,
            expires_at,
            target,
            ..
        } => {
            let tgt = *target;
            let elapsed_ms = started_at.elapsed().as_millis() as u64;
            if now >= *expires_at {
                rt.mode = ActiveMode::Idle;
                rt.zero_smoothed();
                let _ = udp.send_vel(0.0, 0.0, 0.0, DEADMAN_TTL_MS, tgt).await;
                let _ = event_tx.send(ServerEvent::NavStatus {
                    state: "aborted_timeout".to_string(),
                    reason: "timeout".to_string(),
                    elapsed_ms,
                    ts_ms: now_ms(),
                });
                return;
            }

            if let Some([_x1, _y1, _x2, y2]) = bbox_norm {
                if *y2 >= *stop_y_bottom {
                    rt.mode = ActiveMode::Idle;
                    rt.zero_smoothed();
                    let _ = udp.send_vel(0.0, 0.0, 0.0, DEADMAN_TTL_MS, tgt).await;
                    let _ = event_tx.send(ServerEvent::NavStatus {
                        state: "arrived".to_string(),
                        reason: "target_reached".to_string(),
                        elapsed_ms,
                        ts_ms: now_ms(),
                    });
                    return;
                }
            }

            let center_x = bbox_norm
                .map(|[x1, _y1, x2, _y2]| (x1 + x2) * 0.5)
                .unwrap_or(target_norm_xy[0]);
            let err_x = 0.5 - clamp_finite(center_x, 0.0, 1.0);
            let cmd_omega = clamp_finite(err_x * 1.8, -1.2, 1.2);
            let cmd_vx = clamp_finite(-err_x * 0.25, -0.2, 0.2);
            let cmd_vy = if rt.is_cliff_locked() { 0.0 } else { 0.18 };

            rt.smoothed_vx += (cmd_vx - rt.smoothed_vx) * SMOOTH_ALPHA;
            rt.smoothed_vy += (cmd_vy - rt.smoothed_vy) * SMOOTH_ALPHA;
            rt.smoothed_omega += (cmd_omega - rt.smoothed_omega) * SMOOTH_ALPHA;

            let _ = udp
                .send_vel(
                    rt.smoothed_vx,
                    rt.smoothed_vy,
                    rt.smoothed_omega,
                    DEADMAN_TTL_MS,
                    tgt,
                )
                .await;
        }
    }
}

fn clamp_finite(v: f64, min_v: f64, max_v: f64) -> f64 {
    if !v.is_finite() {
        return 0.0;
    }
    v.clamp(min_v, max_v)
}
