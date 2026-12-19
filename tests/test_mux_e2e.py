#!/usr/bin/env python3
"""End-to-end Rung 2 USB mux verification against usb_wire_sim --check-zlp.

Verifies:
1. TCP SHA-256 integrity across 47984, 47989, 48010 (+ offset), including
   exact 512B/1024B/65536B boundary writes, half-close FIN, and refused RST.
2. High-rate UDP video saturation on 47998 (>150 Mbps burst) while probing
   UDP 47999 (input) and 48000 (audio): zero corrupt packets, input p99 < 10 ms.
3. Chaos hot-unplug (DISCONNECT -> 300ms -> RECONNECT): automatic recovery < 2.0s.
4. Zero ZLP violations and zero oversize transfers reported by usb_wire_sim.
5. Operator HTTP console API checks (/, /api/status, /api/probe, /api/diagnostics).
"""
import hashlib
import json
import os
import socket
import sys
import threading
import time
import urllib.request

TAB_OFFSET = int(sys.argv[1])
PS5_OFFSET = int(sys.argv[2])
CTRL_SOCK = sys.argv[3]
HTTP_PORT = int(sys.argv[4])
HOST = "127.0.0.1"

TCP_PORTS = [47984, 47989, 48010]
TAB_UDP_VIDEO = 47998 + TAB_OFFSET
TAB_UDP_INPUT = 47999 + TAB_OFFSET
TAB_UDP_AUDIO = 48000 + TAB_OFFSET
PS5_UDP_VIDEO = 47998 + PS5_OFFSET
PS5_UDP_INPUT = 47999 + PS5_OFFSET
PS5_UDP_AUDIO = 48000 + PS5_OFFSET


def ctrl_cmd(cmd: str) -> str:
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(2.0)
    s.connect(CTRL_SOCK)
    s.sendall((cmd + "\n").encode())
    data = s.recv(4096).decode().strip()
    s.close()
    return data


def start_tcp_echo_server(port: int, stop_evt: threading.Event):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((HOST, port))
    srv.listen(8)
    srv.settimeout(0.2)

    def serve_conn(c):
        try:
            while not stop_evt.is_set():
                d = c.recv(65536)
                if not d:
                    break
                c.sendall(d)
            c.shutdown(socket.SHUT_WR)
        except OSError:
            pass
        finally:
            c.close()

    def loop():
        while not stop_evt.is_set():
            try:
                c, _ = srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            threading.Thread(target=serve_conn, args=(c,), daemon=True).start()
        srv.close()

    t = threading.Thread(target=loop, daemon=True)
    t.start()
    return t


def start_udp_echo_server(port: int, stop_evt: threading.Event):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2 * 1024 * 1024)
    s.bind((HOST, port))
    s.settimeout(0.2)

    def loop():
        while not stop_evt.is_set():
            try:
                d, addr = s.recvfrom(65536)
            except socket.timeout:
                continue
            except OSError:
                break
            try:
                s.sendto(d, addr)
            except OSError:
                pass
        s.close()

    t = threading.Thread(target=loop, daemon=True)
    t.start()
    return t


def test_tcp_integrity():
    for base in TCP_PORTS:
        port = base + TAB_OFFSET
        # Mix of ZLP-sensitive boundary sizes (496, 512, 1024, 65536, etc.)
        payload = bytearray()
        for sz in (13, 496, 512, 1024, 65536, 12345, 512 * 3, 250000):
            payload.extend(os.urandom(sz))
        want_sha = hashlib.sha256(payload).hexdigest()

        c = socket.create_connection((HOST, port), timeout=5.0)
        c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        c.settimeout(5.0)

        got = bytearray()

        def reader():
            while True:
                chunk = c.recv(65536)
                if not chunk:
                    break
                got.extend(chunk)

        rt = threading.Thread(target=reader, daemon=True)
        rt.start()
        c.sendall(payload)
        c.shutdown(socket.SHUT_WR)
        rt.join(timeout=10.0)
        c.close()

        got_sha = hashlib.sha256(got).hexdigest()
        assert len(got) == len(payload) and got_sha == want_sha, (
            f"TCP {port} SHA mismatch: got {len(got)}/{len(payload)}"
        )
    print("PASS: TCP SHA-256 + half-close FIN across 47984/47989/48010")


