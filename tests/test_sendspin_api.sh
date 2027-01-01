#!/bin/sh
# HTTP contract for the Sendspin integration (mock backend, real web daemon):
# the integrations toggle (bit 64, persisted), GET /api/v1/sendspin status
# without any pairing material, POST /api/v1/sendspin/pairing gated by
# enablement, CSRF and authentication, the play-without-pairing switch
# (PUT /api/v1/sendspin/unpaired-access, off by default), and the soft sync
# method (PUT /api/v1/sendspin/soft-sync).
#
# How well the player is in sync and which soft sync methods it has come from
# sendspind itself, so those checks run the Linux backend against stand-ins for
# the two control sockets. The daemon for that is built here, with its socket
# paths in the temp directory.
#
# Usage: sh tests/test_sendspin_api.sh
# Requires: build/libreecho-web with the mock controls, which only `make all`
# builds in, and make, cc, jq, curl, python3.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
PORT=${LIBREECHO_SENDSPIN_TEST_PORT:-18131}
AUTH_PORT=${LIBREECHO_SENDSPIN_TEST_AUTH_PORT:-18132}
LINUX_PORT=${LIBREECHO_SENDSPIN_TEST_LINUX_PORT:-18133}
URL="http://127.0.0.1:$PORT"
AUTH_URL="http://127.0.0.1:$AUTH_PORT"
LINUX_URL="http://127.0.0.1:$LINUX_PORT"
BIN="$ROOT/build/libreecho-web"
TMP=$(mktemp -d)
PASS=0
FAIL=0

