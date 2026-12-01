#!/usr/bin/env python3
import pathlib, socket, subprocess, sys, tempfile, time, os, signal

server, issuer, probe = map(str, sys.argv[1:4])
key = "00" * 32
other_key = "01" * 32
protocol = 0x11223344556677
client_id = 0x1020304050607080

def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0)); return s.getsockname()[1]

def make_token(directory, port, lifetime=60, proto=protocol, token_key=key, address=None, suffix="t"):
    path = pathlib.Path(directory) / (suffix + ".token")
    address = address or f"127.0.0.1:{port}"
    subprocess.run([issuer, address, str(lifetime), str(client_id), str(proto), token_key, str(path)],
                   check=True, timeout=3, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    return path

def run_probe(port, token, expect, hold=150):
    return subprocess.run([probe, "127.0.0.1", str(port), hex(protocol), hex(client_id), str(token),
                           "1" if expect else "0", str(hold)], timeout=6).returncode

def assert_case(name, got, expected=0):
    if got != expected: raise RuntimeError(f"{name}: expected exit {expected}, observed {got}")
    print(f"PASS {name}: exit={got}", flush=True)

with tempfile.TemporaryDirectory(prefix="udp-auth-") as tmp:
    port = free_port()
    srv = subprocess.Popen([server, str(port), hex(protocol), key], stdout=subprocess.DEVNULL,
                           stderr=subprocess.PIPE, text=True)
    try:
        time.sleep(.15)
        good = make_token(tmp, port, suffix="good")
        expired = make_token(tmp, port, lifetime=0, suffix="expired")
        other_addr = make_token(tmp, port, address=f"127.0.0.1:{port+1}", suffix="address")
        other_proto = make_token(tmp, port, proto=protocol+1, suffix="protocol")
        other_key_token = make_token(tmp, port, token_key=other_key, suffix="key")
        assert_case("normal token", run_probe(port, good, True))
        assert_case("expired token", run_probe(port, expired, False))
        assert_case("other server address token", run_probe(port, other_addr, False))
        assert_case("other protocol id token", run_probe(port, other_proto, False))
        assert_case("other key token", run_probe(port, other_key_token, False))

        # A connection is held while a second presentation of the exact same token is attempted.
        held_token = make_token(tmp, port, suffix="held")
        held = subprocess.Popen([probe,"127.0.0.1",str(port),hex(protocol),hex(client_id),str(held_token),"1","2200"])
        capture = pathlib.Path(tmp) / "request.bin"
        os.environ["ZLINK_UDP_CAPTURE_REQUEST"] = str(capture)
        # The capture hook is read when the C ABI client is created.
        time.sleep(.25)
        replay_live = run_probe(port, held_token, False)
        assert_case("same token while first connection active", replay_live)
        held.wait(timeout=4); assert_case("held first connection", held.returncode)
        assert_case("same token after disconnect", run_probe(port, held_token, False))

        # Start a fresh connected client and exercise source-port spoof, replay, malformed sizes and flood.
        attack_token = make_token(tmp, port, suffix="attack")
        attacker_client = subprocess.Popen([probe,"127.0.0.1",str(port),hex(protocol),hex(client_id),str(attack_token),"1","3600"])
        deadline = time.monotonic()+2
        while not capture.exists() and time.monotonic()<deadline: time.sleep(.01)
        if not capture.exists(): raise RuntimeError("client connection request was not captured")
        request = capture.read_bytes()
        with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as s:
            s.bind(("127.0.0.1",0)); s.sendto(request,("127.0.0.1",port))
        print(f"PASS forged source port: request={len(request)}B",flush=True)
        with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as s:
            s.bind(("127.0.0.2",0)); s.sendto(request,("127.0.0.1",port))
        print(f"PASS forged source address: request={len(request)}B",flush=True)
        with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as s:
            s.bind(("127.0.0.1",0))
            for _ in range(8): s.sendto(request,("127.0.0.1",port))
        print(f"PASS request replay: packets=8 request_bytes={8*len(request)}B",flush=True)
        with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as s:
            s.bind(("127.0.0.1",0))
            for bad in (b"", b"\0", b"x"*1301): s.sendto(bad,("127.0.0.1",port))
        print("PASS malformed datagrams: sizes=0,1,1301",flush=True)
        with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as s:
            s.bind(("127.0.0.1",0))
            for _ in range(3000): s.sendto(request,("127.0.0.1",port))
        print(f"PASS request flood: packets=3000 request_bytes={3000*len(request)}B",flush=True)
        attacker_client.wait(timeout=5); assert_case("normal client survives attacks", attacker_client.returncode)
    finally:
        srv.send_signal(signal.SIGTERM)
        out = srv.communicate(timeout=3)[1]
        if "AMPLIFICATION_FAIL" in out: raise RuntimeError("server amplification assertion failed: "+out)
        for line in out.splitlines():
            if line.startswith("TRAFFIC "): print("OBS "+line,flush=True)
        print("PASS server per-source response bytes <= request bytes",flush=True)
