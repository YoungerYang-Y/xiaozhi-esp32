"""Exercise reminder episodes independently of uncalibrated voltage thresholds."""

import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class LowBatteryReminderTests(unittest.TestCase):
    def run_driver(self, body):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest("requires a host C++ compiler")
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "reminder.cc"
            source.write_text(
                '#include <cassert>\n#include "main/low_battery_reminder.h"\n'
                'int main() { LowBatteryReminder reminder;\n' + body + '\n}\n',
                encoding="utf-8",
            )
            binary = Path(directory) / "reminder"
            result = subprocess.run(compiler + ["-std=c++23", "-I", str(ROOT), str(source),
                                                "-o", str(binary)],
                                    capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_low_warning_does_not_yet_schedule_a_voice_reminder(self):
        self.run_driver(r'''
            reminder.Observe({true, BatteryState::Low, BatteryBand::OneBar});
            assert(reminder.PendingEpisode() == 0);
        ''')

    def test_pending_survives_unknown_and_only_plays_with_a_current_low_reading(self):
        self.run_driver(r'''
            reminder.Observe({true, BatteryState::Unknown, BatteryBand::Unknown});
            assert(reminder.PendingEpisode() == 0);
            reminder.Observe({true, BatteryState::Critical, BatteryBand::OneBar});
            const auto episode = reminder.PendingEpisode();
            assert(episode != 0 && reminder.HasPending());
            reminder.Observe({true, BatteryState::Unknown, BatteryBand::Unknown});
            assert(reminder.PendingEpisode() == 0 && reminder.HasPending());
            reminder.Observe({true, BatteryState::Critical, BatteryBand::OneBar});
            assert(reminder.PendingEpisode() == episode);
        ''')

    def test_started_episode_is_not_replayed_until_stable_recovery(self):
        self.run_driver(r'''
            reminder.Observe({true, BatteryState::Critical, BatteryBand::OneBar});
            const auto first = reminder.PendingEpisode();
            assert(!reminder.MarkStarted(0));
            assert(reminder.MarkStarted(first));
            assert(!reminder.MarkStarted(first));
            assert(!reminder.HasPending());
            reminder.Observe({true, BatteryState::Unknown, BatteryBand::Unknown});
            reminder.Observe({true, BatteryState::Critical, BatteryBand::OneBar});
            assert(reminder.PendingEpisode() == 0);
            reminder.Observe({true, BatteryState::Normal, BatteryBand::TwoBars, true});
            reminder.Observe({true, BatteryState::Critical, BatteryBand::OneBar});
            const auto second = reminder.PendingEpisode();
            assert(second != 0 && second != first);
            assert(!reminder.MarkStarted(first));
            assert(reminder.PendingEpisode() == second);
        ''')

    def test_uncalibrated_or_inconsistent_reading_cannot_trigger_or_clear_an_episode(self):
        self.run_driver(r'''
            reminder.Observe({true, BatteryState::Unclassified, BatteryBand::OneBar});
            assert(!reminder.HasPending());
            reminder.Observe({false, BatteryState::Critical, BatteryBand::OneBar});
            assert(!reminder.HasPending());
            reminder.Observe({true, BatteryState::Critical, BatteryBand::Unknown});
            assert(!reminder.HasPending());
            reminder.Observe({true, BatteryState::Critical, BatteryBand::OneBar});
            const auto episode = reminder.PendingEpisode();
            reminder.Observe({true, BatteryState::Unclassified, BatteryBand::ThreeBars});
            assert(reminder.HasPending() && reminder.PendingEpisode() == 0);
            reminder.Observe({true, BatteryState::Normal, BatteryBand::Unknown});
            assert(reminder.HasPending());
            reminder.Observe({true, BatteryState::Critical, BatteryBand::OneBar});
            assert(reminder.PendingEpisode() == episode);
        ''')

    def test_delayed_started_receipt_survives_a_transient_unknown_reading(self):
        self.run_driver(r'''
            reminder.Observe({true, BatteryState::Critical, BatteryBand::OneBar});
            const auto episode = reminder.PendingEpisode();
            // Output began before this reading and the main-task receipt is delayed.
            reminder.Observe({true, BatteryState::Unknown, BatteryBand::Unknown});
            assert(reminder.MarkStarted(episode));
            reminder.Observe({true, BatteryState::Critical, BatteryBand::OneBar});
            assert(!reminder.HasPending());
        ''')

    def test_receipt_latch_survives_restart_and_only_confirmed_recovery_clears_it(self):
        self.run_driver(r'''
            reminder.RestorePlayed(true);
            reminder.Observe({true, BatteryState::Normal, BatteryBand::TwoBars});
            reminder.Observe({true, BatteryState::Critical, BatteryBand::OneBar});
            assert(reminder.PendingEpisode() == 0 && !reminder.NeedsPersistence());
            reminder.Observe({true, BatteryState::High, BatteryBand::ThreeBars, true});
            assert(reminder.NeedsPersistence() && !reminder.Played());
            reminder.MarkPersisted();
            reminder.Observe({true, BatteryState::Critical, BatteryBand::OneBar});
            const auto episode = reminder.PendingEpisode();
            assert(episode && !reminder.NeedsPersistence()); // admission is not output
            assert(reminder.MarkStarted(episode));
            assert(reminder.NeedsPersistence() && reminder.Played());
            reminder.MarkPersisted();
            LowBatteryReminder rebooted;
            rebooted.RestorePlayed(reminder.Played());
            rebooted.Observe({true, BatteryState::Critical, BatteryBand::OneBar});
            assert(rebooted.PendingEpisode() == 0);
        ''')

    def test_wait_requires_continuous_audible_critical_data(self):
        self.run_driver(r'''
            reminder.Observe({true, BatteryState::Critical, BatteryBand::OneBar});
            assert(!reminder.InteractionWaitExpired(100, true, true));
            assert(!reminder.InteractionWaitExpired(30099, true, true));
            assert(reminder.InteractionWaitExpired(30100, true, true));
            assert(!reminder.InteractionWaitExpired(30101, false, true));
            assert(!reminder.InteractionWaitExpired(90000, true, true));
            reminder.Observe({true, BatteryState::Unknown, BatteryBand::Unknown});
            assert(!reminder.InteractionWaitExpired(120000, true, true));
            reminder.Observe({true, BatteryState::Critical, BatteryBand::OneBar});
            assert(!reminder.InteractionWaitExpired(120001, true, true));
            reminder.Observe({true, BatteryState::Low, BatteryBand::OneBar});
            assert(!reminder.InteractionWaitExpired(150001, true, true));
            reminder.Observe({true, BatteryState::Critical, BatteryBand::OneBar});
            assert(!reminder.InteractionWaitExpired(150002, true, true));
            assert(!reminder.InteractionWaitExpired(180002, true, false)); // gap
            assert(reminder.PendingEpisode() != 0 && !reminder.NeedsPersistence());
        ''')
