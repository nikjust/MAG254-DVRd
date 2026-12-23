#!/usr/bin/env python3
"""
Scoped DHCP + RFC 1350/2348 TFTP server for Infomir MAG254.
Strictly responds only to the configured MAG254 MAC address (or Infomir OUI 00:1a:79:*),
so it never interferes with other network interfaces on the host.

Supports both:
  - Normal Linux OS DHCP leases (Vendor Class: InfomirMAG254) for SSH / Web UI / Backups
  - U-Boot Bootloader DHCP/TFTP boot (Vendor Class: InfomirMAG254boot / TeleTecMAG200boot)
"""

import argparse
import os
import select
import socket
import struct
import threading
import time


def ip_bytes(ip: str) -> bytes:
    return socket.inet_aton(ip)


def parse_dhcp_options(data: bytes) -> dict[int, bytes]:
    opts = {}
    i = 0
    while i < len(data):
        code = data[i]
        if code == 255:
            break
        if code == 0:
            i += 1
            continue
        if i + 1 >= len(data):
            break
        length = data[i + 1]
        opts[code] = data[i + 2 : i + 2 + length]
        i += 2 + length
    return opts


def build_vendor_opt43(subopts: list[tuple[int, bytes]]) -> bytes:
    out = bytearray()
    for code, val in subopts:
        out += bytes([code, len(val)]) + val
    return bytes(out)


def build_dhcp_reply(
    req: bytes,
    msg_type: int,
    server_ip: str,
    offer_ip: str,
    subnet_mask: str,
    boot_filename: str | None = None,
    vendor_opt43: bytes | None = None,
    lease_time: int = 3600,
) -> bytes:
    xid = req[4:8]
    chaddr = req[28:44]
    hdr = bytearray(236)
    hdr[0] = 2  # BOOTREPLY
    hdr[1] = 1  # Ethernet
    hdr[2] = 6
    hdr[3] = 0
    hdr[4:8] = xid
    hdr[10:12] = b"\x80\x00"  # broadcast flag
    hdr[16:20] = ip_bytes(offer_ip)
    hdr[20:24] = ip_bytes(server_ip)
    hdr[28:44] = chaddr
    if boot_filename:
        bname = boot_filename.encode("ascii")[:127]
        hdr[108 : 108 + len(bname)] = bname

    magic = b"\x63\x82\x53\x63"
    opts = bytearray()
    opts += bytes([53, 1, msg_type])
    opts += bytes([54, 4]) + ip_bytes(server_ip)
    opts += bytes([51, 4]) + struct.pack("!I", lease_time)
    opts += bytes([1, 4]) + ip_bytes(subnet_mask)
    opts += bytes([3, 4]) + ip_bytes(server_ip)
    opts += bytes([6, 4]) + ip_bytes(server_ip)
    if boot_filename:
        opts += bytes([66, len(server_ip)]) + server_ip.encode("ascii")
        bf = boot_filename.encode("ascii")
        opts += bytes([67, len(bf)]) + bf
    if vendor_opt43:
        opts += bytes([43, len(vendor_opt43)]) + vendor_opt43
    opts += bytes([255])
    return bytes(hdr) + magic + bytes(opts)


def resolve_tftp_file(root: str, requested: str) -> str | None:
    rel = requested.lstrip("/\\").replace("\\", "/")
    candidates = [
        os.path.join(root, rel),
        os.path.join(root, os.path.basename(rel)),
    ]
    if os.path.basename(rel).lower() in ("bootstrap", "bootstrap_254"):
        candidates += [
            os.path.join(root, "mag254", "Bootstrap"),
            os.path.join(root, "Bootstrap"),
            os.path.join(root, "Bootstrap_254"),
        ]
    elif os.path.basename(rel).lower() == "imageupdate":
        candidates += [
            os.path.join(root, "mag254", "imageupdate"),
            os.path.join(root, "imageupdate"),
        ]
    root_abs = os.path.abspath(root)
    for c in candidates:
        c_abs = os.path.abspath(c)
        if c_abs.startswith(root_abs) and os.path.isfile(c_abs):
            return c_abs
    return None


