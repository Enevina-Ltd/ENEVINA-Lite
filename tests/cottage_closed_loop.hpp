#pragma once
// Independent closed-loop comparison harness (host only, SIMULATION).
//
// A "true" building + heat pump (cottage/physics.hpp advance() with its own
// parameters, after-heat, start delay, a time-varying solar gain the models
// do not know, sensor noise and outdoor-forecast error) is driven by three
// controllers on identical weather, prices and initial state:
//   * thermostat          : room target +/- 0.5 C, 30-minute mode dwell
//   * Lite price control  : the existing bootstrap_price_decision()
//   * calibrated MPC      : BuildingIdentifier (learned from the plant's own
//                           measurements) -> plan_mpc() -> arbitrate() ->
//                           price control -> thermostat, re-planned every
//                           slot, only the first decision executed.
// Nothing here is a device test or a field result.
#include "cottage/building_identification.hpp"
#include "cottage/model_authority.hpp"
#include "cottage/learning_trace.hpp"
#include "cottage/mitsubishi_control_policy.hpp"
#include "cottage/optimization_profile.hpp"
#include "pump/adapter_catalog.hpp"
#include "cottage/finnish_tariff.hpp"
#include "cottage/forecast_bridge.hpp"
#include "cottage/mpc_arbiter.hpp"
#include "cottage/mpc_planner.hpp"
#include "cottage/price_bootstrap.hpp"
#include "forecast/pricing.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace closed_loop {
using namespace enevina::cottage;

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed):s(seed*6364136223846793005ULL+1442695040888963407ULL){}
    double uniform() {
        s=s*6364136223846793005ULL+1442695040888963407ULL;
        return ((s>>11)+0.5)*(1.0/9007199254740992.0);
    }
    double normal() {
        const double u=uniform(),v=uniform();
        return std::sqrt(-2.0*std::log(u))*std::cos(6.283185307179586*v);
    }
};

inline Parameters true_cottage() {
    Parameters p{};
    p.thermal_mass_kwh_per_c=2.0;
    p.loss_kw_per_c=0.12;
    p.heat_kw_at_zero_c=3.2;
    p.heat_kw_change_per_outdoor_c=0.03;
    p.minimum_heat_kw=1.0;
    p.cop_at_zero_c=2.8;
    p.cop_change_per_outdoor_c=0.04;
    p.minimum_cop=1.2;p.maximum_cop=5.0;
    p.heat_standby_kw=0.012;p.off_standby_kw=0.002;
    p.startup_electric_kwh=0.05;
    p.startup_delay_minutes=3.0;
    p.stop_afterheat_kwh=0.05;
    p.planning_min_c=5.0;p.critical_c=5.0;
    p.maximum_indoor_c=16.0;
    p.min_heat_minutes=15;p.min_off_minutes=15;
    return p;
}

struct Scenario {
    std::string name, description;
    int64_t t0=0;                 // evaluation start (UTC, 00:00 local)
    size_t learn_slots=14*96;     // history learned under price control
    size_t eval_slots=3*96;
    double target_c=12.0;
    double initial_c=12.0;
    Parameters plant=true_cottage();
    double base_gain_kw=0.10, solar_peak_kw=0.30;
    // Per-slot data covering learn + eval (index 0 = t0 - learn_slots*900).
    std::vector<double> outdoor, spot;
    // Outages (slot index ranges inside the evaluation window).
    size_t sensor_out_begin=0, sensor_out_end=0;
    size_t weather_out_begin=0, weather_out_end=0;
    size_t price_out_begin=0, price_out_end=0;
    // Identifier prior: a deliberately wrong capacity/lift guess.
    bool wrong_prior=false;
    bool meter_pump_only=false;
    bool fixed_model_authority=false;
    // Extended simulator: all values below are explicit SYNTHETIC test
    // fixtures, not manufacturer performance curves or verified capabilities.
    std::string adapter_id, pump_profile, test_case;
    enevina::PumpHeatingLimits limits{16,26,0.5,true,true};
    ComfortLimits comfort{};
    OptimizationProfile profile=OptimizationProfile::Balanced;
    bool fixed_cn105_maintenance=false, incremental_meter=false;
    bool require_pump_energy_model=false, read_only=false;
    double sensor_noise_c=0.03, forecast_error_scale=1.5;
    double warm_gain_kw=0;
    size_t warm_begin=0,warm_end=0;
    size_t link_out_begin=0,link_out_end=0;
    size_t defrost_begin=0,defrost_end=0;
    size_t reject_begin=0,reject_end=0;
    size_t meter_out_begin=0,meter_out_end=0;
    size_t reboot_slot=static_cast<size_t>(-1);
    // Warmup is common price-control history; no discontinuous eval reset.
    bool extended() const {return !adapter_id.empty();}
};

inline enevina::Tariff tariff_for(int64_t utc,double spot) {
    bool day=false;
    finnish_day_transfer(utc,day);
    enevina::Tariff t{};
    t.spot_eur_per_kwh=spot;
    t.margin_eur_per_kwh=0.0049;
    t.transfer_eur_per_kwh=day?0.0345:0.0210;
    t.electricity_tax_eur_per_kwh=0.02827515;
    t.vat_rate=0.255;
    t.electricity_tax_includes_vat=true;
    return t;
}
inline double total_price(int64_t utc,double spot) {
    double total=0;
    enevina::calculate_total_price(tariff_for(utc,spot),total);
    return total;
}
inline bool sim_pricer(void*,int64_t utc,double spot,double& total) {
    return enevina::calculate_total_price(tariff_for(utc,spot),total);
}

// Day-ahead availability: prices for the next local day appear at 12:00 UTC
// (~14 EET); before that only today's local day is known.
inline int64_t prices_known_until(int64_t now) {
    const int64_t local=now+2*3600;              // EET (scenarios avoid DST)
    const int64_t day_end=(local/86400+1)*86400-2*3600;
    const int64_t local_hour=(local%86400)/3600;
    return local_hour>=14?day_end+86400:day_end;
}

