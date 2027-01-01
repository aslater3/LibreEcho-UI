#!/usr/bin/env python3
"""airplayd supervises the Sendspin player (sendspind) beside the shared engine.

Runs the real airplayd, built with a fake chroot helper, against a scratch
runtime root holding a fake engine (serving the Sendspin sink socket) and a
fake player that records each start. No root, mounts, network or hardware.

Checks: disabled by default; --sendspin-on-start starts it, from the mounted
payload, with production arguments only (name and state file); set_sendspin_enabled stops/starts it; an older payload without
the player reports unavailable and refuses enable without disturbing the
engine; a crashing player backs off; an engine restart stops the player and
starts a fresh one; the AirPlay receiver toggle leaves it running; shutdown
stops it. The soft sync method is stored, handed to the running player and
passed to the next one, and stays as it was when it cannot be stored or the
player refuses it. A player too old for the option starts without it.
"""
import errno
import json
import os
from pathlib import Path
import resource
import signal
import socket
import subprocess
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
SOURCES = ['src/adapter/airplayd.c', 'src/adapter/mdns_client.c', 'src/adapter/mdns_lease.c',
           'src/adapter/adapter_client.c', 'src/adapter/adapter_server.c', 'src/log.c']

FAKE_CHROOT = '''#!/bin/sh
[ "$1" = chroot ] || exit 2
root=$2; cmd=$3; shift 3
LE_FAKE_ROOT=$root exec "$root$cmd" "$@"
'''
# Like the real engine, it takes its socket away when it is told to stop.
FAKE_ENGINE = '''#!/usr/bin/env python3
import os, signal, socket, sys, time
root = os.environ['LE_FAKE_ROOT']
audio = os.path.join(root, 'run/libreecho-audio')
os.makedirs(audio, exist_ok=True)
for name in ('sendspin.sock',):
    try: os.unlink(os.path.join(audio, name))
    except FileNotFoundError: pass
sink = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
sink.bind(os.path.join(audio, 'sendspin.sock'))
def stop(*_):
    os.unlink(os.path.join(audio, 'sendspin.sock'))
    sys.exit()
signal.signal(signal.SIGTERM, stop)
open(os.path.join(audio, 'media.pcm'), 'w').close()
open(os.path.join(root, 'engine.pid'), 'w').write(str(os.getpid()))
while True: time.sleep(1)
'''
# The player runs directly from the mounted payload (no chroot).
FAKE_PLAYER = '''#!/bin/sh
root=${0%/usr/local/sbin/libreecho-sendspind}
echo "$$ $*" >> "$root/sendspind.log"
[ -e "$root/crash" ] && exit 1
exec sleep 1000
'''
# A player from before --soft-sync. While the file "exit" exists, it always ends
# with the code in there.
OLD_PLAYER = '''#!/bin/sh
root=${0%/usr/local/sbin/libreecho-sendspind}
echo "$$ $*" >> "$root/sendspind.log"
[ -e "$root/exit" ] && exit "$(cat "$root/exit")"
case " $* " in *" --soft-sync "*) exit 2;; esac
exec sleep 1000
'''
# A player with a control socket. Refuses the methods named in the file "refuse",
# and answers nothing while the file "silent" exists.
CONTROL_PLAYER = '''#!/usr/bin/env python3
import json, os, socket, sys
root = sys.argv[0][:-len('/usr/local/sbin/libreecho-sendspind')]
control = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
try: os.unlink('@CONTROL@')
except FileNotFoundError: pass
control.bind('@CONTROL@')
control.listen()
with open(root + '/sendspind.log', 'a') as log:
    log.write(f'{os.getpid()} {" ".join(sys.argv[1:])}\\n')
unanswered = []
while True:
    client, _ = control.accept()
    line = client.makefile().readline()
    with open(root + '/control.log', 'a') as log:
        log.write(line)
    if os.path.exists(root + '/silent'):
        unanswered.append(client)
        continue
    with client:
        asked = json.loads(line)
        reply = {'v': 1, 'id': asked['id'], 'ok': True, 'data': {}}
        if os.path.exists(root + '/refuse') and asked['args']['method'] in open(root + '/refuse').read():
            reply = {'v': 1, 'id': asked['id'], 'ok': False, 'error': 'not in this build'}
        client.sendall((json.dumps(reply, separators=(',', ':')) + '\\n').encode())
'''
STATE_FILE = '/tmp/le-ss-svc-state-never-written'


