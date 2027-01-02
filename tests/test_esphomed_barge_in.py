import json
import unittest

import test_esphomed as fixture
import test_esphomed_native_lifecycle as lifecycle


class BargeIn(lifecycle.NativeLifecycle):
    config_fields = dict(fixture.API_HA_CONFIG, esphome_barge_in=True)

    def trigger_barge_in(self, run_end_first=False):
        self.tts_continuation(
            run_end_first=run_end_first
        )

        self.adapters["wake"].wake(100)

        messages = self.messages_for(.3)

        requests = [
            body for kind, body in messages
            if kind == 90
        ]

        self.assertEqual(
            requests,
            [fixture.num(1, 0)],
            "Barge-in must cancel the old request"
        )

        status = json.loads(
            (self.p / "status.json").read_text()
        )

        self.assertFalse(
            status["in_progress"],
            "Old session must stop immediately"
        )

    def assert_restart(self, timeout=2.0):
        messages = self.messages_for(timeout)

        starts = [
            body for kind, body in messages
            if kind == 90
        ]

        self.assertEqual(
            len(starts), 1,
            "Expected exactly one new voice session"
        )

        self.assertIn(
            fixture.num(1, 1),
            starts[0]
        )

        self.s.sendall(fixture.frame(91))
        self.barrier()

        status = json.loads(
            (self.p / "status.json").read_text()
        )

        self.assertTrue(status["in_progress"])

    def test_barge_in_restart(self):
        self.trigger_barge_in()
        self.s.sendall(self.event(2))
        self.assert_restart(timeout=.8)

    def test_barge_in_after_run_end(self):
        self.tts_continuation(run_end_first=True)
        self.adapters["wake"].wake(100)
        messages = self.messages_for(.8)
        requests = [
            body for kind, body in messages
            if kind == 90
        ]
        self.assertEqual(len(requests), 2)
        self.assertEqual(requests[0], fixture.num(1, 0))
        self.assertIn(fixture.num(1, 1), requests[1])
        self.s.sendall(fixture.frame(91))
        self.barrier()
        status = json.loads(
            (self.p / "status.json").read_text()
        )
        self.assertTrue(status["in_progress"])

    def assert_no_restart(self, duration=2.0):
        messages = self.messages_for(duration)
        self.assertFalse(any(kind == 90 for kind, _ in messages),
                         "Ambiguous or expired barge-in must not restart")
        self.assertFalse(json.loads((self.p / "status.json").read_text())["in_progress"])

    def test_barge_in_missing_run_end_discards(self):
        self.trigger_barge_in()
        self.assert_no_restart()
        # An acknowledgement after the deadline must not revive the request.
        self.s.sendall(self.event(2))
        self.assert_no_restart(.4)

    def test_barge_in_late_event_discards(self):
        self.trigger_barge_in()
        self.s.sendall(self.event(2) + self.event(8))
        self.assert_no_restart(.4)
        # A second RUN_END must not resurrect the discarded request.
        self.s.sendall(self.event(2))
        self.assert_no_restart()

    def test_fast_restart_respects_hardware_mute(self):
        self.trigger_barge_in()
        self.s.sendall(self.event(2))

        messages = self.messages_for(.10)
        self.assertFalse(
            any(kind == 90 for kind, _ in messages)
        )

        self.privacy.write_text("1\n")

        messages = self.messages_for(2.0)
        self.assertFalse(
            any(kind == 90 for kind, _ in messages),
            "Hardware mute must block accelerated restart"
        )

        status = json.loads(
            (self.p / "status.json").read_text()
        )
        self.assertFalse(status["in_progress"])

    def test_barge_in_respects_hardware_mute(self):
        self.trigger_barge_in()

        self.privacy.write_text("1\n")
        # Supply RUN_END so missing acknowledgement cannot mask a mute bug.
        self.s.sendall(self.event(2))

        messages = self.messages_for(2.0)

        self.assertFalse(
            any(kind == 90 for kind, _ in messages),
            "Muted microphone must prevent restart"
        )

        status = json.loads(
            (self.p / "status.json").read_text()
        )

        self.assertFalse(status["in_progress"])


class BargeInDefaultOff(lifecycle.NativeLifecycle):
    config_fields = dict(fixture.API_HA_CONFIG)

    def test_barge_in_disabled(self):
        self.tts_continuation()
        self.adapters["wake"].wake(100)
        messages = self.messages_for(.3)
        self.assertFalse(any(kind == 90 for kind, _ in messages),
                         "Disabled barge-in must leave the reply running")
        self.assertTrue(json.loads((self.p / "status.json").read_text())["in_progress"])


class BargeInExplicitOff(BargeInDefaultOff):
    config_fields = dict(fixture.API_HA_CONFIG, esphome_barge_in=False)


class BargeInInvalidConfig(BargeInDefaultOff):
    config_fields = dict(fixture.API_HA_CONFIG, esphome_barge_in="true")


if __name__ == "__main__":
    unittest.main()
