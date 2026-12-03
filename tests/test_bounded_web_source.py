"""Keep the actual ESP32 WebServer transport bounded, without new watchdogs."""
from pathlib import Path
import unittest
ROOT=Path(__file__).resolve().parents[1]
FW=ROOT/'firmware/cottage'
class BoundedWebSource(unittest.TestCase):
    def test_sdk_virtual_write_hooks(self):
        h=(FW/'include/cottage_bounded_web.hpp').read_text()
        c=(FW/'src/cottage_bounded_web.cpp').read_text()
        self.assertIn('_currentClientWrite(const char*,size_t) override',h)
        self.assertIn('_currentClientWrite_P(PGM_P,size_t) override',h)
        self.assertIn('start_ms_=millis();',c)
        self.assertNotIn('WebServer::handleClient();',c)
        self.assertIn('_handleRequest();',c)
        self.assertIn('::send(socket_fd,bytes,count,MSG_DONTWAIT)',c)
        self.assertIn('start_ms_,web_response_budget_ms',c)
        self.assertIn('if(sent!=size)abortResponse();',c)
        self.assertIn('_chunked=false;\n    _currentClient.stop();',c)
        self.assertNotIn('esp_task_wdt',c)
    def test_bounded_ingress(self):
        c=(FW/'src/cottage_bounded_web.cpp').read_text()
        self.assertIn('::recv(fd,p.buffer+p.ingress.used(),count,MSG_DONTWAIT)',c)
        self.assertIn('MSG_PEEK|MSG_DONTWAIT',c)
        self.assertIn('request_expired(millis(),p.started)',c)
        self.assertIn('MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT',c)
        self.assertIn('state!=HttpInput::Complete',c)
        self.assertIn('if(!prepareRequest())',c)
        self.assertIn('!free_slot && oldest_idle && _server.hasClient()',c)
        self.assertIn('if(!p.ingress.used()',c)
        self.assertNotIn('_parseRequest(',c)
        self.assertNotIn('_parseArguments(',c)
        self.assertIn('args[i].key==arg.key',c)
        self.assertIn('finishRequest();',c)
    def test_read_api_snapshots_do_not_block_socket_writes(self):
        c=(FW/'src/cottage_bounded_web.cpp').read_text()
        self.assertIn('_currentMethod==HTTP_GET && path.size()>=5',c)
        self.assertIn('capture_slot_?appendCapture(data,size):writeBounded(data,size)',c)
        self.assertIn('for(auto& r:api_responses_)pollDeferred(r)',c)
        self.assertIn('size>web_api_response_limit-capture_size_',c)
        self.assertIn('wipe_response(r.owned,r.size)',c)
        self.assertIn('if(capture_slot_)finishCapture();',c)
        self.assertIn('return _currentClientWrite(bytes,count);',c)
        self.assertNotIn('web_response_budget_ms',c.split('void CottageWebServer::pollDeferred',1)[1].split('void CottageWebServer::handleClient',1)[0])

    def test_binary_learning_replay_keeps_header_and_body_in_api_capture(self):
        history=(FW/'src/cottage_history.cpp').read_text()
        replay=history.split('void history_learning_trace_http(',1)[1].split('void history_http(',1)[0]
        self.assertNotIn('deferAsset(',replay)
        self.assertIn('web.setContentLength(bytes);',replay)
        header=replay.index('web.send(200,"application/octet-stream","");')
        body=replay.index('web.streamContent(reinterpret_cast<const char*>(out),bytes);')
        self.assertLess(header,body)
        self.assertGreater(replay.rindex('heap_caps_free(out);'),body)
        self.assertIn('web.send(ok?204:503',replay)

    def test_every_stream_uses_explicit_chunk_transport(self):
        for p in (FW/'src').glob('*.cpp'):
            self.assertNotIn('web.sendContent(',p.read_text(),p.name)
        for name in ('main','cottage_air_service','cottage_history'):
            s=(FW/'src'/f'{name}.cpp').read_text()
            self.assertIn('web.streamContent(',s)
            self.assertIn('web.streamContent("");',s)
        main=(FW/'src/main.cpp').read_text()
        self.assertIn('static CottageWebServer web(80);',main)
        self.assertIn('web_response_aborts',main)
        self.assertIn('web_longest_write_ms',main)
if __name__=='__main__':unittest.main()
