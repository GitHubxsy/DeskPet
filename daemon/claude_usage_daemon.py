#!/usr/bin/env python3
"""Claude Usage Tracker Daemon (BLE) — macOS port of claude-usage-daemon.sh.

Polls Claude API rate-limit headers and writes a JSON payload to the
ESP32 "Clawdmeter" peripheral over a custom GATT service. Uses
bleak (CoreBluetooth backend on macOS).
"""

from __future__ import annotations

import asyncio
import getpass
import json
import math
import os
import re
import signal
import subprocess
import sys
import time
from pathlib import Path

import httpx
from bleak import BleakClient, BleakScanner
from bleak.exc import BleakError

from deskpet_protocol import encode_motion_packet, parse_motion_request

try:
    import deepseek_chat
except ImportError:
    deepseek_chat = None

from light_control import describe_intent, parse_light_text, run_light_command

try:
    from voice_control import save_pcm16_wav, transcribe_pcm16
except ImportError:
    save_pcm16_wav = None
    transcribe_pcm16 = None

try:
    from tts_control import speak_text
except ImportError:
    speak_text = None

DEVICE_NAME = "Clawdmeter"
SERVICE_UUID = "4c41555a-4465-7669-6365-000000000001"
RX_CHAR_UUID = "4c41555a-4465-7669-6365-000000000002"
TX_CHAR_UUID = "4c41555a-4465-7669-6365-000000000003"
REQ_CHAR_UUID = "4c41555a-4465-7669-6365-000000000004"

POLL_INTERVAL = 60
TICK = 5
SCAN_TIMEOUT = 8.0
VOICE_MAX_BYTES = 240_000
VOICE_IDLE_TIMEOUT = 1.2
VOICE_MIN_PEAK = 64
VOICE_TRANSCRIBE_TIMEOUT = 15.0

# macOS: token lives in Keychain (service "Claude Code-credentials").
# Linux: token lives in ~/.claude/.credentials.json.
KEYCHAIN_SERVICE = "Claude Code-credentials"
CREDENTIALS_PATH = Path.home() / ".claude" / ".credentials.json"
SAVED_ADDR_FILE = Path.home() / ".config" / "claude-usage-monitor" / "ble-address"
DESKPET_SOCKET_PATH = Path(
    os.environ.get(
        "DESKPET_SOCKET",
        str(Path.home() / ".clawdmeter-daemon" / "deskpet.sock"),
    )
)

API_URL = "https://api.anthropic.com/v1/messages"
API_HEADERS_TEMPLATE = {
    "anthropic-version": "2023-06-01",
    "anthropic-beta": "oauth-2025-04-20",
    "Content-Type": "application/json",
    "User-Agent": "claude-code/2.1.5",
}
API_BODY = {
    "model": "claude-haiku-4-5-20251001",
    "max_tokens": 1,
    "messages": [{"role": "user", "content": "hi"}],
}

# AI chat — preset questions. Must stay in sync with chat_questions[] in
# the firmware (ui.cpp): the device sends an index, this maps it to text.
CHAT_QUESTIONS = [
    "Give me a Claude Code tip",
    "Tell me a short joke",
    "Explain recursion simply",
    "What can you do?",
    "Lamp soft green",
    "Lamp warm white 60%",
    "Lamp focus",
    "Lamp off",
]
CHAT_SYSTEM = (
    "You are CodePet, a tiny desk companion shown on a 480x480 screen. "
    "Answer in English using plain ASCII only, at most 3 short sentences. "
    "Be friendly and concise."
)
VOICE_CHAT_SYSTEM = (
    "你是 Destpet，一只放在桌边的语音伙伴。用户刚通过 ESP32 说了一句话。"
    "请用自然、简短的中文回答，最多两句话，不要 Markdown，不要反问太多。"
)
VOICE_AI_TIMEOUT = 35.0


def log(msg: str) -> None:
    print(f"[{time.strftime('%H:%M:%S')}] {msg}", flush=True)


