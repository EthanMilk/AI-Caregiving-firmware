"""Verify offline wake and an interrupted connection using actual app handlers."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

from test_custom_wake_word_resume import definition


class NetworkInterruptionTests(unittest.TestCase):
    def test_both_transports_negotiate_asr_confirmation_for_reference_free_duplex(self):
        compiler = shlex.split(os.environ.get('CXX', 'c++'))
        if not compiler or not shutil.which(compiler[0]): self.skipTest('requires C++17')
        root = Path(__file__).resolve().parents[2]
        for transport in ('websocket_protocol.cc', 'mqtt_protocol.cc'):
            self.assertIn('AddAudioCapabilities(features)', (root/'main/protocols'/transport).read_text())
        method = definition((root/'main/protocols/protocol.cc').read_text(),
                            'void Protocol::AddAudioCapabilities(')
        source_text = r'''
#include <cassert>
#include <cstring>
struct cJSON { bool asr=false; };
void cJSON_AddBoolToObject(cJSON*, const char*, bool) {}
void cJSON_AddStringToObject(cJSON* j, const char* key, const char* value) {
    assert(!strcmp(key,"voice_interrupt") && !strcmp(value,"asr")); j->asr=true;
}
struct Codec {
    bool asr=false, vad=true;
    bool supports_asr_interrupt() const { return asr; }
    bool supports_vad_interrupt() const { return vad; }
};
struct Board {
    Codec codec;
    static Board& GetInstance() { static Board b; return b; }
    Codec* GetAudioCodec() { return &codec; }
};
struct Protocol { static void AddAudioCapabilities(cJSON*); };
''' + method + r'''
int main() {
    cJSON legacy; Protocol::AddAudioCapabilities(&legacy); assert(!legacy.asr);
    Board::GetInstance().codec.asr=true;
    cJSON s31; Protocol::AddAudioCapabilities(&s31); assert(s31.asr);
    Board::GetInstance().codec.asr=false; Board::GetInstance().codec.vad=false;
    cJSON software_reference; Protocol::AddAudioCapabilities(&software_reference);
    assert(software_reference.asr == bool(CONFIG_USE_DEVICE_AEC));
}
'''
        with tempfile.TemporaryDirectory() as folder:
            source=Path(folder)/'capability.cc'; source.write_text(source_text,encoding='utf8')
            for enabled in (0,1):
                binary=Path(folder)/f'capability{enabled}.exe'
                subprocess.run(compiler+['-std=c++17',f'-DCONFIG_USE_DEVICE_AEC={enabled}',str(source),'-o',str(binary)],
                               check=True,capture_output=True,text=True,timeout=120)
                subprocess.run([str(binary)],check=True,timeout=10)

    def test_asr_duplex_without_aec_keeps_the_microphone_open_during_playback(self):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest("requires C++17")
        root = Path(__file__).resolve().parents[2]
        method = definition((root / "main/application.cc").read_text(encoding="utf8"),
                            "ListeningMode Application::GetDefaultListeningMode() const")
        source_text = r'''
#include <cassert>
enum ListeningMode { kListeningModeAutoStop, kListeningModeRealtime };
enum AecMode { kAecOff, kAecOnDeviceSide, kAecOnServerSide };
struct Codec {
    bool asr = false;
    bool supports_asr_interrupt() const { return asr; }
};
struct Board {
    Codec codec;
    static Board& GetInstance() { static Board b; return b; }
    Codec* GetAudioCodec() { return &codec; }
};
struct Application {
    AecMode aec_mode_ = kAecOff;
    ListeningMode GetDefaultListeningMode() const;
};
''' + method + r'''
int main() {
    Application app;
    assert(app.GetDefaultListeningMode() == kListeningModeAutoStop);
    Board::GetInstance().codec.asr = true;
    assert(app.GetDefaultListeningMode() == kListeningModeRealtime);
    Board::GetInstance().codec.asr = false;
    app.aec_mode_ = kAecOnDeviceSide;
    assert(app.GetDefaultListeningMode() == kListeningModeRealtime);
    app.aec_mode_ = kAecOnServerSide;
    assert(app.GetDefaultListeningMode() == kListeningModeRealtime);
}
'''
        with tempfile.TemporaryDirectory() as folder:
            source, binary = Path(folder) / 'duplex.cc', Path(folder) / 'duplex.exe'
            source.write_text(source_text, encoding='utf8')
            subprocess.run(compiler + ['-std=c++17', str(source), '-o', str(binary)],
                           check=True, capture_output=True, text=True, timeout=120)
            subprocess.run([str(binary)], check=True, timeout=10)

    def test_offline_wake_rearms_and_connection_loss_returns_to_idle(self):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest("requires C++17")
        root = Path(__file__).resolve().parents[2]
        application = (root / "main" / "application.cc").read_text(encoding="utf-8")
        methods = "\n".join(definition(application, name) for name in (
            "void Application::HandleNetworkDisconnectedEvent()",
            "void Application::BeginWakeWordInvoke(",
            "void Application::ContinueOpenAudioChannel(",
        ))
        stubs = r'''
#include <cassert>
#include <functional>
#include <string>

#define ESP_LOGI(...) ((void)0)
enum State { kDeviceStateIdle, kDeviceStateConnecting, kDeviceStateListening,
             kDeviceStateSpeaking, kDeviceStateNotifying };
enum class PowerSaveLevel { PERFORMANCE };
using ListeningMode = int;
namespace Lang {
namespace Strings { const char* SERVER_NOT_CONNECTED = "offline"; }
namespace Sounds { const char* OGG_POPUP = "popup"; }
}
struct Display {
    int notifications = 0;
    void ShowNotification(const char*, int) { ++notifications; }
    void UpdateStatusBar(bool) {}
};
struct Board {
    static Board& GetInstance() { static Board board; return board; }
    Display display;
    Display* GetDisplay() { return &display; }
    void SetPowerSaveLevel(PowerSaveLevel) {}
};
struct Protocol {
    int open_count = 0;
    int close_count = 0;
    bool IsAudioChannelOpened() { return false; }
    bool OpenAudioChannel() { ++open_count; return true; }
    void CloseAudioChannel(bool send_goodbye) { assert(!send_goodbye); ++close_count; }
};
struct Audio {
    bool armed = false;
    int encoded = 0;
    int sounds = 0;
    void EncodeWakeWord() { ++encoded; }
    void PlaySound(const char*) { ++sounds; }
    void EnableWakeWordDetection(bool enable) { armed = enable; }
};
struct Application {
    State state = kDeviceStateIdle;
    bool network_available_ = false;
    Protocol* protocol_ = nullptr;
    Audio audio_service_;
    State GetDeviceState() { return state; }
    bool SetDeviceState(State next) { state = next; return true; }
    void SetListeningMode(ListeningMode) { state = kDeviceStateListening; }
    void StopNotification() { state = kDeviceStateIdle; }
    void Schedule(std::function<void()>) {}
    void ContinueWakeWordInvoke(const std::string&) {}
    void HandleNetworkDisconnectedEvent();
    void BeginWakeWordInvoke(const std::string&);
    void ContinueOpenAudioChannel(ListeningMode);
};
'''
        driver = r'''
int main() {
    Application app;
    Protocol protocol;
    app.protocol_ = &protocol;
    app.BeginWakeWordInvoke("wake");
    assert(app.state == kDeviceStateIdle && app.audio_service_.armed);
    assert(app.audio_service_.encoded == 0 && app.audio_service_.sounds == 1);
    assert(Board::GetInstance().display.notifications == 1);

    app.state = kDeviceStateConnecting;
    app.ContinueOpenAudioChannel(0);
    assert(app.state == kDeviceStateIdle && protocol.open_count == 0);

    app.state = kDeviceStateConnecting;
    app.HandleNetworkDisconnectedEvent();
    assert(app.state == kDeviceStateIdle && protocol.close_count == 1);

    app.network_available_ = true;
    app.BeginWakeWordInvoke("wake");
    assert(app.state == kDeviceStateConnecting && app.audio_service_.encoded == 1);
    app.ContinueOpenAudioChannel(0);
    assert(app.state == kDeviceStateListening && protocol.open_count == 1);
}
'''
        with tempfile.TemporaryDirectory() as folder:
            source = Path(folder) / "network.cc"
            binary = Path(folder) / ("network.exe" if os.name == "nt" else "network")
            source.write_text(stubs + methods + driver, encoding="utf-8")
            subprocess.run(compiler + ["-std=c++17", str(source), "-o", str(binary)],
                           check=True, capture_output=True, text=True, timeout=120)
            subprocess.run([str(binary)], check=True, timeout=10)
