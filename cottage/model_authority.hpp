#pragma once
#include "cottage/building_identification.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <new>

namespace enevina::cottage {

// A transient read/lock/allocation failure is not evidence that a
// previously saved model is absent. Nothing may replace it until a complete
// read (accepted or conclusively rejected) or verified absence.
enum class AuthorityRestoreResult : uint8_t { Retry, Missing, Restored, Rejected };
class AuthorityRestoreGate {
public:
    bool pending() const {return pending_;}
    bool writable() const {return !pending_;}
    void begin() {pending_=true;}
    void reset_epoch_confirmed() {pending_=false;}
    template<class Read> bool attempt(Read read) {
        if(!pending_)return false;
        const auto result=read();
        if(result==AuthorityRestoreResult::Retry)return false;
        pending_=false;
        return true;
    }
private:
    bool pending_=true;
};

// Evidence insufficiency is not a failed predictive test. These reasons
// describe the existing promotion gates, never grant additional authority.
enum class AuthorityEvidence : uint8_t {
    Missing, Ready, Stale, ThermalSamples, ThermalRegimes, ThermalError,
    Physical, ElectricSamples, ElectricHeating, ElectricStale, ElectricError,
    ElectricFit, FullWindowError
};
inline const char* authority_evidence_name(AuthorityEvidence e) {
    switch(e) {
    case AuthorityEvidence::Missing:return "MISSING";
    case AuthorityEvidence::Ready:return "READY";
    case AuthorityEvidence::Stale:return "STALE";
    case AuthorityEvidence::ThermalSamples:return "THERMAL_SAMPLES";
    case AuthorityEvidence::ThermalRegimes:return "THERMAL_REGIMES";
    case AuthorityEvidence::ThermalError:return "THERMAL_ERROR";
    case AuthorityEvidence::Physical:return "PHYSICAL";
    case AuthorityEvidence::ElectricSamples:return "ELECTRIC_SAMPLES";
    case AuthorityEvidence::ElectricHeating:return "ELECTRIC_HEATING";
    case AuthorityEvidence::ElectricStale:return "ELECTRIC_STALE";
    case AuthorityEvidence::ElectricError:return "ELECTRIC_ERROR";
    case AuthorityEvidence::ElectricFit:return "ELECTRIC_FIT";
    case AuthorityEvidence::FullWindowError:return "FULL_WINDOW_ERROR";
    }
    return "UNKNOWN";
}
inline AuthorityEvidence authority_thermal_evidence(const CalibrationReport& r,int64_t now) {
    if(!r.model.plausible || r.state==CalibrationState::Learning ||
       r.state==CalibrationState::NoData)return AuthorityEvidence::Physical;
    if(r.last_sample_utc<=0 || now<r.last_sample_utc || now-r.last_sample_utc>7200)
        return AuthorityEvidence::Stale;
    if(r.block==CalibrationBlock::RecentValidationFailed ||
       r.block==CalibrationBlock::ValidationErrorHigh ||
       r.block==CalibrationBlock::ValidationBiasHigh)return AuthorityEvidence::FullWindowError;
    // Examine both short lanes before returning an insufficiency. A fresh,
    // sufficiently sampled hour can disprove a model even when the 15 min
    // lane lacks heating coverage (or is itself incomplete). A stale or
    // undersampled lane is never evidence of a predictive failure.
    AuthorityEvidence pending=r.block==CalibrationBlock::ValidationStale?
        AuthorityEvidence::Stale:AuthorityEvidence::Ready;
    const auto remember=[&](AuthorityEvidence reason) {
        if(pending==AuthorityEvidence::Ready)pending=reason;
    };
    for(unsigned i=0;i<2;++i) {
        const auto& h=r.horizons[i];
        const unsigned slots=validation_horizon_slots[i],needed=horizon_windows_needed(slots);
        if(h.slots!=slots || h.completed<needed || h.recent.count<needed) {
            remember(AuthorityEvidence::ThermalSamples);
            continue;
        }
        if(h.last_end_utc<=0 || now<h.last_end_utc ||
           now-h.last_end_utc>(slots==1?7200:21600)) {
            remember(AuthorityEvidence::Stale);
            continue;
        }
        if(!identification_detail::horizon_error_ok(h.recent))return AuthorityEvidence::ThermalError;
        const auto& guard=r.short_trace[i];
        if(guard.selected) {
            if((guard.all_replay.count && !identification_detail::horizon_error_ok(guard.all_replay)) ||
               (guard.fresh_replay.count && !identification_detail::horizon_error_ok(guard.fresh_replay)) ||
               (guard.primary.count && !identification_detail::horizon_error_ok(guard.primary)))
                return AuthorityEvidence::ThermalError;
            if(!guard.all_replay.count || !guard.fresh_replay.count)
                remember(AuthorityEvidence::ThermalSamples);
        }
        if(h.heating.count+h.mixed.count<4 || h.cooling.count+h.mixed.count<4)
            remember(AuthorityEvidence::ThermalRegimes);
    }
    if(pending!=AuthorityEvidence::Ready)return pending;
    return qualify_horizon(r,now).slots>=4?AuthorityEvidence::Ready:AuthorityEvidence::ThermalError;
}
inline AuthorityEvidence authority_electric_evidence(const BuildingIdentifier& lane,
                                                     const CalibrationReport& r,int64_t now) {
    if(lane.frozen_electric_count()<12)return AuthorityEvidence::ElectricSamples;
    if(lane.frozen_electric_heat()<4)return AuthorityEvidence::ElectricHeating;
    const auto utc=lane.frozen_electric_utc();
    if(utc<=0 || now<utc || now-utc>7200)return AuthorityEvidence::ElectricStale;
    const double err=lane.frozen_electric_relative_error();
    if(!std::isfinite(err) || err>0.25)return AuthorityEvidence::ElectricError;
    return r.model.electric_trusted?AuthorityEvidence::Ready:AuthorityEvidence::ElectricFit;
}
inline bool authority_failed(AuthorityEvidence e) {
    return e==AuthorityEvidence::ThermalError || e==AuthorityEvidence::Physical ||
        e==AuthorityEvidence::FullWindowError || e==AuthorityEvidence::ElectricError ||
        e==AuthorityEvidence::ElectricFit;
}
inline bool authority_qualified(const BuildingIdentifier& lane,const CalibrationReport& r,
                                int64_t now,bool need_energy) {
    return authority_thermal_evidence(r,now)==AuthorityEvidence::Ready &&
        (!need_energy || authority_electric_evidence(lane,r,now)==AuthorityEvidence::Ready);
}

// Owner-task only. The adaptive learner is deliberately not an authority.
// Each lane contains one immutable vector and only its own post-freeze
// validation. The role indices rotate; no multi-KiB swap on the task stack.
class ModelAuthority {
public:
    explicit ModelAuthority(bool variable=false)
        :lanes_{BuildingIdentifier(variable),BuildingIdentifier(variable),BuildingIdentifier(variable)} {}
    void reset(bool variable) {
        this->~ModelAuthority();new(this) ModelAuthority(variable);
    }
    const BuildingIdentifier* active() const {return present_[0]?&lanes_[role_[0]]:nullptr;}
    const BuildingIdentifier* candidate() const {return present_[1]?&lanes_[role_[1]]:nullptr;}
    const BuildingIdentifier* previous() const {return present_[2]?&lanes_[role_[2]]:nullptr;}
    bool has_state() const {return present_[0] || present_[1] || present_[2];}
    uint32_t generation() const {return generation_;}
    bool binding_current(uint32_t meter,bool incremental,bool base_ready,double watts) const {
        for(unsigned i=0;i<3;++i)if(present_[i]) {
            const auto& lane=lanes_[role_[i]];
            if(!lane.same_meter(meter,incremental) ||
                (incremental && base_ready && !lane.same_baseload(watts)))return false;
        }
        return true;
    }
    // A changed non-authoritative reference cannot revoke an otherwise
    // valid champion. Remove that lane instead; never allow it to promote.
    bool prune_nonactive_baseload(double watts) {
        bool changed=false;
        for(unsigned i=1;i<3;++i)if(present_[i] && !lanes_[role_[i]].same_baseload(watts)) {
            present_[i]=false;lanes_[role_[i]].reset();changed=true;
            if(i==1)clear_pairs();
        }
        return changed;
    }
    void invalidate_binding(bool variable) {reset(variable);}
    void observe(const SlotObservation& o) {
        std::array<bool,3> accepted{};
        for(unsigned i=0;i<3;++i)if(present_[i])
            accepted[i]=lanes_[role_[i]].add(o);
        if(accepted[0] && accepted[1]) {
            TrendPoint a{},b{};
            if(lanes_[role_[0]].trend(&a,1)==1 && lanes_[role_[1]].trend(&b,1)==1 &&
               a.utc==b.utc && a.utc==o.slot_utc+900 && std::isfinite(a.one_step_c) &&
               std::isfinite(b.one_step_c) && std::isfinite(a.measured_c)) {
                const double ea=a.one_step_c-a.measured_c,eb=b.one_step_c-b.measured_c;
                const bool heat=o.heat_requested || o.request_heat_fraction>0 ||
                    o.transition_before_fraction>0;
                pairs_[pair_head_]={ea,eb,heat};
                pair_head_=(pair_head_+1)%pairs_.size();
                pair_count_=std::min<unsigned>(pair_count_+1,pairs_.size());
            }
        }
    }
    void replay(uint32_t identity,const LearningTraceRecord* trace,size_t used,int64_t now) {
        for(unsigned i=0;i<3;++i)if(present_[i])
            lanes_[role_[i]].refresh_short_trace(identity,trace,used,now);
    }
    void clear_replay() {
        for(unsigned i=0;i<3;++i)if(present_[i])lanes_[role_[i]].clear_short_trace();
    }
    // Replace only after a failed, sufficiently observed test, or a fresh
    // challenger is useful to compare against a healthy champion. Sparse
    // measurements and stale input do not spend a candidate's lifetime.
    // Stage a replacement outside the three role lanes: a failed freeze
    // must not erase the existing candidate or its accumulated evidence.
    void consider(const BuildingIdentifier& learner,int64_t now,CalibrationReport& scratch,bool need_energy=false) {
        if(present_[1]) {
            const auto& c=lanes_[role_[1]];
            if(learner.revision()==c.revision())return;
            c.report_into(scratch,now);
            const auto thermal=authority_thermal_evidence(scratch,now);
            const auto electric=need_energy?authority_electric_evidence(c,scratch,now):AuthorityEvidence::Ready;
            const bool failed=authority_failed(thermal) || authority_failed(electric);
            // A qualified candidate must first be offered promotion. If a
            // healthy champion remains superior, periodically refresh the
            // challenger, not the current control authority.
            const auto candidate_leads=qualify_horizon(scratch,now).slots;
            const double candidate_hour=scratch.horizons[1].recent.rms_c;
            bool comparison_complete=false;
            if(thermal==AuthorityEvidence::Ready && electric==AuthorityEvidence::Ready &&
               present_[0] && pair_count_>=48 && paired_coverage() &&
               now-c.frozen_since()>=48*3600) {
                const auto& active=lanes_[role_[0]];
                active.report_into(scratch,now);
                // Keep a candidate eligible for promotion if the current
                // model is not qualified or a promotion save must be retried.
                comparison_complete=authority_qualified(active,scratch,now,need_energy) &&
                    !(candidate_leads>=qualify_horizon(scratch,now).slots &&
                      candidate_hour<=scratch.horizons[1].recent.rms_c+0.02 &&
                      paired_improved());
            }
            if(!failed && !comparison_complete)return;
        }
        if(present_[0] && learner.revision()==lanes_[role_[0]].revision())return;
        learner.report_into(scratch,now);
        if(scratch.samples<CalibrationLimits::min_samples || scratch.last_sample_utc<=0 ||
           now<scratch.last_sample_utc || now-scratch.last_sample_utc>2*3600 ||
           (need_energy && !scratch.model.electric_trusted))return;
        // The extra lane is private scratch, never persisted or authorized.
        // On ESP32 the owner constructs the entire authority in PSRAM.
        if(!replacement_.freeze_from(learner))return;
        lanes_[role_[1]]=replacement_;
        replacement_.reset();
        present_[1]=true;
        clear_pairs();
    }
    // Promote only a fully independent, physically plausible short-horizon
    // certificate. If the current champion remains qualified, compare on
    // the same measured quarter endpoints and require a material improvement.
    // A persist callback writes the prospective roles atomically BEFORE
    // the new authority is allowed to command. On failure retain old roles.
    template<class Persist> bool advance(int64_t now,bool need_energy,CalibrationReport& scratch,Persist persist) {
        const auto qualified=[&](unsigned role) {
            if(!present_[role])return false;
            lanes_[role_[role]].report_into(scratch,now);
            return authority_qualified(lanes_[role_[role]],scratch,now,need_energy);
        };
        const bool current_ok=qualified(0);
        const unsigned current_leads=current_ok?qualify_horizon(scratch,now).slots:0;
        const double current_hour=current_ok?scratch.horizons[1].recent.rms_c:0;
        const bool next_ok=qualified(1);
        const unsigned next_leads=next_ok?qualify_horizon(scratch,now).slots:0;
        const bool improved=next_ok && current_ok && pair_count_>=48 &&
            next_leads>=current_leads && scratch.horizons[1].recent.rms_c<=current_hour+0.02 &&
            paired_improved();
        if(next_ok && (!current_ok || improved)) {
            const auto old_role=role_;const auto old_present=present_;const auto old_gen=generation_;
            role_={old_role[1],old_role[2],old_role[0]};
            present_={true,false,old_present[0]};
            ++generation_;
            if(!persist(*this)){role_=old_role;present_=old_present;generation_=old_gen;return false;}
            lanes_[role_[1]].reset();clear_pairs();return true;
        }
        if(!current_ok && qualified(2)) {
            const auto old_gen=generation_;std::swap(role_[0],role_[2]);
            std::swap(present_[0],present_[2]);++generation_;
            if(!persist(*this)) {
                std::swap(role_[0],role_[2]);std::swap(present_[0],present_[2]);generation_=old_gen;
                return false;
            }
            clear_pairs();return true;
        }
        return false;
    }
    static constexpr size_t blob_capacity=3*BuildingIdentifier::frozen_blob_capacity+64;
    bool save(uint32_t identity,uint8_t* out,size_t cap,size_t& used) const {
        used=0;
        if(!identity || !out || cap<blob_capacity)return false;
        Header h{};h.identity=identity;h.generation=generation_;
        size_t pos=sizeof(h);
        for(unsigned i=0;i<3;++i)if(present_[i]) {
            size_t n=0;
            if(!lanes_[role_[i]].save_frozen(identity,out+pos,cap-pos-8,n))return false;
            h.bytes[i]=static_cast<uint32_t>(n);pos+=n;
        }
        std::memcpy(out,&h,sizeof(h));
        const uint64_t hash=BuildingIdentifier::checkpoint_fingerprint(out,pos);
        std::memcpy(out+pos,&hash,8);used=pos+8;return true;
    }
    bool load(uint32_t identity,const uint8_t* in,size_t size) {
        if(!identity || !in || size<sizeof(Header)+8 || size>blob_capacity)return false;
        Header h{};std::memcpy(&h,in,sizeof(h));
        uint64_t hash=0;std::memcpy(&hash,in+size-8,8);
        if(h.magic!=0x454E4131u || h.version!=1 || h.identity!=identity || h.reserved ||
           hash!=BuildingIdentifier::checkpoint_fingerprint(in,size-8))return false;
        size_t expected=sizeof(h)+8;
        for(auto n:h.bytes){if(n>BuildingIdentifier::frozen_blob_capacity)return false;expected+=n;}
        if(expected!=size || (h.bytes[0] && !h.generation) || (h.bytes[2] && !h.bytes[0]))return false;
        const bool variable=lanes_[0].variable_setpoints();
        reset(variable);
        size_t pos=sizeof(h);
        for(unsigned i=0;i<3;++i)if(h.bytes[i]) {
            if(!lanes_[i].load_frozen(identity,in+pos,h.bytes[i])){reset(variable);return false;}
            present_[i]=true;pos+=h.bytes[i];
        }
        generation_=h.generation;
        // Paired comparison is intentionally not resurrected from a previous
        // process. A replacement must earn fresh, paired comparisons.
        return true;
    }
private:
    struct Header {
        uint32_t magic=0x454E4131u,version=1,identity=0,generation=0;
        uint32_t bytes[3]{},reserved=0;
    };
    struct Pair {double current=0,candidate=0;bool heat=false;};
    bool paired_coverage() const {
        unsigned heat=0,off=0;
        for(unsigned i=0;i<pair_count_;++i)(pairs_[i].heat?heat:off)++;
        return heat>=4 && off>=12;
    }
    bool paired_improved() const {
        double a=0,b=0,ba=0,bb=0,regime_a[2]{},regime_b[2]{};
        unsigned n[2]{};
        for(unsigned i=0;i<pair_count_;++i) {
            const auto& p=pairs_[i];const unsigned k=p.heat?1:0;
            a+=p.current*p.current;b+=p.candidate*p.candidate;
            ba+=p.current;bb+=p.candidate;
            regime_a[k]+=p.current*p.current;regime_b[k]+=p.candidate*p.candidate;++n[k];
        }
        // Both actual heating and cooling must be represented. Aggregate
        // improvement from a long cheap OFF period must not hide a regression
        // in heating response or vice versa.
        if(n[0]<12 || n[1]<4)return false;
        for(unsigned k=0;k<2;++k)
            if(std::sqrt(regime_b[k]/n[k])>std::sqrt(regime_a[k]/n[k])+0.02)return false;
        return a>0 && b<=0.81*a && std::fabs(bb)<=std::fabs(ba)+0.02*pair_count_;
    }
    void clear_pairs(){pair_count_=pair_head_=0;}
    std::array<BuildingIdentifier,3> lanes_;
    BuildingIdentifier replacement_;
    std::array<unsigned,3> role_{0,1,2};
    std::array<bool,3> present_{false,false,false};
    std::array<Pair,96> pairs_{};
    unsigned pair_count_=0,pair_head_=0;
    uint32_t generation_=0;
};
} // namespace enevina::cottage