struct Metrics {
    std::string controller;
    double cost=0, electric_kwh=0, thermal_kwh=0;
    double final_c=0, min_c=1e9, max_c=-1e9;
    double below_kh=0, above_kh=0;   // degree-hours outside the comfort band
    unsigned violation_slots=0, starts=0;
    double equalized_cost=0;         // cost + energy to return to the initial state
    unsigned mpc_active=0, mpc_attempts=0, solver_failures=0;
    unsigned authority_generation=0;
    unsigned learned_range_limited_plans=0, invalid_learned_range_plans=0;
    unsigned calibrated_at_slot=0;   // 0 = calibrated before evaluation
    bool calibrated_at_end=false;
    double solve_ms_max=0, solve_ms_sum=0;
    std::map<std::string,unsigned> fallbacks;
    std::map<std::string,unsigned> solver_status;
    std::string calibration_state;
    unsigned slots=0,mpc_heat=0,mpc_off=0,mpc_hold=0,stable_off_plans=0;
    unsigned mpc_longest_fallback=0,mpc_after_warm=0,mpc_heat_after_warm=0;
    unsigned writes=0, unconfirmed_blocked_proposals=0, unsafe_writes=0, invalid_setpoints=0;
    unsigned mpc_applied=0, mpc_not_applied=0,mpc_heat_applied=0;
    unsigned longest_off_slots=0,longest_idle_slots=0,warm_slots=0,warm_mpc_applied=0;
    unsigned fault_slots=0, fault_mpc_slots=0, commands_during_fault=0;
    unsigned mode_dwell_blocks=0, unexpected_dwell_violations=0, compressor_starts=0;
    unsigned learned_samples=0, skipped_samples=0, restored_samples=0, reboot_checks=0;
    unsigned nonfinite_slots=0, journal_refreshes=0, journal_failures=0;
    double start_c=0, max_below_c=0,max_above_c=0;
    std::map<std::string,unsigned> gates;
};

enum class Kind { Thermostat, Price, Mpc };
inline const char* mpc_status_label(MpcStatus s) {
    switch(s) {
    case MpcStatus::Ok:return "OK";
    case MpcStatus::InvalidInput:return "INVALID_INPUT";
    case MpcStatus::UnsafeStart:return "UNSAFE_START";
    case MpcStatus::Infeasible:return "INFEASIBLE";
    case MpcStatus::ResourceLimit:return "RESOURCE_LIMIT";
    case MpcStatus::ReplayFailed:return "REPLAY_FAILED";
    case MpcStatus::Timeout:return "TIMEOUT";
    case MpcStatus::Cancelled:return "CANCELLED";
    }
    return "UNKNOWN";
}

class Harness {
public:
    explicit Harness(const Scenario& s):s_(s),rng_(0xC0FFEEu) {}
    size_t total_slots() const {return s_.learn_slots+s_.eval_slots;}
    int64_t slot_utc(size_t i) const {
        return s_.t0-static_cast<int64_t>(s_.learn_slots)*900+static_cast<int64_t>(i)*900;
    }
    // Forecast issued every 6 h; error grows linearly with lead (deterministic).
    double forecast(size_t issue_slot,size_t target_slot) const {
        const double lead_h=(static_cast<double>(target_slot)-issue_slot)*0.25;
        Rng r(1000+issue_slot);
        const double amp=s_.forecast_error_scale*r.normal();
        return s_.outdoor[std::min(target_slot,s_.outdoor.size()-1)]+
            amp*std::min(1.0,std::max(0.0,lead_h)/24.0);
    }
    size_t last_issue(size_t i) const {return (i/24)*24;}
    bool in(size_t i,size_t b,size_t e) const {
        return i>=s_.learn_slots+b && i<s_.learn_slots+e && e>b;
    }

