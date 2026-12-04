"""Execute the real motion callbacks against a UART stub, including write failures."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

from test_custom_wake_word_resume import definition

ROOT = Path(__file__).resolve().parents[2]


class SparkBotChassisMotionTests(unittest.TestCase):
    def test_direction_output_and_uart_failure_acknowledgement(self):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or shutil.which(compiler[0]) is None:
            self.skipTest("requires a host C++23 compiler")
        source = (ROOT / "main/boards/espressif/esp-sparkbot/esp_sparkbot_board.cc").read_text(encoding="utf-8")
        methods = []
        for tool, method in (("go_forward", "Forward"), ("go_back", "Back"),
                             ("turn_left", "Left"), ("turn_right", "Right")):
            callback = definition(source[source.index(f'"self.chassis.{tool}"'):],
                                  "[this](const PropertyList& properties) -> ReturnValue")
            methods.append(callback.replace("[this]", f"ReturnValue {method}", 1)
                           .replace(" -> ReturnValue", "", 1))
        send = definition(source, "bool SendUartMessage(")
        program = r'''
#include <cassert>
#include <cstring>
#include <string>
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ECHO_UART_PORT_NUM 1
using ReturnValue=bool;
struct PropertyList {};
bool writable=true;
int writes=0;
std::string sent;
int uart_write_bytes(int port,const char* text,size_t size) {
    assert(port==1); ++writes; sent.assign(text,size);
    return writable ? static_cast<int>(size) : static_cast<int>(size)-1;
}
struct Board {
''' + send + "\n".join(methods) + r'''
};
int main() {
    Board board;
    assert(board.Forward({}) && sent=="x0.0 y-0.8");
    assert(board.Back({}) && sent=="x0.0 y1.0");
    assert(board.Left({}) && sent=="x-1.0 y0.0");
    assert(board.Right({}) && sent=="x1.0 y0.0");
    assert(writes==4);
    writable=false;
    assert(!board.Forward({})); assert(!board.Back({}));
    assert(!board.Left({})); assert(!board.Right({}));
    assert(writes==8);
}
'''
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            cpp = folder / "motion.cc"
            cpp.write_text(program, encoding="utf-8")
            binary = folder / ("motion.exe" if os.name == "nt" else "motion")
            run = subprocess.run(compiler + ["-std=c++23", str(cpp), "-o", str(binary)],
                                 capture_output=True, text=True, timeout=120)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
