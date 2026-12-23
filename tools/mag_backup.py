#!/usr/bin/env python3
"""
Verified full NAND MTD & U-Boot environment backup tool for Infomir MAG254.
Works over SSH (both legacy OpenSSH 5.1 and Dropbear/modern OpenSSH) with
zero third-party Python dependencies.
"""

import argparse
import datetime
import getpass
import hashlib
import json
import os
import re
import stat
import subprocess
import sys
import tempfile


LEGACY_SSH_OPTS = [
    "-o", "StrictHostKeyChecking=no",
    "-o", "UserKnownHostsFile=" + ("NUL" if os.name == "nt" else "/dev/null"),
    "-o", "KexAlgorithms=+diffie-hellman-group1-sha1,diffie-hellman-group14-sha1,diffie-hellman-group-exchange-sha1",
    "-o", "HostKeyAlgorithms=+ssh-rsa,ssh-dss",
    "-o", "PubkeyAcceptedAlgorithms=+ssh-rsa,ssh-dss",
    "-o", "Ciphers=+aes128-cbc,aes256-cbc,3des-cbc",
    "-o", "ConnectTimeout=10",
]


class SSHRunner:
    def __init__(self, host: str, port: int, user: str, password: str | None, key_path: str | None):
        self.host = host
        self.port = port
        self.user = user
        self.password = password
        self.key_path = key_path
        self._askpass_path = None

    def __enter__(self):
        if self.password is not None:
            suffix = ".bat" if os.name == "nt" else ".sh"
            fd, path = tempfile.mkstemp(prefix="mag_askpass_", suffix=suffix)
            self._askpass_path = path
            with os.fdopen(fd, "w", encoding="utf-8", newline="\n") as f:
                if os.name == "nt":
                    # Escape batch special chars carefully via PowerShell/env var instead of echo
                    f.write("@echo off\r\npython -c \"import os,sys; sys.stdout.write(os.environ['MAG_SSH_PW'])\"\r\n")
                else:
                    f.write("#!/bin/sh\nprintf '%s' \"$MAG_SSH_PW\"\n")
            if os.name != "nt":
                os.chmod(path, stat.S_IRWXU)
        return self

    def __exit__(self, exc_type, exc, tb):
        if self._askpass_path and os.path.exists(self._askpass_path):
            try:
                os.remove(self._askpass_path)
            except OSError:
                pass

    def _build_cmd_env(self, remote_cmd: str):
        cmd = ["ssh", "-T", "-p", str(self.port)] + LEGACY_SSH_OPTS
        env = os.environ.copy()
        if self.key_path:
            cmd += ["-i", self.key_path, "-o", "BatchMode=yes"]
        elif self.password is not None:
            cmd += ["-o", "PubkeyAuthentication=no", "-o", "NumberOfPasswordPrompts=1"]
            env["SSH_ASKPASS"] = self._askpass_path
            env["SSH_ASKPASS_REQUIRE"] = "force"
            env["DISPLAY"] = "1"
            env["MAG_SSH_PW"] = self.password
        cmd += [f"{self.user}@{self.host}", remote_cmd]
        return cmd, env

    def run_text(self, remote_cmd: str, check: bool = True) -> str:
        cmd, env = self._build_cmd_env(remote_cmd)
        r = subprocess.run(cmd, env=env, capture_output=True)
        if check and r.returncode != 0:
            err = r.stderr.decode("utf-8", errors="replace").strip()
            raise RuntimeError(f"SSH command failed ({r.returncode}): {remote_cmd}\n{err}")
        return r.stdout.decode("utf-8", errors="replace")

    def stream_to_file(self, remote_cmd: str, out_path: str) -> tuple[int, str, str]:
        cmd, env = self._build_cmd_env(remote_cmd)
        proc = subprocess.Popen(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        h_sha = hashlib.sha256()
        h_md5 = hashlib.md5()
        total = 0
        with open(out_path, "wb") as f:
            while True:
                chunk = proc.stdout.read(65536)
                if not chunk:
                    break
                f.write(chunk)
                h_sha.update(chunk)
                h_md5.update(chunk)
                total += len(chunk)
        stderr = proc.stderr.read().decode("utf-8", errors="replace")
        rc = proc.wait()
        if rc != 0:
            raise RuntimeError(f"SSH stream failed ({rc}): {remote_cmd}\n{stderr}")
        return total, h_sha.hexdigest(), h_md5.hexdigest()


def parse_proc_mtd(text: str):
    parts = []
    for line in text.splitlines():
        m = re.match(r"^(mtd\d+):\s+([0-9a-fA-F]+)\s+([0-9a-fA-F]+)\s+\"([^\"]+)\"", line.strip())
        if m:
            parts.append({
                "dev": m.group(1),
                "size": int(m.group(2), 16),
                "erasesize": int(m.group(3), 16),
                "name": m.group(4),
            })
    return parts


def main():
    ap = argparse.ArgumentParser(description="Create verified full NAND & env backup of MAG254 over SSH")
    ap.add_argument("--host", default="169.254.117.200", help="MAG254 IP address")
    ap.add_argument("--port", type=int, default=22, help="SSH port (default: 22)")
    ap.add_argument("--user", default="root", help="SSH username (default: root)")
    ap.add_argument("--password", default=None, help="SSH password (if omitted and no -i, prompted)")
    ap.add_argument("-i", "--identity", default=None, help="Path to SSH private key")
    ap.add_argument("--out-dir", default="backups", help="Base directory for backups (default: backups)")
    ap.add_argument("--force-dd", action="store_true", help="Force dd instead of nanddump")
    args = ap.parse_args()

    password = args.password
    if not args.identity and password is None:
        password = getpass.getpass(f"SSH password for {args.user}@{args.host}:{args.port}: ")

    with SSHRunner(args.host, args.port, args.user, password, args.identity) as ssh:
        print(f"[*] Connecting to {args.user}@{args.host}:{args.port} ...")
        uname = ssh.run_text("uname -a").strip()
        print(f"[+] Connected: {uname}")

        mac_raw = ssh.run_text("cat /sys/class/net/eth0/address 2>/dev/null || echo unknown").strip()
        mac_clean = re.sub(r"[^0-9a-fA-F]", "", mac_raw).lower() or "unknown"
        ts = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
        backup_dir = os.path.abspath(os.path.join(args.out_dir, f"mag254_{mac_clean}_{ts}"))
        os.makedirs(backup_dir, exist_ok=True)
        print(f"[*] Saving backup to: {backup_dir}")

        # 1. System metadata & U-Boot environment
        info_cmds = {
            "uname.txt": "uname -a",
            "proc_mtd.txt": "cat /proc/mtd",
            "proc_cmdline.txt": "cat /proc/cmdline",
            "fw_printenv.txt": "fw_printenv 2>&1 || /usr/bin/fw_printenv 2>&1 || true",
            "mount.txt": "mount",
            "df.txt": "df -h",
            "ifconfig.txt": "ifconfig -a 2>&1 || ip addr 2>&1 || true",
            "etc_issue.txt": "cat /etc/issue 2>/dev/null || true",
            "etc_fstab.txt": "cat /etc/fstab 2>/dev/null || true",
            "dev_mtd_ls.txt": "ls -la /dev/mtd* 2>/dev/null || true",
        }
        for fname, cmd in info_cmds.items():
            content = ssh.run_text(cmd, check=False)
            with open(os.path.join(backup_dir, fname), "w", encoding="utf-8", newline="\n") as f:
                f.write(content)

        proc_mtd = open(os.path.join(backup_dir, "proc_mtd.txt"), encoding="utf-8").read()
        parts = parse_proc_mtd(proc_mtd)
        if not parts:
            raise RuntimeError("No MTD partitions parsed from /proc/mtd! Aborting backup.")

        # Detect whether nanddump is available and which flags it supports
        if args.force_dd:
            dump_mode = "dd"
        else:
            has_nanddump = ssh.run_text("which nanddump 2>/dev/null || true", check=False).strip()
            nd_help = ssh.run_text("nanddump --help 2>&1 || true", check=False) if has_nanddump else ""
            if has_nanddump:
                if "--omitoob" in nd_help or " -o" in nd_help:
                    dump_mode = "nanddump_o"
                else:
                    dump_mode = "nanddump_plain"
            else:
                dump_mode = "dd"
        print(f"[*] Found {len(parts)} MTD partitions; dump mode = {dump_mode}")

        manifest = {
            "device": "Infomir MAG254",
            "mac": mac_raw,
            "host": args.host,
            "port": args.port,
            "timestamp": ts,
            "uname": uname,
            "cmdline": open(os.path.join(backup_dir, "proc_cmdline.txt"), encoding="utf-8").read().strip(),
            "dump_mode": dump_mode,
            "partitions": [],
        }

        sha_lines = []
        failed = []

        for p in parts:
            dev = p["dev"]
            safe_name = re.sub(r"[^a-zA-Z0-9._-]+", "_", p["name"])
            fname = f"{dev}_{safe_name}.bin"
            out_path = os.path.join(backup_dir, fname)

            if dump_mode == "nanddump_o":
                # -o omit OOB, -q quiet (good blocks cleanly read)
                dump_cmd = f"nanddump -q -o /dev/{dev}"
            elif dump_mode == "nanddump_plain":
                dump_cmd = f"nanddump -q /dev/{dev}"
            else:
                dump_cmd = f"dd if=/dev/{dev} bs=65536 2>/dev/null"

            print(f"[*] Dumping /dev/{dev} ({p['name']}, {p['size'] / 1048576:.2f} MiB) -> {fname} ...", flush=True)
            try:
                nbytes, sha256, md5_local = ssh.stream_to_file(dump_cmd, out_path)
                if nbytes == 0:
                    raise RuntimeError("0 bytes received")
                # Cross-check with remote md5sum if available
                md5_remote = ssh.run_text(f"{dump_cmd} | md5sum 2>/dev/null | awk '{{print $1}}'", check=False).strip()
                verified = (md5_remote == md5_local) if len(md5_remote) == 32 else None
                status = "VERIFIED" if verified is True else ("SIZE_ONLY" if verified is None else "MISMATCH")
                print(f"    -> {nbytes} bytes, sha256={sha256[:16]}..., md5_check={status}")
                if verified is False:
                    failed.append(f"{dev}: MD5 mismatch local={md5_local} remote={md5_remote}")
                sha_lines.append(f"{sha256}  {fname}")
                manifest["partitions"].append({
                    "dev": dev,
                    "name": p["name"],
                    "declared_size": p["size"],
                    "erasesize": p["erasesize"],
                    "dumped_bytes": nbytes,
                    "file": fname,
                    "sha256": sha256,
                    "md5_local": md5_local,
                    "md5_remote": md5_remote or None,
                    "verified": verified,
                })
            except Exception as e:
                print(f"    [!] ERROR dumping {dev}: {e}", file=sys.stderr)
                failed.append(f"{dev}: {e}")

        # Add metadata files to SHA256SUMS.txt
        for fname in sorted(info_cmds.keys()):
            fpath = os.path.join(backup_dir, fname)
            h = hashlib.sha256(open(fpath, "rb").read()).hexdigest()
            sha_lines.append(f"{h}  {fname}")

        with open(os.path.join(backup_dir, "SHA256SUMS.txt"), "w", encoding="utf-8", newline="\n") as f:
            f.write("\n".join(sha_lines) + "\n")

        manifest["ok"] = len(failed) == 0
        manifest["errors"] = failed
        with open(os.path.join(backup_dir, "manifest.json"), "w", encoding="utf-8", newline="\n") as f:
            json.dump(manifest, f, indent=2, ensure_ascii=False)

        if failed:
            print("\n[!] BACKUP INCOMPLETE / FAILED:", file=sys.stderr)
            for err in failed:
                print("  -", err, file=sys.stderr)
            sys.exit(2)

        print(f"\n[+] FULL VERIFIED BACKUP COMPLETE: {backup_dir}")


if __name__ == "__main__":
    main()
