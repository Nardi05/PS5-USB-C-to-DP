#!/usr/bin/env python3
"""Send a PS5 ELF payload to elfldr (default port 9021) and stream its output."""

import argparse
import pathlib
import socket
import sys


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Send a PS5 ELF payload to elfldr and print streamed output."
    )
    parser.add_argument("host", help="PS5 IP address (e.g. 192.168.1.50)")
    parser.add_argument("elf", type=pathlib.Path, help="Path to .elf payload")
    parser.add_argument("--port", type=int, default=9021, help="elfldr TCP port (default: 9021)")
    parser.add_argument("--timeout", type=float, default=15.0, help="Socket read timeout in seconds")
    parser.add_argument("--save-log", type=pathlib.Path, help="Optional file to save streamed output")
    args = parser.parse_args()

    payload = args.elf.read_bytes()
    print(f"Sending {args.elf.name} ({len(payload)} bytes) to {args.host}:{args.port}...", flush=True)

    chunks = []
    with socket.create_connection((args.host, args.port), timeout=args.timeout) as sock:
        sock.sendall(payload)
        sock.shutdown(socket.SHUT_WR)
        sock.settimeout(args.timeout)
        while True:
            try:
                data = sock.recv(4096)
            except TimeoutError:
                break
            if not data:
                break
            text = data.decode("utf-8", errors="replace")
            sys.stdout.write(text)
            sys.stdout.flush()
            chunks.append(text)

    if args.save_log and chunks:
        args.save_log.write_text("".join(chunks), encoding="utf-8")
        print(f"\nSaved output to {args.save_log}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
