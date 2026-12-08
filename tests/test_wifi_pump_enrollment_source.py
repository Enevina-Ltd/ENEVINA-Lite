"""Run the firmware's confirmed switch and single-key restore with a faulting NVS."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SITE = (ROOT / "firmware/cottage/src/cottage_site_settings.cpp").read_text()
DAIKIN = (ROOT / "firmware/cottage/src/cottage_daikin_service.cpp").read_text()

RECORD = SITE.split("struct Stored {", 1)[1].split("// v3 blobs", 1)[0]
ENROLLMENT = SITE.split("struct StoredEnrollment {", 1)[1].split("bool has_enrollment_record", 1)[0]
STORAGE = SITE.split("bool read_enrollment(", 1)[1].split("bool persist(const SiteSettings& s)", 1)[0]
SWITCH = SITE.split("bool site_confirm_pump(", 1)[1].split("// A marker", 1)[0]
ROOM_DEFAULT = SITE.split("void site_restore_legacy_room_default(", 1)[1].split(
    "SiteSettings site_settings_snapshot()", 1
)[0]
LAN_LINK = DAIKIN.split("struct Link {", 1)[1].split("struct Snapshot", 1)[0]

HARNESS = r'''
#include "cottage/pump_enrollment.hpp"
#include "cottage/nvs_cache_reclaim_policy.hpp"
#include <atomic>
#include <cassert>
#include <memory>
#include <map>
#include <string>
#include <vector>

using namespace enevina::cottage;

constexpr uint32_t kMagic=0x45535431;
constexpr uint16_t kVersion=5;
constexpr char kRoomTemperatureKey[]="room_temp1";
struct Stored {''' + RECORD + r'''
struct StoredEnrollment {''' + ENROLLMENT + r'''
bool has_enrollment_record=false;
bool loaded_from_nvs=false;
std::atomic<uint32_t> generation{0},endpoint_generation{0},pump_epoch{0};
std::atomic<bool> comfort_pending{false},room_temperature_configured{false};
SiteSettings current{};
RoomTemperatureConfig room_temperature{};
bool guard=true;
constexpr int portMAX_DELAY=0;
void xSemaphoreTake(bool,int){}
void xSemaphoreGive(bool){}

std::vector<uint8_t> durable;
bool drop_write=false,drop_readback=false;
struct Preferences {
    bool begin(const char*,bool){return true;}
    size_t getBytesLength(const char* key){
        return std::strcmp(key,kEnrollmentKey)==0?durable.size():0;
    }
    size_t getBytes(const char* key,void* out,size_t length){
        if(drop_readback || getBytesLength(key)!=length)return 0;
        std::memcpy(out,durable.data(),length);return length;
    }
    size_t putBytes(const char* key,const void* bytes,size_t length){
        assert(std::strcmp(key,kEnrollmentKey)==0);
        const auto* begin=static_cast<const uint8_t*>(bytes);
        std::vector<uint8_t> staged(begin,begin+length/2);
        // Model the atomic NVS key contract: until publication, a reboot
        // sees the last complete value even after a partially written blob.
        if(drop_write)return 0;
        staged.insert(staged.end(),begin+length/2,begin+length);
        durable.swap(staged);
        return length;
    }
};
bool acceptable(const SiteSettings& site){return valid_site_settings(site);}
bool erase_disposable_cache(const char*,const char*){return false;}
std::map<std::string,uint64_t> legacy_keys;
bool rollback_key_signature(Preferences&,const char* key,uint64_t& hash){
    const auto it=legacy_keys.find(key);
    hash=it==legacy_keys.end()?0:it->second;
    return true;
}
bool cottage_ota_network_maintenance(){return false;}
bool revoked=false;
bool cottage_control_revoke_saved_intent(){revoked=true;return true;}
namespace enevina_firmware {
struct NetworkBudgetLease {
    NetworkBudgetLease(unsigned,unsigned,unsigned){}
    bool held()const{return true;}
};
}
SiteSettings site_settings_snapshot(){return current;}
RoomTemperatureConfig site_room_temperature_config(){return room_temperature;}
bool site_room_temperature_configured(){return room_temperature_configured.load();}
uint32_t site_settings_endpoint_generation(){return endpoint_generation.load();}
uint32_t cottage_wifi_link_generation(){return 1;}
constexpr int WL_CONNECTED=1;
struct {int status(){return WL_CONNECTED;}} WiFi;
struct Link {''' + LAN_LINK + r'''
bool read_enrollment(''' + STORAGE + r'''
bool site_confirm_pump(''' + SWITCH + r'''
void site_restore_legacy_room_default(''' + ROOM_DEFAULT + r'''
int main(){
    room_temperature={};
    site_restore_legacy_room_default(true);
    assert(room_temperature.source==RoomTemperatureSource::Pump);
    std::strcpy(current.pump_adapter,"midea_lan");
    site_restore_legacy_room_default(true);
    assert(room_temperature.source==RoomTemperatureSource::Ruuvi);
    room_temperature={RoomTemperatureSource::Pump,100};
    room_temperature_configured.store(true);
    site_restore_legacy_room_default(true);
    assert(room_temperature.source==RoomTemperatureSource::Pump && room_temperature.correction_c100==100);
    room_temperature={};
    room_temperature_configured.store(false);
    const uint32_t first=100,second=101;
    // A v4 edit can already be effective at enrollment while v5 survives.
    legacy_keys={{"v5",123},{"v4",234}};
    std::strcpy(current.pump_adapter,"gree_ewpe_lan");
    assert(site_confirm_pump("daikin_local_api",first,&first,sizeof(first),false,nullptr));
    auto owner=enrollment;
    Preferences p;
    StoredEnrollment recovered{};
    assert(read_enrollment(p,recovered) && enrollment_baseline_matches(p,recovered));
    legacy_keys["v4"]=345; // a later rollback edit supersedes the enrollment
    assert(!enrollment_baseline_matches(p,recovered));
    legacy_keys["v4"]=234;
    legacy_keys["v1"]=12; // even a key absent at enrollment is tracked
    assert(!enrollment_baseline_matches(p,recovered));
    legacy_keys.erase("v1");
    assert(enrollment_baseline_matches(p,recovered));
    owner.room={RoomTemperatureSource::Ruuvi,50};
    owner.room_configured=true;
    std::strcpy(owner.site.settings.shelly_url,"http://10.0.0.25");
    owner.site.settings.shelly_scope=ShellyScope::HeatPump;
    assert(persist_enrollment(owner));
    enrollment=owner;current=owner.site.settings;room_temperature=owner.room;
    room_temperature_configured.store(true);
    const Link previous{site_settings_endpoint_generation(),cottage_wifi_link_generation()};
    assert(previous.current());
    const auto old=durable;

    drop_write=true;
    assert(!site_confirm_pump("daikin_local_api",second,&second,sizeof(second),false,nullptr));
    assert(durable==old && previous.current() && revoked);
    assert(current.shelly_scope==ShellyScope::HeatPump && room_temperature.correction_c100==50);
    assert(read_enrollment(p,recovered) && recovered.pump.identity==first);
    assert(recovered.room_configured && recovered.room.correction_c100==50);

    drop_write=false;
    assert(site_confirm_pump("daikin_local_api",second,&second,sizeof(second),false,nullptr));
    assert(!previous.current());
    site_restore_legacy_room_default(true);
    assert(room_temperature.source==RoomTemperatureSource::Pump);
    assert(read_enrollment(p,recovered) && recovered.pump.identity==second);
    assert(recovered.pump.epoch!=owner.pump.epoch && recovered.pump.size==sizeof(second));
    assert(recovered.site.settings.shelly_scope==ShellyScope::Unknown);
    assert(!recovered.room_configured && recovered.room.source==RoomTemperatureSource::Pump);
    assert(recovered.room.correction_c100==0);

    // Loss of the reply after the commit is ambiguous, but the complete
    // old or new record is recoverable. No part of the old configuration
    // can be combined with the new unit.
    drop_readback=true;
    assert(!site_confirm_pump("daikin_local_api",first,&first,sizeof(first),false,nullptr));
    drop_readback=false;
    assert(read_enrollment(p,recovered) && recovered.pump.identity==first);
    assert(recovered.pump.epoch!=owner.pump.epoch && recovered.room.correction_c100==0);

    // Normal re-enrolment of the same legacy unit still uses epoch zero.
    // Edit only the legacy room record, as the previous firmware would.
    durable.clear();enrollment={};has_enrollment_record=false;
    legacy_keys[kRoomTemperatureKey]=101;
    std::strcpy(current.pump_adapter,"daikin_local_api");
    room_temperature={RoomTemperatureSource::Ruuvi,50};
    room_temperature_configured.store(true);
    assert(site_confirm_pump("daikin_local_api",first,&first,sizeof(first),true,nullptr));
    assert(read_enrollment(p,recovered) && recovered.pump.epoch==0);
    legacy_keys[kRoomTemperatureKey]=102;
    assert(enrollment_baseline_matches(p,recovered)); // the site key did not change
    restore_enrollment_room(p,recovered,{RoomTemperatureSource::Pump,-75},true);
    assert(recovered.room.source==RoomTemperatureSource::Pump && recovered.room.correction_c100==-75);
    assert(recovered.legacy_room_baseline==102);
    assert(persist_enrollment(recovered));
    assert(read_enrollment(p,recovered) && recovered.room.correction_c100==-75);

    assert(site_confirm_pump("daikin_local_api",second,&second,sizeof(second),false,nullptr));
    assert(read_enrollment(p,recovered) && recovered.pump.epoch!=0);
    legacy_keys[kRoomTemperatureKey]=103;
    restore_enrollment_room(p,recovered,{RoomTemperatureSource::Ruuvi,250},true);
    assert(!recovered.room_configured && recovered.room.source==RoomTemperatureSource::Pump);
    assert(recovered.room.correction_c100==0);
}
'''


class WifiPumpEnrollment(unittest.TestCase):
    def test_confirm_switch_and_restore_with_interrupted_storage(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "switch.cpp"
            exe = Path(tmp) / "switch"
            src.write_text(HARNESS)
            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17",
                            "-I", str(ROOT), str(src), str(ROOT / "cottage/url_guard.cpp"),
                            "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
