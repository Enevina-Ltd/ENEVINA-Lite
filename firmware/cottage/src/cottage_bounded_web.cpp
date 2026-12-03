#ifndef COTTAGE_BENCH_MODE
#include "cottage_bounded_web.hpp"
#include <Arduino.h>
#include <cerrno>
#include <cstring>
#include <lwip/sockets.h>
#include <esp_heap_caps.h>
#include <memory>
#include <new>
#include <utility>

using namespace enevina::cottage;

namespace {
bool copy_text(String& out,std::string_view view) {
    out="";
    return view.empty() || (out.reserve(view.size()) && out.concat(view.data(),view.size()));
}
bool decode_text(String& out,std::string_view view) {
    out="";
    return out.reserve(view.size()) && decode_http_form(view,[&](char c){return out.concat(c);});
}
// Credential-containing request data is scrubbed in either pending or
// dispatched ownership before the external buffer is released.
void release_request_buffer(char*& buffer,HttpIngress& ingress) {
    if(buffer) {
        volatile char* bytes=buffer;
        for(size_t i=0;i<ingress.used();++i)bytes[i]=0;
        heap_caps_free(buffer);buffer=nullptr;
    }
    ingress.reset();
}
bool retryable_socket_error(){return errno==EAGAIN||errno==EWOULDBLOCK||errno==EINTR;}
}
void CottageWebServer::finishRequest() {
    discardCapture();
    _currentClient.stop();
    _currentStatus=HC_NONE;
    _currentHandler=nullptr;
    _currentUri="";
    _hostHeader="";
    _responseHeaders="";
    _clientContentLength=0;
    _chunked=false;
    delete[] _currentArgs;_currentArgs=nullptr;_currentArgCount=0;
    for(int i=0;i<_headerKeysCount;++i)_currentHeaders[i].value="";
    release_request_buffer(request_buffer_,ingress_);
}
void CottageWebServer::closePending(Pending& p) {
    p.client.stop();
    release_request_buffer(p.buffer,p.ingress);
    p.started=0;
}
void CottageWebServer::finishAllRequests() {
    finishRequest();
    closeAsset(false);
    for(auto& response:api_responses_)closeDeferred(response,false);
    for(auto& p:pending_)closePending(p);
}
void CottageWebServer::close() {
    finishAllRequests();
    WebServer::close();
}
void CottageWebServer::rejectPending(Pending& p,const char* response) {
    ++request_rejects_;
    const int fd=p.client.fd();
    if(fd>=0 && response)::send(fd,response,std::strlen(response),MSG_DONTWAIT);
    closePending(p);
}
void CottageWebServer::rejectRequest(const char* response) {
    ++request_rejects_;
    const int fd=_currentClient.fd();
    // A malformed or slow client must never get another waiting loop.
    // The short rejection is best effort; closing is authoritative.
    if(fd>=0 && response)::send(fd,response,std::strlen(response),MSG_DONTWAIT);
    finishRequest();
}
bool CottageWebServer::prepareRequest() {
    const auto& head=ingress_.head();
    const auto body=ingress_.body(request_buffer_);
    size_t count=0;
    const auto count_field=[&](std::string_view,std::string_view){return ++count<=web_argument_limit;};
    if(!each_http_field(head.query,count_field))return false;
    if(head.body==HttpBody::Form && !each_http_field(body,count_field))return false;
    if(head.body==HttpBody::Plain && ++count>web_argument_limit)return false;
    auto args=std::unique_ptr<RequestArgument[]>(new(std::nothrow) RequestArgument[count+1]);
    if(!args)return false;
    size_t used=0;
    const auto add=[&](std::string_view key,std::string_view value) {
        auto& arg=args[used];
        if(!decode_text(arg.key,key)||!decode_text(arg.value,value)||!arg.key.length())return false;
        // Reject duplicate decoded keys across query and form instead of
        // silently choosing one of two conflicting settings/token values.
        for(size_t i=0;i<used;++i)if(args[i].key==arg.key)return false;
        ++used;return true;
    };
    if(!each_http_field(head.query,add))return false;
    if(head.body==HttpBody::Form && !each_http_field(body,add))return false;
    if(head.body==HttpBody::Plain) {
        for(size_t i=0;i<used;++i)if(args[i].key=="plain")return false;
        if(body.find('\0')!=std::string_view::npos ||
           !copy_text(args[used].key,"plain")||!copy_text(args[used].value,body))return false;
        ++used;
    }
    if(!copy_text(_currentUri,head.path)||!copy_text(_hostHeader,head.host))return false;
    // Retain the framework's collected-header semantics without invoking
    // its blocking request parser or unchecked argument allocator.
    auto headers=head.headers;
    while(!headers.empty()) {
        const auto end=headers.find("\r\n");
        std::string_view key,value;
        if(!split_header(headers.substr(0,end),key,value))return false;
        headers.remove_prefix(end+2);
        for(int i=0;i<_headerKeysCount;++i) {
            if(iequal(key,{_currentHeaders[i].key.c_str(),_currentHeaders[i].key.length()}) &&
               !copy_text(_currentHeaders[i].value,value))return false;
        }
    }
    delete[] _currentArgs;
    _currentArgs=args.release();_currentArgCount=used;
    _currentMethod=head.verb==HttpVerb::Get?HTTP_GET:HTTP_POST;
    _currentVersion=head.minor;
    _clientContentLength=head.length;
    _contentLength=CONTENT_LENGTH_NOT_SET;
    _currentHandler=nullptr;
    for(auto* handler=_firstHandler;handler;handler=handler->next()) {
        if(handler->canHandle(_currentMethod,_currentUri)){_currentHandler=handler;break;}
    }
    return true;
}
bool CottageWebServer::pollPending(Pending& p) {
    const int fd=p.client.fd();
    if(fd<0)return false;
    if(request_expired(millis(),p.started)) {
        ++request_timeouts_;
        if(p.ingress.used())++partial_timeouts_;else ++idle_timeouts_;
        rejectPending(p,nullptr);return false;
    }
    if(!p.buffer) {
        // Browser preconnects are not requests. Do not reserve a 16 KiB
        // ingress buffer until a byte is actually waiting on this socket.
        char byte=0;
        const int ready=::recv(fd,&byte,1,MSG_PEEK|MSG_DONTWAIT);
        if(ready<=0) {
            if(ready<0 && retryable_socket_error())return false;
            ++idle_closes_;rejectPending(p,nullptr);return false;
        }
        p.buffer=static_cast<char*>(heap_caps_malloc(web_request_capacity,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
        if(!p.buffer) {
            ++resource_rejects_;
            rejectPending(p,"HTTP/1.1 503 Service Unavailable\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
            return false;
        }
    }
    const auto count=std::min(p.ingress.room(),web_receive_block);
    if(!count){++invalid_requests_;rejectPending(p,nullptr);return false;}
    // At most one nonblocking receive per pending socket per loop.
    const int n=::recv(fd,p.buffer+p.ingress.used(),count,MSG_DONTWAIT);
    if(n<=0) {
        if(n<0 && retryable_socket_error())return false;
        if(p.ingress.used())++partial_closes_;else ++idle_closes_;
        rejectPending(p,nullptr);return false;
    }
    const auto state=p.ingress.received(p.buffer,size_t(n));
    if(state==HttpInput::Pending)return false;
    if(state!=HttpInput::Complete) {
        ++invalid_requests_;
        rejectPending(p,state==HttpInput::TooLarge?
            "HTTP/1.1 413 Payload Too Large\r\nConnection: close\r\nContent-Length: 0\r\n\r\n":
            "HTTP/1.1 400 Bad Request\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
        return false;
    }
    if(request_expired(millis(),p.started)) {
        ++request_timeouts_;++partial_timeouts_;rejectPending(p,nullptr);return false;
    }
    // Move buffer ownership, including its views, to the unchanged SDK
    // dispatch context. The pinned WiFiClient shares the socket handle
    // on assignment; clearing the pending copy does not close our copy.
    _currentClient=std::move(p.client);
    p.client.stop();
    request_buffer_=p.buffer;p.buffer=nullptr;
    ingress_=p.ingress;p.ingress.reset();p.started=0;
    _currentStatus=HC_WAIT_READ;
    if(!prepareRequest()) {
        ++invalid_requests_;
        rejectRequest("HTTP/1.1 400 Bad Request\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
        return true;
    }
    start_ms_=millis();aborted_=false;
    ++completed_requests_;
    // A read-only API route must not hold the control loop while TCP is
    // backpressured. Capture its entire already-authorized HTTP response
    // (including the explicit chunk framing), then transfer ownership.
    const auto path=ingress_.head().path;
    if(_currentMethod==HTTP_GET && path.size()>=5 && path.substr(0,5)=="/api/") {
        capture_slot_=freeApiSlot();
        if(!capture_slot_) {
            ++resource_rejects_;
            send(503,"application/json","{\"error\":\"RESPONSE_BUSY\"}");
            finishRequest();return true;
        }
    }
    _handleRequest();
    if(capture_slot_)finishCapture();
    finishRequest();
    return true;
}
namespace {
// API snapshots may contain private settings or authorization metadata.
void wipe_response(uint8_t* bytes,size_t size) {
    volatile uint8_t* p=bytes;
    for(size_t i=0;i<size;++i)p[i]=0;
}
}
size_t CottageWebServer::deferredApiCount()const {
    size_t count=0;
    for(const auto& r:api_responses_)if(r.data)++count;
    return count;
}
CottageWebServer::DeferredAsset* CottageWebServer::freeApiSlot() {
    for(auto& r:api_responses_)if(!r.data)return &r;
    return nullptr;
}
void CottageWebServer::discardCapture() {
    if(capture_data_) {
        wipe_response(capture_data_,capture_size_);
        heap_caps_free(capture_data_);
    }
    capture_data_=nullptr;capture_size_=capture_capacity_=0;capture_slot_=nullptr;
}
size_t CottageWebServer::appendCapture(const char* data,size_t size) {
    if(!size || aborted_)return 0;
    if(!data || size>web_api_response_limit-capture_size_) {
        abortResponse();return 0;
    }
    const size_t need=capture_size_+size;
    if(need>capture_capacity_) {
        size_t capacity=capture_capacity_?capture_capacity_:web_api_response_initial;
        while(capacity<need)capacity=std::min(web_api_response_limit,capacity*2);
        auto* buffer=static_cast<uint8_t*>(heap_caps_malloc(capacity,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
        if(!buffer){abortResponse();return 0;}
        if(capture_data_) {
            std::memcpy(buffer,capture_data_,capture_size_);
            wipe_response(capture_data_,capture_size_);
            heap_caps_free(capture_data_);
        }
        capture_data_=buffer;capture_capacity_=capacity;
    }
    std::memcpy(capture_data_+capture_size_,data,size);
    capture_size_=need;
    return size;
}
void CottageWebServer::finishCapture() {
    if(aborted_ || _chunked || !capture_size_ || _currentClient.fd()<0) {
        // No partial 200 was transmitted. Send an explicit bounded error
        // instead, with neither stale Content-Length nor Transfer-Encoding.
        discardCapture();_chunked=false;_responseHeaders="";
        _contentLength=CONTENT_LENGTH_NOT_SET;aborted_=false;
        ++resource_rejects_;
        send(503,"application/json","{\"error\":\"RESPONSE_UNAVAILABLE\"}");
        return;
    }
    auto& r=*capture_slot_;
    r.client=std::move(_currentClient);_currentClient.stop();
    r.data=r.owned=capture_data_;r.size=capture_size_;r.sent=0;r.scrub=true;
    r.started=r.last_progress=millis();
    capture_data_=nullptr;capture_size_=capture_capacity_=0;capture_slot_=nullptr;
    // Short replies typically complete this turn; congested replies
    // remain in their bounded slot while subsequent requests run.
    pollDeferred(r);
}
void CottageWebServer::closeDeferred(DeferredAsset& r,bool aborted) {
    if(aborted && r.data)++aborts_;
    r.client.stop();
    if(r.owned) {
        if(r.scrub)wipe_response(r.owned,r.size);
        heap_caps_free(r.owned);
    }
    r.data=nullptr;r.owned=nullptr;r.size=r.sent=0;r.scrub=false;
}
void CottageWebServer::closeAsset(bool aborted) {closeDeferred(asset_,aborted);}
bool CottageWebServer::deferAsset(const char* type,const uint8_t* data,size_t size,uint8_t* owned) {
    if(assetBusy() || !data || !size || size>1024u*1024u) {
        if(owned)heap_caps_free(owned);
        // A caller may already have supplied Content-Encoding. Never
        // label an uncompressed error as a gzip asset.
        _responseHeaders="";
        send(503,"text/plain","Dashboard temporarily busy");return false;
    }
    setContentLength(size);
    send(200,type,""); // headers only; fixed length, no SDK chunk finalizer
    if(aborted_ || _currentClient.fd()<0) {
        if(owned)heap_caps_free(owned);
        return false;
    }
    asset_.client=std::move(_currentClient);
    _currentClient.stop();
    asset_.data=data;asset_.owned=owned;asset_.size=size;asset_.sent=0;
    asset_.started=asset_.last_progress=millis();
    return true;
}
void CottageWebServer::pollDeferred(DeferredAsset& r) {
    if(!r.data)return;
    if(web_asset_expired(millis(),r.started,r.last_progress) ||
       r.client.fd()<0){closeDeferred(r,true);return;}
    // Each admitted response has a fixed nonblocking write quota.
    for(unsigned i=0;i<web_asset_writes_per_poll;++i) {
        const size_t count=std::min(r.size-r.sent,web_write_block);
        const int n=::send(r.client.fd(),r.data+r.sent,count,MSG_DONTWAIT);
        if(n<=0) {
            if(n<0 && !retryable_socket_error())closeDeferred(r,true);
            return;
        }
        if(size_t(n)>count){closeDeferred(r,true);return;}
        r.sent+=size_t(n);r.last_progress=millis();
        if(r.sent==r.size){closeDeferred(r,false);return;}
    }
}
void CottageWebServer::pollAsset() {pollDeferred(asset_);}
void CottageWebServer::handleClient() {
    pollAsset();
    for(auto& r:api_responses_)pollDeferred(r);
    // First give both established connections a nonblocking turn.
    // A ready request is dispatched even when the other socket is idle.
    for(size_t offset=0;offset<pending_.size();++offset) {
        const size_t i=(next_slot_+offset)%pending_.size();
        if(pollPending(pending_[i])) {
            next_slot_=(i+1)%pending_.size();
            return; // one route dispatch per Arduino loop iteration
        }
    }
    Pending* free_slot=nullptr;
    Pending* oldest_idle=nullptr;
    const uint32_t now=millis();
    for(auto& p:pending_) {
        if(p.client.fd()<0){free_slot=&p;break;}
        if(!p.ingress.used() && (!oldest_idle ||
            uint32_t(now-p.started)>uint32_t(now-oldest_idle->started)))oldest_idle=&p;
    }
    // If both slots are occupied, a speculative empty connection can
    // yield to a queued client. A partially received request never is
    // evicted. WiFiServer::hasClient caches one accepted socket.
    if(!free_slot && oldest_idle && _server.hasClient()) {
        ++idle_evictions_;rejectPending(*oldest_idle,nullptr);free_slot=oldest_idle;
    }
    if(free_slot) {
        free_slot->client=_server.available();
        if(free_slot->client.fd()>=0) {
            free_slot->started=millis();
            if(pollPending(*free_slot)) {
                next_slot_=(size_t(free_slot-pending_.data())+1)%pending_.size();
                return;
            }
        }
    }
    if(_nullDelay)delay(1);
}
void CottageWebServer::abortResponse() {
    if(capture_slot_) {aborted_=true;_chunked=false;return;}
    if(!aborted_)++aborts_;
    aborted_=true;
    // Prevent the SDK finalizer from attempting an unbounded chunk footer.
    _chunked=false;
    _currentClient.stop();
}
size_t CottageWebServer::writeBounded(const char* data,size_t size) {
    if(!size || aborted_)return 0;
    const int socket_fd=_currentClient.fd();
    if(socket_fd<0){abortResponse();return 0;}
    const uint32_t begun=millis();
    const auto sent=bounded_http_write(data,size,start_ms_,web_response_budget_ms,
        [](){return millis();},
        [socket_fd](const char* bytes,size_t count)->int {
            const int n=::send(socket_fd,bytes,count,MSG_DONTWAIT);
            if(n>=0)return n;
            return errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR?0:-1;
        },
        [](){delay(5);});
    longest_write_ms_=std::max(longest_write_ms_,uint32_t(millis()-begun));
    if(sent!=size)abortResponse();
    return sent;
}
size_t CottageWebServer::_currentClientWrite(const char* data,size_t size) {
    return capture_slot_?appendCapture(data,size):writeBounded(data,size);
}
size_t CottageWebServer::_currentClientWrite_P(PGM_P data,size_t size) {
    // ESP32 PROGMEM is memory mapped, exactly as WiFiClient::write_P.
    return _currentClientWrite(data,size);
}
bool CottageWebServer::streamContent(const char* data) {
    return data && streamContent(data,std::strlen(data));
}
bool CottageWebServer::streamContent(const char* data,size_t size) {
    if(aborted_ || !data)return false;
    if(!_chunked)return _currentClientWrite(data,size)==size;
    const bool ok=bounded_http_chunk(data,size,[this](const char* bytes,size_t count){
        return _currentClientWrite(bytes,count);
    });
    if(!ok)abortResponse();
    else if(!size)_chunked=false;
    return ok;
}
#endif
