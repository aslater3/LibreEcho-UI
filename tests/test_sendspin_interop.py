#!/usr/bin/env python3
"""Two-player Sendspin synchronization lane (host only; never hardware).

Two complete players, each the real audio engine on the realtime fake PCM
plus a host-built sendspind, are grouped by the pinned aiosendspin server,
which streams a click every second. Each fake PCM logs the true
CLOCK_MONOTONIC time at which every click leaves its fake DAC, optionally
with its DAC crystal running fast or slow (LE_FAKE_PCM_PPM). The lane checks
that every click plays on both players and that, once the SDKs have
converged, the two players stay within the scenario's bound. What each player
reports of its own sync on its control socket is held against that. The choice
of the soft sync method is made on the same socket and on the command line.
The server also reads how much audio a player says it buffers.

Requires SENDSPIN_PLATFORM_DIR, SENDSPIN_ARCHIVE_DIR and
SENDSPIN_SERVER_PYTHON (a Python with the aiosendspin release SOURCE.lock names
installed with its "server" extra: it supplies the dependencies, while the
aiosendspin code itself is the archive-verified pin).

--long runs one scenario instead, device-clocks-3ppm: ten minutes in which each
player has a clock of its own, one 3 ppm fast and the other 3 ppm slow against
the server (clock_skew_shim.c). Its fake DAC runs on that clock too, as on a
device, where one crystal drives both. In the last minute every click must
leave both players within 20 us, measured to a fraction of a frame on the audio
the SDK delivers (sendspin_click_time.py). --skew-ppm 0 is the control: it
leaves the players' start error and whatever this host's scheduling adds.

A host that stalls for tens of milliseconds makes players lose sync and fails
the run. The result helps to tell: "stalls" names the seconds of the stream in
which a 10 ms sleep woke up late, or in which a player's thread waited for a CPU
that long in total, and "lost_sync" those in which a player gave up small
corrections. Waits for a CPU of 79 to 100 ms also occur in runs that pass, so
they alone excuse nothing. A second run beside it proves nothing either, as a
stall need not hit both.

The ports are fixed. Runs side by side need a network namespace each.
Not acoustic evidence: the DACs and the crystals are modelled.
"""
import argparse
from dataclasses import dataclass
import importlib.util
import json
import os
from pathlib import Path
import re
import socket
import statistics
import subprocess
import sys
import tempfile
import threading
import time

UI = Path(__file__).resolve().parents[1]
PORTS = 19431, 19432
CLICKS_SKIPPED = 3          # SDK convergence after stream start
DEVICE_CLOCK_BOUND_US = 20
STRAY_CLICK_US = 100_000    # farther from every scheduled click: not one of them
# The probe generates the test tone in the server's event loop. Sent all at
# once, ten minutes of it would hold up the answers to the players' time
# messages for seconds.
DEVICE_CLOCK_LEAD_S = 5
# Between a player's CLOCK_MONOTONIC and its CLOCK_MONOTONIC_RAW, so that a
# program that takes one for the other is off by this much. More than NTP puts
# between the host's own two in years.
MONO_AHEAD_US = 3_600_000_000
# What a player reports of a stream, on the control socket's terms.
SYNC_FIGURES = ('sync_error_us', 'correction_ppb', 'hard_syncs', 'underruns', 'clipped_samples',
                'clock_uncertainty_us', 'clock_round_trip_us')
SOFT_SYNC_METHODS = ['continuous', 'whole_frame']
# Bytes, as in LibreEcho 0.14.7. The server sends that much ahead, so music plays
# on that long without Wi-Fi.
MIN_ADVERTISED_BUFFER = 800_000
CORRECTION_BOUND_PPM = 25   # of the difference between the players
ERROR_BOUND_US = 100        # likewise
STALL_MS = 10               # shorter ones only show in the minute's longest
SHIM_COVERS = ('clock_gettime', 'pthread_cond_clockwait')
# These take a deadline, which the caller computes on the player's clock and
# the kernel waits for on the host's. The shim does not convert it.
SHIM_LACKS = ('clock_nanosleep', 'pthread_condattr_setclock', 'pthread_mutex_clocklock',
              'pthread_rwlock_clockrdlock', 'pthread_rwlock_clockwrlock', 'sem_clockwait',
              'timer_settime', 'timerfd_settime')

# Prints how much audio the player at argv[1] says it buffers.
BUFFER_PROBE = '''
import asyncio, sys
from aiosendspin.noise.keys import Identity
from aiosendspin.noise.trust_store import InMemoryServerPairingStore
from aiosendspin.server import ClientAddedEvent, SendspinServer

async def main():
    server = SendspinServer(asyncio.get_running_loop(), Identity.generate(), 'LibreEcho probe',
                            pairing_store=InMemoryServerPairingStore())
    added = asyncio.Queue()
    server.add_event_listener(lambda _, event: isinstance(event, ClientAddedEvent)
                              and added.put_nowait(event.client_id))
    server.connect_to_client(sys.argv[1], retry_initial_connection=True)
    client = server.get_client(await asyncio.wait_for(added.get(), 20))
    print(client.info.player_support.buffer_capacity)

asyncio.run(main())
'''


