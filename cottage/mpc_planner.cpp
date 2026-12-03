#include "cottage/mpc_planner.hpp"
#include "cottage/mitsubishi_control_policy.hpp"
#include <algorithm>
#include <cmath>
#include <chrono>
#include <limits>
#include <new>

namespace enevina::cottage {
namespace {
bool choose_setpoints(const PumpHeatingLimits& limits,const ComfortBand& band,
                      double thermostat_band,MpcRunControls& controls) {
    if(!limits.heating || !std::isfinite(limits.step_c) || limits.step_c<=0 ||
       !std::isfinite(limits.minimum_c) || !std::isfinite(limits.maximum_c) ||
       limits.minimum_c<5 || limits.maximum_c>35 || limits.minimum_c>limits.maximum_c)
        return false;
    const double candidates[]={band.lower_c,band.target_c,
        band.target_c+thermostat_band,band.upper_c+thermostat_band};
    controls.heat_setpoint_count=0;
    controls.permit_off=limits.off;
    for(const auto raw:candidates) {
        const double setpoint=limits.quantized(raw);
        if(!limits.accepts(setpoint))return false;
        if(controls.heat_setpoint_count==0 ||
           setpoint>controls.heat_setpoints_c[controls.heat_setpoint_count-1])
            controls.heat_setpoints_c[controls.heat_setpoint_count++]=setpoint;
    }
    return true;
}
}
bool price_control_dominates(const PlannerInput& in,const Parameters& p,const State& initial,
                             const Period* periods,size_t available,size_t priced,
                             const MpcResult& mpc,double terminal_min_c) {
    if(!periods || mpc.status!=MpcStatus::Ok || !mpc.count || mpc.count>available ||
       priced<mpc.count || mpc.count>max_horizon_slots || !std::isfinite(mpc.final_c) ||
       !std::isfinite(mpc.cost_eur) || !std::isfinite(terminal_min_c))return false;
    BootstrapInput input{};
    input.heating=in.pump_limits;
    input.indoor_fresh=true;
    input.desired_room_c=in.target_c;
    input.below_native_minimum_cycle=input.heating.off && input.heating.heating;
    input.price_limit_scale=in.currency_scale;
    input.min_price_advantage_eur_per_kwh=0.005*in.currency_scale;
    size_t window=0;
    std::array<double,16> prices{};
    if(!apply_profile(input,in.profile,in.limits.min_c,in.limits.max_c,
                      in.price_advantage_fraction,window) || window>prices.size())return false;
    // The true price policy may have more tariff data than the weather
    // bridge did. Do not compare if we cannot reproduce its look-ahead.
    if(std::min(priced,mpc.count-1+window)>available)return false;
    State current=initial;
    double request=current.heat_requested?in.pump_setpoint_c:0;
    double baseline_cost=0;
    unsigned starts=0;
    for(size_t i=0;i<mpc.count;++i) {
        const auto n=std::min(window,priced-i);
        for(size_t k=0;k<n;++k)prices[k]=periods[i+k].total_price_eur_per_kwh;
        input.indoor_c=current.indoor_c;
        input.next_total_prices=prices.data();
        input.price_count=n;
        input.prices_contiguous_and_fresh=n>=8;
        ControlSnapshot gate{};
        gate.armed=gate.heating_mode=gate.temperature_fresh=gate.market_fresh=true;
        gate.cn105_link_fresh=gate.bridge_get_ok=true;
        gate.current_heat=current.heat_requested;
        gate.current_setpoint_c=request;
        gate.ms_since_mode_change=current.minutes_in_mode*60000u;
        gate.proposal=bootstrap_price_decision(input);
        if(gate.proposal.action==BootstrapAction::Unavailable)return false;
        const auto action=choose_pump_control(gate,in.pump_limits,HeatTransition::Combined);
        if(action.step==ControlStep::SetOff)request=0;
        else if(action.step!=ControlStep::None)request=action.target_c;
        starts+=request>0 && !current.heat_requested;
        const auto step=advance_setpoint(p,current,periods[i],request);
        current=step.next;
        if(!std::isfinite(current.indoor_c) || !std::isfinite(step.cost_eur) ||
           current.indoor_c<p.planning_min_c+p.planning_uncertainty_c+periods[i].lower_margin_c ||
           current.indoor_c>p.maximum_indoor_c-periods[i].upper_margin_c)return false;
        baseline_cost+=step.cost_eur;
    }
    // Both results preserve the planned minimum and end at equivalent
    // temperature (0.05 C numerical resolution for stock comparison).
    if(current.indoor_c+1e-8<terminal_min_c || std::fabs(current.indoor_c-mpc.final_c)>0.05)
        return false;
    const auto difference=baseline_cost-mpc.cost_eur;
    return difference<-1e-8 || (std::fabs(difference)<=1e-8 && starts<mpc.starts);
}

MpcResult optimize_forced_off_recovery(const Parameters& p,const State& initial,
    Period* periods,size_t count,size_t memory_budget_bytes,
    const MpcRunControls& controls,double& robust_deficit_c) {
    robust_deficit_c=0;
    MpcResult rejected{};
    rejected.status=MpcStatus::Infeasible;
    if(!periods || count<2 || count>max_horizon_slots || p.variable_setpoints ||
       !p.identified_response || initial.heat_requested ||
       p.min_off_minutes!=slot_minutes || initial.minutes_in_mode>=p.min_off_minutes ||
       controls.evaluate_first_quarter_switches || !valid(p,initial,periods[0]))
        return rejected;
    const double floor=p.planning_min_c+p.planning_uncertainty_c;
    if(initial.indoor_c<=floor)return rejected;
    const auto coast=advance(p,initial,periods[0],false);
    const double end=coast.next.indoor_c;
    const double robust_floor=floor+periods[0].lower_margin_c;
    // The uncontrollable interval may miss the robust target, but never
    // authorize a plan predicted to cross the nominal room floor or the
    // robust upper limit. No adjustment of later or terminal constraints.
    if(!std::isfinite(end) || end<floor || end>=robust_floor ||
       end>p.maximum_indoor_c-periods[0].upper_margin_c)return rejected;
    const double original=periods[0].lower_margin_c;
    const double deficit=robust_floor-end;
    periods[0].lower_margin_c=std::max(0.0,end-floor-1e-6);
    auto result=optimize(p,initial,periods,count,memory_budget_bytes,controls);
    periods[0].lower_margin_c=original;
    if(result.status==MpcStatus::Ok) {
        if(result.count!=count || result.heat_16_c[0] || result.within_first_quarter.minute)
            return rejected;
        robust_deficit_c=deficit;
    }
    return result;
}

MpcResult optimize_stable_off_coast(const Parameters& p,const State& initial,
    Period* periods,size_t count,const CalibrationReport& cal,int64_t now,double target) {
    MpcResult result{};result.status=MpcStatus::Infeasible;
    if(!periods || count<2 || count>cal.stable_off.size() || !valid(p) || p.variable_setpoints ||
       !p.identified_response || !p.identified_electric || p.electric_intercept_kw!=0 ||
       initial.heat_requested || initial.minutes_in_mode<std::max(p.min_off_minutes,slot_minutes) ||
       !std::isfinite(initial.indoor_c) || !std::isfinite(target) ||
       initial.indoor_c<target || initial.indoor_c>p.maximum_indoor_c ||
       target<p.planning_min_c+p.planning_uncertainty_c ||
       qualify_stable_off_horizon(cal,now,initial.indoor_c)!=cal.stable_off.size())return result;
    const double alpha=std::exp(-p.loss_kw_per_c*slot_hours/p.thermal_mass_kwh_per_c);
    if(!(alpha>0 && alpha<1))return result;
    std::array<Period,4> checked{};
    State state=initial;
    double lowest=initial.indoor_c;
    for(unsigned i=0;i<count;++i) {
        const auto q=qualify_stable_off(cal,now,i+1,initial.indoor_c);
        if(!q.slots)return result;
        const auto& e=cal.stable_off[i];
        // The global learned-weather gate still applies. Charge an extra
        // directional margin for even modest extrapolation from the OFF
        // evidence domain, using the exact affine OFF response.
        double extra=0;
        for(unsigned j=0;j<=i;++j) {
            const double to=periods[j].outdoor_c;
            if(!std::isfinite(to) ||
               to<e.outdoor_min_c-CalibrationLimits::outdoor_margin_c ||
               to>e.outdoor_max_c+CalibrationLimits::outdoor_margin_c)return result;
            extra=alpha*extra+(1-alpha)*std::fabs(to-std::clamp(to,e.outdoor_min_c,e.outdoor_max_c));
        }
        auto& d=checked[i];d=periods[i];
        if(!std::isfinite(d.total_price_eur_per_kwh) || d.total_price_eur_per_kwh<0 ||
           d.defrost_capacity_factor!=1)return result;
        d.lower_margin_c=q.lower_margin_c+extra;d.upper_margin_c=q.upper_margin_c+extra;
        if(!valid(p,state,d))return result;
        const auto step=advance(p,state,d,false);
        state=step.next;
        if(!std::isfinite(state.indoor_c) || step.electric_kwh!=0 || step.cost_eur!=0 ||
           state.indoor_c<p.planning_min_c+p.planning_uncertainty_c+d.lower_margin_c ||
           state.indoor_c>p.maximum_indoor_c-d.upper_margin_c)return result;
        lowest=std::min(lowest,state.indoor_c);
    }
    // Same nominal terminal target and robust comfort floor, using the
    // relevant conditional prediction envelope. No claim about extra stock
    // value: this is a zero incremental bill path for a previously infeasible
    // horizon, not a way to displace an existing feasible heating plan.
    if(state.indoor_c<target)return result;
    for(size_t i=0;i<count;++i)periods[i]=checked[i];
    result.status=MpcStatus::Ok;result.count=count;
    result.minimum_c=lowest;result.final_c=state.indoor_c;
    return result;
}

PlannerOutput plan_mpc(const PlannerInput& in,PlanRow* rows) {
    CalibrationReport scratch{};
    PlannerOutput out{};
    plan_mpc_into(in,rows,scratch,out);
    return out;
}
void plan_mpc_into(const PlannerInput& in,PlanRow* rows,
                   CalibrationReport& cal,PlannerOutput& out) {
    new(&out) PlannerOutput{};
    constexpr double nan=std::numeric_limits<double>::quiet_NaN();
    out.energy_kwh=out.cost=nan;
    MpcPlanRecord& rec=out.record;
    rec.computed_utc=in.now_utc;
    rec.first_utc=(in.now_utc/900)*900;
    rec.mode_generation=in.mode_generation;
    rec.defrost_reports=in.defrost_reports;
    rec.config_generation=in.config_generation;
    rec.settings_generation=in.settings_generation;
    rec.forecast=in.forecast;
    rec.target_c=in.target_c;
    rec.limits=in.limits;
    rec.profile=in.profile;
    rec.initial_heat=in.pump_heat;
    rec.initial_mode_minutes=in.minutes_in_mode;
    rec.low_temperature_cycle=in.low_temperature_cycle && low_temperature_room_target(in.target_c);
    rec.maintenance_storage=rec.low_temperature_cycle && in.maintenance_storage;
    const auto no_plan=[&](MpcFallback why) {rec.has_plan=false;rec.planning_fallback=why;};
    if(in.pump_defrost_hold && in.pump_heat)return no_plan(MpcFallback::DefrostHold);
    if(!in.identifier) return no_plan(MpcFallback::ModelLearning);
    rec.variable_setpoints=in.identifier->variable_setpoints();
    if(rec.variable_setpoints)rec.initial_setpoint_c=in.pump_setpoint_c;
    in.identifier->report_into(cal,in.now_utc);
    rec.model_revision=cal.revision;
    const auto general=qualify_horizon(cal,in.now_utc);
    // A maintenance controller can economically retain an already OFF
    // request on its own verified no-switch trajectory. Keep the two
    // qualifications distinct: never run the general HEAT search on an
    // OFF-only certificate, nor grant HEAT authority from it.
    const bool coast_only=general.slots<mpc_min_horizon_slots && rec.maintenance_storage &&
        !rec.variable_setpoints && in.meter_incremental && !in.meter_pump_only &&
        !in.require_pump_energy_model && !in.controls.evaluate_first_quarter_switches &&
        !in.pump_heat && in.minutes_in_mode>=slot_minutes &&
        qualify_stable_off_horizon(cal,in.now_utc,in.indoor_c)==mpc_min_horizon_slots;
    if(!general.slots && !coast_only)
        return no_plan(cal.state==CalibrationState::Degraded?MpcFallback::ModelDegraded:
            cal.state==CalibrationState::Validating?MpcFallback::ModelValidating:
            MpcFallback::ModelLearning);
    if(!in.heating_allowed) return no_plan(MpcFallback::NoHeatingMode);
    ComfortBand band{};
    {   ComfortBand model_band{};
        // A target outside the HEAT 16 C model is reported as such; a target
        // inside it with malformed / contradictory owner limits is reported
        // as invalid limits. The MPC never invents other limits.
        if(!in.target_valid || !mpc_comfort_band(in.target_c,model_band,{},rec.variable_setpoints,rec.maintenance_storage))
            return no_plan(MpcFallback::TargetOutsideModel);
        if(!mpc_comfort_band(in.target_c,band,in.limits,rec.variable_setpoints,rec.maintenance_storage))
            return no_plan(MpcFallback::ComfortLimitsInvalid);
    }
    if(rec.variable_setpoints)apply_mpc_profile(band,in.profile);
    rec.band=band;
    if(!in.temperature_fresh || !std::isfinite(in.indoor_c))
        return no_plan(MpcFallback::TemperatureStale);
    if(!in.pump_state_known) return no_plan(MpcFallback::PumpStateUnknown);
    if(!rec.variable_setpoints &&
       (!in.pump_limits.accepts(cn105_minimum_heat_setpoint_c) || !in.pump_limits.off))
        return no_plan(MpcFallback::PumpStateUnknown);
    if(in.indoor_c>band.upper_c) return no_plan(MpcFallback::AboveComfortCeiling);
    if(!in.horizon || in.horizon->bridge.status!=BridgeStatus::Ready)
        return no_plan(in.horizon && (in.horizon->bridge.status==BridgeStatus::Gap ||
            in.horizon->bridge.status==BridgeStatus::BadWeather) &&
            (in.horizon->price_slots>0 || in.horizon->weather_slots>0)?
            MpcFallback::HorizonTooShort:MpcFallback::ForecastUnavailable);
    BridgeResult& b=in.horizon->bridge;
    if(b.count<in.min_slots || b.count>max_horizon_slots)
        return no_plan(MpcFallback::HorizonTooShort);
    if(b.first_utc!=rec.first_utc) return no_plan(MpcFallback::PlanStale);
    const size_t dwell=rec.low_temperature_cycle?cn105_low_temperature_dwell_minutes:30;
    // Include a complete heating/coasting decision at the current dwell
    // limits. The robust comfort envelope and terminal heat-stock minimum
    // still apply to every shorter candidate.
    const size_t minimum=std::max(in.min_slots,2*((dwell+slot_minutes-1)/slot_minutes));
    if(b.count<minimum)return no_plan(MpcFallback::HorizonTooShort);
    const size_t available=b.count;
    const size_t qualified_slots=coast_only?mpc_min_horizon_slots:
        qualify_horizon(cal,in.now_utc,b.count).slots;
    if(qualified_slots<minimum)return no_plan(MpcFallback::ModelValidating);
    if(b.count>qualified_slots) {
        b.count=qualified_slots;in.horizon->limit=HorizonLimit::ModelValidation;
    }
    Parameters p{};
    bool kwh=false;
    // The model may not extrapolate far beyond the outdoor range it learned.
    const ModelEstimate& m=cal.model;
    const double lo=m.outdoor_min_c-CalibrationLimits::outdoor_margin_c;
    const double hi=m.outdoor_max_c+CalibrationLimits::outdoor_margin_c;
    // This gain is fitted to actual room response, including steady
    // indoor equipment such as mining devices. Baseline electrical watts
    // are NOT added a second time to this normalised thermal model.
    // An uncertain weather tail does not invalidate today's supported
    // prefix. Never extrapolate through the first unsupported slot; retain
    // the existing minimum horizon, replay and terminal-temperature gates.
    for(size_t i=0;i<b.count;++i) {
        if(!std::isfinite(b.periods[i].outdoor_c) ||
           b.periods[i].outdoor_c<lo || b.periods[i].outdoor_c>hi) {
            if(i<minimum)return no_plan(MpcFallback::OutdoorOutsideLearned);
            b.count=i;in.horizon->limit=HorizonLimit::LearnedOutdoorRange;
            break;
        }
    }
    const auto build=[&](size_t slots) {
        const auto err=coast_only?
            in.identifier->build_stable_off_parameters_into(in.now_utc,band,
                in.currency_scale,in.indoor_c,p,kwh,cal):
            in.identifier->build_parameters_into(in.now_utc,band,in.meter_pump_only,
                in.currency_scale,p,kwh,in.meter_incremental,slots,cal);
        if(err!=ModelBuildError::None)return err;
        if(rec.low_temperature_cycle) {
            p.min_heat_minutes=cn105_low_temperature_dwell_minutes;
            p.min_off_minutes=cn105_low_temperature_dwell_minutes;
        }
        return ModelBuildError::None;
    };
    Period* periods=b.periods.data();
    const State initial{in.indoor_c,in.pump_heat,in.minutes_in_mode};
    MpcRunControls controls=in.controls;
    const auto clock=[&]() -> uint64_t {
        if(controls.monotonic_now_ms)return controls.monotonic_now_ms(controls.clock_context);
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    };
    const uint64_t begun=clock();
    const uint32_t budget=controls.runtime_budget_ms;
    const bool short_binary_search=rec.maintenance_storage && !rec.variable_setpoints &&
        !in.controls.evaluate_first_quarter_switches;
    const bool all_searches_exact=short_binary_search && b.count<=exact_fixed_horizon_slots;
    controls.verify_short_fixed_feasibility=short_binary_search;
    size_t count=b.count;
    while(true) {
        const auto error=build(count);
        if(error==ModelBuildError::NotCalibrated)return no_plan(MpcFallback::ModelValidating);
        if(error!=ModelBuildError::None && error!=ModelBuildError::OutsideDomain)
            return no_plan(MpcFallback::SolverFailed);
        if(error==ModelBuildError::None) {
            if(rec.maintenance_storage && !kwh)return no_plan(MpcFallback::MaintenanceElectricLearning);
            if(in.require_pump_energy_model && (!kwh || !in.meter_pump_only || m.electric_incremental))
                return no_plan(MpcFallback::PumpElectricLearning);
            controls.evaluate_first_quarter_switches=in.controls.evaluate_first_quarter_switches && kwh;
            const double gain_kw=std::clamp(m.gain_rise_k*p.loss_kw_per_c,-29.0,29.0);
            if(coast_only) {
                for(size_t i=0;i<count;++i)periods[i].internal_gain_kw=gain_kw;
                const auto t=clock();
                if(t<begun || t-begun>=budget ||
                   (controls.cancel_requested && controls.cancel_requested(controls.cancel_context)))
                    return no_plan(MpcFallback::SolverTimeout);
                out.result=optimize_stable_off_coast(p,initial,periods,count,cal,in.now_utc,band.target_c);
                const auto done=clock();
                if(done<begun || done-begun>=budget ||
                   (controls.cancel_requested && controls.cancel_requested(controls.cancel_context)))
                    return no_plan(MpcFallback::SolverTimeout);
                rec.status=out.result.status;
                if(out.result.status==MpcStatus::Infeasible && count>minimum) {
                    --count;
                    in.horizon->limit=HorizonLimit::ModelValidation;
                    continue;
                }
                if(out.result.status!=MpcStatus::Ok)
                    return no_plan(MpcFallback::ModelValidating);
                rec.stable_off_conditioned=true;
                controls.terminal_min_c=std::max(band.target_c,
                    p.planning_min_c+periods[count-1].lower_margin_c);
                break; // OFF certificate NEVER enters the general search
            }
            bool envelope_ok=true;
            for(size_t i=0;i<count;++i) {
                periods[i].internal_gain_kw=gain_kw;
                const auto q=qualify_horizon(cal,in.now_utc,i+1);
                periods[i].lower_margin_c=q.lower_margin_c;
                periods[i].upper_margin_c=q.upper_margin_c;
                if(q.slots<i+1 || p.planning_min_c+q.lower_margin_c>
                    p.maximum_indoor_c-q.upper_margin_c)envelope_ok=false;
            }
            if(rec.variable_setpoints) {
                controls.initial_setpoint_c=in.pump_setpoint_c;
                if(controls.setpoint_change_penalty==0)
                    controls.setpoint_change_penalty=p.switching_penalty_eur/2;
                if(!choose_setpoints(in.pump_limits,band,p.thermostat_band_c,controls))
                    return no_plan(MpcFallback::PumpStateUnknown);
                if(rec.low_temperature_cycle) {
                    const double native_min=in.pump_limits.quantized(in.pump_limits.minimum_c);
                    if(!std::isfinite(native_min))return no_plan(MpcFallback::PumpStateUnknown);
                    controls.heat_setpoint_count=1;controls.heat_setpoints_c[0]=native_min;
                }
            }
            // Expected terminal heat stock >= target, while the robust
            // floor and ceiling still apply at the last slot. The measured
            // initial state does not carry a forecast error margin.
            controls.terminal_min_c=std::max(band.target_c,
                p.planning_min_c+periods[count-1].lower_margin_c);
            // Value the usable heat above the terminal floor/target only
            // against the next known slot's real heating deficit and tariff.
            // If no tail is known, do not manufacture a continuation price.
            controls.terminal_value_per_c=0;
            controls.terminal_value_cap_c=0;
            if(count<available) {
                auto tail=periods[count];
                tail.lower_margin_c=tail.upper_margin_c=0;
                tail.internal_gain_kw=gain_kw;
                if(tail.outdoor_c>=lo && tail.outdoor_c<=hi &&
                   std::isfinite(tail.total_price_eur_per_kwh) &&
                   tail.total_price_eur_per_kwh>0) {
                    const State off{controls.terminal_min_c,false,600};
                    const double native=rec.variable_setpoints?
                        in.pump_limits.quantized(std::min(in.pump_limits.maximum_c,
                            band.target_c+p.thermostat_band_c)):cn105_minimum_heat_setpoint_c;
                    const State on{controls.terminal_min_c,true,600};
                    const auto coast=advance_setpoint(p,off,tail,0);
                    const auto heat=advance_setpoint(p,on,tail,native);
                    const double alpha=std::exp(-p.loss_kw_per_c*slot_hours/p.thermal_mass_kwh_per_c);
                    const double response=heat.next.indoor_c-coast.next.indoor_c;
                    const double delta=heat.electric_kwh-coast.electric_kwh;
                    if(response>0 && delta>0 && alpha>0 && std::isfinite(coast.next.indoor_c)) {
                        controls.terminal_value_cap_c=std::max(0.0,
                            (controls.terminal_min_c-coast.next.indoor_c)/alpha);
                        controls.terminal_value_per_c=alpha*delta/response*tail.total_price_eur_per_kwh;
                    }
                }
            }
            if(envelope_ok && controls.terminal_min_c<=p.maximum_indoor_c-periods[count-1].upper_margin_c &&
               in.indoor_c<=p.maximum_indoor_c) {
                const auto now=clock();
                if(now<begun || now-begun>=budget)return no_plan(MpcFallback::SolverTimeout);
                controls.runtime_budget_ms=budget-static_cast<uint32_t>(now-begun);
                out.result=optimize(p,initial,periods,count,in.memory_budget_bytes,controls);
                // Only the existing fixed-setpoint CN105 maintenance
                // regime, with no explicit owner minimum, may plan recovery
                // through an uncontrollable first OFF quarter. The nominal
                // comfort floor and all subsequent robust margins stay intact.
                if(out.result.status==MpcStatus::Infeasible && rec.maintenance_storage &&
                   count>=mpc_min_horizon_slots && !rec.variable_setpoints && in.limits.min_c==0 &&
                   !initial.heat_requested && initial.minutes_in_mode<p.min_off_minutes) {
                    const auto retry_now=clock();
                    if(retry_now<begun || retry_now-begun>=budget)
                        return no_plan(MpcFallback::SolverTimeout);
                    controls.runtime_budget_ms=budget-static_cast<uint32_t>(retry_now-begun);
                    double deficit=0;
                    auto recovery=optimize_forced_off_recovery(p,initial,periods,count,
                        in.memory_budget_bytes,controls,deficit);
                    out.result=recovery;
                    if(recovery.status==MpcStatus::Ok) {
                        rec.forced_off_recovery=true;
                        rec.recovery_robust_deficit_c=deficit;
                    }
                }
                // If switching is infeasible, qualify the actual no-switch
                // alternative separately. Same hard limits and unchanged
                // HEAT envelopes. No added physical command or permission.
                if(out.result.status==MpcStatus::Infeasible && rec.maintenance_storage &&
                   !rec.variable_setpoints && in.meter_incremental && count<=mpc_min_horizon_slots &&
                   !initial.heat_requested && initial.minutes_in_mode>=p.min_off_minutes &&
                   !controls.evaluate_first_quarter_switches) {
                    if(controls.cancel_requested && controls.cancel_requested(controls.cancel_context))
                        return no_plan(MpcFallback::SolverTimeout);
                    const auto coast_now=clock();
                    if(coast_now<begun || coast_now-begun>=budget)
                        return no_plan(MpcFallback::SolverTimeout);
                    const auto coast=optimize_stable_off_coast(p,initial,periods,count,cal,in.now_utc,band.target_c);
                    if(coast.status==MpcStatus::Ok) {
                        out.result=coast;rec.stable_off_conditioned=true;
                        controls.terminal_min_c=std::max(band.target_c,
                            p.planning_min_c+periods[count-1].lower_margin_c);
                    }
                }
                if(out.result.status==MpcStatus::Ok)break;
                rec.status=out.result.status;
                if(out.result.status!=MpcStatus::Infeasible && out.result.status!=MpcStatus::ReplayFailed)
                    return no_plan(fallback_for_status(out.result.status));
            } else {
                rec.status=out.result.status=MpcStatus::Infeasible;
            }
        }
        // A qualified horizon covers its shorter leads. Re-solve them
        // with their own terminal target and the same robust margins.
        // Leave the schedule for other pump and horizon types unchanged.
        size_t shorter=0;
        if(short_binary_search && count<=exact_fixed_horizon_slots && count>minimum)shorter=count-1;
        else for(auto n:validation_horizon_slots)
            if(n>=minimum && n<count)shorter=n;
        if(!shorter) {
            if(error==ModelBuildError::OutsideDomain)return no_plan(MpcFallback::TargetOutsideModel);
            return no_plan(all_searches_exact && out.result.status==MpcStatus::Infeasible?
                MpcFallback::NoFeasiblePlan:MpcFallback::SolverFailed);
        }
        count=shorter;in.horizon->limit=HorizonLimit::ModelValidation;
    }
    b.count=count;
    if(in.require_pump_energy_model && price_control_dominates(in,p,initial,periods,available,
            in.horizon->price_slots,out.result,controls.terminal_min_c))
        return no_plan(MpcFallback::PriceControlDominates);
    out.params=p;
    for(size_t i=0;i<count;++i)out.uncertainty_c=std::max({out.uncertainty_c,periods[i].lower_margin_c,periods[i].upper_margin_c});
    out.energy_in_kwh=kwh;
    out.energy_incremental=kwh && cal.model.electric_incremental;
    rec.status=out.result.status;
    rec.count=out.result.count;
    if(out.result.status!=MpcStatus::Ok || out.result.count==0)
        return no_plan(fallback_for_status(out.result.status));
    rec.has_plan=true;
    rec.planning_fallback=MpcFallback::None;
    rec.first_heat=out.result.heat_16_c[0]!=0;
    rec.first_setpoint_c=out.result.setpoint_c100[0]/100.0;
    rec.within_first_quarter=out.result.within_first_quarter;
    State s=initial;
    double energy=0,cost=0;
    for(size_t i=0;i<out.result.count;++i) {
        const double setpoint=out.result.setpoint_c100[i]/100.0;
        const bool heat=setpoint>0;
        const auto timing=i==0?out.result.within_first_quarter:FirstQuarterSwitch{};
        const Step st=replay_first_quarter(p,s,periods[i],setpoint,timing);
        s=st.next;
        energy+=st.electric_kwh;cost+=st.cost_eur;
        if(rows) {
            PlanRow& r=rows[i];
            r.utc=b.first_utc+static_cast<int64_t>(i)*900;
            r.heat=heat;r.setpoint_c=setpoint;r.within_slot=timing;
            r.indoor_c=s.indoor_c;r.outdoor_c=periods[i].outdoor_c;
            r.price=periods[i].total_price_eur_per_kwh;
            r.energy_kwh=kwh?st.electric_kwh:nan;
            r.cost=kwh?st.cost_eur:nan;
        }
    }
    out.rows=rows?out.result.count:0;
    if(kwh) {out.energy_kwh=energy;out.cost=cost;}
}
} // namespace enevina::cottage
