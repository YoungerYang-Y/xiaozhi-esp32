"""Decode the actual fixed priming payload with a real local Opus decoder."""

import ctypes
import ctypes.util
import os
from pathlib import Path
import re
import unittest

from test_startup_wake_word_hint import definition


ROOT = Path(__file__).resolve().parents[2]


class HomeWakeSilenceTests(unittest.TestCase):
    def test_fixed_frame_is_valid_mono_16khz_60ms_silence(self):
        candidates = [os.environ.get("HOME_OPUS_LIBRARY"), ctypes.util.find_library("opus")]
        candidates.extend(str(path) for path in (
            Path.home() / ".local/share/mise/installs/node").glob(
                "*/lib/node_modules/@openai/codex/node_modules/@openai/codex-linux-x64/"
                "vendor/*/codex-resources/voice/lib/libopus.so.0"))
        opus = None
        for candidate in filter(None, candidates):
            try:
                opus = ctypes.CDLL(candidate)
                break
            except OSError:
                continue
        if opus is None:
            self.skipTest("requires a local Opus decoder; set HOME_OPUS_LIBRARY")

        function = definition((ROOT / "main/application_home.cc").read_text(),
                              "std::unique_ptr<AudioStreamPacket> HomeWakePrimingPacket()")
        body = re.search(r"kSilenceOpus\[\]\s*=\s*\{([^}]+)\}", function).group(1)
        payload = bytes(int(byte, 16) for byte in re.findall(r"0x[0-9a-fA-F]+", body))
        packet = (ctypes.c_ubyte * len(payload)).from_buffer_copy(payload)
        opus.opus_packet_get_nb_samples.argtypes = [ctypes.POINTER(ctypes.c_ubyte),
                                                    ctypes.c_int, ctypes.c_int]
        opus.opus_packet_get_nb_samples.restype = ctypes.c_int
        opus.opus_packet_get_nb_channels.argtypes = [ctypes.POINTER(ctypes.c_ubyte)]
        opus.opus_packet_get_nb_channels.restype = ctypes.c_int
        self.assertEqual(opus.opus_packet_get_nb_channels(packet), 1)
        self.assertEqual(opus.opus_packet_get_nb_samples(packet, len(payload), 16000), 960)

        opus.opus_decoder_create.argtypes = [ctypes.c_int, ctypes.c_int,
                                            ctypes.POINTER(ctypes.c_int)]
        opus.opus_decoder_create.restype = ctypes.c_void_p
        opus.opus_decode.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_ubyte), ctypes.c_int,
                                    ctypes.POINTER(ctypes.c_int16), ctypes.c_int, ctypes.c_int]
        opus.opus_decode.restype = ctypes.c_int
        opus.opus_decoder_destroy.argtypes = [ctypes.c_void_p]
        error = ctypes.c_int()
        decoder = opus.opus_decoder_create(16000, 1, ctypes.byref(error))
        self.assertEqual(error.value, 0)
        self.assertTrue(decoder)
        try:
            pcm = (ctypes.c_int16 * 960)()
            self.assertEqual(opus.opus_decode(decoder, packet, len(payload), pcm, 960, 0), 960)
            # 容许有损编码的最低有效位误差，不能把随机或有声 Opus 当作静音。
            self.assertLessEqual(max(abs(sample) for sample in pcm), 2)
        finally:
            opus.opus_decoder_destroy(decoder)


if __name__ == "__main__":
    unittest.main()