@dataclass(frozen=True)
class PlayerClock:
    """One player's clock, the same for its engine and its sendspind.

    ppm is against the server's clock, which is the host's CLOCK_MONOTONIC_RAW.
    """
    shim: Path
    ppm: float
    start_us: int

    def env(self):
        return dict(LD_PRELOAD=str(self.shim), LE_CLOCK_SKEW_PPM=repr(self.ppm),
                    LE_CLOCK_SKEW_START_US=str(self.start_us))

    def server_ns(self, monotonic_ns):
        start_ns = self.start_us * 1000
        return start_ns + (monotonic_ns - MONO_AHEAD_US * 1000 - start_ns) / (1 + self.ppm * 1e-6)


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


def onsets(path):
    if not path.exists():
        return []
    return [float(line.split('=', 1)[1]) for line in path.read_text().split() if line.startswith('onset_ns=')]


def pair_offsets(a, b, window_ns=400e6):
    """Offset (b - a, ms) for each click of a that b also played."""
    out = []
    for t in a:
        nearest = min(b, key=lambda x: abs(x - t), default=None)
        if nearest is not None and abs(nearest - t) < window_ns:
            out.append((nearest - t) / 1e6)
    return out


def compile_clock_shim(work):
    shim, probe = work / 'clock_skew_shim.so', work / 'clock_skew_probe'
    flags = ['-Wall', '-Wextra', '-Werror', '-O2']
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c99', *flags, '-shared', '-fPIC',
                    f'-DMONO_AHEAD_US={MONO_AHEAD_US}', str(UI / 'tests/clock_skew_shim.c'),
                    '-ldl', '-o', str(shim)], check=True, timeout=60)
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', *flags,
                    str(UI / 'tests/clock_skew_probe.cpp'), '-pthread', '-o', str(probe)],
                   check=True, timeout=60)
    return shim, probe


def raw_now_us():
    return time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW) // 1000


def run_clock_probe(probe, env):
    clean = {k: v for k, v in os.environ.items()
             if k != 'LD_PRELOAD' and not k.startswith('LE_CLOCK_SKEW_')}
    try:
        return subprocess.run([str(probe)], env={**clean, **env}, capture_output=True, text=True, timeout=30)
    except subprocess.TimeoutExpired:
        raise RuntimeError('clock probe: its 50 ms wait does not end') from None


def check_clock_probe(output, clock, gain_us):
    """The program saw the player's clock on every path, and the way back is right."""
    values = {name: [int(x) for x in rest] for name, *rest in map(str.split, output.splitlines())}
    for name in ('monotonic', 'steady', 'raw'):
        before, player, after = values[name]
        monotonic = player + (MONO_AHEAD_US * 1000 if name == 'raw' else 0)
        host = (before + after) / 2
        gained = (monotonic - MONO_AHEAD_US * 1000 - host) / 1000
        slack = 1 + (after - before) / 2000
        if abs(gained - gain_us) > slack:
            raise RuntimeError(f'{name}: the program gained {gained:.3f} us, not {gain_us}')
        if abs(clock.server_ns(monotonic) - host) / 1000 > slack:
            raise RuntimeError(f'{name}: converting back misses the host time by more than 1 us')
    waited_ms = values['waited'][0] / 1e6
    if not 49 <= waited_ms < 200:
        raise RuntimeError(f'a 50 ms wait took {waited_ms:.1f} ms')


