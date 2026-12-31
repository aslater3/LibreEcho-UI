#!/usr/bin/env python3
"""Production ttsd paced-PCM lookahead regression, no model/device required."""
import os
import array
import fcntl
from pathlib import Path
import select
import subprocess
import tempfile
import threading
import time
from test_wyoming_engines import adapter_call, stop_process, wait_for_socket

SENTENCES = ['The sun is shining.',
             'A light breeze moves through the trees.',
             'Birds are singing in the garden.']
SAMPLE = ' '.join(SENTENCES)
BINARY = os.environ.get('TTSD_BINARY', './build/libreecho-ttsd')


def call(path, command, args=None):
    connection, response = adapter_call(path, command, args or {})
    connection.close()
    assert response['ok'], response
    return response['data']


class Daemon:
    def __init__(self, root, name, delay=25, enabled=True, gap_ms=30000,
                 binary=BINARY, extra_env=None):
        self.fifo_path = str(Path(root) / (name + '.pcm'))
        self.socket = str(Path(root) / (name + '.sock'))
        self.marker = Path(root) / (name + '.first')
        os.mkfifo(self.fifo_path, 0o600)
        self.fd = os.open(self.fifo_path, os.O_RDWR | os.O_NONBLOCK)
        env = dict(os.environ, LE_TTS_IN_PROCESS='1', LE_TTS_STREAMING='1',
                   LE_TTS_LOOKAHEAD='1' if enabled else '0',
                   LE_TTS_MOCK_SYNTHESIS_MS_PER_CHAR=str(delay),
                   LE_TTS_ANNOUNCEMENT_BUS=self.fifo_path,
                   LE_TTS_FIRST_PCM_FILE=str(self.marker))
        env['LE_TTS_STREAM_MAX_GAP_MS'] = str(gap_ms)
        env.update(extra_env or {})
        if enabled is None:
            env.pop('LE_TTS_LOOKAHEAD', None)
        self.process = subprocess.Popen([binary, '--foreground', '--socket', self.socket],
                                        env=env, stdout=subprocess.DEVNULL,
                                        stderr=subprocess.DEVNULL)
        wait_for_socket(self.socket)

    def close(self):
        stop_process(self.process)
        os.close(self.fd)


def run(root, name, delay=25, enabled=True, batch=False, allow_stalls=False):
    daemon = Daemon(root, name, delay, enabled)
    errors = []
    done = threading.Event()
    started = time.monotonic()
    texts = [SAMPLE] if batch else SENTENCES
    def dispatch():
        try:
            for index, text in enumerate(texts):
                if index:
                    while True:
                        status = call(daemon.socket, 'status')
                        if status.get('accepts_next') or not status['speaking']:
                            break
                        time.sleep(.01)
                command = 'enqueue_speech' if enabled and index else 'speak'
                call(daemon.socket, command, {'text': text, 'request_id': name})
            while call(daemon.socket, 'status')['speaking']:
                time.sleep(.01)
        except BaseException as error:
            errors.append(error)
        finally:
            done.set()
    thread = threading.Thread(target=dispatch, daemon=True)
    thread.start()
    pcm = bytearray()
    first = last = None
    intervals = []
    pace = 0.0
    try:
        deadline = started + 20
        while time.monotonic() < deadline:
            if select.select([daemon.fd], [], [], .01)[0]:
                data = os.read(daemon.fd, 1024)
                now = time.monotonic()
                if first is None:
                    first = now
                    pace = now
                if last is not None:
                    intervals.append(now-last)
                last = now
                pcm.extend(data)
                pace = max(pace, now) + len(data) / 192000
                time.sleep(max(0, pace-time.monotonic()))
            elif done.is_set() and last is not None and time.monotonic()-last > .08:
                break
        else:
            raise AssertionError('paced playback deadline exceeded')
        thread.join(1)
        assert done.is_set() and not errors, errors
        assert first is not None
        stalls = [gap for gap in intervals if gap > .08]
        result = dict(name=name, first=round(first-started, 3),
                      completion=round(last-started, 3), bytes=len(pcm),
                      stalls=len(stalls), worst=round(max(intervals, default=0), 3),
                      excess=round(sum(gap-.08 for gap in stalls), 3))
        print(result, flush=True)
        if enabled:
            if not allow_stalls:
                assert not stalls, result
            if delay:
                expected = len(SENTENCES[0])*delay/1000
                assert expected-.08 <= first-started < expected+.35, result
        elif delay:
            assert len(stalls) == 2, result
        return bytes(pcm), result
    finally:
        daemon.close()


