"""Stored empty OTA settings must not select a different authentication endpoint."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class OtaUrlTests(unittest.TestCase):
    def test_default_empty_and_explicit_settings_resolve_consistently(self):
        compiler = shlex.split(os.environ.get('CXX', 'c++'))
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest('requires C++17')
        with tempfile.TemporaryDirectory() as folder:
            source = Path(folder) / 'ota_url.cc'
            source.write_text(r'''
#include "main/protocols/ota_url.h"
#include <cstdlib>
int main() {
    const std::string configured = "http://unit.invalid/xiaozhi/ota/";
    const std::string explicit_url = "https://other.invalid/xiaozhi/ota/";
    if (ResolveOtaUrl("", configured) != configured) return 1;
    if (ResolveOtaUrl(explicit_url, configured) != explicit_url) return 2;
    if (ResolveOtaUrl("", "") != "") return 3;
    if (ResolveOtaUrl(explicit_url, "") != explicit_url) return 4;
    if (RecoverOtaUrl("http://192.168.0.8:8004/xiaozhi/ota/", "ws://fixed.local:8000/xiaozhi/v1/")
        != "http://fixed.local:8004/xiaozhi/ota/") return 5;
    if (!RecoverOtaUrl(explicit_url, "ws://fixed.local/xiaozhi/v1/").empty()) return 6;
    if (!RecoverOtaUrl(explicit_url, "wss://user@fixed.local/xiaozhi/v1/").empty()) return 7;
    if (RecoverOtaUrl("http://[::1]:8004/ota", "ws://[::2]:8000/v1") != "http://[::2]:8004/ota") return 8;
}
''', encoding='utf-8')
            binary = Path(folder) / ('ota-url.exe' if os.name == 'nt' else 'ota-url')
            compiled = subprocess.run(compiler + ['-std=c++20', '-I', str(ROOT), str(source), '-o', str(binary)],
                                      capture_output=True, text=True, timeout=120)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
