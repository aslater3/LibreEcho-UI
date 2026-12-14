#!/usr/bin/env python3
"""Exercise the shipped wake link recipe with the pinned ExecuTorch layout.

This is a native linker regression, not an ARM32/ExecuTorch inference test.
Only the three target-architecture flags are translated; the production
recipe, archive selection, whole-archive registration, static linking and
unresolved-symbol checks execute unchanged.
"""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
ARCHIVES = (
    "xnnpack_backend", "extension_module_static",
    "extension_data_loader", "extension_flat_tensor",
    "extension_named_data_map", "extension_tensor", "executorch",
    "executorch_core", "extension_threadpool", "XNNPACK",
    "xnnpack-microkernels-prod", "pthreadpool", "cpuinfo", "flatccrt",
)


class WakeLinkClosure(unittest.TestCase):
    def command(self, args, **kwargs):
        return subprocess.run(args, cwd=ROOT, text=True, capture_output=True,
                              timeout=20, **kwargs)

    def test_pinned_layout_links_and_required_archive_remains_mandatory(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            et, speex = root / "et", root / "speex"
            archives = [et / "lib" / f"lib{name}.a" for name in ARCHIVES]
            archives.append(speex / "lib/libspeexdsp.a")
            for archive in archives:
                archive.parent.mkdir(parents=True, exist_ok=True)
                self.command(["ar", "rcs", str(archive)], check=True)
            # A real unresolved reference must be satisfied from a pinned
            # ExecuTorch archive, and the backend archive must be linked whole:
            # nothing references its registration object directly.
            main = root / "main.c"
            main.write_text("int dependency_probe(void);\n"
                            "int backend_registered;\n"
                            "int main(void) {\n"
                            "  return dependency_probe() != 42 || !backend_registered;\n"
                            "}\n")
            dependency = root / "dependency.c"
            dependency.write_text("int dependency_probe(void) { return 42; }\n")
            registration = root / "registration.c"
            registration.write_text(
                "extern int backend_registered;\n"
                "__attribute__((constructor)) static void reg(void)\n"
                "{ backend_registered = 1; }\n")
            obj = root / "main.o"
            dep_obj, reg_obj = root / "dependency.o", root / "registration.o"
            for source, output in ((main, obj), (dependency, dep_obj),
                                   (registration, reg_obj)):
                self.command(["cc", "-c", str(source), "-o", str(output)], check=True)
            required = et / "lib/libexecutorch_core.a"
            self.command(["ar", "rcs", str(required), str(dep_obj)], check=True)
            backend = et / "lib/libxnnpack_backend.a"
            self.command(["ar", "rcs", str(backend), str(reg_obj)], check=True)
            compiler = shutil.which("g++")
            self.assertIsNotNone(compiler)
            wrapper = root / "native-g++"
            wrapper.write_text("#!/usr/bin/env python3\nimport os, sys\n"
                               "flags = ('-march=', '-mfpu=', '-mfloat-abi=')\n"
                               f"os.execv({compiler!r}, [{compiler!r}] + "
                               "[a for a in sys.argv[1:] if not a.startswith(flags)])\n")
            wrapper.chmod(0o755)
            output = root / "build/libreecho-waked-executorch-arm32"
            output.parent.mkdir()
            args = ["make", "--no-print-directory", "-s", str(output),
                    f"BUILD={output.parent}", f"CROSS_COMPILE={root}/native-",
                    f"WAKE_DAEMON_ARM_OBJECTS={obj}", f"WAKE_ET_PREFIX={et}",
                    f"ARM_SPEEX_PREFIX={speex}",
                    "SOURCE_COMMIT=fixture", "SOURCE_DIRTY=0", "SOURCE_DIGEST=fixture"]
            result = self.command(args)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.command([str(output)], check=True)
            output.unlink()
            required.unlink()
            result = self.command(args)
            self.assertNotEqual(result.returncode, 0, "missing required archive accepted")
            self.assertIn("libexecutorch_core.a", result.stderr)
            self.assertFalse(output.exists())


if __name__ == "__main__":
    unittest.main()
