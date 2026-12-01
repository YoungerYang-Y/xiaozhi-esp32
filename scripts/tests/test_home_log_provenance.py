"""Keep accepted audio provenance when cancellation advances the global intent."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_checked_settings import compiler_command
from test_startup_wake_word_hint import definition
from test_audio_capture_pause import method

ROOT = Path(__file__).resolve().parents[2]


class HomeLogProvenanceTest(unittest.TestCase):
    def test_cancel_fences_accepted_packet_and_preempted_tts_start(self):
        source = (ROOT / 'main/application.cc').read_text()
        callback = definition(source, 'protocol_->OnIncomingAudio(')
        begin = source.index('uint32_t diagnostic_round = 0;',
                             source.index('strcmp(state->valuestring, "start")'))
        end = source.index('\n#endif\n                Schedule(', begin)
        capture_start = source[begin:end]
        fixture = r'''
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include "main/audio/conversation_audio_diagnostics.h"
using namespace std::chrono_literals;
#define CONFIG_WAVESHARE_1_85C_HOME 1
#define CONFIG_HOME_LOCAL_LOGS 1
#define CONFIG_WAVESHARE_1_85C_HOME_NETWORK_ALERTS 0
std::mutex gate_mutex;
std::condition_variable gate_cv;
bool admitted=false, cancel_started=false, release_receive=false;
struct HomeLocalLog {
 static HomeLocalLog& GetInstance() {static HomeLocalLog log; return log;}
 void Record(const char*, const char*, uint64_t) {
  std::lock_guard<std::mutex> lock(gate_mutex);
  cancel_started=true; gate_cv.notify_all();
 }
};
struct AudioStreamPacket { uint64_t source_channel_token=0, log_interaction_id=0; };
struct Protocol {
 using ChannelToken=uint64_t;
 std::function<void(std::unique_ptr<AudioStreamPacket>, ChannelToken)> receive;
 template<class T> void OnIncomingAudio(T callback) { receive=callback; }
};
constexpr int kDeviceStateSpeaking=1;
struct Application {
 Protocol value; Protocol* protocol_=&value;
 std::mutex audio_receive_mutex_;
 std::atomic<uint32_t> protocol_callback_epoch_{5};
 std::atomic<uint64_t> conversation_intent_{7}, accepted_channel_intent_{7};
 std::atomic<uint64_t> accepted_channel_token_{23};
 std::atomic<bool> conversation_events_enabled_{true};
 bool home_pending_conversation_=false, pending_listening_start_=false;
 bool play_popup_on_listening_=false, home_assets_busy_=false;
 void* home_command_timer_=nullptr;
 struct {void CancelCommand() {}} home_policy_;
 void EndWaitingResponseTurn() {} void HomeRetireProtocol() {} void StopNotification() {}
 struct Audio {
  ConversationAudioDiagnostics diagnostics;
  std::vector<ConversationAudioDiagnostics::Summary> summaries;
  uint32_t queued=0;
  Audio() {diagnostics.on_summary=[&](const auto& s) {summaries.push_back(s);};}
  uint32_t DiagnoseConversationReceive(uint64_t token, uint64_t interaction, bool current, bool speaking) {
   return diagnostics.Receive(token,interaction,0,current,speaking);
  }
  uint32_t DiagnoseConversationStart(uint64_t token, uint64_t interaction) {
   return diagnostics.Start(token,interaction,0);
  }
  void DiagnoseConversationCancel(const char* reason) {diagnostics.Cancel(reason);}
  void PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket>, bool wait, uint32_t round) {
   assert(!wait); queued=round; diagnostics.Enqueue(round,true);
  }
  void StopLocalCommands() {} void SetInputPaused(bool) {}
  void ResetDecoder() {diagnostics.Reset(1); diagnostics.Clear(queued,false); queued=0;}
 } audio_service_;
 int GetDeviceState() {return kDeviceStateSpeaking;}
 uint32_t ListeningPauseSequence() {return 0;}
 uint64_t ConversationIntentSequence() {return conversation_intent_.load();}
 bool IsConversationEventCurrent(uint64_t token, uint32_t) {
  if (!conversation_events_enabled_ || accepted_channel_token_!=token) return false;
  std::unique_lock<std::mutex> lock(gate_mutex);
  admitted=true; gate_cv.notify_all();
  assert(gate_cv.wait_for(lock,3s,[] {return release_receive;}));
  return true;
 }
 void Install() {
  const uint32_t callback_epoch=5;
CALLBACK);
 }
 uint32_t CapturePreemptedStart() {
  const uint32_t callback_epoch=5, pause_sequence=0;
  const uint64_t token=23;
CAPTURE_START
  return diagnostic_round;
 }
 void HomeCancelInteraction();
};
void esp_timer_stop(void*) {}
CANCEL
int main() {
 Application app; app.Install();
 app.audio_service_.DiagnoseConversationStart(23,7);
 std::thread receiver([&] {app.value.receive(std::make_unique<AudioStreamPacket>(),23);});
 {
  std::unique_lock<std::mutex> lock(gate_mutex);
  assert(gate_cv.wait_for(lock,3s,[] {return admitted;}));
 }
 std::thread canceller([&] {app.HomeCancelInteraction();});
 {
  std::unique_lock<std::mutex> lock(gate_mutex);
  assert(gate_cv.wait_for(lock,3s,[] {return cancel_started;}));
  release_receive=true; gate_cv.notify_all();
 }
 receiver.join(); canceller.join();
 assert(app.audio_service_.summaries.size()==1);
 const auto& summary=app.audio_service_.summaries[0];
 assert(summary.interaction==7 && summary.received==1 && summary.enqueued==1);
 assert(summary.cleared_decode==1 && summary.pending==0);
 // 已经通过外层校验但被取消抢占的 JSON，不能在关轮后新建统计轮。
 assert(app.CapturePreemptedStart()==0);
 app.audio_service_.DiagnoseConversationCancel("check_no_leak");
 assert(app.audio_service_.summaries.size()==1);
}
'''.replace('CALLBACK', callback).replace('CAPTURE_START', capture_start).replace(
            'CANCEL', method('main/application_home.cc', 'void Application::HomeCancelInteraction()'))
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / 'test.cc').write_text(fixture)
            compiled = subprocess.run(compiler_command() + ['-std=c++17', '-pthread', '-I', str(ROOT),
                                      str(path / 'test.cc'), '-o', str(path / 'test')],
                                      capture_output=True, text=True, timeout=45)
            self.assertEqual(compiled.returncode, 0, compiled.stderr)
            run = subprocess.run([str(path / 'test')], capture_output=True, text=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stderr)

    def test_cancel_between_validation_and_enqueue_keeps_accepted_intent(self):
        source = (ROOT / 'main/application.cc').read_text()
        callback = definition(source, 'protocol_->OnIncomingAudio(')
        fixture = r'''
#include <atomic>
#include <cassert>
#include <functional>
#include <memory>
#include <mutex>
#define CONFIG_WAVESHARE_1_85C_HOME 1
#define CONFIG_HOME_LOCAL_LOGS 1
#define CONFIG_WAVESHARE_1_85C_HOME_NETWORK_ALERTS 0
struct AudioStreamPacket { uint64_t source_channel_token=0, log_interaction_id=0; };
struct Protocol {
 using ChannelToken=uint64_t;
 std::function<void(std::unique_ptr<AudioStreamPacket>, ChannelToken)> receive;
 template<class T> void OnIncomingAudio(T callback) { receive=callback; }
};
constexpr int kDeviceStateSpeaking=1;
struct Application {
 Protocol value; Protocol* protocol_=&value;
 std::mutex audio_receive_mutex_;
 std::atomic<uint32_t> protocol_callback_epoch_{5};
 std::atomic<uint64_t> conversation_intent_{7}, accepted_channel_intent_{7};
 struct Audio {
  std::unique_ptr<AudioStreamPacket> received;
  uint64_t diagnostic_interaction = 0;
  uint32_t DiagnoseConversationReceive(uint64_t token, uint64_t interaction, bool current, bool speaking) {
   assert(token == 23 && current && speaking);
   diagnostic_interaction = interaction;
   return 9;
  }
  void PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket> packet, bool wait, uint32_t round) {
   assert(!wait && round == 9);
   received=std::move(packet);
  }
 } audio_service_;
 int GetDeviceState() { return kDeviceStateSpeaking; }
 uint32_t ListeningPauseSequence() { return 0; }
 uint64_t ConversationIntentSequence() {return conversation_intent_.load();}
 bool IsConversationEventCurrent(uint64_t token, uint32_t) {
  assert(token==23);
  // Deterministic interleaving: cancel increments its atomic before waiting
  // for audio_receive_mutex_. The old accepted channel is still locked here.
  conversation_intent_.fetch_add(1);
  return true;
 }
 void Install() {
  const uint32_t callback_epoch=5;
CALLBACK);
 }
};
int main() {
 Application app; app.Install();
 app.value.receive(std::make_unique<AudioStreamPacket>(), 23);
 assert(app.conversation_intent_==8);
 assert(app.audio_service_.diagnostic_interaction==7);
 assert(app.audio_service_.received);
 assert(app.audio_service_.received->source_channel_token==23);
 assert(app.audio_service_.received->log_interaction_id==7);
}
'''.replace('CALLBACK', callback)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / 'test.cc').write_text(fixture)
            compiled = subprocess.run(compiler_command() + ['-std=c++17', str(path / 'test.cc'),
                                      '-o', str(path / 'test')], capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stderr)
            run = subprocess.run([str(path / 'test')], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)
