#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include "pump/measurement_quality.hpp"

namespace enevina {
// Unknown is the only safe default: a manufacturer's name or capability
// must be reported from an adapter that has actually verified the model.
enum class HeatPumpType : uint8_t { Unknown, AirToAir, AirToWater, GroundSource };
struct PumpCapabilities {
    bool reports_indoor_temperature=false;
    bool reports_outdoor_temperature=false;
    bool reports_compressor_frequency=false;
    bool reports_defrost=false;
    bool reports_dhw_temperature=false;
    bool heating_setpoint_write_verified=false;
    bool dhw_setpoint_write_verified=false;
    bool off_command_verified=false;
    bool pump_side_freshness_verified=false;
};
// Control limits must be observed or known for this exact adapter. Zero
// limits represent an unavailable capability. A setpoint is on a grid
// starting at zero (both Mitsubishi half-degrees and Midea whole/half degrees).
struct PumpHeatingLimits {
    double minimum_c=0,maximum_c=0,step_c=0;
    bool heating=false,off=false;

    double quantized(double requested) const {
        if(!heating || !std::isfinite(requested) ||
           !std::isfinite(minimum_c) || !std::isfinite(maximum_c) ||
           !std::isfinite(step_c) || step_c<=0 || minimum_c<=0 ||
           maximum_c<minimum_c)return std::numeric_limits<double>::quiet_NaN();
        const double lo=std::ceil(minimum_c/step_c-1e-9)*step_c;
        const double hi=std::floor(maximum_c/step_c+1e-9)*step_c;
        if(lo>hi)return std::numeric_limits<double>::quiet_NaN();
        const double result=std::clamp(std::round(requested/step_c)*step_c,lo,hi);
        return accepts(result)?result:std::numeric_limits<double>::quiet_NaN();
    }
    bool accepts(double c) const {
        return heating && std::isfinite(c) && std::isfinite(step_c) && step_c>0 &&
            c>=minimum_c && c<=maximum_c &&
            std::fabs(c/step_c-std::round(c/step_c))<1e-7;
    }
};

enum class PumpRoomMode : uint8_t { Unknown, Off, Heat, Other };
enum class PumpStateSource : uint8_t { None, Gateway, VerifiedBus, DirectLan };
enum class PumpRoomProtocol : uint8_t { Unknown, Cn105EspHome, MideaV2Ac, MideaV3Ac, GreeEcb, GreeGcm, DaikinLegacy, MhiWfRac, DaikinDsiot, Cn105Direct, DaikinS21, HaierHon, HaierSmartAir2, PanasonicCnt, PanasonicWlan, EchonetLite };

struct PumpRoomState {
    PumpRoomProtocol protocol=PumpRoomProtocol::Unknown;
    HeatPumpType type=HeatPumpType::Unknown;
    uint32_t endpoint_generation=0,configuration_generation=0,link_generation=0;
    uint32_t request_generation=0;
    unsigned mode_minutes=0,request_minutes=0;
    int64_t automatic_confirmed_utc=0,automatic_queued_utc=0;
    PumpRoomMode mode=PumpRoomMode::Unknown;
    double setpoint_c=std::numeric_limits<double>::quiet_NaN();
    double indoor_c=std::numeric_limits<double>::quiet_NaN();
    double outdoor_c=std::numeric_limits<double>::quiet_NaN();
    PumpHeatingLimits heating{};
    PumpStateSource source=PumpStateSource::None;
    MeasurementEvidence evidence{};
    bool command_unconfirmed=false; // valid LAN/bus state is not a confirmed control transition
    // Independent learning evidence: queued/in-flight writes must not
    // invalidate their own live control preflight or manufacture a quiet slot.
    uint32_t write_generation=0;
    uint32_t request_continuity_generation=0;
    uint32_t confirmed_write_generation=0; // successful independent readback
    bool write_in_progress=false;
    // A directly observed UART sample can be locally fresh before NTP.
    // This is not a trusted UTC timestamp or permission to learn a model.
    bool local_bus_sample=false;
    uint32_t local_capture_ms=0;
    // Only set by an adapter with fresh pump-origin evidence. Missing
    // defrost is not an observation of normal heating.
    std::optional<double> compressor_hz;
    std::optional<bool> defrosting;
    std::optional<bool> fault;
    // Local monotonic receipt of an observed request, used for integration.
    // This does not imply pump-origin timing.
    uint64_t request_observed_ms=0;
    // Optional distinct quiet-interval evidence. A bounded missed LAN read
    // may preserve model-learning continuity after fresh revalidation, but
    // must not preserve the old command/plan generation or control dwell.
    bool learning_request_valid=false;
    uint32_t learning_request_generation=0;
    unsigned learning_request_minutes=0;
};

struct PumpDescriptor {
    const char* manufacturer=nullptr;
    const char* model=nullptr;
    HeatPumpType type=HeatPumpType::Unknown;
    PumpCapabilities capabilities{};
};
struct PumpTelemetry {
    double inlet_c=0;
    double outlet_c=0;
    double outdoor_c=0;
    double dhw_c=0;
    double compressor_hz=0;
    bool defrosting=false;
    int operating_mode=-1;
    // Propagate verified original pump-read evidence, not network receipt time.
    MeasurementEvidence evidence{};
};

// One-pump, manufacturer-independent telemetry and capability interface.
// Command-path development remains in scope; actual writes require the
// separately tested, model-specific command adapter and Supervisor approval.
// Merely reporting a capability must never authorize physical commands.
class PumpAdapter {
public:
    virtual ~PumpAdapter() = default;
    // Introspection is read-only. Reporting a capability does not authorize
    // writes; a separately validated Supervisor gate remains mandatory.
    virtual PumpDescriptor descriptor() const noexcept { return {}; }
    virtual bool poll(PumpTelemetry& output) = 0;
};
}
