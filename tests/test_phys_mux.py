#!/usr/bin/env python3
"""Physical USB-C Rung 2 verification script (Linux host <-> Redmi Pad Pro over USB-C).

Data path:
  Python TCP client -> Wi-Fi ADB forward (127.0.0.1:489xx) -> tablet_usb_mux
    -> PHYSICAL USB-C Bulk IN (ep2) -> linux_usb_mux -> echo server (127.0.0.1:499xx)
    -> PHYSICAL USB-C Bulk OUT (ep1/0x02) -> tablet_usb_mux -> Wi-Fi ADB forward -> client

Also queries the live tablet Operator Console over http://127.0.0.1:47900
(forwarded from tablet 127.0.0.1:47900) and triggers a real 50-packet USB-C RTT burst!
"""
import hashlib
import json
import os
import socket
import threading
import time
import urllib.request

HOST = "127.0.0.1"
TCP_PORTS = [47984, 47989, 48010]
TAB_FWD_OFFSET = 1000   # localhost:48984..49010 -> tablet:47984..48010
HOST_SRV_OFFSET = 2000  # mock Sunshine servers on host:49984..50010
HTTP_PORT = 47900


def start_tcp_echo(port: int, stop_evt: threading.Event):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((HOST, port))
    srv.listen(8)
    srv.settimeout(0.2)

    def serve(c):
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
            threading.Thread(target=serve, args=(c,), daemon=True).start()
        srv.close()

    threading.Thread(target=loop, daemon=True).start()


def test_tcp_sha():
    for base in TCP_PORTS:
        port = base + TAB_FWD_OFFSET
        payload = bytearray()
        for sz in (13, 496, 512, 1024, 65536, 12345, 512 * 3, 250000):
            payload.extend(os.urandom(sz))
        want_sha = hashlib.sha256(payload).hexdigest()

        c = socket.create_connection((HOST, port), timeout=5.0)
        c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        c.settimeout(8.0)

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
        # Wait briefly for adb-forward proxy to deliver full payload before half-close
        t_wait = time.monotonic() + 5.0
        while len(got) < len(payload) and time.monotonic() < t_wait:
            time.sleep(0.02)
        c.shutdown(socket.SHUT_WR)
        rt.join(timeout=15.0)
        c.close()

        got_sha = hashlib.sha256(got).hexdigest()
        assert len(got) == len(payload) and got_sha == want_sha, (
            f"TCP {base} physical USB SHA mismatch: got {len(got)}/{len(payload)}"
        )
    print("PASS: physical USB-C TCP SHA-256 + half-close FIN across 47984/47989/48010")


def test_console_and_probe():
    base = f"http://{HOST}:{HTTP_PORT}"
    st = json.loads(urllib.request.urlopen(base + "/api/status", timeout=5.0).read().decode())
    print(f"STATUS link={json.dumps(st['link'])}")
    assert st["link"]["state"] == "connected", f"expected connected: {st['link']}"
    assert st["link"]["sim_mode"] is False, f"expected live USB (sim_mode=false): {st['link']}"
    assert st["link"]["udc"] == "a600000.dwc3", f"unexpected UDC: {st['link']}"
    assert st["integrity"]["frame_errors"] == 0, f"frame_errors={st['integrity']}"
    assert st["integrity"]["usb_errors"] == 0, f"usb_errors={st['integrity']}"

    req = urllib.request.Request(base + "/api/probe", method="POST", data=b"")
    probe = json.loads(urllib.request.urlopen(req, timeout=5.0).read().decode())
    assert probe["ok"] is True, f"POST /api/probe failed: {probe}"

    deadline = time.monotonic() + 5.0
    final = None
    while time.monotonic() < deadline:
        time.sleep(0.25)
        final = json.loads(urllib.request.urlopen(base + "/api/status", timeout=5.0).read().decode())
        if final["latency"]["probe_state"] == "done":
            break

    lat = final["latency"]
    ig = final["integrity"]
    tp = final["throughput"]
    print(
        f"PROBE state={lat['probe_state']} ok={lat['probe_ok']}/{lat['probe_target']} "
        f"p50={lat['probe_p50_us']}us p95={lat['probe_p95_us']}us "
        f"p99={lat['probe_p99_us']}us max={lat['probe_max_us']}us"
    )
    print(
        f"INTEGRITY batches_tx={ig['batches_tx']} batches_rx={ig['batches_rx']} "
        f"frame_errors={ig['frame_errors']} usb_errors={ig['usb_errors']} "
        f"zlp_pads={ig['zlp_pads']} total_tx={tp['total_tx_bytes']} total_rx={tp['total_rx_bytes']}"
    )
    assert lat["probe_ok"] == 50, f"expected 50/50 physical USB probes: {lat}"
    assert ig["frame_errors"] == 0 and ig["usb_errors"] == 0
    print("PASS: live tablet Operator Console + 50/50 physical USB-C RTT probe burst")


def main():
    stop_evt = threading.Event()
    for p in TCP_PORTS:
        start_tcp_echo(p + HOST_SRV_OFFSET, stop_evt)

    # Wait up to 8s for physical USB-C handshake to settle.
    deadline = time.monotonic() + 8.0
    while time.monotonic() < deadline:
        try:
            st = json.loads(
                urllib.request.urlopen(f"http://{HOST}:{HTTP_PORT}/api/status", timeout=2.0).read().decode()
            )
            if st["link"]["state"] == "connected":
                break
        except OSError:
            pass
        time.sleep(0.2)

    test_tcp_sha()
    test_console_and_probe()
    stop_evt.set()
    print("PHYSICAL RUNG 2 MUX GATE PASS")


if __name__ == "__main__":
    main()
