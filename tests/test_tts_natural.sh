#!/bin/sh
# Run from any directory; all compiler outputs stay outside the candidate.
set -eu
cd "$(dirname "$0")/.."
build=$(mktemp -d "${TMPDIR:-$HOME/.hermes/cache/scratch}/tts-natural.XXXXXX")
trap 'rm -rf "$build"' EXIT HUP INT TERM
cc=${CC:-cc}
flags="-D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra -Werror"
# Intentional word splitting of compiler flags.
$cc $flags -ffunction-sections -fdata-sections -Isrc -Isrc/adapter \
    tests/test_agent_tts_natural.c src/adapter/voice_reply.c \
    src/adapter/voice_playback.c src/adapter/voice_history.c src/json.c \
    src/log.c -Wl,--gc-sections -pthread -o "$build/natural"
"$build/natural"
$cc $flags -Isrc tests/test_voice_reply.c src/adapter/voice_reply.c \
    -o "$build/legacy"
"$build/legacy"
$cc $flags -ffunction-sections -fdata-sections -Isrc -Isrc/adapter \
    tests/test_agent_tts_lookahead.c src/adapter/voice_history.c src/json.c \
    src/log.c -Wl,--gc-sections -pthread -o "$build/lookahead"
"$build/lookahead"
# Compile the complete production translation unit, but do not link/build UI.
$cc $flags -Isrc -Isrc/adapter -pthread -c src/adapter/agentd.c \
    -o "$build/agentd.o"
