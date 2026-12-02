#pragma once
// Persistent local user intent for one pump. No new user login or password.
// On reboot, restore the previously enabled state only for the same exact
// configured CN105 endpoint and adapter. Runtime input/freshness gates remain
// authoritative for every physical command.
#include <cstdint>
#include <cstddef>
#include <cstring>
#include "cottage/site_settings.hpp"

namespace enevina::cottage {
struct StoredControlIntent {
    uint32_t magic=0x45434931; // ECI1
    uint16_t version=2;
    uint16_t size=sizeof(StoredControlIntent);
    uint8_t enabled=0;
    char endpoint[128]{};
    char adapter[40]{};
    uint8_t image_sha256[32]{};
    // Uses an existing tail-padding byte. v2 ignores it; v3 requires a
    // specific explicit permission marker, so legacy padding cannot opt in.
    uint8_t native_fallback_marker=0;
};

static_assert(offsetof(StoredControlIntent,native_fallback_marker)==209 && sizeof(StoredControlIntent)==212,"retain intent layout");

// v4 binds the same record layout to the durable pump epoch. A delayed
// re-arm for the old endpoint cannot restore after a completed switch that
// reused its URL. Keep the existing image binding and record size.
inline uint8_t control_intent_image_byte(const uint8_t image[32],size_t index,uint32_t epoch) {
    return image[index] ^ (index<4?static_cast<uint8_t>(epoch>>(index*8)):0);
}

inline StoredControlIntent control_intent_for(
        const SiteSettings& settings, bool enabled,
        const uint8_t firmware_image_sha256[32],bool native_fallback=false,uint32_t pump_epoch=0) {
    StoredControlIntent out{};
    out.enabled=enabled ? 1 : 0;
    if(enabled && native_fallback) {
        out.version=3;out.native_fallback_marker=0xA6;
    }
    if(pump_epoch)out.version=4;
    std::memcpy(out.endpoint,settings.cn105_url,sizeof(out.endpoint));
    std::memcpy(out.adapter,settings.pump_adapter,sizeof(out.adapter));
    if(firmware_image_sha256)
        for(size_t i=0;i<sizeof(out.image_sha256);++i)
            out.image_sha256[i]=control_intent_image_byte(firmware_image_sha256,i,pump_epoch);
    return out;
}
inline bool control_intent_restorable(
        const StoredControlIntent& saved,const SiteSettings& now,
        const uint8_t running_image_sha256[32],uint32_t pump_epoch=0) {
    const bool native=saved.native_fallback_marker==0xA6 &&
        std::strcmp(now.pump_adapter,"mitsubishi_cn105_esphome")==0;
    const bool version=pump_epoch?saved.version==4 && (!saved.native_fallback_marker || native):
        saved.version==2 || (saved.version==3 && native);
    if(!version || !running_image_sha256)return false;
    for(size_t i=0;i<sizeof(saved.image_sha256);++i)
        if(saved.image_sha256[i]!=control_intent_image_byte(running_image_sha256,i,pump_epoch))
            return false;
    return saved.magic==StoredControlIntent{}.magic &&
        saved.size==sizeof(StoredControlIntent) &&
        saved.enabled==1 &&
        std::memchr(saved.endpoint,0,sizeof(saved.endpoint))!=nullptr &&
        std::memchr(saved.adapter,0,sizeof(saved.adapter))!=nullptr &&
        std::strcmp(saved.endpoint,now.cn105_url)==0 &&
        std::strcmp(saved.adapter,now.pump_adapter)==0;
}
inline bool control_intent_native_fallback(const StoredControlIntent& saved,
        const SiteSettings& now,const uint8_t running_image_sha256[32],uint32_t pump_epoch=0) {
    return (saved.version==3 || saved.version==4) && saved.native_fallback_marker==0xA6 &&
        control_intent_restorable(saved,now,running_image_sha256,pump_epoch);
}
} // namespace enevina::cottage