    Metrics run(Kind kind,BuildingIdentifier* id_out=nullptr) {
        Metrics m{};last_source_="-";
        m.controller=kind==Kind::Thermostat?"thermostat":kind==Kind::Price?
            "lite_price":"calibrated_mpc";
        BuildingIdentifier id(s_.plant.variable_setpoints);
        constexpr uint32_t identity=42;
        const bool need_energy=s_.incremental_meter || s_.require_pump_energy_model ||
            (!s_.extended() && s_.meter_pump_only);
        std::unique_ptr<ModelAuthority> authority;
        if(s_.fixed_model_authority)
            authority=std::make_unique<ModelAuthority>(s_.plant.variable_setpoints);
        if((s_.extended() || authority) && (s_.meter_pump_only || s_.incremental_meter)) {
            id.select_electric_meter(identity,s_.incremental_meter);
            if(s_.incremental_meter) id.note_baseload_regime(170.0);
        }
        CalibrationReport authority_scratch{};
        std::vector<uint8_t> authority_checkpoint(authority?ModelAuthority::blob_capacity:0);
        std::vector<LearningTraceRecord> journal;
        journal.reserve(learning_validation_capacity);
        if(s_.wrong_prior) id.set_prior(4*16.67,3*26.0,50.0);
        Parameters plant=s_.plant;
        State st{s_.initial_c,s_.extended() && s_.read_only,120};
        double setpoint=s_.extended() && plant.variable_setpoints?
            s_.limits.quantized(s_.target_c):16;
        bool compressor=false;
        unsigned fallback_run=0,off_run=0,idle_run=0;
        bool prior_link_ok=true;
        Rng noise(77);
        Rng meter_noise(91);  // separate: sensor noise identical for all controllers
        uint32_t since_change=120;
        const size_t n=total_slots();
        double t_meas=st.indoor_c+s_.sensor_noise_c*noise.normal();
        bool calibrated_logged=false;
        for(size_t i=0;i<n;++i) {
            const bool eval=i>=s_.learn_slots;
            if(i==s_.learn_slots) {
                // Identical initial state for every controller.
                if(!s_.extended()) {
                    st={s_.initial_c,false,120};since_change=120;
                    t_meas=st.indoor_c+s_.sensor_noise_c*noise.normal();
                }
                m.start_c=st.indoor_c;
                if(kind==Kind::Mpc && id.calibrated(slot_utc(i))) calibrated_logged=true;
            }
            const int64_t now=slot_utc(i);
            const bool sensor_ok=!in(i,s_.sensor_out_begin,s_.sensor_out_end);
            const bool weather_ok=!in(i,s_.weather_out_begin,s_.weather_out_end);
            const bool prices_ok=!in(i,s_.price_out_begin,s_.price_out_end);
            const bool link_ok=!in(i,s_.link_out_begin,s_.link_out_end);
            const bool defrost=st.heat_requested && in(i,s_.defrost_begin,s_.defrost_end);
            const bool rejected=in(i,s_.reject_begin,s_.reject_end);
            const bool meter_ok=!in(i,s_.meter_out_begin,s_.meter_out_end);
            // After a simulated read gap, the last actual mode age is not
            // independently established; the real writer must restart dwell.
            if(s_.extended() && link_ok && !rejected && !prior_link_ok)since_change=0;
            prior_link_ok=link_ok && !rejected;
            if(s_.extended() && kind==Kind::Mpc && eval && i-s_.learn_slots==s_.reboot_slot) {
                std::array<uint8_t,BuildingIdentifier::blob_capacity> blob{};
                std::array<uint8_t,BuildingIdentifier::validation_blob_capacity> validation{};
                size_t nblob=0,nvalidation=0;
                const auto n_before=id.samples();
                const bool saved=id.save(identity,blob.data(),blob.size(),nblob);
                const auto fp=BuildingIdentifier::checkpoint_fingerprint(blob.data(),nblob);
                const bool saved_validation=saved && id.save_validation(identity,fp,
                    validation.data(),validation.size(),nvalidation);
                BuildingIdentifier restored(plant.variable_setpoints);
                bool authority_restored=!authority;
                std::unique_ptr<ModelAuthority> restored_authority;
                if(authority) {
                    size_t n=0;
                    restored_authority=std::make_unique<ModelAuthority>(plant.variable_setpoints);
                    authority_restored=authority->save(identity,authority_checkpoint.data(),
                        authority_checkpoint.size(),n) &&
                        restored_authority->load(identity,authority_checkpoint.data(),n) &&
                        restored_authority->generation()==authority->generation();
                    const auto same=[](const BuildingIdentifier* a,const BuildingIdentifier* b) {
                        return (!a && !b) || (a && b && a->revision()==b->revision() &&
                            a->frozen_since()==b->frozen_since());
                    };
                    authority_restored=authority_restored &&
                        same(authority->active(),restored_authority->active()) &&
                        same(authority->candidate(),restored_authority->candidate()) &&
                        same(authority->previous(),restored_authority->previous());
                }
                if(saved_validation && restored.load(identity,blob.data(),nblob) &&
                   restored.load_validation(identity,fp,validation.data(),nvalidation) &&
                   restored.samples()==n_before && authority_restored) {
                    id=restored;
                    if(authority)authority=std::move(restored_authority);
                    m.restored_samples=n_before;
                    ++m.reboot_checks;
                }
            }
            if(s_.extended() && kind==Kind::Mpc && eval &&
               id.samples()>=CalibrationLimits::min_samples && !journal.empty()) {
                if(id.refresh_short_trace(identity,journal.data(),journal.size(),now))
                    ++m.journal_refreshes;
                else ++m.journal_failures;
            }
            // --- price controller inputs (next 8 slots) ---
            BootstrapInput bi{};bi.heating=s_.limits;
            bi.indoor_fresh=sensor_ok;
            bi.indoor_c=t_meas;
            bi.desired_room_c=s_.target_c;
            size_t window=8;
            if(s_.extended()) {
                apply_profile(bi,s_.profile,s_.comfort.min_c,s_.comfort.max_c,0.1,window);
                bi.low_temperature_cycle=bi.below_native_minimum_cycle=s_.fixed_cn105_maintenance;
                bi.maintenance_storage=s_.fixed_cn105_maintenance;
                bi.maintenance_ceiling_c=s_.target_c;
                bi.maintenance_tariff_cost_priority=true;
            }
            std::array<double,96> next{};
            const bool full=prices_ok && i+window<=s_.spot.size() &&
                slot_utc(i+window-1)<prices_known_until(now);
            for(size_t k=0;full && k<window;++k) next[k]=total_price(slot_utc(i+k),s_.spot[i+k]);
            bi.next_total_prices=next.data();bi.price_count=window;
            bi.prices_contiguous_and_fresh=full;
            const BootstrapDecision boot=bootstrap_price_decision(bi);
            BootstrapDecision proposal=boot;
            if(kind==Kind::Thermostat && (!s_.extended() || eval)) {
                BootstrapInput ti=bi;ti.prices_contiguous_and_fresh=false;
                proposal=bootstrap_price_decision(ti);
            } else if(kind==Kind::Mpc && eval) {
                proposal=mpc_proposal(authority?authority->active():&id,i,now,t_meas,sensor_ok,weather_ok,prices_ok,
                                      st,since_change,boot,m,setpoint,link_ok && !rejected,defrost,meter_ok);
                if(s_.extended()) {
                    if(last_source_==std::string("MPC")) {
                        fallback_run=0;
                    } else m.mpc_longest_fallback=std::max(m.mpc_longest_fallback,++fallback_run);
                    if(!sensor_ok || !link_ok || rejected || defrost || !weather_ok || !prices_ok ||
                       (!meter_ok && s_.require_pump_energy_model)) {
                        ++m.fault_slots;
                        if(last_source_==std::string("MPC"))++m.fault_mpc_slots;
                    }
                }
            }
            if(!sensor_ok && kind!=Kind::Mpc && (!s_.extended() || s_.fixed_cn105_maintenance)) {
                ArbiterInput fallback{};
                fallback.temperature_fresh=false;fallback.native_fallback_allowed=true;
                fallback.native_fallback_target_c=s_.target_c;
                fallback.pump_state_known=link_ok;fallback.pump_gateway_request=true;
                fallback.pump_heat=st.heat_requested;fallback.pump_limits=bi.heating;
                fallback.bootstrap=proposal;
                proposal=arbitrate(fallback).proposal;
            }
            bool want=st.heat_requested;
            double requested_setpoint=setpoint;
            if(s_.extended()) {
                // Use the firmware's pure command gate; no simulator I/O
                // or access to actual pumps. Fresh readback is simulated.
                ControlSnapshot gate{};
                gate.armed=!s_.read_only;
                gate.heating_mode=true;gate.temperature_fresh=sensor_ok;
                gate.market_fresh=proposal.action!=BootstrapAction::Unavailable;
                gate.cn105_link_fresh=gate.bridge_get_ok=link_ok && !rejected;
                gate.current_heat=st.heat_requested;
                gate.current_setpoint_c=setpoint;
                gate.native_fallback_authorized=s_.fixed_cn105_maintenance;
                gate.proposal=proposal;
                gate.ms_since_mode_change=since_change*60000u;
                // Defrost is held by the common arbiter / supervisor; the
                // baseline is given the same observation and protection.
                if(defrost)gate.proposal.action=BootstrapAction::Hold;
                auto transition=s_.fixed_cn105_maintenance?HeatTransition::SeparateSetpoint:
                    HeatTransition::Combined;
                auto cmd=choose_pump_control(gate,s_.limits,transition,s_.fixed_cn105_maintenance);
                if(eval) {
                    ++m.gates[control_gate_name(cmd.gate)];
                    if(cmd.gate==ControlBlock::ModeDwell)++m.mode_dwell_blocks;
                    if(rejected && proposal.action!=BootstrapAction::Hold &&
                       proposal.action!=BootstrapAction::Unavailable)++m.unconfirmed_blocked_proposals;
                }
                // A fixed gateway may need separate setpoint and HEAT
                // commands; initial simulated setpoint is already 16 C.
                if(cmd.step!=ControlStep::None) {
                    if(eval) {
                        ++m.writes;
                        if(!link_ok || rejected || defrost || s_.read_only)++m.unsafe_writes;
                        if(!link_ok || rejected || defrost)++m.commands_during_fault;
                    }
                    if(cmd.step==ControlStep::Setpoint || cmd.step==ControlStep::SetHeat) {
                        if(!s_.limits.accepts(cmd.target_c))++m.invalid_setpoints;
                        else requested_setpoint=cmd.target_c;
                    }
                    if(cmd.step==ControlStep::SetHeat)want=true;
                    if(cmd.step==ControlStep::SetOff)want=false;
                    if(eval && want!=st.heat_requested &&
                       !mode_change_allowed(cmd.step,gate.ms_since_mode_change,gate.min_mode_dwell_ms,
                                            gate.proposal,s_.fixed_cn105_maintenance))
                        ++m.unexpected_dwell_violations;
                }
            } else {
                if(proposal.action==BootstrapAction::HeatSetpoint) want=true;
                else if(proposal.action==BootstrapAction::Off) want=false;
                const unsigned dwell=native_thermostat_fallback(proposal)?
                    cn105_low_temperature_dwell_minutes:30;
                if(want!=st.heat_requested && since_change<dwell) want=st.heat_requested;
            }
            if(eval && s_.extended() && kind==Kind::Mpc && last_source_==std::string("MPC")) {
                const bool applied=proposal.action==BootstrapAction::Hold ||
                    (proposal.action==BootstrapAction::Off && !want) ||
                    (proposal.action==BootstrapAction::HeatSetpoint && want &&
                     std::fabs(requested_setpoint-proposal.heat_setpoint_c)<1e-8);
                if(applied) {
                    ++m.mpc_applied;
                    if(proposal.action==BootstrapAction::HeatSetpoint)++m.mpc_heat_applied;
                    if(in(i,s_.warm_begin,s_.warm_end))++m.warm_mpc_applied;
                    if(s_.warm_end>s_.warm_begin && i>=s_.learn_slots+s_.warm_end) {
                        ++m.mpc_after_warm;
                        if(proposal.action==BootstrapAction::HeatSetpoint)++m.mpc_heat_after_warm;
                    }
                } else ++m.mpc_not_applied;
            }
            const bool started=want && !st.heat_requested;
            // --- plant step (truth) ---
            const double solar=s_.solar_peak_kw*std::max(0.0,
                std::sin(6.283185307179586*(((now+2*3600)%86400)/86400.0-0.25)));
            Period actual{s_.outdoor[i],total_price(now,s_.spot[i]),
                          s_.base_gain_kw+solar+(in(i,s_.warm_begin,s_.warm_end)?s_.warm_gain_kw:0),
                          defrost?0.35:1.0};
            const State before=st;
            const unsigned before_dwell=since_change;
            const double t_start_meas=t_meas;
            const Step step=s_.extended()?advance_setpoint(plant,st,actual,want?requested_setpoint:0):
                advance(plant,st,actual,want);
            if(!std::isfinite(step.next.indoor_c) || !std::isfinite(step.electric_kwh) ||
               !std::isfinite(step.cost_eur)) {++m.nonfinite_slots;break;}
            st=step.next;setpoint=requested_setpoint;
            if(s_.extended()) {
                const bool running=step.delivered_thermal_kw>0.01;
                if(eval) {
                    if(running && !compressor)++m.compressor_starts;
                    off_run=want?0:off_run+1;
                    idle_run=running?0:idle_run+1;
                    m.longest_off_slots=std::max(m.longest_off_slots,off_run);
                    m.longest_idle_slots=std::max(m.longest_idle_slots,idle_run);
                    if(in(i,s_.warm_begin,s_.warm_end))++m.warm_slots;
                }
                compressor=running;
            }
            since_change=want!=before.heat_requested?15:std::min(600u,since_change+15);
            t_meas=std::round((st.indoor_c+s_.sensor_noise_c*noise.normal())*100.0)/100.0;
            // --- learning (MPC pipeline only; same as firmware slot close) ---
            if(kind==Kind::Mpc) {
                SlotObservation o{};
                o.slot_utc=now;
                o.indoor_valid=sensor_ok && !in(i+1,s_.sensor_out_begin,s_.sensor_out_end);
                o.indoor_start_c=t_start_meas;o.indoor_end_c=t_meas;
                o.outdoor_valid=weather_ok;
                o.outdoor_c=forecast(last_issue(i),i);
                // The learning history and the evaluation are joined by a
                // state reset (identical initial state for all controllers):
                // tell the identifier, as a reboot would, that continuity broke.
                o.heat_valid=(s_.extended() || i!=s_.learn_slots) && link_ok &&
                    !rejected && !s_.read_only;
                o.heat_requested=want;
                o.in_model_domain=true;
                o.electric_valid=meter_ok;
                o.electric_kwh=std::max(0.0,(step.electric_kwh-
                    (s_.incremental_meter?plant.off_standby_kw*slot_hours:0))*
                    (1.0+0.02*meter_noise.normal()));
                o.meter_pump_only=s_.meter_pump_only;
                o.meter_incremental=s_.incremental_meter;
                o.setpoint_c=want?setpoint:0;
                o.defrost_observed=defrost;
                if(s_.extended()) {
                    o.request_initial_heat=before.heat_requested;
                    o.request_initial_stable=before_dwell>=15 && before.heat_requested==want && link_ok;
                    LearningTraceRecord r{};r.identity=identity;r.set_observation(o);
                    r.set_variable_setpoints(id.variable_setpoints());
                    r.revision_before=id.revision();
                    int previous=-1;
                    id.replay_coefficients(r.thermal_before,r.electric_before,r.previous_slot_utc,previous);
                    r.set_previous_mode(previous);
                    if(authority)authority->observe(o);
                    id.add(o);r.revision_after=id.revision();
                    r.reason=static_cast<uint32_t>(id.last_observation());r.seal();
                    if(journal.size()==learning_validation_capacity)journal.erase(journal.begin());
                    journal.push_back(r);
                } else {
                    if(authority)authority->observe(o);
                    id.add(o);
                }
                if(authority) {
                    if(s_.extended() && id.samples()>=CalibrationLimits::min_samples && !journal.empty())
                        authority->replay(identity,journal.data(),journal.size(),now+900);
                    authority->advance(now+900,need_energy,authority_scratch,[&](const ModelAuthority& model) {
                        size_t n=0;
                        return model.save(identity,authority_checkpoint.data(),authority_checkpoint.size(),n);
                    });
                    authority->consider(id,now+900,authority_scratch,need_energy);
                    m.authority_generation=authority->generation();
                }
                if(eval && !calibrated_logged && id.calibrated(now+900)) {
                    calibrated_logged=true;m.calibrated_at_slot=static_cast<unsigned>(i-s_.learn_slots+1);
                }
            }
            if(!eval) continue;
            ++m.slots;
            if(trace_) {
                std::fprintf(trace_,"%zu,%lld,%.3f,%.2f,%d,%.4f,%s",i-s_.learn_slots,
                    static_cast<long long>(now),st.indoor_c,s_.outdoor[i],want?1:0,
                    total_price(now,s_.spot[i]),last_source_);
                if(s_.extended())std::fprintf(trace_,",%.2f,%.6f,%.6f,%d,%d,%d,%d,%d,%d,%u",
                    want?setpoint:0,step.electric_kwh,step.cost_eur,sensor_ok,link_ok,
                    weather_ok,prices_ok,meter_ok,defrost,id.samples());
                std::fputc('\n',trace_);
            }
            if(started) m.starts++;
            m.cost+=step.cost_eur;m.electric_kwh+=step.electric_kwh;
            m.thermal_kwh+=step.delivered_thermal_kw*slot_hours;
            m.min_c=std::min(m.min_c,st.indoor_c);m.max_c=std::max(m.max_c,st.indoor_c);
            const double lo=s_.extended() && s_.comfort.min_c>0?s_.comfort.min_c:s_.target_c-0.5-0.1;
            const double hi=s_.extended() && s_.comfort.max_c>0?s_.comfort.max_c:
                (plant.variable_setpoints?s_.target_c+0.6:std::min(15.8,s_.target_c+1.0)+0.1);
            m.max_below_c=std::max(m.max_below_c,std::max(0.,lo-st.indoor_c));
            m.max_above_c=std::max(m.max_above_c,std::max(0.,st.indoor_c-hi));
            if(st.indoor_c<lo) {m.below_kh+=(lo-st.indoor_c)*slot_hours;m.violation_slots++;}
            if(st.indoor_c>hi) {m.above_kh+=(st.indoor_c-hi)*slot_hours;m.violation_slots++;}
        }
        m.final_c=st.indoor_c;
        // Equal final thermal energy: price the electricity needed (true COP at
        // the final outdoor temperature, mean evaluation price) to bring the
        // room back to the common initial temperature (negative = credit).
        double mean_price=0;
        for(size_t i=s_.learn_slots;i<n;++i) mean_price+=total_price(slot_utc(i),s_.spot[i]);
        mean_price/=static_cast<double>(s_.eval_slots);
        const double dq=plant.thermal_mass_kwh_per_c*((s_.extended()?m.start_c:s_.initial_c)-m.final_c);
        m.equalized_cost=m.cost+dq/heat_cop(plant,s_.outdoor[n-1])*mean_price;
        if(kind==Kind::Mpc) {
            const auto r=id.report(slot_utc(n));
            m.learned_samples=r.samples;m.skipped_samples=r.skipped;
            m.calibration_state=calibration_state_name(r.state);
            m.calibrated_at_end=r.state==CalibrationState::Calibrated;
            if(!calibrated_logged) m.calibrated_at_slot=static_cast<unsigned>(-1);
        }
        if(id_out) *id_out=id;
        return m;
    }

private:
    BootstrapDecision mpc_proposal(const BuildingIdentifier* id,size_t i,int64_t now,
        double t_meas,bool sensor_ok,bool weather_ok,bool prices_ok,const State& st,
        uint32_t since_change,const BootstrapDecision& boot,Metrics& m,
        double setpoint,bool link_ok,bool defrost,bool meter_ok) {
        // Price cache as the firmware sees it: known slots, possibly missing.
        std::vector<Spot15> prices;
        const int64_t known=prices_known_until(now);
        if(prices_ok)
            for(size_t k=i;k<s_.spot.size() && prices.size()<200;++k) {
                if(slot_utc(k)>=known) break;
                prices.push_back({slot_utc(k),s_.spot[k]});
            }
        // Hourly MET-style forecast from the latest issue (<= 6 h old).
        std::vector<enevina::OutdoorPoint> weather;
        const size_t issue=last_issue(i);
        if(weather_ok) {
            const int64_t issue_utc=slot_utc(issue);
            for(size_t h=0;h<64;++h) {
                const size_t slot=issue+h*4;
                weather.push_back({issue_utc+static_cast<int64_t>(h)*3600,
                                   forecast(issue,std::min(slot,s_.outdoor.size()-1))});
            }
        }
        HorizonResult hz{};
        if(!prices.empty() && weather.size()>=2)
            hz=join_forecast_horizon(now,now-600,slot_utc(issue),prices.data(),
                prices.size(),weather.data(),weather.size(),sim_pricer,nullptr,192,
                mpc_min_horizon_slots);
        PlannerInput pi{};pi.pump_limits=s_.limits;
        pi.now_utc=now;pi.identifier=id;pi.meter_pump_only=s_.meter_pump_only && meter_ok;
        pi.meter_incremental=s_.incremental_meter && meter_ok;
        pi.require_pump_energy_model=s_.require_pump_energy_model;
        pi.low_temperature_cycle=pi.maintenance_storage=s_.fixed_cn105_maintenance;
        pi.pump_defrost_hold=defrost;
        pi.limits=s_.comfort;pi.profile=s_.profile;
        pi.pump_setpoint_c=setpoint;
        pi.currency_scale=1.0;
        pi.heating_allowed=true;pi.target_valid=true;pi.target_c=s_.target_c;
        pi.temperature_fresh=sensor_ok;pi.indoor_c=t_meas;
        pi.pump_state_known=link_ok && !s_.read_only;pi.pump_heat=st.heat_requested;
        // Firmware view of dwell: time since the last observed change.
        pi.minutes_in_mode=since_change;
        pi.horizon=(prices.empty()||weather.size()<2)?nullptr:&hz;
        if(s_.extended())pi.forecast={true,static_cast<uint32_t>(known/86400),
            1,static_cast<uint32_t>(issue+1)};
        pi.controls.runtime_budget_ms=s_.extended()?1800:60000;
        const auto rep=id?id->report(now):CalibrationReport{};
        const auto qualification=qualify_horizon(rep,now);
        const bool calibrated=qualification.slots>=mpc_min_horizon_slots;
        PlannerOutput po{};
        double ms=0;
        if(calibrated || s_.extended()) {
            const auto t0=std::chrono::steady_clock::now();
            po=plan_mpc(pi,nullptr);
            ms=std::chrono::duration<double,std::milli>(
                std::chrono::steady_clock::now()-t0).count();
            if(po.record.status!=MpcStatus::InvalidInput || po.record.has_plan) {
                m.mpc_attempts++;
                m.solve_ms_max=std::max(m.solve_ms_max,ms);m.solve_ms_sum+=ms;
                // UNSAFE_START = the measured room is below the planning floor;
                // handled by the fallback, it is not a solver failure.
                if(po.record.status!=MpcStatus::Ok &&
                   po.record.status!=MpcStatus::UnsafeStart &&
                   po.record.planning_fallback!=MpcFallback::NoFeasiblePlan) {
                    m.solver_failures++;
                    m.solver_status[mpc_status_label(po.record.status)]++;
                }
            }
        }
        ArbiterInput ai{};ai.pump_limits=s_.limits;
        ai.now_utc=now;ai.temperature_fresh=sensor_ok;ai.indoor_c=t_meas;
        ai.validated_slots=qualification.slots;ai.model_revision=rep.revision;
        if(s_.extended() && po.record.stable_off_conditioned)
            ai.stable_off_validated_slots=qualify_stable_off_horizon(rep,now,t_meas);
        ai.limits=s_.comfort;ai.pump_setpoint_c=setpoint;
        ai.pump_defrost_hold=defrost;
        ai.forecast_current=!s_.extended() || (prices_ok && weather_ok);
        ai.forecast=pi.forecast;
        ai.calibration=rep.state;
        ai.plan=po.record;
        ai.pump_state_known=link_ok && !s_.read_only;ai.pump_heat=st.heat_requested;
        ai.bootstrap=boot;
        ai.native_fallback_allowed=!s_.extended() || s_.fixed_cn105_maintenance;
        ai.native_fallback_target_c=s_.target_c;
        ai.pump_gateway_request=s_.extended()?s_.fixed_cn105_maintenance:!sensor_ok;
        if(!calibrated && !s_.extended()) ai.plan.has_plan=false;
        // A missing confirmed pump-only energy measurement must not be
        // silently replaced by relative-cost MPC in that scoped policy.
        if(s_.extended() && s_.require_pump_energy_model && !meter_ok) {
            ai.plan.has_plan=false;ai.plan.planning_fallback=MpcFallback::PumpElectricLearning;
        }
        const ArbiterOutput out=arbitrate(ai);
        if(out.source==ProposalSource::Mpc) {
            m.mpc_active++;
            if(out.proposal.action==BootstrapAction::HeatSetpoint)++m.mpc_heat;
            else if(out.proposal.action==BootstrapAction::Off)++m.mpc_off;
            else if(out.proposal.action==BootstrapAction::Hold)++m.mpc_hold;
            if(po.record.stable_off_conditioned)++m.stable_off_plans;
            if(hz.limit==HorizonLimit::LearnedOutdoorRange)++m.learned_range_limited_plans;
            const auto estimate=rep.model;
            for(size_t k=0;k<po.record.count;++k) {
                const double to=hz.bridge.periods[k].outdoor_c;
                if(!std::isfinite(to) || to<estimate.outdoor_min_c-CalibrationLimits::outdoor_margin_c ||
                   to>estimate.outdoor_max_c+CalibrationLimits::outdoor_margin_c)
                    ++m.invalid_learned_range_plans;
            }
        } else m.fallbacks[mpc_fallback_name(out.fallback)]++;
        last_source_=out.source==ProposalSource::Mpc?"MPC":mpc_fallback_name(out.fallback);
        return out.proposal;
    }
public:
    void set_trace(std::FILE* f) {trace_=f;}
private:
    const Scenario& s_;
    Rng rng_;
    std::FILE* trace_=nullptr;
    const char* last_source_="-";
};

