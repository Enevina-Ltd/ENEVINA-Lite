#pragma once
// One receding-horizon planning step, shared by the firmware optimizer task
// and the host closed-loop comparison so both run identical code:
//   identified model + comfort band + verified forecast horizon + current
//   measured state  ->  cottage::optimize()  ->  MpcPlanRecord (+ rows).
// No I/O, no device commands. Only the first decision of the plan is ever
// used, and only inside its own slot (see mpc_arbiter.hpp).
#include "cottage/building_identification.hpp"
#include "cottage/forecast_bridge.hpp"
#include "cottage/mpc.hpp"
#include "cottage/mpc_arbiter.hpp"
#include "pump/pump_adapter.hpp"
#include <cstddef>
#include <cstdint>

namespace enevina::cottage {

constexpr size_t mpc_min_horizon_slots=4; // bridge needs at least one hour; planner checks dwell/validation

struct PlannerInput {
    int64_t now_utc=0;
    const BuildingIdentifier* identifier=nullptr;
    bool meter_pump_only=false;      // CURRENT owner confirmation
    bool meter_incremental=false;    // CURRENT qualified shared-meter OFF baseline
    bool require_pump_energy_model=false; // use price control until pump-only kWh are qualified
    double currency_scale=1.0;
    bool heating_allowed=false;      // user mode permits heat
    bool low_temperature_cycle=false; // scoped below-minimum CN105 maintenance
    bool maintenance_storage=false;
    bool target_valid=false;
    double target_c=0;
    ComfortLimits limits{};          // owner's hard comfort limits (0 = unset)
    OptimizationProfile profile=OptimizationProfile::Balanced;
    double price_advantage_fraction=0.10;
    bool temperature_fresh=false;
    double indoor_c=0;
    bool pump_state_known=false;
    bool pump_heat=false;
    bool pump_defrost_hold=false;
    uint32_t defrost_reports=0;
    double pump_setpoint_c=0;
    PumpHeatingLimits pump_limits{};
    unsigned minutes_in_mode=0;      // conservative (0 when unknown)
    // Mutable: the identified constant gain is written into its periods in
    // place (no 6-KiB copy on the 16-KiB optimizer task stack).
    HorizonResult* horizon=nullptr;
    size_t min_slots=0; // optional additional caller minimum; physical dwell sets the minimum
    uint32_t mode_generation=0, config_generation=0, settings_generation=0;
    PlanForecastIdentity forecast{};
    MpcRunControls controls{};
    size_t memory_budget_bytes=3*1024*1024;
};

struct PlanRow {
    int64_t utc=0;
    bool heat=false;
    double indoor_c=0;       // model prediction at the slot END
    double outdoor_c=0;      // forecast used
    double price=0;          // total price per kWh, site currency
    double energy_kwh=0;     // NaN unless a qualified direct or incremental electric model calibrated it
    double cost=0;           // NaN likewise
    double setpoint_c=0;     // chosen by the model, zero for OFF
    FirstQuarterSwitch within_slot{};
};

struct PlannerOutput {
    MpcPlanRecord record{};
    MpcResult result{};
    Parameters params{};
    bool energy_in_kwh=false;
    bool energy_incremental=false;
    double energy_kwh=0;     // NaN unless energy_in_kwh
    double cost=0;           // NaN unless energy_in_kwh
    double uncertainty_c=0; // largest directional endpoint margin actually applied
    size_t rows=0;
};

// Replay the existing price controller using the same model, known tariff,
// dwell and thermal limits. Prefer it only for comparable terminal heat.
bool price_control_dominates(const PlannerInput& in,const Parameters& p,const State& initial,
                             const Period* periods,size_t available,size_t priced,
                             const MpcResult& mpc,double terminal_min_c);

// Retry an infeasible, physically forced initial OFF quarter only. A
// successful result is explicitly a recovery plan, not a fully robust
// comfort certificate. Later margins and terminal stock remain strict.
MpcResult optimize_forced_off_recovery(const Parameters& p,const State& initial,
    Period* periods,size_t count,size_t memory_budget_bytes,
    const MpcRunControls& controls,double& robust_deficit_c);

// A certified already-OFF trajectory is a valid economic candidate even
// when the general switching envelope has no feasible path. Only stable
// OFF, qualified local evidence, positive/zero marginal prices and a zero
// incremental OFF model can use this route. Never authorizes a transition.
// On success replaces the period margins with the actual OFF-only bounds.
MpcResult optimize_stable_off_coast(const Parameters& p,const State& initial,
    Period* periods,size_t count,const CalibrationReport& calibration,
    int64_t now,double target_c);

// `rows` may be null; otherwise it must hold max_horizon_slots entries.
PlannerOutput plan_mpc(const PlannerInput& in, PlanRow* rows);
// Caller owns the scratch and result for the entire call. Firmware keeps
// them in PSRAM, while the host convenience wrapper uses ordinary locals.
void plan_mpc_into(const PlannerInput& in,PlanRow* rows,
                   CalibrationReport& calibration,PlannerOutput& out);
} // namespace enevina::cottage
