#!/usr/bin/env python3
"""
Byte-for-byte compatible Infomir MAG254 Multicast Upgrade sender (replaces mcast.exe / mcsend).
Protocol verified directly against Infomir's official mcsend_64 binary:
  - Desc packet (type 2):  !BBHBB + desc_bytes   (hdr_len=4, serial, image_type=1, desc_len)
  - Data packet (type 1):  !BBHHHII + payload    (hdr_len=16, serial, chunk_idx, last_idx, offset, file_size)
"""

import argparse
import os
import socket
import struct
import threading
import time

PAYLOAD_SIZE = 1456


def stream_loop(
    iface_ip: str,
    mc_ip: str,
    mc_port: int,
    file_path: str,
    serial: int,
    description: str,
    rate_kbps: int,
    desc_interval_ms: int = 500,
    ttl: int = 1,
    stop_event: threading.Event | None = None,
):
    data = open(file_path, "rb").read()
    file_size = len(data)
    num_chunks = (file_size + PAYLOAD_SIZE - 1) // PAYLOAD_SIZE
    last_idx = num_chunks - 1
    desc_bytes = description.encode("ascii", errors="replace")[:250]
    desc_pkt = struct.pack("!BBHBB", 2, 4, serial, 1, len(desc_bytes)) + desc_bytes

    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
    s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(iface_ip))
    s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, struct.pack("B", ttl))
    s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_LOOP, 0)
    # Increase send buffer to prevent drops during bursts
    try:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 * 1024 * 1024)
    except OSError:
        pass

    dest = (mc_ip, mc_port)
    bytes_per_sec = max(64 * 1024, rate_kbps * 1024)
    print(
        f"[MCAST] {os.path.basename(file_path)} ({file_size} B, {num_chunks} chunks) "
        f"-> {mc_ip}:{mc_port} via {iface_ip} @ {rate_kbps} KB/s (sn={serial})",
        flush=True,
    )

    cycle = 0
    while stop_event is None or not stop_event.is_set():
        cycle += 1
        t_cycle_start = time.monotonic()
        bytes_sent = 0
        last_desc_t = 0.0

        # Send description packet at start of cycle
        s.sendto(desc_pkt, dest)
        last_desc_t = time.monotonic()

        for idx in range(num_chunks):
            if stop_event is not None and stop_event.is_set():
                break
            now = time.monotonic()
            if (now - last_desc_t) * 1000.0 >= desc_interval_ms:
                s.sendto(desc_pkt, dest)
                last_desc_t = now

            ofs = idx * PAYLOAD_SIZE
            chunk = data[ofs : ofs + PAYLOAD_SIZE]
            hdr = struct.pack("!BBHHHII", 1, 16, serial, idx & 0xFFFF, last_idx & 0xFFFF, ofs, file_size)
            s.sendto(hdr + chunk, dest)
            bytes_sent += len(chunk)

            # Per-packet smooth pacing to avoid bursting U-Boot's small RX ring
            expected_t = bytes_sent / bytes_per_sec
            elapsed = time.monotonic() - t_cycle_start
            if expected_t > elapsed:
                time.sleep(expected_t - elapsed)

        elapsed = max(time.monotonic() - t_cycle_start, 0.001)
        print(
            f"[MCAST] {os.path.basename(file_path)} cycle #{cycle} done in {elapsed:.1f}s "
            f"({bytes_sent/1024/elapsed:.0f} KB/s)",
            flush=True,
        )
        # Brief gap between cycles
        if stop_event is not None:
            stop_event.wait(0.25)
        else:
            time.sleep(0.25)

    s.close()


def main():
    ap = argparse.ArgumentParser(description="Infomir MAG254 Multicast Upgrade sender")
    ap.add_argument("--iface-ip", default="169.254.117.235", help="Local Ethernet IPv4 address")
    ap.add_argument("--boot-file", default=os.path.join("output", "Bootstrap"), help="Bootstrap file")
    ap.add_argument("--boot-ip", default="224.50.0.100", help="Bootstrap multicast IP")
    ap.add_argument("--boot-port", type=int, default=9000, help="Bootstrap multicast port")
    ap.add_argument("--boot-rate", type=int, default=800, help="Bootstrap rate KB/s (default 800)")
    ap.add_argument("--img-file", default=os.path.join("output", "imageupdate"), help="imageupdate file")
    ap.add_argument("--img-ip", default="224.50.0.101", help="imageupdate multicast IP")
    ap.add_argument("--img-port", type=int, default=9001, help="imageupdate multicast port")
    ap.add_argument("--img-rate", type=int, default=1500, help="imageupdate rate KB/s (default 1500)")
    ap.add_argument("--no-img", action="store_true", help="Only stream Bootstrap")
    ap.add_argument("--no-boot", action="store_true", help="Only stream imageupdate")
    ap.add_argument("--img-ip2", default=None, help="Optional extra imageupdate multicast IP (e.g. 224.50.0.51)")
    ap.add_argument("--img-port2", type=int, default=9001, help="Optional extra imageupdate multicast port")
    args = ap.parse_args()

    stop = threading.Event()
    threads = []
    if not args.no_boot:
        threads.append(threading.Thread(
            target=stream_loop,
            args=(args.iface_ip, args.boot_ip, args.boot_port, args.boot_file, 1, "Bootstrap Image", args.boot_rate, 500, 1, stop),
            daemon=True,
        ))
    if not args.no_img:
        threads.append(threading.Thread(
            target=stream_loop,
            args=(args.iface_ip, args.img_ip, args.img_port, args.img_file, 2, "upgrade filesystem", args.img_rate, 500, 1, stop),
            daemon=True,
        ))
        if args.img_ip2:
            threads.append(threading.Thread(
                target=stream_loop,
                args=(args.iface_ip, args.img_ip2, args.img_port2, args.img_file, 2, "upgrade filesystem", args.img_rate, 500, 1, stop),
                daemon=True,
            ))

    for t in threads:
        t.start()
    try:
        while True:
            time.sleep(1)
    except KeyboardInterrupt:
        stop.set()
        for t in threads:
            t.join(timeout=2)


if __name__ == "__main__":
    main()
