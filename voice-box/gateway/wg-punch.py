#!/usr/bin/env python3
"""WireGuard UDP hole-punching companion daemon for Voice-Box gaming laptop.

Uses RFC 5389 STUN to discover this host's NAT-mapped public IP:port on the
same UDP port used by WireGuard, exchanges endpoints with the ESP32-S3 voice
box via the Singapore server's /voice-api/wg-signal HTTPS endpoint (using the
existing X-Voice-Token), and updates the local WireGuard peer endpoint so both
sides punch directly through Cone NATs.
"""

import json
import os
import socket
import ssl
import struct
import subprocess
import sys
import time
import urllib.request

STUN_SERVERS = [
    ("stun.miwifi.com", 3478),
    ("stun.chat.bilibili.com", 3478),
    ("stun.cloudflare.com", 3478),
]

WG_EXE = r"C:\Program Files\WireGuard\wg.exe"
WIREGUARD_EXE = r"C:\Program Files\WireGuard\wireguard.exe"


def log(msg):
    ts = time.strftime("%Y-%m-%d %H:%M:%S")
    print(f"[{ts}] {msg}", flush=True)


def stun_query(local_port=0):
    """Query public IPv4:port via RFC 5389 STUN Binding Request."""
    for host, port in STUN_SERVERS:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            if local_port > 0:
                s.bind(("0.0.0.0", local_port))
            s.settimeout(3.0)
            tid = os.urandom(12)
            req = struct.pack("!HHI12s", 0x0001, 0, 0x2112A442, tid)
            s.sendto(req, (host, port))
            data, _ = s.recvfrom(1024)
            if len(data) < 20 or data[8:20] != tid:
                continue
            pos = 20
            while pos + 4 <= len(data):
                atype, alen = struct.unpack("!HH", data[pos:pos + 4])
                val = data[pos + 4:pos + 4 + alen]
                pos += 4 + ((alen + 3) & ~3)
                if atype == 0x0020 and len(val) >= 8 and val[1] == 1:
                    xport = struct.unpack("!H", val[2:4])[0] ^ 0x2112
                    xip = struct.unpack("!I", val[4:8])[0] ^ 0x2112A442
                    return socket.inet_ntoa(struct.pack("!I", xip)), xport
                if atype == 0x0001 and len(val) >= 8 and val[1] == 1:
                    mport = struct.unpack("!H", val[2:4])[0]
                    return socket.inet_ntoa(val[4:8]), mport
        except Exception:
            continue
        finally:
            s.close()
    return None, 0


def run_cmd(args, timeout=15):
    try:
        r = subprocess.run(args, capture_output=True, text=True, timeout=timeout)
        return r.returncode, (r.stdout or "").strip(), (r.stderr or "").strip()
    except Exception as e:
        return -1, "", str(e)


def wg_service_running(tunnel):
    rc, out, _ = run_cmd([WG_EXE, "show", tunnel])
    return rc == 0 and bool(out)


def wg_latest_handshake_age(tunnel):
    rc, out, _ = run_cmd([WG_EXE, "show", tunnel, "latest-handshakes"])
    if rc != 0 or not out:
        return 999999
    best = 999999
    now = int(time.time())
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[1].isdigit():
            ts = int(parts[1])
            if ts > 0:
                best = min(best, max(0, now - ts))
    return best


def wg_current_endpoint(tunnel, peer_pub):
    rc, out, _ = run_cmd([WG_EXE, "show", tunnel, "endpoints"])
    if rc != 0:
        return ""
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[0] == peer_pub:
            return parts[1]
    return ""


def discover_and_ensure_tunnel(tunnel, conf_path, listen_port):
    """Stop tunnel briefly only when we must discover exact STUN port on listen_port."""
    if wg_service_running(tunnel):
        run_cmd([WIREGUARD_EXE, "/uninstalltunnelservice", tunnel], timeout=20)
        time.sleep(1.0)
    pub_ip, pub_port = stun_query(listen_port)
    log(f"STUN on UDP {listen_port} -> {pub_ip}:{pub_port}")
    rc, out, err = run_cmd([WIREGUARD_EXE, "/installtunnelservice", conf_path], timeout=25)
    if rc != 0:
        log(f"installtunnelservice rc={rc} out={out} err={err}")
    time.sleep(1.5)
    return pub_ip, pub_port


def post_signal(url, token, payload):
    data = json.dumps(payload).encode("utf-8")
    req = urllib.request.Request(
        url,
        data=data,
        headers={
            "Content-Type": "application/json",
            "X-Voice-Token": token,
        },
        method="POST",
    )
    ctx = ssl.create_default_context()
    with urllib.request.urlopen(req, context=ctx, timeout=10) as r:
        return json.loads(r.read().decode("utf-8"))


