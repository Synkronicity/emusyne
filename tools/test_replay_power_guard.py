import subprocess
import unittest
from unittest import mock

from tools import replay_power_guard as guard


class PowerTests(unittest.TestCase):
    def test_sleep_or_clock_jump_invalidates_timing(self):
        for wall, uptime in ((110, 10), (5, 10)):
            with mock.patch.object(guard.time, "time", side_effect=[0, wall]), \
                 mock.patch.object(guard.time, "monotonic", side_effect=[0, uptime]):
                state = guard.PowerState()
                with self.assertRaisesRegex(guard.PowerError, "timing invalid"):
                    state.check()

    def test_continuous_elapsed_time_and_small_clock_slew_are_allowed(self):
        with mock.patch.object(guard.time, "time", side_effect=[0, 60.05, 120]), \
             mock.patch.object(guard.time, "monotonic", side_effect=[0, 60, 120]):
            state = guard.PowerState()
            state.check()
            state.check()

    def test_sleep_assertion_failure_rejects_replay(self):
        power = guard.PowerMonitor("unused")
        power.child, power.awake = mock.Mock(), mock.Mock()
        power.child.poll.return_value = None
        power.awake.poll.return_value = 1
        with self.assertRaisesRegex(guard.PowerError, "sleep assertion exited"):
            power.check()

    def test_monitor_cleanup_releases_sleep_assertion(self):
        power = guard.PowerMonitor("unused")
        power.child, power.awake = mock.Mock(), mock.Mock()
        with mock.patch.object(guard, "stop_owned") as stop:
            power.__exit__(None, None, None)
            self.assertEqual(stop.call_args_list,
                             [mock.call(power.child), mock.call(power.awake)])

    def test_both_sources_and_transitions_are_allowed(self):
        for first, second in (("AC Power", "Battery Power"), ("Battery Power", "AC Power")):
            state = guard.PowerState()
            for source in (first, second, first):
                state.observe(f"Now drawing from '{source}'\n")
                self.assertTrue(state.ready.is_set())
                state.check()

    def test_unknown_source_and_notification_errors_fail(self):
        for line in ("Now drawing from 'Unknown'", "Error - notification failure."):
            state = guard.PowerState()
            state.observe(line)
            with self.assertRaises(guard.PowerError):
                state.check()

    def test_battery_charge_estimate_is_not_the_power_source(self):
        state = guard.PowerState()
        state.observe("Now drawing from 'AC Power'")
        state.observe(" -InternalBattery-0 76%; discharging; present: true")
        state.check()

    def test_monitor_failure_kills_owned_replay_if_it_ignores_term(self):
        power, child = mock.Mock(), mock.Mock()
        power.check.side_effect = [None, guard.PowerError("notifications lost")]
        child.poll.return_value = None
        child.wait.side_effect = [subprocess.TimeoutExpired("replay", .5),
                                 subprocess.TimeoutExpired("replay", 2), 0]
        with mock.patch.object(guard, "PowerMonitor") as monitor, \
             mock.patch.object(guard.subprocess, "Popen", return_value=child):
            monitor.return_value.__enter__.return_value = power
            with self.assertRaisesRegex(guard.PowerError, "notifications lost"):
                guard.run_with_power_log(["replay"], power_log="unused", timeout=60)
        child.terminate.assert_called_once()
        child.kill.assert_called_once()
        monitor.return_value.__exit__.assert_called_once()

    def test_initial_power_failure_never_starts_replay(self):
        with mock.patch.object(guard, "PowerMonitor") as monitor, \
             mock.patch.object(guard.subprocess, "Popen") as launch:
            monitor.return_value.__enter__.side_effect = guard.PowerError("notifications unavailable")
            with self.assertRaises(guard.PowerError):
                guard.run_with_power_log(["replay"], power_log="unused", timeout=60)
            launch.assert_not_called()

    def test_success_checks_power_before_accepting_exit(self):
        power, child = mock.Mock(), mock.Mock()
        child.wait.return_value = 0
        child.poll.return_value = 0
        with mock.patch.object(guard, "PowerMonitor") as monitor, \
             mock.patch.object(guard.subprocess, "Popen", return_value=child):
            monitor.return_value.__enter__.return_value = power
            self.assertEqual(guard.run_with_power_log(["replay"], power_log="unused", timeout=60).returncode, 0)
        self.assertEqual(power.check.call_count, 2)
        child.terminate.assert_not_called()


if __name__ == "__main__":
    unittest.main()
