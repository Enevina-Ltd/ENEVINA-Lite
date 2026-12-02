#ifndef COTTAGE_BENCH_MODE
#include <Arduino.h>
#include <Preferences.h>
#include <nvs.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_heap_caps.h>
#include <new>
#include "cottage/site_rollback_policy.hpp"
#include "cottage/pump_enrollment.hpp"
#include "cottage_network_budget.hpp"
#include "cottage/nvs_cache_reclaim_policy.hpp"
#include <WebServer.h>
#include <cJSON.h>
#include <atomic>
#include <cmath>
#include <cstring>
#include <memory>
#include "cottage_config.hpp"
#include "cottage_site_settings.hpp"
#include "cottage_secure_ota.hpp"
#include "cottage_air_service.hpp"
#include "../../main/weather.hpp"
#include "cottage_wifi.hpp"
#include "pump/adapter_catalog.hpp"
#include "../../main/market.hpp"
#include "forecast/market_zones.hpp"
#include "cottage_geocode.hpp"
#include "cottage_shelly_discovery.hpp"

using enevina::cottage::SiteSettings;
using enevina::cottage::SettingError;
using enevina::cottage::RoomTemperatureConfig;
using enevina::cottage::RoomTemperatureSource;
namespace {
constexpr uint32_t kMagic=0x45535431; // "EST1"
constexpr uint16_t kVersion=5;  // v5 preserves predecessor v4 for OTA rollback
struct Stored {
    uint32_t magic=kMagic;
    uint16_t version=kVersion;
    uint16_t size=sizeof(SiteSettings);
    SiteSettings settings{};
    uint64_t rollback_v2_signature=0;
    uint64_t rollback_v3_signature=0;
    uint64_t rollback_v4_signature=0; // three predecessor fingerprints travel atomically with v5
};
// v3 blobs are read as versioned prefixes, so both the older pre-signature
// layout and the signature-bearing v3 draft remain upgrade-readable.
using enevina::cottage::SiteSettingsV1;
struct StoredV1 {
    uint32_t magic=kMagic;
    uint16_t version=1;
    uint16_t size=sizeof(SiteSettingsV1);
    SiteSettingsV1 settings{};
};
SemaphoreHandle_t guard=nullptr;
SiteSettings current{};
RoomTemperatureConfig room_temperature{};
std::atomic<bool> room_temperature_configured{false};
struct StoredRoomTemperature {
    uint32_t magic=0x45525431; // ERT1
    uint16_t version=1;
    uint8_t source=0;
    uint8_t reserved=0;
    int16_t correction_c100=0;
    uint16_t size=sizeof(StoredRoomTemperature);
};
constexpr char kRoomTemperatureKey[]="room_temp1";
using enevina::cottage::PumpEnrollment;
struct StoredEnrollment {
    Stored site{};
    PumpEnrollment pump{};
    std::array<uint64_t,5> predecessor{};
    uint64_t legacy_room_baseline=0;
    uint32_t magic=0x45535436;
    RoomTemperatureConfig room{};
    bool room_configured=false;
};
constexpr char kEnrollmentKey[]="v6";
StoredEnrollment enrollment{};
bool has_enrollment_record=false;
std::atomic<uint32_t> pump_epoch{0};

std::atomic<uint32_t> generation{0};
std::atomic<uint32_t> endpoint_generation{0};
std::atomic<bool> comfort_pending{false};
constexpr char kComfortKey[]="comfort_txn";
bool loaded_from_nvs=false;

SiteSettings compiled_defaults() {
    // Existing compile-time pilot values remain the defaults. Copy only
    // values that pass the same validation as browser input.
    SiteSettings s{};
    s.tariff.margin_eur_per_kwh=COTTAGE_SPOT_MARGIN;
    s.tariff.transfer_day_eur_per_kwh=COTTAGE_TRANSFER_DAY;
    s.tariff.transfer_night_eur_per_kwh=COTTAGE_TRANSFER_NIGHT;
    s.tariff.electricity_tax_eur_per_kwh=COTTAGE_ELECTRICITY_TAX;
    s.tariff.vat_rate=COTTAGE_VAT_RATE;
    s.tariff.kind=enevina::cottage::TransferKind::TimeOfDay;
    if(!enevina::cottage::valid_site_tariff(s.tariff)) s.tariff=enevina::cottage::SiteTariff{};
    using enevina::cottage::apply_site_setting;
    if(apply_site_setting(s,"cn105_url",COTTAGE_CN105_URL)!=SettingError::Ok) s.cn105_url[0]=0;
    if(apply_site_setting(s,"shelly_url",COTTAGE_SHELLY_URL)!=SettingError::Ok) s.shelly_url[0]=0;
    if(apply_site_setting(s,"fmi_latlon",COTTAGE_FMI_LATLON)!=SettingError::Ok) s.fmi_latlon[0]=0;
    if(strlen(COTTAGE_CN105_URL))
        strlcpy(s.pump_adapter,"mitsubishi_cn105_esphome",sizeof(s.pump_adapter));
    // A factory-fresh device runs the first-start wizard. A pilot build that
    // was compiled with a pump address is already configured by its owner.
    s.setup_complete=strlen(COTTAGE_CN105_URL)>0;
    s.setup_step=0;
    return s;
}
bool acceptable(const SiteSettings& s) {
    return enevina::cottage::valid_site_settings(s) &&
        std::isfinite(s.min_price_advantage_fraction) &&
        s.min_price_advantage_fraction>=0 && s.min_price_advantage_fraction<=0.5 &&
        (!s.pump_adapter[0] || enevina::adapter_selectable_in_lite_firmware(s.pump_adapter)) &&
        memchr(s.cn105_url,0,sizeof(s.cn105_url)) &&
        memchr(s.shelly_url,0,sizeof(s.shelly_url)) &&
        memchr(s.fmi_latlon,0,sizeof(s.fmi_latlon)) &&
        memchr(s.pump_adapter,0,sizeof(s.pump_adapter));
}
// Only these two NVS values are reconstructible from remote data.
// Never touch the owner's Wi-Fi, OTA journal, Ruuvi history or authorization.
bool erase_disposable_cache(const char* nspace,const char* key) {
    nvs_handle_t handle=0;
    if(nvs_open(nspace,NVS_READWRITE,&handle)!=ESP_OK)return false;
    const esp_err_t erased=nvs_erase_key(handle,key);
    const bool ok=erased==ESP_OK && nvs_commit(handle)==ESP_OK;
    nvs_close(handle);
    if(ok) ESP_LOGW("enevina_site","NVS cache reclaimed: %s/%s",nspace,key);
    return ok;
}
// Snapshot rollback-readable settings records before writing v5. Their
// signatures travel INSIDE the same v5 blob: no split-metadata NVS commit.
// A missing rollback record is not the same as an unreadable one. Never
// commit v5 with an unknown baseline: on reboot a recovered old record would
// otherwise be mistaken for an edit made AFTER the v4 save.
bool rollback_key_signature(Preferences& p,const char* key,uint64_t& signature) {
    uint8_t raw[sizeof(Stored)]{};
    return enevina::cottage::site_rollback_snapshot_signature(
        p,key,signature,raw,sizeof(raw));
}
// The intent is a single durable NVS record. Every later site and air NVS
// update is recoverable after a reset. On failed intent write, site remains old.
bool prepare_comfort_transaction(const enevina::cottage::ComfortTxn& tx) {
    if(!enevina::cottage::valid_comfort_txn(tx) || comfort_pending.load())return false;
    Preferences p;
    if(!p.begin("site",false))return false;
    if(p.isKey(kComfortKey)) {comfort_pending.store(true);p.end();return false;}
    const size_t wrote=p.putBytes(kComfortKey,&tx,sizeof(tx));
    enevina::cottage::ComfortTxn back{};
    const bool ok=wrote==sizeof(tx) && p.getBytesLength(kComfortKey)==sizeof(tx) &&
        p.getBytes(kComfortKey,&back,sizeof(back))==sizeof(back) &&
        std::memcmp(&tx,&back,sizeof(tx))==0;
    comfort_pending.store(p.isKey(kComfortKey)); // ambiguous writes block commands
    p.end();
    return ok;
}
// NVS putBytes is one key, but two independent keys cannot be atomically
// committed. An explicit phase transition prevents target-only false replay:
/// PREPARED -> site record persisted/read back -> SITE_COMMITTED -> air.
bool mark_comfort_site_committed() {
    if(!comfort_pending.load())return false;
    Preferences p;
    if(!p.begin("site",false))return false;
    enevina::cottage::ComfortTxn tx{};
    const bool read=p.getBytesLength(kComfortKey)==sizeof(tx) &&
        p.getBytes(kComfortKey,&tx,sizeof(tx))==sizeof(tx) &&
        enevina::cottage::valid_comfort_txn(tx);
    if(!read) {p.end();return false;}
    tx.phase=static_cast<uint8_t>(enevina::cottage::ComfortPhase::SiteCommitted);
    const size_t wrote=p.putBytes(kComfortKey,&tx,sizeof(tx));
    enevina::cottage::ComfortTxn check{};
    const bool ok=wrote==sizeof(tx) &&
        p.getBytesLength(kComfortKey)==sizeof(check) &&
        p.getBytes(kComfortKey,&check,sizeof(check))==sizeof(check) &&
        std::memcmp(&check,&tx,sizeof(tx))==0;
    p.end();
    return ok;
}
bool read_enrollment(Preferences& p,StoredEnrollment& record) {
    return p.getBytesLength(kEnrollmentKey)==sizeof(record) &&
        p.getBytes(kEnrollmentKey,&record,sizeof(record))==sizeof(record) &&
        record.magic==StoredEnrollment{}.magic &&
        record.site.magic==kMagic && record.site.version==kVersion &&
        record.site.size==sizeof(SiteSettings) && acceptable(record.site.settings) &&
        record.pump.size<=PumpEnrollment::capacity &&
        enevina::cottage::valid_room_temperature_config(record.room);
}
// Record exactly what every rollback-capable image had stored at the time
// of enrollment. A predecessor may have written before, or after, v6.
bool snapshot_enrollment_baseline(Preferences& p,std::array<uint64_t,5>& signatures) {
    constexpr const char* keys[]{"v1","v2","v3","v4","v5"};
    for(size_t i=0;i<signatures.size();++i)
        if(!rollback_key_signature(p,keys[i],signatures[i]))return false;
    return true;
}
bool enrollment_baseline_matches(Preferences& p,const StoredEnrollment& record) {
    std::array<uint64_t,5> signatures{};
    return snapshot_enrollment_baseline(p,signatures) && signatures==record.predecessor;
}
void restore_enrollment_room(Preferences& p,StoredEnrollment& record,
        RoomTemperatureConfig legacy_room,bool legacy_configured) {
    // An older image can edit its separate room key without changing site
    // settings. Adopt such a later choice only while v6 still belongs to
    // the same legacy pump. A replaced unit must never inherit that room.
    uint64_t legacy_signature=0;
    if(!record.pump.epoch && legacy_configured &&
       rollback_key_signature(p,kRoomTemperatureKey,legacy_signature) &&
       legacy_signature!=record.legacy_room_baseline) {
        record.room=legacy_room;
        record.room_configured=true;
        record.legacy_room_baseline=legacy_signature;
    }
}
bool persist_enrollment(const StoredEnrollment& record) {
    auto readback=std::unique_ptr<StoredEnrollment>(new(std::nothrow) StoredEnrollment{});
    if(!readback)return false;
    const auto write=[&]() {
        Preferences p;
        if(!p.begin("site",false))return false;
        const auto written=p.putBytes(kEnrollmentKey,&record,sizeof(record));
        return written==sizeof(record) && read_enrollment(p,*readback) &&
            std::memcmp(&record,readback.get(),sizeof(record))==0;
    };
    return enevina::cottage::persist_with_optional_cache_reclaim(write,erase_disposable_cache);
}
bool persist(const SiteSettings& s) {
    if(has_enrollment_record) {
        auto record=std::unique_ptr<StoredEnrollment>(new(std::nothrow) StoredEnrollment(enrollment));
        if(!record)return false;
        record->site.settings=s;
        if(!persist_enrollment(*record))return false;
        enrollment.site.settings=s;
        return true;
    }
    Stored blob{};
    blob.settings=s;
    bool snapshot_read_failed=false;
    const auto write_site=[&]() {
        Preferences p;
        if(!p.begin("site",false)) return false;
        // Preserve v2/v3/v4 (including the signed, fixed-size v4 layout)
        // until OTA confirmation. An NVS read error is NOT an absent record.
        if(!rollback_key_signature(p,"v2",blob.rollback_v2_signature) ||
           !rollback_key_signature(p,"v3",blob.rollback_v3_signature) ||
           !rollback_key_signature(p,"v4",blob.rollback_v4_signature)) {
            snapshot_read_failed=true;
            p.end();
            return false;
        }
        const size_t written=p.putBytes("v5",&blob,sizeof(blob));
        const esp_partition_t* running=esp_ota_get_running_partition();
        esp_ota_img_states_t state=ESP_OTA_IMG_UNDEFINED;
        const bool image_valid=running &&
            esp_ota_get_state_partition(running,&state)==ESP_OK &&
            state==ESP_OTA_IMG_VALID;
        if(written==sizeof(blob) &&
           enevina::cottage::site_old_keys_reclaimable(
               image_valid,cottage_ota_runtime_ready(),
               cottage_ota_confirmation_pending())) {
            // Reclamation is allowed only AFTER OTA confirmation, when the
            // earlier firmware cannot be restored by the OTA rollback path.
            if(p.isKey("v4")) p.remove("v4");
            if(p.isKey("v3")) p.remove("v3");
            if(p.isKey("v2")) p.remove("v2");
            if(p.isKey("v1")) p.remove("v1");
        }
        p.end();
        return written==sizeof(blob);
    };
    // NVS in existing installed devices is just 16KiB. With persistent
    // weather, price, Ruuvi history and Wi-Fi, setting a site identity may
    // fail even when the NVS namespace exists. Reclaim only the two online
    // caches when the *user-initiated durable write* has failed. Don't touch
    // non-cache NVS keys or clear a whole partition.
    return enevina::cottage::persist_with_optional_cache_reclaim(
        write_site,[&](const char* nspace,const char* key) {
            return !snapshot_read_failed && erase_disposable_cache(nspace,key);
        });
}
bool site_persisted_matches(const SiteSettings& s) {
    Preferences p;
    if(!p.begin("site",true))return false;
    if(has_enrollment_record) {
        auto record=std::unique_ptr<StoredEnrollment>(new(std::nothrow) StoredEnrollment{});
        return record && read_enrollment(p,*record) &&
            std::memcmp(&record->site.settings,&s,sizeof(s))==0;
    }
    Stored record{};
    // The next stacked PR migrates site v4->v5. Verify whichever site
    // record version this build actually persists.
    const char* key=kVersion>=5?"v5":"v4";
    const bool valid=p.getBytesLength(key)==sizeof(record) &&
        p.getBytes(key,&record,sizeof(record))==sizeof(record) &&
        record.magic==kMagic && record.version==kVersion &&
        record.size==sizeof(SiteSettings) &&
        std::memcmp(&record.settings,&s,sizeof(s))==0;
    p.end();
    return valid;
}
const char* kind_name(enevina::cottage::TransferKind k) {
    switch(k) {
    case enevina::cottage::TransferKind::General:return "general";
    case enevina::cottage::TransferKind::TimeOfDay:return "time_of_day";
    case enevina::cottage::TransferKind::Seasonal:return "seasonal";
    }
    return "time_of_day";
}
void send_settings(WebServer& web) {
    const SiteSettings s=site_settings_snapshot();
    cJSON* root=cJSON_CreateObject();
    if(!root) {web.send(503,"application/json","{}");return;}
    cJSON_AddBoolToObject(root,"stored_in_device",loaded_from_nvs);
    cJSON_AddNumberToObject(root,"generation",generation.load());
    cJSON* t=cJSON_AddObjectToObject(root,"tariff");
    cJSON_AddNumberToObject(t,"margin_c_per_kwh",s.tariff.margin_eur_per_kwh*100);
    cJSON_AddNumberToObject(t,"transfer_day_c_per_kwh",s.tariff.transfer_day_eur_per_kwh*100);
    cJSON_AddNumberToObject(t,"transfer_night_c_per_kwh",s.tariff.transfer_night_eur_per_kwh*100);
    cJSON_AddNumberToObject(t,"electricity_tax_c_per_kwh",s.tariff.electricity_tax_eur_per_kwh*100);
    cJSON_AddNumberToObject(t,"vat_percent",s.tariff.vat_rate*100);
    cJSON_AddBoolToObject(t,"components_include_vat",s.tariff.components_include_vat);
    cJSON_AddStringToObject(t,"transfer_kind",kind_name(s.tariff.kind));
    cJSON_AddNumberToObject(t,"day_start_hour",s.tariff.day_start_hour);
    cJSON_AddNumberToObject(t,"night_start_hour",s.tariff.night_start_hour);
    cJSON_AddNumberToObject(root,"min_price_advantage_percent",s.min_price_advantage_fraction*100);
    cJSON_AddStringToObject(root,"cn105_url",s.cn105_url);
    cJSON_AddStringToObject(root,"shelly_url",s.shelly_url);
    cJSON_AddStringToObject(root,"shelly_scope",enevina::cottage::shelly_scope_name(s.shelly_scope));
    cJSON_AddStringToObject(root,"fmi_latlon",s.fmi_latlon);
    cJSON_AddStringToObject(root,"fmi_latlon_note","applied immediately after save");
    cJSON_AddStringToObject(root,"pump_adapter",s.pump_adapter);
    cJSON* optimization=cJSON_AddObjectToObject(root,"optimization");
    if(optimization) {
        cJSON_AddStringToObject(optimization,"profile",enevina::cottage::profile_name(s.profile));
        if(s.comfort_min_c>0) cJSON_AddNumberToObject(optimization,"comfort_min_c",s.comfort_min_c);
        else cJSON_AddNullToObject(optimization,"comfort_min_c");
        if(s.comfort_max_c>0) cJSON_AddNumberToObject(optimization,"comfort_max_c",s.comfort_max_c);
        else cJSON_AddNullToObject(optimization,"comfort_max_c");
    }
    cJSON* region=cJSON_AddObjectToObject(root,"region");
    if(region) {
        cJSON_AddStringToObject(region,"country",s.country);
        cJSON_AddStringToObject(region,"price_zone",s.price_zone);
        cJSON_AddStringToObject(region,"city",s.city);
        cJSON_AddStringToObject(region,"timezone",s.timezone);
        cJSON_AddStringToObject(region,"language",s.language);
        cJSON_AddBoolToObject(region,"tariff_confirmed",s.tariff_confirmed);
        cJSON_AddBoolToObject(region,"setup_complete",s.setup_complete);
        cJSON_AddNumberToObject(region,"setup_step",s.setup_step);
        const char* area=nullptr;const char* currency=nullptr;int offset=0;
        const bool resolved=enevina::cottage::site_market_region(s,area,currency,offset);
        cJSON_AddBoolToObject(region,"price_region_resolved",resolved);
        if(resolved) {
            cJSON_AddStringToObject(region,"currency",currency);
            cJSON_AddStringToObject(region,"nordpool_area",area);
            cJSON_AddNumberToObject(region,"std_utc_offset_hours",offset);
        }
    }
    cJSON* list=cJSON_AddArrayToObject(root,"adapters");
    for(const auto& e:enevina::adapter_catalog) {
        cJSON* a=cJSON_CreateObject();
        if(!a) break;
        cJSON_AddStringToObject(a,"id",e.id);
        cJSON_AddStringToObject(a,"manufacturer",e.manufacturer);
        cJSON_AddStringToObject(a,"models",e.models);
        cJSON_AddStringToObject(a,"link",enevina::adapter_link_name(e.link));
        cJSON_AddStringToObject(a,"maturity",enevina::adapter_maturity_name(e.maturity));
        cJSON_AddBoolToObject(a,"selectable",enevina::adapter_selectable_in_lite_firmware(e.id));
        cJSON_AddStringToObject(a,"measurements",e.measurements);
        cJSON_AddStringToObject(a,"commands",e.commands);
        if(e.setpoint_max_c>0) {
            cJSON_AddNumberToObject(a,"setpoint_min_c",e.setpoint_min_c);
            cJSON_AddNumberToObject(a,"setpoint_max_c",e.setpoint_max_c);
            cJSON_AddNumberToObject(a,"setpoint_step_c",e.setpoint_step_c);
        }
        cJSON_AddStringToObject(a,"freshness",e.freshness);
        cJSON_AddBoolToObject(a,"command_readback",e.command_readback);
        cJSON_AddItemToArray(list,a);
    }
    char* body=cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if(!body) {web.send(503,"application/json","{}");return;}
    web.sendHeader("Cache-Control","no-store");
    web.send_P(200,"application/json; charset=utf-8",body);
    cJSON_free(body);
}
void apply_market_region(const SiteSettings& s) {
    const char* area=nullptr;const char* currency=nullptr;int offset=0;
    if(enevina::cottage::site_market_region(s,area,currency,offset))
        enevina_firmware::market_set_region(area,currency);
    else
        enevina_firmware::market_set_region(nullptr,nullptr);   // not chosen yet
}
} // namespace

