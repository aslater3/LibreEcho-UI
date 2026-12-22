"""Exercise each shipped init block without starting any device services."""
import os
from pathlib import Path
import subprocess
import tempfile

CONTROLS = {'micd': ['LE_MIC_EXPERIMENTAL_BEAM_GROUP'], 'waked': ['LE_WAKED_EXPERIMENTAL_REF_EDGE', 'LE_WAKED_EXPERIMENTAL_RESIDUAL'], 'agentd': ['LE_VOICE_EXPERIMENTAL_NS_BOOTSTRAP'], 'sttd': ['LE_STT_EXPERIMENTAL_DIGITAL_START']}


def main():
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        for svc, keys in CONTROLS.items():
            script = (root / f"init/libreecho-{svc}.init").read_text()
            body = script.split("# Voice front-end candidate:", 1)[1].split("\n", 1)[1]
            body = body.split("# End voice front-end candidate.", 1)[0]
            body = body.replace("/etc/libreecho/", "./") + "\nenv\n"
            for target, marker, override, expect in (
                ("radar_puffin", None, None, None),
                ("radar_puffin", "bad", None, None),
                ("biscuit", "radar-v1", None, None),
                ("radar_puffin", "radar-v1", None, "1"),
                ("radar_puffin", "radar-v1", "0", "0"),
            ):
                (d / "target").write_text(f"target_id={target}\n")
                flag = d / "voice-front-end"
                flag.unlink(missing_ok=True)
                if marker:
                    flag.write_text(marker + "\n")
                env = {"PATH": os.defpath}
                if override:
                    env.update(dict.fromkeys(keys, override))
                output = subprocess.check_output(["sh", "-eu", "-c", body], cwd=d,
                                                 env=env, text=True)
                actual = dict(line.split("=", 1) for line in output.splitlines())
                if any(actual.get(key) != expect for key in keys):
                    raise AssertionError((svc, target, marker, override))
    print("voice front-end: all service defaults, board gates and opt-outs OK")


if __name__ == "__main__":
    main()
