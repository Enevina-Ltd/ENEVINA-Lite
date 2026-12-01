#pragma once
#include <cstdint>

namespace enevina::cottage {
// A clean failed TCP read is not a state observation. A subsequent fresh
// response can bridge that miss only inside the existing 90-second LAN
// freshness bound, with the same endpoint, link, configuration and clocks.
// This class never supplies a live state or an authorization to write.
class MideaReadContinuity {
public:
    bool observe(int64_t utc,uint64_t ms,uint32_t link,uint32_t endpoint,uint32_t config) {
        const bool recovered=missed_ && within(utc,ms,link,endpoint,config);
        stamp_=utc;ms_=ms;link_=link;endpoint_=endpoint;config_=config;
        missed_=false;
        return recovered;
    }
    void missed_connection(int64_t utc,uint64_t ms,uint32_t link,uint32_t endpoint,uint32_t config) {
        if(within(utc,ms,link,endpoint,config))missed_=true;
        else invalidate();
    }
    void invalidate() {stamp_=0;missed_=false;}
private:
    bool within(int64_t utc,uint64_t ms,uint32_t link,uint32_t endpoint,uint32_t config) const {
        if(stamp_<=0 || utc<stamp_ || utc-stamp_>90 || ms<ms_ || ms-ms_>90000 ||
           link!=link_ || endpoint!=endpoint_ || config!=config_)return false;
        const int64_t difference=(utc-stamp_)*1000-static_cast<int64_t>(ms-ms_);
        return difference>=-5000 && difference<=5000;
    }
    int64_t stamp_=0;
    uint64_t ms_=0;
    uint32_t link_=0,endpoint_=0,config_=0;
    bool missed_=false;
};
}
