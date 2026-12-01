"""HOME logs is an explicit, migration-sensitive variant, not a global layout."""
import csv
import json
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[2]
BOARD = ROOT / 'main/boards/waveshare/esp32-s3-touch-lcd-1.85c'


class HomeLogLayoutTest(unittest.TestCase):
    def test_shared_boundaries_and_exact_capacity(self):
        rows = {}
        for row in csv.reader((ROOT / 'partitions/home/16m-logs.csv').read_text().splitlines()):
            if not row or row[0].startswith('#'):
                continue
            rows[row[0].strip()] = [cell.strip() for cell in row[1:]]
        expected = {'nvs': (0x9000, 0x4000), 'otadata': (0xd000, 0x2000),
                    'phy_init': (0xf000, 0x1000), 'ota_0': (0x20000, 0x3f0000),
                    'ota_1': (0x410000, 0x3f0000), 'assets': (0x800000, 0x700000),
                    'logs': (0xf00000, 0x100000)}
        self.assertEqual(set(rows), set(expected))
        end = 0
        for name, (offset, size) in expected.items():
            self.assertEqual(tuple(int(cell, 0) for cell in rows[name][2:4]), (offset, size))
            self.assertGreaterEqual(offset, end)
            end = offset + size
        self.assertEqual(end, 16 * 1024 * 1024)
        self.assertEqual(rows['logs'][:2], ['data', '0x40'])

    def test_distinct_variant_and_explicit_opt_in(self):
        old = json.loads((BOARD / 'config.home.json').read_text())
        new = json.loads((BOARD / 'config.home-logs.json').read_text())
        # CMake uses the hardware config.json for BOARD_TYPE; only the OTA
        # build.name distinguishes variants of this same physical board.
        hardware = json.loads((BOARD / 'config.json').read_text())
        self.assertEqual(new['type'], hardware['type'])
        self.assertEqual(old['type'], new['type'])
        self.assertNotEqual(old['builds'][0]['name'], new['builds'][0]['name'])
        settings = new['builds'][0]['sdkconfig_append']
        self.assertIn('CONFIG_HOME_LOCAL_LOGS=y', settings)
        self.assertIn('CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions/home/16m-logs.csv"', settings)
        self.assertNotIn('CONFIG_HOME_LOCAL_LOGS=y', old['builds'][0]['sdkconfig_append'])


if __name__ == '__main__':
    unittest.main()
