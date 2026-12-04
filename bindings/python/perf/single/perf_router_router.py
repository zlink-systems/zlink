import sys
import threading
import time

import zlink

from perf_common import (
    STOP_TOKEN,
    apply_single_socket_options,
    benchmark_run_id,
    configure_single_tls_client,
    configure_single_tls_server,
    new_payload,
    parse_single_args,
    perf_context,
    poll_idle_ms,
    print_result_lines,
    new_single_latency_sampler,
    run_one_way_receiver,
    result_metrics,
    resolve_single_endpoint,
    resolve_single_connect_ready_timeout_ms,
    stamp_single_payload,
    send_one_way_sync,
    wait_monitor_event,
)


def _send_router_stop_token(router, dest_routing_id):
    """PERF_SINGLE_TEST_POLICY § 1.4 wire-level shutdown signal.

    Router-router uses the synchronous public send terminal; the stop token is a
    single payload frame addressed to the peer.
    """

    deadline = time.perf_counter() + 10.0
    while True:
        try:
            router.send(dest_routing_id).message(STOP_TOKEN).submit_sync()
            return
        except zlink.SubmitError as exc:
            if exc.result not in (
                zlink.SubmitResult.BACKPRESSURED,
                zlink.SubmitResult.NOT_CONNECTED,
            ):
                raise
            if time.perf_counter() >= deadline:
                raise TimeoutError("router-router stop token send timed out") from exc
            poll_idle_ms(1)


def _router_router_handshake(client, server, *, timeout_ms):
    deadline = time.perf_counter() + timeout_ms / 1000
    poller, events = zlink.create_poller(), zlink.create_poll_events(1)
    poller.add_socket(server, zlink.PollEventFlag.POLLIN, 0)
    try:
        while time.perf_counter() < deadline:
            try:
                client.send(b"SERVER").message(b"PING").submit_sync()
            except zlink.SubmitError as exc:
                if exc.result not in (
                    zlink.SubmitResult.BACKPRESSURED,
                    zlink.SubmitResult.NOT_CONNECTED,
                ):
                    raise
            if not poller.wait(events, 10):
                continue
            request = zlink.create_received()
            try:
                if not server.recv_into(request, flags=zlink.RecvFlags.DONT_WAIT):
                    continue
                if (
                    request.routing_id is None
                    or len(request.parts) != 1
                    or request.parts[0].data != b"PING"
                ):
                    continue
                server.send(request.routing_id).message(b"PONG").submit_sync()
                response = zlink.create_received()
                try:
                    if client.recv_into(response, flags=zlink.RecvFlags.NONE):
                        if (
                            len(response.parts) == 1
                            and response.parts[0].data == b"PONG"
                        ):
                            return
                finally:
                    response.close()
            finally:
                request.close()
        raise RuntimeError("router-router PING/PONG readiness handshake timed out")
    finally:
        poller.close()


def main(argv=None):
    args = parse_single_args(argv or sys.argv[1:], pattern="router_router")
    run_id = benchmark_run_id()
    latency_sampler = new_single_latency_sampler()
    received = 0
    payload = new_payload(args.msg_size)

    def send_loop(router, active_end):
        # Core owns blocking HWM admission on this dedicated sender thread.
        stamp = stamp_single_payload
        perf_counter = time.perf_counter
        seq = 1
        while perf_counter() < active_end:
            sent = send_one_way_sync(
                router, stamp(payload, run_id, seq), routing_id=b"SERVER"
            )
            if sent:
                seq += 1
        _send_router_stop_token(router, b"SERVER")

    with perf_context() as ctx:
        with zlink.create_router_socket(ctx) as server:
            with zlink.create_router_socket(ctx) as client:
                server.set_routing_id(b"SERVER")
                client.set_routing_id(b"CLIENT")
                client.router_options.connect_routing_id = b"SERVER"
                client.router_options.mandatory = True
                server.router_options.mandatory = True
                endpoint = resolve_single_endpoint(args.transport, "router-router")
                apply_single_socket_options(server, client)
                configure_single_tls_server(server, args.transport)
                configure_single_tls_client(client, args.transport)
                with client.monitor_open(zlink.MonitorEventMask.CONNECTION_READY) as monitor:
                    server.bind(endpoint)
                    client.connect(endpoint)
                    wait_monitor_event(
                        monitor,
                        zlink.MonitorEventMask.CONNECTION_READY,
                        timeout_ms=resolve_single_connect_ready_timeout_ms(),
                    )

                _router_router_handshake(
                    client,
                    server,
                    timeout_ms=resolve_single_connect_ready_timeout_ms(),
                )

                active_end = time.perf_counter() + args.duration
                sender = threading.Thread(
                    target=send_loop, args=(client, active_end), daemon=True
                )
                sender.start()
                # C perf_router_router.cpp run_active_phase receiver.
                received = run_one_way_receiver(
                    server,
                    method="recv",
                    msg_size=args.msg_size,
                    run_id=run_id,
                    active_end=active_end,
                    received=received,
                    latency_sampler=latency_sampler,
                )

                sender.join()
                if received == 0:
                    raise RuntimeError(
                        "router-router benchmark did not receive any active message"
                    )
                metrics = result_metrics(
                    count=received,
                    msg_size=args.msg_size,
                    elapsed_s=args.duration,
                    latency_sampler=latency_sampler,
                )
                print_result_lines("ROUTER_ROUTER", args.transport, args.msg_size, metrics)


if __name__ == "__main__":
    main()