def cancellation(root):
    daemon = Daemon(root, 'cancel', 35)
    try:
        call(daemon.socket, 'speak', {'text': SAMPLE, 'request_id': 'old'})
        time.sleep(.1)
        start = time.monotonic()
        assert not call(daemon.socket, 'stop_speech')['speaking']
        latency = time.monotonic()-start
        assert latency < .2 and not select.select([daemon.fd], [], [], 0)[0]
        # Replacement waits for the SAME model's obsolete inference to return;
        # no obsolete PCM can escape into this new generation.
        call(daemon.socket, 'speak', {'text': 'Hi.', 'request_id': 'new'})
        output = bytearray()
        deadline = time.monotonic()+3
        last = None
        while time.monotonic() < deadline:
            if select.select([daemon.fd], [], [], .01)[0]:
                output.extend(os.read(daemon.fd, 4096))
                last = time.monotonic()
            elif last and time.monotonic()-last > .08:
                break
        assert len(output) == 57600, len(output)
        assert daemon.marker.read_text().split()[0] == 'new'
        assert not call(daemon.socket, 'status')['speaking']
        print(f'cancel preparation/replacement: ok; stop ack {latency:.4f}s', flush=True)
    finally:
        daemon.close()


def pressure(root):
    daemon = Daemon(root, 'pressure', 0)
    try:
        text = ' '.join([SENTENCES[0]] * 8)
        call(daemon.socket, 'speak', {'text': text, 'request_id': 'bounded'})
        time.sleep(.15)  # no reader: the FIFO backpressures the actual writer
        status = call(daemon.socket, 'status')
        assert status['speaking'] and 3 <= status['queued_items'] <= 8, status
        assert 4*48000 <= status['queued_frames'] < 34*48000, status
        queued = status['queued_frames']
        call(daemon.socket, 'enqueue_speech', {'text': text})
        connection, rejected = adapter_call(daemon.socket, 'enqueue_speech', {'text': text})
        connection.close()
        assert not rejected['ok'], rejected
        time.sleep(.15)
        assert call(daemon.socket, 'status')['queued_frames'] == queued
        # No fork/model replica can appear in this in-process path.
        children = Path(f'/proc/{daemon.process.pid}/task/{daemon.process.pid}/children')
        assert not children.read_text().strip()
        print(f'pressure: bounded at {queued/48000:.2f}s queued PCM; next text rejected when full', flush=True)
        call(daemon.socket, 'stop_speech')
        assert not call(daemon.socket, 'status')['speaking']
    finally:
        daemon.close()


def stalled_sink(root):
    daemon = Daemon(root, 'stalled-sink', 0, gap_ms=200)
    try:
        call(daemon.socket, 'speak', {'text': SAMPLE})
        time.sleep(.5)
        status = call(daemon.socket, 'status')
        assert status['failed'] and not status['speaking'], status
        call(daemon.socket, 'stop_speech')
        assert not call(daemon.socket, 'status')['failed']
        print('stalled sink: finite no-progress deadline and recoverable stop: ok', flush=True)
    finally:
        daemon.close()


def continuous_replacement(root, fault=False, backpressure=False, fast_reader=False):
    name = 'fault' if fault else ('backpressure' if backpressure else 'replace')
    if fast_reader:
        name += '-fast-reader'
    binary = os.environ.get('TTSD_FAULT_BINARY', './build/ttsd-lookahead-fault')
    daemon = Daemon(root, name, 0, binary=binary,
                    extra_env={'LE_TEST_FAIL_AT': '3'} if fault else {})
    done = threading.Event()
    records = []
    def reader():
        while not done.is_set():
            if backpressure and not records:
                time.sleep(.15)  # retain a real blocked-sink interval, no drain/flush
            if select.select([daemon.fd], [], [], .005)[0]:
                data = os.read(daemon.fd, 1024)
                records.append((time.monotonic(), data))
                if not fast_reader:
                    time.sleep(len(data)/192000)
    thread = threading.Thread(target=reader)
    try:
        thread.start()
        call(daemon.socket, 'speak', {'text': 'Old first. Old second. Old third.'})
        if fault:
            deadline = time.monotonic()+2
            while not call(daemon.socket, 'status')['failed']:
                assert time.monotonic() < deadline
                time.sleep(.002)
            status = call(daemon.socket, 'status')
            assert not status['speaking'] and status['queued_items'] == 0, status
        else:
            time.sleep(.08 if backpressure else .06)
            start = time.monotonic()
            call(daemon.socket, 'stop_speech')
            assert time.monotonic()-start < .2
        stopped = time.monotonic()
        # Stop/failure closes the old daemon writer even if replacement will
        # arrive immediately; only the separate reader owns its own FIFO fd.
        fds = Path(f'/proc/{daemon.process.pid}/fd')
        for fd in fds.iterdir():
            try:
                target = os.readlink(fd)
            except FileNotFoundError:
                # A transient control socket may close after readdir().
                # Keep checking the remaining descriptors for the old writer.
                continue
            assert target != daemon.fifo_path, (fd, target)
        assert daemon.process.poll() is None, 'ttsd exited during descriptor check'
        pending = array.array('i', [0])
        fcntl.ioctl(daemon.fd, 0x541B, pending, True)  # Linux FIONREAD
        assert pending[0] <= 4096, pending[0]
        if fault:
            time.sleep(.07)  # keep consuming: failure must stop old PCM on its own
            assert call(daemon.socket, 'status')['failed']
        # No synthetic drain: this same reader continuously consumes both
        # generations. A replacement has a distinct deterministic sample tag.
        call(daemon.socket, 'speak', {'text': 'New replacement.'})
        deadline = time.monotonic()+3
        while True:
            pcm = b''.join(data for _, data in records)
            samples = array.array('h', pcm)
            if samples.count(2000) >= 28800:
                break
            assert time.monotonic() < deadline
            time.sleep(.01)
        time.sleep(.08)
        done.set(); thread.join(1)
        pcm = b''.join(data for _, data in records)
        samples = array.array('h', pcm)
        split = samples.index(2000)
        assert all(x == 1000 for x in samples[:split])
        assert list(samples[split:]) == [2000]*28800, 'stale PCM interleaved after replacement'
        new_times = [at for at, data in records if 2000 in array.array('h', data)]
        if fast_reader:
            assert new_times[-1]-new_times[0] >= .27, 'writer burst/catch-up bypassed pacing'
        old_after_ack = sum(len(data) for at, data in records
                            if at > stopped and array.array('h', data).count(1000))
        # One capped FIFO chunk plus one 1024-byte reader syscall in flight.
        assert old_after_ack <= 5120, old_after_ack
        last_old = max((at for at, data in records if 1000 in array.array('h', data)), default=stopped)
        if not backpressure:
            assert last_old-stopped < .06, last_old-stopped
        print(f'{name}: continuous reader, FIFO tail <= {pending[0]} bytes, '
              f'old bytes after ack={old_after_ack}, no interleaving; '
              'downstream/device buffers untested', flush=True)
    finally:
        done.set(); thread.join(1)
        daemon.close()