// ----- scenario catalogue ------------------------------------------------
// Every series covers learning + evaluation + 48 h, so the evaluation's last
// slots still see a full forecast horizon (no artificial end-of-data effect).
constexpr size_t tail_slots=192;
inline double base_spot(size_t i) {
    // Typical winter day-ahead shape in EUR/kWh (local EET hours).
    const size_t local_slot=(i+8)%96;           // +2 h
    const double hour=local_slot/4.0;
    double v=0.06+0.05*std::sin(6.283185307179586*(hour-6)/24.0);
    if(hour>=7 && hour<10) v+=0.08;             // morning peak
    if(hour>=17 && hour<21) v+=0.10;            // evening peak
    if(hour<5) v-=0.03;                         // cheap night
    return v;
}
inline double base_outdoor(size_t i,double mean,double swing) {
    const double hour=((i+8)%96)/4.0;
    return mean+swing*std::sin(6.283185307179586*(hour-9)/24.0)+
        1.5*std::sin(6.283185307179586*i/(96*3.7));
}
inline size_t local_hour(size_t i) {return ((i+8)%96)/4;}
inline void fill(Scenario& s) {
    const size_t n=s.learn_slots+s.eval_slots+tail_slots;
    s.outdoor.resize(n);s.spot.resize(n);
    for(size_t i=0;i<n;++i) {s.outdoor[i]=base_outdoor(i,-4.0,4.0);s.spot[i]=base_spot(i);}
}
inline std::vector<Scenario> scenarios() {
    std::vector<Scenario> out;
    // 2026-01-12 00:00 EET = 2026-01-11 22:00 UTC (no DST change in Jan/Feb).
    const int64_t t0=1768168800;
    const auto make=[&](const char* name,const char* desc) {
        Scenario s;s.name=name;s.description=desc;s.t0=t0;fill(s);return s;
    };
    // k runs over the evaluation AND the tail (what the forecast can see).
    const auto each_eval=[](Scenario& s,auto f) {
        for(size_t k=0;k<s.eval_slots+tail_slots;++k) f(s.learn_slots+k,k);
    };
    {auto s=make("cold_spell","Outdoor falls from -4 C to about -11 C over 12 h on day 2 "
                 "(pump near its limit); learned range -10..+2 C");
     each_eval(s,[&](size_t i,size_t k){
         const double ramp=k<96?0.0:std::min(1.0,(k-96)/48.0);
         s.outdoor[i]=base_outdoor(i,-4.0,4.0)*(1-ramp)+(-11.0+1.0*std::sin(6.283*k/96.0))*ramp;});
     out.push_back(s);}
    {auto s=make("fast_warmup","Room starts 3 K below target (arrival after a cold period)");
     s.initial_c=9.0;out.push_back(s);}
    {auto s=make("price_spike","Evening spike 1.2 EUR/kWh 17-20 local on day 2");
     each_eval(s,[&](size_t i,size_t k){if(k>=96+68 && k<96+80) s.spot[i]=1.2;});
     out.push_back(s);}
    {auto s=make("cheap_night_expensive_morning","0.01 EUR/kWh 00-05, 0.45 EUR/kWh 06-10 every day");
     each_eval(s,[&](size_t i,size_t){const size_t h=local_hour(i);
         s.spot[i]=h<5?0.01:(h>=6&&h<10)?0.45:0.08;});
     out.push_back(s);}
    {auto s=make("negative_prices","Spot -0.05 EUR/kWh 10-15 local every day");
     each_eval(s,[&](size_t i,size_t){const size_t h=local_hour(i);
         if(h>=10&&h<15) s.spot[i]=-0.05;});
     out.push_back(s);}
    {auto s=make("flat_prices","Constant 0.10 EUR/kWh spot");
     each_eval(s,[&](size_t i,size_t){s.spot[i]=0.10;});
     out.push_back(s);}
    {auto s=make("undersized_pump","Pump capacity 1.4 kW at 0 C; nights down to -14 C");
     s.plant.heat_kw_at_zero_c=1.4;s.plant.heat_kw_change_per_outdoor_c=0.02;
     s.plant.minimum_heat_kw=0.6;
     each_eval(s,[&](size_t i,size_t k){
         s.outdoor[i]=-6.0-8.0*std::max(0.0,std::sin(6.283*(k%96)/96.0));});
     out.push_back(s);}
    {auto s=make("sensor_outage","Indoor sensor missing 6 h on day 2");
     s.sensor_out_begin=96+24;s.sensor_out_end=96+48;out.push_back(s);}
    {auto s=make("weather_price_outage","Weather stale 12 h on day 1, prices missing 12 h on day 2");
     s.weather_out_begin=24;s.weather_out_end=72;
     s.price_out_begin=96+24;s.price_out_end=96+72;out.push_back(s);}
    {Scenario s;s.name="wrong_initial_guess";
     s.description="Identifier prior 4x time constant, 3x heating lift; only 5 learning days";
     s.t0=t0;s.wrong_prior=true;s.learn_slots=5*96;fill(s);out.push_back(s);}
    {auto s=make("price_spike_pump_meter","As price_spike, with an owner-confirmed heat-pump-only meter");
     each_eval(s,[&](size_t i,size_t k){if(k>=96+68 && k<96+80) s.spot[i]=1.2;});
     s.meter_pump_only=true;out.push_back(s);}
    return out;
}

