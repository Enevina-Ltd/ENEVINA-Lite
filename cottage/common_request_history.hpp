#pragma once

#include <array>
#include <cstdlib>
#include "cottage/learning_observation.hpp"

namespace enevina::cottage {

// The selected adapter supplies completed read receipts. Store request
// transitions in a bounded journal, independently of command/plan validity.
class CommonRequestHistory {
public:
    void observe(const PumpRoomState& sample) {
        if(sample.write_in_progress || sample.source==PumpStateSource::None)return;
        if(!eligible(sample)) {clear();return;}
        const uint64_t stamp=sample.request_observed_ms;
        if(stamp<last_.request_observed_ms)return;
        if(!same_identity(last_,sample)) {restart(sample);return;}

        const uint32_t writes=sample.write_generation-last_.write_generation;
        const bool readback=writes==1 && sample.confirmed_write_generation==sample.write_generation;
        const bool write_known=writes==0 || readback;
        const bool changed=!same_request(last_,sample);
        const uint32_t delta=generation(sample)-generation(last_);
        // Each visible change needs the adjacent adapter generation. An
        // unseen switch, reconnect, failed write or clock step breaks the bracket.
        if(!write_known || delta>1 || (changed && delta!=1) ||
           (!changed && delta && !off_target_changed(last_,sample))) {
            if(stamp==last_.request_observed_ms)clear();
            else restart(sample);
            return;
        }
        if(stamp==last_.request_observed_ms)return;
        const auto elapsed=stamp-last_.request_observed_ms;
        const auto seconds=sample.evidence.received_utc-last_.evidence.received_utc;
        if(elapsed>90000 || seconds<0 || seconds>90 ||
           std::abs(seconds*1000-static_cast<int64_t>(elapsed))>2000) {
            restart(sample);
            return;
        }
        if(changed) {
            if(events_seen_>=events_.size())
                earliest_ms_=events_[events_seen_%events_.size()].after_ms;
            events_[events_seen_%events_.size()]={last_.request_observed_ms,stamp,sample.mode,sample.setpoint_c};
            ++events_seen_;
        }
        last_=sample;
    }

