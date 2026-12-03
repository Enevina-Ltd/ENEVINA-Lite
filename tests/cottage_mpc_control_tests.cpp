// Receding-horizon bridge, MPC arbitration (MPC -> price -> thermostat) and
// the shared planner: stale/partial/gapped data, DST, negative prices, plan
// staleness and every fallback reason.
#include "cottage/building_identification.hpp"
#include "cottage/forecast_bridge.hpp"
#include "cottage/mpc_arbiter.hpp"
#include "cottage/mpc_planner.hpp"
#include "cottage/mitsubishi_control_policy.hpp"
#include "tests/cottage_closed_loop.hpp"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace enevina::cottage;

namespace {
int failures=0;
#define CHECK(cond) do { if(!(cond)) { std::printf("FAIL %s:%d %s\n",__FILE__,__LINE__,#cond); ++failures; } } while(0)

constexpr int64_t now0=1768172400;   // 2026-01-12 01:00 EET, after the training run

struct Data {
    std::vector<Spot15> prices;
    std::vector<enevina::OutdoorPoint> weather;
};
Data make(int64_t now,size_t price_slots,size_t weather_hours,double spot=0.08) {
    Data d;
    const int64_t start=(now/900)*900;
    for(size_t i=0;i<price_slots;++i) d.prices.push_back({start+static_cast<int64_t>(i)*900,spot});
    const int64_t h0=(start/3600)*3600;
    for(size_t h=0;h<weather_hours;++h)
        d.weather.push_back({h0+static_cast<int64_t>(h)*3600,-5.0+0.1*h});
    return d;
}
HorizonResult join(const Data& d,int64_t now,int64_t pf,int64_t wf,size_t min=32) {
    return join_forecast_horizon(now,pf,wf,d.prices.data(),d.prices.size(),
        d.weather.data(),d.weather.size(),closed_loop::sim_pricer,nullptr,192,min);
}

void test_horizon_full_and_partial() {
    {   const auto d=make(now0,200,64);
        const auto h=join(d,now0+30,now0-600,now0-3600);
        CHECK(h.bridge.status==BridgeStatus::Ready && h.bridge.count==192);
        CHECK(h.limit==HorizonLimit::MaxSlots);
        CHECK(h.bridge.first_utc==now0);
        CHECK(std::fabs(h.bridge.periods[4].outdoor_c-(-4.9))<1e-9); // 01:00 point
        CHECK(std::fabs(h.bridge.periods[0].total_price_eur_per_kwh-
              closed_loop::total_price(now0,0.08))<1e-12); }
    {   // Prices only until tonight: shorter horizon, not a failure.
        const auto d=make(now0,80,64);
        const auto h=join(d,now0,now0-600,now0-3600);
        CHECK(h.bridge.status==BridgeStatus::Ready && h.bridge.count==80);
        CHECK(h.limit==HorizonLimit::PriceEnd); }
    {   // Missing price slot in the middle ends the horizon at the gap.
        auto d=make(now0,192,64);
        d.prices.erase(d.prices.begin()+50);
        const auto h=join(d,now0,now0-600,now0-3600);
        CHECK(h.bridge.status==BridgeStatus::Ready && h.bridge.count==50);
        CHECK(h.limit==HorizonLimit::PriceGap); }
    {   // A gap too early: no plan.
        auto d=make(now0,192,64);
        d.prices.erase(d.prices.begin()+10);
        const auto h=join(d,now0,now0-600,now0-3600);
        CHECK(h.bridge.status==BridgeStatus::Gap && h.bridge.count==0); }
    {   // Duplicated slot = corrupt cache, ends the horizon there.
        auto d=make(now0,192,64);
        d.prices.push_back(d.prices[60]);
        const auto h=join(d,now0,now0-600,now0-3600);
        CHECK(h.bridge.count==60 && h.limit==HorizonLimit::PriceGap); }
    {   // Weather shorter than prices.
        const auto d=make(now0,192,30);
        const auto h=join(d,now0,now0-600,now0-3600);
        CHECK(h.bridge.status==BridgeStatus::Ready && h.bridge.count==29*4+1);
        CHECK(h.limit==HorizonLimit::WeatherEnd); }
    {   // Missing forecast hour: no interpolation across it.
        auto d=make(now0,192,64);
        d.weather.erase(d.weather.begin()+20);
        const auto h=join(d,now0,now0-600,now0-3600);
        CHECK(h.bridge.status==BridgeStatus::Ready && h.bridge.count==19*4+1);
        CHECK(h.limit==HorizonLimit::WeatherGap); }
    {   // Weather starting after the current slot cannot cover it.
        auto d=make(now0,192,64);
        d.weather.erase(d.weather.begin());
        const auto h=join(d,now0,now0-600,now0-3600);
        CHECK(h.bridge.status!=BridgeStatus::Ready); }
}

void test_horizon_in_place_reuse() {
    auto d=make(now0,192,64);
    HorizonResult reused{};
    auto into=[&](int64_t now,int64_t pf,int64_t wf) {
        join_forecast_horizon_into(reused,now,pf,wf,d.prices.data(),d.prices.size(),
            d.weather.data(),d.weather.size(),closed_loop::sim_pricer,nullptr,192,32);
        const auto reference=join(d,now,pf,wf);
        CHECK(reused.bridge.status==reference.bridge.status);
        CHECK(reused.bridge.count==reference.bridge.count);
        CHECK(reused.bridge.first_utc==reference.bridge.first_utc);
        CHECK(reused.price_slots==reference.price_slots && reused.weather_slots==reference.weather_slots);
        CHECK(reused.limit==reference.limit);
        for(size_t i=0;i<192;++i) {
            const auto& a=reused.bridge.periods[i];const auto& b=reference.bridge.periods[i];
            CHECK(a.outdoor_c==b.outdoor_c && a.total_price_eur_per_kwh==b.total_price_eur_per_kwh);
            CHECK(a.internal_gain_kw==b.internal_gain_kw && a.defrost_capacity_factor==b.defrost_capacity_factor);
        }
    };
    into(now0,now0,now0);
    CHECK(reused.bridge.count==192);
    into(now0,now0-37*3600,now0);
    CHECK(reused.bridge.count==0 && reused.bridge.status==BridgeStatus::StalePrices);
    CHECK(reused.bridge.periods[0].total_price_eur_per_kwh==0);
    d.prices.resize(48);into(now0,now0,now0);
    CHECK(reused.bridge.count==48 && reused.bridge.periods[48].outdoor_c==0);
    d.prices.resize(8);into(now0,now0,now0);
    CHECK(reused.bridge.count==0 && reused.bridge.status==BridgeStatus::Gap);
    CHECK(reused.bridge.periods[0].total_price_eur_per_kwh==0);
}

void test_horizon_stale_and_clock() {
    const auto d=make(now0,192,64);
    CHECK(join(d,now0,now0-37*3600,now0).bridge.status==BridgeStatus::StalePrices);
    CHECK(join(d,now0,now0+60,now0).bridge.status==BridgeStatus::StalePrices);  // future fetch
    CHECK(join(d,now0,now0,now0-7*3600).bridge.status==BridgeStatus::StaleWeather);
    CHECK(join(d,now0+120,now0,now0).bridge.status==BridgeStatus::UnalignedStart);
    CHECK(join(d,1000,0,0).bridge.status==BridgeStatus::BadClock);
}

void test_horizon_negative_and_dst() {
    {   const auto d=make(now0,192,64,-0.20);
        const auto h=join(d,now0,now0,now0);
        CHECK(h.bridge.status==BridgeStatus::Ready && h.bridge.count==192);
        double expected=0;
        enevina::calculate_total_price(closed_loop::tariff_for(now0,-0.20),expected);
        CHECK(h.bridge.periods[0].total_price_eur_per_kwh<0);
        CHECK(std::fabs(h.bridge.periods[0].total_price_eur_per_kwh-expected)<1e-12); }
    {   // Autumn DST 2026-10-25 (100 local slots): UTC slots stay contiguous and
        // the night/day transfer boundary moves with local time.
        const int64_t t=1792879200; // 2026-10-24 22:00 UTC = 25.10. 01:00 EEST
        const auto d=make(t,192,64,0.05);
        const auto h=join(d,t,t,t);
        CHECK(h.bridge.status==BridgeStatus::Ready && h.bridge.count==192);
        // 07:00 local after the change is 05:00 UTC: day transfer starts there.
        const size_t i_day=static_cast<size_t>((1792904400-t)/900);
        CHECK(h.bridge.periods[i_day].total_price_eur_per_kwh>
              h.bridge.periods[i_day-1].total_price_eur_per_kwh); }
}

BootstrapDecision price_decision(BootstrapAction a,bool prices=true) {
    BootstrapDecision d{};
    d.action=a;d.price_data_valid=prices;d.requested_room_c=12.0;
    d.reason=a==BootstrapAction::HeatSetpoint?BootstrapReason::CheapWindow:
             BootstrapReason::ExpensiveWindow;
    if(a==BootstrapAction::HeatSetpoint) d.heat_setpoint_c=17.0;
    return d;
}
MpcPlanRecord good_plan(bool first_heat) {
    MpcPlanRecord p{};
    p.has_plan=true;p.status=MpcStatus::Ok;p.count=96;
    p.first_utc=now0;p.computed_utc=now0+20;
    p.initial_heat=false;p.first_heat=first_heat;
    p.target_c=12.0;mpc_comfort_band(12.0,p.band);
    p.planning_fallback=MpcFallback::None;
    return p;
}
ArbiterInput base_input() {
    ArbiterInput in{};in.pump_limits={16,26,0.5,true,true};
    in.now_utc=now0+40;in.temperature_fresh=true;in.indoor_c=12.0;
    in.validated_slots=192;in.calibration=CalibrationState::Calibrated;
    in.plan=good_plan(true);
    in.pump_state_known=true;in.pump_heat=false;
    in.bootstrap=price_decision(BootstrapAction::Off);
    return in;
}

void test_defrost_overrides_price_and_mpc_and_revokes_old_plan() {
    for(bool calibrated:{false,true}) {
        auto in=base_input();in.validated_slots=calibrated?192:0;in.pump_heat=true;
        in.pump_defrost_hold=true;
        in.plan=good_plan(false);
        const auto held=arbitrate(in);
        CHECK(held.fallback==MpcFallback::DefrostHold);
        CHECK(held.proposal.action==BootstrapAction::Hold && held.source==ProposalSource::None);
        CHECK(!held.proposal.executable);
        CHECK(plan_validity(in)==MpcFallback::DefrostHold);
    }
    auto in=base_input();
    in.plan.defrost_reports=1;in.defrost_reports=2;
    CHECK(plan_validity(in)==MpcFallback::PlanInputsChanged);
    in.plan.defrost_reports=2;
    CHECK(plan_validity(in)==MpcFallback::None);
    // An unobserved defrost never grants permission to bypass the 30-min dwell.
    auto ctrl=ControlSnapshot{};ctrl.armed=true;ctrl.heating_mode=true;
    ctrl.temperature_fresh=ctrl.market_fresh=ctrl.cn105_link_fresh=ctrl.bridge_get_ok=true;
    ctrl.proposal=price_decision(BootstrapAction::Off,true);
    ctrl.current_heat=true;ctrl.current_setpoint_c=16;ctrl.ms_since_mode_change=600000;
    CHECK(choose_mitsubishi_control(ctrl).gate==ControlBlock::ModeDwell);
}
void test_native_thermostat_fallback() {
    auto in=base_input();
    in.temperature_fresh=false;in.bootstrap={};
    in.pump_gateway_request=true;
    in.native_fallback_target_c=12;
    CHECK(arbitrate(in).source==ProposalSource::None);
    in.native_fallback_allowed=true;
    const auto native=arbitrate(in);
    CHECK(native.source==ProposalSource::NativeThermostat);
    CHECK(native.fallback==MpcFallback::TemperatureStale);
    CHECK(native_thermostat_fallback(native.proposal));
    CHECK(!native.proposal.price_data_valid && !native.proposal.executable);
    CHECK(plan_validity(in)==MpcFallback::TemperatureStale);
    auto bad=in;bad.pump_state_known=false;
    CHECK(arbitrate(bad).source==ProposalSource::None);
    bad=in;bad.pump_gateway_request=false;
    CHECK(arbitrate(bad).source==ProposalSource::None);
    bad=in;bad.limits.max_c=16.0;
    CHECK(arbitrate(bad).source==ProposalSource::None);
    bad=in;bad.pump_defrost_hold=true;bad.pump_heat=true;
    CHECK(arbitrate(bad).fallback==MpcFallback::DefrostHold);
    CHECK(arbitrate(bad).source==ProposalSource::None);
    bad=in;bad.bootstrap.reason=BootstrapReason::NoHeatingRequested;
    bad.bootstrap.action=BootstrapAction::Off;
    CHECK(arbitrate(bad).proposal.action==BootstrapAction::Off);
    in.temperature_fresh=true;in.bootstrap=price_decision(BootstrapAction::Off);
    CHECK(arbitrate(in).source!=ProposalSource::NativeThermostat);
}
void test_forecast_revision_revokes_only_changed_or_expired_inputs() {
    auto in=base_input();
    in.plan.forecast={true,3,7,9};in.forecast=in.plan.forecast;
    CHECK(plan_validity(in)==MpcFallback::None);
    auto changed=in;changed.forecast.price_revision++;
    CHECK(plan_validity(changed)==MpcFallback::PlanInputsChanged);
    changed=in;changed.forecast.price_region++;
    CHECK(plan_validity(changed)==MpcFallback::PlanInputsChanged);
    changed=in;changed.forecast.weather_revision++;
    CHECK(plan_validity(changed)==MpcFallback::PlanInputsChanged);
    changed=in;changed.forecast_current=false;
    CHECK(plan_validity(changed)==MpcFallback::PlanInputsChanged);
    changed=in;changed.forecast={};
    CHECK(arbitrate(changed).source==ProposalSource::PriceControl);
}
void test_arbiter_order_and_fallbacks() {
    {   auto in=base_input();
        const auto o=arbitrate(in);
        CHECK(o.source==ProposalSource::Mpc && o.mpc_state==MpcRunState::Active);
        CHECK(o.proposal.action==BootstrapAction::HeatSetpoint);
        CHECK(std::fabs(o.proposal.heat_setpoint_c-16.0)<1e-9);
        CHECK(!o.proposal.executable); }
    {   // Legacy four-hour validation may still be incomplete; a qualified
        // shorter plan is active, and deteriorating evidence revokes it.
        auto in=base_input();in.calibration=CalibrationState::Validating;
        in.validated_slots=8;in.plan.count=8;in.model_revision=42;in.plan.model_revision=42;
        CHECK(arbitrate(in).source==ProposalSource::Mpc);
        in.validated_slots=4;
        CHECK(arbitrate(in).source==ProposalSource::PriceControl);
        in.validated_slots=8;in.model_revision=43;
        CHECK(plan_validity(in)==MpcFallback::ModelValidating);
    }
    {   auto in=base_input();in.plan=good_plan(false);
        const auto o=arbitrate(in);
        CHECK(o.source==ProposalSource::Mpc && o.proposal.action==BootstrapAction::Off); }
    {   auto in=base_input();in.validated_slots=0;in.calibration=CalibrationState::Learning;
        const auto o=arbitrate(in);
        CHECK(o.source==ProposalSource::PriceControl && o.mpc_state==MpcRunState::Calibrating);
        CHECK(o.fallback==MpcFallback::ModelLearning);
        CHECK(o.proposal.action==BootstrapAction::Off); }
    {   auto in=base_input();in.validated_slots=0;in.calibration=CalibrationState::Validating;
        CHECK(arbitrate(in).fallback==MpcFallback::ModelValidating); }
    {   auto in=base_input();in.validated_slots=0;in.calibration=CalibrationState::Degraded;
        const auto o=arbitrate(in);
        CHECK(o.mpc_state==MpcRunState::Fallback && o.fallback==MpcFallback::ModelDegraded); }
    {   // Price data missing: the bootstrap is a thermostat; still the fallback.
        auto in=base_input();in.validated_slots=0;
        in.bootstrap=price_decision(BootstrapAction::HeatSetpoint,false);
        CHECK(arbitrate(in).source==ProposalSource::Thermostat); }
    {   auto in=base_input();in.now_utc=now0+900;   // next slot: stale
        CHECK(arbitrate(in).fallback==MpcFallback::PlanStale);
        CHECK(arbitrate(in).source==ProposalSource::PriceControl); }
    {   auto in=base_input();in.now_utc=now0-10;
        CHECK(arbitrate(in).fallback==MpcFallback::PlanStale); }
    {   auto in=base_input();in.plan.computed_utc=in.now_utc+5;
        CHECK(arbitrate(in).fallback==MpcFallback::PlanStale); }
    {   auto in=base_input();in.config_generation=7;
        CHECK(arbitrate(in).fallback==MpcFallback::PlanInputsChanged); }
    {   auto in=base_input();in.mode_generation=3;
        CHECK(arbitrate(in).fallback==MpcFallback::PlanInputsChanged); }
    {   auto in=base_input();in.settings_generation=2;
        CHECK(arbitrate(in).fallback==MpcFallback::PlanInputsChanged); }
    // Codex P2 #2 (PR #63): the dashboard shares the controller's plan
    // validity, so a plan the controller rejects is never displayed valid.
    {   auto in=base_input();
        CHECK(plan_validity(in)==MpcFallback::None);
        in.bootstrap.action=BootstrapAction::Off;           // user selected Cold
        in.bootstrap.reason=BootstrapReason::NoHeatingRequested;
        CHECK(plan_validity(in)==MpcFallback::NoHeatingMode);
        auto st=base_input();st.now_utc=now0+900;
        CHECK(plan_validity(st)==MpcFallback::PlanStale);
        auto rebound=base_input();rebound.config_generation=1;  // sensor re-bound
        CHECK(plan_validity(rebound)==MpcFallback::PlanInputsChanged);
        auto other=base_input();other.bootstrap.requested_room_c=21.0;
        CHECK(plan_validity(other)==MpcFallback::PlanInputsChanged);
        auto none=base_input();none.pump_state_known=false;
        CHECK(plan_validity(none)==MpcFallback::PumpStateUnknown);
        // arbitrate() and plan_validity() agree whenever the plan is the reason.
        CHECK(arbitrate(rebound).fallback==plan_validity(rebound));
        CHECK(arbitrate(st).fallback==plan_validity(st)); }
    // A calibrated full-slot plan must not hide a live room-target stop.
    // Both a HEAT plan and an OFF plan while the pump is still heating
    // retain the exact early-stop proposal for the physical gate.
    for(bool first_heat:{false,true}) {
        auto in=base_input();
        in.plan=good_plan(first_heat);
        in.plan.low_temperature_cycle=true;
        in.pump_gateway_request=true;in.pump_heat=true;
        in.bootstrap.action=BootstrapAction::Off;
        in.bootstrap.reason=BootstrapReason::LowTargetReached;
        in.bootstrap.low_temperature_cycle=true;
        in.bootstrap.requested_room_c=12;
        CHECK(plan_validity(in)==MpcFallback::LowTargetReached);
        CHECK(arbitrate(in).proposal.reason==BootstrapReason::LowTargetReached);
        CHECK(arbitrate(in).proposal.action==BootstrapAction::Off);
        auto changed=in;changed.plan.low_temperature_cycle=false;
        CHECK(plan_validity(changed)==MpcFallback::PlanInputsChanged);
        in.pump_defrost_hold=true;
        CHECK(arbitrate(in).fallback==MpcFallback::DefrostHold);
        CHECK(arbitrate(in).proposal.action==BootstrapAction::Hold);
    }
    {
        auto in=base_input();in.pump_gateway_request=true;in.pump_heat=false;
        in.plan.low_temperature_cycle=true;
        in.bootstrap.low_temperature_cycle=true;
        in.bootstrap.action=BootstrapAction::Hold;
        in.bootstrap.reason=BootstrapReason::DeadbandHold;
        CHECK(plan_validity(in)==MpcFallback::LowTemperatureBand);
        CHECK(arbitrate(in).proposal.action==BootstrapAction::Hold);
        in.bootstrap.action=BootstrapAction::HeatSetpoint;
        in.bootstrap.heat_setpoint_c=16;
        in.bootstrap.reason=BootstrapReason::TemperatureLow;
        CHECK(plan_validity(in)==MpcFallback::None);
        CHECK(arbitrate(in).proposal.low_temperature_cycle);
    }
    // Codex P1 (PR #63): no verified pump-origin state -> no MPC decision.
    {   auto in=base_input();in.pump_state_known=false;
        CHECK(arbitrate(in).fallback==MpcFallback::PumpStateUnknown);
        CHECK(arbitrate(in).source==ProposalSource::PriceControl); }
    // Codex P2 (PR #63): the plan's OWN executed transition advances the
    // mode generation; with a confirmed readback and the verified pump in the
    // planned state the plan stays in force for its slot.
    {   auto in=base_input();in.mode_generation=1;in.pump_heat=true;
        in.own_transition_confirmed=true;
        const auto o=arbitrate(in);
        CHECK(o.source==ProposalSource::Mpc && o.proposal.action==BootstrapAction::HeatSetpoint); }
    {   // Same generation advance without a confirmed readback: re-plan.
        auto in=base_input();in.mode_generation=1;in.pump_heat=true;
        CHECK(arbitrate(in).fallback==MpcFallback::PlanInputsChanged); }
    {   // Confirmed, but the verified pump is NOT in the planned state.
        auto in=base_input();in.mode_generation=1;in.pump_heat=false;
        in.own_transition_confirmed=true;
        CHECK(arbitrate(in).fallback==MpcFallback::PlanInputsChanged); }
    {   // A plan that keeps the mode cannot explain a generation change.
        auto in=base_input();in.plan=good_plan(false);in.mode_generation=1;
        in.own_transition_confirmed=true;
        CHECK(arbitrate(in).fallback==MpcFallback::PlanInputsChanged); }
    {   auto in=base_input();in.bootstrap.requested_room_c=13.0;
        CHECK(arbitrate(in).fallback==MpcFallback::PlanInputsChanged); }
    {   // Plan from OFF, decided OFF; pump found HEAT (manual): re-plan.
        auto in=base_input();in.plan=good_plan(false);in.pump_heat=true;
        CHECK(arbitrate(in).fallback==MpcFallback::PlanInputsChanged); }
    {   // Plan from OFF decided HEAT; after executing it the pump is HEAT: fine.
        auto in=base_input();in.pump_heat=true;
        CHECK(arbitrate(in).source==ProposalSource::Mpc); }
    {   auto in=base_input();
        in.bootstrap.action=BootstrapAction::Off;
        in.bootstrap.reason=BootstrapReason::NoHeatingRequested;
        const auto o=arbitrate(in);
        CHECK(o.fallback==MpcFallback::NoHeatingMode && o.proposal.action==BootstrapAction::Off); }
    {   auto in=base_input();in.temperature_fresh=false;
        in.bootstrap=BootstrapDecision{};   // bootstrap also unavailable
        const auto o=arbitrate(in);
        CHECK(o.fallback==MpcFallback::TemperatureStale && o.source==ProposalSource::None);
        CHECK(o.proposal.action==BootstrapAction::Unavailable); }
    {   auto in=base_input();in.plan=good_plan(false);in.indoor_c=11.2;
        CHECK(arbitrate(in).fallback==MpcFallback::BelowComfortFloor); }
    {   auto in=base_input();in.indoor_c=13.4;
        CHECK(arbitrate(in).fallback==MpcFallback::AboveComfortCeiling); }
    {   auto in=base_input();in.plan.has_plan=false;
        in.plan.planning_fallback=MpcFallback::OutdoorOutsideLearned;
        CHECK(arbitrate(in).fallback==MpcFallback::OutdoorOutsideLearned); }
    for(auto s:{MpcStatus::Timeout,MpcStatus::Cancelled})
        CHECK(fallback_for_status(s)==MpcFallback::SolverTimeout);
    CHECK(fallback_for_status(MpcStatus::Infeasible)==MpcFallback::SolverFailed);
    CHECK(fallback_for_status(MpcStatus::UnsafeStart)==MpcFallback::BelowComfortFloor);
    {   auto in=base_input();in.plan.status=MpcStatus::Infeasible;
        CHECK(arbitrate(in).fallback==MpcFallback::SolverFailed); }
}

void test_arbiter_feeds_existing_policy() {
    // The MPC decision goes through the UNCHANGED Mitsubishi policy: arming,
    // freshness, setpoint validity and the 30-min mode dwell still apply.
    const auto o=arbitrate(base_input());
    ControlSnapshot s{};
    s.armed=false;s.heating_mode=true;s.temperature_fresh=true;s.market_fresh=true;
    s.cn105_link_fresh=true;s.bridge_get_ok=true;
    s.current_heat=false;s.current_setpoint_c=16.0;s.proposal=o.proposal;
    s.ms_since_mode_change=mitsubishi_min_mode_dwell_ms;
    CHECK(choose_mitsubishi_control(s).step==ControlStep::None);   // not armed
    s.armed=true;
    CHECK(choose_mitsubishi_control(s).step==ControlStep::SetHeat);
    s.ms_since_mode_change=60000;
    CHECK(choose_mitsubishi_control(s).gate==ControlBlock::ModeDwell);
    s.ms_since_mode_change=mitsubishi_min_mode_dwell_ms;s.current_setpoint_c=20.0;
    const auto c=choose_mitsubishi_control(s);
    CHECK(c.step==ControlStep::Setpoint && std::fabs(c.target_c-16.0)<1e-9);
}

// --- planner ------------------------------------------------------------
BuildingIdentifier trained(bool meter=false) {
    closed_loop::Scenario sc=closed_loop::scenarios()[5]; // flat prices
    sc.meter_pump_only=meter;sc.eval_slots=4;
    closed_loop::Harness h(sc);
    BuildingIdentifier id;
    h.run(closed_loop::Kind::Mpc,&id);
    return id;
}
PlannerInput planner_input(const BuildingIdentifier& id,HorizonResult& hz,int64_t now) {
    PlannerInput pi{};pi.pump_limits={16,26,0.5,true,true};
    pi.now_utc=now;pi.identifier=&id;pi.currency_scale=1.0;
    pi.heating_allowed=true;pi.target_valid=true;pi.target_c=12.0;
    pi.temperature_fresh=true;pi.indoor_c=12.0;
    pi.pump_state_known=true;pi.pump_heat=false;pi.minutes_in_mode=120;
    pi.horizon=&hz;
    pi.controls.runtime_budget_ms=60000;
    return pi;
}

void test_planner() {
    const BuildingIdentifier none;
    const BuildingIdentifier id=trained();
    const auto rep=id.report(now0);
    std::printf("trained identifier: %s, outdoor range %.1f..%.1f C\n",
        calibration_state_name(rep.state),rep.model.outdoor_min_c,rep.model.outdoor_max_c);
    CHECK(rep.state==CalibrationState::Calibrated);
    std::printf("qualification %u margin %.3f\n",qualify_horizon(rep,now0).slots,qualify_horizon(rep,now0).uncertainty_c);
    for(const auto& h:rep.horizons)std::printf("h=%u n=%u heat=%u off=%u mixed=%u rms=%.3f bias=%.3f max=%.3f age=%lld\n",h.slots,h.recent.count,h.heating.count,h.cooling.count,h.mixed.count,h.recent.rms_c,h.recent.bias_c,h.recent.max_abs_c,static_cast<long long>(now0-h.last_end_utc));
    auto d=make(now0,192,64);
    for(auto& w:d.weather) w.temperature_c=-3.0;
    auto fresh=[&]() {return join(d,now0,now0-600,now0-600);};
    {   auto hz=fresh();auto pi=planner_input(none,hz,now0);
        CHECK(plan_mpc(pi,nullptr).record.planning_fallback==MpcFallback::ModelLearning); }
    {   auto hz=fresh();auto pi=planner_input(id,hz,now0);
        std::vector<PlanRow> rows(max_horizon_slots);
        const auto o=plan_mpc(pi,rows.data());
        std::printf("plan full input rows=%zu reason=%s\n",o.rows,mpc_fallback_name(o.record.planning_fallback));
        CHECK(o.record.has_plan && o.record.status==MpcStatus::Ok && o.record.count>=8 && o.record.count<=192);
        CHECK(o.rows==o.record.count && o.rows>0 && rows[0].utc==now0 && rows[o.rows-1].utc==now0+static_cast<int64_t>(o.rows-1)*900);
        CHECK(!o.energy_in_kwh && std::isnan(o.energy_kwh) && std::isnan(rows[0].cost));
        double lowest=1e9;
        for(size_t i=0;i<o.rows;++i) lowest=std::min(lowest,rows[i].indoor_c);
        CHECK(lowest>=o.params.planning_min_c+o.params.planning_uncertainty_c-1e-6);
        CHECK(std::fabs(o.params.planning_min_c+o.params.planning_uncertainty_c-o.record.band.lower_c)<1e-9);
        CHECK(o.record.first_utc==now0 && o.record.computed_utc==now0); }
    {   auto hz=fresh();auto pi=planner_input(id,hz,now0);
        pi.low_temperature_cycle=true;
        std::vector<PlanRow> rows(max_horizon_slots);
        const auto o=plan_mpc(pi,rows.data());
        CHECK(o.record.low_temperature_cycle);
        CHECK(o.params.min_heat_minutes==15 && o.params.min_off_minutes==15);
        CHECK(o.record.has_plan && o.record.status==MpcStatus::Ok);
        for(size_t i=0;i<o.rows;++i)
            CHECK(!rows[i].heat || std::fabs(rows[i].setpoint_c-16.0)<1e-9);
    }
    {   auto hz=fresh();auto pi=planner_input(id,hz,now0);pi.target_c=21.0;
        CHECK(plan_mpc(pi,nullptr).record.planning_fallback==MpcFallback::TargetOutsideModel); }
    {   auto hz=fresh();auto pi=planner_input(id,hz,now0);pi.heating_allowed=false;
        CHECK(plan_mpc(pi,nullptr).record.planning_fallback==MpcFallback::NoHeatingMode); }
    {   auto hz=fresh();auto pi=planner_input(id,hz,now0);pi.pump_state_known=false;
        CHECK(plan_mpc(pi,nullptr).record.planning_fallback==MpcFallback::PumpStateUnknown); }
    {   auto hz=fresh();auto pi=planner_input(id,hz,now0);pi.temperature_fresh=false;
        CHECK(plan_mpc(pi,nullptr).record.planning_fallback==MpcFallback::TemperatureStale); }
    {   auto hz=fresh();auto pi=planner_input(id,hz,now0);pi.indoor_c=10.5;
        const auto o=plan_mpc(pi,nullptr);
        CHECK(!o.record.has_plan && o.record.planning_fallback==MpcFallback::BelowComfortFloor); }
    {   auto hz=fresh();auto pi=planner_input(id,hz,now0);pi.indoor_c=14.0;
        CHECK(plan_mpc(pi,nullptr).record.planning_fallback==MpcFallback::AboveComfortCeiling); }
    {   HorizonResult unused{};auto pi=planner_input(id,unused,now0);pi.horizon=nullptr;
        CHECK(plan_mpc(pi,nullptr).record.planning_fallback==MpcFallback::ForecastUnavailable); }
    {   auto d2=make(now0,20,64);
        auto hz=join(d2,now0,now0,now0,8);    // Ready but shorter than 32
        auto pi=planner_input(id,hz,now0);pi.min_slots=32;
        CHECK(plan_mpc(pi,nullptr).record.planning_fallback==MpcFallback::HorizonTooShort); }
    {   auto d2=d;for(auto& w:d2.weather) w.temperature_c=-30.0;
        auto hz=join(d2,now0,now0,now0);auto pi=planner_input(id,hz,now0);
        CHECK(plan_mpc(pi,nullptr).record.planning_fallback==MpcFallback::OutdoorOutsideLearned); }
    {   auto hz=fresh();auto pi=planner_input(id,hz,now0);
        // The valid first day can be planned even if later weather leaves
        // the learned domain. The forecast before that point is unchanged.
        for(size_t i=96;i<hz.bridge.count;++i)hz.bridge.periods[i].outdoor_c=-40;
        std::vector<PlanRow> rows(max_horizon_slots);
        const auto o=plan_mpc(pi,rows.data());
        std::printf("weather prefix rows=%zu reason=%s limit=%d\n",o.rows,mpc_fallback_name(o.record.planning_fallback),int(hz.limit));
        CHECK(o.record.has_plan && o.record.count>=8 && o.record.count<=96 && o.rows==o.record.count);
        CHECK(hz.bridge.count==o.record.count && (hz.limit==HorizonLimit::LearnedOutdoorRange || hz.limit==HorizonLimit::ModelValidation));
        CHECK(o.rows>0 && rows[o.rows-1].utc==now0+static_cast<int64_t>(o.rows-1)*900);
        CHECK(o.result.final_c>=o.record.band.target_c-1e-6); }
    {   auto hz=fresh();auto pi=planner_input(id,hz,now0);
        hz.bridge.periods[31].outdoor_c=-40;pi.min_slots=32;
        CHECK(plan_mpc(pi,nullptr).record.planning_fallback==MpcFallback::OutdoorOutsideLearned); }
    {   auto hz=fresh();auto pi=planner_input(id,hz,now0);
        pi.pump_heat=true;pi.pump_defrost_hold=true;pi.defrost_reports=7;
        const auto o=plan_mpc(pi,nullptr);
        CHECK(!o.record.has_plan && o.record.planning_fallback==MpcFallback::DefrostHold);
        CHECK(o.record.defrost_reports==7); }
    {   auto hz=fresh();auto pi=planner_input(id,hz,now0);pi.controls.runtime_budget_ms=0;
        CHECK(plan_mpc(pi,nullptr).record.planning_fallback==MpcFallback::SolverTimeout); }
    {   auto hz=fresh();auto pi=planner_input(id,hz,now0);pi.memory_budget_bytes=1024;
        CHECK(plan_mpc(pi,nullptr).record.planning_fallback==MpcFallback::ResourceLimit); }
    for(unsigned fail=1;fail<=6;++fail) {
        struct AllocationProbe {unsigned call=0,fail=0,live=0;};
        AllocationProbe probe{0,fail,0};
        auto hz=fresh();auto pi=planner_input(id,hz,now0);
        pi.controls.workspace_context=&probe;
        pi.controls.workspace_alloc=[](size_t bytes,void* ctx)->void* {
            auto& p=*static_cast<AllocationProbe*>(ctx);
            if(++p.call==p.fail)return nullptr;
            void* ptr=std::malloc(bytes);if(ptr)++p.live;return ptr;
        };
        pi.controls.workspace_free=[](void* ptr,void* ctx) {
            auto& p=*static_cast<AllocationProbe*>(ctx);--p.live;std::free(ptr);
        };
        const auto o=plan_mpc(pi,nullptr);
        CHECK(!o.record.has_plan && o.record.planning_fallback==MpcFallback::ResourceLimit);
        CHECK(probe.live==0);
    }
    {   // Plan bound to its slot: a horizon from another slot is refused.
        auto hz=fresh();auto pi=planner_input(id,hz,now0+900);
        CHECK(!plan_mpc(pi,nullptr).record.has_plan); }
    {   auto hz=fresh();auto pi=planner_input(id,hz,now0);
        pi.meter_pump_only=true;pi.require_pump_energy_model=true;
        const auto unmetered=plan_mpc(pi,nullptr);
        CHECK(!unmetered.record.has_plan && !unmetered.energy_in_kwh);
        CHECK(unmetered.record.planning_fallback==MpcFallback::PumpElectricLearning);
        auto live=base_input();live.plan=unmetered.record;
        const auto fallback=arbitrate(live);
        CHECK(fallback.source==ProposalSource::PriceControl);
        CHECK(fallback.mpc_state==MpcRunState::Calibrating);
    }
    {   const BuildingIdentifier metered=trained(true);
        auto hz=fresh();auto pi=planner_input(metered,hz,now0);pi.meter_pump_only=true;
        std::vector<PlanRow> rows(max_horizon_slots);
        const auto o=plan_mpc(pi,rows.data());
        CHECK(o.record.has_plan && o.energy_in_kwh);
        CHECK(std::isfinite(o.energy_kwh) && o.energy_kwh>0 && std::isfinite(o.cost));
        // Withdrawn confirmation: no kWh/currency claims.
        pi.meter_pump_only=false;auto hz2=fresh();pi.horizon=&hz2;
        CHECK(!plan_mpc(pi,nullptr).energy_in_kwh);
        pi.require_pump_energy_model=true;hz2=fresh();
        CHECK(plan_mpc(pi,nullptr).record.planning_fallback==MpcFallback::PumpElectricLearning);
        pi.meter_pump_only=true;hz2=fresh();
        CHECK(plan_mpc(pi,nullptr).record.has_plan); }
}

void test_terminal_stock_value_is_bounded_and_not_billed() {
    Parameters p=closed_loop::true_cottage();
    p.planning_min_c=10.0;p.maximum_indoor_c=14.0;
    p.min_heat_minutes=p.min_off_minutes=15;p.switching_penalty_eur=0;
    const State initial{12.0,false,120};
    std::array<Period,4> periods{};
    for(auto& d:periods)d={0.0,0.15,0,1};
    MpcRunControls controls{};
    controls.terminal_min_c=11.5;
    const auto normal=optimize(p,initial,periods.data(),periods.size(),3*1024*1024,controls);
    controls.terminal_value_per_c=0.25;controls.terminal_value_cap_c=0.4;
    const auto valued=optimize(p,initial,periods.data(),periods.size(),3*1024*1024,controls);
    CHECK(normal.status==MpcStatus::Ok && valued.status==MpcStatus::Ok);
    CHECK(valued.final_c>=controls.terminal_min_c-1e-8);
    const auto objective=[&](const MpcResult& r) {
        return r.cost_eur-controls.terminal_value_per_c*
            std::clamp(r.final_c-controls.terminal_min_c,0.,controls.terminal_value_cap_c);
    };
    CHECK(objective(valued)<=objective(normal)+1e-5);
    State state=initial;
    double bill=0;
    for(size_t i=0;i<valued.count;++i) {
        const auto st=advance(p,state,periods[i],valued.heat_16_c[i]!=0);
        bill+=st.electric_kwh*periods[i].total_price_eur_per_kwh;state=st.next;
    }
    CHECK(std::fabs(bill-valued.cost_eur)<1e-9);
    controls.terminal_value_cap_c=-1;
    CHECK(optimize(p,initial,periods.data(),periods.size(),3*1024*1024,controls).status==MpcStatus::InvalidInput);
}
// Independent exhaustive reference for a short physically constrained
// horizon. Compare the same terminal stock, margins, dwell and real bill.
void test_short_horizon_economic_reference() {
    Parameters p=closed_loop::true_cottage();
    p.planning_min_c=11.0;p.maximum_indoor_c=14.0;
    p.min_heat_minutes=30;p.min_off_minutes=30;p.switching_penalty_eur=0;
    const State initial{12.0,false,120};
    std::array<Period,12> periods{};
    for(size_t i=0;i<periods.size();++i)
        periods[i]={-2.0,i>=4 && i<8?0.48:0.09,0,1,0.10,0.10};
    MpcRunControls controls{};
    controls.terminal_min_c=12.0;
    double best=1e9;
    unsigned feasible=0;
    for(unsigned mask=0;mask<(1u<<periods.size());++mask) {
        State state=initial;double bill=0;bool ok=true;
        for(size_t i=0;i<periods.size();++i) {
            const bool heat=(mask>>i)&1u;
            if(heat!=state.heat_requested &&
               state.minutes_in_mode<(state.heat_requested?p.min_heat_minutes:p.min_off_minutes)){
                ok=false;break;
            }
            const auto step=advance(p,state,periods[i],heat);
            state=step.next;bill+=step.cost_eur;
            if(state.indoor_c<p.planning_min_c+p.planning_uncertainty_c+periods[i].lower_margin_c-1e-8 ||
               state.indoor_c>p.maximum_indoor_c-periods[i].upper_margin_c+1e-8){ok=false;break;}
        }
        if(ok && state.indoor_c>=controls.terminal_min_c-1e-8){++feasible;best=std::min(best,bill);}
    }
    const auto r=optimize(p,initial,periods.data(),periods.size(),3*1024*1024,controls);
    CHECK(feasible>0 && r.status==MpcStatus::Ok);
    CHECK(r.final_c>=controls.terminal_min_c-1e-8);
    CHECK(std::fabs(r.cost_eur-best)<1e-8);
    std::printf("Economic reference: %u feasible trajectories, optimum %.6f, MPC %.6f EUR\n",
                feasible,best,r.cost_eur);
}
void test_short_fixed_search_recovers_pruned_trajectory() {
    Parameters p{};
    p.loss_kw_per_c=.02;p.thermal_mass_kwh_per_c=.12;
    p.heat_kw_at_zero_c=1.38;p.minimum_heat_kw=1.38;p.cop_at_zero_c=1.1;
    p.minimum_cop=1;p.maximum_cop=1.2;p.planning_min_c=11.5;p.maximum_indoor_c=15.3;
    p.min_heat_minutes=p.min_off_minutes=15;p.identified_response=p.identified_electric=true;
    p.start_effect_c=-.55;p.stop_effect_c=.535;p.electric_on_kw=1.2;p.switching_penalty_eur=0;
    const State initial{12.3784541,false,60};
    const std::array<Period,8> periods{{
        {5.340467,.147163,.15,1,.409882,.157112},
        {5.970779,.092343,.15,1,.218934,.118747},
        {1.458251,.128046,.15,1,.368985,.019522},
        {5.250258,.225613,.15,1,.066226,.110290},
        {2.336597,.201609,.15,1,.550146,.058003},
        {6.101115,.202304,.15,1,.205588,.228965},
        {4.384649,.163084,.15,1,.583401,.725241},
        {6.114825,.090994,.15,1,.218892,.823222}
    }};
    MpcRunControls controls{};
    controls.terminal_min_c=12.689595;
    const auto solve=[&]() {return optimize(p,initial,periods.data(),periods.size(),3*1024*1024,controls);};
    CHECK(solve().status==MpcStatus::Infeasible);
    controls.verify_short_fixed_feasibility=true;
    const auto proof=solve();
    CHECK(proof.status==MpcStatus::Ok && proof.count==periods.size() && proof.heat_16_c[0]);
    State state=initial;
    for(size_t i=0;i<proof.count;++i) {
        CHECK(proof.heat_16_c[i]==(i==0));
        state=advance(p,state,periods[i],proof.heat_16_c[i]).next;
        CHECK(state.indoor_c>=p.planning_min_c+periods[i].lower_margin_c);
        CHECK(state.indoor_c<=p.maximum_indoor_c-periods[i].upper_margin_c);
    }
    CHECK(state.indoor_c>=controls.terminal_min_c);
    controls.permit_off=false;
    CHECK(solve().status==MpcStatus::Infeasible);
    controls.runtime_budget_ms=0;
    CHECK(solve().status==MpcStatus::Timeout);
}

void test_equal_price_tie_keeps_existing_off_request() {
    Parameters p=closed_loop::true_cottage();
    p.planning_min_c=10.0;p.maximum_indoor_c=15.0;
    p.min_heat_minutes=p.min_off_minutes=15;p.switching_penalty_eur=0;
    const State initial{12.0,false,120};
    std::array<Period,6> periods{};
    for(auto& d:periods)d={8.0,0.0,0,1};
    MpcRunControls controls{};
    controls.terminal_min_c=10.0;
    const auto r=optimize(p,initial,periods.data(),periods.size(),3*1024*1024,controls);
    CHECK(r.status==MpcStatus::Ok && r.starts==0);
    CHECK(r.cost_eur==0 && r.final_c>=controls.terminal_min_c);
}
void test_price_baseline_requires_matching_heat_stock_and_comfort() {
    auto p=closed_loop::true_cottage();
    p.planning_min_c=21;p.maximum_indoor_c=22;
    p.min_heat_minutes=p.min_off_minutes=30;
    p.variable_setpoints=true;
    const State initial{21.5,false,60};
    PlannerInput input{};
    input.target_c=21.5;
    input.pump_limits={22,23,1,true,true};
    std::array<Period,24> periods{};
    for(auto& d:periods)d={21.5,0.2,0,1};
    MpcResult mpc{};
    mpc.status=MpcStatus::Ok;mpc.count=8;
    mpc.final_c=21.52;mpc.cost_eur=0.4;
    CHECK(price_control_dominates(input,p,initial,periods.data(),24,24,mpc,21.5));
    CHECK(!price_control_dominates(input,p,initial,periods.data(),8,24,mpc,21.5));
    CHECK(!price_control_dominates(input,p,initial,periods.data(),24,24,mpc,21.51));
    mpc.final_c=21.6;
    CHECK(!price_control_dominates(input,p,initial,periods.data(),24,24,mpc,21.5));
    mpc.final_c=21.5;mpc.cost_eur=-0.1;
    CHECK(!price_control_dominates(input,p,initial,periods.data(),24,24,mpc,21.5));
    mpc.cost_eur=0.4;periods[2].lower_margin_c=0.7;
    CHECK(!price_control_dominates(input,p,initial,periods.data(),24,24,mpc,21.5));
}

void test_timed_midea_dispatch_phases_and_receipt() {
    auto in=base_input();
    in.plan=good_plan(false);
    in.plan.within_first_quarter={7,16};
    in.plan.computed_monotonic_ms=100000;
    in.plan.pump_endpoint_generation=4;
    in.plan.pump_link_generation=2;
    in.plan.pump_config_generation=3;
    in.pump_endpoint_generation=4;
    in.pump_link_generation=2;
    in.pump_config_generation=3;
    in.timed_actuation_ready=true;
    const auto due=now0+420;
    const auto tick=[&](int64_t utc) {
        in.now_utc=utc;
        in.monotonic_ms=100000+(utc-in.plan.computed_utc)*1000;
        return arbitrate(in);
    };
    CHECK(tick(due-1).proposal.action==BootstrapAction::Hold);
    const auto dispatched=tick(due);
    CHECK(dispatched.source==ProposalSource::Mpc);
    CHECK(dispatched.proposal.action==BootstrapAction::HeatSetpoint);
    CHECK(dispatched.proposal.heat_setpoint_c==16 && dispatched.proposal.timed_switch_utc==due);
    CHECK(dispatched.proposal.timed_plan_computed_utc==in.plan.computed_utc);
    CHECK(tick(due+30).fallback==MpcFallback::PlanStale);
    in.pump_heat=true;
    in.pump_setpoint_c=16;
    ++in.mode_generation;
    CHECK(tick(due+11).fallback==MpcFallback::PlanInputsChanged);
    in.automatic_queued_utc=due;
    in.automatic_confirmed_utc=due+10;
    CHECK(tick(due+31).source==ProposalSource::Mpc);
    CHECK(timed_request_confirmed(in));
    in.pump_link_generation++;
    CHECK(tick(due+31).fallback==MpcFallback::PlanInputsChanged);
    in.pump_link_generation--;
    in.monotonic_ms-=4000;
    CHECK(plan_validity(in)==MpcFallback::PlanStale);
    in.timed_actuation_ready=false;
    CHECK(tick(due).fallback==MpcFallback::TimedActuationUnavailable);
    in.timed_actuation_ready=true;
    in.plan=good_plan(true);
    in.plan.initial_heat=true;
    in.plan.mode_generation=in.mode_generation;
    in.plan.within_first_quarter={7,0};
    in.plan.computed_monotonic_ms=100000;
    in.plan.pump_endpoint_generation=4;
    in.plan.pump_link_generation=2;
    in.plan.pump_config_generation=3;
    CHECK(tick(due-1).proposal.action==BootstrapAction::Hold);
    CHECK(tick(due).proposal.action==BootstrapAction::Off);
    in.pump_heat=false;
    ++in.mode_generation;
    in.automatic_queued_utc=due-1;
    CHECK(tick(due+31).fallback==MpcFallback::PlanInputsChanged);
    in.automatic_queued_utc=due;
    in.automatic_confirmed_utc=due+8;
    CHECK(tick(due+31).source==ProposalSource::Mpc);
    CHECK(timed_request_confirmed(in));
}

void test_timed_first_quarter_reference() {
    Parameters p=closed_loop::true_cottage();
    p.thermal_mass_kwh_per_c=1.0;
    p.loss_kw_per_c=0.1;
    p.heat_kw_at_zero_c=4;
    p.heat_kw_change_per_outdoor_c=0;
    p.planning_min_c=11.5;
    p.maximum_indoor_c=12.6;
    p.min_heat_minutes=7;
    p.min_off_minutes=30;
    p.identified_response=true;
    p.identified_electric=true;
    p.electric_on_kw=1.2;
    p.electric_intercept_kw=0.01;
    p.switching_penalty_eur=0;
    const State initial{12,true,60};
    const Period price{10,-0.20,0,1};
    MpcRunControls controls{};
    controls.terminal_min_c=11.9;
    const auto regular=optimize(p,initial,&price,1,3*1024*1024,controls);
    CHECK(regular.status==MpcStatus::Ok && !regular.heat_16_c[0]);
    controls.evaluate_first_quarter_switches=true;
    const auto timed=optimize(p,initial,&price,1,3*1024*1024,controls);
    CHECK(timed.status==MpcStatus::Ok && timed.heat_16_c[0] && timed.starts==0);
    CHECK(timed.within_first_quarter.minute==7 && timed.within_first_quarter.next_setpoint_c==0);
    CHECK(timed.final_c>=regular.final_c && timed.cost_eur<regular.cost_eur);
    // Independent analytic integration: 7/60 h at 1.2 kW, quarter-hour standby.
    const double expected_kwh=1.2*7/60+0.01/4;
    CHECK(std::fabs(timed.electric_kwh-expected_kwh)<1e-10);
    const double peak=10+(12-10)*std::exp(-0.1*7/60)+40*(1-std::exp(-0.1*7/60));
    const double end=10+(peak-10)*std::exp(-0.1*8/60);
    CHECK(peak<=p.maximum_indoor_c && std::fabs(timed.final_c-end)<1e-10);
    const auto replay=replay_first_quarter(p,initial,price,16,timed.within_first_quarter);
    CHECK(std::fabs(replay.cost_eur-timed.cost_eur)<1e-10 && !replay.next.heat_requested);
    CHECK(replay.next.minutes_in_mode==8);
    CHECK(!std::isfinite(replay_first_quarter(p,initial,price,16,{15,0}).next.indoor_c));

    // A seven-minute stop can make a previously infeasible quarter safe.
    const auto rescued=optimize(p,State{12,true,0},&price,1,3*1024*1024,controls);
    CHECK(rescued.status==MpcStatus::Ok && rescued.within_first_quarter.minute==7);
    auto stricter=p;
    stricter.min_heat_minutes=15;
    const auto blocked=optimize(stricter,State{12,true,0},&price,1,3*1024*1024,controls);
    CHECK(blocked.status!=MpcStatus::Ok);

    auto startup=p;
    startup.electric_start_delta_kw=0.2;
    const auto pulse=replay_first_quarter(startup,State{12,false,60},price,16,{7,0});
    CHECK(std::fabs(pulse.electric_kwh-expected_kwh-0.05)<1e-10);
    auto flat=price;
    flat.total_price_eur_per_kwh=0;
    const auto flat_plan=optimize(p,initial,&flat,1,3*1024*1024,controls);
    CHECK(flat_plan.status==MpcStatus::Ok && !flat_plan.within_first_quarter.minute);

    // In a mild cheap quarter followed by an expensive cold one, the full
    // cheap request breaches the ceiling. Test the shorter shift at a
    // terminal temperature at least as high as the regular plan.
    p.min_off_minutes=7;
    p.heat_kw_at_zero_c=2.5;
    p.heat_kw_change_per_outdoor_c=0.15;
    p.planning_min_c=11.2;
    const State off{12,false,60};
    const Period forecast[]={{10,0.03,0,1},{-10,0.40,0,1}};
    controls.terminal_min_c=11.6;
    auto whole_controls=controls;
    whole_controls.evaluate_first_quarter_switches=false;
    const auto whole=optimize(p,off,forecast,2,3*1024*1024,whole_controls);
    const auto shifted=optimize(p,off,forecast,2,3*1024*1024,controls);
    CHECK(whole.status==MpcStatus::Ok && shifted.status==MpcStatus::Ok);
    CHECK(!whole.heat_16_c[0] && whole.heat_16_c[1]);
    CHECK(shifted.within_first_quarter.minute>0 && !shifted.heat_16_c[1]);
    CHECK(shifted.final_c>=whole.final_c && shifted.minimum_c>=p.planning_min_c);
    CHECK(shifted.starts==whole.starts && shifted.cost_eur<whole.cost_eur);
    std::printf("Timed positive-tariff reference: regular %.6f timed %.6f EUR, terminal %.4f / %.4f C\n",
                whole.cost_eur,shifted.cost_eur,whole.final_c,shifted.final_c);
}

void test_remaining_dwell_on_nonquarter_boundary() {
    Parameters p=closed_loop::true_cottage();
    p.thermal_mass_kwh_per_c=1.0;
    p.loss_kw_per_c=0.1;
    p.heat_kw_at_zero_c=4;
    p.heat_kw_change_per_outdoor_c=0;
    p.planning_min_c=11.5;
    p.maximum_indoor_c=13.05;
    p.min_heat_minutes=20;
    p.min_off_minutes=30;
    p.identified_response=true;
    const State initial{12,true,8};
    const Period periods[]={{10,0.06,0,1},{10,0.60,0,1}};
    const auto legal=optimize(p,initial,periods,2);
    CHECK(legal.status==MpcStatus::Ok && legal.heat_16_c[0] && !legal.heat_16_c[1]);
    p.min_heat_minutes=24;
    CHECK(optimize(p,initial,periods,2).status!=MpcStatus::Ok);
}
void test_forced_off_recovery() {
    // Synthetic identified low-temperature plant, not a private field trace.
    Parameters p{};
    p.loss_kw_per_c=0.02;p.thermal_mass_kwh_per_c=0.12;
    p.heat_kw_at_zero_c=1.32;p.minimum_heat_kw=1.30;
    p.cop_at_zero_c=1.1;p.minimum_cop=1;p.maximum_cop=1.2;
    p.planning_min_c=11.5;p.maximum_indoor_c=15.3;
    p.min_heat_minutes=p.min_off_minutes=15;
    p.identified_response=p.identified_electric=true;
    p.start_effect_c=-0.55;p.stop_effect_c=0.5;
    p.electric_on_kw=1.2;p.switching_penalty_eur=0;
    Period periods[4]{};
    for(size_t i=0;i<4;i++) {
        periods[i]={4.0,0.10,0.16,1.0,i?1.10:0.70,i?0.80:0.55};
    }
    MpcRunControls controls{};controls.terminal_min_c=12.60;
    const auto solve=[&](State initial,double& deficit) {
        return optimize_forced_off_recovery(p,initial,periods,4,
            3*1024*1024,controls,deficit);
    };
    for(unsigned age:{0u,7u,14u}) {
        State initial{11.55,false,age};
        const auto strict=optimize(p,initial,periods,4,3*1024*1024,controls);
        CHECK(strict.status==MpcStatus::Infeasible);
        double deficit=-1;
        const auto recovered=solve(initial,deficit);
        CHECK(recovered.status==MpcStatus::Ok && recovered.count==4);
        CHECK(!recovered.heat_16_c[0] && recovered.heat_16_c[1]);
        CHECK(deficit>0.5 && deficit<0.7);
        CHECK(periods[0].lower_margin_c==0.70);
        State replay=initial;
        for(size_t i=0;i<recovered.count;i++) {
            replay=advance(p,replay,periods[i],recovered.heat_16_c[i]!=0).next;
            CHECK(replay.indoor_c>=p.planning_min_c+(i?periods[i].lower_margin_c:0)-1e-8);
            CHECK(replay.indoor_c<=p.maximum_indoor_c-periods[i].upper_margin_c+1e-8);
        }
        CHECK(replay.indoor_c>=controls.terminal_min_c-1e-8);
    }
    double deficit=-1;
    CHECK(optimize(p,{11.55,false,15},periods,4,3*1024*1024,controls).status==MpcStatus::Ok);
    CHECK(solve({11.55,false,15},deficit).status==MpcStatus::Infeasible && deficit==0);
    CHECK(solve({11.49,false,0},deficit).status!=MpcStatus::Ok && deficit==0);
    CHECK(solve({11.55,true,0},deficit).status!=MpcStatus::Ok && deficit==0);
    periods[0].outdoor_c=-5;
    CHECK(solve({11.55,false,0},deficit).status!=MpcStatus::Ok && deficit==0);
    periods[0].outdoor_c=4;
    periods[1].lower_margin_c=2.8;
    CHECK(solve({11.55,false,0},deficit).status!=MpcStatus::Ok && deficit==0);
    periods[1].lower_margin_c=1.1;
    CHECK(periods[0].lower_margin_c==0.70);
    controls.evaluate_first_quarter_switches=true;
    CHECK(solve({11.55,false,0},deficit).status!=MpcStatus::Ok && deficit==0);
    controls.evaluate_first_quarter_switches=false;
    controls.cancel_requested=[](void*){return true;};
    CHECK(solve({11.55,false,0},deficit).status==MpcStatus::Cancelled && deficit==0);
    CHECK(periods[0].lower_margin_c==0.70);

    // Recovered plan is HOLD only, subject to all ordinary live gates.
    auto in=base_input();
    in.pump_gateway_request=true;
    in.plan=good_plan(false);
    in.plan.low_temperature_cycle=in.plan.maintenance_storage=true;
    in.plan.forced_off_recovery=true;in.plan.recovery_robust_deficit_c=0.6;
    in.plan.initial_mode_minutes=7;
    in.bootstrap.low_temperature_cycle=in.bootstrap.maintenance_storage=true;
    in.bootstrap.below_native_minimum_cycle=true;
    CHECK(mpc_comfort_band(12,in.plan.band,{},false,true));
    const auto accepted=arbitrate(in);
    CHECK(accepted.source==ProposalSource::Mpc && accepted.proposal.action==BootstrapAction::Hold);
    ControlSnapshot gate{};
    gate.armed=gate.heating_mode=gate.temperature_fresh=gate.market_fresh=true;
    gate.cn105_link_fresh=gate.bridge_get_ok=true;
    gate.proposal=accepted.proposal;
    CHECK(choose_mitsubishi_control(gate).step==ControlStep::None);
    in.plan.limits.min_c=11.5;in.limits=in.plan.limits;
    CHECK(plan_validity(in)==MpcFallback::PlanInputsChanged);
    in.plan.limits={};in.limits={};
    in.indoor_c=in.plan.band.lower_c;
    CHECK(plan_validity(in)==MpcFallback::BelowComfortFloor);
    in.indoor_c=12;
    in.pump_heat=true;
    CHECK(plan_validity(in)==MpcFallback::PlanInputsChanged);
    in.pump_heat=false;in.now_utc=now0+900;
    CHECK(plan_validity(in)==MpcFallback::PlanStale);
    in.now_utc=now0+40;in.plan.first_heat=true;
    CHECK(plan_validity(in)==MpcFallback::PlanInputsChanged);
}


void test_stable_off_coast() {
    // A warm small building with a large fixed HEAT quantum. Generic
    // switching uncertainty makes all four-quarter plans infeasible.
    Parameters p{};
    p.loss_kw_per_c=.02;p.thermal_mass_kwh_per_c=.12;
    p.heat_kw_at_zero_c=1.38;p.minimum_heat_kw=1.38;
    p.cop_at_zero_c=1.1;p.minimum_cop=1;p.maximum_cop=1.2;
    p.planning_min_c=11.5;p.maximum_indoor_c=15.3;
    p.min_heat_minutes=p.min_off_minutes=15;
    p.identified_response=p.identified_electric=true;
    p.start_effect_c=-.55;p.stop_effect_c=.535;
    p.electric_on_kw=1.2;p.switching_penalty_eur=0;
    CalibrationReport c{};c.state=CalibrationState::Validating;
    c.model.plausible=true;c.last_sample_utc=now0-900;
    for(unsigned i=0;i<2;++i) {
        auto& h=c.horizons[i];h.slots=i?4:1;h.completed=20;h.last_end_utc=now0;
        h.recent.count=20;h.recent.rms_c=.31;h.recent.bias_c=.06;
        h.recent.max_abs_c=i?1.1946:.70;
        h.recent.over_c=i?1.1946:.70;h.recent.under_c=i?.8262:.55;
        h.cooling.count=16;h.mixed.count=4;
    }
    for(auto& e:c.stable_off) {
        e.independent.count=20;e.independent.rms_c=.14;e.independent.bias_c=.04;
        e.independent.max_abs_c=.55;e.independent.over_c=.55;e.independent.under_c=.20;
        e.all=e.independent;e.all.count=40;e.last_end_utc=now0;
        e.indoor_min_c=11.5;e.indoor_max_c=13.6;e.outdoor_min_c=1.5;e.outdoor_max_c=4.6;
    }
    std::array<Period,4> periods{};
    for(unsigned i=0;i<4;++i) {
        const auto q=qualify_horizon(c,now0,i+1);
        CHECK(q.slots==i+1);
        periods[i]={4.9,.10,.15,1,q.lower_margin_c,q.upper_margin_c};
    }
    MpcRunControls controls{};controls.terminal_min_c=12.6946;
    const State initial{12.33,false,60};
    const auto old=optimize(p,initial,periods.data(),4,3*1024*1024,controls);
    CHECK(old.status==MpcStatus::Infeasible);
    const auto coast=[&](const CalibrationReport& evidence,State s=State{12.33,false,60},
                         double target=12) {
        auto d=periods;
        return optimize_stable_off_coast(p,s,d.data(),d.size(),evidence,now0,target);
    };
    auto d=periods;
    const auto result=optimize_stable_off_coast(p,initial,d.data(),4,c,now0,12);
    CHECK(result.status==MpcStatus::Ok && result.count==4 && result.cost_eur==0 && result.electric_kwh==0);
    CHECK(result.final_c>=12 && result.starts==0);
    // A verified OFF prefix can remain safe when the fourth quarter can
    // no longer reach the terminal target. Use its own three-lead bounds.
    auto short_periods=periods;
    for(auto& period:short_periods)period.outdoor_c=1.5;
    const State cooling{12.57,false,60};
    const auto full_coast=optimize_stable_off_coast(p,cooling,short_periods.data(),4,c,now0,12);
    CHECK(full_coast.status==MpcStatus::Infeasible);
    const auto shorter=optimize_stable_off_coast(p,cooling,short_periods.data(),3,c,now0,12);
    CHECK(shorter.status==MpcStatus::Ok && shorter.count==3 && shorter.final_c>=12);
    for(size_t i=0;i<shorter.count;++i)CHECK(!shorter.heat_16_c[i]);

    State s=initial;
    for(unsigned i=0;i<4;++i) {
        CHECK(!result.heat_16_c[i] && !result.setpoint_c100[i]);
        CHECK(d[i].lower_margin_c>=.55);
        CHECK(d[i].lower_margin_c<periods[i].lower_margin_c);
        s=advance(p,s,d[i],false).next;
        CHECK(s.indoor_c>=p.planning_min_c+d[i].lower_margin_c);
        CHECK(s.indoor_c<=p.maximum_indoor_c-d[i].upper_margin_c);
    }
    CHECK(coast(c,{12.33,true,60}).status==MpcStatus::Infeasible);
    CHECK(coast(c,{12.33,false,14}).status==MpcStatus::Infeasible);
    CHECK(coast(c,{11.99,false,60}).status==MpcStatus::Infeasible);
    CHECK(coast(c,{14,false,60}).status==MpcStatus::Infeasible);
    CHECK(coast(c,initial,12.5).status==MpcStatus::Infeasible);
    auto bad=c;bad.stable_off[3].independent.count=11;
    CHECK(coast(bad).status==MpcStatus::Infeasible);
    bad=c;bad.stable_off[1].all.max_abs_c=1.6;
    CHECK(coast(bad).status==MpcStatus::Infeasible);
    bad=c;bad.stable_off[2].last_end_utc=now0-7*3600;
    CHECK(coast(bad).status==MpcStatus::Infeasible);
    bad=c;bad.horizons[1].mixed.count=0;
    CHECK(coast(bad).status==MpcStatus::Infeasible); // never-calibrated model
    // Reproduce the long-OFF regression: a previously calibrated plant
    // lacks switching windows, but has adequate independent OFF evidence.
    auto sparse=c;sparse.state=CalibrationState::Calibrated;sparse.block=CalibrationBlock::None;
    for(auto& h:sparse.horizons)h.mixed.count=0;
    CHECK(!qualify_horizon(sparse,now0).slots);
    CHECK(qualify_stable_off_horizon(sparse,now0,initial.indoor_c)==4);
    CHECK(coast(sparse).status==MpcStatus::Ok);
    sparse.state=CalibrationState::Degraded;sparse.block=CalibrationBlock::NeedValidationWindows;
    CHECK(coast(sparse).status==MpcStatus::Ok);
    sparse.block=CalibrationBlock::RecentValidationFailed;
    CHECK(coast(sparse).status==MpcStatus::Infeasible);
    sparse.state=CalibrationState::Calibrated;sparse.block=CalibrationBlock::None;
    bad=sparse;bad.horizons[0].recent.max_abs_c=1.6;
    CHECK(coast(bad).status==MpcStatus::Infeasible);
    bad=sparse;bad.horizons[1].recent.bias_c=.26;
    CHECK(coast(bad).status==MpcStatus::Infeasible);
    bad=sparse;bad.stable_off[0].independent.count=11;
    CHECK(!qualify_stable_off_horizon(bad,now0,initial.indoor_c));
    CHECK(coast(bad).status==MpcStatus::Infeasible);
    bad=sparse;bad.last_sample_utc=now0-3*3600;
    CHECK(coast(bad).status==MpcStatus::Infeasible);
    CHECK(coast(sparse,{12.33,true,60}).status==MpcStatus::Infeasible);
    CHECK(coast(sparse,{11.99,false,60}).status==MpcStatus::Infeasible);
    periods[3].total_price_eur_per_kwh=-.01;
    CHECK(coast(c).status==MpcStatus::Infeasible);
    periods[3].total_price_eur_per_kwh=.1;periods[3].outdoor_c=8;
    CHECK(coast(c).status==MpcStatus::Infeasible);
    periods[3].outdoor_c=4.9;p.planning_min_c=12;
    CHECK(coast(c).status==MpcStatus::Infeasible);
    p.planning_min_c=11.5;p.electric_intercept_kw=.01;
    CHECK(coast(c).status==MpcStatus::Infeasible);
    auto in=base_input();in.pump_gateway_request=true;
    in.plan=good_plan(false);in.plan.count=4;in.plan.initial_heat=false;in.pump_heat=false;
    in.plan.low_temperature_cycle=in.plan.maintenance_storage=true;
    in.plan.stable_off_conditioned=true;in.plan.initial_mode_minutes=60;
    in.plan.first_setpoint_c=0;
    in.validated_slots=0;in.stable_off_validated_slots=4;
    in.bootstrap.low_temperature_cycle=in.bootstrap.maintenance_storage=true;
    in.bootstrap.below_native_minimum_cycle=true;
    CHECK(mpc_comfort_band(12,in.plan.band,{},false,true));
    CHECK(arbitrate(in).source==ProposalSource::Mpc);
    CHECK(arbitrate(in).proposal.action==BootstrapAction::Hold);
    in.plan.count=3;
    CHECK(arbitrate(in).source==ProposalSource::Mpc);
    CHECK(arbitrate(in).proposal.action==BootstrapAction::Hold);
    in.plan.count=1;
    CHECK(arbitrate(in).source!=ProposalSource::Mpc);
    in.plan.count=3;in.stable_off_validated_slots=3;
    CHECK(arbitrate(in).source!=ProposalSource::Mpc);
    in.plan.count=4;in.stable_off_validated_slots=4;
    // OFF-only evidence must never validate an ordinary switching plan.
    auto unauthorized=in;unauthorized.plan.stable_off_conditioned=false;
    unauthorized.plan.first_heat=true;unauthorized.plan.first_setpoint_c=16;
    CHECK(arbitrate(unauthorized).source!=ProposalSource::Mpc);
    unauthorized=in;unauthorized.plan.first_heat=true;unauthorized.plan.first_setpoint_c=16;
    CHECK(arbitrate(unauthorized).source!=ProposalSource::Mpc);
    unauthorized=in;unauthorized.stable_off_validated_slots=0;
    CHECK(arbitrate(unauthorized).source!=ProposalSource::Mpc);
    unauthorized=in;unauthorized.temperature_fresh=false;
    CHECK(arbitrate(unauthorized).source!=ProposalSource::Mpc);
    in.indoor_c=11.99;
    CHECK(arbitrate(in).source!=ProposalSource::Mpc);
    in.indoor_c=12.33;in.pump_heat=true;
    CHECK(arbitrate(in).source!=ProposalSource::Mpc);
    in.pump_heat=false;in.model_revision++;
    CHECK(arbitrate(in).source!=ProposalSource::Mpc);
}

void test_afterheat_is_consistent() {
    // MPC search and exact replay use the same after-heat term.
    Parameters p=closed_loop::true_cottage();
    p.planning_min_c=8.0;p.maximum_indoor_c=14.5;p.min_heat_minutes=60;p.min_off_minutes=60;
    p.switching_penalty_eur=0.02;p.stop_afterheat_kwh=0.3;
    std::vector<Period> periods(96,Period{-5.0,0.1,0.0,1.0});
    for(size_t i=40;i<60;++i) periods[i].total_price_eur_per_kwh=0.9;
    const auto r=optimize(p,State{10.0,false,120},periods.data(),periods.size());
    CHECK(r.status==MpcStatus::Ok);
    State s{10.0,false,120};
    for(size_t i=0;i<r.count;++i) s=advance(p,s,periods[i],r.heat_16_c[i]!=0).next;
    CHECK(std::fabs(s.indoor_c-r.final_c)<1e-9);
    Parameters q=p;q.stop_afterheat_kwh=0;
    const auto a=advance(p,State{12.0,true,60},periods[0],false);
    const auto b=advance(q,State{12.0,true,60},periods[0],false);
    CHECK(a.next.indoor_c>b.next.indoor_c);
    CHECK(std::fabs(a.electric_kwh-b.electric_kwh)<1e-12);   // free heat, no kWh
    p.stop_afterheat_kwh=2.5;CHECK(!valid(p));
    p.stop_afterheat_kwh=-0.1;CHECK(!valid(p));
}
// --- Codex round 3 (PR #63) ---------------------------------------------
void test_plan_survives_only_its_own_single_transition() {
    // Plan: pump OFF at planning time, first decision HEAT, generation 10.
    const auto mk=[]() {
        auto in=base_input();
        in.plan.mode_generation=10;in.mode_generation=10;
        return in;
    };
    {   auto in=mk();                                   // nothing changed
        CHECK(plan_validity(in)==MpcFallback::None);
        CHECK(arbitrate(in).source==ProposalSource::Mpc); }
    {   auto in=mk();in.mode_generation=11;in.pump_heat=true;
        in.own_transition_confirmed=true;              // exactly one, confirmed
        CHECK(plan_validity(in)==MpcFallback::None); }
    {   auto in=mk();in.mode_generation=11;in.pump_heat=true;
        in.own_transition_confirmed=false;             // no readback confirmation
        CHECK(plan_validity(in)==MpcFallback::PlanInputsChanged); }
    // Two or more extra changes in the same 15-minute slot: HEAT->OFF->HEAT
    // after the own OFF->HEAT is 10 -> 13 and must re-plan, whatever the
    // final state or confirmation flag says.
    for(uint32_t gen:{12u,13u,14u}) {
        for(bool heat:{false,true}) {
            auto in=mk();in.mode_generation=gen;in.pump_heat=heat;
            in.own_transition_confirmed=true;
            CHECK(plan_validity(in)==MpcFallback::PlanInputsChanged);
            CHECK(arbitrate(in).source==ProposalSource::PriceControl);
        }
    }
    {   // Manual / remote change that returns the pump to its ORIGINAL state:
        // OFF -> HEAT -> OFF is two increments and ends where the plan began.
        auto in=mk();in.mode_generation=12;in.pump_heat=false;
        CHECK(plan_validity(in)==MpcFallback::PlanInputsChanged);
        in.own_transition_confirmed=true;
        CHECK(plan_validity(in)==MpcFallback::PlanInputsChanged); }
    {   // One increment, pump back in the original state: not the plan's
        // transition (the verified state is not the planned one).
        auto in=mk();in.mode_generation=11;in.pump_heat=false;
        in.own_transition_confirmed=true;
        CHECK(plan_validity(in)==MpcFallback::PlanInputsChanged); }
    {   // Pump measurement lost: no plan. It recovers with a source gap, which
        // advances the generation without a confirmed transition: re-plan.
        auto in=mk();in.pump_state_known=false;
        CHECK(plan_validity(in)==MpcFallback::PumpStateUnknown);
        in.pump_state_known=true;in.mode_generation=11;in.pump_heat=false;
        CHECK(plan_validity(in)==MpcFallback::PlanInputsChanged);
        // Gap and the own transition in one slot: 10 -> 12 re-plans.
        in.mode_generation=12;in.pump_heat=true;in.own_transition_confirmed=true;
        CHECK(plan_validity(in)==MpcFallback::PlanInputsChanged); }
    {   // 32-bit generation wrap-around: exactly one increment still counts.
        auto in=mk();in.plan.mode_generation=0xFFFFFFFFu;in.mode_generation=0;
        in.pump_heat=true;in.own_transition_confirmed=true;
        CHECK(plan_validity(in)==MpcFallback::None);
        in.mode_generation=1;
        CHECK(plan_validity(in)==MpcFallback::PlanInputsChanged); }
    {   // The plan expected no mode change: any increment is foreign.
        auto in=mk();in.plan=good_plan(false);in.plan.mode_generation=10;
        in.mode_generation=11;in.own_transition_confirmed=true;
        CHECK(plan_validity(in)==MpcFallback::PlanInputsChanged);
        in.mode_generation=10;
        CHECK(plan_validity(in)==MpcFallback::None); }
}

void test_dashboard_validity_equals_controller_decision() {
    // plan_validity() is what /api/plan and /api/mpc show; arbitrate() is
    // what the controller acts on. They must agree on EVERY input.
    const CalibrationState calibs[]={CalibrationState::Calibrated,CalibrationState::Learning,
        CalibrationState::Validating,CalibrationState::Degraded};
    const ComfortLimits limits[]={{0,0},{11.0,13.5},{12.5,13.5},{13.0,13.5},{11.0,12.0},{4.0,0}};
    unsigned combos=0,valid_count=0;
    for(CalibrationState cal:calibs)
    for(bool fresh:{true,false})
    for(bool known:{true,false})
    for(uint32_t delta:{0u,1u,2u})
    for(bool conf:{true,false})
    for(bool pump_heat:{true,false})
    for(bool first_heat:{true,false})
    for(double indoor:{10.9,11.5,12.0,13.0,13.4,13.6,double(NAN)})
    for(const ComfortLimits& lim:limits)
    for(int stale:{0,1}) {
        auto in=base_input();
        in.calibration=cal;in.validated_slots=cal==CalibrationState::Calibrated?192:0;
        in.temperature_fresh=fresh;in.pump_state_known=known;
        in.plan=good_plan(first_heat);in.plan.mode_generation=5;
        in.mode_generation=5+delta;in.own_transition_confirmed=conf;
        in.pump_heat=pump_heat;in.indoor_c=indoor;in.limits=lim;
        in.plan.limits=ComfortLimits{};   // plan built without limits
        if(stale) in.now_utc=now0+900;
        const MpcFallback v=plan_validity(in);
        const ArbiterOutput o=arbitrate(in);
        ++combos;
        CHECK((v==MpcFallback::None)==(o.source==ProposalSource::Mpc));
        CHECK(o.fallback==v);
        if(v==MpcFallback::None) ++valid_count;
    }
    CHECK(combos>20000 && valid_count>0 && valid_count<combos);
    // The example from the review: stale indoor measurement is rejected by
    // BOTH, with the real reason, and the MPC proposal is not used.
    auto in=base_input();in.temperature_fresh=false;
    CHECK(plan_validity(in)==MpcFallback::TemperatureStale);
    const auto o=arbitrate(in);
    CHECK(o.fallback==MpcFallback::TemperatureStale && o.source==ProposalSource::PriceControl);
    in=base_input();in.indoor_c=NAN;
    CHECK(plan_validity(in)==MpcFallback::TemperatureStale);
    // Not calibrated -> the calibration reason, never "valid".
    in=base_input();in.validated_slots=0;in.calibration=CalibrationState::Degraded;
    CHECK(plan_validity(in)==MpcFallback::ModelDegraded);
}

void test_user_comfort_limits_are_hard() {
    ComfortBand b{};
    // Review example: target 13, owner min 12.0 / max 13.5.
    CHECK(mpc_comfort_band(13.0,b,ComfortLimits{12.0,13.5}));
    CHECK(std::fabs(b.lower_c-12.5)<1e-9);        // MPC default is tighter below
    CHECK(std::fabs(b.upper_c-13.5)<1e-9);        // owner max is tighter above 14.0
    CHECK(mpc_comfort_band(13.0,b) && std::fabs(b.upper_c-14.0)<1e-9);
    // Max lower than the default maximum; only min; only max; unset.
    CHECK(mpc_comfort_band(13.0,b,ComfortLimits{0,13.5}) && std::fabs(b.upper_c-13.5)<1e-9);
    CHECK(mpc_comfort_band(13.0,b,ComfortLimits{12.0,0}) && std::fabs(b.lower_c-12.5)<1e-9);
    CHECK(mpc_comfort_band(13.0,b,ComfortLimits{0,0}) && std::fabs(b.upper_c-14.0)<1e-9);
    // Exactly on the thermostat margin (target -/+ 0.5) is allowed.
    CHECK(mpc_comfort_band(13.0,b,ComfortLimits{12.5,13.5}));
    CHECK(std::fabs(b.lower_c-12.5)<1e-9 && std::fabs(b.upper_c-13.5)<1e-9);
    // A wider owner limit never loosens the MPC band (it stays inside it).
    CHECK(mpc_comfort_band(13.0,b,ComfortLimits{8.0,20.0}));
    CHECK(std::fabs(b.lower_c-12.5)<1e-9 && std::fabs(b.upper_c-14.0)<1e-9);
    // Owner minimum higher than the MPC default minimum: target 13.2 gives a
    // default floor of 12.7; the owner's 12.5 is looser, so 12.7 stays.
    CHECK(mpc_comfort_band(13.2,b,ComfortLimits{12.5,0}) && std::fabs(b.lower_c-12.7)<1e-9);
    // Minimum above target - 0.5 contradicts the thermostat deadband: invalid.
    CHECK(!mpc_comfort_band(13.0,b,ComfortLimits{13.0,0}));
    CHECK(!mpc_comfort_band(13.0,b,ComfortLimits{14.0,0}));
    CHECK(!mpc_comfort_band(13.0,b,ComfortLimits{0,13.0}));   // max at/below target
    CHECK(!mpc_comfort_band(13.0,b,ComfortLimits{0,12.0}));
    // Malformed / contradictory limits.
    CHECK(!mpc_comfort_band(13.0,b,ComfortLimits{14.0,12.0}));   // min > max
    CHECK(!mpc_comfort_band(13.0,b,ComfortLimits{12.5,13.0}));   // < 1 C apart
    CHECK(!mpc_comfort_band(13.0,b,ComfortLimits{NAN,13.5}));
    CHECK(!mpc_comfort_band(13.0,b,ComfortLimits{12.0,INFINITY}));
    CHECK(!mpc_comfort_band(13.0,b,ComfortLimits{-1.0,13.5}));
    CHECK(!mpc_comfort_band(13.0,b,ComfortLimits{4.0,0}));       // below 5 C
    CHECK(!mpc_comfort_band(13.0,b,ComfortLimits{0,27.0}));      // above 26 C
    CHECK(!mpc_comfort_band(13.0,b,ComfortLimits{12.3,0}));      // off the 0.5 C grid
    CHECK(b.upper_c==0 && b.lower_c==0);                          // out stays cleared
    // Everything held to the same rules the settings validator enforces.
    CHECK(valid_comfort_limits_for_mpc(ComfortLimits{}));
    CHECK(valid_comfort_limits_for_mpc(ComfortLimits{12.0,13.5}));
    CHECK(!valid_comfort_limits_for_mpc(ComfortLimits{12.0,12.5}));

    // The planner: predicted room temperature over the WHOLE horizon stays
    // inside the owner's limits, and invalid limits give a controlled fallback.
    const BuildingIdentifier id=trained();
    auto d=make(now0,192,64);
    for(auto& w:d.weather) w.temperature_c=-3.0;
    // Cheap-then-expensive prices invite pre-heating up to the ceiling.
    for(size_t i=0;i<d.prices.size();++i) d.prices[i].eur_per_kwh=(i%48)<16?0.02:0.30;
    const auto plan_with=[&](const ComfortLimits& lim,std::vector<PlanRow>& rows,PlannerOutput& out) {
        auto hz=join(d,now0,now0-600,now0-600);
        auto pi=planner_input(id,hz,now0);
        pi.target_c=13.0;pi.indoor_c=13.0;pi.limits=lim;
        rows.assign(max_horizon_slots,PlanRow{});
        out=plan_mpc(pi,rows.data());
    };
    std::vector<PlanRow> rows;PlannerOutput out;
    plan_with(ComfortLimits{12.0,13.5},rows,out);
    std::printf("narrow comfort rows=%zu reason=%s\n",out.rows,mpc_fallback_name(out.record.planning_fallback));
    CHECK(out.record.has_plan && out.rows>=8);
    CHECK(std::fabs(out.record.band.upper_c-13.5)<1e-9 && out.record.limits==(ComfortLimits{12.0,13.5}));
    double lo=1e9,hi=-1e9;
    for(size_t i=0;i<out.rows;++i) {lo=std::min(lo,rows[i].indoor_c);hi=std::max(hi,rows[i].indoor_c);}
    CHECK(hi<=13.5+1e-6);                         // owner's maximum, whole horizon
    CHECK(lo>=12.5-1e-6);                         // and never below the floor
    std::vector<PlanRow> rows_default;PlannerOutput out_default;
    plan_with(ComfortLimits{},rows_default,out_default);
    CHECK(out_default.record.has_plan && std::fabs(out_default.record.band.upper_c-14.0)<1e-9);
    plan_with(ComfortLimits{14.0,12.0},rows,out);
    CHECK(!out.record.has_plan && out.record.planning_fallback==MpcFallback::ComfortLimitsInvalid);
    plan_with(ComfortLimits{13.0,0},rows,out);
    CHECK(!out.record.has_plan && out.record.planning_fallback==MpcFallback::ComfortLimitsInvalid);
    {   // A target outside the HEAT 16 C model keeps its own reason.
        auto hz=join(d,now0,now0-600,now0-600);
        auto pi=planner_input(id,hz,now0);pi.target_c=21.0;pi.limits=ComfortLimits{20.0,22.0};
        CHECK(plan_mpc(pi,nullptr).record.planning_fallback==MpcFallback::TargetOutsideModel); }

    // The arbiter: limits changed mid-plan revoke it; invalid limits fall back
    // to the price controller (then the thermostat); the owner's edge is exact.
    const auto armed=[&]() {
        auto in=base_input();
        in.plan.target_c=13.0;in.bootstrap.requested_room_c=13.0;
        in.limits=ComfortLimits{12.0,13.5};
        in.plan.limits=in.limits;
        mpc_comfort_band(13.0,in.plan.band,in.limits);
        in.indoor_c=13.0;
        return in;
    };
    {   auto in=armed();
        CHECK(plan_validity(in)==MpcFallback::None);
        in.limits=ComfortLimits{12.0,14.0};          // owner relaxed the max
        CHECK(plan_validity(in)==MpcFallback::PlanInputsChanged);
        in.limits=ComfortLimits{12.5,13.5};          // owner tightened the min
        CHECK(plan_validity(in)==MpcFallback::PlanInputsChanged);
        in.limits=ComfortLimits{};                   // owner cleared them
        CHECK(plan_validity(in)==MpcFallback::PlanInputsChanged); }
    {   auto in=armed();in.limits=ComfortLimits{13.0,13.5};   // contradictory now
        const auto o=arbitrate(in);
        CHECK(o.fallback==MpcFallback::ComfortLimitsInvalid);
        CHECK(o.source==ProposalSource::PriceControl);
        CHECK(o.proposal.action==in.bootstrap.action);       // existing controller's decision
        in.bootstrap.price_data_valid=false;                  // prices gone: thermostat
        CHECK(arbitrate(in).source==ProposalSource::Thermostat); }
    {   auto in=armed();in.indoor_c=13.5;                // exactly at the owner's max
        CHECK(plan_validity(in)==MpcFallback::AboveComfortCeiling);   // heat is refused
        in.indoor_c=13.49;
        CHECK(plan_validity(in)==MpcFallback::None);
        in.plan=good_plan(false);in.plan.target_c=13.0;in.plan.limits=in.limits;
        mpc_comfort_band(13.0,in.plan.band,in.limits);
        in.indoor_c=12.5;                                  // exactly at the floor, OFF planned
        CHECK(plan_validity(in)==MpcFallback::BelowComfortFloor);
        in.indoor_c=12.51;
        CHECK(plan_validity(in)==MpcFallback::None); }
}
} // namespace