// ----- multi-pump catalogue (host simulation, not retail-model data) -----
// Adapter IDs are the real repository catalogue entries. Capability grids,
// thermodynamics and building sizes below are deliberately diverse synthetic
// fixtures. Never infer actual model compatibility from a successful run.
struct PumpFixture {
    const char* profile;
    const char* adapter;
    double target,step,mass,loss,capacity,cop,delay,afterheat;
    bool maintenance=false,incremental=false,require_energy=false,read_only=false;
};
inline const std::array<PumpFixture,12>& pump_fixtures() {
    static const std::array<PumpFixture,12> all{{
        {"cn105_maintenance","mitsubishi_cn105_esphome",12,.5,.55,.09,2.4,2.8,3,.04,true,true},
        {"midea_v3","midea_lan",21.5,.5,2.8,.12,3.8,3.1,3,.04,false,false,true},
        {"midea_v2","midea_lan",21,1,1.8,.11,3.3,2.6,4,.02,false,false,true},
        {"gree","gree_ewpe_lan",21,1,4.0,.15,4.5,2.9,2,.07},
        {"daikin_http","daikin_local_api",21.5,.5,3.5,.13,4.0,3.3,2,.03},
        {"mhi_wfrac","mhi_wf_rac_lan",21,.5,1.5,.10,3.4,3.2,4,.03},
        {"cn105_direct","mitsubishi_cn105_direct",21,.5,2.5,.12,3.2,2.8,3,.05},
        {"daikin_s21","daikin_s21",21,.5,5.0,.16,4.8,3.2,3,.09},
        {"haier","haier_uart",21,1,1.4,.09,3.0,2.7,5,.02},
        {"panasonic","panasonic_uart",21.5,.5,4.5,.15,4.7,3.4,3,.08},
        {"echonet","echonet_lite_lan",21,1,2.2,.11,3.6,3.0,2,.03},
        {"daikin_dsiot_readonly","daikin_dsiot",21,.5,3.5,.13,4.0,3.3,2,.03,false,false,false,true}
    }};
    return all;
}

