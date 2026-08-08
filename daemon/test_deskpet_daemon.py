from __future__ import annotations

import asyncio
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import claude_usage_daemon
from claude_usage_daemon import Session


class FakeBleClient:
    def __init__(self) -> None:
        self.writes: list[tuple[str, bytes, bool]] = []

    async def write_gatt_char(self, uuid: str, data: bytes, response: bool) -> None:
        self.writes.append((uuid, data, response))

    async def read_gatt_char(self, uuid: str) -> bytes:
        self.read_uuid = uuid
        return b'{"ack":true}'


class DeskPetDaemonTests(unittest.IsolatedAsyncioTestCase):
    async def test_unix_socket_forwards_motion_to_ble(self) -> None:
        client = FakeBleClient()
        session = Session(client)  # type: ignore[arg-type]
        with tempfile.TemporaryDirectory() as temp_dir:
            socket_path = Path(temp_dir) / "deskpet.sock"
            with patch.object(claude_usage_daemon, "DESKPET_SOCKET_PATH", socket_path):
                server = await session.start_motion_server()
                try:
                    reader, writer = await asyncio.open_unix_connection(str(socket_path))
                    writer.write(
                        json.dumps(
                            {"action": "shake", "intensity": "normal", "repetitions": 2}
                        ).encode()
                        + b"\n"
                    )
                    await writer.drain()
                    response = json.loads((await reader.readline()).decode())
                    writer.close()
                    await writer.wait_closed()
                finally:
                    server.close()
                    await server.wait_closed()

        self.assertEqual(
            client.writes,
            [(claude_usage_daemon.RX_CHAR_UUID, b"\x60\x02\x01\x02", False)],
        )
        self.assertEqual(client.read_uuid, claude_usage_daemon.TX_CHAR_UUID)
        self.assertEqual(
            response,
            {
                "ok": True,
                "action": "shake",
                "intensity": "normal",
                "repetitions": 2,
            },
        )


if __name__ == "__main__":
    unittest.main()
