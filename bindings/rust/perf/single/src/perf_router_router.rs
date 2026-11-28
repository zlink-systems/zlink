//! Single ROUTER/ROUTER throughput/latency benchmark.

mod common;
mod one_way;

use std::time::Duration;
use zlink::{Message, Received, RoutingId, SubmitResult};

fn main() {
    let config = common::PerfConfig::from_env_and_args();
    let Some(bind_endpoint) = common::resolve_endpoint_or_emit_unsupported(
        "ROUTER_ROUTER",
        &config.transport,
        "router-router",
    ) else {
        return;
    };

    let ctx = common::perf_context();
    let receiver = ctx.create_router_socket().expect("receiver");
    let sender = ctx.create_router_socket().expect("sender");
    // Match C perf: numeric socket HWM remains behind the manual-override gate.
    common::apply_single_hwm(&receiver);
    common::apply_single_hwm(&sender);
    sender
        .common_options()
        .set_send_timeout(common::resolve_single_send_timeout())
        .expect("sender send timeout");
    // PERF_SINGLE_TEST_POLICY § 1.4: receiver blocks on `recv()` until the
    // wire-level stop token arrives, so no recv timeout is needed.

    let sender_rid = RoutingId::from(b"perf-rr-sender");
    sender.set_routing_id(&sender_rid).expect("set rid");
    let receiver_rid = RoutingId::from(b"perf-rr-receiver");
    receiver.set_routing_id(&receiver_rid).expect("set rid");
    receiver
        .router_options()
        .set_mandatory(true)
        .expect("receiver mandatory");
    sender
        .router_options()
        .set_mandatory(true)
        .expect("sender mandatory");
    sender
        .router_options()
        .set_connect_routing_id(&receiver_rid)
        .expect("connect rid");

    if matches!(config.transport.as_str(), "tls" | "wss") {
        let tls = common::resolve_perf_tls_paths().expect("TLS certs not found");
        common::setup_raw_tls_server(&receiver, &tls).expect("receiver tls");
        common::setup_raw_tls_client(&sender, &tls).expect("sender tls");
    }

    let mut receiver_mon = common::open_ready_monitor(&receiver).expect("receiver monitor");
    let mut mon = common::open_ready_monitor(&sender).expect("monitor");
    if let Err(err) = receiver.bind(&bind_endpoint) {
        if common::handle_transport_setup_error("ROUTER_ROUTER", &config.transport, "bind", err) {
            return;
        }
        panic!("bind: {err}");
    }
    let endpoint = receiver.last_endpoint().unwrap_or(bind_endpoint);
    if let Err(err) = sender.connect(&endpoint) {
        if common::handle_transport_setup_error("ROUTER_ROUTER", &config.transport, "connect", err)
        {
            return;
        }
        panic!("connect: {err}");
    }
    let ready_timeout = common::resolve_single_ready_timeout();
    let target = receiver_rid.clone();
    common::wait_monitor_ready(&mut receiver_mon, ready_timeout, "router-router receiver");
    common::wait_monitor_ready(&mut mon, ready_timeout, "router-router sender");
    receiver_mon.close().expect("close receiver_mon monitor");
    mon.close().expect("close mon monitor");
    sender
        .send(&target)
        .message(Message::try_from(b"PING").expect("router ping"))
        .submit_sync()
        .expect("router handshake send");
    let mut handshake = zlink::Received::empty();
    if let Err(err) = receiver.recv(&mut handshake, zlink::RecvFlags::NONE) {
        panic!("receiver handshake recv: {err}");
    }
    let reply_rid = handshake
        .routing_id()
        .expect("receiver handshake rid")
        .clone();
    assert_eq!(handshake.parts()[0].as_bytes(), b"PING");
    receiver
        .send(&reply_rid)
        .message(Message::try_from(b"PONG").expect("router pong"))
        .submit_sync()
        .expect("receiver handshake reply");
    let mut handshake_reply = zlink::Received::empty();
    if let Err(err) = sender.recv(&mut handshake_reply, zlink::RecvFlags::NONE) {
        panic!("sender handshake recv: {err}");
    }
    assert_eq!(handshake_reply.parts()[0].as_bytes(), b"PONG");

    let collector = common::MetricCollector::new();
    let stats = collector.shared();

    let active = Duration::from_secs(config.duration_seconds);
    let active_deadline = common::now_ns() + active.as_nanos() as u64;
    let send_target = target.clone();
    let send_thread = std::thread::spawn(move || {
        common::send_loop(
            active_deadline,
            config.size,
            common::PHASE_ACTIVE,
            |msg| match perf_submit_measurement!(sender.send(&send_target), msg) {
                Ok(()) => true,
                Err(err) if err.code() == SubmitResult::NotConnected => false,
                Err(err) if common::is_single_send_retry_error(&err) => false,
                Err(err) => panic!("active send: {err}"),
            },
        );
        common::send_stop_token(|msg| {
            sender
                .send(&send_target)
                .message(msg)
                .submit_sync()
                .map(|()| true)
        });
        sender
    });

    let mut received = Received::empty();
    one_way::recv_until_stop(&receiver, || {
        match receiver.recv(&mut received, zlink::RecvFlags::DONT_WAIT) {
            Ok(true) => {
                let data = match one_way::classify(received.parts()) {
                    one_way::Content::Payload(data) => data,
                    one_way::Content::Stop => return one_way::RecvStep::Stop,
                };
                common::handle_recv(data, config.size, &stats, active_deadline);
                one_way::RecvStep::Payload
            }
            Ok(false) => one_way::RecvStep::Empty,
            Err(err) => panic!("router-router receiver recv failed: {err}"),
        }
    });
    let _sender = send_thread.join().expect("sender thread");

    let result = collector.finish();
    common::print_result(
        "ROUTER_ROUTER",
        &config.transport,
        config.size,
        config.duration_seconds,
        &result,
    );
}