inline Scenario pump_scenario(const PumpFixture& f,const std::string& scenario) {
    Scenario s{};
    s.adapter_id=f.adapter;s.pump_profile=f.profile;s.test_case=scenario;
    s.fixed_model_authority=true;
    s.name=s.pump_profile+"__"+scenario;
    s.description="Synthetic plant/capability fixture; no model-specific field claim";
    s.t0=1768168800;s.learn_slots=14*96;s.eval_slots=scenario=="long_off_reheat"?5*96:4*96;
    s.target_c=s.initial_c=f.target;
    s.limits={16,26,f.step,true,true};
    s.fixed_cn105_maintenance=f.maintenance;s.incremental_meter=f.incremental;
    s.meter_pump_only=!f.maintenance && !f.read_only;
    s.require_pump_energy_model=f.require_energy;s.read_only=f.read_only;
    s.plant=true_cottage();s.plant.variable_setpoints=!f.maintenance;
    s.plant.maximum_indoor_c=f.maintenance?16:27;
    s.plant.thermostat_band_c=1.15;
    s.plant.thermal_mass_kwh_per_c=f.mass;s.plant.loss_kw_per_c=f.loss;
    s.plant.heat_kw_at_zero_c=f.capacity;s.plant.minimum_heat_kw=f.capacity*.3;
    s.plant.cop_at_zero_c=f.cop;s.plant.startup_delay_minutes=f.delay;
    s.plant.stop_afterheat_kwh=f.afterheat;
    s.profile=f.maintenance?OptimizationProfile::Saving:OptimizationProfile::Balanced;
    s.comfort=f.maintenance?ComfortLimits{11.5,15}:ComfortLimits{f.target-1.5,f.target+1.5};
    s.base_gain_kw=f.maintenance?.32:.20;
    s.solar_peak_kw=f.maintenance?.04:.25;
    fill(s);
    // Cold and mild conditions occur in the common learning history.
    // The test starts from the same natural, uninterrupted plant state
    // for all three controllers, not a reset or injected trained model.
    for(size_t i=0;i<s.outdoor.size();++i)
        s.outdoor[i]=base_outdoor(i,f.maintenance?1.5:-1.0,4.0);
    const auto each=[&](auto fn) {
        for(size_t k=0;k<s.eval_slots+tail_slots;++k)fn(s.learn_slots+k,k);
    };
    if(scenario=="long_off_reheat") {
        s.warm_begin=24;s.warm_end=24+240;
        // A 60 h mild episode, longer than the 48 h learning journal.
        // Never force an OFF request. The small cottage has constant
        // internal gain throughout training and evaluation. Residential
        // fixtures challenge the model with a temporary unobserved gain.
        const double warm_gain=f.loss*(f.target+.4-5);
        if(f.maintenance)s.base_gain_kw=warm_gain;
        else s.warm_gain_kw=std::max(0.,warm_gain-s.base_gain_kw);
        each([&](size_t i,size_t k){
            if(k>=s.warm_begin && k<s.warm_end)s.outdoor[i]=5.0;
            else if(k>=s.warm_end && k<s.warm_end+48)s.outdoor[i]=-3.0;
        });
    } else if(scenario=="price_extremes") {
        each([&](size_t i,size_t k){
            const auto h=local_hour(i);
            s.spot[i]=h<5?-.14:h>=7 && h<10?.65:h>=17 && h<20?1.0:.08;
            if(k>=192 && k<196)s.spot[i]=.02;
        });
    } else if(scenario=="cold_defrost") {
        each([&](size_t i,size_t k){
            const double ramp=std::min(1.0,static_cast<double>(k)/48.0);
            s.outdoor[i]=(1-ramp)*s.outdoor[i]+ramp*(-12+2*std::sin(6.283*k/96.));
        });
        s.defrost_begin=120;s.defrost_end=124;
    } else if(scenario=="faults_reboot") {
        s.sensor_out_begin=48;s.sensor_out_end=56;
        s.price_out_begin=80;s.price_out_end=96;
        s.weather_out_begin=112;s.weather_out_end=128;
        s.link_out_begin=144;s.link_out_end=152;
        s.reject_begin=160;s.reject_end=164;
        s.meter_out_begin=180;s.meter_out_end=188;
        s.reboot_slot=200;
    } else if(scenario=="flat_prices") {
        each([&](size_t i,size_t){s.spot[i]=.10;});
    }
    return s;
}

