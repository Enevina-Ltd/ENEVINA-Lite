#include "cottage/pump_enrollment.hpp"
#include "cottage/cn105_gateway_request.hpp"
#include "pump/daikin_dsiot.hpp"
#include "pump/daikin_legacy.hpp"
#include "pump/echonet_lan.hpp"
#include "pump/gree_lan_protocol.hpp"
#include "pump/midea_ac_protocol.hpp"
#include "pump/wf_rac.hpp"

#include <cassert>
#include <limits>
#include <optional>

using namespace enevina;
using namespace enevina::cottage;

namespace {
enum class Driver { Midea, Gree, Daikin, Dsiot, WfRac, Echonet, Bridge };

struct Unit {
    Driver driver;
    const char* adapter;
    const char* identity;
    double indoor;
    bool direct;
};

constexpr double missing=std::numeric_limits<double>::quiet_NaN();
constexpr int64_t now=1800000000;
constexpr Unit units[]{
    {Driver::Midea,"midea_lan","123456",27.5,true},
    {Driver::Gree,"gree_ewpe_lan","012345abcdef",22,true},
    {Driver::Daikin,"daikin_local_api","0a1b2c3d4e5f",21.2,true},
    {Driver::Dsiot,"daikin_dsiot","38a2c3912427",21,false},
    {Driver::WfRac,"mhi_wf_rac_lan","348e89c5a137",21.2,true},
    {Driver::Echonet,"echonet_lite_lan","fe0102030405060708090a0b0c0d0e0f10/1",19,true},
    {Driver::Bridge,"mitsubishi_cn105_esphome","02:00:00:00:00:01",missing,false}
};
constexpr const char* bridge_url="http://10.0.0.16/events";

std::vector<uint8_t> hex(const char* text) {
    std::vector<uint8_t> out(std::strlen(text)/2);
    assert(midea::decode_hex(text,out.data(),out.size()));
    return out;
}

struct Reply {
    uint64_t identity=0;
    PumpRoomState state{};
    bool heating_commands=false;
};

// Use the live codecs on the public upstream Midea capture and independent
// synthetic responses for the other modules. Frames never address real devices.
Reply read_simulated_pump(const Unit& unit,bool alternate=false) {
    Reply out{};
    std::string identity=unit.identity;
    auto& p=out.state;
    const auto state=[&](PumpRoomProtocol protocol,PumpRoomMode mode,double indoor,double target,double outdoor=missing) {
        p.protocol=protocol;
        p.source=unit.direct?PumpStateSource::DirectLan:PumpStateSource::Gateway;
        p.evidence.received_utc=now;
        p.mode=mode;p.indoor_c=indoor;p.setpoint_c=target;p.outdoor_c=outdoor;
    };
    switch(unit.driver) {
    case Driver::Midea: {
        const auto frame=hex("aa1eac00000000000003c0004b1e7f7f000000000069630000000000000d33");
        midea::State s;
        const uint8_t stamp[8]{};
        midea::Bytes packet,decoded;
        const uint64_t id=alternate?123457:123456;
        identity=std::to_string(id);
        assert(midea::inner_encode(id,frame.data(),frame.size(),stamp,packet));
        assert(midea::inner_decode(packet.data(),packet.size(),decoded));
        assert(midea::ingest_ac_response(decoded.data(),decoded.size(),s)==midea::ResponseKind::BasicState);
        assert(s.has_basic && s.has_indoor);
        state(alternate?PumpRoomProtocol::MideaV3Ac:PumpRoomProtocol::MideaV2Ac,
              PumpRoomMode::Off,s.indoor_c,s.setpoint_c,s.has_outdoor?s.outdoor_c:missing);
        out.heating_commands=true;
        break;
    }
    case Driver::Gree: {
        const auto cipher=alternate?gree::Cipher::Gcm:gree::Cipher::Ecb;
        const auto key=gree::binding_key(cipher);
        const auto data=gree::pack(cipher,key,false,identity,"app",
            R"({"t":"dat","cols":["Pow","Mod","TemUn","SetTem","TemSen","StHt"],"dat":[1,4,0,21,62,0]})");
        const auto s=gree::parse_status(cipher,key,identity,data);
        assert(s && s->indoor_c && s->setpoint_c);
        state(alternate?PumpRoomProtocol::GreeGcm:PumpRoomProtocol::GreeEcb,
              gree::heating_room_mode(*s),*s->indoor_c,*s->setpoint_c);
        out.heating_commands=gree::heating_state_known(*s);
        break;
    }
    case Driver::Daikin: {
        const auto id=daikin::decode_identity("ret=OK,type=aircon,ver=1_14_72,mac="+identity+",model=BRP069B41");
        const auto s=daikin::decode_state("ret=OK,pow=1,mode=4,stemp=21.5,shum=0");
        const auto t=daikin::decode_sensors("ret=OK,htemp=21.2,otemp=-3.0,cmpfreq=45");
        assert(id && s && t && id->mac==identity);
        state(PumpRoomProtocol::DaikinLegacy,daikin::room_mode(*s),*t->indoor_c,*s->target_c,*t->outdoor_c);
        out.heating_commands=daikin::set_request(*s,{true,22.0,true},{16,30,.5,true,true}).has_value();
        break;
    }
    case Driver::Dsiot: {
        const auto s=dsiot::decode_status(R"({"responses":[
            {"rsc":2000,"fr":"/dsiot/edge.adp_i","pc":{"pn":"adp_i","pch":[
              {"pn":"mac","pv":"38A2C3912427"},{"pn":"ver","pv":"3_12_3"},{"pn":"api_ver","pv":"2_2"}]}},
            {"rsc":2000,"fr":"/dsiot/edge/adr_0100.dgc_status","pc":{"pn":"dgc_status","pch":[
              {"pn":"e_1002","pch":[{"pn":"e_A002","pch":[{"pn":"p_01","pv":"01"}]},
                {"pn":"e_3001","pch":[{"pn":"p_01","pv":"0100"},{"pn":"p_03","pv":"2B"}]},
                {"pn":"e_A00B","pch":[{"pn":"p_01","pv":"15"}]}]}]}}
            ]})");
        assert(s && s->indoor_c && s->target_c && s->device.mac==identity);
        state(PumpRoomProtocol::DaikinDsiot,dsiot::heating_mode(*s),*s->indoor_c,*s->target_c);
        break;
    }
    case Driver::WfRac: {
        const auto frame=hex("0000000000ff00000000000000000000000001ffffffffd2ef"
            "830411002d900000000200000000000000000380209000801070009410000066eb");
        const auto id=wf_rac::unit_id("34:8E:89:C5:A1:37");
        const auto s=wf_rac::decode({reinterpret_cast<const char*>(frame.data()),frame.size()});
        assert(id && *id==identity && s && s->indoor_c && s->outdoor_c && s->target_c);
        state(PumpRoomProtocol::MhiWfRac,wf_rac::heating_mode(*s),*s->indoor_c,*s->target_c,*s->outdoor_c);
        out.heating_commands=wf_rac::permits_heat(*s,{false,{},false});
        break;
    }
    case Driver::Echonet: {
        using namespace enevina::echonet;
        const auto q=hex("1081000305ff0101300162058000b000b300bb00be00");
        const auto a=hex("1081000301300105ff017205800130b00143b30115bb0113be01f6");
        const auto request=parse(q.data(),q.size()),answer=parse(a.data(),a.size());
        assert(request && answer);
        const auto s=enevina::echonet::state(*request,*answer);
        assert(s && s->indoor_c && s->setpoint_c && s->outdoor_c);
        const uint8_t code[]{0xfe,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
        const Property property{0x83,code,sizeof(code)};
        assert(decode_identity(&property));
        state(PumpRoomProtocol::EchonetLite,room_mode(*s),*s->indoor_c,*s->setpoint_c,*s->outdoor_c);
        out.heating_commands=true;
        break;
    }
    case Driver::Bridge:
        state(PumpRoomProtocol::Cn105EspHome,cn105_gateway_mode("HEAT"),missing,20);
        out.heating_commands=true;
        break;
    }
    out.identity=pump_unit_identity(identity.data(),identity.size());
    assert(out.heating_commands==(unit.driver!=Driver::Dsiot));
    return out;
}