def self_test(work):
    """The clock shim does what it says or stops the program, and the verdict
    of the long scenario misses nothing. Returns the shim."""
    shim, probe = compile_clock_shim(work)
    clock = PlayerClock(shim, 3.0, raw_now_us() - 100_000_000)
    result = run_clock_probe(probe, clock.env())
    if result.returncode != 0:
        raise RuntimeError(f'self-test: clock probe failed: {result.stderr}')
    check_clock_probe(result.stdout, clock, 300)
    bare = {k: v for k, v in clock.env().items() if k != 'LD_PRELOAD'}
    try:
        check_clock_probe(run_clock_probe(probe, bare).stdout, clock, 300)
    except RuntimeError:
        pass
    else:
        raise RuntimeError('self-test: a shim that is not loaded went unnoticed')
    for name, values in (('LE_CLOCK_SKEW_PPM', (None, '', ' ', '3ppm', 'nan', '1001')),
                         ('LE_CLOCK_SKEW_START_US', (None, '', '1.5', '7us', '-1', '9' * 30))):
        for value in values:
            env = {k: v for k, v in dict(clock.env(), **{name: value}).items() if v is not None}
            result = run_clock_probe(probe, env)
            if result.returncode == 0 or result.stdout or name not in result.stderr:
                raise RuntimeError(f'self-test: {name}={value!r} did not stop the program: {result}')

    def verdict(change=lambda a, b: None):
        a, b = ([5e9 + k * 1e9 for k in range(600)] for _ in range(2))
        change(a, b)
        return judge_device_clocks(a, b, 5_000_000, 600)[1]

    if verdict(lambda a, b: b.__setitem__(539, b[539] + 25_000)):
        raise RuntimeError('self-test: the bound applies to the last minute only')
    if verdict(lambda a, b: b.__setitem__(599, b[599] + 20_000)):
        raise RuntimeError('self-test: 20 us are within the bound')
    for what, change in (('20.01 us in the last minute', lambda a, b: b.__setitem__(540, b[540] + 20_010)),
                         ('a click missing in the last minute', lambda a, b: b.pop(570)),
                         ('a click missing in both players', lambda a, b: (a.pop(570), b.pop(570))),
                         ('a click missing in the first minute', lambda a, b: a.pop(0)),
                         ('a click played twice', lambda a, b: a.append(a[570] + 1e6)),
                         ('a click between two seconds', lambda a, b: b.append(b[570] + 5e8)),
                         ('two silent players', lambda a, b: (a.clear(), b.clear()))):
        if not verdict(change):
            raise RuntimeError(f'self-test: {what} went unnoticed')
    if not any('no pairs in the last minute' in p for p in verdict(lambda a, b: b.__delitem__(slice(540, None)))):
        raise RuntimeError('self-test: a last minute without pairs is not reported as such')

    log = work / 'watched.log'
    log.write_text('')
    began_us = raw_now_us()
    watch = HostWatch({'unreadable': 'no-such-pid'}, {'player': log}, sleep=lambda s: time.sleep(s + 0.03))
    log.write_text('W sendspin.sync_task: Lost sync (-37975us off)\n')
    time.sleep(0.1)
    seen = watch.report(began_us, 120)
    if not seen['stalls'] or seen['stalls'][0]['ms'] < 30 or [x['off_us'] for x in seen['lost_sync']] != [-37975]:
        raise RuntimeError(f'self-test: a stall or a lost sync went unnoticed: {seen}')
    first, second = seen['minutes']
    if first['late_sleep_ms'] is None or [first['cpu_wait_ms'], *second.values()] != [None] * 3:
        raise RuntimeError(f'self-test: a time nobody read is not marked as such: {seen["minutes"]}')
    began_us = raw_now_us()
    watch = HostWatch({'self': os.getpid()}, {})
    time.sleep(0.1)
    if watch.report(began_us, 60)['minutes'][0]['cpu_wait_ms'] is None:
        raise RuntimeError('self-test: the CPU wait of a running program was not read')
    if load('sendspin_click_time_test', UI / 'tests/test_sendspin_click_time.py').main() != 0:
        raise RuntimeError('self-test: click times are off')
    print('Sendspin interop self-test PASS', flush=True)
    return shim


def ask(path, cmd, args=None):
    """A player's answer on its control socket."""
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.settimeout(5)
        s.connect(str(path))
        s.sendall((json.dumps({'v': 1, 'id': 1, 'cmd': cmd, 'args': args or {}},
                              separators=(',', ':')) + '\n').encode())
        return json.loads(s.makefile().readline())


class StatusWatch:
    """What each player answers to "status", asked once a second and at the end.

    controls: name to control socket. answers: name to a list of (CLOCK_MONOTONIC
    in ns, data of the answer).
    """

    def __init__(self, controls):
        self.controls, self.answers, self.error = controls, {name: [] for name in controls}, None
        self.done = threading.Event()
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def run(self):
        try:
            last = False
            while not last:
                last = self.done.wait(1 if any(self.answers.values()) else 0)
                for name, path in self.controls.items():
                    self.answers[name].append((time.monotonic_ns(), self.ask(path)))
        except Exception as exc:
            self.error = exc

    @staticmethod
    def ask(path):
        answer = ask(path, 'status')
        if answer.get('ok') is not True:
            raise RuntimeError(f'{path}: {answer}')
        return answer['data']

    def stop(self):
        self.done.set()
        self.thread.join()
        if self.error:
            raise RuntimeError('a player did not answer on its control socket') from self.error
        return self.answers


