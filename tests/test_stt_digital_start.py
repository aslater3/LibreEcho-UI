"""Optional host Zipformer test. Public PCM only; no transcripts saved."""
import ctypes as c
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile
import wave

ROOT = Path(__file__).resolve().parents[1]
SDK = Path(os.environ['SHERPA_HOST_PREFIX']).resolve()
MODEL = Path(os.environ['LE_TEST_D0_MODEL_DIR']).resolve()
PINS = {
    'encoder-epoch-99-avg-1.int8.onnx': '3810755ce7c3ab26b42a8bcf39d191308fa27fb0f53358823ba46141d03b7eb3',
    'decoder-epoch-99-avg-1.int8.onnx': 'c03d093958235e695c65ca330f45567cd927ba224df11857f93e996be9cea291',
    'joiner-epoch-99-avg-1.int8.onnx': 'e085d73b593cf9b0707f370dbd656d58327d3fe36d80d849202ef81df02cb01e',
    'tokens.txt': '49e3c2646595fd907228b3c6787069658f67b17377c60aeb8619c4551b2316fb',
}


def run(lib, engine, data, chunk):
    stream = lib.stt_engine_stream_create(engine)
    assert stream
    try:
        result = c.create_string_buffer(1024)
        for offset in range(0, len(data), 2 * chunk):
            part = data[offset:offset + 2 * chunk]
            rc = lib.stt_engine_stream_accept(stream, part, len(part) // 2,
                                              result, len(result))
            assert rc >= 0
            if rc:
                break
        assert lib.stt_engine_stream_finish(stream, result, len(result)) == 0
        return rc, result.value
    finally:
        lib.stt_engine_stream_destroy(stream)


def main():
    if not __debug__:
        raise RuntimeError('requires enabled assertions')
    for name, digest in PINS.items():
        assert hashlib.sha256((MODEL / name).read_bytes()).hexdigest() == digest, name
    with wave.open(str(ROOT / 'tests/voice-e2e/fixtures/alexa-what-time.wav')) as wav:
        assert wav.getparams()[:3] == (1, 2, 16000)
        audio = wav.readframes(wav.getnframes())
    os.environ['LE_STT_EXPERIMENTAL_DIGITAL_START'] = '1'
    with tempfile.TemporaryDirectory() as tmp:
        so = Path(tmp) / 'stt.so'
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-shared', '-fPIC',
                        '-O2', '-Wall', '-Wextra', '-Werror', '-I' + str(SDK / 'include'),
                        'src/adapter/stt_engine_sherpa.cpp', '-L' + str(SDK / 'lib'),
                        '-Wl,-rpath,' + str(SDK / 'lib'), '-lsherpa-onnx-c-api',
                        '-o', so], cwd=ROOT, check=True, timeout=60)
        lib = c.CDLL(str(so))
        ptr, size = c.c_void_p, c.c_size_t
        lib.stt_engine_init.argtypes = [c.c_char_p, c.c_uint]
        lib.stt_engine_init.restype = ptr
        lib.stt_engine_stream_create.argtypes = [ptr]
        lib.stt_engine_stream_create.restype = ptr
        lib.stt_engine_stream_accept.argtypes = [ptr, c.c_char_p, size, ptr, size]
        lib.stt_engine_stream_finish.argtypes = [ptr, ptr, size]
        for f in (lib.stt_engine_stream_destroy, lib.stt_engine_destroy):
            f.argtypes = [ptr]
            f.restype = None
        engine = lib.stt_engine_init(os.fsencode(MODEL), 2)
        assert engine
        try:
            for chunk in (1600, 2048, 319):
                for ms in (1400, 1600, 1800):
                    speech = audio[ms * 32:] + bytes(64000)
                    direct = run(lib, engine, speech, chunk)
                    assert direct == (1, b'WHAT TIME IS IT'), (ms, chunk, 'direct')
                    delayed = run(lib, engine, bytes(160000) + speech, chunk)
                    assert direct == delayed, (ms, chunk, 'after digital silence')
                assert run(lib, engine, bytes(160000), chunk) == (0, b'')
            print('Zipformer D0: 3 cuts x immediate/delayed x 3 chunk sizes + silence OK')
        finally:
            lib.stt_engine_destroy(engine)


if __name__ == '__main__':
    main()
