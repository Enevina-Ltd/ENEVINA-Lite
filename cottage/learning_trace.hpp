#pragma once
// Bounded, read-only replay evidence for the actual identifier input.
// Little-endian binary schema. The owner task may reconstruct short
// validation only from the local journal with matching checkpoint anchors.
// The HTTP export remains read-only; there is no remote import path.
// Exact doubles and pre-update coefficients, not rounded dashboard means.
#include "cottage/building_identification.hpp"
#include "cottage/history_persist.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace enevina::cottage {
struct LearningTraceRecord {
    uint32_t magic=0x31524c45u,version=1,identity=0,flags=0;
    uint32_t revision_before=0,revision_after=0,reason=0,transitions=0;
    int64_t slot_utc=0,room_begin_utc=0,room_end_utc=0;
    int64_t request_begin_utc=0,request_end_utc=0,weather_fetched_utc=0;
    int64_t meter_begin_utc=0,meter_end_utc=0,previous_slot_utc=0;
    uint64_t request_begin_ms=0,request_end_ms=0;
    double indoor_start_c=0,indoor_end_c=0,outdoor_c=0,electric_kwh=0,setpoint_c=0;
    double transition_before_fraction=-1,request_heat_fraction=-1,request_timing_uncertainty_fraction=0;
    double meter_begin_wh=0,meter_end_wh=0,base_begin_w=0,base_end_w=0;
    double thermal_before[6]{},electric_before[4]{};
    uint64_t fingerprint=0;

    void set_observation(const SlotObservation& o) {
        slot_utc=o.slot_utc;
        flags=uint32_t(o.indoor_valid) | (uint32_t(o.outdoor_valid)<<1) |
            (uint32_t(o.heat_valid)<<2) | (uint32_t(o.heat_requested)<<3) |
            (uint32_t(o.in_model_domain)<<4) | (uint32_t(o.electric_valid)<<5) |
            (uint32_t(o.meter_pump_only)<<6) | (uint32_t(o.defrost_observed)<<7) |
            (uint32_t(o.meter_incremental)<<8) | (uint32_t(o.request_initial_heat)<<9) |
            (uint32_t(o.request_initial_stable)<<10);
        transitions=uint32_t(o.request_starts)|(uint32_t(o.request_stops)<<8);
        indoor_start_c=o.indoor_start_c;indoor_end_c=o.indoor_end_c;outdoor_c=o.outdoor_c;
        electric_kwh=o.electric_kwh;setpoint_c=o.setpoint_c;
        transition_before_fraction=o.transition_before_fraction;
        request_heat_fraction=o.request_heat_fraction;
        request_timing_uncertainty_fraction=o.request_timing_uncertainty_fraction;
    }
    SlotObservation observation()const {
        SlotObservation o{};
        o.slot_utc=slot_utc;
        o.indoor_valid=flags&1;o.outdoor_valid=flags&2;o.heat_valid=flags&4;
        o.heat_requested=flags&8;o.in_model_domain=flags&16;o.electric_valid=flags&32;
        o.meter_pump_only=flags&64;o.defrost_observed=flags&128;o.meter_incremental=flags&256;
        o.request_initial_heat=flags&512;o.request_initial_stable=flags&1024;
        o.request_starts=transitions&255;o.request_stops=(transitions>>8)&255;
        o.indoor_start_c=indoor_start_c;o.indoor_end_c=indoor_end_c;o.outdoor_c=outdoor_c;
        o.electric_kwh=electric_kwh;o.setpoint_c=setpoint_c;
        o.transition_before_fraction=transition_before_fraction;
        o.request_heat_fraction=request_heat_fraction;
        o.request_timing_uncertainty_fraction=request_timing_uncertainty_fraction;
        return o;
    }
    void set_previous_mode(int heat) {
        flags=(flags&~(3u<<11)) | (heat<0?0u:(1u<<11)|(uint32_t(heat!=0)<<12));
    }
    void set_variable_setpoints(bool variable) {flags=(flags&~(1u<<13))|(uint32_t(variable)<<13);}
    int previous_mode()const {return (flags&(1u<<11))?int((flags>>12)&1):-1;}
    uint64_t hash()const {
        uint64_t h=14695981039346656037ull;
        const auto* bytes=reinterpret_cast<const uint8_t*>(this);
        for(size_t i=0;i<offsetof(LearningTraceRecord,fingerprint);++i){h^=bytes[i];h*=1099511628211ull;}
        return h;
    }
    void seal(){fingerprint=hash();}
    bool valid()const {
        return magic==0x31524c45u && version==1 && identity!=0 && slot_utc>0 &&
            slot_utc%900==0 && !(flags&~16383u) && !(transitions&~65535u) &&
            reason<=static_cast<uint32_t>(LearningObservation::DefrostObserved) &&
            fingerprint==hash();
    }
};
static_assert(std::is_trivially_copyable<LearningTraceRecord>::value,"trace record");
static_assert(sizeof(double)==8 && offsetof(LearningTraceRecord,fingerprint)==296 &&
              sizeof(LearningTraceRecord)==304,"trace schema layout");