def handle_tftp_rrq(data: bytes, client_addr: tuple[str, int], server_ip: str, root: str):
    # Parse RRQ: opcode(2) filename\0 mode\0 [opt\0 val\0 ...]
    parts = data[2:].split(b"\x00")
    if len(parts) < 2:
        return
    filename = parts[0].decode("ascii", errors="replace")
    mode = parts[1].decode("ascii", errors="replace").lower()
    tftp_opts = {}
    idx = 2
    while idx + 1 < len(parts) and parts[idx]:
        tftp_opts[parts[idx].decode("ascii", errors="replace").lower()] = parts[idx + 1].decode("ascii", errors="replace")
        idx += 2

    fpath = resolve_tftp_file(root, filename)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind((server_ip, 0))
    s.settimeout(3.0)

    try:
        if not fpath:
            print(f"[TFTP] {client_addr} RRQ {filename!r} -> NOT FOUND", flush=True)
            err = struct.pack("!HH", 5, 1) + b"File not found\x00"
            s.sendto(err, client_addr)
            return

        file_size = os.path.getsize(fpath)
        blksize = 512
        oack_items = []
        if "blksize" in tftp_opts:
            try:
                blksize = max(512, min(1468, int(tftp_opts["blksize"])))
                oack_items.append((b"blksize", str(blksize).encode("ascii")))
            except ValueError:
                pass
        if "tsize" in tftp_opts:
            oack_items.append((b"tsize", str(file_size).encode("ascii")))

        print(f"[TFTP] {client_addr} RRQ {filename!r} -> {fpath} ({file_size} bytes, blksize={blksize})", flush=True)

        if oack_items:
            oack = bytearray(struct.pack("!H", 6))
            for k, v in oack_items:
                oack += k + b"\x00" + v + b"\x00"
            for attempt in range(5):
                s.sendto(bytes(oack), client_addr)
                try:
                    pkt, addr = s.recvfrom(512)
                    if addr == client_addr and len(pkt) >= 4 and struct.unpack("!HH", pkt[:4]) == (4, 0):
                        break
                except socket.timeout:
                    if attempt == 4:
                        print(f"[TFTP] OACK timeout for {filename}", flush=True)
                        return

        block = 1
        sent_bytes = 0
        t0 = time.time()
        with open(fpath, "rb") as f:
            while True:
                chunk = f.read(blksize)
                pkt = struct.pack("!HH", 3, block & 0xFFFF) + chunk
                acked = False
                for attempt in range(8):
                    s.sendto(pkt, client_addr)
                    try:
                        resp, addr = s.recvfrom(512)
                        if addr != client_addr or len(resp) < 4:
                            continue
                        op, blk = struct.unpack("!HH", resp[:4])
                        if op == 4 and blk == (block & 0xFFFF):
                            acked = True
                            break
                        if op == 5:
                            print(f"[TFTP] Client error during {filename}: {resp[4:]!r}", flush=True)
                            return
                    except socket.timeout:
                        continue
                if not acked:
                    print(f"[TFTP] Timeout on block {block} of {filename}", flush=True)
                    return
                sent_bytes += len(chunk)
                block += 1
                if len(chunk) < blksize:
                    break
        dt = max(time.time() - t0, 0.001)
        print(f"[TFTP] Completed {filename}: {sent_bytes} bytes in {dt:.1f}s ({sent_bytes/1024/dt:.1f} KiB/s)", flush=True)
    finally:
        s.close()


def run_tftp_server(server_ip: str, root: str):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind((server_ip, 69))
    print(f"[TFTP] Listening on {server_ip}:69 serving {os.path.abspath(root)}", flush=True)
    while True:
        data, addr = s.recvfrom(2048)
        if len(data) >= 4 and struct.unpack("!H", data[:2])[0] == 1:
            threading.Thread(
                target=handle_tftp_rrq,
                args=(data, addr, server_ip, root),
                daemon=True,
            ).start()