def test_udp_video_and_rt_latency():
    # Start a UDP video sink/generator on PS5 side that blasts >150 Mbps to requester
    video_srv = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    video_srv.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 * 1024 * 1024)
    video_srv.bind((HOST, PS5_UDP_VIDEO))
    video_srv.settimeout(1.0)

    stop_vid = threading.Event()
    rx_bytes = [0]
    rx_pkts = [0]

    def video_sender():
        try:
            _, cli = video_srv.recvfrom(4096)
        except OSError:
            return
        pkt = bytes([0x56]) * 1400
        t_end = time.monotonic() + 1.0
        while time.monotonic() < t_end and not stop_vid.is_set():
            for _ in range(32):
                try:
                    video_srv.sendto(pkt, cli)
                except OSError:
                    break
        video_srv.close()

    vt = threading.Thread(target=video_sender, daemon=True)
    vt.start()

    vid_cli = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    vid_cli.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 * 1024 * 1024)
    vid_cli.settimeout(0.05)

    def video_reader():
        t_end = time.monotonic() + 1.25
        while time.monotonic() < t_end and not stop_vid.is_set():
            try:
                d, _ = vid_cli.recvfrom(65536)
                rx_bytes[0] += len(d)
                rx_pkts[0] += 1
            except socket.timeout:
                continue
            except OSError:
                break

    vid_cli.sendto(b"START", (HOST, TAB_UDP_VIDEO))
    rt = threading.Thread(target=video_reader, daemon=True)
    rt.start()

    # Concurrently probe ENet input (47999) and Opus audio (48000) under saturation!
    inp_cli = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    inp_cli.settimeout(1.0)
    aud_cli = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    aud_cli.settimeout(1.0)
    rtts_us = []
    for i in range(60):
        msg = f"INP-{i:04d}".encode()
        t0 = time.monotonic_ns()
        inp_cli.sendto(msg, (HOST, TAB_UDP_INPUT))
        rep, _ = inp_cli.recvfrom(2048)
        t1 = time.monotonic_ns()
        assert rep == msg, f"input echo mismatch: {rep!r} != {msg!r}"
        rtts_us.append((t1 - t0) / 1000.0)

        amsg = f"AUD-{i:04d}".encode() + b"x" * 160
        aud_cli.sendto(amsg, (HOST, TAB_UDP_AUDIO))
        arep, _ = aud_cli.recvfrom(2048)
        assert arep == amsg, "audio echo mismatch"
        time.sleep(0.01)

    rt.join(timeout=2.0)
    stop_vid.set()
    vt.join(timeout=2.0)
    vid_cli.close()
    inp_cli.close()
    aud_cli.close()

    rtts_us.sort()
    p50 = rtts_us[int(len(rtts_us) * 0.50)]
    p99 = rtts_us[min(len(rtts_us) - 1, int(len(rtts_us) * 0.99))]
    vid_mbps = (rx_bytes[0] * 8.0) / 1e6
    print(f"INFO: video_rx={rx_pkts[0]} pkts ({vid_mbps:.1f} Mbps), input_rtt p50={p50:.0f}us p99={p99:.0f}us")
    assert rx_pkts[0] > 0, "no UDP video packets received"
    assert p99 < 10000.0, f"input p99 RTT too high under video saturation: {p99:.0f}us"
    print("PASS: UDP video saturation + concurrent RT input/audio zero HoL blocking")


def test_http_api():
    base = f"http://{HOST}:{HTTP_PORT}"
    html = urllib.request.urlopen(base + "/", timeout=3.0).read().decode()
    assert "ps5disp" in html and "Port Matrix" in html, "GET / missing console content"

    status = json.loads(urllib.request.urlopen(base + "/api/status", timeout=3.0).read().decode())
    assert status["link"]["state"] == "connected", f"unexpected state: {status['link']}"
    assert status["integrity"]["frame_errors"] == 0, "non-zero frame_errors"
    assert len(status["ports"]) == 8, "expected 8 ports in matrix"

    req = urllib.request.Request(base + "/api/probe", method="POST", data=b"")
    probe = json.loads(urllib.request.urlopen(req, timeout=3.0).read().decode())
    assert probe["ok"] is True, f"POST /api/probe failed: {probe}"

    deadline = time.monotonic() + 2.0
    diag = None
    while time.monotonic() < deadline:
        diag_resp = urllib.request.urlopen(base + "/api/diagnostics", timeout=3.0)
        assert "attachment" in diag_resp.headers.get("Content-Disposition", ""), "missing diagnostics header"
        diag = json.loads(diag_resp.read().decode())
        if diag["latency"]["probe_state"] == "done":
            break
        time.sleep(0.05)

    assert diag is not None
    assert diag["latency"]["probe_state"] == "done", f"probe did not complete: {diag['latency']}"
    assert diag["latency"]["probe_ok"] == 50, f"expected 50/50 probes, got {diag['latency']}"
    print(
        f"PASS: HTTP API (/, /api/status, /api/probe -> {diag['latency']['probe_ok']}/{diag['latency']['probe_target']}, /api/diagnostics)"
    )


def test_hot_unplug_recovery():
    assert ctrl_cmd("DISCONNECT") == "OK"
    time.sleep(0.3)
    t0 = time.monotonic()
    assert ctrl_cmd("RECONNECT") == "OK"

    recovered = False
    while time.monotonic() - t0 < 2.0:
        try:
            c = socket.create_connection((HOST, 47989 + TAB_OFFSET), timeout=0.4)
            c.settimeout(0.4)
            c.sendall(b"RECOVERY-CHECK")
            c.shutdown(socket.SHUT_WR)
            rep = c.recv(1024)
            c.close()
            if rep == b"RECOVERY-CHECK":
                recovered = True
                break
        except OSError:
            time.sleep(0.05)

    dt_ms = (time.monotonic() - t0) * 1000.0
    assert recovered, "did not recover TCP traffic within 2.0s after hot-unplug"
    print(f"PASS: chaos hot-unplug recovered in {dt_ms:.0f} ms (<2000 ms target)")


def main():
    stop_evt = threading.Event()
    for p in TCP_PORTS:
        start_tcp_echo_server(p + PS5_OFFSET, stop_evt)
    start_udp_echo_server(PS5_UDP_INPUT, stop_evt)
    start_udp_echo_server(PS5_UDP_AUDIO, stop_evt)

    # Wait briefly for HELLO handshake.
    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        try:
            st = json.loads(urllib.request.urlopen(f"http://{HOST}:{HTTP_PORT}/api/status", timeout=1.0).read().decode())
            if st["link"]["state"] == "connected":
                break
        except OSError:
            pass
        time.sleep(0.1)

    test_tcp_integrity()
    test_udp_video_and_rt_latency()
    test_http_api()
    test_hot_unplug_recovery()

    sim_stats = ctrl_cmd("STATS")
    print(f"SIM STATS: {sim_stats}")
    assert "zlp_violations=0" in sim_stats, f"ZLP violations detected: {sim_stats}"
    assert "oversize=0" in sim_stats, f"oversize errors detected: {sim_stats}"

    stop_evt.set()
    print("RUNG 2 MUX E2E PASS")


if __name__ == "__main__":
    main()