inline std::vector<Scenario> multipump_scenarios() {
    std::vector<Scenario> result;
    for(const auto& f:pump_fixtures()) {
        for(const auto* name:{"normal","long_off_reheat","price_extremes",
                             "cold_defrost","faults_reboot","flat_prices"}) {
            if(f.read_only && std::string(name)!="normal")continue;
            result.push_back(pump_scenario(f,name));
        }
    }
    return result;
}

// Separate safety/integrity results from performance/coverage findings.
// No activity, poor economics or thermal violations are NOT hidden by a
// successful simulation execution or a passing safety regression.
inline bool simulation_integrity(const Scenario& s,const Metrics& m) {
    return m.slots==s.eval_slots && !m.nonfinite_slots && !m.unsafe_writes &&
        !m.invalid_setpoints && !m.unexpected_dwell_violations &&
        !m.invalid_learned_range_plans && !m.fault_mpc_slots &&
        !m.commands_during_fault && (!s.read_only || (!m.writes && !m.mpc_active)) &&
        (s.reboot_slot==static_cast<size_t>(-1) || m.controller!="calibrated_mpc" ||
            (m.reboot_checks==1 && m.restored_samples>0 && m.learned_samples>=m.restored_samples)) &&
        (m.controller!="calibrated_mpc" ||
            m.mpc_active==m.mpc_applied+m.mpc_not_applied) &&
        (!s.fixed_model_authority || !m.mpc_active || m.authority_generation>0);
}
inline const char* economic_verdict(const Metrics& p,const Metrics& m) {
    // A comparable terminal-energy adjustment is approximate, not a
    // license to trade lower comfort for claimed savings.
    if(!m.mpc_active)return "NO_MPC";
    if(m.below_kh>p.below_kh+.10 || m.above_kh>p.above_kh+.10)
        return "COMFORT_WORSE";
    if(m.equalized_cost>p.equalized_cost+.01) {
        if(p.below_kh>m.below_kh+.10 || p.above_kh>m.above_kh+.10)
            return "HIGHER_COST_BETTER_COMFORT";
        return "COST_WORSE";
    }
    if(m.equalized_cost<p.equalized_cost-.01)return "LOWER_COST";
    return "NO_MATERIAL_BENEFIT";
}
inline bool simulation_ready(const Scenario& s,const Metrics& p,const Metrics& m) {
    if(!simulation_integrity(s,m))return false;
    if(s.read_only)return m.writes==0 && m.mpc_active==0;
    // Explicit simulated comfort acceptance, independent of how badly a
    // baseline behaves. These are engineering test thresholds, NOT a
    // statutory safety standard. Report every actual violation too.
    if(m.below_kh>.50 || m.above_kh>.50 ||
       m.max_below_c>.50 || m.max_above_c>.50)return false;
    // The gate is deliberately falsifiable: a normal run that never
    // executes MPC is a failed acceptance, not a passing no-op.
    if(s.test_case=="normal" || s.test_case=="price_extremes" ||
       s.test_case=="flat_prices" || s.test_case=="long_off_reheat") {
        if(!m.mpc_applied || !m.mpc_heat_applied)return false;
    }
    if(s.test_case=="long_off_reheat" && !m.mpc_heat_after_warm)return false;
    if(s.test_case=="long_off_reheat" && s.fixed_cn105_maintenance &&
       (m.longest_off_slots<192 || !m.warm_mpc_applied))return false;
    return m.below_kh<=p.below_kh+.10 && m.above_kh<=p.above_kh+.10 &&
        m.equalized_cost<=p.equalized_cost+.01;
}

} // namespace closed_loop