def main():
    ap = argparse.ArgumentParser(description="Scoped DHCP + TFTP server for MAG254")
    ap.add_argument("--server-ip", default="169.254.117.235", help="PC Ethernet interface IP")
    ap.add_argument("--offer-ip", default="169.254.117.200", help="IP address to assign to MAG254")
    ap.add_argument("--netmask", default="255.255.0.0", help="Subnet mask")
    ap.add_argument("--mac", default="infomir", help="Target MAC (or 'infomir' for any 00:1a:79:*)")
    ap.add_argument("--tftp-root", default=None, help="Directory with Bootstrap & imageupdate to enable TFTP")
    ap.add_argument("--boot-file", default="mag254/Bootstrap", help="TFTP boot filename for Bootloader DHCP mode")
    ap.add_argument("--mc-ip", default=None, help="Optional Multicast IP for Option 43 (e.g. 224.50.0.50)")
    ap.add_argument("--mc-port", type=int, default=9000, help="Optional Multicast port for Option 43")
    args = ap.parse_args()

    if args.tftp_root:
        os.makedirs(args.tftp_root, exist_ok=True)
        threading.Thread(target=run_tftp_server, args=(args.server_ip, args.tftp_root), daemon=True).start()

    s_if = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s_if.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s_if.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    s_if.bind((args.server_ip, 67))

    s_any = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s_any.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s_any.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    s_any.bind(("0.0.0.0", 67))

    print(f"[DHCP] Ready on {args.server_ip}:67 -> {args.offer_ip}/{args.netmask} (filter={args.mac})", flush=True)
    last_seen = (None, None, 0.0)

    while True:
        rlist, _, _ = select.select([s_if, s_any], [], [], 1.0)
        for sock in rlist:
            data, _ = sock.recvfrom(4096)
            if len(data) < 240 or data[0] != 1 or data[236:240] != b"\x63\x82\x53\x63":
                continue
            hlen = data[2]
            mac = ":".join(f"{b:02x}" for b in data[28 : 28 + hlen]).lower()
            if args.mac.lower() == "infomir":
                if not mac.startswith("00:1a:79:"):
                    continue
            elif mac != args.mac.lower():
                continue

            opts = parse_dhcp_options(data[240:])
            mtype = opts.get(53, b"\x00")[0]
            xid = data[4:8]
            now = time.time()
            if (xid, mtype) == (last_seen[0], last_seen[1]) and (now - last_seen[2]) < 0.25:
                continue
            last_seen = (xid, mtype, now)

            vendor = opts.get(60, b"").decode("ascii", errors="replace")
            is_boot = "boot" in vendor.lower()
            print(f"[{time.strftime('%H:%M:%S')}] DHCP mtype={mtype} mac={mac} vendor={vendor!r} boot={is_boot}", flush=True)

            opt43 = None
            boot_file = None
            if is_boot and args.tftp_root:
                boot_file = args.boot_file
                sub = []
                if args.mc_ip:
                    sub.append((3, ip_bytes(args.mc_ip)))
                    sub.append((4, struct.pack("!H", args.mc_port)))
                if sub:
                    opt43 = build_vendor_opt43(sub)

            if mtype == 1:
                rep = build_dhcp_reply(data, 2, args.server_ip, args.offer_ip, args.netmask, boot_file, opt43)
                s_if.sendto(rep, ("255.255.255.255", 68))
                print(f"    -> TX OFFER {args.offer_ip} (boot_file={boot_file})", flush=True)
            elif mtype == 3:
                rep = build_dhcp_reply(data, 5, args.server_ip, args.offer_ip, args.netmask, boot_file, opt43)
                s_if.sendto(rep, ("255.255.255.255", 68))
                print(f"    -> TX ACK   {args.offer_ip} (boot_file={boot_file})", flush=True)


if __name__ == "__main__":
    main()
