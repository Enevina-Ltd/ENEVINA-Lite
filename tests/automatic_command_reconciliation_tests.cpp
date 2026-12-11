#include "cottage/automatic_command_reconciliation.hpp"
#include "cottage/mitsubishi_control_policy.hpp"
#include <cassert>
#include <iostream>
using namespace enevina;
using namespace enevina::cottage;
int main(){
    AutomaticCommandReconciliation pending{};
    assert(!pending.observe(1,false,PumpRoomMode::Unknown));
    assert(!pending.awaiting(1));
    pending.unresolved(1,PumpRoomMode::Heat,true,23);
    assert(pending.awaiting(1));
    // The Codex regression: old setpoint remains readable after a SET timeout.
    for(int i=0;i<100;++i)assert(!pending.observe(1,true,PumpRoomMode::Heat,21));
    assert(!pending.observe(1,false,PumpRoomMode::Heat,23));
    assert(!pending.observe(1,true,PumpRoomMode::Unknown,23));
    assert(!pending.observe(1,true,PumpRoomMode::Other,23));
    assert(!pending.observe(1,true,PumpRoomMode::Off,23));
    assert(!pending.observe(1,true,PumpRoomMode::Heat,NAN));
    assert(pending.observe(1,true,PumpRoomMode::Heat,23));
    assert(!pending.awaiting(1));
    assert(!pending.observe(1,false,PumpRoomMode::Unknown));
    assert(!pending.awaiting(1));
    pending.unresolved(2,PumpRoomMode::Off,false);
    assert(!pending.observe(2,true,PumpRoomMode::Heat,23));
    assert(pending.observe(2,true,PumpRoomMode::Off,NAN));
    pending.unresolved(3,PumpRoomMode::Off,true,22);
    assert(!pending.observe(3,true,PumpRoomMode::Off,21));
    assert(pending.observe(3,true,PumpRoomMode::Off,22)); // separate CN105 start
    pending.unresolved(4,PumpRoomMode::Heat,true,24);
    assert(!pending.observe(5,false,PumpRoomMode::Unknown)); // not a matching poll
    assert(pending.awaiting(4)); // new authorization may dispatch without clearing old receipt
    assert(!pending.awaiting(5));
    pending.unresolved(5,PumpRoomMode::Heat,true,25);
    assert(!pending.observe(5,true,PumpRoomMode::Heat,24));
    assert(pending.observe(5,true,PumpRoomMode::Heat,25));
    pending.unresolved(6,PumpRoomMode::Unknown,false);
    assert(!pending.observe(6,true,PumpRoomMode::Unknown));
    pending.clear();
    assert(!pending.observe(6,false,PumpRoomMode::Unknown));
    assert(!pending.awaiting(6));
    assert(std::string(control_gate_name(ControlBlock::AwaitingReadback))=="AWAITING_READBACK");
    // Cached matches are never observations; just checking the gate must
    // not consume pending state. A later independent poll resolves it.
    pending.unresolved(7,PumpRoomMode::Heat,true,20);
    for(int i=0;i<100;++i)assert(pending.awaiting(7));
    assert(!pending.observe(8,true,PumpRoomMode::Heat,20));
    assert(pending.awaiting(7));
    assert(pending.observe(7,true,PumpRoomMode::Heat,20));
    assert(!pending.observe(7,true,PumpRoomMode::Heat,20));
    // Field regression: a HEAT POST timed out, but subsequent live CN105
    // GETs continued to report OFF at the existing 16 C setpoint.
    pending.unresolved(8,PumpRoomMode::Heat,true,16,1000);
    assert(!pending.observe_cn105(8,true,PumpRoomMode::Off,16,90999));
    assert(!pending.observe_cn105(8,false,PumpRoomMode::Off,16,91000));
    assert(!pending.observe_cn105(9,true,PumpRoomMode::Off,16,91000));
    assert(!pending.observe_cn105(8,true,PumpRoomMode::Other,16,91000));
    assert(!pending.observe_cn105(8,true,PumpRoomMode::Unknown,16,91000));
    assert(!pending.observe_cn105(8,true,PumpRoomMode::Off,NAN,91000));
    assert(!pending.observe_cn105(8,true,PumpRoomMode::Off,16,999));
    assert(pending.awaiting(8));
    assert(pending.observe_cn105(8,true,PumpRoomMode::Off,16,91000));
    assert(!pending.awaiting(8));
    // Reconcile does not replay the old request. Recompute from current
    // proposal, preserve owner authorization and the existing mode dwell.
    ControlSnapshot s{};
    s.armed=s.heating_mode=s.temperature_fresh=s.market_fresh=
        s.cn105_link_fresh=s.bridge_get_ok=true;
    s.current_setpoint_c=16;
    s.proposal.action=BootstrapAction::HeatSetpoint;
    s.proposal.heat_setpoint_c=16;
    s.proposal.requested_room_c=12;
    s.proposal.low_temperature_cycle=true;
    s.ms_since_mode_change=cn105_low_temperature_dwell_minutes*60000u-1;
    assert(choose_mitsubishi_control(s).gate==ControlBlock::ModeDwell);
    ++s.ms_since_mode_change;
    assert(choose_mitsubishi_control(s).step==ControlStep::SetHeat);
    s.armed=false;
    assert(choose_mitsubishi_control(s).gate==ControlBlock::Disabled);
    s.armed=true;s.proposal.action=BootstrapAction::Hold;
    assert(choose_mitsubishi_control(s).step==ControlStep::None);
    // A repeat dispatch gets its own full observation window; a matching
    // fresh observation still resolves immediately.
    pending.unresolved(8,PumpRoomMode::Heat,true,16,100000);
    assert(!pending.observe_cn105(8,true,PumpRoomMode::Off,16,100001));
    assert(pending.observe_cn105(8,true,PumpRoomMode::Heat,16,100002));
    // Other adapters retain their original semantics and cannot use the
    // opt-in recovery without a recorded monotonic dispatch.
    pending.unresolved(10,PumpRoomMode::Heat,true,16);
    assert(!pending.observe_cn105(10,true,PumpRoomMode::Off,16,1000000));
    assert(!pending.observe(10,true,PumpRoomMode::Off,16));
    assert(pending.awaiting(10));
    // CN105 setpoint mismatch and failed OFF also resolve only from a new
    // known mode after expiry; no matching acknowledgement is synthesized.
    pending.unresolved(11,PumpRoomMode::Heat,true,20,1000);
    assert(pending.observe_cn105(11,true,PumpRoomMode::Heat,16,91000));
    pending.unresolved(12,PumpRoomMode::Off,false,0,1000);
    assert(pending.observe_cn105(12,true,PumpRoomMode::Heat,16,91000));
    std::cout<<"PASS uncertain automatic dispatch and expired CN105 recovery with fresh readback and normal control dwell\n";
}
