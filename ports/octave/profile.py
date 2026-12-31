"""Apply only to the disposable OCTAVE UI source copy."""
from pathlib import Path
import sys

base = Path(sys.argv[1]).resolve()
if (base/'.git').exists() or (base/'VERSION').read_text().strip() != '0.15.0':
    raise SystemExit('expected disposable UI 0.15.0 tree')

def replace(path, before, after):
    p = base/path
    text = p.read_text()
    if text.count(before) != 1:
        raise SystemExit('review OCTAVE profile against changed ' + path)
    p.write_text(text.replace(before, after))

sig = 'static int setup_activate_installed_features(struct api_context *c)\n{'
replace('src/api.c', sig, '#include "../ports/octave/setup.h"\n'+sig+'''
    if (c && !strcmp(le_backend_mode(c->backend), "linux")) {
        int failure = octave_ready();
        if (failure) {
            fprintf(stderr, "OCTAVE service readiness failed: %d\\n", failure);
            return LE_IO;
        }
        return LE_OK;
    }''')
replace('src/api.c', 'c->integrations|=16u;c->setup_completed=1;', 'c->integrations&=~16u;c->setup_completed=1;')
replace('src/api.c', 'Installed feature services are not ready', 'OCTAVE: check network lease, muted codec, timer and log services')
# Missing adapters put these field names in the unavailable array before the actual properties.
worker = 'src/http_config_worker.inc'
replace(worker, 'int n, local_only, telemetry, sensitivity, integrations;', 'int n, local_only, telemetry, integrations; long long sensitivity;')
replace(worker, 'json_get_string(saved, "wake_word"', 'json_get_string_top_level(saved, "wake_word"')
replace(worker, 'json_get_int(saved, "wake_sensitivity"', 'json_get_int64_top_level(saved, "wake_sensitivity"')
for name in ('initial-setup.html', 'setup.html', 'index.html'):
    path = base/'web'/name
    text = path.read_text()
    start = text.index('>', text.index('<body')) + 1
    path.write_text(text[:start]+'''\n<aside role="note" style="padding:10px;background:#182437;color:#fff;font:14px system-ui">OCTAVE v10 · USB diagnostics · Settings in RAM. Audio controls only. Playback, microphone, wake word, voice and AirPlay are unavailable.</aside>\n'''+text[start:])
