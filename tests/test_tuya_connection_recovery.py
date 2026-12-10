"""Run actual application recovery methods with host transport/audio boundaries."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_audio_abort import block, method

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include <cassert>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "device_state.h"
#include "tuya_connection_recovery.h"
#define CONFIG_PROTOCOL_TUYA 1
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
enum ListeningMode { kListeningModeAutoStop, kListeningModeManualStop, kListeningModeRealtime };
namespace Lang { namespace Strings { const char* ERROR="error"; } }
int64_t now_ms=0;
int64_t esp_timer_get_time() { return now_ms * 1000; }
struct AudioStreamPacket {};
std::vector<std::string> calls;
struct AudioService {
    bool running=true;
    std::deque<std::unique_ptr<AudioStreamPacket>> packets;
    void EnableVoiceProcessing(bool enable) { running=enable; calls.push_back(enable?"record":"stop"); }
    void FlushAudioQueues() { packets.clear(); calls.push_back("flush"); }
    std::unique_ptr<AudioStreamPacket> PopPacketFromSendQueue() {
        if (packets.empty()) return nullptr;
        auto p=std::move(packets.front()); packets.pop_front(); return p;
    }
};
struct Display { void ShowNotification(const char*) {} };
enum class PowerSaveLevel { PERFORMANCE, LOW_POWER };
struct Board {
    Display display;
    PowerSaveLevel power=PowerSaveLevel::LOW_POWER;
    static Board& GetInstance() { static Board board; return board; }
    Display* GetDisplay() { return &display; }
    void SetPowerSaveLevel(PowerSaveLevel level) { power=level; }
};
struct Protocol {
    bool opened=true, open_ok=true, send_ok=false;
    int closes=0, opens=0;
    bool IsAudioChannelOpened() { return opened; }
    bool SendAudio(std::unique_ptr<AudioStreamPacket>) { return send_ok; }
    void CloseAudioChannel(bool goodbye=true) {
        assert(!audio->running); ++closes; opened=false; calls.push_back("close");
        // Reproduce an in-flight encoder frame arriving during teardown.
        audio->packets.emplace_back(new AudioStreamPacket);
    }
    bool OpenAudioChannel() { ++opens; opened=open_ok; return open_ok; }
    AudioService* audio=nullptr;
};
struct Application {
    DeviceState state=kDeviceStateListening;
    AudioService audio_service_;
    std::unique_ptr<Protocol> protocol_=std::make_unique<Protocol>();
    TuyaConnectionRecovery tuya_recovery_;
    bool tuya_voice_session_requested_=true;
    std::atomic<bool> network_available_{true};
    bool tuya_connection_loss_handled_=false;
    ListeningMode listening_mode_=kListeningModeRealtime, tuya_recovery_mode_=kListeningModeRealtime;
    std::mutex tts_mutex_;
    int alerts=0;
    Application() { protocol_->audio=&audio_service_; }
    DeviceState GetDeviceState() { return state; }
    bool SetDeviceState(DeviceState s) {
        state=s;
        if (s==kDeviceStateListening) audio_service_.EnableVoiceProcessing(true);
        return true;
    }
    uint64_t CancelTtsLocked() { return 0; }
    void Alert(const char*, const char*, const char*) { ++alerts; }
    void DismissAlert() {}
    void SetListeningMode(ListeningMode);
    void HandleTuyaConnectionLoss(const std::string&);
    void CheckTuyaConnectionRecovery();
    void CancelTuyaConnectionRecovery();
};
// METHODS
int main() {
    // Stop the producer before transport teardown, then purge late frames.
    Application a;
    a.HandleTuyaConnectionLoss("lost");
    assert(a.state==kDeviceStateIdle && !a.audio_service_.running);
    assert(a.audio_service_.packets.empty());
    assert(a.protocol_->closes==1 && a.alerts==1 && a.tuya_recovery_.Pending());
    a.HandleTuyaConnectionLoss("duplicate");
    assert(a.protocol_->closes==1 && a.alerts==1);
    now_ms=1999; a.CheckTuyaConnectionRecovery(); assert(a.protocol_->opens==0);
    now_ms=2000; a.CheckTuyaConnectionRecovery();
    assert(a.protocol_->opens==1 && a.state==kDeviceStateListening);
    assert(a.listening_mode_==kListeningModeRealtime && a.audio_service_.running);
    assert(!a.tuya_recovery_.Pending());
    now_ms=5000; a.HandleTuyaConnectionLoss("another fault");
    assert(a.tuya_recovery_.Pending() && a.alerts==2);

    // Manual stop and Wi-Fi provisioning must never reopen a conversation.
    now_ms=0; Application stopped;
    stopped.HandleTuyaConnectionLoss("lost");
    stopped.CancelTuyaConnectionRecovery(); now_ms=3000;
    stopped.CheckTuyaConnectionRecovery(); assert(stopped.protocol_->opens==0);
    now_ms=0; Application provision;
    provision.HandleTuyaConnectionLoss("lost"); provision.state=kDeviceStateWifiConfiguring;
    now_ms=3000; provision.CheckTuyaConnectionRecovery();
    assert(provision.protocol_->opens==0 && !provision.tuya_recovery_.Pending());

    // An intentional idle session is cleaned up without starting new dialogue.
    now_ms=0; Application idle; idle.state=kDeviceStateIdle;
    idle.tuya_voice_session_requested_=false; idle.HandleTuyaConnectionLoss("lost");
    now_ms=3000; idle.CheckTuyaConnectionRecovery(); assert(idle.protocol_->opens==0);

    // Offline waits consume the wall-clock budget but do not open sockets.
    now_ms=0; Application offline; offline.HandleTuyaConnectionLoss("lost");
    offline.network_available_=false; now_ms=5000; offline.CheckTuyaConnectionRecovery();
    assert(offline.protocol_->opens==0);
    now_ms=60000; offline.CheckTuyaConnectionRecovery();
    assert(!offline.tuya_recovery_.Pending() && !offline.tuya_voice_session_requested_);

    // Failed reconnects back off, preserve silence, and stop after five tries.
    now_ms=0; Application fail; fail.protocol_->open_ok=false;
    fail.HandleTuyaConnectionLoss("lost");
    for (int64_t t : {2000,6000,14000,30000,46000}) {
        now_ms=t; fail.CheckTuyaConnectionRecovery();
    }
    assert(fail.protocol_->opens==5 && !fail.tuya_recovery_.Pending());
    assert(fail.state==kDeviceStateIdle && !fail.audio_service_.running && fail.alerts==1);
    assert(Board::GetInstance().power==PowerSaveLevel::LOW_POWER);
}
'''


class TuyaConnectionRecoveryTests(unittest.TestCase):
    def test_recovery_lifecycle(self):
        source = (ROOT / 'main/application.cc').read_text()
        names = ('HandleTuyaConnectionLoss', 'CheckTuyaConnectionRecovery',
                 'CancelTuyaConnectionRecovery', 'SetListeningMode')
        for name in names:
            self.assertTrue('Application::' + name + '(' in source,
                            'missing bounded AI-session recovery: ' + name)
        methods = '\n'.join(method(source, 'Application::' + name + '(') for name in names)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / 'test.cc').write_text(HARNESS.replace('// METHODS', methods))
            subprocess.run(['c++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                            '-Wno-unused-parameter', '-fsanitize=address,undefined',
                            '-I', str(ROOT / 'main'), str(path / 'test.cc'),
                            '-o', str(path / 'test')], check=True, timeout=60)
            subprocess.run([str(path / 'test')], check=True, timeout=15)

    def test_send_failure_and_callback_use_same_recovery(self):
        source = (ROOT / 'main/application.cc').read_text()
        sending = block(source, 'if (bits & MAIN_EVENT_SEND_AUDIO)')
        self.assertIn('HandleTuyaConnectionLoss(', sending)
        callback = block(source, 'protocol_->OnNetworkError(')
        self.assertIn('HandleTuyaConnectionLoss(', callback)
        self.assertIn('CheckTuyaConnectionRecovery(', block(source, 'if (bits & MAIN_EVENT_CLOCK_TICK)'))
        for name in ('HandleToggleChatEvent', 'HandleStopListeningEvent', 'HandleWakeWordDetectedEvent'):
            self.assertIn('CancelTuyaConnectionRecovery(', method(source, 'Application::' + name + '('))
        network = block(source, 'board.SetNetworkEventCallback(')
        self.assertIn('network_available_ = true', network)
        self.assertIn('network_available_ = false', network)


if __name__ == '__main__':
    unittest.main()
