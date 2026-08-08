from __future__ import annotations

import unittest

from deskpet_protocol import MotionCommand, encode_motion_packet, parse_motion_request


class DeskPetProtocolTests(unittest.TestCase):
    def test_encodes_nod(self) -> None:
        command = parse_motion_request(
            {"action": "nod", "intensity": "gentle", "repetitions": 2}
        )
        self.assertEqual(command, MotionCommand("nod", "gentle", 2))
        self.assertEqual(encode_motion_packet(command), b"\x60\x01\x00\x02")

    def test_encodes_shake(self) -> None:
        command = parse_motion_request({"action": "shake"})
        self.assertEqual(encode_motion_packet(command), b"\x60\x02\x01\x01")

    def test_center_ignores_extra_repetitions(self) -> None:
        command = parse_motion_request({"action": "center", "repetitions": 2})
        self.assertEqual(command.repetitions, 1)
        self.assertEqual(encode_motion_packet(command), b"\x60\x03\x01\x01")

    def test_rejects_invalid_values(self) -> None:
        for request in (
            {"action": "dance"},
            {"action": "nod", "intensity": "hard"},
            {"action": "nod", "repetitions": 3},
            [],
        ):
            with self.subTest(request=request), self.assertRaises(ValueError):
                parse_motion_request(request)


if __name__ == "__main__":
    unittest.main()
