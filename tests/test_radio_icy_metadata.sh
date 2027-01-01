#!/bin/sh
# radiod must ask for ICY metadata, strip the interleaved blocks out of the
# audio and report the stream title it found. The station here is a local
# socket rather than a real broadcaster, so what this proves is the parse and
# the child-to-parent handover -- not that any particular station sends
# metadata, which only a real stream can show.
set -eu

test_dir=$(mktemp -d)
socket_path="$test_dir/radio.sock"
log_path=./build/test-radio-icy.log
radiod_bin=${LIBREECHO_TEST_RADIOD:-./build/libreecho-radiod}
pid=0

cleanup() {
    if [ "$pid" -gt 1 ]; then
        kill -TERM "$pid" 2>/dev/null || true
        i=0
        while kill -0 "$pid" 2>/dev/null && [ "$i" -lt 20 ]; do
            sleep 0.1
            i=$((i + 1))
        done
        kill -KILL "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
    fi
    rm -rf "$test_dir" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

"$radiod_bin" --socket "$socket_path" --bus /dev/null >"$log_path" 2>&1 &
pid=$!

i=0
while [ ! -S "$socket_path" ]; do
    i=$((i + 1))
    if [ "$i" -ge 30 ]; then
        cat "$log_path"
        exit 1
    fi
    sleep 0.1
done

LIBREECHO_RADIO_TEST_SOCKET="$socket_path" python3 - <<'PY'
import json
import os
import socket
import socketserver
import threading
import time

METAINT = 200
STATION = "LibreEcho Test Radio"
FIRST = "Test Artist - First Track"
SECOND = "Test Artist - Second Track"

seen = {"header": None}
requests = []
redirects = {}
last_response = threading.Event()


def block(text):
    """One ICY metadata block: a length byte counting 16-byte units."""
    if text is None:
        return b"\x00"
    payload = ("StreamTitle='%s';" % text).encode("utf-8")
    padded = payload + b"\x00" * (-len(payload) % 16)
    assert len(padded) // 16 <= 255
    return bytes([len(padded) // 16]) + padded


# A minimal but real MPEG-1 Layer III frame header (128 kbps, 44.1 kHz, mono)
# repeated back to back. The payload is silence-shaped rubbish -- nothing here
# listens -- but the sync words have to be real or minimp3 finds no frame and
# the player gives up before any metadata is read.
FRAME = bytes([0xFF, 0xFB, 0x90, 0xC0]) + b"\x00" * 413


class Station(socketserver.BaseRequestHandler):
    def handle(self):
        request = b""
        while b"\r\n\r\n" not in request:
            chunk = self.request.recv(1024)
            if not chunk:
                return
            request += chunk
        seen["header"] = request.decode("latin-1")
        path = request.split(b" ", 2)[1].decode("ascii")
        requests.append((path, request))
        if path in redirects:
            status, location = redirects[path]
            reply = ("HTTP/1.0 %d Redirect\r\n" % status).encode()
            if location is not None:
                reply += b"lOcAtIoN: " + location.encode("ascii") + b"\r\n"
            self.request.sendall(reply + b"\r\nredirect body is not audio")
            last_response.set()
            return
        self.request.sendall(
            b"ICY 200 OK\r\n"
            b"content-type: audio/mpeg\r\n"
            b"icy-name: " + STATION.encode("utf-8") + b"\r\n"
            b"icy-metaint: %d\r\n\r\n" % METAINT
        )
        # The title changes once, so a stale first title cannot pass the test.
        # The first one is held for about a second and a half of blocks: a
        # title that flicks past between two polls would make this flaky
        # rather than strict.
        titles = [FIRST] + [None] * 300 + [SECOND] + [None] * 4000
        audio = FRAME * 64
        try:
            for index, title in enumerate(titles):
                start = (index * METAINT) % len(audio)
                chunk = (audio + audio)[start:start + METAINT]
                self.request.sendall(chunk)
                self.request.sendall(block(title))
                time.sleep(0.005)
        except (BrokenPipeError, ConnectionResetError):
            pass


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


server = Server(("127.0.0.1", 0), Station)
threading.Thread(target=server.serve_forever, daemon=True).start()
base = "http://127.0.0.1:%d" % server.server_address[1]
url = base + "/stream"

path = os.environ["LIBREECHO_RADIO_TEST_SOCKET"]
sequence = 0


def call(command, arguments=None, expect_ok=True):
    global sequence
    sequence += 1
    client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    client.settimeout(2)
    client.connect(path)
    client.sendall(
        json.dumps(
            {"v": 1, "id": sequence, "cmd": command, "args": arguments or {}},
            separators=(",", ":"),
        ).encode("ascii")
        + b"\n"
    )
    response = b""
    while not response.endswith(b"\n"):
        response += client.recv(4096)
    client.close()
    parsed = json.loads(response)
    assert parsed["ok"] is expect_ok, parsed
    return parsed.get("data", {})


def wait_for(predicate, what):
    deadline = time.time() + 10
    last = None
    while time.time() < deadline:
        last = call("status")
        if predicate(last):
            return last
        time.sleep(0.1)
    raise AssertionError("timed out waiting for %s; last status %r" % (what, last))


idle = call("status")
assert idle["playing"] is False, idle
assert idle["title"] == "", idle
assert idle["station"] == "", idle

try:
    call("play", {"url": url})
    playing = wait_for(lambda s: s["title"] == FIRST, "the first stream title")
    assert playing["playing"] is True, playing
    assert playing["station"] == STATION, playing
    assert playing["url"] == url, playing

    wait_for(lambda s: s["title"] == SECOND, "the title to change")

    assert seen["header"] is not None
    assert "Icy-MetaData: 1" in seen["header"], seen["header"]
finally:
    call("stop")
stopped = call("status")
assert stopped["playing"] is False, stopped
assert stopped["title"] == "", stopped
assert stopped["station"] == "", stopped

# Product #494: all supported redirect codes preserve ICY through each hop.
# Relative, root-relative, network-path, query-only, and fragment references.
for code, location, target in [
    (301, base + "/stream", "/stream"),
    (302, "../stream#not-on-wire", "/stream"),
    (303, "/stream", "/stream"),
    (307, base.removeprefix("http:") + "/stream", "/stream"),
    (308, "?token=one&two=2", "/dir/start?token=one&two=2"),
]:
    requests.clear()
    redirects.clear()
    redirects["/dir/start"] = (code, location)
    original = base + "/dir/start"
    try:
        call("play", {"url": original})
        status = wait_for(lambda s: s["title"] == FIRST, "redirected ICY title")
        assert status["station"] == STATION and status["url"] == original, status
        assert [p for p, _ in requests] == ["/dir/start", target], requests
        assert all(b"Icy-MetaData: 1\r\n" in r for _, r in requests), requests
    finally:
        call("stop")

# Three redirects succeed; a fourth is never fetched. Loops are rejected
# before issuing the repeated request. Bad Locations never become GET paths.
negative = [
    ({"/bad": (302, "/bad")}, ["/bad"]),
    ({"/bad": (302, "/other"), "/other": (307, "/bad")}, ["/bad", "/other"]),
    ({"/bad": (302, "#same")}, ["/bad"]),
    ({"/bad": (302, None)}, ["/bad"]),
    ({"/bad": (302, "")}, ["/bad"]),
    ({"/bad": (302, "file:///etc/passwd")}, ["/bad"]),
    ({"/bad": (302, "ftp://127.0.0.1/file")}, ["/bad"]),
    ({"/bad": (302, "http://user@127.0.0.1/stream")}, ["/bad"]),
    ({"/bad": (302, "/space in path")}, ["/bad"]),
    ({"/bad": (302, "/" + "x" * 600)}, ["/bad"]),
    ({"/bad": (304, "/stream")}, ["/bad"]),
    ({"/bad": (302, "/hop1"), "/hop1": (302, "/hop2"),
      "/hop2": (302, "/hop3"), "/hop3": (302, "/stream")},
     ["/bad", "/hop1", "/hop2", "/hop3"]),
]
for routes, expected in negative:
    redirects.clear()
    redirects.update(routes)
    requests.clear()
    last_response.clear()
    try:
        call("play", {"url": base + "/bad"})
        assert last_response.wait(2), routes
        # Observe the first attempt before the existing 1s reconnect delay.
        time.sleep(0.2)
        status = call("status")
        assert status["title"] == "" and status["station"] == "", status
        assert [p for p, _ in requests] == expected, requests
    finally:
        call("stop")

redirects.clear()
redirects.update({"/three": (301, "/one"), "/one": (307, "/two"),
                  "/two": (308, "/stream")})
requests.clear()
try:
    call("play", {"url": base + "/three"})
    wait_for(lambda s: s["title"] == FIRST, "three-hop redirect title")
    assert [p for p, _ in requests] == ["/three", "/one", "/two", "/stream"]
finally:
    call("stop")
server.shutdown()
server.server_close()
print("radiod icy metadata and bounded direct-stream redirects: ok")
PY