cleanup() {
    [ -n "${dev_pid:-}" ] && kill "$dev_pid" 2>/dev/null
    [ -n "${auth_pid:-}" ] && kill "$auth_pid" 2>/dev/null
    [ -n "${linux_pid:-}" ] && kill "$linux_pid" 2>/dev/null
    [ -n "${sockets_pid:-}" ] && kill "$sockets_pid" 2>/dev/null
    wait 2>/dev/null
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM

[ -x "$BIN" ] || { echo "missing $BIN; run: make all" >&2; exit 1; }

ok() { PASS=$((PASS + 1)); }
bad() { FAIL=$((FAIL + 1)); echo "FAIL[$1] $2" >&2; [ -s "$TMP/body" ] && echo "  body: $(cat "$TMP/body")" >&2; }
check() {
    desc=$1; want=$2; shift 2
    got=$(curl -sS -o "$TMP/body" -w '%{http_code}' "$@") || got=000
    if [ "$got" = "$want" ]; then ok; else bad "$desc" "want $want got $got"; fi
}
jcheck() {
    desc=$1; expr=$2; shift 2
    if ! curl -fsS -o "$TMP/body" "$@"; then bad "$desc" "request failed"; return; fi
    if jq -e "$expr" "$TMP/body" >/dev/null 2>&1; then ok; else bad "$desc" "jq: $expr"; fi
}

# The seven fields that say how well the player is in sync, all without a value.
NO_SYNC='[.data | .sync_error_us, .clock_uncertainty_us, .clock_round_trip_us, .correction_ppm, .hard_syncs, .underruns, .clipped_samples] == [null,null,null,null,null,null,null]
    and (.data | has("sync_error_us") and has("clock_uncertainty_us") and has("clock_round_trip_us")
        and has("correction_ppm") and has("hard_syncs") and has("underruns") and has("clipped_samples"))'
# Neither a soft sync method nor a list of them.
NO_METHOD='(.data | has("soft_sync") and has("soft_sync_methods")) and .data.soft_sync == null and .data.soft_sync_methods == null'

CFG="$TMP/config.json"
printf '{}' > "$CFG"
"$BIN" --backend mock --config "$CFG" --web-root "$ROOT/web" --listen "127.0.0.1:$PORT" --seed 42 \
    >"$TMP/dev.log" 2>&1 &
dev_pid=$!
i=0
while ! curl -fsS "$URL/api/v1/status" >/dev/null 2>&1; do
    i=$((i + 1)); [ "$i" -lt 150 ] || { echo "web did not start" >&2; cat "$TMP/dev.log" >&2; exit 1; }
    sleep 0.1
done
AUTH="X-LibreEcho-CSRF: $(curl -fsS "$URL/api/v1/config" | jq -r '.data.csrf_token')"
JSON='Content-Type: application/json'

echo "== disabled by default =="
jcheck "integration listed, off, installed" \
    '.data.items[] | select(.id=="sendspin") | .enabled==false and .installed==true' "$URL/api/v1/integrations"
jcheck "status disabled" \
    '.data.state=="disabled" and .data.enabled==false and .data.running==false and .data.volume==null and .data.server==null' \
    "$URL/api/v1/sendspin"
jcheck "no sync figures while disabled" "$NO_SYNC" "$URL/api/v1/sendspin"
jcheck "no soft sync method while disabled" "$NO_METHOD" "$URL/api/v1/sendspin"
check "soft sync refused while disabled" 409 -X PUT "$URL/api/v1/sendspin/soft-sync" -H "$AUTH" -H "$JSON" --data '{"method":"whole_frame"}'
check "pairing refused while disabled" 409 -X POST "$URL/api/v1/sendspin/pairing" -H "$AUTH"

echo "== methods, CSRF and validation =="
check "status PUT" 405 -X PUT "$URL/api/v1/sendspin" -H "$AUTH" -H "$JSON" --data '{}'
check "pairing GET" 405 "$URL/api/v1/sendspin/pairing"
check "toggle without CSRF" 403 -X PUT "$URL/api/v1/integrations/sendspin" -H "$JSON" --data '{"enabled":true}'
check "toggle non-boolean" 400 -X PUT "$URL/api/v1/integrations/sendspin" -H "$AUTH" -H "$JSON" --data '{"enabled":"yes"}'
jcheck "still disabled" '.data.enabled==false' "$URL/api/v1/sendspin"

echo "== enable =="
check "toggle on" 200 -X PUT "$URL/api/v1/integrations/sendspin" -H "$AUTH" -H "$JSON" --data '{"enabled":true}'
jcheck "integration on" '.data.items[] | select(.id=="sendspin") | .enabled==true' "$URL/api/v1/integrations"
jcheck "status connected" \
    '.data.state=="connected" and .data.enabled and .data.running and .data.paired and .data.discoverable and (.data.volume|type)=="number" and .data.server=="Music Assistant (mock)"' \
    "$URL/api/v1/sendspin"
jcheck "no sync figures without a stream" "$NO_SYNC" "$URL/api/v1/sendspin"
if grep -q 'SP:\|token' "$TMP/body"; then bad "status leak" "status carries pairing material"; else ok; fi
jq -e '(.integrations // 0) as $m | ($m / 64 | floor) % 2 == 1' "$CFG" >/dev/null 2>&1 && ok || bad "persisted" "bit 64 not in saved integrations"

echo "== restart keeps the saved state =="
kill "$dev_pid"; wait "$dev_pid" 2>/dev/null
"$BIN" --backend mock --config "$CFG" --web-root "$ROOT/web" --listen "127.0.0.1:$PORT" --seed 42 \
    --dev-controls >"$TMP/dev2.log" 2>&1 &
dev_pid=$!
i=0
while ! curl -fsS "$URL/api/v1/status" >/dev/null 2>&1; do
    i=$((i + 1)); [ "$i" -lt 150 ] || { echo "web did not restart" >&2; exit 1; }
    sleep 0.1
done
AUTH="X-LibreEcho-CSRF: $(curl -fsS "$URL/api/v1/config" | jq -r '.data.csrf_token')"
# An empty request is a bad one, unless there is no such endpoint.
if [ "$(curl -sS -o "$TMP/body" -w '%{http_code}' -X POST "$URL/api/v1/dev/mock" -H "$AUTH" -H "$JSON" --data '{}')" = 404 ]; then
    echo "$BIN was built without the mock controls; run: make clean && make all" >&2; exit 1
fi
jcheck "enabled after restart" '.data.enabled and .data.state=="connected"' "$URL/api/v1/sendspin"

echo "== pairing token =="
check "pairing without CSRF" 403 -X POST "$URL/api/v1/sendspin/pairing"
jcheck "pairing token" '.data.pairing_token | startswith("SP:")' -X POST "$URL/api/v1/sendspin/pairing" -H "$AUTH"

echo "== play without pairing (off by default) =="
jcheck "status off by default" '.data.unpaired_access == false' "$URL/api/v1/sendspin"
check "unpaired-access without CSRF" 403 -X PUT "$URL/api/v1/sendspin/unpaired-access" --data '{"enabled":true}'
check "unpaired-access GET" 405 "$URL/api/v1/sendspin/unpaired-access"
check "unpaired-access non-boolean" 400 -X PUT "$URL/api/v1/sendspin/unpaired-access" -H "$AUTH" -H "$JSON" --data '{"enabled":"yes"}'
check "unpaired-access missing field" 400 -X PUT "$URL/api/v1/sendspin/unpaired-access" -H "$AUTH" -H "$JSON" --data '{}'
jcheck "unpaired-access on" '.data.unpaired_access == true' -X PUT "$URL/api/v1/sendspin/unpaired-access" -H "$AUTH" -H "$JSON" --data '{"enabled":true}'
jcheck "status shows on" '.data.unpaired_access == true' "$URL/api/v1/sendspin"
jcheck "unpaired-access off" '.data.unpaired_access == false' -X PUT "$URL/api/v1/sendspin/unpaired-access" -H "$AUTH" -H "$JSON" --data '{"enabled":false}'
jcheck "status shows off" '.data.unpaired_access == false' "$URL/api/v1/sendspin"

echo "== soft sync method =="
jcheck "both methods, the continuous one by default" \
    '.data.soft_sync == "continuous" and .data.soft_sync_methods == ["continuous","whole_frame"]' "$URL/api/v1/sendspin"
check "soft-sync without CSRF" 403 -X PUT "$URL/api/v1/sendspin/soft-sync" -H "$JSON" --data '{"method":"whole_frame"}'
check "soft-sync GET" 405 "$URL/api/v1/sendspin/soft-sync"
for body in '{"method":"fast"}' '{"method":""}' '{"method":1}' '{"method":"whole_frame_and_more_than_fits"}' '{}'; do
    check "soft-sync $body" 400 -X PUT "$URL/api/v1/sendspin/soft-sync" -H "$AUTH" -H "$JSON" --data "$body"
done
jcheck "still the default" '.data.soft_sync == "continuous"' "$URL/api/v1/sendspin"
jcheck "soft-sync whole_frame" '.data == {"soft_sync":"whole_frame"}' -X PUT "$URL/api/v1/sendspin/soft-sync" -H "$AUTH" -H "$JSON" --data '{"method":"whole_frame"}'
jcheck "status shows whole_frame" '.data.soft_sync == "whole_frame"' "$URL/api/v1/sendspin"
check "let the next change fail" 200 -X POST "$URL/api/v1/dev/mock" -H "$AUTH" -H "$JSON" --data '{"action":"fail-next","value":"sendspin"}'
check "soft-sync not saved" 503 -X PUT "$URL/api/v1/sendspin/soft-sync" -H "$AUTH" -H "$JSON" --data '{"method":"continuous"}'
jcheck "status still shows whole_frame" '.data.soft_sync == "whole_frame"' "$URL/api/v1/sendspin"
jcheck "soft-sync continuous" '.data == {"soft_sync":"continuous"}' -X PUT "$URL/api/v1/sendspin/soft-sync" -H "$AUTH" -H "$JSON" --data '{"method":"continuous"}'

echo "== forget paired servers =="
check "unpair without CSRF" 403 -X POST "$URL/api/v1/sendspin/unpair"
check "unpair GET" 405 "$URL/api/v1/sendspin/unpair"
jcheck "unpair" '.data.reset == true' -X POST "$URL/api/v1/sendspin/unpair" -H "$AUTH"
jcheck "unpaired after reset" '.data.enabled and (.data.paired | not) and (.data.connected | not)' "$URL/api/v1/sendspin"

echo "== disable =="
check "toggle off" 200 -X PUT "$URL/api/v1/integrations/sendspin" -H "$AUTH" -H "$JSON" --data '{"enabled":false}'
jcheck "status disabled again" '.data.state=="disabled"' "$URL/api/v1/sendspin"
jcheck "unpair while disabled" '.data.reset == true' -X POST "$URL/api/v1/sendspin/unpair" -H "$AUTH"

echo "== authentication =="
ACFG="$TMP/auth.json"
printf '{}' > "$ACFG"
printf '%s\n' 'test-token-0123456789abcdef' > "$TMP/token"
chmod 600 "$TMP/token"
"$BIN" --backend mock --config "$ACFG" --web-root "$ROOT/web" --listen "127.0.0.1:$AUTH_PORT" --seed 42 \
    --auth-token-file "$TMP/token" >"$TMP/auth.log" 2>&1 &
auth_pid=$!
i=0
while ! curl -sS -o /dev/null "$AUTH_URL/api/v1/config" 2>/dev/null; do
    i=$((i + 1)); [ "$i" -lt 150 ] || { echo "auth web did not start" >&2; exit 1; }
    sleep 0.1
done
ACSRF="X-LibreEcho-CSRF: $(curl -fsS "$AUTH_URL/api/v1/config" | jq -r '.data.csrf_token')"
check "status needs auth" 401 "$AUTH_URL/api/v1/sendspin"
check "pairing needs auth" 401 -X POST "$AUTH_URL/api/v1/sendspin/pairing" -H "$ACSRF"
check "unpair needs auth" 401 -X POST "$AUTH_URL/api/v1/sendspin/unpair" -H "$ACSRF"
check "soft-sync needs auth" 401 -X PUT "$AUTH_URL/api/v1/sendspin/soft-sync" -H "$ACSRF" -H "$JSON" --data '{"method":"continuous"}'
check "status with auth" 200 "$AUTH_URL/api/v1/sendspin" -H 'Authorization: Bearer test-token-0123456789abcdef'

echo "== how well the player is in sync (Linux backend) =="
if ! make -s -C "$ROOT" -j4 BUILD="$TMP/build" \
    CPPFLAGS="-DLE_ADAPTER_AIRPLAY_SOCK=\\\"$TMP/airplay.sock\\\" -DLE_SENDSPIN_SOCK=\\\"$TMP/sendspin.sock\\\"" \
    "$TMP/build/libreecho-web" >"$TMP/build.log" 2>&1; then
    echo "web daemon for the Linux backend did not build" >&2; tail -20 "$TMP/build.log" >&2; exit 1
fi
# Answers every command on NAME.sock with the data in NAME.json, read anew for
# each, in the envelope of src/adapter/adapter.h. While NAME.error exists, a
# command other than status fails with the text in there. Those are also noted in
# NAME.log. While NAME.hang exists, no command is answered.
cat > "$TMP/sockets.py" <<'PY'
import json, os, socketserver, sys, threading, time

class Answer(socketserver.StreamRequestHandler):
    def handle(self):
        for line in self.rfile:
            asked = json.loads(line)
            while os.path.exists(self.server.name + ".hang"):
                time.sleep(0.02)
            with open(self.server.name + ".json") as data:
                reply = '{"v":1,"id":%d,"ok":true,"data":%s}\n' % (asked["id"], data.read())
            if asked["cmd"] != "status":
                with open(self.server.name + ".log", "a") as log:
                    print(asked["cmd"], json.dumps(asked["args"]), file=log)
                if os.path.exists(self.server.name + ".error"):
                    with open(self.server.name + ".error") as text:
                        reply = '{"v":1,"id":%d,"ok":false,"error":"%s"}\n' % (asked["id"], text.read())
            self.wfile.write(reply.encode())

class Server(socketserver.ThreadingMixIn, socketserver.UnixStreamServer):
    daemon_threads = True

for name in ("airplay", "sendspin"):
    server = Server(os.path.join(sys.argv[1], name + ".sock"), Answer)
    server.name = os.path.join(sys.argv[1], name)
    thread = threading.Thread(target=server.serve_forever)
    thread.start()
PY
OLD='"listening":true,"discoverable":true,"connected":true,"trust":"paired","server":"Music","unpaired_access":false,"streaming":true,"time_synced":true,"volume":40,"muted":false,"client_id":"x"'
player() { printf '{%s}' "$1" > "$TMP/sendspin.json.new"; mv "$TMP/sendspin.json.new" "$TMP/sendspin.json"; }
# Status of the supervisor, with the fields given beside the ones it always has.
supervisor() { printf '{"sendspin_available":true,"sendspin_enabled":true,"sendspin_running":%s,"sendspin_unpaired_access":false%s}' "$1" "$2" > "$TMP/airplay.json.new"; mv "$TMP/airplay.json.new" "$TMP/airplay.json"; }
supervisor true ''
player "$OLD"
python3 "$TMP/sockets.py" "$TMP" & sockets_pid=$!
printf '{"integrations":64}' > "$TMP/linux.json"
"$TMP/build/libreecho-web" --backend linux --config "$TMP/linux.json" --web-root "$ROOT/web" \
    --listen "127.0.0.1:$LINUX_PORT" >"$TMP/linux.log" 2>&1 &
linux_pid=$!
i=0
while ! curl -fsS "$LINUX_URL/api/v1/sendspin" >/dev/null 2>&1; do
    i=$((i + 1)); [ "$i" -lt 150 ] || { echo "Linux web did not start" >&2; cat "$TMP/linux.log" >&2; exit 1; }
    sleep 0.1
done
BEFORE='(.data | del(.sync_error_us,.clock_uncertainty_us,.clock_round_trip_us,.correction_ppm,.hard_syncs,.underruns,.clipped_samples,.soft_sync,.soft_sync_methods))
    == {"installed":true,"enabled":true,"running":true,"state":"playing","listening":true,"discoverable":true,"connected":true,"paired":true,"streaming":true,"time_synced":true,"volume":40,"muted":false,"unpaired_access":false,"server":"Music"}'
jcheck "a sendspind without the figures" "$NO_SYNC" "$LINUX_URL/api/v1/sendspin"
jcheck "its other fields" "$BEFORE" "$LINUX_URL/api/v1/sendspin"
player "$OLD"',"sync_error_us":-87,"correction_ppb":-1234,"hard_syncs":2,"underruns":1,"clipped_samples":3,"clock_uncertainty_us":35,"clock_round_trip_us":810'
jcheck "the figures" \
    '[.data | .sync_error_us, .clock_uncertainty_us, .clock_round_trip_us, .correction_ppm, .hard_syncs, .underruns, .clipped_samples] == [-87,35,810,-1.234,2,1,3]' \
    "$LINUX_URL/api/v1/sendspin"
if grep -q '"correction_ppm":-1\.234,' "$TMP/body"; then ok; else bad "correction" "want -1.234"; fi
jcheck "the other fields beside them" "$BEFORE" "$LINUX_URL/api/v1/sendspin"
player "$OLD"',"sync_error_us":0,"correction_ppb":-7,"hard_syncs":0,"underruns":0,"clipped_samples":0,"clock_uncertainty_us":0,"clock_round_trip_us":0'
jcheck "zero is a value" \
    '[.data | .sync_error_us, .clock_uncertainty_us, .clock_round_trip_us, .correction_ppm, .hard_syncs, .underruns, .clipped_samples] == [0,0,0,-0.007,0,0,0]' \
    "$LINUX_URL/api/v1/sendspin"
player "$OLD"',"sync_error_us":null,"correction_ppb":null,"hard_syncs":null,"underruns":null,"clipped_samples":null,"clock_uncertainty_us":35,"clock_round_trip_us":810'
jcheck "a stream not judged yet" \
    '[.data | .sync_error_us, .clock_uncertainty_us, .clock_round_trip_us, .correction_ppm, .hard_syncs, .underruns, .clipped_samples] == [null,35,810,null,null,null,null]' \
    "$LINUX_URL/api/v1/sendspin"
player "$OLD"',"sync_error_us":"-87","correction_ppb":1.5,"hard_syncs":-1,"underruns":4294967296,"clipped_samples":2.5,"clock_uncertainty_us":true,"clock_round_trip_us":[1]'
jcheck "values that are none" "$NO_SYNC" "$LINUX_URL/api/v1/sendspin"

# The player passes server names of up to 64 bytes of UTF-8. Each name is a jq expression:
# one that ends in a letter of two bytes, and one of which every byte is escaped.
for name in '"0" * 62 + "\u00e9"' '"\"" * 64'; do
    printf '{%s}' "$OLD" | jq -cj ".server = $name" > "$TMP/sendspin.json.new"; mv "$TMP/sendspin.json.new" "$TMP/sendspin.json"
    jcheck "server name $name" ".data.server == $name" "$LINUX_URL/api/v1/sendspin"
done

echo "== soft sync method (Linux backend) =="
LAUTH="X-LibreEcho-CSRF: $(curl -fsS "$LINUX_URL/api/v1/config" | jq -r '.data.csrf_token')"
choose() { want=$1; shift; check "$1" "$want" -X PUT "$LINUX_URL/api/v1/sendspin/soft-sync" -H "$LAUTH" -H "$JSON" --data "{\"method\":\"$2\"}"; }
# What the supervisor has been asked to do since the last look.
asked() {
    got=$(cat "$TMP/airplay.log" 2>/dev/null); rm -f "$TMP/airplay.log"
    if [ "$got" = "$2" ]; then ok; else bad "$1" "supervisor was asked '$got', not '$2'"; fi
}
# The message of the last error.
said() { if jq -e --arg text "$2" '.error.message | contains($text)' "$TMP/body" >/dev/null 2>&1; then ok; else bad "$1" "want an error with '$2'"; fi; }
BOTH=',"soft_sync":"continuous","soft_sync_methods":["continuous","whole_frame"]'

player "$OLD"
jcheck "a sendspind without the choice" "$NO_METHOD" "$LINUX_URL/api/v1/sendspin"
choose 409 "no method to choose there" whole_frame
choose 409 "nor its own" continuous
asked "an old sendspind is left alone" ''

player "$OLD$BOTH"
jcheck "never set: the player's method" \
    '.data.soft_sync == "continuous" and .data.soft_sync_methods == ["continuous","whole_frame"]' "$LINUX_URL/api/v1/sendspin"
jcheck "the other fields beside it" "$BEFORE" "$LINUX_URL/api/v1/sendspin"
choose 200 "whole_frame" whole_frame
asked "the choice goes to the supervisor" 'set_sendspin_soft_sync {"method": "whole_frame"}'
printf '%s' "Sendspin setting could not be stored" > "$TMP/airplay.error"
choose 503 "a choice the supervisor could not store" whole_frame
said "nothing changed" "could not be changed"
asked "it was asked" 'set_sendspin_soft_sync {"method": "whole_frame"}'
printf '%s' "soft sync method stored, but not confirmed by the Sendspin player" > "$TMP/airplay.error"
choose 503 "a choice the player did not confirm" whole_frame
said "it is saved all the same" "is saved, but the Sendspin player has not confirmed it"
rm "$TMP/airplay.error"; asked "it was asked again" 'set_sendspin_soft_sync {"method": "whole_frame"}'

supervisor true ',"sendspin_soft_sync":"whole_frame"'
player "$OLD"',"soft_sync":"whole_frame","soft_sync_methods":["continuous","whole_frame"]'
jcheck "the owner's choice" '.data.soft_sync == "whole_frame"' "$LINUX_URL/api/v1/sendspin"
player "$OLD"
jcheck "an older sendspind does not follow it" "$NO_METHOD" "$LINUX_URL/api/v1/sendspin"
choose 409 "nor any other" continuous
asked "the stored choice is left alone" ''
# A player built without the stored method uses another.
player "$OLD"',"soft_sync":"continuous","soft_sync_methods":["continuous"]'
jcheck "what the player really uses" \
    '.data.soft_sync == "continuous" and .data.soft_sync_methods == ["continuous"]' "$LINUX_URL/api/v1/sendspin"
choose 409 "a method that is not built in" whole_frame
asked "nothing is stored then" ''
player "$OLD"',"soft_sync":"whole_frame","soft_sync_methods":["whole_frame"]'
jcheck "only the other method" '.data.soft_sync_methods == ["whole_frame"]' "$LINUX_URL/api/v1/sendspin"
choose 409 "the continuous one is not built in" continuous
asked "nothing is stored then either" ''

supervisor true ',"sendspin_soft_sync":null'
player "$OLD$BOTH"
jcheck "a choice that cannot be read" \
    '.data.soft_sync == null and .data.soft_sync_methods == ["continuous","whole_frame"]' "$LINUX_URL/api/v1/sendspin"
choose 200 "a new choice replaces it" continuous
asked "the new choice is stored" 'set_sendspin_soft_sync {"method": "continuous"}'

# What needs nothing from the player does not wait for it either. The daemon answers
# one request at a time and gives a player five seconds.
supervisor true ''
touch "$TMP/sendspin.hang"
check "a bad choice while the player hangs" 400 --max-time 2 -X PUT "$LINUX_URL/api/v1/sendspin/soft-sync" -H "$LAUTH" -H "$JSON" --data '{}'
jcheck "the integrations while it hangs" '.data.items[] | select(.id=="sendspin") | .enabled and .installed' --max-time 2 "$LINUX_URL/api/v1/integrations"
check "Sendspin off while it hangs" 200 --max-time 2 -X PUT "$LINUX_URL/api/v1/integrations/sendspin" -H "$LAUTH" -H "$JSON" --data '{"enabled":false}'
check "a choice with Sendspin off while it hangs" 409 --max-time 2 -X PUT "$LINUX_URL/api/v1/sendspin/soft-sync" -H "$LAUTH" -H "$JSON" --data '{"method":"continuous"}'
rm "$TMP/sendspin.hang"
check "Sendspin on again" 200 -X PUT "$LINUX_URL/api/v1/integrations/sendspin" -H "$LAUTH" -H "$JSON" --data '{"enabled":true}'
rm -f "$TMP/airplay.log"

supervisor false ',"sendspin_soft_sync":"whole_frame"'
jcheck "the choice while the player is stopped" \
    '.data.soft_sync == "whole_frame" and .data.soft_sync_methods == null' "$LINUX_URL/api/v1/sendspin"
choose 503 "not while its methods are unknown" continuous
asked "a stopped player gets no choice" ''

printf '{"sendspin_available":false,"sendspin_enabled":false,"sendspin_running":false,"sendspin_unpaired_access":false}' > "$TMP/airplay.json"
choose 501 "an image without the player" whole_frame
choose 501 "whatever the method" fast
check "Sendspin off as well" 200 -X PUT "$LINUX_URL/api/v1/integrations/sendspin" -H "$LAUTH" -H "$JSON" --data '{"enabled":false}'
choose 501 "an image without the player, Sendspin off" whole_frame
rm -f "$TMP/airplay.log"

echo "sendspin api: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
