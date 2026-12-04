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
    // A frozen candidate starts prospectively, never backdates its evidence.
    // Retry an unqualified challenger after 48 h; keep a qualified one for
    // paired comparison for up to 14 days. The source continues to learn.
    void consider(const BuildingIdentifier& learner,int64_t now,CalibrationReport& scratch,bool need_energy=false) {
        if(present_[1]) {
            const auto& c=lanes_[role_[1]];
            c.report_into(scratch,now);
            const auto age=now-c.frozen_since();
            if(age<48*3600 || (age<14*86400 && qualify_horizon(scratch,now).slots>=4))return;
        }
        if(present_[0] && learner.revision()==lanes_[role_[0]].revision())return;
        // Retry only after the age gate, and only from sufficiently fresh learning.
        learner.report_into(scratch,now);
        if(scratch.samples<CalibrationLimits::min_samples || scratch.last_sample_utc<=0 ||
           now<scratch.last_sample_utc || now-scratch.last_sample_utc>2*3600 ||
           (need_energy && !scratch.model.electric_trusted))return;
        present_[1]=lanes_[role_[1]].freeze_from(learner);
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
            return qualify_horizon(scratch,now).slots>=4 &&
                (!need_energy || scratch.model.electric_trusted) &&
                scratch.block!=CalibrationBlock::RecentValidationFailed &&
                scratch.block!=CalibrationBlock::ValidationErrorHigh &&
                scratch.block!=CalibrationBlock::ValidationBiasHigh &&
                scratch.block!=CalibrationBlock::ValidationStale;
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
    std::array<unsigned,3> role_{0,1,2};
    std::array<bool,3> present_{false,false,false};
    std::array<Pair,96> pairs_{};
    unsigned pair_count_=0,pair_head_=0;
    uint32_t generation_=0;
};
} // namespace enevina::cottage
