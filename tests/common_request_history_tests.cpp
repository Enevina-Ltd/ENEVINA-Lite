#include "cottage/building_identification.hpp"
#include "cottage/common_request_history.hpp"
#include <cassert>
#include <iostream>

using namespace enevina;
using namespace enevina::cottage;

namespace {
constexpr int64_t epoch=1800000000;
PumpRoomState sample(PumpRoomProtocol protocol, PumpStateSource source) {
    PumpRoomState result{};
    result.protocol=protocol;
    result.source=source;
    result.mode=PumpRoomMode::Off;
    result.setpoint_c=22;
    result.request_observed_ms=1000;
    result.evidence.received_utc=epoch;
    result.learning_request_valid=protocol==PumpRoomProtocol::MideaV3Ac;
    return result;
}
void move_sample(PumpRoomState& sample, int seconds) {
    sample.request_observed_ms+=seconds*1000;
    sample.evidence.received_utc+=seconds;
}
void change_request(PumpRoomState& sample) {
    ++sample.request_generation;
    if(sample.learning_request_valid)++sample.learning_request_generation;
}
void exercise_audit_schedule(PumpRoomProtocol protocol, PumpStateSource source) {
    CommonRequestHistory journal;
    BuildingIdentifier model(true);
    auto current=sample(protocol,source);
    unsigned accepted=0,transitions=0;
    double room=17;
    journal.observe(current);
    for(unsigned quarter=0;quarter<240;++quarter) {
        const auto begin=current;
        for(unsigned seconds=30;seconds<=900;seconds+=30) {
            move_sample(current,30);
            if(quarter%4==3 && seconds==360) {
                current.mode=begin.mode==PumpRoomMode::Heat?PumpRoomMode::Off:PumpRoomMode::Heat;
                change_request(current);
                if(quarter%8==3) {
                    ++current.write_generation;
                    auto pending=begin;
                    pending.write_generation=current.write_generation;
                    pending.write_in_progress=true;
                    journal.observe(pending);
                    current.confirmed_write_generation=current.write_generation;
                }
            }
            journal.observe(current);
        }
        const auto interval=journal.interval(begin,current);
        assert(interval.valid);
        const bool changed=quarter%4==3;
        const double before=(360.0-15)/900;
        if(changed) {
            assert(std::fabs(interval.before_fraction-before)<1e-8);
            assert(interval.timing_uncertainty_fraction>0);
            ++transitions;
        }
        SlotObservation o{};
        o.slot_utc=begin.evidence.received_utc;
        o.indoor_valid=o.outdoor_valid=o.heat_valid=true;
        o.heat_requested=current.mode==PumpRoomMode::Heat;
        o.request_initial_heat=begin.mode==PumpRoomMode::Heat;
        o.request_initial_stable=true;
        o.setpoint_c=22;
        o.transition_before_fraction=interval.before_fraction;
        o.request_timing_uncertainty_fraction=interval.timing_uncertainty_fraction;
        o.indoor_start_c=room;o.outdoor_c=3;
        const double duty=changed?(o.heat_requested?1-before:before):double(o.heat_requested);
        room=3+(room-3)*0.97+duty*(0.6*std::clamp(22-room,0.0,1.0));
        o.indoor_end_c=room;
        accepted+=model.add(o);
    }
    const auto report=model.report(epoch+240*900);
    assert(transitions==60 && report.starts==30 && report.stops==30 && accepted>=235);
    std::cout<<"protocol="<<int(protocol)<<" accepted="<<accepted
             <<" starts="<<report.starts<<" stops="<<report.stops<<'\n';
}
void exercise_multiple_and_faults() {
    for(int fault=0;fault<=8;++fault) {
        CommonRequestHistory journal;
        auto current=sample(PumpRoomProtocol::MideaV3Ac,PumpStateSource::DirectLan);
        const auto begin=current;
        journal.observe(current);
        for(unsigned seconds=30;seconds<=900;seconds+=30) {
            move_sample(current,30);
            if(seconds==330 && fault==1)continue; // one missing read
            if(seconds==330 && fault==2)++current.request_continuity_generation;
            if(seconds==330 && fault==3)++current.write_generation; // no independent ack
            if(seconds==330 && fault==4)++current.learning_request_generation;
            if(seconds==330 && fault==5)++current.link_generation;
            if(seconds>=300 && seconds<=390 && fault==6)continue;
            if(seconds==330 && fault==7)current.command_unconfirmed=true;
            if(seconds==360)current.command_unconfirmed=false;
            if(seconds==300 || seconds==720) {
                current.mode=seconds==300?PumpRoomMode::Heat:PumpRoomMode::Off;
                change_request(current);
                if(fault==8) {
                    ++current.write_generation;
                    current.confirmed_write_generation=current.write_generation;
                }
            }
            journal.observe(current);
        }
        const auto interval=journal.interval(begin,current);
        assert(interval.valid==(fault==0 || fault==1 || fault==8));
        if(interval.valid) {
            assert(interval.starts==1 && interval.stops==1 && interval.heat_target_c==22);
            assert(std::fabs(interval.heat_fraction-420.0/900)<1e-8);
        }
    }
}
void exercise_setpoint_change() {
    CommonRequestHistory journal;
    auto current=sample(PumpRoomProtocol::MideaV3Ac,PumpStateSource::DirectLan);
    current.mode=PumpRoomMode::Heat;
    const auto begin=current;
    journal.observe(current);
    for(unsigned seconds=30;seconds<=900;seconds+=30) {
        move_sample(current,30);
        if(seconds==450) {
            current.setpoint_c=24;
            change_request(current);
            ++current.write_generation;
            current.confirmed_write_generation=current.write_generation;
        }
        journal.observe(current);
    }
    const auto interval=journal.interval(begin,current);
    assert(interval.valid && interval.starts==0 && interval.stops==0);
    assert(interval.heat_fraction<0 && interval.before_fraction<0);
    assert(std::fabs(interval.heat_target_c-(435.0*22+465.0*24)/900)<1e-8);
    assert(interval.maximum_heat_target_c==24);
    assert(interval.timing_uncertainty_fraction>0.45);
}

}
int main() {
    exercise_audit_schedule(PumpRoomProtocol::MideaV3Ac,PumpStateSource::DirectLan);
    exercise_audit_schedule(PumpRoomProtocol::Cn105Direct,PumpStateSource::VerifiedBus);
    exercise_audit_schedule(PumpRoomProtocol::GreeGcm,PumpStateSource::DirectLan);
    exercise_multiple_and_faults();
    exercise_setpoint_change();
}
