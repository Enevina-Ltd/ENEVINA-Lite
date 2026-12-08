// Closed-loop comparison: thermostat vs Lite price control vs calibrated MPC
// on identical simulated buildings, weather, prices and initial states.
//
// usage: cottage_closed_loop_cli [json_out] [markdown_out]
//
// SIMULATION ONLY. Results are not field savings. See
// docs/MPC_CONTROL_20261120.md for method and interpretation.
// C stdio only (no iostreams): MinGW hosts may load a mismatched
// libstdc++ DLL whose stream ABI crashes.
#include "tests/cottage_closed_loop.hpp"
#include <cstdarg>
#include <cstdio>
#include <map>
#include <set>
#include <string>

using namespace closed_loop;

namespace {
std::string fmt(const char* f,...) __attribute__((format(printf,1,2)));
std::string fmt(const char* f,...) {
    char buf[2048];
    va_list ap;
    va_start(ap,f);
    std::vsnprintf(buf,sizeof(buf),f,ap);
    va_end(ap);
    return buf;
}
std::string json_map(const std::map<std::string,unsigned>& m) {
    std::string o="{";
    bool first=true;
    for(const auto& [k,v]:m) {o+=fmt("%s\"%s\":%u",first?"":",",k.c_str(),v);first=false;}
    return o+"}";
}
std::string json_metrics(const Metrics& m,bool extended=false) {
    std::string o=fmt("{\"controller\":\"%s\",\"cost_eur\":%.4f,\"equalized_cost_eur\":%.4f,"
        "\"electric_kwh\":%.4f,\"thermal_kwh\":%.4f,\"final_c\":%.4f,\"min_c\":%.4f,"
        "\"max_c\":%.4f,\"below_band_kh\":%.4f,\"above_band_kh\":%.4f,"
        "\"violation_slots\":%u,\"compressor_starts\":%u",m.controller.c_str(),m.cost,
        m.equalized_cost,m.electric_kwh,m.thermal_kwh,m.final_c,m.min_c,m.max_c,
        m.below_kh,m.above_kh,m.violation_slots,extended?m.compressor_starts:m.starts);
    if(m.controller=="calibrated_mpc") {
        o+=fmt(",\"mpc_active_slots\":%u,\"mpc_solves\":%u,\"solver_failures\":%u,"
               "\"solve_ms_max\":%.4f,\"solve_ms_mean\":%.4f,\"calibration_at_end\":\"%s\","
               "\"calibrated_during_eval_after_slots\":",m.mpc_active,m.mpc_attempts,
               m.solver_failures,m.solve_ms_max,
               m.mpc_attempts?m.solve_ms_sum/m.mpc_attempts:0.0,m.calibration_state.c_str());
        o+=m.calibrated_at_slot==static_cast<unsigned>(-1)?std::string("null"):
            fmt("%u",m.calibrated_at_slot);
        o+=",\"fallback_slots\":"+json_map(m.fallbacks);
        o+=",\"solver_failure_status\":"+json_map(m.solver_status);
    }
    return o+"}";
}
std::string json_extended(const Metrics& m) {
    auto o=json_metrics(m,true);o.pop_back();
    o+=fmt(",\"slots\":%u,\"start_c\":%.4f,\"max_below_c\":%.4f,\"max_above_c\":%.4f,"
        "\"heat_requests\":%u,\"off_requests\":%u,\"hold_requests\":%u,\"stable_off_plans\":%u,"
        "\"mpc_applied\":%u,\"mpc_not_applied\":%u,\"mpc_heat_applied\":%u,\"longest_mpc_fallback_slots\":%u,"
        "\"longest_off_slots\":%u,\"longest_idle_slots\":%u,\"warm_slots\":%u,\"warm_mpc_applied\":%u,"
        "\"mpc_after_warm\":%u,\"mpc_heat_after_warm\":%u,"
        "\"simulated_writes\":%u,\"unconfirmed_blocked_proposals\":%u,\"unsafe_writes\":%u,"
        "\"invalid_setpoints\":%u,\"fault_slots\":%u,\"fault_mpc_slots\":%u,"
        "\"commands_during_fault\":%u,\"dwell_blocks\":%u,\"dwell_violations\":%u,"
        "\"simulated_compressor_run_starts\":%u,\"request_starts\":%u,"
        "\"learned_samples\":%u,\"skipped_samples\":%u,\"restored_samples\":%u,"
        "\"reboot_checks\":%u,\"nonfinite_slots\":%u,\"journal_refreshes\":%u,"
        "\"journal_failures\":%u",
        m.slots,m.start_c,m.max_below_c,m.max_above_c,m.mpc_heat,m.mpc_off,m.mpc_hold,
        m.stable_off_plans,m.mpc_applied,m.mpc_not_applied,m.mpc_heat_applied,m.mpc_longest_fallback,
        m.longest_off_slots,m.longest_idle_slots,m.warm_slots,m.warm_mpc_applied,
        m.mpc_after_warm,m.mpc_heat_after_warm,m.writes,m.unconfirmed_blocked_proposals,
        m.unsafe_writes,m.invalid_setpoints,m.fault_slots,m.fault_mpc_slots,
        m.commands_during_fault,m.mode_dwell_blocks,m.unexpected_dwell_violations,
        m.compressor_starts,m.starts,m.learned_samples,m.skipped_samples,m.restored_samples,
        m.reboot_checks,m.nonfinite_slots,m.journal_refreshes,m.journal_failures);
    o+=fmt(",\"authority_generation\":%u",m.authority_generation);
    o+=",\"writer_gates\":"+json_map(m.gates);
    return o+"}";
}
bool write_report(const char* path,const std::string& body) {
    std::FILE* f=std::fopen(path,"wb");
    if(!f) {std::fprintf(stderr,"cannot write %s\n",path);return false;}
    const bool ok=std::fwrite(body.data(),1,body.size(),f)==body.size();
    return std::fclose(f)==0 && ok;
}
// Parse a small nonnegative decimal without exceptions or overflow.
bool matrix_index(const char* arg,unsigned& value) {
    value=0;
    if(!arg || !*arg)return false;
    for(const char* p=arg;*p;++p) {
        if(*p<'0' || *p>'9' || value>max_horizon_slots)return false;
        value=10*value+unsigned(*p-'0');
    }
    return value<=max_horizon_slots;
}
int run_matrix(int argc,char** argv,bool strict,unsigned shard=0,unsigned shards=1,
               int report_index=2) {
    const auto matrix=multipump_scenarios();
    if(!shards || shards>matrix.size() || shard>=shards) {
        std::fprintf(stderr,"Invalid matrix shard\n");return 2;
    }
    if(shards>1)std::printf("SHARD %u/%u\n",shard,shards);

    std::string json="{\"evidence\":\"SIMULATED_HOST_ONLY\","
        "\"note\":\"Synthetic fixtures, not manufacturer curves or physical device evidence. "
        "Same native production planner, arbiter and command gate; quarter-level actuation. "
        "Comfort and approximate terminal-energy-adjusted costs reported separately.\",\"scenarios\":[";
    std::string md="| Pump profile | Case | MPC applied / slots | HEAT | HOLD-only coast | "
        "Price equalized EUR | MPC equalized EUR | Below / above K h (MPC) | Verdict | Gate |\n"
        "|---|---|---:|---:|---:|---:|---:|---:|---|---|\n";
    unsigned count=0,safe=0,ready=0,active=0,lower_cost=0,normal=0,normal_active=0;
    std::set<std::string> represented;
    for(const auto& f:pump_fixtures()) {
        const auto* adapter=enevina::find_adapter(f.adapter);
        if(!adapter || adapter->type!=enevina::HeatPumpType::AirToAir ||
           !enevina::adapter_selectable_in_lite_firmware(f.adapter) ||
           (adapter->maturity==enevina::AdapterMaturity::FirmwareReadOnly)!=f.read_only) {
            std::fprintf(stderr,"Invalid simulator catalogue entry: %s\n",f.profile);return 2;
        }
        represented.insert(f.adapter);
    }
    for(const auto& adapter:enevina::adapter_catalog) {
        if(adapter.type==enevina::HeatPumpType::AirToAir &&
           enevina::adapter_selectable_in_lite_firmware(adapter.id) &&
           !represented.count(adapter.id)) {
            std::fprintf(stderr,"Missing simulator coverage: %s\n",adapter.id);return 2;
        }
    }
    for(size_t ordinal=0;ordinal<matrix.size();++ordinal) {
        if(ordinal%shards!=shard)continue;
        const auto& scenario=matrix[ordinal];
        Harness h(scenario);
        const Metrics t=h.run(Kind::Thermostat),p=h.run(Kind::Price),m=h.run(Kind::Mpc);
        const bool same_initial=std::fabs(t.start_c-p.start_c)<1e-9 &&
                                std::fabs(p.start_c-m.start_c)<1e-9;
        const bool integrity=same_initial && simulation_integrity(scenario,t) &&
            simulation_integrity(scenario,p) && simulation_integrity(scenario,m);
        const bool acceptance=integrity && simulation_ready(scenario,p,m);
        const char* economics=scenario.read_only?"READ_ONLY":economic_verdict(p,m);
        const char* gate=acceptance?"PASS":integrity?"NOT_READY":"INTEGRITY_FAIL";
        safe+=integrity;ready+=acceptance;active+=m.mpc_applied>0;
        if(!scenario.read_only && scenario.test_case=="normal") {
            ++normal;normal_active+=m.mpc_heat_applied>0;
        }
        lower_cost+=std::string(economics)=="LOWER_COST";
        json+=fmt("%s{\"name\":\"%s\",\"adapter_id\":\"%s\",\"pump_profile\":\"%s\","
            "\"case\":\"%s\",\"target_c\":%.2f,\"learn_slots\":%zu,\"eval_slots\":%zu,"
            "\"read_only\":%s,\"synthetic_fixture\":true,\"same_initial\":%s,"
            "\"integrity_pass\":%s,\"acceptance_pass\":%s,\"economic_verdict\":\"%s\",\"results\":[",
            count?",":"",scenario.name.c_str(),scenario.adapter_id.c_str(),scenario.pump_profile.c_str(),
            scenario.test_case.c_str(),scenario.target_c,scenario.learn_slots,scenario.eval_slots,
            scenario.read_only?"true":"false",same_initial?"true":"false",integrity?"true":"false",
            acceptance?"true":"false",economics);
        json+=json_extended(t)+","+json_extended(p)+","+json_extended(m)+"]}";
        auto row=fmt("| %s | %s | %u/%zu | %u | %u | %.3f | %.3f | %.2f / %.2f | %s | %s |\n",
            scenario.pump_profile.c_str(),scenario.test_case.c_str(),m.mpc_applied,scenario.eval_slots,
            m.mpc_heat_applied,m.stable_off_plans,p.equalized_cost,m.equalized_cost,m.below_kh,m.above_kh,
            economics,gate);
        md+=row;std::fputs(row.c_str(),stdout);std::fflush(stdout);++count;
    }
    const size_t expected=1+(matrix.size()-1-shard)/shards;
    if(count!=expected || count==0) {
        std::fprintf(stderr,"Incomplete matrix shard\n");return 2;
    }
    const auto totals=fmt("{\"cases\":%u,\"integrity_pass\":%u,\"acceptance_pass\":%u,"
        "\"mpc_applied_cases\":%u,\"lower_cost_cases\":%u,\"normal_control_profiles\":%u,"
        "\"normal_heat_active_profiles\":%u}",count,safe,ready,active,lower_cost,normal,normal_active);
    json+="],\"summary\":"+totals+"}\n";
    md+="\nSimulation only. "+totals+"\n";
    std::printf("SUMMARY %s\n",totals.c_str());
    if(argc>report_index && !write_report(argv[report_index],json))return 2;
    if(argc>report_index+1 && !write_report(argv[report_index+1],md))return 2;
    return (safe!=count || normal!=normal_active || (strict && ready!=count))?1:0;
}
} // namespace