    ObservedLearningRequest interval(const PumpRoomState& begin,const PumpRoomState& end) const {
        if(!eligible(begin) || !eligible(end) || begin.write_in_progress || end.write_in_progress ||
           !same_identity(begin,end) || !same_identity(end,last_) ||
           end.request_observed_ms!=last_.request_observed_ms ||
           end.write_generation!=last_.write_generation ||
           begin.request_observed_ms<earliest_ms_ ||
           !learning_interval_span(begin.evidence.received_utc,end.evidence.received_utc,
                                   begin.request_observed_ms,end.request_observed_ms))return {};

        const auto start=begin.request_observed_ms;
        const double span=double(end.request_observed_ms-start);
        auto mode=begin.mode;
        double target=begin.setpoint_c;
        double weighted_target=0,heat_ms=0,previous=0,uncertainty=0;
        struct HeatSegment {double duration=0,target=0;};
        std::array<HeatSegment,13> segments{};
        size_t segment_count=0;
        ObservedLearningRequest result{};
        result.initial_heat=mode==PumpRoomMode::Heat;
        const auto record_heat=[&](double duration) {
            if(mode!=PumpRoomMode::Heat)return;
            segments[segment_count++]={duration,target};
            weighted_target+=duration*target;
            heat_ms+=duration;
            result.maximum_heat_target_c=std::max(result.maximum_heat_target_c,target);
        };
        for(unsigned i=events_seen_-std::min<unsigned>(events_seen_,events_.size());i<events_seen_;++i) {
            const auto& event=events_[i%events_.size()];
            if(event.after_ms<=start)continue;
            if(event.before_ms<start || event.after_ms>end.request_observed_ms)return {};
            const double width=double(event.after_ms-event.before_ms);
            const double at=double(event.before_ms-start)+width/2;
            if(at<=previous || at>=span)return {};
            record_heat(at-previous);
            if(mode==PumpRoomMode::Heat && event.mode==PumpRoomMode::Off)++result.stops;
            if(mode==PumpRoomMode::Off && event.mode==PumpRoomMode::Heat)++result.starts;
            uncertainty+=width/2+1000;
            previous=at;mode=event.mode;target=event.target;
        }
        if(mode!=end.mode ||
           (mode==PumpRoomMode::Heat && std::fabs(target-end.setpoint_c)>0.001))return {};
        record_heat(span-previous);
        const unsigned switches=result.starts+result.stops;
        if(switches==1) {
            result.before_fraction=result.initial_heat?heat_ms/span:1-heat_ms/span;
            result.starts=result.stops=0; // Legacy single-transition representation.
        } else if(switches>1)result.heat_fraction=heat_ms/span;
        result.heat_target_c=heat_ms>0?weighted_target/heat_ms:0;
        // The existing one-target model uses a duration-weighted setpoint.
        // Bound its demand error against the observed target segments. The
        // difference of these piecewise-linear curves peaks at a breakpoint.
        const auto demand=[](double t,double room) {return std::clamp(t-room,0.0,1.0);};
        const auto error=[&](double room) {
            double observed=0;
            for(size_t i=0;i<segment_count;++i)
                observed+=segments[i].duration*demand(segments[i].target,room);
            return std::fabs(observed-heat_ms*demand(result.heat_target_c,room));
        };
        double demand_uncertainty=0;
        if(segment_count>1) {
            demand_uncertainty=std::max(error(result.heat_target_c),error(result.heat_target_c-1));
            for(size_t i=0;i<segment_count;++i)
                demand_uncertainty=std::max({demand_uncertainty,error(segments[i].target),
                                            error(segments[i].target-1)});
        }
        result.timing_uncertainty_fraction=(uncertainty+demand_uncertainty)/span;
        result.valid=result.timing_uncertainty_fraction<=1;
        return result;
    }

private:
    struct Event {
        uint64_t before_ms=0,after_ms=0;
        PumpRoomMode mode=PumpRoomMode::Unknown;
        double target=0;
    };
    static bool eligible(const PumpRoomState& s) {
        return (s.source==PumpStateSource::DirectLan || s.source==PumpStateSource::VerifiedBus) &&
            s.evidence.received_utc>0 && s.request_observed_ms>0 && !s.command_unconfirmed &&
            !s.defrosting.value_or(false) &&
            (s.mode==PumpRoomMode::Off ||
             (s.mode==PumpRoomMode::Heat && std::isfinite(s.setpoint_c) &&
              s.setpoint_c>=5 && s.setpoint_c<=35));
    }
    static bool same_identity(const PumpRoomState& a,const PumpRoomState& b) {
        return a.source==b.source && a.protocol==b.protocol &&
            a.link_generation==b.link_generation && a.endpoint_generation==b.endpoint_generation &&
            a.configuration_generation==b.configuration_generation &&
            a.request_continuity_generation==b.request_continuity_generation &&
            a.learning_request_valid==b.learning_request_valid;
    }
    static uint32_t generation(const PumpRoomState& s) {
        return s.learning_request_valid?s.learning_request_generation:s.request_generation;
    }
    static bool same_request(const PumpRoomState& a,const PumpRoomState& b) {
        return a.mode==b.mode &&
            (a.mode!=PumpRoomMode::Heat || std::fabs(a.setpoint_c-b.setpoint_c)<=0.001);
    }
    static bool off_target_changed(const PumpRoomState& a,const PumpRoomState& b) {
        return a.mode==PumpRoomMode::Off && b.mode==PumpRoomMode::Off &&
            std::isfinite(a.setpoint_c) && std::isfinite(b.setpoint_c) &&
            std::fabs(a.setpoint_c-b.setpoint_c)>0.001;
    }
    void restart(const PumpRoomState& sample) {
        last_=sample;earliest_ms_=sample.request_observed_ms;events_seen_=0;
    }
    void clear() {restart({});}

    PumpRoomState last_{};
    uint64_t earliest_ms_=0;
    unsigned events_seen_=0;
    std::array<Event,12> events_{};
};

} // namespace enevina::cottage
