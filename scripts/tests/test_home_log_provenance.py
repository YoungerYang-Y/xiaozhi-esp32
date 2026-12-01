"""Keep accepted audio provenance when cancellation advances the global intent."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_checked_settings import compiler_command
from test_startup_wake_word_hint import definition

ROOT = Path(__file__).resolve().parents[2]


class HomeLogProvenanceTest(unittest.TestCase):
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
  void PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket> packet) {received=std::move(packet);}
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