inline constexpr size_t learning_trace_capacity=192; // at most 48 h of quarter records
inline constexpr size_t learning_trace_bytes=learning_trace_capacity*sizeof(LearningTraceRecord);
// Append one small record per closed slot. Atomic compaction retains the
// valid prefix after a torn tail and bounded recent records at capacity.
// Never overwrite an unknown schema or treat an I/O failure as absence.
inline bool append_learning_trace(FileBackend& file,const LearningTraceRecord& record) {
    if(!record.valid())return false;
    const size_t bytes=file.exists()?file.size():0;
    if(bytes>learning_trace_bytes)return false;
    const size_t count=bytes/sizeof(record);
    LearningTraceRecord old{};
    bool repair=bytes%sizeof(record)!=0 || count==learning_trace_capacity;
    if(count) {
        if(!file.read((count-1)*sizeof(record),&old,sizeof(old)))return false;
        repair=repair || !old.valid();
    }
    if(!repair)return file.append(&record,sizeof(record));
    size_t good=0;
    for(;good<count;++good) {
        if(!file.read(good*sizeof(record),&old,sizeof(old)))return false;
        if(!old.valid()) {
            if(good==0 && (old.magic!=record.magic || old.version!=record.version))return false;
            break;
        }
    }
    const size_t keep=std::min(good,learning_trace_capacity-16);
    if(!file.replace_begin())return false;
    for(size_t i=good-keep;i<good;++i)
        if(!file.read(i*sizeof(record),&old,sizeof(old)) || !old.valid() ||
           !file.replace_write(&old,sizeof(old))) {file.replace_abort();return false;}
    if(!file.replace_write(&record,sizeof(record)) || !file.replace_commit()) {
        file.replace_abort();return false;
    }
    return file.size()==(keep+1)*sizeof(record);
}
// Export only complete integrity-checked records. No interpolation or replay
// across gaps. Caller owns the bounded PSRAM output.
inline bool read_learning_trace(FileBackend& file,LearningTraceRecord* out,size_t cap,size_t& used,bool strict=false) {
    used=0;
    if(!file.exists())return true;
    const size_t bytes=file.size(),count=bytes/sizeof(LearningTraceRecord);
    if(!out || bytes>learning_trace_bytes || count>cap ||
       (strict && bytes%sizeof(LearningTraceRecord)))return false;
    if(count && !file.read(0,out,count*sizeof(LearningTraceRecord)))return false;
    for(size_t i=0;i<count;++i) {
        if(!out[i].valid()) {if(strict){used=0;return false;}continue;}
        if(used!=i)out[used]=out[i];
        ++used;
    }
    return used>0 || count==0;
}
} // namespace enevina::cottage
