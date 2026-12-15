#!/usr/bin/env python3
"""Export HOME logs over USB Serial/JTAG, validate all frames, save UTF-8 JSONL.

Use the IDF Python environment (pyserial), close idf.py monitor first:
    python scripts/export_home_logs.py --port COM5 --output home-logs.jsonl
Export never clears device logs. Incomplete/corrupt transfers never replace output.
"""

import argparse
import json
from pathlib import Path
import re
import tempfile
import time
import zlib

MAX_BYTES = 1024 * 1024
BEGIN = re.compile(rb"@HOMELOG BEGIN ([0-9a-f]{8}) (\d+) ([0-9a-f]{8}) ((?:\d+ ){5}\d+)")
DATA = re.compile(rb"@HOMELOG DATA ([0-9a-f]{8}) (\d+) (\d+) ([0-9a-f]{8}) ([0-9a-f]+)")
END = re.compile(rb"@HOMELOG END ([0-9a-f]{8}) (\d+) ([0-9a-f]{8})")


class Decoder:
    def __init__(self):
        self.transfer = None
        self.length = 0
        self.crc = 0
        self.data = bytearray()
        self.stats = {}
        self.done = False

    def feed(self, line):
        """Ignore unrelated console lines, reject damaged or missing log frames."""
        if self.done:
            raise ValueError("transfer already complete")
        marker = line.find(b"@HOMELOG ")
        if marker < 0:
            return False
        line = line[marker:].rstrip(b"\r\n")
        if line.startswith(b"@HOMELOG ERROR "):
            raise ValueError(line.decode("ascii", errors="replace"))
        begin = BEGIN.fullmatch(line)
        if begin:
            if self.transfer is not None:
                raise ValueError("unexpected new snapshot during export")
            self.transfer, length, crc, stats = begin.groups()
            self.length, self.crc = int(length), int(crc, 16)
            if self.length > MAX_BYTES:
                raise ValueError("snapshot exceeds logs partition")
            self.stats = dict(zip(("dropped", "write_failures", "truncated", "recovered_tails",
                                   "invalid_segments", "export_failures"), map(int, stats.split())))
            return False
        data = DATA.fullmatch(line)
        if data and self.transfer is not None:
            transfer, offset, length, crc, hex_data = data.groups()
            content = bytes.fromhex(hex_data.decode("ascii"))
            if (transfer != self.transfer or int(offset) != len(self.data) or
                    int(length) != len(content) or not 0 < len(content) <= 64 or
                    len(self.data) + len(content) > self.length or
                    zlib.crc32(content) != int(crc, 16)):
                raise ValueError("invalid log data frame (ID/offset/length/CRC)")
            self.data.extend(content)
            return False
        end = END.fullmatch(line)
        if end and self.transfer is not None:
            transfer, length, crc = end.groups()
            if (transfer != self.transfer or int(length) != self.length or
                    int(crc, 16) != self.crc or len(self.data) != self.length or
                    zlib.crc32(self.data) != self.crc):
                raise ValueError("incomplete or corrupt snapshot")
            # Validate readable JSONL before committing any output file.
            text = self.data.decode("utf-8")
            if text and not text.endswith("\n"):
                raise ValueError("snapshot lacks complete final record")
            for record in text.splitlines():
                if not isinstance(json.loads(record), dict):
                    raise ValueError("log record must be a JSON object")
            self.done = True
            return True
        if self.transfer is not None:
            raise ValueError("malformed log frame")
        return False


def export(port, timeout):
    import serial  # supplied by the IDF Python environment

    decoder = Decoder()
    connection = serial.Serial(port=None, baudrate=115200, timeout=0.25, write_timeout=2)
    # Do not intentionally reset the device when opening its native USB port.
    connection.dtr = False
    connection.rts = False
    connection.port = port
    with connection:
        if hasattr(connection, "set_buffer_size"):
            connection.set_buffer_size(rx_size=4 * 1024 * 1024, tx_size=65536)
        connection.reset_input_buffer()
        connection.write(b"HOMELOG EXPORT\n")
        deadline = time.monotonic() + timeout
        pending = bytearray()
        while time.monotonic() < deadline:
            chunk = connection.read(min(max(connection.in_waiting, 1), 65536))
            if chunk:
                pending.extend(chunk)
            while True:
                newline = pending.find(b"\n")
                if newline < 0:
                    if len(pending) >= 2048:
                        raise ValueError("serial line exceeds framing bound")
                    break
                if newline + 1 > 2048:
                    raise ValueError("serial line exceeds framing bound")
                line = bytes(pending[:newline + 1])
                del pending[:newline + 1]
                if decoder.feed(line):
                    return bytes(decoder.data), decoder.stats
    raise TimeoutError("HOMELOG export timed out; device logs were retained")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, help="USB Serial/JTAG port, e.g. COM5 or /dev/ttyACM0")
    parser.add_argument("--output", required=True, type=Path, help="destination JSONL file")
    parser.add_argument("--timeout", type=float, default=100, help="whole export timeout in seconds")
    args = parser.parse_args()
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    temporary = None
    try:
        data, stats = export(args.port, args.timeout)
        with tempfile.NamedTemporaryFile(dir=args.output.parent, prefix=".home-log-", delete=False) as file:
            temporary = Path(file.name)
            file.write(data)
            file.flush()
        temporary.replace(args.output)
        temporary = None
        print(f"Saved {len(data)} bytes to {args.output}; device counters: {json.dumps(stats)}")
    except (OSError, ValueError, TimeoutError, ImportError) as error:
        parser.exit(1, f"Export failed: {error}\n")
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)


if __name__ == "__main__":
    main()