struct Snapshot {
    SiteSettings site{};
    PumpEnrollment pump{};
    RoomTemperatureConfig room{};
    bool room_configured=false;
};
bool choose(Snapshot& next,const Unit& unit,const Reply& reply,bool& changed) {
    return apply_verified_pump_enrollment(next.site,next.pump,next.room,next.room_configured,
        unit.adapter,reply.identity,&unit.driver,sizeof(unit.driver),false,
        unit.driver==Driver::Bridge?bridge_url:nullptr,changed);
}
void sensor(const Unit& unit,const Reply& reply,RoomTemperatureConfig config) {
    assert(reply.state.protocol!=PumpRoomProtocol::Unknown);
    if(std::isfinite(unit.indoor))assert(std::abs(reply.state.indoor_c-unit.indoor)<1e-6);
    const auto temp=room_temperature_sample(config,{},reply.state,now);
    if(unit.direct)assert(temp.received && std::abs(temp.indoor_c-unit.indoor)<1e-6);
    else assert(!temp.received); // Cached DSIoT or bridge without UART proof.
}

void switch_case(const Unit& from,const Unit& to) {
    Snapshot saved{};
    std::strcpy(saved.site.shelly_url,"http://10.0.0.75");
    bool changed=false;
    const auto original=read_simulated_pump(from);
    assert(choose(saved,from,original,changed) && changed);
    sensor(from,original,saved.room);
    saved.room={RoomTemperatureSource::Ruuvi,-75};
    saved.room_configured=true;
    saved.site.shelly_scope=ShellyScope::HeatPump;
    const auto old_epoch=saved.pump.epoch;
    const auto old_meter=confirmed_shelly_meter_identity(saved.site,old_epoch);
    const auto candidate=read_simulated_pump(to);
    assert(std::strcmp(saved.site.pump_adapter,from.adapter)==0); // draft/cancel
    assert(!choose(saved,to,{},changed)); // failed connection: no identity
    auto pending=saved;
    assert(choose(pending,to,candidate,changed) && changed);
    assert(std::strcmp(saved.site.pump_adapter,from.adapter)==0); // interruption before commit
    assert(saved.room.source==RoomTemperatureSource::Ruuvi && saved.room.correction_c100==-75);
    assert(confirmed_shelly_meter_identity(saved.site,old_epoch)==old_meter);
    saved=pending; // a completed single-record commit survives reboot
    assert(std::strcmp(saved.site.pump_adapter,to.adapter)==0);
    assert(saved.pump.identity==candidate.identity && saved.pump.epoch!=old_epoch);
    Driver loaded{};
    assert(saved.pump.size==sizeof(loaded));
    std::memcpy(&loaded,saved.pump.connection.data(),sizeof(loaded));
    assert(loaded==to.driver);
    assert(saved.room.source==RoomTemperatureSource::Pump && saved.room.correction_c100==0 && !saved.room_configured);
    assert(!confirmed_shelly_meter_identity(saved.site,saved.pump.epoch));
    sensor(to,candidate,saved.room);
    saved.site.shelly_scope=ShellyScope::HeatPump;
    assert(confirmed_shelly_meter_identity(saved.site,saved.pump.epoch)!=old_meter);
    saved.site.shelly_scope=ShellyScope::WholeHouse;
    const auto whole=confirmed_shared_meter_identity(saved.site);
    assert(choose(saved,from,original,changed) && changed);
    assert(saved.pump.epoch!=old_epoch); // a former unit never gets the former model/receipt key
    assert(confirmed_shared_meter_identity(saved.site)==whole);
}
} // namespace

int main() {
    unsigned wifi=0,bridge=0;
    for(const auto& from:units)for(const auto& to:units) {
        if(from.driver==to.driver)continue;
        switch_case(from,to);
        if(from.driver==Driver::Bridge || to.driver==Driver::Bridge)++bridge;
        else ++wifi;
    }
    assert(wifi==30 && bridge==12);
    Snapshot site{};
    auto first=read_simulated_pump(units[0]);
    auto next=read_simulated_pump(units[0],true);
    bool changed=false;
    assert(choose(site,units[0],first,changed) && changed);
    site.room={RoomTemperatureSource::Ruuvi,50};site.room_configured=true;
    const auto epoch=site.pump.epoch;
    assert(choose(site,units[0],first,changed) && !changed);
    assert(site.pump.epoch==epoch && site.room.correction_c100==50 && site.room_configured);
    assert(choose(site,units[0],next,changed) && changed);
    assert(site.pump.epoch!=epoch && site.room.correction_c100==0);
    sensor(units[0],next,site.room);
    sensor(units[1],read_simulated_pump(units[1],true),{});
}
