"""Run the real chassis light callback, including partial UART writes."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest
from test_custom_wake_word_resume import definition

ROOT = Path(__file__).resolve().parents[2]


class SparkBotLightModeTests(unittest.TestCase):
    def test_all_presets_round_trip_and_failures_preserve_state(self):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or shutil.which(compiler[0]) is None:
            self.skipTest("requires a host C++23 compiler")
        source = (ROOT / "main/boards/espressif/esp-sparkbot/esp_sparkbot_board.cc").read_text(encoding="utf-8")
        callback = definition(source[source.index('"self.chassis.switch_light_mode"'):],
                              "[this](const PropertyList& properties) -> ToolResult")
        callback = callback.replace("[this]", "ToolResult Apply", 1).replace(" -> ToolResult", "", 1)
        send = definition(source, "bool SendUartMessage(")
        program = r'''
#include <cassert>
#include <cstring>
#include <expected>
#include <string>
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ECHO_UART_PORT_NUM 1
using light_mode_t=int;
using ToolResult=std::expected<bool,std::string>;
bool writable=true;
int writes=0;
std::string sent;
int uart_write_bytes(int,const char* text,size_t size) {
    ++writes; sent.assign(text,size); return writable ? size : size-1;
}
struct Value {
    int mode;
    template<class T> T value() const { return static_cast<T>(mode); }
};
struct PropertyList {
    int mode;
    Value operator[](const char*) const { return {mode}; }
};
struct Board {
    light_mode_t light_mode_=2;
''' + send + callback + r'''
};
int main() {
    Board board;
    for(int i=1;i<=6;++i) {
        auto result=board.Apply({i}); assert(result && *result);
        assert(sent==std::string("w")+static_cast<char>('0'+i+2));
        assert(board.light_mode_-2==i);
    }
    const int old_writes=writes;
    for(int i:{-1,0,7,999}) assert(!board.Apply({i}));
    assert(writes==old_writes && board.light_mode_==8);
    writable=false; assert(!board.Apply({1})); assert(board.light_mode_==8);
}
'''
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            cpp = folder / "lights.cc"
            cpp.write_text(program, encoding="utf-8")
            binary = folder / ("lights.exe" if os.name == "nt" else "lights")
            run = subprocess.run(compiler + ["-std=c++23", str(cpp), "-o", str(binary)],
                                 capture_output=True, text=True, timeout=120)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