void site_settings_initialize() {
    guard=xSemaphoreCreateMutex();
    if(!guard) abort();
    // One boot-only scratch allocation, with no internal-RAM fallback.
    // The caller already requires working PSRAM before reading settings.
    // Do not replace saved owner settings with defaults on allocation failure.
    struct RestoreScratch {
        Stored blob{};
        StoredV1 old{};
        uint8_t raw4[sizeof(Stored)]{},raw3[sizeof(Stored)]{},raw2[sizeof(Stored)]{};
        SiteSettings from4{},from3{},from2{};
    };
    auto* mem=heap_caps_malloc(sizeof(RestoreScratch),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!mem) {
        ESP_LOGE("enevina_site","PSRAM restore scratch allocation failed; preserving NVS");
        // Existing setup's fail-closed resource path: no readers/writes start.
        while(true) delay(1000);
    }
    auto* scratch=new(mem) RestoreScratch{};
    struct ScratchFree {void operator()(RestoreScratch* p) const {p->~RestoreScratch();heap_caps_free(p);}};
    std::unique_ptr<RestoreScratch,ScratchFree> storage(scratch);
    SiteSettings s=compiled_defaults();
    room_temperature_configured.store(false);
    Preferences p;
    if(p.begin("site",true)) {
        comfort_pending.store(p.isKey(kComfortKey));
        StoredRoomTemperature stored_room{};
        if(p.getBytesLength(kRoomTemperatureKey)==sizeof(stored_room) &&
           p.getBytes(kRoomTemperatureKey,&stored_room,sizeof(stored_room))==sizeof(stored_room) &&
           stored_room.magic==StoredRoomTemperature{}.magic && stored_room.version==1 &&
           stored_room.reserved==0 && stored_room.size==sizeof(stored_room)) {
            RoomTemperatureConfig candidate{static_cast<RoomTemperatureSource>(stored_room.source),
                stored_room.correction_c100};
            if(enevina::cottage::valid_room_temperature_config(candidate)) {
                room_temperature=candidate;
                room_temperature_configured.store(true);
            }
        }
        auto& blob=scratch->blob;
        auto& old=scratch->old;
        bool v5_valid=false;
        // v5 is authoritative unless rollback firmware changed v4/v3/v2.
        if(p.getBytesLength("v5")==sizeof(blob) &&
           p.getBytes("v5",&blob,sizeof(blob))==sizeof(blob) &&
           blob.magic==kMagic && blob.version==kVersion &&
           blob.size==sizeof(SiteSettings) && acceptable(blob.settings)) {
            s=blob.settings;
            loaded_from_nvs=true;
            v5_valid=true;
        }
        const size_t h=offsetof(Stored,settings);
        // The previous release stores version FOUR with a smaller settings
        // payload (480 bytes), followed by both older-version fingerprints.
        // Never require today's sizeof(Stored) when reading the legacy key.
        auto& raw4=scratch->raw4;
        const size_t len4=p.getBytesLength("v4");
        auto& from4=scratch->from4;
        uint64_t v4_baseline_v2=0,v4_baseline_v3=0;
        const bool v4_valid=len4>h && len4<=sizeof(raw4) &&
            p.getBytes("v4",raw4,len4)==len4 &&
            enevina::cottage::site_restore_v4_record(
                raw4,len4,from4,v4_baseline_v2,v4_baseline_v3) &&
            acceptable(from4);
        // v3 is a full settings record, optionally followed by a prior
        // v2 fingerprint. Decode only the validated settings prefix.
        auto& raw3=scratch->raw3;
        const size_t len3=p.getBytesLength("v3");
        auto& from3=scratch->from3;
        bool v3_valid=false;
        size_t v3_settings_bytes=0;
        if(len3>h && len3<=sizeof(raw3) &&
           p.getBytes("v3",raw3,len3)==len3) {
            uint32_t magic=0;uint16_t version=0,size=0;
            memcpy(&magic,raw3,4);memcpy(&version,raw3+4,2);
            memcpy(&size,raw3+6,2);
            v3_valid=magic==kMagic && version==3 && size>0 &&
                size<=len3-h &&
                enevina::cottage::restore_site_settings(raw3+h,size,from3) &&
                acceptable(from3);
            // Signature-bearing v3 followed its settings payload with the
            // *old v2 fingerprint*. Keep that migration provenance: v3 may
            // have saved during OTA probation, then v2 rollback firmware
            // edited its own settings before this first v4 boot.
            if(v3_valid) v3_settings_bytes=size;
        }
        // v2 used several supported prefix layouts as fields were appended.
        auto& raw2=scratch->raw2;
        const size_t len2=p.getBytesLength("v2");
        auto& from2=scratch->from2;
        bool v2_valid=false;
        if(len2>h && len2<=sizeof(raw2) &&
           p.getBytes("v2",raw2,len2)==len2) {
            uint32_t magic=0;uint16_t version=0,size=0;
            memcpy(&magic,raw2,4);memcpy(&version,raw2+4,2);
            memcpy(&size,raw2+6,2);
            v2_valid=magic==kMagic && version==2 &&
                size<=len2-h &&
                enevina::cottage::restore_site_settings(raw2+h,size,from2) &&
                acceptable(from2);
        }
        if(v5_valid) {
            // The newest rollback firmware to save its own older key wins.
            // Unchanged old keys do not supersede owner changes in v5.
            if(v4_valid && enevina::cottage::site_rollback_v2_modified(
                    blob.rollback_v4_signature,raw4,len4)) {
                s=from4;
            } else if(v3_valid && enevina::cottage::site_rollback_v2_modified(
                    blob.rollback_v3_signature,raw3,len3)) {
                s=from3;
            } else if(v2_valid && enevina::cottage::site_rollback_v2_modified(
                    blob.rollback_v2_signature,raw2,len2)) {
                s=from2;
            }
        } else if(v4_valid) {
            // First v4 -> v5 boot: account for edits made by v3/v2 rollback
            // firmware after v4 was saved, using v4's embedded signatures.
            s=from4;loaded_from_nvs=true;
            if(v3_valid && enevina::cottage::site_rollback_v2_modified(
                    v4_baseline_v3,raw3,len3)) {
                s=from3;
            } else if(v2_valid && enevina::cottage::site_rollback_v2_modified(
                    v4_baseline_v2,raw2,len2)) {
                s=from2;
            }
        } else if(v3_valid) {
            // First v4 boot: v3's own rollback signature is the only way to
            // detect edits made by v2 after v3 was written. Do not throw it
            // away while restoring the v3 settings prefix.
            s=(v2_valid && enevina::cottage::site_v3_prefer_rollback_v2(
                   raw3,len3,v3_settings_bytes,raw2,len2)) ? from2 : from3;
            loaded_from_nvs=true;
        } else if(v2_valid) {
            s=from2;loaded_from_nvs=true;
        }
        if(!loaded_from_nvs && p.getBytesLength("v1")==sizeof(old) &&
           p.getBytes("v1",&old,sizeof(old))==sizeof(old) &&
           old.magic==kMagic && old.version==1 &&
           old.size==sizeof(SiteSettingsV1)) {
            const SiteSettings migrated=
                enevina::cottage::site_settings_from_v1(old.settings);
            if(acceptable(migrated)) {
                s=migrated;
                loaded_from_nvs=true;
            }
        }
        // A rollback edit supersedes v6 only when its key changed
        // after enrollment, even if a different legacy key already won at
        // the time the owner confirmed the new pump.
        if(read_enrollment(p,enrollment)) {
            if(enrollment_baseline_matches(p,enrollment)) {
                restore_enrollment_room(p,enrollment,room_temperature,
                                        room_temperature_configured.load());
                s=enrollment.site.settings;
                loaded_from_nvs=has_enrollment_record=true;
                room_temperature=enrollment.room;
                room_temperature_configured.store(enrollment.room_configured);
                pump_epoch.store(enrollment.pump.epoch);
            } else {
                enrollment={};
            }
        }
        p.end();
    }
    current=s;
    apply_market_region(s);
}
void site_restore_legacy_room_default(bool indoor_bound) {
    // At boot only. Older installations used a bound indoor Ruuvi by default.
    // Preserve that input and its learned model across the first upgrade.
    if(!has_enrollment_record && !room_temperature_configured.load() &&
       indoor_bound && current.pump_adapter[0])
        room_temperature={RoomTemperatureSource::Ruuvi,0};
}
SiteSettings site_settings_snapshot() {
    if(!guard) return SiteSettings{};
    xSemaphoreTake(guard,portMAX_DELAY);
    const SiteSettings copy=current;
    xSemaphoreGive(guard);
    return copy;
}
uint32_t site_pump_epoch() {return pump_epoch.load();}
uint64_t site_pump_unit() {
    if(!guard)return 0;
    xSemaphoreTake(guard,portMAX_DELAY);
    const auto unit=enrollment.pump.identity;
    xSemaphoreGive(guard);
    return unit;
}
bool site_read_pump_connection(const char* adapter,void* data,size_t size) {
    xSemaphoreTake(guard,portMAX_DELAY);
    const bool match=enrollment.pump.identity && enrollment.pump.size==size &&
        std::strcmp(current.pump_adapter,adapter)==0;
    if(match)std::memcpy(data,enrollment.pump.connection.data(),size);
    xSemaphoreGive(guard);
    return match;
}
bool site_confirm_pump(const char* adapter,uint64_t identity,const void* data,size_t size,
                       bool same_legacy_unit,const char* bridge_url) {
    using namespace enevina::cottage;
    if(!uses_verified_lan_enrollment(adapter) || comfort_pending.load() ||
       cottage_ota_network_maintenance())return false;
    // Serialize the endpoint commit with LAN transport. Jobs already handed
    // to other workers must check the old generation after taking the lease.
    enevina_firmware::NetworkBudgetLease transport(0,0,0);
    if(!transport.held())return false;
    auto record=std::unique_ptr<StoredEnrollment>(new(std::nothrow) StoredEnrollment(enrollment));
    if(!record)return false;
    auto& next=record->site.settings;
    next=site_settings_snapshot();
    record->room=site_room_temperature_config();
    record->room_configured=site_room_temperature_configured();
    bool endpoint_changed=false;
    if(!apply_verified_pump_enrollment(next,record->pump,record->room,record->room_configured,
                adapter,identity,data,size,same_legacy_unit,bridge_url,endpoint_changed))
        return false;
    if(!has_enrollment_record) {
        Preferences p;
        if(!p.begin("site",false) || !snapshot_enrollment_baseline(p,record->predecessor) ||
           !rollback_key_signature(p,kRoomTemperatureKey,record->legacy_room_baseline))
            return false;
    }
    if(endpoint_changed && !cottage_control_revoke_saved_intent())return false;
    if(!persist_enrollment(*record))return false;
    xSemaphoreTake(guard,portMAX_DELAY);
    enrollment=*record;
    current=next;
    loaded_from_nvs=has_enrollment_record=true;
    pump_epoch.store(record->pump.epoch);
    room_temperature=record->room;
    room_temperature_configured.store(record->room_configured);
    if(endpoint_changed)endpoint_generation.fetch_add(1);
    generation.fetch_add(1);
    xSemaphoreGive(guard);
    return true;
}
// A marker can survive a reboot at any point between the two separate NVS
// records. Never silently discard a valid intent for a newly saved site band.
bool site_comfort_transaction_pending() { return comfort_pending.load(); }
bool site_comfort_transaction_read(enevina::cottage::ComfortTxn& out) {
    Preferences p;
    if(!p.begin("site",true))return false;
    const bool valid=p.getBytesLength(kComfortKey)==sizeof(out) &&
        p.getBytes(kComfortKey,&out,sizeof(out))==sizeof(out) &&
        enevina::cottage::valid_comfort_txn(out);
    p.end();
    return valid;
}
bool site_comfort_transaction_abandon() {
    if(!comfort_pending.load())return true;
    Preferences p;
    if(!p.begin("site",false))return false;
    const bool ok=(!p.isKey(kComfortKey) || p.remove(kComfortKey)) &&
        !p.isKey(kComfortKey);
    p.end();
    if(ok)comfort_pending.store(false);
    return ok;
}
bool site_comfort_transaction_mark_site_committed() {
    return mark_comfort_site_committed();
}
bool site_comfort_transaction_abort_verified(
    const enevina::cottage::CottageModeConfig& proven_air) {
    if(!comfort_pending.load())return true;
    enevina::cottage::ComfortTxn tx{};
    if(!site_comfort_transaction_read(tx))return false;
    SiteSettings old=site_settings_snapshot();
    old.profile=static_cast<enevina::cottage::OptimizationProfile>(tx.previous_profile);
    old.comfort_min_c=tx.previous_min_c;
    old.comfort_max_c=tx.previous_max_c;
    old.setup_step=tx.previous_setup_step;
    // A later explicit owner mode change is preserved only if the restored
    // hard limits fit it; an unknown/conflicting state must not be unblocked.
    if(!enevina::cottage::mode_comfort_limits_fit(old,proven_air))
        return false;
    if(!site_persisted_matches(old)) {
        if(!persist(old) || !site_persisted_matches(old))return false;
    }
    xSemaphoreTake(guard,portMAX_DELAY);
    current=old;
    loaded_from_nvs=true;
    xSemaphoreGive(guard);
    generation.fetch_add(1);
    return site_comfort_transaction_abandon();
}
bool site_comfort_transaction_finish(const enevina::cottage::CottageModeConfig& cfg) {
    if(!comfort_pending.load())return true;
    enevina::cottage::ComfortTxn tx{};
    if(!site_comfort_transaction_read(tx) ||
       !enevina::cottage::comfort_site_matches(tx,site_settings_snapshot()) ||
       !enevina::cottage::comfort_mode_matches(tx,cfg))return false;
    return site_comfort_transaction_abandon();
}
bool site_room_temperature_configured() { return room_temperature_configured.load(); }
RoomTemperatureConfig site_room_temperature_config() {
    if(!guard)return {};
    xSemaphoreTake(guard,portMAX_DELAY);
    const auto config=room_temperature;
    xSemaphoreGive(guard);
    return config;
}
uint32_t site_settings_generation() { return generation.load(); }
uint32_t site_settings_endpoint_generation() { return endpoint_generation.load(); }
bool site_slot_total_price(int64_t utc,double spot,double& total) {
    const SiteSettings s=site_settings_snapshot();
    return enevina::cottage::site_region_total_price(s,utc,spot,total);
}
// Static, device-independent table of supported countries and bidding zones.
static void send_regions(WebServer& web) {
    cJSON* root=cJSON_CreateObject();
    cJSON* list=root ? cJSON_AddArrayToObject(root,"countries") : nullptr;
    if(!list) {cJSON_Delete(root);web.send(503,"application/json","{}");return;}
    for(const auto& c:enevina::market_countries) {
        cJSON* o=cJSON_CreateObject();
        if(!o) break;
        cJSON_AddStringToObject(o,"iso",c.iso);
        cJSON_AddStringToObject(o,"name_en",c.name_en);
        cJSON_AddStringToObject(o,"name_fi",c.name_fi);
        cJSON_AddStringToObject(o,"currency",c.currency);
        cJSON_AddNumberToObject(o,"std_utc_offset_hours",c.std_offset_hours);
        cJSON* zones=cJSON_AddArrayToObject(o,"zones");
        for(uint8_t i=0;zones && i<c.zone_count;++i) {
            cJSON* z=cJSON_CreateObject();
            if(!z) break;
            cJSON_AddStringToObject(z,"id",c.zones[i].id);
            cJSON_AddStringToObject(z,"name_en",c.zones[i].name_en);
            cJSON_AddStringToObject(z,"name_fi",c.zones[i].name_fi);
            cJSON_AddItemToArray(zones,z);
        }
        cJSON_AddItemToArray(list,o);
    }
    char* body=cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if(!body) {web.send(503,"application/json","{}");return;}
    web.sendHeader("Cache-Control","public, max-age=3600");
    web.send_P(200,"application/json; charset=utf-8",body);
    cJSON_free(body);
}
// City search. The worker task does the HTTPS request; this handler only
// starts/polls the job, so the web loop is never blocked by the network.
static void send_geocode(WebServer& web) {
    using namespace enevina_firmware;
    const String q=web.arg("q");
    const String country=web.arg("country");
    const String lang=web.arg("lang");
    auto snap=std::unique_ptr<GeocodeSnapshot>(new(std::nothrow) GeocodeSnapshot);
    if(!snap) {web.send(503,"application/json","{\"state\":\"failed\",\"error\":\"LOW_MEMORY\"}");return;}
    const GeocodeState st=geocode_search(q.c_str(),country.c_str(),lang.c_str(),*snap);
    cJSON* root=cJSON_CreateObject();
    if(!root) {web.send(503,"application/json","{}");return;}
    static const char* const names[]={"idle","pending","done","failed"};
    static const char* const errors[]={"NONE","BAD_QUERY","BUSY","OFFLINE","SERVER_ERROR",
                                       "BAD_RESPONSE","LOW_MEMORY"};
    cJSON_AddStringToObject(root,"state",names[static_cast<int>(st)&3]);
    if(st==GeocodeState::Failed)
        cJSON_AddStringToObject(root,"error",errors[static_cast<int>(snap->error)%7]);
    cJSON* list=cJSON_AddArrayToObject(root,"results");
    for(size_t i=0;st==GeocodeState::Done && list && i<snap->count;++i) {
        const auto& p=snap->places[i];
        cJSON* o=cJSON_CreateObject();
        if(!o) break;
        char latlon[32];
        cJSON_AddStringToObject(o,"name",p.name);
        cJSON_AddStringToObject(o,"region",p.region);
        cJSON_AddStringToObject(o,"country",p.country_iso);
        cJSON_AddStringToObject(o,"country_name",p.country_name);
        cJSON_AddNumberToObject(o,"lat",p.lat);
        cJSON_AddNumberToObject(o,"lon",p.lon);
        if(enevina::geocode_latlon_text(p,latlon,sizeof(latlon)))
            cJSON_AddStringToObject(o,"latlon",latlon);
        cJSON_AddItemToArray(list,o);
    }
    char* body=cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if(!body) {web.send(503,"application/json","{}");return;}
    web.sendHeader("Cache-Control","no-store");
    web.send_P(st==GeocodeState::Pending?202:200,"application/json; charset=utf-8",body);
    cJSON_free(body);
}
// Shelly discovery: the worker task scans; this handler starts/polls only.
static void send_shelly_scan(WebServer& web) {
    using namespace enevina_firmware;
    auto snap=std::unique_ptr<ShellyScanSnapshot>(new(std::nothrow) ShellyScanSnapshot);
    if(!snap) {web.send(503,"application/json","{\"state\":\"failed\"}");return;}
    const ShellyScanState st=shelly_scan(*snap);
    cJSON* root=cJSON_CreateObject();
    cJSON* list=root?cJSON_AddArrayToObject(root,"devices"):nullptr;
    if(!list) {cJSON_Delete(root);web.send(503,"application/json","{}");return;}
    static const char* const names[]={"idle","pending","done","failed"};
    cJSON_AddStringToObject(root,"state",names[static_cast<int>(st)&3]);
    cJSON_AddBoolToObject(root,"cooldown",snap->busy_cooldown);
    cJSON_AddNumberToObject(root,"age_s",snap->age_ms/1000);
    for(size_t i=0;st==ShellyScanState::Done && i<snap->count;++i) {
        const auto& f=snap->items[i];
        cJSON* o=cJSON_CreateObject();
        if(!o) break;
        cJSON_AddStringToObject(o,"host",f.host);
        cJSON_AddStringToObject(o,"url",f.url);
        cJSON_AddStringToObject(o,"id",f.info.id);
        cJSON_AddStringToObject(o,"model",f.info.model);
        cJSON_AddStringToObject(o,"app",f.info.app);
        cJSON_AddNumberToObject(o,"generation",f.info.generation);
        cJSON_AddStringToObject(o,"support",enevina::cottage::shelly_support_name(f.info.support));
        if(f.has_power) cJSON_AddNumberToObject(o,"power_w",f.watts);
        else cJSON_AddNullToObject(o,"power_w");
        cJSON_AddItemToArray(list,o);
    }
    char* body=cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if(!body) {web.send(503,"application/json","{}");return;}
    web.sendHeader("Cache-Control","no-store");
    web.send_P(st==ShellyScanState::Pending?202:200,"application/json; charset=utf-8",body);
    cJSON_free(body);
}
void site_settings_register_routes(WebServer& web) {
    web.on("/api/temperature-source",HTTP_GET,[&web]() {
        if(!cottage_wifi_require_home_lan(web))return;
        const auto config=site_room_temperature_config();
        char json[100]{};
        snprintf(json,sizeof(json),"{\"source\":\"%s\",\"correction_c\":%.2f}",
            config.source==RoomTemperatureSource::Pump?"pump":"ruuvi",
            static_cast<double>(config.correction_c100)/100.0);
        // A default is not an explicit owner selection until it is in NVS.
        web.sendHeader("Cache-Control","no-store");
        web.send(200,"application/json",json);
    });
    web.on("/api/temperature-source",HTTP_POST,[&web]() {
        if(!cottage_wifi_require_home_lan(web))return;
        if(!guard) {
            web.send(503,"application/json","{\"saved\":false,\"error\":\"NVS\"}");
            return;
        }
        if(!web.hasArg("token") ||
           !enevina::cottage::c23_authorize_local_setting(web.arg("token").c_str())) {
            web.send(403,"application/json","{\"saved\":false,\"error\":\"TOKEN\"}");
            return;
        }
        const String source=web.arg("source");
        const String correction=web.arg("correction_c");
        char* end=nullptr;
        const double c=strtod(correction.c_str(),&end);
        if((source!="pump" && source!="ruuvi") || correction.length()>12 ||
           end==correction.c_str() || *end || !std::isfinite(c) || c< -5 || c>5 ||
           std::fabs(c*100.0-std::round(c*100.0))>0.00001) {
            web.send(400,"application/json","{\"saved\":false,\"error\":\"TEMPERATURE_SOURCE\"}");
            return;
        }
        const RoomTemperatureConfig next{source=="pump"?RoomTemperatureSource::Pump:
            RoomTemperatureSource::Ruuvi,static_cast<int16_t>(std::lround(c*100.0))};
        const auto current_config=site_room_temperature_config();
        const bool changed=current_config.source!=next.source ||
            current_config.correction_c100!=next.correction_c100;
        // The factory Ruuvi default is not a saved choice. Even an explicit
        // selection of that same value must create a persistent NVS record.
        if(!changed && room_temperature_configured.load()) {
            web.send(200,"application/json","{\"saved\":true}");
            return;
        }
        if(has_enrollment_record) {
            auto record=std::unique_ptr<StoredEnrollment>(new(std::nothrow) StoredEnrollment(enrollment));
            if(!record) {
                web.send(503,"application/json",R"({"saved":false})");
                return;
            }
            record->room=next;
            record->room_configured=true;
            if(!persist_enrollment(*record)) {
                web.send(507,"application/json",R"({"saved":false,"error":"NVS"})");
                return;
            }
            xSemaphoreTake(guard,portMAX_DELAY);
            enrollment.room=next;
            enrollment.room_configured=true;
            room_temperature=next;
            room_temperature_configured.store(true);
            if(changed)generation.fetch_add(1);
            xSemaphoreGive(guard);
            web.send(200,"application/json",R"({"saved":true})");
            return;
        }
        StoredRoomTemperature stored{};
        stored.source=static_cast<uint8_t>(next.source);
        stored.correction_c100=next.correction_c100;
        Preferences p;
        StoredRoomTemperature readback{};
        const bool saved=p.begin("site",false) &&
            p.putBytes(kRoomTemperatureKey,&stored,sizeof(stored))==sizeof(stored) &&
            p.getBytes(kRoomTemperatureKey,&readback,sizeof(readback))==sizeof(readback) &&
            readback.magic==stored.magic && readback.version==stored.version &&
            readback.size==stored.size && readback.reserved==stored.reserved &&
            readback.source==stored.source && readback.correction_c100==stored.correction_c100;
        p.end();
        if(!saved) {
            web.send(507,"application/json","{\"saved\":false,\"error\":\"NVS\"}");
            return;
        }
        xSemaphoreTake(guard,portMAX_DELAY);
        room_temperature=next;
        room_temperature_configured.store(true);
        if(changed)generation.fetch_add(1);
        xSemaphoreGive(guard);
        web.send(200,"application/json","{\"saved\":true}");
    });
    web.on("/api/shelly/discover",HTTP_GET,[&web]() {
        if(cottage_wifi_require_home_lan(web))send_shelly_scan(web);
    });
    web.on("/api/geocode",HTTP_GET,[&web]() {
        if(cottage_wifi_require_home_lan(web))send_geocode(web);
    });
    web.on("/api/regions",HTTP_GET,[&web]() {
        if(cottage_wifi_require_home_lan(web))send_regions(web);
    });
    web.on("/api/settings",HTTP_GET,[&web]() {
        if(cottage_wifi_require_home_lan(web))send_settings(web);
    });
    web.on("/api/settings",HTTP_POST,[&web]() {
        if(!cottage_wifi_require_home_lan(web))return;
        // Same existing per-boot local CSRF token as the other dashboard
        // settings; no new password, login or security gate.
        if(!web.hasArg("token") || !enevina::cottage::c23_authorize_local_setting(web.arg("token").c_str())) {
            web.send(403,"application/json","{\"saved\":false,\"error\":\"TOKEN\"}");
            return;
        }
        SiteSettings next=site_settings_snapshot();
        {
            // Copy the form once; region keys are applied first (see
            // apply_site_settings_batch) so field order never matters.
            constexpr int kMaxFields=40;
            struct FormFields {
                String names[kMaxFields],vals[kMaxFields];
                const char* keys[kMaxFields]{};
                const char* values[kMaxFields]{};
            };
            auto fields=std::unique_ptr<FormFields>(new(std::nothrow) FormFields{});
            if(!fields) {
                web.send(503,"application/json","{\"saved\":false,\"error\":\"RESOURCE_BUSY\"}");
                return;
            }
            auto& names=fields->names;
            auto& vals=fields->vals;
            auto& keys=fields->keys;
            auto& values=fields->values;
            size_t n=0;
            if(web.args()>kMaxFields+2) {   // never silently drop fields
                web.send(400,"application/json","{\"saved\":false,\"error\":\"TOO_MANY_FIELDS\"}");
                return;
            }
            for(int i=0;i<web.args() && n<kMaxFields;++i) {
                names[n]=web.argName(i);
                if(names[n]=="token" || names[n]=="plain" ||
                   names[n]=="comfort_txn_mode" || names[n]=="comfort_txn_target")continue;
                vals[n]=web.arg(i);
                keys[n]=names[n].c_str();
                values[n]=vals[n].c_str();
                ++n;
            }
            size_t bad=0;
            const auto err=enevina::cottage::apply_site_settings_batch(
                next,n,keys,values,bad);
            if(err!=SettingError::Ok) {
                String body="{\"saved\":false,\"error\":\"";
                body+=enevina::cottage::setting_error_name(err);
                body+="\",\"key\":\"";
                // Echo only a known-safe key name (letters/underscore).
                for(const char* k=keys[bad];*k;++k)
                    if((*k>='a'&&*k<='z')||*k=='_') body+=*k;
                body+="\"}";
                web.send(400,"application/json",body);
                return;
            }
        }
        if(next.pump_adapter[0] &&
           !enevina::adapter_selectable_in_lite_firmware(next.pump_adapter)) {
            web.send(400,"application/json",
                "{\"saved\":false,\"error\":\"ADAPTER_NOT_SUPPORTED\",\"key\":\"pump_adapter\"}");
            return;
        }
        if(!acceptable(next)) {
            web.send(400,"application/json","{\"saved\":false,\"error\":\"INVALID\"}");
            return;
        }
        // Only Comfort setup may span site and air records. A durable intent
        // must precede the first change; the next boot can finish it safely.
        const bool wants_txn=web.hasArg("comfort_txn_mode")||
                             web.hasArg("comfort_txn_target");
        enevina::cottage::ComfortTxn comfort_tx{};
        if(wants_txn) {
            // The journal retains only mode/profile/bounds/setup-step.
            // Do not mix unrelated site edits into a transaction that can
            // intentionally roll those fields back after a power failure.
            for(int i=0;i<web.args();++i) {
                const String key=web.argName(i);
                if(key=="token"||key=="plain"||key=="comfort_txn_mode"||
                   key=="comfort_txn_target"||key=="setup_step"||
                   key=="optimization_profile"||key=="comfort_min_c"||
                   key=="comfort_max_c")continue;
                web.send(400,"application/json",
                         "{\"saved\":false,\"error\":\"COMFORT_FIELDS\"}");
                return;
            }
            const String mode_s=web.arg("comfort_txn_mode");
            const String target_s=web.arg("comfort_txn_target");
            if((mode_s!="0"&&mode_s!="1"&&mode_s!="2"&&mode_s!="3") ||
               target_s.length()>20 ||
               next.setup_step!=6) {
                web.send(400,"application/json","{\"saved\":false,\"error\":\"COMFORT_TXN\"}");
                return;
            }
            char* end=nullptr;
            const double t=strtod(target_s.c_str(),&end);
            comfort_tx.mode=static_cast<uint8_t>(mode_s.toInt());
            comfort_tx.profile=static_cast<uint8_t>(next.profile);
            comfort_tx.target=static_cast<float>(t);
            const auto existing_air=enevina::cottage::c23_mode_config();
            if(comfort_tx.mode!=static_cast<uint8_t>(existing_air.mode))
                comfort_tx.previous_mode_plus_one=static_cast<uint8_t>(existing_air.mode)+1;
            comfort_tx.previous_target=comfort_tx.mode==3?
                existing_air.occupied_target_c:existing_air.hold_target_c;
            comfort_tx.min_c=static_cast<float>(next.comfort_min_c);
            comfort_tx.max_c=static_cast<float>(next.comfort_max_c);
            if(end==target_s.c_str() || *end || !enevina::cottage::valid_comfort_txn(comfort_tx)) {
                web.send(400,"application/json","{\"saved\":false,\"error\":\"COMFORT_TXN\"}");
                return;
            }
        }
        const SiteSettings previous=site_settings_snapshot();
        const enevina::cottage::CottageModeConfig air=enevina::cottage::c23_mode_config();
        const double prospective_target=wants_txn?comfort_tx.target:
            air.mode==enevina::cottage::CottageMode::Occupied?
                air.occupied_target_c:air.hold_target_c;
        // Enforce what the UI labels HARD lower/upper comfort limits.
        // Never accept a band that the runtime would silently discard.
        const auto prospective_mode=wants_txn?
            static_cast<enevina::cottage::CottageMode>(comfort_tx.mode):air.mode;
        if((prospective_mode==enevina::cottage::CottageMode::Hold ||
            prospective_mode==enevina::cottage::CottageMode::Occupied) &&
           !enevina::cottage::comfort_limits_fit_target(
                next.comfort_min_c,next.comfort_max_c,prospective_target)) {
            web.send(409,"application/json",
                     "{\"saved\":false,\"error\":\"COMFORT_TARGET_CONFLICT\"}");
            return;
        }
        if(site_comfort_transaction_pending()) {
            enevina::cottage::ComfortTxn pending{};
            if(!site_comfort_transaction_read(pending)) {
                web.send(503,"application/json",
                         "{\"saved\":false,\"error\":\"COMFORT_JOURNAL_UNVERIFIED\"}");
                return;
            }
            const bool same=wants_txn &&
                pending.phase==static_cast<uint8_t>(enevina::cottage::ComfortPhase::SiteCommitted) &&
                pending.mode==comfort_tx.mode &&
                std::fabs(pending.target-comfort_tx.target)<0.001 &&
                pending.profile==comfort_tx.profile &&
                std::fabs(pending.min_c-comfort_tx.min_c)<0.001 &&
                std::fabs(pending.max_c-comfort_tx.max_c)<0.001 &&
                enevina::cottage::comfort_site_matches(pending,previous);
            if(same) {
                // A lost response or failed air POST is retried idempotently.
                web.send(200,"application/json","{\"saved\":true,\"retry\":true}");
                return;
            }
            // A non-Comfort settings POST must never accidentally reapply
            // the in-flight site's comfort band after we roll it back:
            // only an explicit owner compensation payload may cancel it.
            const bool explicit_old_band=!wants_txn &&
                web.hasArg("optimization_profile") &&
                web.hasArg("comfort_min_c") && web.hasArg("comfort_max_c") &&
                enevina::cottage::comfort_old_site_matches(pending,next);
            if(!wants_txn && !explicit_old_band) {
                web.send(409,"application/json",
                         "{\"saved\":false,\"error\":\"COMFORT_RECOVERY_REQUIRED\"}");
                return;
            }
            if(!enevina::cottage::c23_mode_config_is_durable(air) ||
               !enevina::cottage::comfort_old_mode_matches(pending,air) ||
               !site_comfort_transaction_abort_verified(air)) {
                web.send(409,"application/json",
                         "{\"saved\":false,\"error\":\"COMFORT_RECOVERY_REQUIRED\"}");
                return;
            }
        }
        const SiteSettings effective_previous=site_settings_snapshot();
        const bool endpoint_changed=
            strcmp(effective_previous.cn105_url,next.cn105_url)!=0 ||
            strcmp(effective_previous.pump_adapter,next.pump_adapter)!=0;
        if(endpoint_changed && enevina::cottage::uses_verified_lan_enrollment(next.pump_adapter)) {
            web.send(409,"application/json",R"({"saved":false,"error":"PUMP_TEST_REQUIRED"})");
            return;
        }
        if(endpoint_changed && has_enrollment_record) {
            // The serial adapters keep their own setup workflow. Do not retain
            // the former LAN device credentials or its room/meter assignment.
            enevina::cottage::clear_pump_meter_confirmation(next);
        }
        // Durable revocation MUST precede new site commit. Otherwise an
        // immediate reset could reinstate the old pump permission when the
        // user later selects the previous URL again.
        if(endpoint_changed && !cottage_control_revoke_saved_intent()) {
            web.send(500,"application/json",
                     "{\"saved\":false,\"error\":\"CONTROL_NVS\"}");
            return;
        }
        // Durable journal must be written before the new site band or a reset
        // between site+air POSTs could boot with contradictory target/limits.
        if(wants_txn) {
            comfort_tx.previous_profile=static_cast<uint8_t>(effective_previous.profile);
            comfort_tx.previous_setup_step=effective_previous.setup_step;
            comfort_tx.previous_min_c=effective_previous.comfort_min_c;
            comfort_tx.previous_max_c=effective_previous.comfort_max_c;
            comfort_tx.previous_target=comfort_tx.mode==3?
                air.occupied_target_c:air.hold_target_c;
        }
        if(wants_txn && (!enevina::cottage::c23_prepare_comfort_base(air) ||
                         !prepare_comfort_transaction(comfort_tx))) {
            web.send(503,"application/json","{\"saved\":false,\"error\":\"COMFORT_NVS\"}");
            return;
        }
        // Durable first: RAM changes only after NVS accepted the full blob.
        bool site_saved=false;
        if(endpoint_changed && has_enrollment_record) {
            auto record=std::unique_ptr<StoredEnrollment>(new(std::nothrow) StoredEnrollment(enrollment));
            if(record) {
                record->site.settings=next;
                const uint32_t old_epoch=record->pump.epoch;
                record->pump={};
                record->pump.epoch=old_epoch+1;
                if(!record->pump.epoch)record->pump.epoch=1;
                record->room={};
                record->room_configured=false;
                site_saved=persist_enrollment(*record);
                if(site_saved) {
                    xSemaphoreTake(guard,portMAX_DELAY);
                    enrollment=*record;
                    room_temperature={};
                    room_temperature_configured.store(false);
                    pump_epoch.store(enrollment.pump.epoch);
                    xSemaphoreGive(guard);
                }
            }
        } else {
            site_saved=persist(next) && site_persisted_matches(next);
        }
        if(!site_saved) {
            // No air change has been attempted. Recommit the previous site
            // and clear the marker ONLY after NVS verifies the old image.
            if(wants_txn && enevina::cottage::c23_mode_config_is_durable(air))
                site_comfort_transaction_abort_verified(air);
            web.send(500,"application/json","{\"saved\":false,\"error\":\"NVS\"}");
            return;
        }
        if(wants_txn && !site_comfort_transaction_mark_site_committed()) {
            if(enevina::cottage::c23_mode_config_is_durable(air))
                site_comfort_transaction_abort_verified(air);
            web.send(503,"application/json",
                     "{\"saved\":false,\"error\":\"COMFORT_NVS\"}");
            return;
        }
        xSemaphoreTake(guard,portMAX_DELAY);
        // The previous endpoint's NVS authorization was already revoked.
        current=next;
        loaded_from_nvs=true;
        if(endpoint_changed) endpoint_generation.fetch_add(1);
        generation.fetch_add(1);
        xSemaphoreGive(guard);
        // Only weather location changed: keep the CN105 control permission.
        // Persist before updating RAM; the FMI worker invalidates its old
        // cache and immediately schedules a fetch for this location.
        if(strcmp(previous.fmi_latlon,next.fmi_latlon)!=0)
            enevina_firmware::weather_update_location(next.fmi_latlon);
        // Only a changed zone/currency touches the price cache; any other
        // setting (tariff, comfort, sensors) leaves prices untouched.
        if(strcmp(previous.country,next.country)!=0 ||
           strcmp(previous.price_zone,next.price_zone)!=0)
            apply_market_region(next);
        web.send(200,"application/json",endpoint_changed?
            "{\"saved\":true,\"control_disarmed\":true}":"{\"saved\":true}");
    });
}
#endif // COTTAGE_BENCH_MODE
