"""Exercise protocol-entry counters and timestamps with the real UDP/WS paths."""

import unittest

import test_protocol_health as health


LOG_STUB = r'''
#pragma once
#include <string>
#include <string_view>
#include <vector>
struct HomeLocalLog {
 struct Event { std::string type, source, text; uint64_t interaction; };
 std::vector<Event> events;
 static HomeLocalLog& GetInstance() { static HomeLocalLog log; return log; }
 bool Record(const char* type, const char* source, uint64_t interaction, std::string_view text) {
  events.push_back({type,source,std::string(text),interaction}); return true;
 }
};
'''

PRELUDE = r'''
#include <cassert>
#include <algorithm>
#include <arpa/inet.h>
#include "main/protocols/mqtt_protocol.h"
#include "main/protocols/websocket_protocol.h"
#include "board.h"
#include "settings.h"
#include "home_local_log.h"
long long value(const std::string& text, const std::string& key) {
 const auto pos=text.find(key+"="); assert(pos!=std::string::npos);
 return std::stoll(text.substr(pos+key.size()+1));
}
std::string log_for(uint64_t channel, const char* why) {
 const auto& logs=HomeLocalLog::GetInstance().events;
 for (auto it=logs.rbegin(); it!=logs.rend(); ++it) {
  assert(it->type=="protocol_audio" && it->interaction==0 && it->text.size()<512);
  if (value(it->text,"ch")==static_cast<long long>(channel) &&
      it->text.find(std::string("why=")+why+" ")!=std::string::npos) return it->text;
 }
 assert(false); return {};
}
std::unique_ptr<AudioStreamPacket> audio() {
 auto p=std::make_unique<AudioStreamPacket>(); p->payload={1,2,3}; return p;
}
std::string udp_audio(uint32_t sequence) {
 std::string bytes(19,'\0'); bytes[0]=1; bytes[3]=3;
 const uint32_t net=htonl(sequence); memcpy(bytes.data()+12,&net,4); return bytes;
}
void tts(Mqtt* mqtt, const char* state, const char* session="current") {
 mqtt->message("test",std::string("{\"type\":\"tts\",\"state\":\"")+state+
               "\",\"session_id\":\""+session+"\"}");
}
'''