def runtime_gating(root):
    cases = [('default-off', None, {}),
             ('explicit-off', False, {}),
             ('no-inprocess', True, {'LE_TTS_IN_PROCESS': '0'}),
             ('no-streaming', True, {'LE_TTS_STREAMING': '0'})]
    for name, enabled, extra in cases:
        daemon = Daemon(root, name, 0, enabled=enabled, extra_env=extra)
        try:
            assert not call(daemon.socket, 'status').get('lookahead')
            connection, response = adapter_call(daemon.socket, 'enqueue_speech', {'text': 'Not accepted.'})
            connection.close()
            assert not response['ok'], response
        finally:
            daemon.close()
    service_defaults()
    print('runtime gating: standalone, opt-out, Wyoming, fork and nonstreaming off; native service on: ok', flush=True)


def service_defaults():
    # Run the real start path up to the environment handoff, never the daemon.
    init = Path('init/libreecho-ttsd.init').read_text()
    start = init[init.index('start_service() {'):init.index('    mkdir -p ', init.index('start_service() {'))]
    probe = '''
is_running() { return 1; }
config_string() { case "$1" in voice_pipeline_mode) echo "$mode";; tts_wyoming_uri) echo tcp://localhost:10200;; *) echo "$2";; esac; }
mount_runtime() { :; }
selected_voice() { echo southern-female; }
tts_threads() { echo 3; }
DAEMON=/bin/true WYOMING_DAEMON=/bin/true SOCKET=unused MODEL_ROOT=.
''' + start + '''
    sh -c 'echo "$LE_TTS_LOOKAHEAD:$LE_TTS_NORMALIZE"'
}
start_service
'''
    with tempfile.TemporaryDirectory() as root:
        model = Path(root, 'southern-female')
        (model / 'espeak-ng-data').mkdir(parents=True)
        for name in ('model.onnx', 'tokens.txt'):
            (model / name).touch()
        for mode, flags, expected in [('local', {}, '1:1'),
                                      ('local', {'LE_TTS_NORMALIZE': '0'}, '1:0'),
                                      ('local', {'LE_TTS_LOOKAHEAD': '0'}, '0:0'),
                                      ('local', {'LE_TTS_NORMALIZE': '1'}, '1:1'),
                                      ('custom', {'LE_TTS_LOOKAHEAD': '1'}, '0:0')]:
            result = subprocess.check_output(['sh', '-ec', probe], cwd=root, text=True,
                                             env={'PATH': '/usr/bin:/bin', 'mode': mode, **flags})
            assert result.strip() == expected, (mode, flags, result)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='tts-lookahead-',
                                     dir=os.environ.get('TMPDIR')) as root:
        reference, _ = run(root, 'instant', 0)
        control, _ = run(root, 'serial-control', enabled=False)
        candidate, _ = run(root, 'async-cross-request')
        batched, _ = run(root, 'async-multisentence', batch=True)
        assert reference == control == candidate == batched, 'lost/reordered/padded PCM'
        slow, metrics = run(root, 'async-slower-producer', delay=35, allow_stalls=True)
        assert slow == reference and metrics['worst'] < .4, metrics
        cancellation(root)
        pressure(root)
        stalled_sink(root)
        continuous_replacement(root)
        continuous_replacement(root, backpressure=True)
        continuous_replacement(root, fault=True)
        continuous_replacement(root, backpressure=True, fast_reader=True)
        runtime_gating(root)
    print('tts lookahead: byte-exact paced control/candidate, cross-request, bounded async stop: ok')