int main() {
    test_plan_survives_only_its_own_single_transition();
    test_dashboard_validity_equals_controller_decision();
    test_user_comfort_limits_are_hard();
    test_horizon_full_and_partial();
    test_horizon_in_place_reuse();
    test_horizon_stale_and_clock();
    test_horizon_negative_and_dst();
    test_defrost_overrides_price_and_mpc_and_revokes_old_plan();
    test_native_thermostat_fallback();
    test_arbiter_order_and_fallbacks();
    test_forecast_revision_revokes_only_changed_or_expired_inputs();
    test_arbiter_feeds_existing_policy();
    test_planner();
    test_terminal_stock_value_is_bounded_and_not_billed();
    test_short_horizon_economic_reference();
    test_short_fixed_search_recovers_pruned_trajectory();
    test_equal_price_tie_keeps_existing_off_request();
    test_timed_first_quarter_reference();
    test_timed_midea_dispatch_phases_and_receipt();
    test_price_baseline_requires_matching_heat_stock_and_comfort();
    test_remaining_dwell_on_nonquarter_boundary();
    test_forced_off_recovery();
    test_stable_off_coast();
    test_afterheat_is_consistent();
    if(failures) {std::printf("%d MPC control check(s) failed\n",failures);return 1;}
    std::puts("cottage_mpc_control_tests: all passed");
    return 0;
}