int main(int argc,char** argv) {
    if(argc>=2 && (std::string(argv[1])=="--matrix" || std::string(argv[1])=="--strict-matrix"))
        return run_matrix(argc,argv,std::string(argv[1])=="--strict-matrix");
    if(argc>=2 && std::string(argv[1])=="--matrix-shard") {
        unsigned shard=0,shards=0;
        if(argc<4 || argc>6 || !matrix_index(argv[2],shard) ||
           !matrix_index(argv[3],shards)) {
            std::fprintf(stderr,"Usage: --matrix-shard INDEX COUNT [json] [markdown]\n");
            return 2;
        }
        return run_matrix(argc,argv,false,shard,shards,4);
    }
    auto all=scenarios();
    // Per-slot traces for diagnosing closed-loop regressions, without
    // changing a scenario or exposing any field data.
    if(argc==4 && std::string(argv[1])=="--trace") {
        const auto matrix=multipump_scenarios();all.insert(all.end(),matrix.begin(),matrix.end());
        for(const auto& scenario:all)if(scenario.name==argv[2]) {
            const std::string kind=argv[3];
            if(kind!="mpc" && kind!="price" && kind!="thermostat")return 2;
            Harness harness(scenario);
            harness.set_trace(stdout);
            if(scenario.extended())std::puts("slot,utc,room_c,outdoor_c,heat_requested,price_eur_per_kwh,mpc_source_or_fallback,setpoint_c,electric_kwh,cost_eur,sensor_ok,link_ok,weather_ok,prices_ok,meter_ok,defrost,learned_samples");
            harness.run(kind=="mpc"?Kind::Mpc:kind=="price"?Kind::Price:Kind::Thermostat);
            return 0;
        }
        return 2;
    }
    std::string json="{\"evidence\":\"SIMULATED_HOST_ONLY\",\"note\":\"Synthetic building "
        "and prices; not a field result. Equalized cost adds the electricity needed to "
        "return to the common initial temperature (true COP at the final outdoor "
        "temperature, mean evaluation price).\",\"scenarios\":[";
    std::string md="| Scenario | Controller | Cost € | Equal-energy € | kWh | Final °C | "
        "Min °C | Below band K·h | Starts | MPC active / fallback |\n"
        "|---|---|---:|---:|---:|---:|---:|---:|---:|---|\n";
    bool first=true;
    for(const auto& s:all) {
        Harness h(s);
        const Metrics t=h.run(Kind::Thermostat);
        const Metrics p=h.run(Kind::Price);
        const Metrics m=h.run(Kind::Mpc);
        json+=fmt("%s{\"name\":\"%s\",\"description\":\"%s\",\"target_c\":%.2f,"
            "\"initial_c\":%.2f,\"learn_slots\":%zu,\"eval_slots\":%zu,\"pump_only_meter\":%s,"
            "\"results\":[",first?"":",",s.name.c_str(),s.description.c_str(),s.target_c,
            s.initial_c,s.learn_slots,s.eval_slots,s.meter_pump_only?"true":"false");
        json+=json_metrics(t)+","+json_metrics(p)+","+json_metrics(m)+"]}";
        first=false;
        for(const Metrics* r:{&t,&p,&m}) {
            std::string extra="—";
            if(r==&m) {
                extra=fmt("%u/%zu",m.mpc_active,s.eval_slots);
                unsigned best=0;
                std::string why;
                for(const auto& [k,v]:m.fallbacks) if(v>best) {best=v;why=k;}
                if(best) extra+=fmt(" (most: %s %u)",why.c_str(),best);
                if(m.solver_failures) extra+=fmt(", solver failures %u %s",m.solver_failures,
                                                 json_map(m.solver_status).c_str());
            }
            md+=fmt("| %s | %s | %.3f | %.3f | %.2f | %.2f | %.2f | %.2f | %u | %s |\n",
                r==&t?s.name.c_str():"",r->controller.c_str(),r->cost,r->equalized_cost,
                r->electric_kwh,r->final_c,r->min_c,r->below_kh,r->starts,extra.c_str());
        }
    }
    json+="]}\n";
    std::fputs(md.c_str(),stdout);
    for(int a=1;a<argc && a<=2;++a) {
        std::FILE* f=std::fopen(argv[a],"wb");
        if(!f) {std::fprintf(stderr,"cannot write %s\n",argv[a]);return 1;}
        const std::string& body=a==1?json:md;
        std::fwrite(body.data(),1,body.size(),f);
        std::fclose(f);
    }
    return 0;
}
