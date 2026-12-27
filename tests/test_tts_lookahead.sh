#!/bin/sh
set -eu
make build/libreecho-ttsd
cc -std=c99 -O2 -Wall -Wextra -Werror -Isrc/adapter tests/test_tts_level.c -lm -o build/test-tts-level
build/test-tts-level
cc -std=c99 -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -ffunction-sections -fdata-sections -Wl,--gc-sections -Isrc -Isrc/adapter -O2 -Wall -Wextra -Werror tests/test_tts_quiet.c -pthread -lm -o build/quiet
build/quiet
cc -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra -Werror \
    -ffunction-sections -fdata-sections -Isrc -Isrc/adapter \
    tests/test_agent_tts_lookahead.c src/adapter/voice_history.c src/json.c \
    src/log.c -Wl,--gc-sections -pthread -o build/test-agent-tts-lookahead
./build/test-agent-tts-lookahead
cc -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra -Werror \
    -Isrc -Isrc/adapter src/adapter/ttsd.c tests/tts_lookahead_fault_engine.c \
    src/adapter/adapter_server.c src/log.c -pthread -lm -o build/ttsd-lookahead-fault
python3 tests/test_tts_lookahead.py