class HostWatch:
    """Notes from a thread of its own when this host held up the run.

    procs: name to pid, logs: name to the sendspind log of a player.
    """

    def __init__(self, procs, logs, sleep=time.sleep):
        self.procs, self.sleep = procs, sleep
        self.logs = {name: path.open(errors='replace') for name, path in logs.items()}
        self.waits, self.lost_sync, self.error = {}, [], None
        self.stalls = []            # (when, ms, whose)
        self.done = False
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def run(self):
        try:
            looked_ns = 0
            while not self.done:
                asleep_ns = time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW)
                self.sleep(0.01)
                now_ns = time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW)
                self.stalls.append((asleep_ns, (now_ns - asleep_ns) / 1e6 - 10, 'sleep'))
                if now_ns - looked_ns > 1e9:
                    looked_ns = now_ns
                    self.look_at_players(now_ns)
            self.look_at_players(time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW))
        except Exception as exc:
            self.error = exc

    def look_at_players(self, now_ns):
        for name, pid in self.procs.items():
            for stat in Path(f'/proc/{pid}/task').glob('*/schedstat'):
                try:
                    waited_ns = int(stat.read_text().split()[1])
                except (FileNotFoundError, ProcessLookupError):
                    continue        # the thread has ended
                if stat in self.waits:
                    self.stalls.append((now_ns, (waited_ns - self.waits[stat]) / 1e6, name))
                self.waits[stat] = waited_ns
        for name, log in self.logs.items():
            self.lost_sync += [(now_ns, name, int(off))
                               for off in re.findall(r'Lost sync \((-?\d+)us off\)', log.read())]

    def report(self, first_play_us, seconds):
        """Ends the watch. Players are looked at once a second, so what is known
        about them is the second before. A time that was never read, as on a
        kernel without schedstat, is None."""
        self.done = True
        self.thread.join()
        if self.error:
            raise RuntimeError('watching the host failed') from self.error

        def second(ns):
            return round((ns / 1000 - first_play_us) / 1e6, 1)

        minutes = [dict(late_sleep_ms=None, cpu_wait_ms=None) for _ in range(seconds // 60)]
        for ns, ms, of in self.stalls:
            if 0 <= second(ns) < seconds:
                minute, kind = minutes[int(second(ns) // 60)], 'late_sleep_ms' if of == 'sleep' else 'cpu_wait_ms'
                minute[kind] = round(ms, 1) if minute[kind] is None else max(minute[kind], round(ms, 1))
        longest = sorted((x for x in self.stalls if x[1] >= STALL_MS), key=lambda x: -x[1])[:20]
        return dict(
            minutes=minutes,
            stalls=[dict(second=second(ns), ms=round(ms, 1), of=of) for ns, ms, of in longest],
            lost_sync=[dict(second=second(ns), player=name, off_us=off) for ns, name, off in self.lost_sync])


def check_clock_bindings(name, proc, prefix, shim):
    """Every clock read of the running program and its libraries is the shim's."""
    path = Path(f'{prefix}.{proc.pid}')
    if not path.exists():
        raise RuntimeError(f'{name}: no dynamic linking, so no clock shim either')
    found = {}
    for source, target, symbol in re.findall(
            r'binding file (\S+) \[\d+\] to (\S+) \[\d+\]: normal symbol `(\w+)\'', path.read_text()):
        if source != str(shim):
            found.setdefault(symbol, set()).add((source, target))
    outside = [(symbol, *pair) for symbol in SHIM_COVERS for pair in found.get(symbol, ())
               if pair[1] != str(shim)]
    unknown = [(symbol, *pair) for symbol in SHIM_LACKS for pair in found.get(symbol, ())]
    if 'clock_gettime' not in found or outside or unknown:
        raise RuntimeError(f'{name}: not on its own clock: bypasses {outside}, not covered {unknown}, '
                           f'clock_gettime {found.get("clock_gettime")}')


def sync_figures(answers, clicks_ns):
    """The least, median and greatest of what a player reported of its sync once
    its clicks had settled. Returns (summary or None, problems)."""
    problems = []
    if len(clicks_ns) <= CLICKS_SKIPPED:
        return None, ['too few clicks to judge its figures by']
    if any(data[key] is not None for _, data in (answers[0], answers[-1]) for key in SYNC_FIGURES):
        problems.append('figures without a stream')
    # Settled as the clicks are, and all of it in the stream.
    settled = [data for t, data in answers if clicks_ns[CLICKS_SKIPPED] < t < clicks_ns[-1]]
    if not settled or any(type(data[key]) is not int for data in settled for key in SYNC_FIGURES):
        return None, problems + ['no figures in the stream']
    values = {key: [data[key] for data in settled] for key in SYNC_FIGURES}
    return {key: [min(v), round(statistics.median(v)), max(v)] for key, v in values.items()}, problems


def compare_figures(a, b, ppm_apart, offset_us):
    """Two players' figures against how far apart their DACs run and how far b
    plays after a. Only differences: the server's clock drifts against both."""
    problems = []
    correction = (a['correction_ppb'][1] - b['correction_ppb'][1]) / 1000
    if abs(correction - ppm_apart) > CORRECTION_BOUND_PPM:
        problems.append(f'corrections are {correction} ppm apart, the DACs {ppm_apart}')
    # The one that runs ahead of the server more plays earlier.
    error = a['sync_error_us'][1] - b['sync_error_us'][1]
    if abs(error - offset_us) > ERROR_BOUND_US:
        problems.append(f'sync errors are {error} us apart, the clicks {round(offset_us)}')
    return problems


def start_player(host, engine, sendspind, work, name, port, ppm, profile, extra_us=0, clock=None,
                 options=()):
    root = work / name
    root.mkdir()
    (root / 'master.volume').write_text('80\n')
    log = work / f'{name}-onsets.log'
    env = dict(os.environ, LE_AUDIO_ENGINE_SENDSPIN_PROFILE_DIR=str(profile),
               LE_FAKE_PCM_REALTIME='1', LE_FAKE_PCM_PPM=str(ppm),
               LE_FAKE_PCM_ONSET_LOG=str(log), LE_FAKE_PCM_EXTRA_LATENCY_US=str(extra_us))
    if clock:
        env['LE_FAKE_PCM_CLICK_LOG'] = str(work / f'{name}-clicks.log')
    player_env = dict(os.environ)
    bindings = {part: work / f'{name}-{part}-bindings' for part in ('engine', 'sendspind')}
    if clock:
        linker = dict(clock.env(), LD_BIND_NOW='1', LD_DEBUG='bindings')
        env.update(linker, LD_DEBUG_OUTPUT=str(bindings['engine']))
        player_env.update(linker, LD_DEBUG_OUTPUT=str(bindings['sendspind']))
    engine_out = (work / f'{name}-engine.log').open('wb')
    engine_proc = subprocess.Popen([str(engine), str(root)], stdout=engine_out, stderr=engine_out, env=env)
    socket = root / 'sendspin.sock'
    deadline = time.monotonic() + 10
    while not socket.exists():
        if engine_proc.poll() is not None or time.monotonic() > deadline:
            raise RuntimeError(f'{name}: engine did not bind its sink')
        time.sleep(0.02)
    player_out = (work / f'{name}-sendspind.log').open('wb')
    player = subprocess.Popen([str(sendspind), '--run', '--dev-allow-unpaired', '--quiet',
                               '--socket', str(socket), '--port', str(port), '--name', name,
                               '--control-socket', str(control_socket(work, name)), *options],
                              stdout=player_out, stderr=player_out, env=player_env)
    procs = [player, engine_proc]
    if clock:
        try:
            wait_listening(port)
            check_clock_bindings(f'{name} engine', engine_proc, bindings['engine'], clock.shim)
            check_clock_bindings(f'{name} sendspind', player, bindings['sendspind'], clock.shim)
        except RuntimeError:
            stop(procs)
            raise
    return procs, log


def control_socket(work, name):
    return work / name / 'control.sock'


def stop(procs):
    for proc in procs:
        if proc.poll() is None:
            proc.terminate()
    for proc in procs:
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5)


def listening(port):
    hex_port = f':{port:04X} '
    for table in ('/proc/net/tcp', '/proc/net/tcp6'):
        try:
            if any(hex_port in line and line.split()[3] == '0A' for line in open(table).readlines()[1:]):
                return True
        except OSError:
            pass
    return False


def wait_listening(port, deadline_s=15):
    end = time.monotonic() + deadline_s
    while time.monotonic() < end:
        if listening(port):
            return
        time.sleep(0.05)
    raise RuntimeError(f'player on port {port} never listened')


def check_server(server_python, server_tree, version):
    """The installed release fits the pin, and the pinned tree is the code that runs."""
    probe = subprocess.run(
        [server_python, '-c', 'import aiosendspin, importlib.metadata as m; '
         'print(m.version("aiosendspin")); print(aiosendspin.__file__)'],
        env=dict(os.environ, PYTHONPATH=str(server_tree)), capture_output=True, text=True, timeout=60)
    if probe.returncode != 0:
        raise RuntimeError(f'{server_python}: no usable aiosendspin:\n{probe.stderr[-2000:]}')
    installed, imported = probe.stdout.splitlines()
    if installed != version:
        raise RuntimeError(f'{server_python} has aiosendspin {installed}, SOURCE.lock pins {version}')
    if not Path(imported).resolve().is_relative_to(server_tree):
        raise RuntimeError(f'the server would run {imported}, not the pinned {server_tree}')


def play(args, ctx, label, seconds, ppm=(0, 0), extra_b_us=0, clocks=(None, None), lead_s=0,
         ask_status=False):
    """Stream `seconds` clicks to both players. Returns the evidence directory,
    each player's click times, the server's output, what the players answered on
    their control sockets if they are to be asked, and with clocks a watch over
    the host."""
    for port in PORTS:
        if listening(port):
            raise RuntimeError(f'port {port} is taken: another run needs a network namespace of its own')
    work = ctx['work'] / label
    work.mkdir()
    procs, watch = [], None
    try:
        pa, log_a = start_player(*ctx['players'], work, 'player-a', PORTS[0], ppm[0], ctx['profile'],
                                 clock=clocks[0])
        procs += pa
        pb, log_b = start_player(*ctx['players'], work, 'player-b', PORTS[1], ppm[1], ctx['profile'],
                                 extra_b_us, clocks[1])
        procs += pb
        for port in PORTS:
            wait_listening(port)
        if clocks[0]:
            watch = HostWatch(
                {f'{name} {part}': proc.pid for name, pair in (('player-a', pa), ('player-b', pb))
                 for part, proc in zip(('sendspind', 'engine'), pair)},
                {name: work / f'{name}-sendspind.log' for name in ('player-a', 'player-b')})
        status = (StatusWatch({name: control_socket(work, name) for name in ('player-a', 'player-b')})
                  if ask_status else None)
        env = dict(os.environ, PYTHONPATH=str(ctx['server_tree']))
        server = subprocess.run(
            [args.server_python, str(ctx['probe']),
             *(f'ws://127.0.0.1:{port}/sendspin' for port in PORTS), '--seconds', str(seconds), '--tone', '0',
             '--level-db', '-6', '--lead', str(lead_s)],
            env=env, capture_output=True, text=True, timeout=seconds + 90)
        (work / 'server.log').write_text(server.stdout + server.stderr)
        if server.returncode != 0:
            raise RuntimeError(f'{label}: server failed:\n{server.stderr[-2000:]}')
        answers = status.stop() if status else None
    finally:
        stop(procs)
    return work, onsets(log_a), onsets(log_b), server.stdout, answers, watch


def check_soft_sync_choice(ctx):
    """A player says which soft sync methods it has and which it uses next, and
    takes another without a restart. Returns the problems."""
    work, problems = ctx['work'] / 'soft-sync-choice', []
    work.mkdir()

    def expect(what, answer, wanted):
        if answer != wanted:
            problems.append(f'{what}: {answer}, not {wanted}')

    for name, options, first in (('unset', (), 'continuous'),
                                 ('chosen', ('--soft-sync', 'whole_frame'), 'whole_frame')):
        procs, _ = start_player(*ctx['players'], work, name, PORTS[0], 0, ctx['profile'], options=options)
        try:
            wait_listening(PORTS[0])
            control = control_socket(work, name)

            def status():
                data = StatusWatch.ask(control)
                return data['soft_sync'], data['soft_sync_methods']

            expect(f'{name}, at first', status(), (first, SOFT_SYNC_METHODS))
            for method in (*SOFT_SYNC_METHODS, 'whole_frame'):
                answer = ask(control, 'set_soft_sync', {'method': method})
                expect(f'{name}, {method}', (answer['ok'], answer.get('data')), (True, {'soft_sync': method}))
                expect(f'{name}, status after {method}', status(), (method, SOFT_SYNC_METHODS))
            for args in ({'method': 'fast'}, {'method': 1}, {}):
                expect(f'{name}, {args}', ask(control, 'set_soft_sync', args)['ok'], False)
            expect(f'{name}, after wrong methods', status(), ('whole_frame', SOFT_SYNC_METHODS))
            expect(f'{name}, still running', procs[0].poll(), None)
        finally:
            stop(procs)
    return problems


def check_advertised_buffer(args, ctx):
    """The server can fill at least MIN_ADVERTISED_BUFFER. Returns the problems."""
    work = ctx['work'] / 'advertised-buffer'
    work.mkdir()
    procs, _ = start_player(*ctx['players'], work, 'player', PORTS[0], 0, ctx['profile'])
    try:
        wait_listening(PORTS[0])
        probe = subprocess.run([args.server_python, '-c', BUFFER_PROBE, f'ws://127.0.0.1:{PORTS[0]}/sendspin'],
                               env=dict(os.environ, PYTHONPATH=str(ctx['server_tree'])),
                               capture_output=True, text=True, timeout=60)
    finally:
        stop(procs)
    if probe.returncode != 0:
        raise RuntimeError(f'advertised-buffer: server failed:\n{probe.stderr[-2000:]}')
    advertised = int(probe.stdout)
    print('interop', json.dumps(dict(scenario='advertised-buffer', bytes=advertised)), flush=True)
    if advertised < MIN_ADVERTISED_BUFFER:
        return [f'the player advertises {advertised} bytes, less than {MIN_ADVERTISED_BUFFER}']
    return []


def stream_codecs(work):
    # The players advertise FLAC first: the pinned server must stream FLAC,
    # which the SDK decodes before the engine sink.
    codecs = {}
    for name in ('player-a', 'player-b'):
        text = (work / f'{name}-sendspind.log').read_text(errors='replace')
        codecs[name] = sorted(set(m.split(',')[0].strip() for m in
                                  text.split('Processed new codec header:')[1:]))
    return codecs


def scenario(args, ctx, label, ppm_a, ppm_b, seconds, bound_ms, extra_b_us=0, expect_ms=None):
    work, a, b, _, answers, _ = play(args, ctx, label, seconds, (ppm_a, ppm_b), extra_b_us,
                                    ask_status=True)
    codecs = stream_codecs(work)
    offsets = pair_offsets(a, b)
    settled = offsets[CLICKS_SKIPPED:]
    result = dict(scenario=label, ppm=[ppm_a, ppm_b], clicks_sent=seconds, clicks_a=len(a),
                  clicks_b=len(b), paired=len(offsets),
                  settled_median_ms=round(statistics.median(settled), 3) if settled else None,
                  settled_max_abs_ms=round(max(abs(x) for x in settled), 3) if settled else None,
                  bound_ms=bound_ms, codecs=codecs, offsets_ms=[round(x, 3) for x in offsets])
    problems = []
    for name, clicks in (('player-a', a), ('player-b', b)):
        result[name], wrong = sync_figures(answers[name], clicks)
        problems += [f'{name}: {p}' for p in wrong]
    if result['player-a'] and result['player-b'] and settled:
        # A latency the output is wrong about shows in the clicks only.
        problems += compare_figures(result['player-a'], result['player-b'], ppm_a - ppm_b,
                                    1000 * statistics.median(settled) - extra_b_us)
    print('interop', json.dumps(result), flush=True)
    if any(c != ['flac'] for c in codecs.values()):
        problems.append(f'stream was not FLAC: {codecs}')
    if min(len(a), len(b), len(offsets)) < seconds:
        problems.append(f'clicks lost (sent {seconds}, a {len(a)}, b {len(b)}, paired {len(offsets)})')
    if expect_ms is not None:
        # Detector check: a known uncompensated offset must be measured.
        if not settled or abs(result['settled_median_ms'] - expect_ms) > bound_ms:
            problems.append(f'did not measure the injected {expect_ms} ms offset')
    elif not settled or result['settled_max_abs_ms'] > bound_ms:
        problems.append(f'players drifted apart beyond {bound_ms} ms')
    return result, problems


def scheduled_clicks(times_ns, first_play_us, seconds):
    """Error (us) of each click against the server's schedule, by its second in
    the stream, and the clicks that are none of the scheduled ones."""
    errors, stray = {}, []
    for t in times_ns:
        since_start_us = t / 1000 - first_play_us
        second = round(since_start_us / 1e6)
        error = since_start_us - second * 1e6
        if 0 <= second < seconds and abs(error) < STRAY_CLICK_US and second not in errors:
            errors[second] = error
        else:
            stray.append(round(since_start_us / 1e6, 6))
    return errors, stray


def judge_device_clocks(a_ns, b_ns, first_play_us, seconds):
    """Click times on the server's clock. Returns (result, problems)."""
    (a, stray_a), (b, stray_b) = (scheduled_clicks(x, first_play_us, seconds) for x in (a_ns, b_ns))
    problems, minutes = [], []
    for name, errors, stray in (('a', a, stray_a), ('b', b, stray_b)):
        missing = [k for k in range(seconds) if k not in errors]
        if missing:
            problems.append(f'player {name} lost {len(missing)} clicks, at seconds {missing[:20]}')
        if stray:
            problems.append(f'player {name} played {len(stray)} clicks off schedule or twice, '
                            f'at seconds {stray[:20]}')
    for first in range(0, seconds, 60):
        pairs = [(a[k], b[k]) for k in range(first, first + 60) if k in a and k in b]
        apart = [y - x for x, y in pairs]
        minutes.append(dict(
            minute=first // 60 + 1, pairs=len(pairs),
            max_abs_us=round(max(map(abs, apart)), 1) if apart else None,
            median_us=round(statistics.median(apart), 1) if apart else None,
            a_us=round(statistics.median(x for x, _ in pairs), 1) if apart else None,
            b_us=round(statistics.median(y for _, y in pairs), 1) if apart else None,
            both_us=round(statistics.median((x + y) / 2 for x, y in pairs), 1) if apart else None))
    if not apart:
        problems.append(f'no pairs in the last minute ({minutes[-1]["minute"]})')
    elif max(map(abs, apart)) > DEVICE_CLOCK_BOUND_US:
        problems.append(f'the players are {max(map(abs, apart)):.2f} us apart in minute '
                        f'{minutes[-1]["minute"]}, more than {DEVICE_CLOCK_BOUND_US}')
    return dict(bound_us=DEVICE_CLOCK_BOUND_US, minutes=minutes), problems


def device_clocks(args, ctx, shim, ppm, seconds):
    label = f'device-clocks-{ppm:g}ppm'
    measure = load('sendspin_click_time', UI / 'tests/sendspin_click_time.py')
    start_us = raw_now_us()
    clocks = PlayerClock(shim, ppm, start_us), PlayerClock(shim, -ppm, start_us)
    work, *whole_frames, server, _, watch = play(args, ctx, label, seconds, clocks=clocks, lead_s=DEVICE_CLOCK_LEAD_S)
    first_play = re.search(r'^stream_first_play_us (\d+)$', server, re.M)
    if not first_play:
        raise RuntimeError(f'{label}: the server did not report when the stream starts')
    first_play_us = int(first_play[1])
    host = watch.report(first_play_us, seconds)
    (a, broken_a), (b, broken_b) = (
        [[clock.server_ns(t) for t in times] for times in measure.read_clicks(work / f'{name}-clicks.log')]
        for clock, name in zip(clocks, ('player-a', 'player-b')))
    whole_frames = [[clock.server_ns(t) for t in times] for clock, times in zip(clocks, whole_frames)]
    (work / 'clicks.json').write_text(json.dumps(dict(
        first_play_us=first_play_us, a_ns=a, b_ns=b, broken_a_ns=broken_a, broken_b_ns=broken_b,
        whole_frame_a_ns=whole_frames[0], whole_frame_b_ns=whole_frames[1])) + '\n')
    result, problems = judge_device_clocks(a, b, first_play_us, seconds)
    for name, broken in (('a', broken_a), ('b', broken_b)):
        if broken:
            problems.append(f'player {name} did not play {len(broken)} clicks whole, at seconds '
                            f'{[round((t / 1000 - first_play_us) / 1e6, 1) for t in broken[:20]]}')
    for minute, coarse, held_up in zip(result['minutes'],
                                       judge_device_clocks(*whole_frames, first_play_us, seconds)[0]['minutes'],
                                       host.pop('minutes')):
        minute.update(held_up, whole_frame_max_us=coarse['max_abs_us'])
    codecs = stream_codecs(work)
    if any(c != ['flac'] for c in codecs.values()):
        problems.append(f'stream was not FLAC: {codecs}')
    print('interop', json.dumps(dict(scenario=label, clock_ppm=[c.ppm for c in clocks],
                                     clicks_sent=seconds, clicks_a=len(a), clicks_b=len(b),
                                     codecs=codecs, **host, **result)), flush=True)
    print('minute  pairs  max |b-a|  median b-a  a late  b late  both late  '
          'whole frames: max |b-a| (us)  late sleep  CPU wait (ms)')
    for m in result['minutes']:
        print('{minute:6}  {pairs:5}  {max_abs_us!s:>9}  {median_us!s:>10}  {a_us!s:>6}  {b_us!s:>6}  '
              '{both_us!s:>9}  {whole_frame_max_us!s:>28}  {late_sleep_ms!s:>10}  {cpu_wait_ms!s:>13}'.format(
                  **{key: 'n/a' if value is None else value for key, value in m.items()}))
    sys.stdout.flush()
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--long', action='store_true', help='players with clocks of their own, ten minutes')
    parser.add_argument('--skew-ppm', type=float, help='with --long: +N and -N ppm, default 3')
    parser.add_argument('--seconds', type=int, help='default 30, with --long 600')
    parser.add_argument('--server-python', default=os.environ.get('SENDSPIN_SERVER_PYTHON'))
    args = parser.parse_args()
    if args.skew_ppm is None:
        args.skew_ppm = 3.0
    elif not args.long:
        parser.error('--skew-ppm needs --long')
    if args.seconds is None:
        args.seconds = 600 if args.long else 30
    if args.long and (args.seconds <= 0 or args.seconds % 60):
        parser.error('--long is judged by the minute: --seconds must be a multiple of 60')
    missing = [k for k in ('SENDSPIN_PLATFORM_DIR', 'SENDSPIN_ARCHIVE_DIR') if not os.environ.get(k)]
    if missing or not args.server_python:
        parser.error('required: SENDSPIN_PLATFORM_DIR, SENDSPIN_ARCHIVE_DIR, SENDSPIN_SERVER_PYTHON')
    platform = Path(os.environ['SENDSPIN_PLATFORM_DIR']).resolve()
    archives = Path(os.environ['SENDSPIN_ARCHIVE_DIR']).resolve()
    host = load('sendspin_sdk_host_lane', UI / 'tests/test_sendspin_sdk_host.py')
    parent = Path(os.environ.get('TMPDIR', str(Path.home() / '.cache/libreecho-tests'))).resolve()
    parent.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='ssi-', dir=parent))
    print('Sendspin interop evidence directory:', work, flush=True)
    shim = self_test(work)
    build, stage, lock = host.build_sdk_tree(platform, archives, work, False, targets=['sendspind'])
    server_tree = stage / lock['identity::server_oracle']['path']
    source_lock = json.loads((platform / 'tools/mt8163-arm32/sendspin/SOURCE.lock').read_text())
    check_server(args.server_python, server_tree, source_lock['identity']['server_oracle']['version'])
    engine_work = work / 'engine'
    engine_work.mkdir()
    engine = host.compile_engine(platform, engine_work, False)
    sys.path.insert(0, str(platform / 'tools/mt8163-arm32'))
    import libreecho_platform_targets as targets
    profile = work / 'profile'
    profile.mkdir()
    (profile / 'target').write_bytes(targets.identity_bytes('radar_puffin'))
    (profile / 'audio-profile').write_bytes(targets.audio_profile_bytes('radar_puffin'))
    ctx = dict(work=work, profile=profile, players=(host, engine, build / 'sendspind'),
               server_tree=server_tree,
               probe=platform / 'tools/mt8163-arm32/sendspin/hotstage/ss_probe_serve.py')
    if args.long:
        failures = [f'device-clocks: {p}' for p in device_clocks(args, ctx, shim, args.skew_ppm, args.seconds)]
        return finish(failures, f'device-clocks-{args.skew_ppm:g}ppm, clocks {args.skew_ppm:+g} and '
                      f'{-args.skew_ppm:+g} ppm, {args.seconds} s (modelled clocks, fake DACs; not acoustic)')
    failures = [f'soft-sync-choice: {p}' for p in check_soft_sync_choice(ctx)]
    failures += [f'advertised-buffer: {p}' for p in check_advertised_buffer(args, ctx)]
    for label, ppm_a, ppm_b, bound in [('same-clock', 0, 0, 1.0),
                                       ('drift-200ppm', 100, -100, 2.0)]:
        _, problems = scenario(args, ctx, label, ppm_a, ppm_b, args.seconds, bound)
        failures += [f'{label}: {p}' for p in problems]
    # The lane must see a real offset: player B's output is 3 ms later than
    # its engine believes (an output-latency calibration error).
    _, problems = scenario(args, ctx, 'detects-3ms-latency-error', 0, 0, min(args.seconds, 15),
                           0.5, extra_b_us=3000, expect_ms=3.0)
    failures += [f'detects-3ms-latency-error: {p}' for p in problems]
    return finish(failures, 'soft-sync-choice, advertised-buffer, same-clock, drift-200ppm, '
                  f'detects-3ms-latency-error, {args.seconds} s (host clocks, fake DACs; not acoustic)')


def finish(failures, what):
    if failures:
        print('Sendspin interop FAIL:', '; '.join(failures), file=sys.stderr)
        return 1
    print('Sendspin interop PASS:', what, flush=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
