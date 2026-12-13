import json
import struct
import time
import unittest

import test_esphomed as fixture
import test_esphomed_barge_in as barge


class BargeAudio(barge.BargeIn):

    def test_buffered_speech_survives_barge_in(self):

        self.tts_continuation()

        wake = self.adapters["wake"]

        # Fill the microphone ring before interruption.
        for first in range(320, 3840, 320):
            wake.samples(first)

        time.sleep(.1)

        # Wake word detected at sample 3520.
        wake.wake(3520)

        messages = self.messages_for(.2)

        requests = [
            body for kind, body in messages
            if kind == 90
        ]

        self.assertEqual(
            requests,
            [fixture.num(1, 0)]
        )

        # A late event from the previous HA session.
        self.s.sendall(self.event(2))

        # Simulate speech immediately after the wake word.
        # 60 frames of 20 ms = 1.2 seconds.
        end_sample = 23040

        for first in range(3840, end_sample, 320):
            wake.samples(first)
            time.sleep(.02)

        messages = self.messages_for(1.0)

        starts = [
            body for kind, body in messages
            if kind == 90
        ]

        self.assertEqual(len(starts), 1)
        self.assertIn(fixture.num(1, 1), starts[0])

        # HA accepts the new audio stream.
        self.s.sendall(fixture.frame(91))

        messages = self.messages_for(1.0)

        received = [
            body for kind, body in messages
            if kind == 106
        ]

        expected = []

        # Detection sample minus 200 ms preroll.
        for first in range(320, end_sample, 320):

            pcm = struct.pack(
                "<320h",
                *[(first+i) % 30000 for i in range(320)]
            )

            expected.append(fixture.text(1, pcm))

        self.assertEqual(
            len(received),
            len(expected),
            "Missing or additional audio frames"
        )

        self.assertEqual(
            received,
            expected,
            "Audio data lost, duplicated or reordered"
        )

        print(
            f"\nBARGE-IN AUDIO VERIFIED: "
            f"{len(received)} frames, "
            f"{len(received)*320} samples, "
            f"{len(received)*20} ms"
        )

    def test_stream_gap_cancels_pending_restart(self):

        self.trigger_barge_in()

        # Deliberately break microphone continuity.
        self.adapters["wake"].samples(640)
        # Allow the gap to be processed, then acknowledge the old request.
        time.sleep(.1)
        self.s.sendall(self.event(2))

        messages = self.messages_for(2.0)

        self.assertFalse(
            any(kind == 90 for kind, _ in messages),
            "Discontinuous audio must not start a new session"
        )

        status = json.loads(
            (self.p / "status.json").read_text()
        )

        self.assertFalse(status["in_progress"])

        print("\nSTREAM GAP PROTECTION VERIFIED")


if __name__ == "__main__":
    unittest.main()