class ProtocolAudioDiagnosticsTests(unittest.TestCase):
    def run_protocol(self, checks, enabled=True, idf_config=False):
        stubs = {**health.TRANSPORT_STUBS, "home_local_log.h": LOG_STUB}
        stubs["settings.h"] = stubs["settings.h"].replace(
            "struct Settings {", "inline int test_ws_version=1;\nstruct Settings {").replace(
            "int GetInt(const char*, int fallback=1) { return fallback; }",
            'int GetInt(const char* key, int fallback=1) { '
            'return std::string(key)=="version" ? test_ws_version : fallback; }')
        flags = ["-lcrypto", "-DCONFIG_WAVESHARE_1_85C_HOME=1"]
        if idf_config:
            stubs["sdkconfig.h"] = "#pragma once\n#define CONFIG_HOME_LOCAL_LOGS 1\n"
            flags.append("-DESP_PLATFORM")
        else:
            flags.append(f"-DCONFIG_HOME_LOCAL_LOGS={int(enabled)}")
        health.ProtocolHealthTest().compile_and_run(
            PRELUDE + checks,
            ["protocol.cc", "mqtt_protocol.cc", "websocket_protocol.cc"], stubs, flags)

    def test_udp_counts_before_validation_separates_probe_and_retains_old_channel(self):
        self.run_protocol(r'''
int main() {
 clock_us=1000000;
 auto& net=Board::GetInstance().network;
 MqttProtocol p;
 int delivered=0;
 p.OnIncomingAudio([&](auto packet, auto) {assert(packet->payload.size()==3); ++delivered;});
 p.OnIncomingJson([](auto,auto) {});
 assert(p.Start() && p.OpenAudioChannel()); const auto first=p.channel_token();
 auto old_receiver=net.udp->message;
 net.udp->message(""); net.udp->message(std::string(16,'\0'));
 auto bad=udp_audio(1); bad[3]=2; net.udp->message(bad);
 net.udp->message(udp_audio(1)); net.udp->message(udp_audio(1));
 crypto_ok=false; net.udp->message(udp_audio(2)); crypto_ok=true;
 net.udp->message(udp_audio(3));
 std::string probe(32,'\0'); probe[0]=3; net.udp->message(probe);
 tts(net.mqtt,"start","old-session");
 assert(delivered==2 && HomeLocalLog::GetInstance().events.size()==1); // 仅首次 raw，不逐包日志。
 clock_us=1010000; udp_send_ok=false; assert(!p.SendAudio(audio())); udp_send_ok=true;
 clock_us=1020000; assert(p.SendAudio(audio()));
 clock_us=1030000; p.SendWakeWordDetected("fixture");
 clock_us=1040000; tts(net.mqtt,"start");
 clock_us=1050000; tts(net.mqtt,"stop");
 auto summary=log_for(first,"tts_stop");
 assert(value(summary,"r")==1 && value(summary,"raw")==7 && value(summary,"ok")==2);
 assert(value(summary,"fmt")==3 && value(summary,"seq")==1 && value(summary,"gap")==1);
 assert(value(summary,"crypt")==1 && value(summary,"old")==0);
 assert(value(summary,"probe")==1 && value(summary,"ctl_old")==1);
 assert(value(summary,"up")==1 && value(summary,"upfail")==1);
 assert(value(summary,"base")==1000 && value(summary,"up0")==20);
 assert(value(summary,"det0")==30 && value(summary,"det1")==30 && value(summary,"detok")==1);
 assert(value(summary,"tts0")==40 && value(summary,"start")==40 && value(summary,"stop")==50);
 clock_us=1060000; tts(net.mqtt,"start"); clock_us=1070000; tts(net.mqtt,"stop");
 summary=log_for(first,"tts_stop");
 assert(value(summary,"r")==2 && value(summary,"tts0")==40 && value(summary,"start")==60);
 p.CloseAudioChannel(false); assert(p.OpenAudioChannel()); const auto second=p.channel_token();
 old_receiver(udp_audio(4)); old_receiver(probe); old_receiver={};
 summary=log_for(first,"retired");
 assert(value(summary,"raw")==8 && value(summary,"old")==1);
 assert(value(summary,"probe")==2 && value(summary,"probe_old")==1);
 net.udp->message(udp_audio(1)); tts(net.mqtt,"start"); tts(net.mqtt,"stop");
 summary=log_for(second,"tts_stop");
 assert(value(summary,"r")==1 && value(summary,"raw")==1 && value(summary,"ok")==1);
 assert(value(summary,"old")==0 && value(summary,"up")==0 && value(summary,"up0")==-1);
}
''')

    def test_first_raw_after_stop_is_logged_without_next_round_or_channel_close(self):
        self.run_protocol(r'''
int main() {
 auto& net=Board::GetInstance().network;
 MqttProtocol p; p.OnIncomingAudio([](auto,auto) {}); p.OnIncomingJson([](auto,auto) {});
 assert(p.Start() && p.OpenAudioChannel()); const auto channel=p.channel_token();
 clock_us=1000; tts(net.mqtt,"start"); clock_us=2000; tts(net.mqtt,"stop");
 auto summary=log_for(channel,"tts_stop"); assert(value(summary,"raw")==0);
 clock_us=3000; net.udp->message(udp_audio(1));
 // 不关闭通道、不产生下一轮，首次迟到 raw 的事实已提交日志。
 summary=log_for(channel,"raw_first");
 assert(value(summary,"raw")==1 && value(summary,"rx0")==3 && value(summary,"stop")==2);
 assert(value(summary,"r")==1);
 const auto count=HomeLocalLog::GetInstance().events.size();
 net.udp->message(udp_audio(2)); assert(HomeLocalLog::GetInstance().events.size()==count);
}
''', idf_config=True)

    def test_successful_uplink_return_after_reopen_stays_on_original_channel(self):
        self.run_protocol(r'''
int main() {
 auto& net=Board::GetInstance().network;
 MqttProtocol p; p.OnIncomingJson([](auto,auto) {});
 assert(p.Start() && p.OpenAudioChannel()); const auto old=p.channel_token();
 net.udp->on_send=[&](const auto&) {p.CloseAudioChannel(false); assert(p.OpenAudioChannel());};
 clock_us=2000; assert(p.SendAudio(audio()));
 auto summary=log_for(old,"up_first"); assert(value(summary,"up")==1);
 tts(net.mqtt,"start"); tts(net.mqtt,"stop");
 summary=log_for(p.channel_token(),"tts_stop");
 assert(value(summary,"up")==0 && value(summary,"up0")==-1);
}
''')

    def test_websocket_versions_count_format_delivery_missing_consumer_and_old_callbacks(self):
        self.run_protocol(r'''
int main() {
 auto& net=Board::GetInstance().network;
 for (int version : {1,2,3}) {
  test_ws_version=version; WebsocketProtocol p;
  int delivered=0; p.OnIncomingAudio([&](auto,auto) {++delivered;});
  p.OnIncomingJson([](auto,auto) {});
  assert(p.OpenAudioChannel()); const auto channel=p.channel_token();
  auto old_receiver=net.ws->data;
  std::string packet="abc";
  if (version>1) {
   const auto size=version==2 ? sizeof(BinaryProtocol2) : sizeof(BinaryProtocol3);
   packet=std::string(size+3,'\0');
   if (version==2) {const auto n=htonl(3); memcpy(packet.data()+12,&n,4);}
   else {const auto n=htons(3); memcpy(packet.data()+2,&n,2);}
   net.ws->Deliver("x",true);
   auto bad=packet;
   if (version==2) {const auto n=htonl(30); memcpy(bad.data()+12,&n,4);}
   else {const auto n=htons(30); memcpy(bad.data()+2,&n,2);}
   net.ws->Deliver(bad,true);
  }
  net.ws->Deliver(packet,true); assert(delivered==1);
  p.OnIncomingAudio({}); net.ws->Deliver(packet,true); assert(delivered==1);
  ws_send_ok=false; assert(!p.SendAudio(audio())); ws_send_ok=true;
  assert(p.SendAudio(audio())); p.SendWakeWordDetected("fixture");
  net.ws->Deliver(R"({"type":"tts","state":"start"})");
  net.ws->Deliver(R"({"type":"tts","state":"stop"})");
  auto summary=log_for(channel,"tts_stop");
  assert(value(summary,"raw")== (version==1 ? 2 : 4));
  assert(value(summary,"fmt")== (version==1 ? 0 : 2));
  assert(value(summary,"ok")==1 && value(summary,"cb")==1);
  assert(value(summary,"up")==1 && value(summary,"upfail")==1);
  assert(value(summary,"probe")==0 && value(summary,"crypt")==0 && value(summary,"seq")==0);
  p.CloseAudioChannel(false); old_receiver(packet.data(),packet.size(),true); old_receiver={};
  summary=log_for(channel,"retired"); assert(value(summary,"old")==1);
 }
}
''')

    def test_disabled_logging_keeps_original_transport_paths(self):
        self.run_protocol(r'''
int main() {
 auto& net=Board::GetInstance().network;
 MqttProtocol p; int delivered=0;
 p.OnIncomingAudio([&](auto,auto) {++delivered;}); p.OnIncomingJson([](auto,auto) {});
 assert(p.Start() && p.OpenAudioChannel()); net.udp->message(udp_audio(1));
 assert(delivered==1 && p.SendAudio(audio())); p.SendWakeWordDetected("fixture");
 tts(net.mqtt,"start"); tts(net.mqtt,"stop"); p.CloseAudioChannel(false);
 assert(HomeLocalLog::GetInstance().events.empty());
}
''', enabled=False)


if __name__ == "__main__":
    unittest.main()
