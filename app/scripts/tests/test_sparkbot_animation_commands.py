"""Exercise the real animation tool registrations with cJSON and MCP serialization."""
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
BOARD = ROOT / "main/boards/espressif/esp-sparkbot"


class SparkBotAnimationCommandTests(unittest.TestCase):
    def test_catalogue_and_commands_cover_exactly_the_42_assets(self):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or shutil.which(compiler[0]) is None:
            self.skipTest("requires a host C++23 compiler")
        source = (BOARD / "esp_sparkbot_board.cc").read_text(encoding="utf-8")
        start = source.index('        mcp_server.AddTool(\n            "self.screen.list_animations"')
        end = source.index('        mcp_server.AddTool(\n            "self.screen.set_display_brightness"', start)
        registration = source[start:end]
        program = r'''
#include <cassert>
#include <cstdlib>
#include <iostream>
#include <map>
#include "mcp_server.h"
#include "otto_animations.h"
struct FakeDisplay {
    std::string played;
    bool available=true;
    int resets=0;
    bool PlayAnimation(const std::string& request) {
        played=sparkbot::ResolveOttoAnimation(request); return available && !played.empty();
    }
    bool ResumeAutomaticAnimation() { ++resets; return true; }
};
struct FakeServer {
    std::map<std::string,std::unique_ptr<McpTool>> tools;
    void AddTool(const std::string& name,const std::string& description,
                 const PropertyList& properties,ToolCallback callback) {
        tools[name]=std::make_unique<McpTool>(name,description,properties,std::move(callback));
    }
};
struct Board {
    FakeDisplay display;
    FakeDisplay* display_=&display;
    void Register(FakeServer& mcp_server) {
''' + registration + r'''
    }
};
int main() {
    Board board; FakeServer server; board.Register(server); assert(server.tools.size()==3);
    auto& list=*server.tools.at("self.screen.list_animations");
    auto result=list.Call(PropertyList()); assert(result);
    CJsonUniquePtr envelope(cJSON_Parse(result->c_str())); assert(envelope);
    auto* content=cJSON_GetArrayItem(cJSON_GetObjectItem(envelope.get(),"content"),0);
    const char* text=cJSON_GetStringValue(cJSON_GetObjectItem(content,"text")); assert(text);
    CJsonUniquePtr catalogue(cJSON_Parse(text)); assert(catalogue);
    auto* entries=cJSON_GetObjectItem(catalogue.get(),"animations");
    assert(cJSON_GetArraySize(entries)==42);
    auto& play=*server.tools.at("self.screen.play_animation");
    for(int i=0;i<42;++i) {
        auto* entry=cJSON_GetArrayItem(entries,i);
        const std::string id=cJSON_GetStringValue(cJSON_GetObjectItem(entry,"id"));
        const std::string command=cJSON_GetStringValue(cJSON_GetObjectItem(entry,"command"));
        auto properties=play.properties();
        assert(properties.begin()->set_value(command));
        assert(play.Call(properties)); assert(board.display.played==id);
        assert(properties.begin()->set_value(id));
        assert(play.Call(properties)); assert(board.display.played==id);
    }
    auto properties=play.properties();
    assert(!properties.begin()->set_value(std::string(65,'x')));
    assert(properties.begin()->set_value(std::string("../happy")));
    assert(!play.Call(properties));
    assert(properties.begin()->set_value(std::string("happy")));
    board.display.available=false; assert(!play.Call(properties));
    auto& reset=*server.tools.at("self.screen.reset_animation");
    assert(reset.Call(PropertyList()) && board.display.resets==1);
    std::cout << text << '\n';
}
'''
        flags = shlex.split(os.environ.get("MCP_CJSON_CFLAGS", "-I/usr/include/cjson"))
        libs = shlex.split(os.environ.get("MCP_CJSON_LIBS", "-lcjson -lmbedcrypto"))
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            (folder / "esp_system.h").write_text(
                '#include <cstdlib>\n[[noreturn]] inline void esp_system_abort(const char*) { std::abort(); }\n',
                encoding="utf-8")
            driver = folder / "commands.cc"
            driver.write_text(program, encoding="utf-8")
            binary = folder / ("commands.exe" if os.name == "nt" else "commands")
            run = subprocess.run(compiler + ["-std=c++23", *flags, "-I", str(folder),
                                            "-I", str(ROOT / "main"), "-I", str(BOARD),
                                            str(driver), *libs, "-o", str(binary)],
                                 capture_output=True, text=True, timeout=180)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            catalogue = json.loads(run.stdout)
        expected = set(json.loads((BOARD / "assets/otto/manifest.json").read_text(encoding="utf-8"))["assets"])
        self.assertEqual({item["id"] + ".gif" for item in catalogue["animations"]}, expected)
        self.assertEqual(len({item["command"] for item in catalogue["animations"]}), 42)
        self.assertEqual(catalogue["resume_command"], "恢复自动表情")
