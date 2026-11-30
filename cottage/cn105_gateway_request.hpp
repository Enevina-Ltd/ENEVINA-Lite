#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include "pump/pump_adapter.hpp"
#include "cottage/mitsubishi_control_policy.hpp"

namespace enevina::cottage {
// The standard ESPHome climate GET reports a REQUESTED operating state,
// not a proven new UART sample or compressor operating state. This tracker
// models the control input of the gateway; physical response is learned
// independently from measured room temperature (and optional pump meter).
// Neither an SSE receipt nor a gateway GET manufactures bus provenance.
// Deltas from the start of one learning interval, plus the actual local
// command dispatch and standard gateway GET acknowledgement. No UART proof.
struct CN105SlotCommands {
    uint32_t sent=0,confirmed=0,failed=0;
    ControlStep step=ControlStep::None;
    int64_t sent_utc=0,ack_utc=0;
    double target_c=0;
    uint64_t sent_ms=0;
};
struct CN105LearningRequest {
    bool valid=false;
    double before_fraction=-1.0; // unchanged request if -1, otherwise one switch
    // Multi-transition input only. These are estimated gateway-request
    // durations, never measured compressor runtimes.
    double heat_fraction=-1.0;
    double heat_target_c=0;
    bool initial_heat=false;
    uint8_t starts=0,stops=0;
    double timing_uncertainty_fraction=0; // sum of half-bracket widths / span
};
// Only recognized ESPHome climate modes. An unknown/missing response is
// neither OFF nor evidence of another powered mode.
inline PumpRoomMode cn105_gateway_mode(const char* mode) {
    if(!mode)return PumpRoomMode::Unknown;
    if(!std::strcmp(mode,"HEAT"))return PumpRoomMode::Heat;
    if(!std::strcmp(mode,"OFF"))return PumpRoomMode::Off;
    for(const char* other: {"COOL","DRY","AUTO","HEAT_COOL","FAN_ONLY"})
        if(!std::strcmp(mode,other))return PumpRoomMode::Other;
    return PumpRoomMode::Unknown;
}
class CN105GatewayRequestHistory {
public:
    static constexpr uint64_t max_gap_ms=180000;
    void invalidate() {
        available_=false;
        transition_valid_=false;
        if(valid_) {valid_=false;++generation_;}
    }
    // A transport-only missed poll is not a new observation, and must
    // immediately make the live state unavailable to control/planning.
    // Preserve the last successful bracket only inside its EXISTING
    // 180-second continuity limit; the next real GET must prove continuity.
    // Malformed replies, uncertain writes and identity changes still invalidate.
    void missed_poll(int64_t utc,uint64_t ms,uint32_t endpoint,uint32_t link) {
        available_=false;
        if(!continuous_at(utc,ms,endpoint,link))invalidate();
    }
    bool note(bool heat,double target,int64_t utc,uint64_t ms,
              uint32_t endpoint,uint32_t link) {
        return note_mode(heat?PumpRoomMode::Heat:PumpRoomMode::Off,target,utc,ms,endpoint,link);
    }
    bool note_mode(PumpRoomMode mode,double target,int64_t utc,uint64_t ms,
                   uint32_t endpoint,uint32_t link) {
        const bool heat=mode==PumpRoomMode::Heat;
        if(utc<=0 || mode==PumpRoomMode::Unknown ||
           (heat?!mitsubishi_heating_limits.accepts(target):
                 (!std::isfinite(target) || (target!=0 && (target<5 || target>35))))) {
            invalidate();return false;
        }
        const bool continuous=continuous_at(utc,ms,endpoint,link);
        const bool mode_changed=!continuous || mode_!=mode;
        const bool request_changed=mode_changed ||
            (heat && std::fabs(target-target_)>0.001);
        if(request_changed) {
            // Keep only a continuously bracketed single mode change; a gap,
            // reset or setpoint-only change cannot manufacture a transition.
            transition_valid_=continuous && mode_!=PumpRoomMode::Other &&
                mode!=PumpRoomMode::Other && mode_!=mode;
            transition_before_utc_=received_utc_;
            transition_after_utc_=utc;
            transition_before_ms_=received_ms_;
            transition_after_ms_=ms;
            transition_generation_=generation_+1;
            // Keep a bounded ledger of ALL changes, including invalid ones.
            // A missing generation or invalid event rejects the entire span.
            auto& e=transitions_[transition_generation_%transitions_.size()];
            e={transition_generation_,transition_valid_,mode_,mode,target_,
               target,received_utc_,utc,received_ms_,ms,0,0,false};
        }
        if(mode_changed)mode_since_ms_=ms;
        if(request_changed) {
            request_since_ms_=ms;
            ++generation_;
        }
        valid_=true;available_=true;mode_=mode;target_=target;received_utc_=utc;received_ms_=ms;
        endpoint_=endpoint;link_=link;
        return true;
    }
    PumpRoomState snapshot(int64_t utc,uint64_t ms,uint32_t endpoint,uint32_t link) const {
        PumpRoomState s{};
        if(!available_ || !continuous_at(utc,ms,endpoint,link))return s;
        s.type=HeatPumpType::AirToAir;
        s.protocol=PumpRoomProtocol::Cn105EspHome;
        s.source=PumpStateSource::Gateway;
        s.mode=mode_;
        s.setpoint_c=target_;
        s.heating=mitsubishi_heating_limits;
        s.request_generation=generation_;
        s.endpoint_generation=endpoint_;
        s.link_generation=link_;
        // Do not extrapolate unobserved time after the last successful GET.
        s.mode_minutes=static_cast<unsigned>(std::min<uint64_t>((received_ms_-mode_since_ms_)/60000,600));
        s.request_minutes=static_cast<unsigned>(std::min<uint64_t>((received_ms_-request_since_ms_)/60000,600));
        s.evidence={received_utc_,0,false};
        s.request_observed_ms=received_ms_;
        return s;
    }
    bool matches_current(const PumpRoomState& end) const {
        return valid_ && available_ && end.source==PumpStateSource::Gateway &&
            end.protocol==PumpRoomProtocol::Cn105EspHome &&
            end.endpoint_generation==endpoint_ && end.link_generation==link_ &&
            end.request_generation==generation_ && end.evidence.received_utc==received_utc_ &&
            end.request_observed_ms==received_ms_ && end.mode==mode_ &&
            std::isfinite(end.setpoint_c) && std::fabs(end.setpoint_c-target_)<=0.001;
    }
    // Approximate the transition time by the midpoint of its observed GET
    // bracket. Multiple changes, a communication gap, changed identity or
    // invalid endpoints are not eligible. Fraction is relative to the actual
    // two boundary observations, not a claim of UART timing.
    bool single_mode_transition(const PumpRoomState& begin,const PumpRoomState& end,
                                double& fraction_before,double* uncertainty=nullptr) const {
        if(!matches_current(end) || !transition_valid_ ||
           begin.source!=PumpStateSource::Gateway || end.source!=PumpStateSource::Gateway ||
           begin.protocol!=PumpRoomProtocol::Cn105EspHome || end.protocol!=PumpRoomProtocol::Cn105EspHome ||
           begin.endpoint_generation!=end.endpoint_generation || end.endpoint_generation!=endpoint_ ||
           begin.link_generation!=end.link_generation || end.link_generation!=link_ ||
           begin.request_generation+1!=end.request_generation ||
           end.request_generation!=transition_generation_ || end.request_generation!=generation_ ||
           begin.mode==end.mode ||
           (begin.mode!=PumpRoomMode::Heat && begin.mode!=PumpRoomMode::Off) ||
           (end.mode!=PumpRoomMode::Heat && end.mode!=PumpRoomMode::Off) ||
           end.mode!=mode_ ||
           end.evidence.received_utc!=received_utc_)return false;
        const int64_t start=begin.evidence.received_utc,finish=end.evidence.received_utc;
        const auto begin_ms=begin.request_observed_ms,end_ms=end.request_observed_ms;
        if(!interval_valid(begin,end) ||
           transition_before_utc_<start || transition_after_utc_>finish ||
           transition_after_utc_<transition_before_utc_ ||
           transition_before_ms_<begin_ms || transition_after_ms_>end_ms ||
           transition_after_ms_<=transition_before_ms_)return false;
        // A local dispatch and its observed transition can be in the first
        // UTC second of the slot. Use the actual monotonic GET bracket so
        // that this is a measured nonzero fraction, not a lost transition.
        const double span=double(end_ms-begin_ms);
        fraction_before=(double(transition_before_ms_-begin_ms)+
            0.5*double(transition_after_ms_-transition_before_ms_))/span;
        if(uncertainty)*uncertainty=(0.5*double(transition_after_ms_-transition_before_ms_)+1000)/span;
        return fraction_before>0 && fraction_before<1;
    }
    // A Lite-originated transition is just as useful as an external one,
    // but only if exactly one mode POST was dispatched and acknowledged,
    // and continuous GET history independently brackets that very change.
    // A request with uncertain outcome or extra setpoint/ mode commands
    // must not be treated as observed heating input.
    bool confirmed_mode_transition(const PumpRoomState& begin,const PumpRoomState& end,
            const CN105SlotCommands& cmd,double& fraction_before,double* uncertainty=nullptr) const {
        if(cmd.sent!=1 || cmd.confirmed!=1 || cmd.failed!=0)return false;
        if(end.mode==PumpRoomMode::Heat) {
            if(cmd.step!=ControlStep::SetHeat || !std::isfinite(cmd.target_c) ||
               std::fabs(cmd.target_c-end.setpoint_c)>0.001)return false;
        } else if(end.mode==PumpRoomMode::Off) {
            if(cmd.step!=ControlStep::SetOff)return false;
        } else return false;
        double observed=0;
        if(!single_mode_transition(begin,end,observed))return false;
        const int64_t start=begin.evidence.received_utc,finish=end.evidence.received_utc;
        if(cmd.sent_utc<start || cmd.sent_utc>transition_after_utc_ ||
           cmd.ack_utc<transition_after_utc_ || cmd.ack_utc>finish ||
           cmd.ack_utc<cmd.sent_utc)return false;
        // A GET of the old request may follow the POST while the bridge is
        // processing it. The actual change cannot be inferred before either
        // that observation or dispatch. Still use an estimated midpoint, not
        // a fabricated physical compressor timestamp.
        const auto begin_ms=begin.request_observed_ms;
        const double span=double(end.request_observed_ms-begin_ms);
        // A real local monotonic dispatch narrows the GET bracket.
        // Old wall-only receipts may confirm a transition, but do not
        // narrow the bracket based on a guessed clock conversion.
        if(cmd.sent_ms && (cmd.sent_ms<begin_ms || cmd.sent_ms>transition_after_ms_))return false;
        const auto lower=std::max(transition_before_ms_,cmd.sent_ms);
        fraction_before=(double(lower-begin_ms)+0.5*double(transition_after_ms_-lower))/span;
        if(uncertainty)*uncertainty=(0.5*double(transition_after_ms_-lower)+1000)/span;
        return fraction_before>0 && fraction_before<1;
    }
    // Called only at the actual successful local command acknowledgement,
    // under the same lock as note_mode(). A failed or uncertain dispatch
    // never becomes timing evidence.
    void note_confirmed_command(ControlStep step,double target,int64_t sent,int64_t ack,
                                uint64_t sent_ms=0) {
        auto& e=transitions_[generation_%transitions_.size()];
        if(e.generation!=generation_ || !e.valid || e.confirmed ||
           (e.to==PumpRoomMode::Heat?(step!=ControlStep::SetHeat ||
               !std::isfinite(target) || std::fabs(target-e.to_target)>0.001):
               step!=ControlStep::SetOff) ||
           sent<=0 || sent>e.after_utc || ack<e.after_utc ||
           ack<sent || ack-e.after_utc>180 || (sent_ms && sent_ms>e.after_ms))return;
        e.sent_utc=sent;e.ack_utc=ack;e.sent_ms=sent_ms;e.confirmed=true;
    }
    CN105LearningRequest multiple_mode_transitions(const PumpRoomState& begin,
            const PumpRoomState& end,const CN105SlotCommands& commands) const {
        if(!matches_current(end) || begin.source!=PumpStateSource::Gateway ||
           begin.protocol!=PumpRoomProtocol::Cn105EspHome ||
           begin.endpoint_generation!=end.endpoint_generation ||
           begin.link_generation!=end.link_generation ||
           (begin.mode!=PumpRoomMode::Off && begin.mode!=PumpRoomMode::Heat))return {};
        const uint32_t count=end.request_generation-begin.request_generation;
        if(count<2 || count>transitions_.size() ||
           commands.failed || commands.sent!=commands.confirmed ||
           commands.sent>count)return {};
        const int64_t start=begin.evidence.received_utc,finish=end.evidence.received_utc;
        const auto begin_ms=begin.request_observed_ms,end_ms=end.request_observed_ms;
        if(!interval_valid(begin,end))return {};
        const double span=double(end_ms-begin_ms);
        CN105LearningRequest out{};
        out.initial_heat=begin.mode==PumpRoomMode::Heat;
        auto mode=begin.mode;
        double previous=0,heat_seconds=0,uncertainty=0,target=0;
        uint32_t confirmed=0;
        const auto accept_target=[&](double v) {
            if(!mitsubishi_heating_limits.accepts(v))return false;
            if(target>0 && std::fabs(v-target)>0.001)return false;
            target=v;return true;
        };
        if(out.initial_heat && !accept_target(begin.setpoint_c))return {};
        for(uint32_t i=1;i<=count;++i) {
            const uint32_t g=begin.request_generation+i;
            const auto& e=transitions_[g%transitions_.size()];
            if(e.generation!=g || !e.valid || e.from!=mode ||
               (e.to!=PumpRoomMode::Heat && e.to!=PumpRoomMode::Off) ||
               e.to==mode || e.before_utc<start || e.after_utc>finish ||
               e.after_utc<e.before_utc || e.before_ms<begin_ms ||
               e.after_ms>end_ms || e.after_ms<=e.before_ms)return {};
            if(mode==PumpRoomMode::Heat && !accept_target(e.from_target))return {};
            if(e.to==PumpRoomMode::Heat && !accept_target(e.to_target))return {};
            auto lower=e.before_ms;
            if(e.confirmed) {
                if(e.sent_utc<start || e.ack_utc>finish)return {};
                if(e.sent_ms && (e.sent_ms<begin_ms || e.sent_ms>e.after_ms))return {};
                lower=std::max(lower,e.sent_ms);++confirmed;
            }
            const double at=double(lower-begin_ms)+0.5*double(e.after_ms-lower);
            if(at<=previous || at>=span)return {};
            if(mode==PumpRoomMode::Heat){heat_seconds+=at-previous;++out.stops;}
            else ++out.starts;
            uncertainty+=0.5*double(e.after_ms-lower)+1000;
            previous=at;mode=e.to;
        }
        // Every locally dispatched mode command must be paired with its
        // actual ack and independent bracket. External changes may coexist
        // but are never substituted for an unacknowledged local command.
        if(confirmed!=commands.sent || mode!=end.mode)return {};
        if(mode==PumpRoomMode::Heat) {
            if(!accept_target(end.setpoint_c))return {};
            heat_seconds+=span-previous;
        }
        out.heat_fraction=heat_seconds/span;
        out.heat_target_c=target;
        out.timing_uncertainty_fraction=uncertainty/span;
        out.valid=out.heat_fraction>0 && out.heat_fraction<1;
        return out;
    }
    static bool interval_valid(const PumpRoomState& begin,const PumpRoomState& end) {
        const auto a=begin.evidence.received_utc,b=end.evidence.received_utc;
        if(a<=0 || b-a<840 || b-a>960 ||
           end.request_observed_ms<=begin.request_observed_ms)return false;
        const auto elapsed=end.request_observed_ms-begin.request_observed_ms;
        if(elapsed<840000 || elapsed>960000)return false;
        const auto difference=(b-a)*1000-static_cast<int64_t>(elapsed);
        return difference>=-5000 && difference<=5000;
    }
private:
    bool continuous_at(int64_t utc,uint64_t ms,uint32_t endpoint,uint32_t link) const {
        return valid_ && endpoint==endpoint_ && link==link_ &&
            utc>=received_utc_ && utc-received_utc_<=180 &&
            ms>=received_ms_ && ms-received_ms_<=max_gap_ms;
    }
    struct Transition {
        uint32_t generation=0;
        bool valid=false;
        PumpRoomMode from=PumpRoomMode::Unknown,to=PumpRoomMode::Unknown;
        double from_target=0,to_target=0;
        int64_t before_utc=0,after_utc=0;
        uint64_t before_ms=0,after_ms=0;
        int64_t sent_utc=0,ack_utc=0;
        bool confirmed=false;
        uint64_t sent_ms=0;
    };
    std::array<Transition,12> transitions_{};
    bool transition_valid_=false;
    uint32_t transition_generation_=0;
    int64_t transition_before_utc_=0,transition_after_utc_=0;
    uint64_t transition_before_ms_=0,transition_after_ms_=0;
    bool valid_=false,available_=false;
    PumpRoomMode mode_=PumpRoomMode::Unknown;
    double target_=0;
    uint32_t generation_=0,endpoint_=0,link_=0;
    int64_t received_utc_=0;
    uint64_t received_ms_=0,mode_since_ms_=0,request_since_ms_=0;
};

// Require both ends to be observed on the same uninterrupted request.
// The model learns the gateway request, not a claim of compressor uptime.
inline bool same_cn105_gateway_request(const PumpRoomState& begin,const PumpRoomState& end) {
    return begin.source==PumpStateSource::Gateway && end.source==PumpStateSource::Gateway &&
        begin.protocol==PumpRoomProtocol::Cn105EspHome && end.protocol==PumpRoomProtocol::Cn105EspHome &&
        begin.request_generation==end.request_generation &&
        begin.endpoint_generation==end.endpoint_generation &&
        begin.link_generation==end.link_generation &&
        begin.mode==end.mode &&
        (end.mode==PumpRoomMode::Off ||
         (end.mode==PumpRoomMode::Heat && std::fabs(begin.setpoint_c-end.setpoint_c)<=0.001));
}
// Single shared eligibility rule for host tests and production runtime.
inline CN105LearningRequest cn105_learning_request(const CN105GatewayRequestHistory& history,
        const PumpRoomState& begin,const PumpRoomState& end,const CN105SlotCommands& commands) {
    if(begin.command_unconfirmed || end.command_unconfirmed ||
       begin.evidence.received_utc<=0 || !history.matches_current(end))return {};
    if(!history.interval_valid(begin,end))return {};
    const bool quiet=commands.sent==0 && commands.confirmed==0 && commands.failed==0;
    if(quiet && end.request_minutes>=14 && same_cn105_gateway_request(begin,end))return {true,-1.0};
    if(end.request_generation-begin.request_generation>1)
        return history.multiple_mode_transitions(begin,end,commands);
    double fraction=0,uncertainty=0;
    const bool transition=quiet?history.single_mode_transition(begin,end,fraction,&uncertainty):
        history.confirmed_mode_transition(begin,end,commands,fraction,&uncertainty);
    CN105LearningRequest out{};
    if(transition) {
        out.valid=true;out.before_fraction=fraction;
        out.timing_uncertainty_fraction=uncertainty;
    }
    return out;
}
} // namespace enevina::cottage
