#!/usr/bin/env python3
"""Send a DeskPet head-motion command to the running BLE daemon."""

from __future__ import annotations

import argparse
import json
import os
import socket
import sys
from pathlib import Path

from deskpet_protocol import MotionCommand, encode_motion_packet, parse_motion_request

DEFAULT_SOCKET_PATH = Path.home() / ".clawdmeter-daemon" / "deskpet.sock"


def send_command(command: MotionCommand, socket_path: Path, timeout: float = 3.0) -> dict:
    request = json.dumps(
        {
            "action": command.action,
            "intensity": command.intensity,
            "repetitions": command.repetitions,
        },
        separators=(",", ":"),
    ).encode() + b"\n"

    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
        client.settimeout(timeout)
        client.connect(str(socket_path))
        client.sendall(request)
        response = bytearray()
        while not response.endswith(b"\n"):
            chunk = client.recv(4096)
            if not chunk:
                break
            response.extend(chunk)
    if not response:
        raise RuntimeError("daemon closed the connection without a response")
    return json.loads(response.decode())


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="deskpetctl",
        description="Move DeskPet through the Clawdmeter BLE daemon.",
    )
    parser.add_argument("action", choices=("nod", "shake", "center"))
    parser.add_argument("--intensity", choices=("gentle", "normal"), default="normal")
    parser.add_argument("--repetitions", type=int, default=1, choices=(1, 2))
    parser.add_argument(
        "--socket",
        type=Path,
        default=Path(os.environ.get("DESKPET_SOCKET", DEFAULT_SOCKET_PATH)),
    )
    parser.add_argument("--dry-run", action="store_true", help="print the BLE packet only")
    args = parser.parse_args(argv)

    try:
        command = parse_motion_request(vars(args))
        if args.dry_run:
            print(encode_motion_packet(command).hex(" "))
            return 0
        response = send_command(command, args.socket)
    except (ValueError, OSError, RuntimeError, json.JSONDecodeError) as exc:
        print(f"deskpetctl: {exc}", file=sys.stderr)
        return 1

    if not response.get("ok"):
        print(f"deskpetctl: {response.get('error', 'command failed')}", file=sys.stderr)
        return 1
    print(
        f"DeskPet: {response['action']} "
        f"({response['intensity']}, {response['repetitions']}x)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
