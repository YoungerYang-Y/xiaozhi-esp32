"""Validate the actual host decoder against framed and mixed serial data."""

import importlib.util
import json
from pathlib import Path
import unittest
import zlib

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("export_home_logs", ROOT / "scripts/export_home_logs.py")
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)
Decoder = MODULE.Decoder


def frames(payload):
    crc = zlib.crc32(payload)
    result = [f"@HOMELOG BEGIN 12345678 {len(payload)} {crc:08x} 1 2 3 4 5 6\n".encode()]
    for offset in range(0, len(payload), 64):
        part = payload[offset:offset + 64]
        result.append(f"@HOMELOG DATA 12345678 {offset} {len(part)} {zlib.crc32(part):08x} {part.hex()}\n".encode())
    result.append(f"@HOMELOG END 12345678 {len(payload)} {crc:08x}\n".encode())
    return result


class HomeLogExportTests(unittest.TestCase):
    def test_noise_prefix_and_multibyte_text_preserve_exact_snapshot(self):
        payload = (json.dumps({"text": "你好小妹妹" * 40}, ensure_ascii=False) + "\n").encode()
        decoder = Decoder()
        for line in frames(payload):
            self.assertFalse(decoder.feed(b"I (100) normal ESP_LOG\n"))
            decoder.feed(b"unfinished console prefix " + line)
        self.assertTrue(decoder.done)
        self.assertEqual(decoder.data, payload)
        self.assertEqual(decoder.stats["recovered_tails"], 4)

    def test_missing_corrupt_duplicate_and_wrong_length_frames_reject(self):
        payload = b'{"text":"' + b"x" * 100 + b'"}\n'
        good = frames(payload)
        candidates = [good[:1] + good[2:], good[:2] + good[1:],
                      [good[0], good[1].replace(b" 64 ", b" 63 ")] + good[2:],
                      [good[0], good[1][:-3] + b"ff\n"] + good[2:]]
        for candidate in candidates:
            decoder = Decoder()
            with self.assertRaises(ValueError):
                for line in candidate:
                    decoder.feed(line)

    def test_empty_export_incomplete_and_invalid_json(self):
        decoder = Decoder()
        for line in frames(b""):
            decoder.feed(line)
        self.assertTrue(decoder.done)
        decoder = Decoder()
        decoder.feed(frames(b"{}\n")[0])
        self.assertFalse(decoder.done)
        for payload in (b"{}", b"bad\n", b"[]\n", b'{"text":"\xff"}\n'):
            with self.assertRaises((ValueError, UnicodeError)):
                decoder = Decoder()
                for line in frames(payload):
                    decoder.feed(line)


if __name__ == "__main__":
    unittest.main()