def main():
    cfg_path = sys.argv[1] if len(sys.argv) > 1 else r"D:\miu\wg\wg-punch.json"
    with open(cfg_path, "r", encoding="utf-8") as f:
        cfg = json.load(f)

    tunnel = cfg.get("tunnel_name", "VoiceBoxWG")
    conf_path = cfg["conf_path"]
    listen_port = int(cfg.get("listen_port", 51825))
    box_pubkey = cfg["box_pubkey"]
    signal_url = cfg["signal_url"]
    token_file = cfg["token_file"]
    keepalive = int(cfg.get("keepalive", 20))

    with open(token_file, "r", encoding="utf-8") as f:
        token = f.read().strip()

    pub_ip, pub_port = discover_and_ensure_tunnel(tunnel, conf_path, listen_port)
    last_ip_check = time.time()
    last_stun_refresh = time.time()
    last_peer_ep = ""
    peer_set_time = 0.0

    while True:
        try:
            now = time.time()
            if not wg_service_running(tunnel):
                log("WireGuard tunnel down; re-discovering STUN and restarting...")
                pub_ip, pub_port = discover_and_ensure_tunnel(tunnel, conf_path, listen_port)
                last_stun_refresh = time.time()
                last_peer_ep = ""
                peer_set_time = 0.0

            # Periodically check if WAN IP changed (using ephemeral port so tunnel stays uninterrupted)
            if not pub_ip or (now - last_ip_check >= 60):
                last_ip_check = now
                chk_ip, _ = stun_query(0)
                if chk_ip and pub_ip and chk_ip != pub_ip:
                    log(f"WAN IP changed {pub_ip} -> {chk_ip}; refreshing STUN on {listen_port}")
                    pub_ip, pub_port = discover_and_ensure_tunnel(tunnel, conf_path, listen_port)
                    last_stun_refresh = time.time()
                    last_peer_ep = ""
                    peer_set_time = 0.0
                elif not pub_ip and chk_ip:
                    pub_ip, pub_port = discover_and_ensure_tunnel(tunnel, conf_path, listen_port)
                    last_stun_refresh = time.time()
                    last_peer_ep = ""
                    peer_set_time = 0.0

            if pub_ip and pub_port:
                hs_age = wg_latest_handshake_age(tunnel)
                resp = post_signal(signal_url, token, {
                    "role": "gaming",
                    "ip": pub_ip,
                    "port": pub_port,
                    "connected": bool(hs_age <= 195),
                })
                peer_ip = resp.get("peer_ip", "")
                peer_port = int(resp.get("peer_port", 0) or 0)
                peer_age = int(resp.get("peer_age_s", -1))
                peer_connected = bool(resp.get("peer_connected", False))

                if peer_ip and peer_port > 0 and 0 <= peer_age <= 300:
                    ep = f"{peer_ip}:{peer_port}"
                    cur_ep = wg_current_endpoint(tunnel, box_pubkey)

                    # Do NOT tear down an active tunnel that the box reports as connected
                    # or whose WireGuard session is within normal 120-180s rekey window.
                    tunnel_healthy = (peer_connected and peer_age <= 90) or (hs_age <= 195 and cur_ep == ep)

                    # Refresh our exact STUN port on listen_port when:
                    # 1) A box just started punching (!peer_connected, peer_age<=45) after a long idle period
                    #    (stun_age>=120s and hs_age>60s) -> refresh immediately so first punch succeeds; OR
                    # 2) A box is actively punching (!peer_connected, peer_age<=120) with no recent handshake
                    #    after we already aimed at it >=12s ago (rate-limited to once per 60s).
                    stun_age = now - last_stun_refresh
                    need_refresh = (
                        not tunnel_healthy
                        and not peer_connected
                        and peer_age <= 120
                        and (
                            (peer_age <= 45 and hs_age > 60 and stun_age >= 120)
                            or (
                                hs_age > 60
                                and stun_age >= 60
                                and (ep != last_peer_ep or (peer_set_time > 0 and (now - peer_set_time) >= 12))
                            )
                        )
                    )
                    if need_refresh:
                        log(
                            f"Box punching {ep} (age={peer_age}s, connected={peer_connected}) "
                            f"with stale/no handshake (hs_age={hs_age}s, stun_age={int(stun_age)}s); "
                            f"refreshing STUN on UDP {listen_port}"
                        )
                        new_ip, new_port = discover_and_ensure_tunnel(tunnel, conf_path, listen_port)
                        last_stun_refresh = time.time()
                        if new_ip and new_port:
                            pub_ip, pub_port = new_ip, new_port
                            try:
                                resp2 = post_signal(signal_url, token, {
                                    "role": "gaming",
                                    "ip": pub_ip,
                                    "port": pub_port,
                                    "connected": False,
                                })
                                if resp2.get("peer_ip") and int(resp2.get("peer_port", 0) or 0) > 0:
                                    ep = f"{resp2['peer_ip']}:{int(resp2['peer_port'])}"
                                    peer_age = int(resp2.get("peer_age_s", peer_age))
                            except Exception as e2:
                                log(f"post_signal after STUN refresh failed: {e2}")
                        last_peer_ep = ""
                        cur_ep = wg_current_endpoint(tunnel, box_pubkey)

                    if ep != last_peer_ep or (not peer_connected and cur_ep != ep and hs_age > 60):
                        rc, _, err = run_cmd([
                            WG_EXE, "set", tunnel,
                            "peer", box_pubkey,
                            "endpoint", ep,
                            "persistent-keepalive", str(keepalive),
                        ])
                        if rc == 0:
                            last_peer_ep = ep
                            peer_set_time = time.time()
                            log(f"Updated box peer endpoint -> {ep} (age={peer_age}s, hs_age={hs_age}s)")
                        else:
                            log(f"wg set failed: {err}")
        except Exception as e:
            log(f"loop error: {e}")

        time.sleep(10)


if __name__ == "__main__":
    main()
