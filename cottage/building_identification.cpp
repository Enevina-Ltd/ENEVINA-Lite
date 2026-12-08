#include <bitset>
#include "cottage/building_identification.hpp"
#include "cottage/learning_trace.hpp"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <new>

namespace enevina::cottage {
// Named (not anonymous): firmware/cottage/src/core.cpp is a unity build.
namespace identification_detail {
constexpr double thermal_lambda=0.9995;   // ~21-day memory at 15-min slots
constexpr double electric_lambda=0.999;   // ~10 days
constexpr double prior_p=10.0;
constexpr double max_trace=1.0e5;
constexpr double nan=std::numeric_limits<double>::quiet_NaN();
bool id_finite(double x) {return std::isfinite(x);}

template<size_t N> void rls_init(RlsState<N>& r,const double* theta0,double p0) {
    r=RlsState<N>{};
    for(size_t i=0;i<N;++i) {
        r.theta[i]=theta0?theta0[i]:0.0;
        for(size_t j=0;j<N;++j) r.p[i][j]=i==j?p0:0.0;
    }
}
template<size_t N> double rls_dot(const RlsState<N>& r,const double* phi) {
    double s=0;
    for(size_t i=0;i<N;++i) s+=r.theta[i]*phi[i];
    return s;
}
// Standard exponentially-weighted RLS with symmetrisation and a covariance
// trace cap (anti-windup when a direction is not excited for days).
template<size_t N> bool rls_update(RlsState<N>& r,const double* phi,double y,
                                   double lambda,bool reject_outliers,double extra_variance=0) {
    double pphi[N]{};
    for(size_t i=0;i<N;++i) for(size_t j=0;j<N;++j) pphi[i]+=r.p[i][j]*phi[j];
    // Extra uncertainty is in response units. Interpret the known request
    // bracket as a bounded error; downweight imprecise duty observations
    // instead of treating their midpoint as exact.
    const double noise_scale=1.0+std::max(0.,extra_variance)/std::max(0.0025,r.residual_var);
    const double measurement=lambda*noise_scale;
    double denom=measurement;
    for(size_t i=0;i<N;++i) denom+=phi[i]*pphi[i];
    if(!id_finite(denom) || denom<=0) return false;
    const double e=y-rls_dot(r,phi);
    if(reject_outliers && r.updates>=96 && r.residual_var>0) {
        const double sigma=std::sqrt(r.residual_var*(1.0+std::max(0.,denom-measurement))+std::max(0.,extra_variance));
        if(std::fabs(e)>std::max(0.6,6.0*sigma)) {r.outliers++;return false;}
    }
    double k[N];
    for(size_t i=0;i<N;++i) k[i]=pphi[i]/denom;
    double theta[N];
    for(size_t i=0;i<N;++i) theta[i]=r.theta[i]+k[i]*e;
    double p[N][N];
    double trace=0;
    for(size_t i=0;i<N;++i) for(size_t j=0;j<N;++j)
        p[i][j]=(r.p[i][j]-k[i]*pphi[j])/lambda;
    for(size_t i=0;i<N;++i) for(size_t j=i+1;j<N;++j) {
        const double m=0.5*(p[i][j]+p[j][i]);p[i][j]=p[j][i]=m;
    }
    for(size_t i=0;i<N;++i) {
        if(!(p[i][i]>0) || !id_finite(p[i][i]) || !id_finite(theta[i])) return false;
        trace+=p[i][i];
    }
    const double scale=trace>max_trace?max_trace/trace:1.0;
    for(size_t i=0;i<N;++i) {
        r.theta[i]=theta[i];
        for(size_t j=0;j<N;++j) r.p[i][j]=p[i][j]*scale;
    }
    const double post=y-rls_dot(r,phi);
    r.updates++;
    const double alpha=std::max(1.0/r.updates,0.01);
    r.residual_var=(1.0-alpha)*r.residual_var+alpha*post*post;
    return true;
}
uint32_t id_crc32(const uint8_t* d,size_t n) {
    uint32_t c=0xFFFFFFFFu;
    for(size_t i=0;i<n;++i) {
        c^=d[i];
        for(int k=0;k<8;++k) c=(c>>1)^(0xEDB88320u&(0u-(c&1u)));
    }
    return ~c;
}
} // namespace identification_detail
using namespace identification_detail;

const char* calibration_state_name(CalibrationState s) {
    switch(s) {
    case CalibrationState::NoData:return "NO_DATA";
    case CalibrationState::Learning:return "LEARNING";
    case CalibrationState::Validating:return "VALIDATING";
    case CalibrationState::Calibrated:return "CALIBRATED";
    case CalibrationState::Degraded:return "DEGRADED";
    }
    return "UNKNOWN";
}
const char* calibration_block_name(CalibrationBlock b) {
    switch(b) {
    case CalibrationBlock::None:return "NONE";
    case CalibrationBlock::TooFewSamples:return "TOO_FEW_SAMPLES";
    case CalibrationBlock::NeedHeatingSlots:return "NEED_HEATING_SLOTS";
    case CalibrationBlock::NeedOffSlots:return "NEED_OFF_SLOTS";
    case CalibrationBlock::NeedSwitches:return "NEED_SWITCHES";
    case CalibrationBlock::ParametersImplausible:return "PARAMETERS_IMPLAUSIBLE";
    case CalibrationBlock::ParametersUncertain:return "PARAMETERS_UNCERTAIN";
    case CalibrationBlock::NeedValidationWindows:return "NEED_VALIDATION_WINDOWS";
    case CalibrationBlock::ValidationErrorHigh:return "VALIDATION_ERROR_HIGH";
    case CalibrationBlock::ValidationBiasHigh:return "VALIDATION_BIAS_HIGH";
    case CalibrationBlock::RecentValidationFailed:return "RECENT_VALIDATION_FAILED";
    case CalibrationBlock::ValidationStale:return "VALIDATION_STALE";
    }
    return "UNKNOWN";
}

const char* learning_observation_name(LearningObservation s) {
    switch(s) {
    case LearningObservation::None:return "NONE";
    case LearningObservation::Accepted:return "ACCEPTED";
    case LearningObservation::NeedPrevious:return "NEED_PREVIOUS";
    case LearningObservation::RoomInvalid:return "ROOM_INVALID";
    case LearningObservation::OutdoorInvalid:return "OUTDOOR_INVALID";
    case LearningObservation::RequestInvalid:return "REQUEST_INVALID";
    case LearningObservation::OutsideDomain:return "OUTSIDE_DOMAIN";
    case LearningObservation::InvalidTransition:return "INVALID_TRANSITION";
    case LearningObservation::NumericalReject:return "NUMERICAL_REJECT";
    case LearningObservation::DefrostObserved:return "DEFROST_OBSERVED";
    }
    return "NONE";
}

bool valid_comfort_limits_for_mpc(const ComfortLimits& l) {
    const auto ok=[](double v){
        return v==0 || (id_finite(v) && v>=5.0 && v<=26.0 &&
                        std::fabs(v*2.0-std::round(v*2.0))<1e-9);
    };
    if(!ok(l.min_c) || !ok(l.max_c)) return false;
    return l.min_c==0 || l.max_c==0 || l.max_c-l.min_c>=1.0;
}

bool mpc_comfort_band(double target_c,ComfortBand& out,const ComfortLimits& limits,
                      bool variable_setpoints,bool maintenance_storage) {
    out=ComfortBand{};
    if(!id_finite(target_c) || !valid_comfort_limits_for_mpc(limits) ||
       (variable_setpoints && target_c>26)) return false;
    // Same lower edge as the thermostat/price controller (target - 0.5).
    // HEAT 16 C / OFF physics are only valid up to 15.8 C indoors.
    double lower=std::max(5.0,target_c-0.5);
    double upper=variable_setpoints?target_c+0.5:
        maintenance_storage?15.8:std::min(15.8,target_c+1.0);
    // The owner's limits are HARD: they can only tighten the band. A limit
    // that is not at least 0.5 C beyond the target on its own side (the
    // thermostat deadband) is contradictory, not a limit to be ignored.
    if(limits.min_c>0) {
        if(limits.min_c>target_c-0.5+1e-9) return false;
        // A low-temperature maintenance target is not its hard floor.
        // Use an explicitly configured minimum in the monetary MPC too.
        lower=(variable_setpoints || maintenance_storage)?limits.min_c:std::max(lower,limits.min_c);
    }
    if(limits.max_c>0) {
        if(limits.max_c<target_c+0.5-1e-9) return false;
        upper=variable_setpoints?limits.max_c:std::min(upper,maintenance_storage?
            std::max(target_c+0.5,limits.max_c-0.75):limits.max_c);
    }
    if(target_c<5.0 || upper-lower<0.8) return false;
    out.target_c=target_c;out.lower_c=lower;out.upper_c=upper;
    return true;
}

BuildingIdentifier::BuildingIdentifier(bool variable_setpoints)
    : variable_setpoints_(variable_setpoints) {
    // Members are initialized directly at their destination (PSRAM on ESP).
    // Weak generic prior: 30 h time constant, no heating lift known.
    const double thermal0[thermal_n]={std::exp(-slot_hours/30.0),0,0,0,0,0};
    rls_init(thermal_,thermal0,prior_p);
    rls_init(electric_,nullptr,prior_p);
}

void BuildingIdentifier::reset() {
    // Do not create a full BuildingIdentifier temporary on the task stack.
    // In-place reconstruction also clears all transient validation/trend data.
    const bool variable=variable_setpoints_;
    this->~BuildingIdentifier();
    new(this) BuildingIdentifier(variable);
}

bool BuildingIdentifier::freeze_from(const BuildingIdentifier& source) {
    if(&source==this || source.frozen() || source.last_sample_utc_<=0 ||
       source.samples_<CalibrationLimits::min_samples ||
       source.heating_<CalibrationLimits::min_heating || source.off_<CalibrationLimits::min_off ||
       source.starts_<CalibrationLimits::min_starts || source.stops_<CalibrationLimits::min_stops) return false;
    *this=source;
    // A small excursion of an uncertain fitted heating response can be
    // projected onto the existing physical domain without modifying the
    // adaptive fit. Never turn a severely inconsistent model into a
    // qualified one: the projection must be within 2 standard deviations
    // of the fitted heating response at BOTH ends, and must subsequently
    // pass independent observations. No constraint is relaxed.
    const double a=thermal_.theta[0],om=1.0-a;
    if(!(a>0 && a<1)) {reset();return false;}
    const double endpoints[2]={outdoor_min_,outdoor_max_};
    for(double to:endpoints) {
        const double g=(thermal_.theta[1]+thermal_.theta[2]*to)/om;
        const double v=thermal_.residual_var*(thermal_.p[1][1]+2*to*thermal_.p[1][2]+to*to*thermal_.p[2][2]);
        const double excess=std::max(0.,g-CalibrationLimits::max_lift_k);
        if(!id_finite(g) || g<CalibrationLimits::min_lift_k || !id_finite(v) || (excess>0 && (v<=0 || excess*om>2*std::sqrt(v)))) {
            reset();return false;
        }
    }
    for(unsigned pass=0;pass<16;++pass)for(double to:endpoints) {
        const double h=thermal_.theta[1]+thermal_.theta[2]*to;
        const double target=std::min(h,(CalibrationLimits::max_lift_k-1e-6)*om);
        const double v1=thermal_.p[1][1]+to*thermal_.p[1][2];
        const double v2=thermal_.p[2][1]+to*thermal_.p[2][2],v=v1+to*v2;
        if(h!=target) {
            if(!(v>0) || !id_finite(v)) {reset();return false;}
            thermal_.theta[1]+=(target-h)*v1/v;
            thermal_.theta[2]+=(target-h)*v2/v;
        }
    }
    for(double to:endpoints) {
        const double change=thermal_.theta[1]+thermal_.theta[2]*to-
            (source.thermal_.theta[1]+source.thermal_.theta[2]*to);
        const double v=source.thermal_.residual_var*(source.thermal_.p[1][1]+
            2*to*source.thermal_.p[1][2]+to*to*source.thermal_.p[2][2]);
        if(!id_finite(change) || !id_finite(v) ||
           std::fabs(change)>2*std::sqrt(std::max(0.,v))+1e-10) {reset();return false;}
    }
    if(!estimate().plausible) {reset();return false;}
    frozen_since_=source.last_sample_utc_+900;
    frozen_electric_utc_=0;frozen_electric_count_=frozen_electric_heat_=0;
    frozen_electric_sq_=frozen_electric_err_sq_=0;
    ring_count_=ring_head_=window_count_=windows_aborted_=0;
    window_active_=false;was_calibrated_=false;
    clear_horizons();
    clear_short_trace();
    trend_count_=trend_head_=0;
    refresh_state();
    if(!learning_ok_) {reset();return false;}
    return true;
}

bool BuildingIdentifier::same_baseload(double watts) const {
    return !electric_incremental_ || (baseload_reference_w_>=0 && id_finite(watts) &&
        std::fabs(watts-baseload_reference_w_)<=std::max(25.0,0.15*baseload_reference_w_));
}

void BuildingIdentifier::select_electric_meter(uint32_t identity,bool incremental) {
    if(frozen())return; // authority invalidates a changed binding; never refit it
    incremental=identity!=0 && incremental;
    if(identity==electric_meter_identity_ && incremental==electric_incremental_)return;
    electric_meter_identity_=identity;
    electric_incremental_=incremental;
    baseload_reference_w_=-1;
    rls_init(electric_,nullptr,prior_p);
    elec_err_sq_=0;elec_sq_=0;elec_on_=0;
    revision_++;
}
bool BuildingIdentifier::note_baseload_regime(double watts) {
    if(frozen())return false;
    if(!electric_incremental_ || !id_finite(watts) || watts<0 || watts>20000)return false;
    if(baseload_reference_w_>=0 &&
       std::fabs(watts-baseload_reference_w_)<=std::max(25.0,0.15*baseload_reference_w_))
        return false;
    baseload_reference_w_=watts;
    // The constant gain is estimated from measured room response. A
    // material shift in background load invalidates validation, not the
    // already measured building time constant or heating response.
    for(size_t i=0;i<thermal_n;++i)thermal_.p[5][i]=thermal_.p[i][5]=0;
    thermal_.p[5][5]=prior_p;
    ring_count_=ring_head_=window_count_=0;
    window_active_=false;learning_ok_=false;was_calibrated_=false;
    clear_horizons();
    prev_heat_=-1;
    rls_init(electric_,nullptr,prior_p);
    elec_err_sq_=0;elec_sq_=0;elec_on_=0;
    ++revision_;
    refresh_state();
    return true;
}

void BuildingIdentifier::set_prior(double tau_h,double lift_k,double weight) {
    if(frozen())return;
    if(!id_finite(tau_h) || tau_h<=0.5 || !id_finite(lift_k) || !id_finite(weight) || weight<=0)
        return;
    const double a=std::exp(-slot_hours/tau_h);
    thermal_.theta[0]=a;
    thermal_.theta[1]=lift_k*(1.0-a);
    const double p=std::clamp(1.0/weight,1e-6,prior_p);
    for(size_t i=0;i<2;++i) thermal_.p[i][i]=p;
}

void BuildingIdentifier::push_trend(int64_t utc,double measured,double one_step,double open_loop) {
    TrendPoint t{};
    t.utc=utc;
    t.measured_c=static_cast<float>(measured);
    t.one_step_c=static_cast<float>(one_step);
    t.open_loop_c=static_cast<float>(open_loop);
    trend_[trend_head_]=t;
    trend_head_=(trend_head_+1)%trend_slots;
    trend_count_=std::min<uint32_t>(trend_count_+1,trend_slots);
}

size_t BuildingIdentifier::trend(TrendPoint* out,size_t capacity) const {
    if(!out) return 0;
    const size_t n=std::min<size_t>(trend_count_,capacity);
    const size_t first=(trend_head_+trend_slots-trend_count_)%trend_slots;
    const size_t skip=trend_count_-n;
    for(size_t i=0;i<n;++i) out[i]=trend_[(first+skip+i)%trend_slots];
    return n;
}

namespace {
constexpr double residential_thermostat_band_c=1.0;
}
double BuildingIdentifier::heat_demand(const SlotObservation& o,double indoor_c) const {
    return variable_setpoints_?
        std::clamp((o.setpoint_c-indoor_c)/residential_thermostat_band_c,0.0,1.0):1.0;
}
double BuildingIdentifier::requested_heat_fraction(const SlotObservation& o,double indoor_c) const {
    const double f=o.transition_before_fraction;
    const double duty=o.request_heat_fraction>=0?o.request_heat_fraction:f<0?(o.heat_requested?1.0:0.0):(o.heat_requested?1.0-f:f);
    return duty>0?duty*heat_demand(o,indoor_c):0.0;
}

void BuildingIdentifier::abort_horizons() {
    for(auto& h:horizons_) {
        for(auto& f:h.active) {
            if(f.progress)++h.aborted;
            f.progress=0;f.next_utc=0;
        }
        h.last_start_utc=0;
    }
}
void BuildingIdentifier::clear_horizons() {
    // No full object temporary on the ESP task stack.
    for(auto& h:horizons_)new(&h) HorizonState{};
    clear_short_trace();
}
void BuildingIdentifier::retain_horizon_sample(HorizonState& h,const HorizonSample& sample) {
    // At most a quarter of the existing storage is reserved for each
    // request regime (mixed windows can satisfy both). This retains at
    // least the latest half of all independent endpoints. No extra
    // checkpoint bytes, no overlapping evidence, and no error-dependent
    // selection. Old evidence still expires under the existing age limit.
    constexpr unsigned reserve=horizon_ring/4;
    if(h.count==horizon_ring) {
        unsigned heat=unsigned((sample.regime&1)!=0);
        unsigned off=unsigned((sample.regime&2)!=0);
        for(const auto& x:h.recent) {
            heat+=unsigned((x.regime&1)!=0);
            off+=unsigned((x.regime&2)!=0);
        }
        // The oldest eligible endpoint is removed. Prefer dropping the
        // chronological oldest if it is already outside the valid age.
        unsigned evict=0;
        for(;evict<horizon_ring;++evict) {
            const auto& x=h.recent[(h.head+evict)%horizon_ring];
            if(sample.end_utc-x.end_utc>CalibrationLimits::stale_validation_s ||
               (((x.regime&1)==0 || heat>reserve) &&
                ((x.regime&2)==0 || off>reserve)))break;
        }
        // The two reserves together are smaller than the ring, so there
        // must be an eligible endpoint. Keep the conventional FIFO path
        // for its usual case and preserve the chronological wire layout.
        if(evict>0 && evict<horizon_ring) {
            for(unsigned j=evict;j+1<horizon_ring;++j)
                h.recent[(h.head+j)%horizon_ring]=h.recent[(h.head+j+1)%horizon_ring];
            h.recent[(h.head+horizon_ring-1)%horizon_ring]=sample;
            return;
        }
    }
    h.recent[h.head]=sample;
    h.head=(h.head+1)%horizon_ring;
    h.count=std::min<unsigned>(h.count+1,horizon_ring);
}


namespace identification_detail {
void accumulate_horizon_error(HorizonError& e,double x,double timing) {
    ++e.count;e.mae_c+=std::fabs(x);e.rms_c+=x*x;e.bias_c+=x;
    e.max_abs_c=std::max(e.max_abs_c,std::fabs(x));
    e.over_c=std::max(e.over_c,x);e.under_c=std::max(e.under_c,-x);
    e.timing_bound_c=std::max(e.timing_bound_c,timing);
}
void finish_horizon_error(HorizonError& e) {
    if(e.count) {
        e.mae_c/=e.count;e.rms_c=std::sqrt(e.rms_c/e.count);e.bias_c/=e.count;
    }
}
void finish_horizon_report(HorizonValidationReport& v) {
    for(auto* e:{&v.recent,&v.heating,&v.cooling,&v.mixed})finish_horizon_error(*e);
}
void accumulate_horizon_report(HorizonValidationReport& v,double error,double timing,
                               uint8_t regime,int64_t end) {
    ++v.completed;v.last_end_utc=end;
    accumulate_horizon_error(v.recent,error,timing);
    auto& group=regime==1?v.heating:regime==2?v.cooling:v.mixed;
    accumulate_horizon_error(group,error,timing);
}
// Prefer sufficient independent samples and coverage of both regimes.
// Saturate coverage at the existing minimum; never compare residuals.
unsigned short_coverage(const HorizonValidationReport& v) {
    const unsigned needed=std::min(4u,horizon_windows_needed(v.slots));
    return std::min(needed,v.heating.count+v.mixed.count)+
           std::min(needed,v.cooling.count+v.mixed.count);
}
bool better_short_coverage(const HorizonValidationReport& a,const HorizonValidationReport& b) {
    const auto needed=horizon_windows_needed(a.slots);
    if(!needed || a.recent.count<needed)return false;
    return b.recent.count<needed || short_coverage(a)>short_coverage(b) ||
        (short_coverage(a)==short_coverage(b) && a.recent.count>b.recent.count);
}
}

void BuildingIdentifier::clear_short_trace() {
    for(auto& lane:short_trace_)new(&lane) ShortTraceLane{};
    for(auto& evidence:stable_off_)new(&evidence) StableOffEvidence{};
    short_trace_revision_=0;short_trace_sample_utc_=0;
}

bool BuildingIdentifier::refresh_short_trace(uint32_t identity,const LearningTraceRecord* records,
                                              size_t count,int64_t now) {
    clear_short_trace();
    const auto& anchor=horizons_[0];
    if(!learning_ok_ || !identity || !records || !count || count>learning_validation_capacity ||
       !anchor.completed || !anchor.count || anchor.last_end_utc<=0 ||
       now<anchor.last_end_utc || now-anchor.last_end_utc>2*3600 ||
       last_sample_utc_<=0 || now<last_sample_utc_ || now-last_sample_utc_>2*3600)
        return false;
    // At most one validation endpoint exists per quarter. Thus these
    // most recent 'completed' calendar quarters cannot predate the last
    // validation reset, even with missing observations. A revision/identity
    // break further limits replay. Never resurrect pre-reset evidence.
    const int64_t earliest=std::max<int64_t>(anchor.last_end_utc-
        900LL*(static_cast<int64_t>(anchor.completed)-1),
        now-CalibrationLimits::stale_validation_s);
    size_t end=count;
    while(end && records[end-1].slot_utc>last_sample_utc_)--end;
    if(!end)return false;
    const auto same_binding=[&](const LearningTraceRecord& r) {
        return r.valid() && r.identity==identity &&
            bool(r.flags&(1u<<13))==variable_setpoints_ &&
            r.revision_after>=r.revision_before &&
            r.revision_after-r.revision_before==
                uint32_t(r.reason==static_cast<uint32_t>(LearningObservation::Accepted));
    };
    if(!same_binding(records[end-1]) || records[end-1].slot_utc!=last_sample_utc_ ||
       (!frozen() && records[end-1].revision_after!=revision_))return false;
    size_t begin=end-1;
    while(begin>0) {
        const auto& p=records[begin-1];const auto& n=records[begin];
        if(!same_binding(p) || (frozen() && p.slot_utc<frozen_since_) || p.slot_utc+900<earliest ||
           p.slot_utc>=n.slot_utc || p.revision_after!=n.revision_before)break;
        --begin;
    }
    if(records[begin].slot_utc+900<earliest || (frozen() && records[begin].slot_utc<frozen_since_))return false;
    const auto replay=[&](size_t i,unsigned length,HorizonSample& sample) {
        if(i+length>end)return false;
        const double* t=frozen()?thermal_.theta:records[i].thermal_before;
        for(size_t j=0;j<thermal_n;++j)if(!id_finite(t[j]))return false;
        if(t[0]<=0 || t[0]>=1)return false;
        double pred=records[i].indoor_start_c,timing=0;
        uint8_t regime=0;
        for(size_t j=i;j<i+length;++j) {
            const auto& v=records[j];const auto o=v.observation();
            if(j>i && (v.slot_utc!=records[j-1].slot_utc+900 ||
                        v.revision_before!=records[j-1].revision_after))return false;
            if(v.reason!=static_cast<uint32_t>(LearningObservation::Accepted) &&
               v.reason!=static_cast<uint32_t>(LearningObservation::NumericalReject))return false;
            if(o.slot_utc+900>anchor.last_end_utc || !o.indoor_valid || !o.outdoor_valid ||
               !o.heat_valid || !o.in_model_domain || o.defrost_observed ||
               !id_finite(o.indoor_start_c) || !id_finite(o.indoor_end_c) ||
               !id_finite(o.outdoor_c) || !id_finite(o.request_timing_uncertainty_fraction) ||
               o.request_timing_uncertainty_fraction<0 || o.request_timing_uncertainty_fraction>1)
                return false;
            const bool multi=o.request_heat_fraction>=0;
            const double f=o.transition_before_fraction;
            const bool single=f>0 && f<1;
            const bool transition=multi || single;
            const bool contains_heat=o.heat_requested || transition;
            if(frozen() && (o.slot_utc<frozen_since_ ||
               o.outdoor_c<outdoor_min_-CalibrationLimits::outdoor_margin_c ||
               o.outdoor_c>outdoor_max_+CalibrationLimits::outdoor_margin_c))return false;
            if(o.indoor_start_c<=-10 || o.indoor_start_c>=40 ||
               o.indoor_end_c<=-10 || o.indoor_end_c>=40 ||
               std::fabs(o.indoor_end_c-o.indoor_start_c)>=3 ||
               o.outdoor_c<-55 || o.outdoor_c>45 ||
               (!variable_setpoints_ && contains_heat && o.indoor_start_c>15.3))return false;
            const bool valid_multi=multi && f==-1 && o.request_heat_fraction>0 &&
                o.request_heat_fraction<1 && o.request_starts+o.request_stops>=2 &&
                o.request_starts+o.request_stops<=12 &&
                int(o.request_starts)-int(o.request_stops)==
                    int(o.heat_requested)-int(o.request_initial_heat);
            if(multi?!valid_multi:
                (o.request_heat_fraction!=-1 || (f!=-1 && !single) ||
                 o.request_starts || o.request_stops))return false;
            const double frac=multi?o.request_heat_fraction:
                o.transition_before_fraction<0?(o.heat_requested?1.:0.):
                (o.heat_requested?1.-o.transition_before_fraction:o.transition_before_fraction);
            if(!id_finite(frac) || frac<0 || frac>1 ||
               (variable_setpoints_ && frac>0 &&
                   (!id_finite(o.setpoint_c) || o.setpoint_c<5 || o.setpoint_c>35)))return false;
            const bool contiguous=v.previous_slot_utc==v.slot_utc-900 && v.previous_mode()>=0;
            if(!contiguous && !o.request_initial_stable)return false;
            const int initial=contiguous?v.previous_mode():int(o.request_initial_heat);
            const int expected=multi?int(o.request_initial_heat):
                single?int(!o.heat_requested):int(o.heat_requested);
            if((o.request_initial_stable && (int(o.request_initial_heat)!=expected ||
                  (contiguous && initial!=int(o.request_initial_heat)))) ||
               (transition && initial!=expected))return false;
            const unsigned starts=multi?o.request_starts:unsigned(o.heat_requested && initial==0);
            const unsigned stops=multi?o.request_stops:unsigned(!o.heat_requested && initial==1);
            regime|=frac>0?1:0;regime|=frac<1?2:0;
            const double to=o.outdoor_c,u=requested_heat_fraction(o,pred);
            timing=std::fabs(t[0])*timing+std::fabs(t[1]+t[2]*to)*o.request_timing_uncertainty_fraction;
            pred=to+t[0]*(pred-to)+t[1]*u+t[2]*u*to+
                t[3]*starts*heat_demand(o,pred)+t[4]*stops+t[5];
            if(!id_finite(pred) || std::fabs(pred)>1000 || !id_finite(timing) || timing>1000)return false;
        }
        const auto& last=records[i+length-1];
        sample={static_cast<float>(pred-last.indoor_end_c),static_cast<float>(timing),
                last.slot_utc+900,regime};
        return id_finite(sample.error);
    };
    // A recorded eligible observation must be reproducible; don't
    // silently drop an inconsistent accepted/rejected-fit observation.
    for(size_t i=begin;i<end;++i) {
        const auto& v=records[i];
        if(v.slot_utc+900>anchor.last_end_utc)continue;
        if(v.reason==static_cast<uint32_t>(LearningObservation::Accepted) ||
           v.reason==static_cast<uint32_t>(LearningObservation::NumericalReject)) {
            HorizonSample x{};if(!replay(i,1,x))return false;
        }
    }
    // Match every primary endpoint covered by this journal suffix. This
    // also catches changed model semantics, missing/corrupt observations,
    // fabricated replay or a journal from an unrelated checkpoint.
    unsigned matched=0;
    for(unsigned j=0;j<anchor.count;++j) {
        const auto& a=anchor.recent[j];
        if(a.end_utc<records[begin].slot_utc+900)continue;
        bool found=false;
        for(size_t i=begin;i<end;++i) {
            if(records[i].slot_utc+900!=a.end_utc)continue;
            HorizonSample x{};
            found=replay(i,1,x) && x.regime==a.regime &&
                std::fabs(x.error-a.error)<=0.00002f &&
                std::fabs(x.timing_bound-a.timing_bound)<=0.00002f;
            break;
        }
        if(!found)return false;
        ++matched;
    }
    if(matched<std::min(12u,anchor.count))return false;
    // Each fixed phase contains disjoint endpoints. Preserve rare heating
    // and cooling examples from the full local archive and fill the rest
    // by recency. Never add counts from overlapping phase lanes.
    const auto select_lane=[&](unsigned length,unsigned phase,ShortTraceLane& guard) {
        std::bitset<learning_validation_capacity> selected{};
        unsigned heat=0,off=0,kept=0;
        const auto eligible=[&](size_t i,HorizonSample& x) {
            return (records[i].slot_utc/900)%length==phase && replay(i,length,x);
        };
        for(size_t i=end;i>begin;) {
            --i;HorizonSample x{};if(!eligible(i,x))continue;
            const bool reserve=((x.regime&1) && heat<horizon_ring/4) ||
                               ((x.regime&2) && off<horizon_ring/4);
            heat+=unsigned((x.regime&1)!=0);off+=unsigned((x.regime&2)!=0);
            if(reserve){selected[i]=1;++kept;}
        }
        for(size_t i=end;i>begin && kept<horizon_ring;) {
            --i;HorizonSample x{};
            if(!selected[i] && eligible(i,x)){selected[i]=1;++kept;}
        }
        HorizonValidationReport lane{};lane.slots=length;
        for(size_t i=begin;i<end;++i) {
            HorizonSample x{};if(!eligible(i,x))continue;
            accumulate_horizon_error(guard.all_replay,x.error,x.timing_bound);
            if(now-x.end_utc<=48*3600)
                accumulate_horizon_error(guard.fresh_replay,x.error,x.timing_bound);
            if(selected[i])accumulate_horizon_report(lane,x.error,x.timing_bound,x.regime,x.end_utc);
        }
        finish_horizon_report(lane);
        if(better_short_coverage(lane,guard.evidence)) {guard.evidence=lane;guard.phase=phase;}
    };
    auto& quarter=short_trace_[0];select_lane(1,0,quarter);
    finish_horizon_error(quarter.all_replay);finish_horizon_error(quarter.fresh_replay);
    auto& hour=short_trace_[1];
    for(unsigned phase=0;phase<4;++phase)select_lane(4,phase,hour);
    finish_horizon_error(hour.all_replay);finish_horizon_error(hour.fresh_replay);
    // Forecasts with no HEAT request, start or stop transient have a
    // different error distribution from arbitrary switching trajectories.
    // Reuse the same verified journal, frozen coefficients and gap checks.
    // Require a stable OFF request before EVERY recorded quarter, not an
    // inferred cooling interval immediately following a HEAT transition.
    if(!variable_setpoints_)for(unsigned lead=1;lead<=stable_off_.size();++lead) {
        auto& e=stable_off_[lead-1];
        std::array<HorizonError,4> lanes{};
        std::array<int64_t,4> ends{};
        for(size_t i=begin;i+lead<=end;++i) {
            if(now-records[i].slot_utc>48*3600)continue;
            bool stable=true;
            for(size_t j=i;j<i+lead;++j) {
                const auto& v=records[j];const auto o=v.observation();
                if(o.heat_requested || o.request_initial_heat || !o.request_initial_stable ||
                   o.transition_before_fraction!=-1 || o.request_heat_fraction!=-1 ||
                   o.request_starts || o.request_stops || v.previous_mode()==1) {
                    stable=false;break;
                }
            }
            HorizonSample x{};
            if(!stable || !replay(i,lead,x) || x.regime!=2)continue;
            const auto phase=static_cast<unsigned>((records[i].slot_utc/900)%lead);
            if(!e.all.count) {
                e.indoor_min_c=e.indoor_max_c=records[i].indoor_start_c;
                e.outdoor_min_c=e.outdoor_max_c=records[i].outdoor_c;
            }
            e.indoor_min_c=std::min(e.indoor_min_c,records[i].indoor_start_c);
            e.indoor_max_c=std::max(e.indoor_max_c,records[i].indoor_start_c);
            for(size_t j=i;j<i+lead;++j) {
                e.outdoor_min_c=std::min(e.outdoor_min_c,records[j].outdoor_c);
                e.outdoor_max_c=std::max(e.outdoor_max_c,records[j].outdoor_c);
            }
            accumulate_horizon_error(e.all,x.error,x.timing_bound);
            accumulate_horizon_error(lanes[phase],x.error,x.timing_bound);
            ends[phase]=x.end_utc;
        }
        unsigned selected=0;
        for(unsigned phase=1;phase<lead;++phase)
            if(lanes[phase].count>lanes[selected].count)selected=phase;
        e.independent=lanes[selected];e.last_end_utc=ends[selected];
        finish_horizon_error(e.independent);finish_horizon_error(e.all);
    }
    short_trace_revision_=revision_;short_trace_sample_utc_=last_sample_utc_;
    return true;
}

void BuildingIdentifier::horizon_step(const SlotObservation& o,unsigned starts,unsigned stops) {
    if(!learning_ok_) {abort_horizons();return;}
    // Conditional model validation: later observed outdoor and gateway
    // request inputs are used, not future fitted parameters. These are not
    // operational weather-forecast or compressor forecast accuracy claims.
    const double duty=o.request_heat_fraction>=0?o.request_heat_fraction:
        o.transition_before_fraction<0?(o.heat_requested?1.:0.):
        (o.heat_requested?1.-o.transition_before_fraction:o.transition_before_fraction);
    for(size_t i=0;i<horizons_.size();++i) {
        auto& h=horizons_[i];
        const unsigned length=validation_horizon_slots[i];
        const auto stride=900LL*((length+h.active.size()-1)/h.active.size());
        for(auto& f:h.active) {
            if(f.progress && o.slot_utc!=f.next_utc) {++h.aborted;f.progress=0;f.next_utc=0;}
        }
        if(!h.last_start_utc || o.slot_utc-h.last_start_utc>=static_cast<int64_t>(stride)) {
            for(auto& f:h.active) {
                if(f.progress)continue;
                f=HorizonForecast{};
                std::memcpy(f.theta,thermal_.theta,sizeof(f.theta));
                f.pred=o.indoor_start_c;
                f.start_utc=f.next_utc=o.slot_utc;
                h.last_start_utc=o.slot_utc;
                break;
            }
        }
        for(auto& f:h.active) {
            if(f.next_utc!=o.slot_utc)continue;
            f.regime|=duty>0?1:0;
            f.regime|=duty<1?2:0;
            const double to=o.outdoor_c,u=requested_heat_fraction(o,f.pred);
            const auto* t=f.theta;
            f.timing_bound=std::fabs(t[0])*f.timing_bound+
                std::fabs(t[1]+t[2]*to)*o.request_timing_uncertainty_fraction;
            f.pred=to+t[0]*(f.pred-to)+t[1]*u+t[2]*u*to+
                t[3]*starts*heat_demand(o,f.pred)+t[4]*stops+t[5];
            ++f.progress;
            f.next_utc=o.slot_utc+900;
            if(!id_finite(f.pred) || std::fabs(f.pred)>1000. ||
               !id_finite(f.timing_bound) || f.timing_bound>1000.) {
                ++h.aborted;f.progress=0;f.next_utc=0;continue;
            }
            if(f.progress!=length)continue;
            // Keep independent evidence in earliest-finish order. Never
            // select windows by how close their forecast was to the result.
            if(f.start_utc>=h.last_end_utc) {
                retain_horizon_sample(h,{static_cast<float>(f.pred-o.indoor_end_c),
                    static_cast<float>(f.timing_bound),f.next_utc,f.regime});
                ++h.completed;
                h.last_end_utc=f.next_utc;
            } else ++h.overlapping_this_boot;
            f.progress=0;f.next_utc=0;
        }
    }
}

void BuildingIdentifier::validation_step(const SlotObservation& o,unsigned starts,unsigned stops) {
    if(!learning_ok_) {window_active_=false;return;}
    if(window_active_ && o.slot_utc!=window_next_utc_) {
        window_active_=false;windows_aborted_++;
    }
    if(!window_active_) {
        std::memcpy(window_theta_,thermal_.theta,sizeof(window_theta_));
        window_pred_=o.indoor_start_c;
        window_sq_=0;window_max_=0;window_count_=0;window_switch_=0;
        window_next_utc_=o.slot_utc;
        window_active_=true;
    }
    const double to=o.outdoor_c,u=requested_heat_fraction(o,window_pred_);
    const double* t=window_theta_;
    window_pred_=to+t[0]*(window_pred_-to)+t[1]*u+t[2]*u*to+
        t[3]*starts*heat_demand(o,window_pred_)+t[4]*stops+t[5];
    const double err=window_pred_-o.indoor_end_c;
    window_sq_+=err*err;
    window_max_=std::max(window_max_,std::fabs(err));
    window_count_++;
    if(starts||stops) window_switch_=1;
    window_next_utc_+=static_cast<int64_t>(slot_minutes)*60;
    if(window_count_>=window_slots) {
        ValidationWindow w{};
        w.end_utc=o.slot_utc+900;
        w.end_error_c=static_cast<float>(err);
        w.rms_c=static_cast<float>(std::sqrt(window_sq_/window_count_));
        w.max_abs_c=static_cast<float>(window_max_);
        w.had_switch=window_switch_;
        ring_[ring_head_]=w;
        ring_head_=(ring_head_+1)%window_ring;
        ring_count_=std::min<uint32_t>(ring_count_+1,window_ring);
        window_active_=false;
    }
}

bool BuildingIdentifier::add(const SlotObservation& o) {
    if(o.slot_utc<=0 || o.slot_utc%900!=0 ||
       (last_sample_utc_>0 && o.slot_utc<=last_sample_utc_) ||
       (frozen() && o.slot_utc<=prev_slot_utc_))
        return false; // duplicate, replay or clock step backwards
    const bool contiguous=prev_slot_utc_>0 && prev_slot_utc_==o.slot_utc-900 &&
        prev_heat_>=0;
    const bool heat=o.heat_valid && o.heat_requested;
    const double f=o.transition_before_fraction;
    const bool multi=o.request_heat_fraction>=0;
    const bool single=f>0 && f<1;
    const bool transition=multi || single;
    const bool valid_multi=multi && f==-1.0 && id_finite(o.request_heat_fraction) &&
        o.request_heat_fraction>0 && o.request_heat_fraction<1 &&
        o.request_starts+o.request_stops>=2 && o.request_starts+o.request_stops<=12 &&
        int(o.request_starts)-int(o.request_stops)==int(heat)-int(o.request_initial_heat);
    const bool valid_fraction=multi?valid_multi:
        (o.request_heat_fraction==-1.0 && (f==-1.0 || single) &&
         !o.request_starts && !o.request_stops);
    const bool initial_known=contiguous || o.request_initial_stable;
    const int initial=contiguous?prev_heat_:int(o.request_initial_heat);
    const int expected=multi?int(o.request_initial_heat):single?int(!heat):int(heat);
    const bool initial_consistent=!o.request_initial_stable ||
        (int(o.request_initial_heat)==expected &&
         (!contiguous || initial==int(o.request_initial_heat)));
    const bool transition_contiguous=initial_consistent && (!transition ||
        (initial_known && initial==expected));
    const unsigned starts=multi?o.request_starts:
        unsigned(initial_known && o.heat_valid && heat && initial==0);
    const unsigned stops=multi?o.request_stops:
        unsigned(initial_known && o.heat_valid && !heat && initial==1);
    const bool contains_heat=heat || transition;
    const bool known_setpoint=!variable_setpoints_ || !contains_heat ||
        (id_finite(o.setpoint_c) && o.setpoint_c>=5.0 && o.setpoint_c<=35.0);
    const bool room_ok=o.indoor_valid && id_finite(o.indoor_start_c) &&
        id_finite(o.indoor_end_c) &&
        o.indoor_start_c>-10 && o.indoor_start_c<40 &&
        o.indoor_end_c>-10 && o.indoor_end_c<40 &&
        std::fabs(o.indoor_end_c-o.indoor_start_c)<3.0;
    const bool outdoor_ok=o.outdoor_valid && id_finite(o.outdoor_c) &&
        o.outdoor_c>=-55 && o.outdoor_c<=45;
    const bool domain_ok=o.in_model_domain && known_setpoint &&
        // The pump's own 16 C thermostat throttles above ~15.5 C indoors.
        (variable_setpoints_ || !(contains_heat && o.indoor_start_c>15.3));
    const bool timing_ok=id_finite(o.request_timing_uncertainty_fraction) &&
        o.request_timing_uncertainty_fraction>=0 && o.request_timing_uncertainty_fraction<=1;
    const bool slot_ok=timing_ok && !o.defrost_observed && valid_fraction && o.heat_valid && room_ok && outdoor_ok && domain_ok;
    const bool frozen_domain=!frozen() ||
        (o.slot_utc>=frozen_since_ && o.outdoor_c>=outdoor_min_-CalibrationLimits::outdoor_margin_c &&
         o.outdoor_c<=outdoor_max_+CalibrationLimits::outdoor_margin_c);
    const bool thermal_ok=initial_known && slot_ok && transition_contiguous && frozen_domain;
    if(o.defrost_observed)++defrost_skipped_this_boot_;
    last_observation_=o.defrost_observed?LearningObservation::DefrostObserved:
        !room_ok?LearningObservation::RoomInvalid:
        !outdoor_ok?LearningObservation::OutdoorInvalid:
        !o.heat_valid?LearningObservation::RequestInvalid:
        !domain_ok?LearningObservation::OutsideDomain:
        (!valid_fraction || !timing_ok)?LearningObservation::InvalidTransition:
        !initial_known?LearningObservation::NeedPrevious:
        !transition_contiguous?LearningObservation::InvalidTransition:
        LearningObservation::NumericalReject;
    // A rejected input is not proof of fresh monitoring for a fixed model.
    if(!frozen() || thermal_ok)last_sample_utc_=o.slot_utc;
    prev_slot_utc_=o.slot_utc;
    // A start/stop is only ever inferred between two ACCEPTED slots: a slot
    // the model rejected (HEAT above 16 C, missing indoor/outdoor/pump data,
    // implausible step) breaks the chain, so the next slot is never counted
    // as the stop/start of a heating run the model did not observe
    // (Codex P2, PR #63). Learning resumes with the next accepted pair.
    prev_heat_=(slot_ok && frozen_domain)?(heat?1:0):-1;
    bool updated=false;
    if(thermal_ok) {
        const double to=o.outdoor_c,u=requested_heat_fraction(o,o.indoor_start_c);
        const double phi[thermal_n]={o.indoor_start_c-to,u,u*to,
            starts*heat_demand(o,o.indoor_start_c),double(stops),1.0};
        const double y=o.indoor_end_c-to;
        const double one_step=samples_>0?to+rls_dot(thermal_,phi):nan;
        horizon_step(o,starts,stops);
        validation_step(o,starts,stops);
        const double open_loop=window_active_||window_count_>=window_slots?
            window_pred_:nan;
        const double timing=std::fabs(thermal_.theta[1]+thermal_.theta[2]*to)*
            o.request_timing_uncertainty_fraction;
        updated=frozen() || rls_update(thermal_,phi,y,thermal_lambda,true,timing*timing);
        push_trend(o.slot_utc+900,o.indoor_end_c,one_step,learning_ok_?open_loop:nan);
        if(updated && frozen()) {
            last_observation_=LearningObservation::Accepted;
        } else if(updated) {
            samples_++;
            last_observation_=LearningObservation::Accepted;
            if(u>0.05) heating_++;
            else if(!contains_heat) off_++;
            if(starts) {starts_+=starts;start_outdoor_sum_+=starts*to;}
            if(stops) {stops_+=stops;stop_outdoor_sum_+=stops*to;}
            outdoor_min_=std::min(outdoor_min_,to);
            outdoor_max_=std::max(outdoor_max_,to);
            revision_++;
        } else skipped_++;
    } else {
        abort_horizons();
        if(window_active_) {window_active_=false;windows_aborted_++;}
        skipped_++;
        if(o.indoor_valid && id_finite(o.indoor_end_c))
            push_trend(o.slot_utc+900,o.indoor_end_c,nan,nan);
    }
    // Keep measured pump-only and estimated shared-meter fits separate.
    const bool electrical_source=electric_incremental_?
        (o.meter_incremental && !o.meter_pump_only && baseload_reference_w_>=0):
        (o.meter_pump_only && !o.meter_incremental);
    // A fixed HEAT 16 request is only a proxy for delivered heating while
    // both room observations prove the below-thermostat domain. In a native
    // thermostat fallback the pump may throttle with no independent room
    // reading; do not train that unknown regime as full-request power.
    const bool electrical_domain=variable_setpoints_?slot_ok:
        (!contains_heat || (room_ok && o.indoor_start_c<=15.3 && o.indoor_end_c<=15.3));
    if(!o.defrost_observed && electrical_source && o.electric_valid && initial_known && o.heat_valid &&
       timing_ok && valid_fraction && transition_contiguous && (!transition || slot_ok) &&
       electrical_domain &&
       o.outdoor_valid && o.in_model_domain && id_finite(o.electric_kwh) &&
       o.electric_kwh>=0 && o.electric_kwh<=5.0 && id_finite(o.outdoor_c)) {
        const double to=o.outdoor_c,u=requested_heat_fraction(o,o.indoor_start_c);
        const double phi[electric_n]={u,u*to,starts*heat_demand(o,o.indoor_start_c),1.0};
        const double y=o.electric_kwh/slot_hours;
        if(frozen()) {
            if(thermal_ok) {
                const double err=y-rls_dot(electric_,phi);
                // Independent exponentially weighted metered residuals.
                // Keep the learned coefficients and training counts fixed.
                frozen_electric_sq_=0.98*frozen_electric_sq_+y*y;
                frozen_electric_err_sq_=0.98*frozen_electric_err_sq_+err*err;
                ++frozen_electric_count_;
                if(u>0.05)++frozen_electric_heat_;
                frozen_electric_utc_=o.slot_utc;
            }
        } else {
            if(electric_.updates>=48) {
                const double e=y-rls_dot(electric_,phi);
                elec_err_sq_+=e*e;elec_sq_+=y*y;
            }
            const double timing=std::fabs(electric_.theta[0]+electric_.theta[1]*to)*
                o.request_timing_uncertainty_fraction;
            if(rls_update(electric_,phi,y,electric_lambda,true,timing*timing) && u>0.05) elec_on_++;
        }
    }
    ++observation_counts_this_boot_[static_cast<size_t>(last_observation_)];
    refresh_state();
    return updated;
}

ModelEstimate BuildingIdentifier::estimate() const {
    ModelEstimate m{};
    m.electric_incremental=electric_incremental_;
    m.baseload_reference_w=baseload_reference_w_;
    m.outdoor_min_c=samples_?outdoor_min_:0;
    m.outdoor_max_c=samples_?outdoor_max_:0;
    const double* t=thermal_.theta;
    const double s2=thermal_.residual_var;
    const auto cov=[&](size_t i,size_t j){return s2*thermal_.p[i][j];};
    m.one_step_sigma_c=std::sqrt(std::max(0.0,s2));
    const double a=t[0];
    if(!(a>0.0 && a<0.99999) || !samples_) return m;
    const double la=std::log(a);
    m.tau_h=-slot_hours/la;
    const double dtau=slot_hours/(a*la*la);
    m.tau_std_h=std::sqrt(std::max(0.0,dtau*dtau*cov(0,0)));
    const double om=1.0-a;
    m.lift_k_at_0c=t[1]/om;
    m.lift_k_per_c=t[2]/om;
    // Uncertainty at the middle of the observed outdoor range: u and u*To
    // are collinear over a narrow range, so G(0) alone can look uncertain
    // although the predictions inside the range are well determined.
    const double tm=0.5*(m.outdoor_min_c+m.outdoor_max_c);
    m.lift_ref_outdoor_c=tm;
    m.lift_k_ref=(t[1]+t[2]*tm)/om;
    const double ga=(t[1]+t[2]*tm)/(om*om),g1=1.0/om,g2=tm/om;
    const double lv=ga*ga*cov(0,0)+g1*g1*cov(1,1)+g2*g2*cov(2,2)+
        2*(ga*g1*cov(0,1)+ga*g2*cov(0,2)+g1*g2*cov(1,2));
    m.lift_std_k=std::sqrt(std::max(0.0,lv));
    m.gain_rise_k=t[5]/om;
    const double tos=starts_?start_outdoor_sum_/starts_:0.0;
    const double ls=t[1]+t[2]*tos;
    if(ls>1e-6) {
        const double smin=static_cast<double>(slot_minutes);
        m.start_delay_min=std::clamp(-t[3]/ls*smin,0.0,14.0);
        const double d1=t[3]/(ls*ls)*smin,d2=d1*tos,d3=-smin/ls;
        const double v=d1*d1*cov(1,1)+d2*d2*cov(2,2)+d3*d3*cov(3,3)+
            2*(d1*d2*cov(1,2)+d1*d3*cov(1,3)+d2*d3*cov(2,3));
        m.start_delay_std_min=std::sqrt(std::max(0.0,v));
    }
    m.afterheat_k=std::max(0.0,t[4]);
    const auto lift=[&](double to){return (t[1]+t[2]*to)/om;};
    const double lo=lift(m.outdoor_min_c),hi=lift(m.outdoor_max_c);
    m.plausible=m.tau_h>=CalibrationLimits::min_tau_h && m.tau_h<=CalibrationLimits::max_tau_h &&
        std::min(lo,hi)>=CalibrationLimits::min_lift_k &&
        std::max(lo,hi)<=CalibrationLimits::max_lift_k && id_finite(m.gain_rise_k) &&
        std::fabs(m.gain_rise_k)<40.0;
    // Electric model.
    const double* e=electric_.theta;
    m.electric_samples=electric_.updates;
    if(electric_.updates>=48) {
        m.electric_on_kw_at_0c=e[0];
        m.electric_on_kw_per_c=e[1];
        m.electric_start_kwh=std::max(0.0,e[2]*slot_hours);
        m.electric_standby_kw=std::max(0.0,e[3]);
        m.electric_rel_error=elec_sq_>0?std::sqrt(elec_err_sq_/elec_sq_):1.0;
        const double plo=e[0]+e[1]*m.outdoor_min_c,phi=e[0]+e[1]*m.outdoor_max_c;
        m.electric_trusted=electric_.updates>=96 && elec_on_>=32 &&
            m.electric_rel_error<=0.25 && std::min(plo,phi)>0.05 && std::max(plo,phi)<10.0 &&
            (!electric_incremental_ || std::fabs(e[3])<=0.04);
        if(frozen()) {
            const double err=frozen_electric_sq_>0?std::sqrt(frozen_electric_err_sq_/frozen_electric_sq_):1.;
            m.electric_trusted=m.electric_trusted && frozen_electric_count_>=12 &&
                frozen_electric_heat_>=4 && id_finite(err) && err<=0.25;
            m.electric_rel_error=err;
        }
    }
    if(m.electric_trusted && m.plausible && !electric_incremental_) {
        // COP >= 1 => Q(To) >= P(To) => UA >= P(To)/G(To) for every To.
        double ua=0;
        for(int i=0;i<=10;++i) {
            const double to=m.outdoor_min_c+(m.outdoor_max_c-m.outdoor_min_c)*i/10.0;
            const double g=lift(to),p=e[0]+e[1]*to;
            if(g>0) ua=std::max(ua,p/g);
        }
        if(ua>0) {
            m.absolute_bounds=true;
            m.ua_lower_kw_per_c=ua;
            m.capacity_lower_kwh_per_c=ua*m.tau_h;
        }
    }
    m.cop_identified=false;
    return m;
}

void BuildingIdentifier::refresh_state() {
    const ModelEstimate m=estimate();
    CalibrationBlock learning=CalibrationBlock::None;
    if(samples_<CalibrationLimits::min_samples) learning=CalibrationBlock::TooFewSamples;
    else if(heating_<CalibrationLimits::min_heating) learning=CalibrationBlock::NeedHeatingSlots;
    else if(off_<CalibrationLimits::min_off) learning=CalibrationBlock::NeedOffSlots;
    else if(starts_<CalibrationLimits::min_starts || stops_<CalibrationLimits::min_stops)
        learning=CalibrationBlock::NeedSwitches;
    else if(!m.plausible) learning=CalibrationBlock::ParametersImplausible;
    else if(m.tau_std_h>CalibrationLimits::max_tau_rel_std*m.tau_h ||
            m.lift_std_k>CalibrationLimits::max_lift_rel_std*std::fabs(m.lift_k_ref))
        learning=CalibrationBlock::ParametersUncertain;
    const bool ok=learning==CalibrationBlock::None;
    if(learning_ok_ && !ok) {
        // A model that is no longer plausible invalidates its validation.
        ring_count_=0;ring_head_=0;window_active_=false;was_calibrated_=false;
        clear_horizons();
    }
    learning_ok_=ok;
    if(samples_==0) {state_=CalibrationState::NoData;block_=CalibrationBlock::TooFewSamples;return;}
    if(!ok) {state_=CalibrationState::Learning;block_=learning;return;}
    const uint32_t k=std::min<uint32_t>(ring_count_,CalibrationLimits::windows_needed);
    if(k<CalibrationLimits::windows_needed) {
        state_=was_calibrated_?CalibrationState::Degraded:CalibrationState::Validating;
        block_=CalibrationBlock::NeedValidationWindows;return;
    }
    double sq=0,bias=0,maxabs=0;uint32_t switches=0;
    double recent_sq=0;
    for(uint32_t i=0;i<k;++i) {
        const auto& w=ring_[(ring_head_+window_ring-1-i)%window_ring];
        sq+=double(w.rms_c)*w.rms_c;bias+=w.end_error_c;
        maxabs=std::max(maxabs,double(w.max_abs_c));switches+=w.had_switch;
        if(i<CalibrationLimits::degrade_windows) recent_sq+=double(w.rms_c)*w.rms_c;
    }
    const double rms=std::sqrt(sq/k),mean=bias/k;
    const double recent=std::sqrt(recent_sq/CalibrationLimits::degrade_windows);
    CalibrationBlock fail=CalibrationBlock::None;
    if(recent>CalibrationLimits::degrade_rms_c) fail=CalibrationBlock::RecentValidationFailed;
    else if(rms>CalibrationLimits::max_validation_rms_c ||
            maxabs>CalibrationLimits::max_validation_abs_c)
        fail=CalibrationBlock::ValidationErrorHigh;
    else if(std::fabs(mean)>CalibrationLimits::max_validation_bias_c)
        fail=CalibrationBlock::ValidationBiasHigh;
    else if(switches<CalibrationLimits::switch_windows_needed)
        fail=CalibrationBlock::NeedValidationWindows;
    if(fail==CalibrationBlock::None) {
        state_=CalibrationState::Calibrated;block_=CalibrationBlock::None;
        was_calibrated_=true;
    } else {
        state_=was_calibrated_?CalibrationState::Degraded:CalibrationState::Validating;
        block_=fail;
    }
}

CalibrationReport BuildingIdentifier::report(int64_t now_utc) const {
    CalibrationReport r{};
    report_into(r,now_utc);
    return r;
}
void BuildingIdentifier::report_into(CalibrationReport& r,int64_t now_utc) const {
    new(&r) CalibrationReport{};
    r.state=state_;r.block=block_;
    r.samples=samples_;r.heating_slots=heating_;r.off_slots=off_;
    r.starts=starts_;r.stops=stops_;r.skipped=skipped_;
    r.outliers=thermal_.outliers;
    r.windows=ring_count_;r.windows_aborted=windows_aborted_;
    r.last_sample_utc=last_sample_utc_;r.revision=revision_;
    r.last_observation=last_observation_;
    r.defrost_skipped_this_boot=defrost_skipped_this_boot_;
    r.observation_counts_this_boot=observation_counts_this_boot_;
    r.model=estimate();
    if(frozen() && (frozen_electric_utc_<=0 || now_utc<frozen_electric_utc_ ||
                    now_utc-frozen_electric_utc_>2*3600)) {
        r.model.electric_trusted=false;r.model.absolute_bounds=false;
        r.model.ua_lower_kw_per_c=r.model.capacity_lower_kwh_per_c=0;
    }
    if(short_trace_revision_==revision_ && short_trace_sample_utc_==last_sample_utc_ &&
       last_sample_utc_>0 && now_utc>=last_sample_utc_ && now_utc-last_sample_utc_<=2*3600)
        r.stable_off=stable_off_;
    for(size_t i=0;i<horizons_.size();++i) {
        const auto& h=horizons_[i];
        auto& v=r.horizons[i];
        v.slots=validation_horizon_slots[i];
        v.completed=h.completed;v.aborted=h.aborted;v.last_end_utc=h.last_end_utc;
        v.overlapping_this_boot=h.overlapping_this_boot;
        for(unsigned j=0;j<h.count;++j) {
            const auto& x=h.recent[j];
            if(now_utc>0 && (now_utc<x.end_utc || now_utc-x.end_utc>CalibrationLimits::stale_validation_s))continue;
            accumulate_horizon_error(v.recent,x.error,x.timing_bound);
            auto& group=x.regime==1?v.heating:x.regime==2?v.cooling:v.mixed;
            accumulate_horizon_error(group,x.error,x.timing_bound);
        }
        finish_horizon_report(v);
        if(i<short_trace_.size() && short_trace_revision_==revision_ &&
           short_trace_sample_utc_==last_sample_utc_ && last_sample_utc_>0 &&
           now_utc>=last_sample_utc_ && now_utc-last_sample_utc_<=2*3600) {
            const auto& lane=short_trace_[i];
            // Prefer a complete alternative with more missing-regime
            // coverage. Never replace a complete primary on error/accuracy.
            const auto required=std::min(4u,horizon_windows_needed(v.slots));
            if((v.heating.count+v.mixed.count<required ||
                v.cooling.count+v.mixed.count<required ||
                v.recent.count<horizon_windows_needed(v.slots)) &&
                better_short_coverage(lane.evidence,v) &&
                lane.evidence.slots==v.slots &&
                now_utc>=lane.evidence.last_end_utc &&
                now_utc-lane.evidence.last_end_utc<=(v.slots==1?2*3600:6*3600)) {
                auto& guard=r.short_trace[i];guard.selected=true;guard.phase=lane.phase;
                guard.primary=v.recent;guard.all_replay=lane.all_replay;guard.fresh_replay=lane.fresh_replay;
                const auto aborted=v.aborted,overlap=v.overlapping_this_boot;
                v=lane.evidence;v.aborted=aborted;v.overlapping_this_boot=overlap;
            }
        }
    }
    const uint32_t k=std::min<uint32_t>(ring_count_,CalibrationLimits::windows_needed);
    if(k) {
        double sq=0,bias=0,maxabs=0;
        for(uint32_t i=0;i<k;++i) {
            const auto& w=ring_[(ring_head_+window_ring-1-i)%window_ring];
            sq+=double(w.rms_c)*w.rms_c;bias+=w.end_error_c;
            maxabs=std::max(maxabs,double(w.max_abs_c));
            r.windows_with_switch+=w.had_switch;
        }
        r.validation_rms_c=std::sqrt(sq/k);
        r.validation_bias_c=bias/k;
        r.validation_max_abs_c=maxabs;
        r.last_window_utc=ring_[(ring_head_+window_ring-1)%window_ring].end_utc;
    }
    r.planning_uncertainty_c=std::clamp(2.0*r.validation_rms_c,0.2,2.0);
    if(r.state==CalibrationState::Calibrated &&
       (now_utc<r.last_window_utc ||
        now_utc-r.last_window_utc>CalibrationLimits::stale_validation_s)) {
        r.state=CalibrationState::Validating;
        r.block=CalibrationBlock::ValidationStale;
    }
}

unsigned horizon_windows_needed(unsigned slots) {
    // At least the original 12 independent short windows, plus at least
    // 48 h of independent coverage for >=4 h horizons (and >=3 distinct
    // long windows). No reduction of the original 4 h error limits.
    if(!slots)return 0;
    return slots<=16?12:std::max(3u,(192u+slots-1)/slots);
}


namespace identification_detail {
bool horizon_error_ok(const HorizonError& e) {
    return id_finite(e.rms_c) && id_finite(e.bias_c) && id_finite(e.max_abs_c) &&
        id_finite(e.over_c) && id_finite(e.under_c) && e.over_c>=0 && e.under_c>=0 &&
        id_finite(e.timing_bound_c) && e.timing_bound_c>=0 &&
        e.rms_c>=0 && e.max_abs_c>=0 &&
        e.rms_c<=CalibrationLimits::max_validation_rms_c &&
        std::fabs(e.bias_c)<=CalibrationLimits::max_validation_bias_c &&
        e.max_abs_c<=CalibrationLimits::max_validation_abs_c;
}
void expand_horizon_margin(const HorizonError& e,double& lower,double& upper) {
    if(!e.count)return;
    const double sigma=std::sqrt(std::max(0.,e.rms_c*e.rms_c-e.bias_c*e.bias_c));
    lower=std::max({lower,e.over_c,e.bias_c+2*sigma,e.timing_bound_c});
    upper=std::max({upper,e.under_c,-e.bias_c+2*sigma,e.timing_bound_c});
}
}

HorizonQualification qualify_horizon(const CalibrationReport& r,int64_t now,size_t requested) {
    HorizonQualification out{};
    if(r.state==CalibrationState::NoData || r.state==CalibrationState::Learning ||
       !r.model.plausible || r.last_sample_utc<=0 || now<r.last_sample_utc ||
       now-r.last_sample_utc>2*3600 || !requested)return out;
    double lower=0.10,upper=0.10;
    for(size_t i=0;i<validation_horizon_slots.size();++i) {
        const auto& h=r.horizons[i];
        const unsigned slots=validation_horizon_slots[i],needed=horizon_windows_needed(slots);
        const auto& e=h.recent;
        const unsigned regimes=std::min(4u,needed);
        // Missing/stale evidence, insufficient heating OR cooling coverage,
        // excessive error/bias or a bad individual endpoint all revoke this
        // horizon. Longer windows cannot compensate for a shorter failure.
        if(h.slots!=slots || h.completed<needed || e.count<needed ||
           h.last_end_utc<=0 || now<h.last_end_utc ||
           now-h.last_end_utc>(slots==1?2*3600:std::max<int64_t>(6*3600,2*900LL*slots)) ||
           h.heating.count+h.mixed.count<regimes ||
           h.cooling.count+h.mixed.count<regimes ||
           !horizon_error_ok(e))break;
        if(i<r.short_trace.size() && r.short_trace[i].selected) {
            const auto& g=r.short_trace[i];
            if(!g.all_replay.count || !horizon_error_ok(g.all_replay) ||
               !g.fresh_replay.count || !horizon_error_ok(g.fresh_replay) ||
               (g.primary.count && !horizon_error_ok(g.primary)))break;
            expand_horizon_margin(g.primary,lower,upper);
            expand_horizon_margin(g.all_replay,lower,upper);
            expand_horizon_margin(g.fresh_replay,lower,upper);
        }
        // Every preserved error contributes to the robust envelope.
        expand_horizon_margin(e,lower,upper);
        out={static_cast<unsigned>(std::min<size_t>(requested,slots)),std::max(lower,upper),lower,upper};
        if(slots>=requested)break;
    }
    return out;
}

HorizonQualification qualify_stable_off(const CalibrationReport& r,int64_t now,
                                         unsigned lead,double initial_c) {
    if(!lead || lead>r.stable_off.size() || !id_finite(initial_c) ||
       !r.model.plausible || r.last_sample_utc<=0 || now<r.last_sample_utc ||
       now-r.last_sample_utc>2*3600 ||
       r.state==CalibrationState::NoData || r.state==CalibrationState::Learning)return {};
    // Lack of switching excitation is not a failure of a continuously
    // OFF model. Accept independent OFF evidence without general HEAT
    // authority only for an already calibrated model (including loss of
    // calibration solely due to missing validation windows). Never ignore
    // an actual validation error, bad bias, or stale model.
    if(qualify_horizon(r,now,lead).slots<lead) {
        if(!(r.state==CalibrationState::Calibrated ||
             (r.state==CalibrationState::Degraded &&
              r.block==CalibrationBlock::NeedValidationWindows)))return {};
        const unsigned last=lead==1?0:1;
        for(unsigned i=0;i<=last;++i) {
            const auto& h=r.horizons[i];
            if(h.recent.count && !horizon_error_ok(h.recent))return {};
            if(r.short_trace[i].selected) {
                const auto& g=r.short_trace[i];
                if(!g.all_replay.count || !horizon_error_ok(g.all_replay) ||
                   !g.fresh_replay.count || !horizon_error_ok(g.fresh_replay) ||
                   (g.primary.count && !horizon_error_ok(g.primary)))return {};
            }
        }
    }
    const auto& e=r.stable_off[lead-1];
    if(e.independent.count<12 || e.all.count<e.independent.count ||
       e.last_end_utc<=0 || now<e.last_end_utc ||
       now-e.last_end_utc>(lead==1?2*3600:6*3600) ||
       !horizon_error_ok(e.independent) || !horizon_error_ok(e.all) ||
       !id_finite(e.indoor_min_c) || !id_finite(e.indoor_max_c) ||
       initial_c<e.indoor_min_c || initial_c>e.indoor_max_c ||
       !id_finite(e.outdoor_min_c) || !id_finite(e.outdoor_max_c) ||
       e.outdoor_min_c>e.outdoor_max_c)return {};
    double lower=.10,upper=.10;
    expand_horizon_margin(e.independent,lower,upper);
    expand_horizon_margin(e.all,lower,upper);
    return {lead,std::max(lower,upper),lower,upper};
}

unsigned qualify_stable_off_horizon(const CalibrationReport& r,int64_t now,double initial_c) {
    unsigned slots=0;
    for(unsigned lead=1;lead<=r.stable_off.size();++lead) {
        if(qualify_stable_off(r,now,lead,initial_c).slots!=lead)break;
        slots=lead;
    }
    return slots;
}

ModelBuildError BuildingIdentifier::build_parameters(int64_t now_utc,
    const ComfortBand& band,bool meter_pump_only,double currency_scale,
    Parameters& out,bool& energy_in_kwh,bool meter_incremental,size_t requested_slots) const {
    CalibrationReport scratch{};
    return build_parameters_into(now_utc,band,meter_pump_only,currency_scale,
        out,energy_in_kwh,meter_incremental,requested_slots,scratch);
}
ModelBuildError BuildingIdentifier::build_parameters_into(int64_t now_utc,
    const ComfortBand& band,bool meter_pump_only,double currency_scale,
    Parameters& out,bool& energy_in_kwh,bool meter_incremental,size_t requested_slots,
    CalibrationReport& r) const {
    out=Parameters{};
    energy_in_kwh=false;
    report_into(r,now_utc);
    const auto qualified=qualify_horizon(r,now_utc,requested_slots?requested_slots:192);
    if(!qualified.slots || (requested_slots && qualified.slots<requested_slots))
        return ModelBuildError::NotCalibrated;
    return build_qualified_parameters(band,meter_pump_only,currency_scale,out,energy_in_kwh,
                                      meter_incremental,r);
}

ModelBuildError BuildingIdentifier::build_stable_off_parameters_into(int64_t now_utc,
    const ComfortBand& band,double currency_scale,double initial_c,Parameters& out,
    bool& energy_in_kwh,CalibrationReport& r) const {
    out=Parameters{};energy_in_kwh=false;
    report_into(r,now_utc);
    if(variable_setpoints_ || !r.model.electric_trusted || !r.model.electric_incremental ||
       qualify_stable_off_horizon(r,now_utc,initial_c)!=4)
        return ModelBuildError::NotCalibrated;
    return build_qualified_parameters(band,false,currency_scale,out,energy_in_kwh,true,r);
}

ModelBuildError BuildingIdentifier::build_qualified_parameters(const ComfortBand& band,
    bool meter_pump_only,double currency_scale,Parameters& out,bool& energy_in_kwh,
    bool meter_incremental,const CalibrationReport& r) const {
    const ModelEstimate& m=r.model;
    if(!m.plausible) return ModelBuildError::Implausible;
    if(!id_finite(band.lower_c) || !id_finite(band.upper_c) ||
       band.upper_c<=band.lower_c+0.1 ||
       band.upper_c>(variable_setpoints_?27.0:15.8) ||
       band.lower_c<5.0)
        return ModelBuildError::OutsideDomain;
    if(!id_finite(currency_scale) || currency_scale<1 || currency_scale>12)
        return ModelBuildError::NumericalFailure;
    const double a=thermal_.theta[0],om=1.0-a;
    const double lo=std::max(-55.0,m.outdoor_min_c-CalibrationLimits::outdoor_margin_c);
    const double hi=std::min(45.0,m.outdoor_max_c+CalibrationLimits::outdoor_margin_c);
    const auto lift=[&](double to){return (thermal_.theta[1]+thermal_.theta[2]*to)/om;};
    const double* e=electric_.theta;
    const bool meter=m.electric_trusted &&
        (electric_incremental_?meter_incremental && !meter_pump_only:meter_pump_only);
    // For incremental estimates this is only a numerical scale for the
    // identified temperature model, not a measured physical UA or COP.
    constexpr int grid=10;
    double gmin=1e9,gmax=-1e9,ua=0;
    for(int i=0;i<=grid;++i) {
        const double to=lo+(hi-lo)*i/grid,g=lift(to);
        if(!(g>0.3)) return ModelBuildError::Implausible;
        gmin=std::min(gmin,g);gmax=std::max(gmax,g);
        if(meter) {
            const double p=e[0]+e[1]*to;
            if(!(p>0.05)) return ModelBuildError::Implausible;
            ua=std::max(ua,p/g);
        }
    }
    const double g0=thermal_.theta[1]/om,g1=thermal_.theta[2]/om;
    if(!(g0>0)) return ModelBuildError::Implausible;
    // Normalised absolute scale (see header): predictions are invariant to it.
    if(!meter) ua=1.0/gmin;
    out.loss_kw_per_c=ua;
    out.thermal_mass_kwh_per_c=m.tau_h*ua;
    out.heat_kw_at_zero_c=ua*g0;
    out.heat_kw_change_per_outdoor_c=ua*g1;
    out.minimum_heat_kw=ua*std::max(1e-3,std::min(gmin,g0));
    if(!meter) {
        // Electric draw per HEAT slot is one normalised unit: costs are a
        // price-weighted runtime, never shown as kWh or currency.
        out.cop_at_zero_c=ua*g0;
        out.cop_change_per_outdoor_c=ua*g1;
        out.minimum_cop=1.0;
        out.maximum_cop=std::max(1.0,ua*gmax);
    } else {
        double sx=0,sy=0,sxx=0,sxy=0,cmin=1e9,cmax=0;
        for(int i=0;i<=grid;++i) {
            const double to=lo+(hi-lo)*i/grid;
            const double cop=ua*lift(to)/(e[0]+e[1]*to);
            sx+=to;sy+=cop;sxx+=to*to;sxy+=to*cop;
            cmin=std::min(cmin,cop);cmax=std::max(cmax,cop);
        }
        const double n=grid+1,den=n*sxx-sx*sx;
        if(!(std::fabs(den)>1e-9)) return ModelBuildError::NumericalFailure;
        out.cop_change_per_outdoor_c=(n*sxy-sx*sy)/den;
        out.cop_at_zero_c=(sy-out.cop_change_per_outdoor_c*sx)/n;
        out.minimum_cop=std::max(1.0,cmin);
        out.maximum_cop=std::max(out.minimum_cop,cmax);
        if(!(out.cop_at_zero_c>0)) out.cop_at_zero_c=out.minimum_cop;
        out.heat_standby_kw=out.off_standby_kw=electric_incremental_?0:m.electric_standby_kw;
        out.startup_electric_kwh=m.electric_start_kwh;
    }
    // Exact full-slot RLS response is used by both DP and replay.
    // The COP-shaped fields remain a numerical scale for older callers,
    // never a reported physical COP or the identified electricity model.
    out.identified_response=true;
    out.start_effect_c=thermal_.theta[3];out.stop_effect_c=thermal_.theta[4];
    out.identified_electric=meter;
    if(meter) {
        out.electric_on_kw=e[0];out.electric_outdoor_kw_per_c=e[1];
        out.electric_start_delta_kw=e[2];
        out.electric_intercept_kw=electric_incremental_?0:e[3];
    }
    out.startup_delay_minutes=std::clamp(m.start_delay_min,0.0,14.0);
    out.stop_afterheat_kwh=std::clamp(m.afterheat_k*ua*slot_hours/om,0.0,2.0);
    // The PLANNED minimum (floor + uncertainty margin) is the same edge the
    // live thermostat/price controller heats at (target - 0.5), never below
    // the 5 C critical limit plus the margin.
    out.planning_min_c=band.lower_c;
    out.critical_c=5.0;
    out.planning_uncertainty_c=0; // lead-specific bounds are applied by the planner
    out.maximum_indoor_c=variable_setpoints_?band.upper_c:std::min(15.3,band.upper_c);
    out.variable_setpoints=variable_setpoints_;
    if(variable_setpoints_)out.thermostat_band_c=residential_thermostat_band_c;
    out.currency_limit_scale=currency_scale;
    // Electrical startup energy/delay is already in the identified
    // response. Physical dwell remains enforced by the solver and writer.
    // No invented monetary charge for a HEAT/OFF or setpoint change.
    out.switching_penalty_eur=0;
    // Owner decision 18.11.2026: >= 30 min between HEAT<->OFF changes; the
    // plan uses the same dwell as the control layer enforces.
    out.min_heat_minutes=30;
    out.min_off_minutes=30;
    if(!valid(out)) return ModelBuildError::NumericalFailure;
    energy_in_kwh=meter;
    return ModelBuildError::None;
}

// ---- persistence -------------------------------------------------------
struct IdentifierImage {
    uint32_t magic, version, identity, size;
    RlsState<BuildingIdentifier::thermal_n> thermal;
    RlsState<BuildingIdentifier::electric_n> electric;
    int64_t prev_slot_utc, window_next_utc, last_sample_utc;
    int32_t prev_heat;
    uint32_t samples, heating, off, starts, stops, skipped, elec_on;
    double outdoor_min, outdoor_max, start_outdoor_sum, stop_outdoor_sum;
    double elec_err_sq, elec_sq;
    uint32_t learning_ok, window_active, was_calibrated, window_switch;
    double window_theta[BuildingIdentifier::thermal_n];
    double window_pred, window_sq, window_max;
    uint32_t window_count;
    ValidationWindow ring[BuildingIdentifier::window_ring];
    uint32_t ring_count, ring_head, windows_aborted, revision;
    uint32_t crc;
};
struct MeterIdentifierImage {
    IdentifierImage model;
    uint32_t meter_identity;
    uint32_t crc;
};
static_assert(sizeof(MeterIdentifierImage)==sizeof(IdentifierImage)+8);
// Preserve the exact legacy/direct-meter image. Only the shared-meter
// format adds an explicitly tagged, CRC-protected source and gain regime.
struct SharedMeterIdentifierImage {
    MeterIdentifierImage base;
    uint32_t kind;
    float baseload_reference_w;
    uint32_t crc;
};
constexpr uint32_t shared_meter_kind=0x53484D31u;
static_assert(sizeof(SharedMeterIdentifierImage)<=BuildingIdentifier::blob_capacity);
static_assert(sizeof(MeterIdentifierImage)<=BuildingIdentifier::blob_capacity,
              "identifier image must fit the NVS blob");
constexpr uint32_t identifier_magic=0x454E4D31u; // "ENM1"

bool BuildingIdentifier::save(uint32_t identity,uint8_t* out,size_t capacity,size_t& used) const {
    used=0;
    if(!out || capacity<(electric_incremental_?sizeof(SharedMeterIdentifierImage):sizeof(MeterIdentifierImage))) return false;
    MeterIdentifierImage image;
    std::memset(static_cast<void*>(&image),0,sizeof(image));
    auto& b=image.model;
    b.magic=identifier_magic;b.version=blob_version+(variable_setpoints_?1u:0u);b.identity=identity;
    b.size=sizeof(IdentifierImage);
    b.thermal=thermal_;b.electric=electric_;
    b.prev_slot_utc=prev_slot_utc_;b.window_next_utc=window_next_utc_;
    b.last_sample_utc=last_sample_utc_;b.prev_heat=prev_heat_;
    b.samples=samples_;b.heating=heating_;b.off=off_;b.starts=starts_;b.stops=stops_;
    b.skipped=skipped_;b.elec_on=elec_on_;
    b.outdoor_min=outdoor_min_;b.outdoor_max=outdoor_max_;
    b.start_outdoor_sum=start_outdoor_sum_;b.stop_outdoor_sum=stop_outdoor_sum_;
    b.elec_err_sq=elec_err_sq_;b.elec_sq=elec_sq_;
    b.learning_ok=learning_ok_;b.window_active=window_active_;
    b.was_calibrated=was_calibrated_;b.window_switch=window_switch_;
    std::memcpy(b.window_theta,window_theta_,sizeof(window_theta_));
    b.window_pred=window_pred_;b.window_sq=window_sq_;b.window_max=window_max_;
    b.window_count=window_count_;
    for(size_t i=0;i<window_ring;++i) b.ring[i]=ring_[i];
    b.ring_count=ring_count_;b.ring_head=ring_head_;
    b.windows_aborted=windows_aborted_;b.revision=revision_;
    b.crc=id_crc32(reinterpret_cast<const uint8_t*>(&b),offsetof(IdentifierImage,crc));
    image.meter_identity=electric_meter_identity_;
    image.crc=id_crc32(reinterpret_cast<const uint8_t*>(&image),
                        offsetof(MeterIdentifierImage,crc));
    if(electric_incremental_) {
        // Construct directly in the caller's buffer; no second large
        // identifier image on the optimizer stack.
        std::memset(out,0,sizeof(SharedMeterIdentifierImage));
        std::memcpy(out,&image,sizeof(image));
        const uint32_t kind=shared_meter_kind;
        const float reference=static_cast<float>(baseload_reference_w_);
        std::memcpy(out+offsetof(SharedMeterIdentifierImage,kind),&kind,sizeof(kind));
        std::memcpy(out+offsetof(SharedMeterIdentifierImage,baseload_reference_w),&reference,sizeof(reference));
        const uint32_t crc=id_crc32(out,offsetof(SharedMeterIdentifierImage,crc));
        std::memcpy(out+offsetof(SharedMeterIdentifierImage,crc),&crc,sizeof(crc));
        used=sizeof(SharedMeterIdentifierImage);
    } else {
        std::memcpy(out,&image,sizeof(image));
        used=sizeof(image);
    }
    return true;
}

namespace {
struct HorizonCheckpointHeader {
    uint32_t magic=0x45564831u,version=3,identity=0,revision=0;
    uint64_t model_fingerprint=0;
    uint32_t count=0,reserved=0;
};
struct HorizonCheckpointEntry {
    int64_t last_end_utc=0;
    uint32_t completed=0,aborted=0,count=0,head=0;
};
}
uint64_t BuildingIdentifier::checkpoint_fingerprint(const uint8_t* data,size_t n) {
    // Primary images have NESTED CRCs. CRC32 over any complete CRC-protected
    // prefix collapses to a constant residue, even if the outer CRC alone
    // is excluded. Use a separate 64-bit FNV-1a fingerprint of exact bytes.
    // The existing CRC checks remain authoritative for storage integrity;
    // this is a checkpoint-pairing key, not an authentication mechanism.
    if(!data || !n)return 0;
    uint64_t h=14695981039346656037ull;
    for(size_t i=0;i<n;++i){h^=data[i];h*=1099511628211ull;}
    return h;
}
bool BuildingIdentifier::save_validation(uint32_t identity,uint64_t model_fingerprint,
        uint8_t* out,size_t cap,size_t& used) const {
    constexpr size_t size=sizeof(HorizonCheckpointHeader)+
        validation_horizon_slots.size()*(sizeof(HorizonCheckpointEntry)+horizon_ring*17)+4;
    static_assert(size<=validation_blob_capacity);
    used=0;
    if(!out || cap<size)return false;
    HorizonCheckpointHeader header{};
    header.identity=identity;header.model_fingerprint=model_fingerprint;header.revision=revision_;
    header.count=validation_horizon_slots.size();
    size_t off=0;
    const auto put=[&](const void* p,size_t n) {std::memcpy(out+off,p,n);off+=n;};
    put(&header,sizeof(header));
    for(const auto& h:horizons_) {
        // Drop in-progress windows rather than guessing continuity over boot.
        uint32_t aborted=h.aborted;
        for(const auto& f:h.active)aborted+=unsigned(f.progress>0);
        HorizonCheckpointEntry e{h.last_end_utc,h.completed,aborted,h.count,h.head};
        put(&e,sizeof(e));
        for(const auto& x:h.recent) {put(&x.error,4);put(&x.timing_bound,4);put(&x.end_utc,8);put(&x.regime,1);}
    }
    const uint32_t crc=id_crc32(out,off);
    put(&crc,4);used=off;
    return used==size;
}
bool BuildingIdentifier::load_validation(uint32_t identity,uint64_t model_fingerprint,
        const uint8_t* in,size_t size) {
    constexpr size_t expected=sizeof(HorizonCheckpointHeader)+
        validation_horizon_slots.size()*(sizeof(HorizonCheckpointEntry)+horizon_ring*17)+4;
    if(!in || size!=expected)return false;
    uint32_t crc=0;std::memcpy(&crc,in+size-4,4);
    if(crc!=id_crc32(in,size-4))return false;
    HorizonCheckpointHeader header{};
    std::memcpy(&header,in,sizeof(header));
    if(header.magic!=0x45564831u || header.version!=3 ||
       header.identity!=identity || header.model_fingerprint!=model_fingerprint || header.reserved!=0 ||
       header.revision!=revision_ || header.count!=horizons_.size())return false;
    // Two passes: validate the entire image before changing any live evidence.
    for(bool restore:{false,true}) {
        size_t off=sizeof(header);
        const auto get=[&](void* p,size_t n) {std::memcpy(p,in+off,n);off+=n;};
        size_t horizon_index=0;
        for(auto& h:horizons_) {
            const int64_t minimum_gap=900LL*validation_horizon_slots[horizon_index++];
            HorizonCheckpointEntry e{};get(&e,sizeof(e));
            if(e.count>horizon_ring || e.head>=horizon_ring || e.completed<e.count ||
               (e.count<horizon_ring && e.head!=e.count) ||
               (e.count && (e.last_end_utc<=0 || e.last_end_utc%900 ||
                    e.last_end_utc>last_sample_utc_+900)) ||
               (!e.count && (e.completed || e.last_end_utc)))return false;
            if(restore) {
                new(&h) HorizonState{};h.last_end_utc=e.last_end_utc;
                h.completed=e.completed;h.aborted=e.aborted;h.count=e.count;h.head=e.head;
            }
            std::array<int64_t,horizon_ring> ends{};
            for(size_t j=0;j<horizon_ring;++j) {
                float error=0,bound=0;int64_t end=0;uint8_t regime=0;
                get(&error,4);get(&bound,4);get(&end,8);get(&regime,1);
                if(!id_finite(error) || std::fabs(error)>1040 ||
                   !id_finite(bound) || bound<0 || bound>1000 ||
                   regime>3 || (j<e.count && (regime==0 || end<=0 || end%900 ||
                      end>e.last_end_utc)) || (j>=e.count && (end || regime)))return false;
                ends[j]=end;
                if(restore)h.recent[j]={error,bound,end,regime};
            }
            int64_t previous=0;
            for(size_t j=0;j<e.count;++j) {
                const auto end=ends[(e.head+horizon_ring-e.count+j)%horizon_ring];
                if(previous && end-previous<minimum_gap)return false;
                previous=end;
            }
            if(previous!=e.last_end_utc)return false;
        }
    }
    return true;
}

namespace {
struct FrozenHeader {
    uint32_t magic=0x454E4631u,version=1,identity=0,model_bytes=0,validation_bytes=0,reserved=0;
    int64_t since=0,electric_utc=0;
    uint32_t electric_count=0,electric_heat=0;
    double electric_sq=0,electric_err_sq=0;
};
}
bool BuildingIdentifier::save_frozen(uint32_t identity,uint8_t* out,size_t cap,size_t& used) const {
    used=0;
    if(!frozen() || !identity || !out || cap<sizeof(FrozenHeader)+blob_capacity+validation_blob_capacity+4)return false;
    FrozenHeader h{};h.identity=identity;h.since=frozen_since_;
    h.electric_utc=frozen_electric_utc_;h.electric_count=frozen_electric_count_;
    h.electric_heat=frozen_electric_heat_;h.electric_sq=frozen_electric_sq_;
    h.electric_err_sq=frozen_electric_err_sq_;
    size_t model=0,validation=0;
    auto* body=out+sizeof(h);
    if(!save(identity,body,cap-sizeof(h)-4,model) ||
       !save_validation(identity,checkpoint_fingerprint(body,model),body+model,
                        cap-sizeof(h)-model-4,validation))return false;
    h.model_bytes=model;h.validation_bytes=validation;
    std::memcpy(out,&h,sizeof(h));
    size_t n=sizeof(h)+model+validation;
    const auto crc=id_crc32(out,n);
    std::memcpy(out+n,&crc,4);used=n+4;
    return true;
}
bool BuildingIdentifier::load_frozen(uint32_t identity,const uint8_t* in,size_t size) {
    if(!in || !identity || size<sizeof(FrozenHeader)+4 || size>frozen_blob_capacity)return false;
    FrozenHeader h{};std::memcpy(&h,in,sizeof(h));
    uint32_t crc=0;std::memcpy(&crc,in+size-4,4);
    if(h.magic!=0x454E4631u || h.version!=1 || h.identity!=identity || h.reserved ||
       h.since<=0 || h.since%900 || h.electric_heat>h.electric_count ||
       h.electric_utc<0 || (h.electric_count && (h.electric_utc<h.since || h.electric_utc%900)) ||
       (!h.electric_count && h.electric_utc) ||
       !id_finite(h.electric_sq) || !id_finite(h.electric_err_sq) ||
       h.electric_sq<0 || h.electric_err_sq<0 || h.model_bytes>blob_capacity || h.validation_bytes>validation_blob_capacity ||
       sizeof(h)+size_t(h.model_bytes)+size_t(h.validation_bytes)+4!=size || crc!=id_crc32(in,size-4))return false;
    const auto* body=in+sizeof(h);
    if(!load(identity,body,h.model_bytes))return false;
    if(!learning_ok_ || !estimate().plausible || last_sample_utc_+900<h.since || h.electric_utc>last_sample_utc_ ||
       !load_validation(identity,checkpoint_fingerprint(body,h.model_bytes),body+h.model_bytes,h.validation_bytes)) {
        reset();return false;
    }
    // Never let an earlier adaptive validation masquerade as fixed-model evidence.
    for(size_t i=0;i<horizons_.size();++i) {
        const auto& lane=horizons_[i];
        for(unsigned j=0;j<lane.count;++j) {
            if(lane.recent[j].end_utc<h.since+900LL*validation_horizon_slots[i]) {
                reset();return false;
            }
        }
    }
    for(unsigned j=0;j<ring_count_;++j)
        if(ring_[j].end_utc<h.since+900LL*static_cast<int64_t>(window_slots)) {reset();return false;}
    frozen_since_=h.since;frozen_electric_utc_=h.electric_utc;
    frozen_electric_count_=h.electric_count;frozen_electric_heat_=h.electric_heat;
    frozen_electric_sq_=h.electric_sq;frozen_electric_err_sq_=h.electric_err_sq;
    clear_short_trace();
    return true;
}

bool BuildingIdentifier::load(uint32_t identity,const uint8_t* in,size_t size) {
    const bool shared=size==sizeof(SharedMeterIdentifierImage);
    const bool has_meter=shared || size==sizeof(MeterIdentifierImage);
    if(!in || (!has_meter && size!=sizeof(IdentifierImage))) return false;
    float reference=-1;
    if(shared) {
        uint32_t kind=0,crc=0;
        std::memcpy(&kind,in+offsetof(SharedMeterIdentifierImage,kind),sizeof(kind));
        std::memcpy(&reference,in+offsetof(SharedMeterIdentifierImage,baseload_reference_w),sizeof(reference));
        std::memcpy(&crc,in+offsetof(SharedMeterIdentifierImage,crc),sizeof(crc));
        if(kind!=shared_meter_kind || crc!=id_crc32(in,offsetof(SharedMeterIdentifierImage,crc)) ||
           !id_finite(reference) || (reference!=-1 && (reference<0 || reference>20000)))return false;
    }
    MeterIdentifierImage image{};
    std::memcpy(&image,in,has_meter?sizeof(image):size);
    if(shared && !image.meter_identity)return false;
    const auto& b=image.model;
    if(has_meter && image.crc!=id_crc32(in,offsetof(MeterIdentifierImage,crc)))
        return false;
    if(b.magic!=identifier_magic || b.version!=blob_version+(variable_setpoints_?1u:0u) ||
       b.size!=sizeof(IdentifierImage) || b.identity!=identity ||
       b.crc!=id_crc32(reinterpret_cast<const uint8_t*>(&b),offsetof(IdentifierImage,crc)))
        return false;
    for(size_t i=0;i<thermal_n;++i) {
        if(!id_finite(b.thermal.theta[i]) || !id_finite(b.window_theta[i])) return false;
        for(size_t j=0;j<thermal_n;++j) if(!id_finite(b.thermal.p[i][j])) return false;
    }
    for(size_t i=0;i<electric_n;++i) {
        if(!id_finite(b.electric.theta[i])) return false;
        for(size_t j=0;j<electric_n;++j) if(!id_finite(b.electric.p[i][j])) return false;
    }
    if(b.ring_count>window_ring || b.ring_head>=window_ring || b.window_count>window_slots ||
       b.prev_heat<-1 || b.prev_heat>1 || !id_finite(b.window_pred))
        return false;
    // Every potentially failing validation is above this point. Rebuild
    // the existing object in place rather than nesting two full model
    // copies on the optimizer's internal stack. Rejected images leave the
    // previous model untouched.
    reset();
    auto& x=*this;
    x.thermal_=b.thermal;
    if(has_meter) {
        x.electric_meter_identity_=image.meter_identity;
        x.electric_incremental_=shared;
        x.baseload_reference_w_=reference;
        x.electric_=b.electric;
        x.elec_on_=b.elec_on;
        x.elec_err_sq_=b.elec_err_sq;x.elec_sq_=b.elec_sq;
    }
    x.prev_slot_utc_=b.prev_slot_utc;x.window_next_utc_=b.window_next_utc;
    x.last_sample_utc_=b.last_sample_utc;x.prev_heat_=static_cast<int8_t>(b.prev_heat);
    x.samples_=b.samples;x.heating_=b.heating;x.off_=b.off;x.starts_=b.starts;
    x.stops_=b.stops;x.skipped_=b.skipped;
    x.outdoor_min_=b.outdoor_min;x.outdoor_max_=b.outdoor_max;
    x.start_outdoor_sum_=b.start_outdoor_sum;x.stop_outdoor_sum_=b.stop_outdoor_sum;
    x.learning_ok_=b.learning_ok!=0;x.window_active_=b.window_active!=0;
    x.was_calibrated_=b.was_calibrated!=0;x.window_switch_=static_cast<uint8_t>(b.window_switch);
    std::memcpy(x.window_theta_,b.window_theta,sizeof(x.window_theta_));
    x.window_pred_=b.window_pred;x.window_sq_=b.window_sq;x.window_max_=b.window_max;
    x.window_count_=b.window_count;
    for(size_t i=0;i<window_ring;++i) x.ring_[i]=b.ring[i];
    x.ring_count_=b.ring_count;x.ring_head_=b.ring_head;
    x.windows_aborted_=b.windows_aborted;x.revision_=b.revision;
    x.refresh_state();
    return true;
}
} // namespace enevina::cottage
