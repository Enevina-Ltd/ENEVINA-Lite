#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#include "cottage/site_settings.hpp"
#include "cottage/telemetry.hpp"

namespace enevina::cottage {

// The adapter owns the version and validation of its connection data.
// This record binds those bytes to the selected adapter and physical unit.
struct PumpEnrollment {
    static constexpr size_t capacity=256;
    uint64_t identity=0;
    uint32_t epoch=0;
    uint16_t size=0;
    std::array<uint8_t,capacity> connection{};

    bool assign(uint64_t unit,const void* bytes,size_t length) {
        if(!unit || length>capacity || (length && !bytes))return false;
        identity=unit;
        size=static_cast<uint16_t>(length);
        connection.fill(0);
        if(length)std::memcpy(connection.data(),bytes,length);
        return true;
    }
};

inline uint64_t pump_unit_identity(const void* bytes,size_t size) {
    uint64_t hash=14695981039346656037ull;
    const auto* value=static_cast<const uint8_t*>(bytes);
    for(size_t i=0;i<size;++i) {
        hash^=value[i];
        hash*=1099511628211ull;
    }
    return hash?hash:1;
}

inline bool uses_verified_lan_enrollment(std::string_view adapter) {
    return adapter=="midea_lan" || adapter=="gree_ewpe_lan" ||
        adapter=="daikin_local_api" || adapter=="daikin_dsiot" ||
        adapter=="mhi_wf_rac_lan" || adapter=="echonet_lite_lan" ||
        adapter=="mitsubishi_cn105_esphome";
}

inline bool clear_pump_meter_confirmation(SiteSettings& settings) {
    if(settings.shelly_scope!=ShellyScope::HeatPump)return false;
    settings.shelly_scope=ShellyScope::Unknown;
    return true;
}

inline bool apply_verified_pump_enrollment(SiteSettings& settings,PumpEnrollment& enrollment,
        RoomTemperatureConfig& room,bool& room_configured,const char* adapter,uint64_t identity,
        const void* connection,size_t size,bool same_legacy_unit,const char* bridge_url,
        bool& endpoint_changed) {
    if(!uses_verified_lan_enrollment(adapter) || !identity || size>PumpEnrollment::capacity ||
       (size && !connection))return false;
    const bool replaced=std::strcmp(adapter,settings.pump_adapter) ||
        (enrollment.identity?enrollment.identity!=identity:!same_legacy_unit);
    const char* url=bridge_url?bridge_url:"";
    endpoint_changed=replaced || std::strcmp(settings.cn105_url,url) ||
        enrollment.size!=size || (size && std::memcmp(enrollment.connection.data(),connection,size));
    if(apply_site_setting(settings,"cn105_url",url)!=SettingError::Ok ||
       !enrollment.assign(identity,connection,size))return false;
    std::strncpy(settings.pump_adapter,adapter,sizeof(settings.pump_adapter)-1);
    if(replaced) {
        if(++enrollment.epoch==0)++enrollment.epoch;
        room={};
        room_configured=false;
        clear_pump_meter_confirmation(settings);
    }
    return true;
}

} // namespace enevina::cottage
