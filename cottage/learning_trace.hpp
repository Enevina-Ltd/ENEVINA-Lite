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
// The public/rollback-compatible 48 h journal is unchanged. The optimizer
// keeps a separate local validation archive for the existing 14-day evidence
// lifetime. One extra daily batch permits compaction without aging evidence
// earlier than the configured horizon.
inline constexpr size_t learning_validation_capacity=14*96+96;
inline constexpr size_t learning_validation_bytes=learning_validation_capacity*sizeof(LearningTraceRecord);
inline constexpr size_t learning_validation_scratch_capacity=learning_validation_capacity+learning_trace_capacity;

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
inline bool read_learning_trace(FileBackend& file,LearningTraceRecord* out,size_t cap,size_t& used,
                                bool strict=false,size_t file_capacity=learning_trace_capacity) {
    used=0;
    if(!file.exists())return true;
    const size_t bytes=file.size(),count=bytes/sizeof(LearningTraceRecord);
    if(!out || !file_capacity || file_capacity>learning_validation_capacity ||
       bytes>file_capacity*sizeof(LearningTraceRecord) || count>cap ||
       (strict && bytes%sizeof(LearningTraceRecord)))return false;
    if(count && !file.read(0,out,count*sizeof(LearningTraceRecord)))return false;
    for(size_t i=0;i<count;++i) {
        if(!out[i].valid()) {if(strict){used=0;return false;}continue;}
        if(used!=i)out[used]=out[i];
        ++used;
    }
    return used>0 || count==0;
}

