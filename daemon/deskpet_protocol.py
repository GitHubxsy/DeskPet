"""Shared DeskPet motion protocol for the local CLI and BLE daemon."""

from __future__ import annotations

from dataclasses import dataclass

MOTION_TAG = 0x60

ACTION_CODES = {"nod": 0x01, "shake": 0x02, "center": 0x03}
INTENSITY_CODES = {"gentle": 0x00, "normal": 0x01}


@dataclass(frozen=True)
class MotionCommand:
    action: str
    intensity: str = "normal"
    repetitions: int = 1


def parse_motion_request(request: object) -> MotionCommand:
    if not isinstance(request, dict):
        raise ValueError("request must be a JSON object")

    action = str(request.get("action", "")).strip().lower()
    intensity = str(request.get("intensity", "normal")).strip().lower()
    try:
        repetitions = int(request.get("repetitions", 1))
    except (TypeError, ValueError) as exc:
        raise ValueError("repetitions must be an integer") from exc

    if action not in ACTION_CODES:
        raise ValueError("action must be nod, shake, or center")
    if intensity not in INTENSITY_CODES:
        raise ValueError("intensity must be gentle or normal")
    if not 1 <= repetitions <= 2:
        raise ValueError("repetitions must be between 1 and 2")
    if action == "center":
        repetitions = 1

    return MotionCommand(action, intensity, repetitions)


def encode_motion_packet(command: MotionCommand) -> bytes:
    return bytes(
        (
            MOTION_TAG,
            ACTION_CODES[command.action],
            INTENSITY_CODES[command.intensity],
            command.repetitions,
        )
    )