def build_airplayd(work, chroot):
    binary = work / 'airplayd'
    subprocess.run(['cc', '-std=c99', '-D_POSIX_C_SOURCE=200809L', '-D_DEFAULT_SOURCE',
                    f'-DAIRPLAY_CHROOT="{chroot}"', f'-DSENDSPIN_STATE_FILE="{STATE_FILE}"',
                    f'-DLE_SENDSPIN_SOCK="{work / "control.sock"}"',
                    '-Isrc', '-Isrc/adapter', '-O1',
                    *SOURCES, '-o', str(binary)], cwd=ROOT, check=True, timeout=180)
    return binary


def call(path, cmd, args=None, timeout=5.0):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    s.connect(str(path))
    s.sendall((json.dumps({'v': 1, 'id': 1, 'cmd': cmd, 'args': args or {}}) + '\n').encode())
    data = b''
    while b'\n' not in data:
        chunk = s.recv(65536)
        if not chunk:
            break
        data += chunk
    s.close()
    return json.loads(data)


def wait(predicate, timeout=10.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return True
        time.sleep(0.1)
    return predicate()


def alive(pid):
    try:
        os.kill(pid, 0)
    except OSError:
        return False
    try:  # a zombie is not alive
        return Path(f'/proc/{pid}/stat').read_text().split()[2] != 'Z'
    except OSError:
        return False


def player_starts(root):
    log = root / 'sendspind.log'
    return log.read_text().splitlines() if log.exists() else []


def player_pids(root):
    return [int(line.split()[0]) for line in player_starts(root)]


def engine_pids(root):
    path = root / 'engine.pid'
    return [int(path.read_text())] if path.exists() and path.read_text() else []


class SendspinService(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix='le-ss-svc-')
        work = Path(cls.tmp.name)
        chroot = work / 'fakechroot'
        chroot.write_text(FAKE_CHROOT)
        chroot.chmod(0o755)
        cls.control = work / 'control.sock'
        cls.binary = build_airplayd(work, chroot)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def start(self, *extra, player=FAKE_PLAYER):
        # The suite already nests TMPDIR. A second level under the compiler
        # fixture can exceed Linux's 107-byte pathname limit for sendspin.sock.
        run = tempfile.TemporaryDirectory(prefix='ss')
        self.addCleanup(run.cleanup)
        self.run_dir = Path(run.name)
        self.root = self.run_dir / 'root'
        sink = self.root / 'run/libreecho-audio/sendspin.sock'
        self.assertLessEqual(len(os.fsencode(sink)), 107,
                             'Use a shorter TMPDIR for the Sendspin socket')
        # Per-run state file, so nothing written by one test leaks into another.
        self.state = self.run_dir / 'sendspin-state'
        sbin = self.root / 'usr/local/sbin'
        sbin.mkdir(parents=True)
        (self.root / 'run/libreecho-audio').mkdir(parents=True)
        files = {'libreecho-audio-engine': FAKE_ENGINE}
        if player:
            files['libreecho-sendspind'] = player.replace('@CONTROL@', str(self.control))
        for name, body in files.items():
            (sbin / name).write_text(body)
            (sbin / name).chmod(0o755)
        self.sock = self.run_dir / 'airplay.sock'
        self.log = self.run_dir / 'airplayd.log'
        self.launch(*extra)

    def launch(self, *extra):
        # Ignored, a write beyond RLIMIT_FSIZE fails as one on a full disk does.
        with self.log.open('ab') as log:
            self.proc = subprocess.Popen(
                [str(self.binary), '--foreground', '--socket', str(self.sock), '--root', str(self.root),
                 '--mdns-socket', str(self.run_dir / 'no-mdns.sock'),
                 '--sendspin-state', str(self.state), *extra],
                stdout=log, stderr=log,
                preexec_fn=lambda: signal.signal(signal.SIGXFSZ, signal.SIG_IGN))
        # Bound here: after a failed subTest the next start replaces both attributes.
        self.addCleanup(self.end, self.proc, self.root)
        self.assertTrue(wait(lambda: self.sock.exists() and self.status() is not None, 15),
                        'airplayd never answered')

    def stop(self):
        self.end(self.proc, self.root)

    @staticmethod
    def end(proc, root):
        """Stops an airplayd and whatever it started below its root."""
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)
        for pid in engine_pids(root) + player_pids(root):
            if alive(pid):
                os.kill(pid, signal.SIGKILL)

    def status(self):
        try:
            reply = call(self.sock, 'status')
        except OSError:
            return None
        return reply.get('data') if reply.get('ok') else None

    def starts(self):
        return player_starts(self.root)

    def player_pids(self):
        return player_pids(self.root)

    def engine_pids(self):
        return engine_pids(self.root)

    def running_player(self):
        pids = [p for p in self.player_pids() if alive(p)]
        return pids[-1] if pids else None

    def test_disabled_by_default(self):
        self.start()
        time.sleep(2)
        st = self.status()
        self.assertTrue(st['sendspin_available'])
        self.assertFalse(st['sendspin_enabled'])
        self.assertFalse(st['sendspin_running'])
        self.assertEqual(self.starts(), [])

    def test_on_start_runs_production_arguments_and_toggles(self):
        self.start('--sendspin-on-start')
        self.assertTrue(wait(lambda: self.running_player() is not None), 'player never started')
        args = self.starts()[-1].split()[1:]
        self.assertEqual(args[:3], ['--run', '--quiet', '--name'])
        # Never set by the owner: no --unpaired-access, so an older payload still starts.
        self.assertEqual(args[4:], ['--state-file', str(self.state)])
        self.assertNotIn('--unpaired-access', args)
        self.assertNotIn('--dev-allow-unpaired', args)
        self.assertTrue(self.status()['sendspin_running'])

        first = self.running_player()
        self.assertTrue(call(self.sock, 'set_sendspin_enabled', {'enabled': False})['ok'])
        self.assertTrue(wait(lambda: not alive(first)), 'disable did not stop the player')
        self.assertFalse(self.status()['sendspin_enabled'])
        self.assertTrue(call(self.sock, 'set_sendspin_enabled', {'enabled': True})['ok'])
        self.assertTrue(wait(lambda: self.running_player() not in (None, first)),
                        're-enable did not start a fresh player')

    def test_airplay_receiver_toggle_leaves_player_running(self):
        self.start('--sendspin-on-start')
        self.assertTrue(wait(lambda: self.running_player() is not None))
        pid = self.running_player()
        call(self.sock, 'set_enabled', {'enabled': False})
        time.sleep(1.5)
        self.assertTrue(alive(pid), 'AirPlay receiver disable stopped Sendspin')
        self.assertEqual(len(self.starts()), 1)

    def test_old_payload_without_player(self):
        self.start('--sendspin-on-start', player=None)
        time.sleep(2)
        st = self.status()
        self.assertFalse(st['sendspin_available'])
        self.assertFalse(st['sendspin_running'])
        self.assertTrue(st['engine_running'], 'missing player disturbed the engine')
        reply = call(self.sock, 'set_sendspin_enabled', {'enabled': True})
        self.assertFalse(reply['ok'])
        self.assertIn('not installed', reply['error'])
        self.assertTrue(call(self.sock, 'set_sendspin_enabled', {'enabled': False})['ok'])

    def test_crashing_player_backs_off(self):
        self.start()
        (self.root / 'crash').touch()
        self.assertTrue(call(self.sock, 'set_sendspin_enabled', {'enabled': True})['ok'])
        time.sleep(6.5)
        count = len(self.starts())
        # 1 s, 2 s, 4 s backoff: at most 4 starts in 6.5 s, never a spin.
        self.assertGreaterEqual(count, 2, 'crashed player was not retried')
        self.assertLessEqual(count, 4, f'crash loop without backoff ({count} starts)')
        self.assertTrue(self.status()['engine_running'])

    def test_engine_restart_restarts_player(self):
        self.start('--sendspin-on-start')
        self.assertTrue(wait(lambda: self.running_player() is not None))
        player, engine = self.running_player(), self.engine_pids()[0]
        os.kill(engine, signal.SIGKILL)
        self.assertTrue(wait(lambda: not alive(player)), 'player kept running without its engine')
        self.assertTrue(wait(lambda: self.engine_pids() and self.engine_pids()[0] != engine, 15),
                        'engine not restarted')
        self.assertTrue(wait(lambda: self.running_player() not in (None, player), 15),
                        'player not restarted against the new engine')

    def pairing_state(self):
        state = Path(tempfile.mkdtemp(prefix='s', dir=self.tmp.name)) / 'sendspin-state'
        state.write_text('libreecho-sendspin-state 1\n')
        return state

    def test_play_without_pairing_is_off_by_default_and_restarts_the_player(self):
        state = self.pairing_state()
        self.start('--sendspin-on-start', '--sendspin-state', str(state))
        self.assertTrue(wait(lambda: self.running_player() is not None))
        self.assertFalse(self.status()['sendspin_unpaired_access'])
        self.assertNotIn('--unpaired-access', self.starts()[-1].split())

        first = self.running_player()
        self.assertTrue(call(self.sock, 'set_sendspin_unpaired', {'enabled': True})['ok'])
        self.assertTrue(wait(lambda: self.running_player() not in (None, first)),
                        'player not restarted to apply play without pairing')
        self.assertEqual(self.starts()[-1].split()[-2:], ['--unpaired-access', 'on'])
        self.assertTrue(self.status()['sendspin_unpaired_access'])
        # The choice is a file beside the state file, and pairing state is untouched.
        self.assertEqual(Path(str(state) + '.unpaired').read_text(), '1\n')
        self.assertEqual(state.read_text(), 'libreecho-sendspin-state 1\n')

        second = self.running_player()
        self.assertTrue(call(self.sock, 'set_sendspin_unpaired', {'enabled': False})['ok'])
        self.assertTrue(wait(lambda: self.running_player() not in (None, second)))
        self.assertEqual(self.starts()[-1].split()[-2:], ['--unpaired-access', 'off'])
        self.assertFalse(self.status()['sendspin_unpaired_access'])

    def test_play_without_pairing_is_kept_while_disabled(self):
        self.start()
        self.assertFalse(call(self.sock, 'set_sendspin_unpaired', {'enabled': 'yes'})['ok'])
        self.assertTrue(call(self.sock, 'set_sendspin_unpaired', {'enabled': True})['ok'])
        self.assertTrue(self.status()['sendspin_unpaired_access'])
        self.assertFalse(self.status()['sendspin_running'])
        self.assertEqual(self.starts(), [])
        self.assertEqual(Path(str(self.state) + '.unpaired').read_text(), '1\n')

    def start_after_a_choice(self, player, choice):
        self.start(player=player)
        self.choice = Path(str(self.state) + '.soft-sync')
        if choice is not None:
            self.choice.write_text(choice)
        self.assertTrue(call(self.sock, 'set_sendspin_enabled', {'enabled': True})['ok'])

    def start_control_player(self, choice=None):
        """A player that answers its control socket, after an earlier choice if any."""
        self.start_after_a_choice(CONTROL_PLAYER, choice)
        self.assertTrue(wait(lambda: self.running_player() is not None))
        return self.running_player()

    def told(self):
        log = self.root / 'control.log'
        return [(m['cmd'], m['args']) for m in map(json.loads, log.read_text().splitlines())] if log.exists() else []

    def assert_choice_unchanged(self, pid, before):
        """The file as it was, nothing beside it, and the same player still running."""
        after = self.choice.read_text() if self.choice.exists() else None
        self.assertEqual(after, before)
        self.assertEqual([p.name for p in self.run_dir.glob('sendspin-state*')],
                         [] if before is None else [self.choice.name])
        self.assertEqual(self.running_player(), pid)
        self.assertEqual(len(self.starts()), 1)

    def test_soft_sync_reaches_the_running_player_without_a_restart(self):
        pid = self.start_control_player()
        # Never set by the owner: the player keeps the SDK's method, and an older one still starts.
        self.assertNotIn('--soft-sync', self.starts()[-1].split())
        self.assertNotIn('sendspin_soft_sync', self.status())

        for method in ('whole_frame', 'continuous'):
            self.assertTrue(call(self.sock, 'set_sendspin_soft_sync', {'method': method})['ok'])
            self.assertEqual(self.told()[-1], ('set_soft_sync', {'method': method}))
            self.assertEqual(self.status()['sendspin_soft_sync'], method)
            self.assert_choice_unchanged(pid, method + '\n')
        self.assertEqual(len(self.told()), 2)

    def test_soft_sync_survives_a_restart(self):
        self.start_control_player()
        self.assertTrue(call(self.sock, 'set_sendspin_soft_sync', {'method': 'whole_frame'})['ok'])
        self.assertTrue(call(self.sock, 'set_sendspin_unpaired', {'enabled': True})['ok'])
        self.assertTrue(wait(lambda: len(self.starts()) == 2 and self.running_player()))
        self.stop()
        self.launch('--sendspin-on-start')
        self.assertTrue(wait(lambda: len(self.starts()) == 3 and self.running_player()), 'player never started')
        self.assertEqual(self.starts()[-1].split()[-6:],
                         ['--state-file', str(self.state), '--unpaired-access', 'on',
                          '--soft-sync', 'whole_frame'])
        self.assertEqual(self.status()['sendspin_soft_sync'], 'whole_frame')

    def test_soft_sync_takes_known_methods_only(self):
        pid = self.start_control_player()
        for args in ({'method': 'fast'}, {'method': 'continuous2'}, {'method': ''}, {'method': 1}, {}):
            reply = call(self.sock, 'set_sendspin_soft_sync', args)
            self.assertFalse(reply['ok'], args)
        self.assertEqual(self.told(), [])
        self.assert_choice_unchanged(pid, None)

    def test_soft_sync_stays_when_the_player_refuses(self):
        for before in (None, 'continuous\n', 'broken'):
            with self.subTest(before=before):
                pid = self.start_control_player(before)
                (self.root / 'refuse').write_text('whole_frame')
                reply = call(self.sock, 'set_sendspin_soft_sync', {'method': 'whole_frame'})
                self.assertFalse(reply['ok'])
                self.assertIn('refused', reply['error'])
                self.assertIn('not in this build', self.log.read_text())
                self.assertEqual(self.told(), [('set_soft_sync', {'method': 'whole_frame'})])
                self.assert_choice_unchanged(pid, before)
                self.stop()

    def test_soft_sync_stays_when_the_player_cannot_be_reached(self):
        self.start('--sendspin-on-start')
        self.choice = Path(str(self.state) + '.soft-sync')
        self.assertTrue(wait(lambda: self.running_player() is not None))
        self.control.unlink(missing_ok=True)
        reply = call(self.sock, 'set_sendspin_soft_sync', {'method': 'whole_frame'})
        self.assertFalse(reply['ok'])
        self.assertIn('reached', reply['error'])
        self.assert_choice_unchanged(self.running_player(), None)

    def test_soft_sync_is_kept_when_the_player_does_not_answer(self):
        # It has the command and may still follow it, so the file must not say otherwise.
        for before in (None, 'continuous\n'):
            with self.subTest(before=before):
                pid = self.start_control_player(before)
                (self.root / 'silent').touch()
                began = time.monotonic()
                reply = call(self.sock, 'set_sendspin_soft_sync', {'method': 'whole_frame'})
                self.assertLess(time.monotonic() - began, 2.5, 'other requests were held up')
                self.assertFalse(reply['ok'])
                self.assertIn('stored, but not confirmed', reply['error'])
                self.assertEqual(self.told(), [('set_soft_sync', {'method': 'whole_frame'})])
                self.assertEqual(self.status()['sendspin_soft_sync'], 'whole_frame')
                self.assert_choice_unchanged(pid, 'whole_frame\n')
                self.stop()

    def test_soft_sync_ignores_what_an_interrupted_change_left_behind(self):
        for before in (None, 'whole_frame\n'):
            with self.subTest(before=before):
                pid = self.start_control_player(before)
                Path(str(self.choice) + '.old').write_text('continuous\n')
                (self.root / 'refuse').write_text('whole_frame')
                self.assertFalse(call(self.sock, 'set_sendspin_soft_sync', {'method': 'whole_frame'})['ok'])
                self.assert_choice_unchanged(pid, before)
                self.stop()

    def test_soft_sync_stays_on_a_full_disk(self):
        for before in (None, 'continuous\n'):
            with self.subTest(before=before):
                pid = self.start_control_player(before)
                limit = resource.prlimit(self.proc.pid, resource.RLIMIT_FSIZE)
                resource.prlimit(self.proc.pid, resource.RLIMIT_FSIZE, (0, limit[1]))
                reply = call(self.sock, 'set_sendspin_soft_sync', {'method': 'whole_frame'})
                resource.prlimit(self.proc.pid, resource.RLIMIT_FSIZE, limit)
                self.assertFalse(reply['ok'])
                self.assertIn('could not be stored', reply['error'])
                self.assertEqual(self.told(), [], 'the player changed though nothing was stored')
                self.assert_choice_unchanged(pid, before)
                self.assertTrue(call(self.sock, 'set_sendspin_soft_sync', {'method': 'whole_frame'})['ok'])
                self.stop()

    def test_a_choice_that_cannot_be_stored_is_logged_with_the_reason(self):
        pid = self.start_control_player('continuous\n')
        blocked = Path(str(self.choice) + '.tmp')
        blocked.mkdir()
        self.assertFalse(call(self.sock, 'set_sendspin_soft_sync', {'method': 'whole_frame'})['ok'])
        self.assertIn(f'{self.choice} could not be stored: {os.strerror(errno.EISDIR)}', self.log.read_text())
        blocked.rmdir()
        self.assert_choice_unchanged(pid, 'continuous\n')

    def test_unreadable_soft_sync_is_reported_and_starts_the_default(self):
        for content in ('', 'fast\n', 'continuous', 'continuous\nwhole_frame\n'):
            with self.subTest(content=content):
                pid = self.start_control_player(content)
                self.assertNotIn('--soft-sync', self.starts()[-1].split())
                self.assertIn('sendspin_soft_sync', self.status())
                self.assertIsNone(self.status()['sendspin_soft_sync'])
                self.assertIn(str(self.choice), self.log.read_text())
                # The next choice replaces it.
                self.assertTrue(call(self.sock, 'set_sendspin_soft_sync', {'method': 'continuous'})['ok'])
                self.assert_choice_unchanged(pid, 'continuous\n')
                self.assertEqual(self.status()['sendspin_soft_sync'], 'continuous')
                self.stop()

    def test_soft_sync_is_kept_while_disabled(self):
        self.start()
        self.assertTrue(call(self.sock, 'set_sendspin_soft_sync', {'method': 'whole_frame'})['ok'])
        self.assertEqual(self.status()['sendspin_soft_sync'], 'whole_frame')
        self.assertEqual(self.starts(), [])
        self.assertEqual(Path(str(self.state) + '.soft-sync').read_text(), 'whole_frame\n')

    def soft_sync_passed(self):
        """For each start, the method it was given or None."""
        return [args[args.index('--soft-sync') + 1] if '--soft-sync' in args else None
                for args in (line.split() for line in self.starts())]

    def test_an_older_player_starts_without_the_soft_sync_choice(self):
        self.start_after_a_choice(OLD_PLAYER, 'whole_frame\n')
        # Sooner than after a crash, which is retried after 2 s at the earliest.
        self.assertTrue(wait(lambda: self.running_player() is not None, 1.8), 'the older player did not run at once')
        self.assertEqual(self.soft_sync_passed(), ['whole_frame', None])
        # The choice waits for a newer player, and this one is not tried with it again.
        self.assertEqual(self.choice.read_text(), 'whole_frame\n')
        first = self.running_player()
        os.kill(first, signal.SIGKILL)
        self.assertTrue(wait(lambda: self.running_player() not in (None, first)))
        self.assertEqual(self.soft_sync_passed(), ['whole_frame', None, None])
        self.assertEqual(self.log.read_text().count('--soft-sync'), 1)

    def test_soft_sync_applies_again_with_a_newer_player(self):
        for restart in (False, True):
            with self.subTest(restart=restart):
                self.start_after_a_choice(OLD_PLAYER, 'whole_frame\n')
                self.assertTrue(wait(lambda: self.running_player() is not None))
                old = self.running_player()
                if restart:
                    self.stop()
                newer = self.root / 'newer'
                newer.write_text(FAKE_PLAYER)
                newer.chmod(0o755)
                newer.rename(self.root / 'usr/local/sbin/libreecho-sendspind')
                if restart:
                    self.launch('--sendspin-on-start')
                else:
                    os.kill(old, signal.SIGKILL)
                self.assertTrue(wait(lambda: self.running_player() not in (None, old)))
                self.assertEqual(self.soft_sync_passed(), ['whole_frame', None, 'whole_frame'])
                self.stop()

    def test_a_player_that_fails_for_another_reason_backs_off(self):
        # Exit code 2 is given one more try, without the option. Any other code has nothing to do with it.
        for code, passed in ((1, ['whole_frame'] * 2), (2, ['whole_frame', None, None])):
            with self.subTest(code=code):
                self.start(player=OLD_PLAYER)
                (self.root / 'exit').write_text(str(code))
                Path(str(self.state) + '.soft-sync').write_text('whole_frame\n')
                self.assertTrue(call(self.sock, 'set_sendspin_enabled', {'enabled': True})['ok'])
                self.assertTrue(wait(lambda: 'retry in 4000 ms' in self.log.read_text()), 'no growing backoff')
                self.assertEqual(self.soft_sync_passed(), passed)
                self.stop()

    def test_reset_pairing_forgets_state_and_restarts(self):
        state = self.pairing_state()
        self.start('--sendspin-on-start', '--sendspin-state', str(state))
        self.assertTrue(wait(lambda: self.running_player() is not None))
        first = self.running_player()
        self.assertTrue(call(self.sock, 'reset_sendspin_pairing')['ok'])
        # The player is stopped before its state goes, so it cannot rewrite it.
        self.assertFalse(alive(first), 'player kept running across the reset')
        self.assertFalse(state.exists(), 'pairing state survived the reset')
        self.assertTrue(wait(lambda: self.running_player() not in (None, first)),
                        'player not restarted after the reset')

    def test_reset_pairing_while_disabled(self):
        state = self.pairing_state()
        self.start('--sendspin-state', str(state))
        self.assertTrue(call(self.sock, 'reset_sendspin_pairing')['ok'])
        self.assertFalse(state.exists(), 'pairing state survived the reset')
        time.sleep(1.5)
        self.assertEqual(self.starts(), [], 'reset started a disabled player')
        # Nothing to forget is still a successful reset.
        self.assertTrue(call(self.sock, 'reset_sendspin_pairing')['ok'])

    def test_shutdown_stops_player(self):
        self.start('--sendspin-on-start')
        self.assertTrue(wait(lambda: self.running_player() is not None))
        pid = self.running_player()
        self.proc.terminate()
        self.proc.wait(timeout=15)
        self.assertTrue(wait(lambda: not alive(pid), 5), 'player survived airplayd shutdown')

    def test_a_failed_subtest_leaves_nothing_running(self):
        started = []
        self.addCleanup(lambda: [os.kill(pid, signal.SIGKILL) for pid in started if alive(pid)])

        class Failing(type(self)):
            def runTest(self):
                for _ in range(2):
                    with self.subTest():
                        self.start('--sendspin-on-start')
                        self.assertTrue(wait(lambda: self.running_player() is not None))
                        started.extend([self.proc.pid, *self.engine_pids(), *self.player_pids()])
                        self.fail('on purpose')

        result = unittest.TestResult()
        Failing().run(result)
        self.assertEqual([error.splitlines()[-1] for _, error in result.failures],
                         ['AssertionError: on purpose'] * 2)
        self.assertEqual(result.errors, [])
        self.assertEqual(len(started), 6)
        self.assertEqual([pid for pid in started if alive(pid)], [])


if __name__ == '__main__':
    unittest.main()