def _pcm16_level(audio: bytes) -> tuple[int, int]:
    sample_count = len(audio) // 2
    if sample_count == 0:
        return 0, 0
    peak = 0
    total_square = 0
    for idx in range(0, sample_count * 2, 2):
        sample = int.from_bytes(audio[idx : idx + 2], "little", signed=True)
        level = abs(sample)
        if level > peak:
            peak = level
        total_square += sample * sample
    return peak, math.isqrt(total_square // sample_count)


def _voice_error_text(exc: Exception) -> str:
    message = str(exc).lower()
    if "timed out" in message or "timeout" in message:
        return "Voice timeout"
    if "auth" in message or "401" in message or "403" in message:
        return "Voice auth error"
    return "Voice error"


def _extract_access_token(blob: str) -> str | None:
    """Pull the accessToken out of a credentials blob.

    Claude Code stores credentials as a JSON object; the blob may also be
    nested ({"claudeAiOauth": {"accessToken": "..."}}). Fall back to a
    regex match so unexpected shapes still work, and finally treat the
    blob as a raw token if nothing else matches.
    """
    blob = blob.strip()
    if not blob:
        return None
    try:
        data = json.loads(blob)
    except json.JSONDecodeError:
        data = None
    if isinstance(data, dict):
        # direct: {"accessToken": "..."}
        if isinstance(data.get("accessToken"), str):
            return data["accessToken"]
        # nested: {"claudeAiOauth": {"accessToken": "..."}}
        for v in data.values():
            if isinstance(v, dict) and isinstance(v.get("accessToken"), str):
                return v["accessToken"]
    m = re.search(r'"accessToken"\s*:\s*"([^"]+)"', blob)
    if m:
        return m.group(1)
    # Raw token (no JSON wrapper) — must look plausible (sk-ant-... etc.)
    if re.fullmatch(r"[A-Za-z0-9_\-.~+/=]{20,}", blob):
        return blob
    return None


def _read_token_keychain() -> str | None:
    try:
        out = subprocess.run(
            [
                "security",
                "find-generic-password",
                "-s",
                KEYCHAIN_SERVICE,
                "-a",
                getpass.getuser(),
                "-w",
            ],
            check=True,
            capture_output=True,
            text=True,
            timeout=10,
        )
    except subprocess.CalledProcessError as e:
        log(f"Keychain read failed (rc={e.returncode}): {e.stderr.strip()}")
        return None
    except (FileNotFoundError, subprocess.TimeoutExpired) as e:
        log(f"Keychain access error: {e}")
        return None
    return _extract_access_token(out.stdout)


def _read_token_file() -> str | None:
    try:
        raw = CREDENTIALS_PATH.read_text()
    except OSError as e:
        log(f"Error reading credentials: {e}")
        return None
    return _extract_access_token(raw)


def read_token() -> str | None:
    if sys.platform == "darwin":
        return _read_token_keychain()
    return _read_token_file()


def load_cached_address() -> str | None:
    if not SAVED_ADDR_FILE.exists():
        return None
    addr = SAVED_ADDR_FILE.read_text().strip()
    # Accept both Linux MAC (AA:BB:CC:DD:EE:FF) and macOS CoreBluetooth UUID
    # (E621E1F8-C36C-495A-93FC-0C247A3E6E5F).
    if re.fullmatch(r"(?:[0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}", addr) or re.fullmatch(
        r"[0-9A-Fa-f]{8}-(?:[0-9A-Fa-f]{4}-){3}[0-9A-Fa-f]{12}", addr
    ):
        return addr
    log("Cached address malformed, discarding")
    SAVED_ADDR_FILE.unlink(missing_ok=True)
    return None


def save_address(addr: str) -> None:
    SAVED_ADDR_FILE.parent.mkdir(parents=True, exist_ok=True)
    SAVED_ADDR_FILE.write_text(addr)


async def scan_for_device() -> str | None:
    log(f"Scanning for '{DEVICE_NAME}' ({SCAN_TIMEOUT}s)...")
    try:
        devices = await BleakScanner.discover(timeout=SCAN_TIMEOUT)
    except BleakError as e:
        log(f"Bluetooth scan unavailable: {e}")
        return None
    for d in devices:
        if d.name == DEVICE_NAME:
            log(f"Found: {d.address}")
            return d.address
    return None


async def poll_api(token: str) -> dict | None:
    headers = dict(API_HEADERS_TEMPLATE)
    headers["Authorization"] = f"Bearer {token}"
    try:
        async with httpx.AsyncClient(timeout=20.0) as http:
            resp = await http.post(API_URL, headers=headers, json=API_BODY)
    except httpx.HTTPError as e:
        log(f"API call failed: {e}")
        return None

    def hdr(name: str, default: str = "0") -> str:
        return resp.headers.get(name, default)

    now = time.time()

    def reset_minutes(reset_ts: str) -> int:
        try:
            r = float(reset_ts)
        except ValueError:
            return 0
        mins = (r - now) / 60.0
        return int(round(mins)) if mins > 0 else 0

    def pct(util: str) -> int:
        try:
            return int(round(float(util) * 100))
        except ValueError:
            return 0

    lt = time.localtime(now)
    payload = {
        "s": pct(hdr("anthropic-ratelimit-unified-5h-utilization")),
        "sr": reset_minutes(hdr("anthropic-ratelimit-unified-5h-reset")),
        "w": pct(hdr("anthropic-ratelimit-unified-7d-utilization")),
        "wr": reset_minutes(hdr("anthropic-ratelimit-unified-7d-reset")),
        "st": hdr("anthropic-ratelimit-unified-5h-status", "unknown"),
        "t": lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec,
        "d": time.strftime("%a, %d %b %Y", lt),
        "ok": True,
    }
    return payload


def _ascii_clean(text: str) -> str:
    """Make text safe for the device's ASCII-only fonts and byte-chunking."""
    repl = {
        "‘": "'", "’": "'", "“": '"', "”": '"',
        "–": "-", "—": "-", "…": "...", "•": "*",
    }
    for k, v in repl.items():
        text = text.replace(k, v)
    return text.encode("ascii", "ignore").decode("ascii")


class Session:
    def __init__(self, client: BleakClient) -> None:
        self.client = client
        self.refresh_requested = asyncio.Event()
        self.write_lock = asyncio.Lock()
        self.light_lock = asyncio.Lock()
        self.chat_busy = False
        self._chat_task: asyncio.Task | None = None
        self.voice_pcm = bytearray()
        self.voice_sample_rate = 16000
        self.voice_channels = 1
        self.voice_expected_seq = 0
        self.voice_receiving = False
        self.voice_last_packet_at = 0.0
        self.voice_seq_jump_count = 0

    def _on_req(self, _char, data: bytearray) -> None:
        """REQ notify handler.

        0x01 = refresh, 0x10+ = chat, 0x20 = open app,
        0x30/0x31 = light on/off, 0x32 + pct = brightness,
        0x33 + r/g/b = color, 0x34 + pct/r/g/b = scene,
        0x35 = red alert flash, 0x40 + utf8 = text command,
        0x50/0x51/0x52/0x53 = voice start/chunk/end/abort.
        """
        if not data:
            return
        code = data[0]
        if code == 0x01:
            log("Refresh requested by device")
            self.refresh_requested.set()
        elif 0x10 <= code <= 0x1F:
            self._chat_task = asyncio.create_task(self.handle_chat(code - 0x10))
        elif code == 0x20:
            log("Open Claude app requested by device")
            try:
                if sys.platform == "darwin":
                    subprocess.Popen(["open", "-a", "Claude"])
                else:
                    subprocess.Popen(["xdg-open", "https://claude.ai"])
            except OSError as e:
                log(f"Failed to open Claude: {e}")
        elif code == 0x30:
            asyncio.create_task(self.handle_light("on"))
        elif code == 0x31:
            asyncio.create_task(self.handle_light("off"))
        elif code == 0x32 and len(data) >= 2:
            asyncio.create_task(self.handle_light("brightness", data[1]))
        elif code == 0x33 and len(data) >= 4:
            asyncio.create_task(self.handle_light("color", (data[1], data[2], data[3])))
        elif code == 0x34 and len(data) >= 5:
            asyncio.create_task(self.handle_light("scene", (data[1], data[2], data[3], data[4])))
        elif code == 0x35:
            asyncio.create_task(self.handle_light("alert_red"))
        elif code == 0x40 and len(data) > 1:
            try:
                text = bytes(data[1:]).decode("utf-8").strip()
            except UnicodeDecodeError:
                text = bytes(data[1:]).decode("utf-8", "ignore").strip()
            self._chat_task = asyncio.create_task(
                self.handle_chat_text(text, source="Text command")
            )
        elif code == 0x50:
            self._voice_start(data)
        elif code == 0x51 and len(data) > 3:
            self._voice_chunk(data)
        elif code == 0x52:
            self._voice_finish("end")
        elif code == 0x53:
            reason = bytes(data[1:]).decode("utf-8", "ignore").strip()
            self.voice_pcm.clear()
            self.voice_receiving = False
            log(f"Voice aborted by device: {reason or 'no reason'}")
            self._chat_task = asyncio.create_task(
                self._write(b"\x15Voice aborted")
            )
        else:
            log(f"Unknown REQ code: {code:#x}")

    def _voice_start(self, data: bytearray) -> None:
        if len(data) >= 4:
            self.voice_sample_rate = int(data[1]) | (int(data[2]) << 8)
            self.voice_channels = max(1, int(data[3]))
        else:
            self.voice_sample_rate = 16000
            self.voice_channels = 1
        self.voice_pcm.clear()
        self.voice_expected_seq = 0
        self.voice_receiving = True
        self.voice_last_packet_at = time.monotonic()
        self.voice_seq_jump_count = 0
        log(f"Voice start: {self.voice_sample_rate}Hz {self.voice_channels}ch")

    def _voice_chunk(self, data: bytearray) -> None:
        if not self.voice_receiving:
            log("Voice chunk received without start; starting implicit recording")
            self.voice_receiving = True
            self.voice_last_packet_at = time.monotonic()
        seq = int(data[1]) | (int(data[2]) << 8)
        if seq != self.voice_expected_seq:
            self.voice_seq_jump_count += 1
            if self.voice_seq_jump_count <= 5 or self.voice_seq_jump_count % 25 == 0:
                log(f"Voice chunk sequence jump: expected {self.voice_expected_seq}, got {seq}")
        self.voice_expected_seq = (seq + 1) & 0xFFFF
        if len(self.voice_pcm) + len(data) - 3 > VOICE_MAX_BYTES:
            self.voice_pcm.clear()
            self.voice_receiving = False
            log("Voice audio too large; dropping recording")
            return
        self.voice_pcm.extend(data[3:])
        self.voice_last_packet_at = time.monotonic()

    def _voice_finish(self, reason: str) -> None:
        if not self.voice_receiving and not self.voice_pcm:
            log(f"Voice finish ignored ({reason}): no recording")
            return
        audio = bytes(self.voice_pcm)
        sample_rate = self.voice_sample_rate
        channels = self.voice_channels
        jumps = self.voice_seq_jump_count
        self.voice_pcm.clear()
        self.voice_receiving = False
        self.voice_seq_jump_count = 0
        log(f"Voice finish ({reason}): {len(audio)} bytes, seq_jumps={jumps}")
        self._chat_task = asyncio.create_task(
            self.handle_voice_audio(audio, sample_rate, channels)
        )

    async def tick_voice_timeout(self) -> None:
        if not self.voice_receiving:
            return
        if time.monotonic() - self.voice_last_packet_at >= VOICE_IDLE_TIMEOUT:
            self._voice_finish("idle-timeout")

    async def setup_refresh_subscription(self) -> None:
        try:
            await self.client.start_notify(REQ_CHAR_UUID, self._on_req)
        except (BleakError, ValueError) as e:
            log(f"REQ subscription unavailable: {e}")

    async def _write(self, data: bytes) -> bool:
        async with self.write_lock:
            try:
                await self.client.write_gatt_char(RX_CHAR_UUID, data, response=False)
                return True
            except BleakError as e:
                log(f"Write failed: {e}")
                return False

    async def write_payload(self, payload: dict) -> bool:
        data = json.dumps(payload, separators=(",", ":")).encode()
        log(f"Sending: {data.decode()}")
        return await self._write(data)

    async def write_motion(self, packet: bytes) -> bool:
        """Write a motion packet and require an explicit firmware ACK."""
        async with self.write_lock:
            try:
                await self.client.write_gatt_char(RX_CHAR_UUID, packet, response=False)
                raw = bytes(await self.client.read_gatt_char(TX_CHAR_UUID))
                reply = json.loads(raw.decode())
                if reply.get("ack") is True:
                    return True
                log(f"DeskPet motion rejected by firmware: {reply}")
                return False
            except (BleakError, UnicodeDecodeError, json.JSONDecodeError, AttributeError) as exc:
                log(f"DeskPet motion ACK failed: {exc}")
                return False

    async def handle_motion_client(
        self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter
    ) -> None:
        response: dict[str, object]
        try:
            raw = await asyncio.wait_for(reader.readline(), timeout=3.0)
            if not raw:
                raise ValueError("empty request")
            command = parse_motion_request(json.loads(raw.decode()))
            if not await self.write_motion(encode_motion_packet(command)):
                raise RuntimeError("firmware did not acknowledge the motion command")
            response = {
                "ok": True,
                "action": command.action,
                "intensity": command.intensity,
                "repetitions": command.repetitions,
            }
            log(
                "DeskPet motion: "
                f"{command.action} {command.intensity} {command.repetitions}x"
            )
        except (asyncio.TimeoutError, UnicodeDecodeError, json.JSONDecodeError,
                ValueError, RuntimeError) as exc:
            response = {"ok": False, "error": str(exc)}
        writer.write(json.dumps(response, separators=(",", ":")).encode() + b"\n")
        try:
            await writer.drain()
        finally:
            writer.close()
            await writer.wait_closed()

    async def start_motion_server(self) -> asyncio.AbstractServer:
        DESKPET_SOCKET_PATH.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        DESKPET_SOCKET_PATH.unlink(missing_ok=True)
        server = await asyncio.start_unix_server(
            self.handle_motion_client, path=str(DESKPET_SOCKET_PATH)
        )
        DESKPET_SOCKET_PATH.chmod(0o600)
        log(f"DeskPet control socket: {DESKPET_SOCKET_PATH}")
        return server

    async def handle_chat(self, idx: int) -> None:
        """Answer a preset question selected by the device."""
        if not 0 <= idx < len(CHAT_QUESTIONS):
            log(f"Bad chat index: {idx}")
            return
        await self.handle_chat_text(CHAT_QUESTIONS[idx], source="Chat request")

    async def handle_chat_text(self, text: str, source: str = "Chat request") -> None:
        """Answer free text, streamed back in chunks.

        Chunks are tagged on the RX characteristic: 0x02 = text chunk,
        0x04 = response complete, 0x15 = error.
        """
        if self.chat_busy:
            log("Chat already in progress; ignoring request")
            await self._write(b"\x15Busy")
            return
        if not text:
            log(f"{source}: empty")
            await self._write(b"\x15Empty command")
            return
        self.chat_busy = True
        try:
            await self._handle_chat_text_unlocked(text, source)
        finally:
            self.chat_busy = False

    async def _handle_chat_text_unlocked(self, text: str, source: str) -> None:
        log(f"{source}: {text}")
        if await self._handle_light_chat(text):
            return

        if deepseek_chat is None:
            await self._write(b"\x15AI module unavailable")
            return
        messages = [
            {"role": "system", "content": CHAT_SYSTEM},
            {"role": "user", "content": text},
        ]
        try:
            answer = await asyncio.to_thread(deepseek_chat.chat, messages)
        except Exception as e:  # noqa: BLE001
            log(f"DeepSeek call failed: {e}")
            msg = f"AI error: {e}"[:200]
            await self._write(b"\x15" + msg.encode("ascii", "ignore"))
            return
        await self._send_chat_answer(answer)

    async def handle_voice_audio(self, audio: bytes, sample_rate: int, channels: int) -> None:
        if self.chat_busy:
            log("Chat already in progress; ignoring voice recording")
            await self._write(b"\x15Busy")
            return
        if transcribe_pcm16 is None:
            await self._write(b"\x15Voice module unavailable")
            return
        if len(audio) < 1600:
            log(f"Voice audio too short: {len(audio)} bytes")
            await self._write(b"\x15Voice too short")
            await asyncio.sleep(3)
            await self._send_speech_done()
            return

        self.chat_busy = True
        try:
            log(f"Voice audio: {len(audio)} bytes, {sample_rate}Hz, {channels}ch")
            peak, rms = _pcm16_level(audio)
            log(f"Voice level: peak={peak} rms={rms}")
            if save_pcm16_wav is not None:
                try:
                    save_pcm16_wav(
                        Path.home() / ".clawdmeter-daemon" / "last_voice.wav",
                        audio,
                        sample_rate=sample_rate,
                        channels=channels,
                    )
                except Exception as e:  # noqa: BLE001
                    log(f"Saving voice debug wav failed: {e}")
            if peak < VOICE_MIN_PEAK:
                await self._write(b"\x15Voice too quiet")
                return
            try:
                text = await asyncio.wait_for(
                    asyncio.to_thread(
                        transcribe_pcm16,
                        audio,
                        sample_rate=sample_rate,
                        channels=channels,
                    ),
                    timeout=VOICE_TRANSCRIBE_TIMEOUT,
                )
            except asyncio.TimeoutError:
                log("Voice transcription timed out")
                await self._write(b"\x15Voice timeout")
                return
            except Exception as e:  # noqa: BLE001
                log(f"Voice transcription failed: {e}")
                msg = _voice_error_text(e)
                await self._write(b"\x15" + msg.encode("ascii", "ignore"))
                return

            text = text.strip()
            if not text:
                await self._write(b"\x15Voice empty")
                return
            log(f"Voice transcript: {text}")
            if await self._handle_light_chat(text):
                return
            await self._handle_voice_chat_reply(text)
        finally:
            self.chat_busy = False

    async def _handle_voice_chat_reply(self, text: str) -> None:
        if deepseek_chat is None:
            await self._write(b"\x15AI module unavailable")
            return
        if speak_text is None:
            await self._write(b"\x15TTS module unavailable")
            return

        messages = [
            {"role": "system", "content": VOICE_CHAT_SYSTEM},
            {"role": "user", "content": text},
        ]
        try:
            answer = await asyncio.wait_for(
                asyncio.to_thread(deepseek_chat.chat, messages),
                timeout=VOICE_AI_TIMEOUT,
            )
        except asyncio.TimeoutError:
            log("Voice AI reply timed out")
            await self._write(b"\x15AI timeout")
            return
        except Exception as e:  # noqa: BLE001
            log(f"Voice AI reply failed: {e}")
            await self._write(b"\x15AI error")
            return

        answer = answer.strip()
        if not answer:
            await self._write(b"\x15AI empty")
            return
        log(f"Voice AI answer: {answer[:200]}")
        display_text = _ascii_clean(answer).strip()
        await self._send_chat_answer(display_text if display_text else "Speaking...")
        try:
            await asyncio.to_thread(speak_text, answer, logger=log)
        except Exception as e:  # noqa: BLE001
            log(f"TTS failed: {e}")
        finally:
            await self._send_speech_done()

    async def _handle_light_chat(self, text: str) -> bool:
        try:
            intent = parse_light_text(text)
        except ValueError:
            return False

        try:
            async with self.light_lock:
                await asyncio.to_thread(run_light_command, intent.action, intent.value, logger=log)
        except Exception as e:  # noqa: BLE001
            log(f"Light chat command failed: {e}")
            msg = f"Lamp error: {e}"[:200]
            await self._write(b"\x15" + msg.encode("ascii", "ignore"))
            return True

        answer = f"Lamp done: {describe_intent(intent)}"
        log(answer)
        await self._send_chat_answer(answer)
        await self._send_speech_done()
        return True

    async def _send_chat_answer(self, answer: str) -> None:
        answer = _ascii_clean(answer).strip() or "(no answer)"
        log(f"Chat answer: {len(answer)} chars")
        chunk = 160
        for i in range(0, len(answer), chunk):
            piece = answer[i:i + chunk].encode("ascii", "ignore")
            await self._write(b"\x02" + piece)
        await self._write(b"\x04")

    async def _send_speech_done(self) -> None:
        log("Voice speech done")
        await self._write(b"\x05")

    async def handle_light(self, action: str, value=None) -> None:
        async with self.light_lock:
            try:
                await asyncio.to_thread(run_light_command, action, value, logger=log)
            except Exception as e:  # noqa: BLE001
                log(f"Light command failed ({action}): {e}")


def _notify_quota_refresh(label: str) -> None:
    """Create a macOS Reminder with immediate alert (pushes to all Apple devices)."""
    title = f"Claude {label} quota refreshed"
    script = (
        'tell application "Reminders"\n'
        f'  set r to make new reminder in default list with properties '
        f'{{name:"{title}", priority:1}}\n'
        '  set due date of r to current date\n'
        '  set remind me date of r to current date\n'
        'end tell'
    )
    try:
        subprocess.run(
            ["osascript", "-e", script],
            capture_output=True, text=True, timeout=10,
        )
        log(f"Reminder created: {title}")
    except (FileNotFoundError, subprocess.TimeoutExpired) as e:
        log(f"Reminder creation failed: {e}")


async def connect_and_run(address: str, stop_event: asyncio.Event) -> bool:
    """Connect to a known address and poll until disconnected or stopped.

    Returns True if the connection was used successfully (so the caller
    keeps the cached address), False if the connection failed and the
    cache should be invalidated.
    """
    log(f"Connecting to {address}...")
    client = BleakClient(address)
    try:
        await client.connect()
    except (BleakError, asyncio.TimeoutError) as e:
        log(f"Connection failed: {e}")
        return False

    if not client.is_connected:
        log("Connection failed (no error but not connected)")
        return False

    log("Connected")
    session = Session(client)
    motion_server: asyncio.AbstractServer | None = None

    last_poll = 0.0
    used_successfully = False
    prev_s: int | None = None
    prev_w: int | None = None
    try:
        await session.setup_refresh_subscription()
        motion_server = await session.start_motion_server()
        while client.is_connected and not stop_event.is_set():
            await session.tick_voice_timeout()
            now = time.time()
            elapsed = now - last_poll
            if session.refresh_requested.is_set() or elapsed >= POLL_INTERVAL:
                session.refresh_requested.clear()
                token = read_token()
                if not token:
                    log("No token; skipping poll")
                else:
                    payload = await poll_api(token)
                    if payload is not None:
                        if await session.write_payload(payload):
                            last_poll = time.time()
                            used_successfully = True
                            cur_s, cur_w = payload["s"], payload["w"]
                            if prev_s is not None and prev_s > 0 and cur_s == 0:
                                _notify_quota_refresh("session")
                            if prev_w is not None and prev_w > 0 and cur_w == 0:
                                _notify_quota_refresh("weekly")
                            prev_s, prev_w = cur_s, cur_w

            try:
                timeout = 0.25 if session.voice_receiving else TICK
                await asyncio.wait_for(session.refresh_requested.wait(), timeout=timeout)
            except asyncio.TimeoutError:
                pass
    finally:
        if motion_server is not None:
            motion_server.close()
            await motion_server.wait_closed()
        DESKPET_SOCKET_PATH.unlink(missing_ok=True)
        try:
            await client.disconnect()
        except BleakError:
            pass

    log("Device disconnected" if not stop_event.is_set() else "Stopping")
    return used_successfully


async def main() -> None:
    stop_event = asyncio.Event()
    loop = asyncio.get_running_loop()

    def _stop(*_args: object) -> None:
        log("Daemon stopping")
        stop_event.set()

    for sig in (signal.SIGINT, signal.SIGTERM):
        try:
            loop.add_signal_handler(sig, _stop)
        except NotImplementedError:
            signal.signal(sig, _stop)

    log("=== Claude Usage Tracker Daemon (BLE, macOS) ===")
    log(f"Poll interval: {POLL_INTERVAL}s")

    backoff = 1
    while not stop_event.is_set():
        address = load_cached_address()
        if not address:
            address = await scan_for_device()
            if address:
                save_address(address)
            else:
                log(f"Device not found, retrying in {backoff}s...")
                try:
                    await asyncio.wait_for(stop_event.wait(), timeout=backoff)
                except asyncio.TimeoutError:
                    pass
                backoff = min(backoff * 2, 60)
                continue

        ok = await connect_and_run(address, stop_event)
        if not ok:
            log("Invalidating cached address")
            SAVED_ADDR_FILE.unlink(missing_ok=True)
            try:
                await asyncio.wait_for(stop_event.wait(), timeout=backoff)
            except asyncio.TimeoutError:
                pass
            backoff = min(backoff * 2, 60)
        else:
            backoff = 1


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        sys.exit(0)