// Archive maintenance is optional and entirely local. The current short
// journal is the source of truth for new records. Only exact overlapping
// records may join an older archive, or a gap with provably unchanged
// revision/identity. A clock rollback, conflicting overlap, invalid file,
// or I/O error cannot confer additional validation authority.
inline bool merge_learning_validation(FileBackend& archive,FileBackend& recent,
                                      LearningTraceRecord* out,size_t capacity,
                                      size_t& used,bool allow_persist,
                                      const uint8_t* signed_recovery=nullptr,size_t recovery_bytes=0) {
    used=0;
    if(!out || capacity<learning_validation_scratch_capacity)return false;
    auto* tail=out+learning_validation_capacity;
    size_t nr=0;
    if(!read_learning_trace(recent,tail,learning_trace_capacity,nr,true) || !nr)return false;
    const auto chronological=[](const LearningTraceRecord* rows,size_t n) {
        for(size_t i=1;i<n;++i)if(rows[i].slot_utc<=rows[i-1].slot_utc)return false;
        return true;
    };
    if(!chronological(tail,nr))return false;
    const auto fallback=[&]() {
        std::memmove(out,tail,nr*sizeof(*out));used=nr;return true;
    };
    const bool present=archive.exists();
    size_t na=0;
    bool replace=false;
    // A torn final append must not permanently disable archival. Keep only
    // complete checksum-valid records; unknown schema/interior corruption
    // still fails closed, without overwriting the old file.
    if(present) {
        const size_t bytes=archive.size();
        if(!bytes || bytes>learning_validation_bytes)return fallback();
        na=bytes/sizeof(*out);
        if(!na || !archive.read(0,out,na*sizeof(*out)))return fallback();
        for(size_t i=0;i<na;++i)if(!out[i].valid())return fallback();
        if(!chronological(out,na))return fallback();
        replace=bytes%sizeof(*out)!=0;
    }
    // Optional recovery is compiled into an explicitly signed device
    // migration image, never accepted over a runtime network endpoint.
    // It may only initialize an absent archive. Require a substantial
    // exact local overlap, one identity and an unbroken revision chain.
    if(!present && signed_recovery && recovery_bytes &&
       recovery_bytes<=learning_validation_bytes && recovery_bytes%sizeof(*out)==0) {
        const size_t n=recovery_bytes/sizeof(*out);
        std::memcpy(out,signed_recovery,recovery_bytes);
        bool paired=n>=12 && chronological(out,n);
        for(size_t i=0;paired && i<n;++i) {
            paired=out[i].valid() && out[i].identity==tail[nr-1].identity &&
                (!i || out[i-1].revision_after==out[i].revision_before);
        }
        size_t i=0,j=0,common=0,expected=0;
        while(paired && i<n && j<nr) {
            if(out[i].slot_utc<tail[j].slot_utc){++i;continue;}
            if(out[i].slot_utc>tail[j].slot_utc){++j;continue;}
            paired=std::memcmp(&out[i],&tail[j],sizeof(*out))==0;
            ++common;++i;++j;
        }
        if(paired)for(size_t k=0;k<nr;++k)
            if(tail[k].slot_utc>=out[0].slot_utc && tail[k].slot_utc<=out[n-1].slot_utc)++expected;
        if(paired && common>=12 && common==expected &&
           out[n-1].slot_utc<=tail[nr-1].slot_utc) {
            // Last seed row must be an exact local row, not a future or
            // unobserved endpoint. Replay additionally checks the current
            // primary checkpoint, model epoch and latest revision.
            bool endpoint=false;
            for(size_t k=0;k<nr;++k)
                if(tail[k].slot_utc==out[n-1].slot_utc &&
                   std::memcmp(&tail[k],&out[n-1],sizeof(*out))==0)endpoint=true;
            if(endpoint)na=n;
        }
    }
    size_t first_new=0;
    if(na) {
        if(out[na-1].slot_utc>tail[nr-1].slot_utc)return fallback();
        // Compare every available common timestamp, not just the join.
        size_t i=0,j=0,common=0;
        while(i<na && j<nr) {
            if(out[i].slot_utc<tail[j].slot_utc){++i;continue;}
            if(out[i].slot_utc>tail[j].slot_utc){++j;continue;}
            if(std::memcmp(&out[i],&tail[j],sizeof(*out))!=0)return fallback();
            ++common;++i;++j;
        }
        while(first_new<nr && tail[first_new].slot_utc<=out[na-1].slot_utc)++first_new;
        // The archive must agree with the entire overlapping recent suffix;
        // missing interior records are not silently bridged.
        size_t expected=0;
        for(size_t k=0;k<first_new;++k)if(tail[k].slot_utc>=out[0].slot_utc)++expected;
        if(common!=expected)return fallback();
        if(!common && (out[na-1].identity!=tail[0].identity ||
           out[na-1].revision_after!=tail[0].revision_before)) {
            // A fully newer journal after reset/rollback may seed a new
            // archive; no older unpaired evidence enters that model.
            if(first_new)return fallback();
            na=0;replace=true;
        }
        if(first_new && (!na || tail[first_new-1].slot_utc!=out[na-1].slot_utc))return fallback();
    }
    const size_t added=nr-first_new;
    // Keep at least the latest 14 days of records even during a normal
    // daily compaction. Time/identity/revision gates in replay still apply.
    size_t drop=0;
    if(na+added>learning_validation_capacity)
        drop=na+added-(learning_validation_capacity-96);
    if(drop>na)return fallback();
    if(drop)std::memmove(out,out+drop,(na-drop)*sizeof(*out));
    const size_t retained=na-drop;
    if(added)std::memcpy(out+retained,tail+first_new,added*sizeof(*out));
    const size_t total=retained+added;
    if(!total || total>learning_validation_capacity)return fallback();
    // A transient read-only storage condition must not turn a successfully
    // read, verified archive into unavailable evidence. The next local
    // journal snapshot can repeat the synchronization without double count.
    if(allow_persist && (added || !present || replace)) {
        bool ok=true;
        if(!present || drop || replace) {
            ok=archive.replace_begin();
            for(size_t k=0;ok && k<total;++k) {
                const LearningTraceRecord internal=out[k];
                ok=archive.replace_write(&internal,sizeof(internal));
            }
            if(ok)ok=archive.replace_commit();
            if(!ok)archive.replace_abort();
        } else {
            for(size_t k=retained;ok && k<total;++k) {
                const LearningTraceRecord internal=out[k];
                ok=archive.append(&internal,sizeof(internal));
            }
        }
        // Never rely on records that failed durable write in a future boot.
        // This call may still use the verified current in-memory local inputs.
        (void)ok;
    }
    used=total;
    return true;
}
} // namespace enevina::cottage
