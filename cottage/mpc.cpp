#include "cottage/mpc.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <cstdlib>
#include <new>
#include <type_traits>
#include <utility>
#ifdef ARDUINO
#include <esp_heap_caps.h>
#endif

namespace enevina::cottage {
namespace {
constexpr double quantum_c=0.10;
constexpr uint16_t no_parent=65535;
struct Node {
    // Search only: ESP32-S3 has hardware FP32 but software-emulated FP64.
    // Final trajectory still uses double-precision physics::advance().
    float objective=std::numeric_limits<float>::infinity();
    float temperature=0;
    uint16_t starts=0;
};
// Six fixed-size workspaces; no hidden vector growth or throwing new.
// An allocation failure returns ResourceLimit without producing a plan.
template<class T> class MpcWorkspace {
public:
    static_assert(std::is_trivially_destructible<T>::value,"workspace elements must be trivial to destroy");
    MpcWorkspace(size_t capacity,const MpcRunControls& controls)
        : controls_(controls),capacity_(capacity) {
        if(!capacity || capacity>std::numeric_limits<size_t>::max()/sizeof(T))return;
        const size_t bytes=capacity*sizeof(T);
        if(controls_.workspace_alloc) data_=static_cast<T*>(controls_.workspace_alloc(bytes,controls_.workspace_context));
        else {
#ifdef ARDUINO
            data_=static_cast<T*>(heap_caps_malloc(bytes,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
#else
            data_=static_cast<T*>(::operator new(bytes,std::nothrow));
#endif
        }
        if(data_)for(size_t i=0;i<capacity_;++i)new(data_+i) T{};
    }
    ~MpcWorkspace() {
        if(!data_)return;
        if(controls_.workspace_free)controls_.workspace_free(data_,controls_.workspace_context);
        else {
#ifdef ARDUINO
            heap_caps_free(data_);
#else
            ::operator delete(data_);
#endif
        }
    }
    MpcWorkspace(const MpcWorkspace&)=delete;
    MpcWorkspace& operator=(const MpcWorkspace&)=delete;
    bool valid()const {return data_!=nullptr;}
    T* begin(){return data_;}
    T* end(){return data_+size_;}
    bool empty()const{return size_==0;}
    T& operator[](size_t i){return data_[i];}
    void fill(const T& value){size_=capacity_;std::fill(begin(),end(),value);}
    void clear(){size_=0;}
    bool push_back(const T& value){
        if(size_>=capacity_)return false;
        data_[size_++]=value;return true;
    }
    // Both buffers have the same allocator/context and capacity.
    void swap(MpcWorkspace& other){std::swap(data_,other.data_);std::swap(size_,other.size_);}
private:
    const MpcRunControls& controls_;
    T* data_=nullptr;
    size_t capacity_=0,size_=0;
};
size_t key(size_t bin,size_t action,size_t age,size_t actions,size_t ages) {
    return (bin*actions+action)*ages+age;
}
uint64_t steady_now_ms(void*) {
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<milliseconds>(
        steady_clock::now().time_since_epoch()).count());
}
MpcResult interrupted(MpcStatus status) {
    MpcResult result{};
    result.status=status;
    // No partial plan, even if interruption occurs during backtracking/replay.
    return result;
}
}

static MpcResult optimize_quarters(const Parameters& p, const State& initial,
    const Period* periods, size_t count, size_t memory_budget_bytes,
    const MpcRunControls& controls) {
    MpcResult result;
    if (!valid(p) || !periods || count==0 || count>max_horizon_slots ||
        !std::isfinite(initial.indoor_c) ||
        initial.indoor_c > p.maximum_indoor_c ||
        initial.indoor_c < p.critical_c ||
        memory_budget_bytes==0 ||
        !std::isfinite(controls.terminal_value_per_c) ||
        controls.terminal_value_per_c<0 ||
        !std::isfinite(controls.terminal_value_cap_c) ||
        controls.terminal_value_cap_c<0 ||
        ((controls.workspace_alloc==nullptr)!=(controls.workspace_free==nullptr)) ||
        (std::isfinite(controls.terminal_min_c) &&
         controls.terminal_min_c > p.maximum_indoor_c))
        return result;
    std::array<double,5> setpoints{0,16,0,0,0};
    size_t actions=2;
    if(p.variable_setpoints) {
        if(controls.heat_setpoint_count==0 ||
           controls.heat_setpoint_count>controls.heat_setpoints_c.size() ||
           !std::isfinite(controls.setpoint_change_penalty) || controls.setpoint_change_penalty<0 ||
           (initial.heat_requested && (!std::isfinite(controls.initial_setpoint_c) ||
             controls.initial_setpoint_c<5 || controls.initial_setpoint_c>35)))
            return result;
        actions=1+controls.heat_setpoint_count;
        for(size_t i=1;i<actions;++i) {
            const double value=controls.heat_setpoints_c[i-1];
            if(!std::isfinite(value) || value<5 || value>35 ||
               value<=setpoints[i-1] ||
               std::fabs(value*100-std::round(value*100))>1e-7)
                return result;
            setpoints[i]=value;
        }
    }
    const auto clock=controls.monotonic_now_ms ?
        controls.monotonic_now_ms : steady_now_ms;
    const uint64_t started=clock(controls.clock_context);
    uint64_t last_tick=started;
    size_t checks=0,unchanged_ticks=0;
    auto check_interrupt=[&](bool force_clock=false)->MpcStatus {
        // Poll both cancellation and monotonic deadline every 32
        // expansions, and at every forced boundary. This preserves
        // sub-millisecond cancellation latency at our bounded state
        // count without performing a FreeRTOS/millis call per candidate.
        if(!force_clock && (++checks%32)!=0) return MpcStatus::Ok;
        if(controls.cancel_requested &&
           controls.cancel_requested(controls.cancel_context))
            return MpcStatus::Cancelled;
        const uint64_t now=clock(controls.clock_context);
        // A backwards jump (including a wrapped 32-bit provider) fails closed.
        if(now<last_tick || now<started) return MpcStatus::Timeout;
        if(now==last_tick) {
            // A stalled clock must not allow an unbounded search.
            if(++unchanged_ticks>8192) return MpcStatus::Timeout;
        } else unchanged_ticks=0;
        last_tick=now;
        if(controls.runtime_budget_ms==0 ||
           now-started>=controls.runtime_budget_ms)
            return MpcStatus::Timeout;
        return MpcStatus::Ok;
    };
    if(const auto stop=check_interrupt(true);stop!=MpcStatus::Ok)
        return interrupted(stop);
    const double min_c=p.planning_min_c+p.planning_uncertainty_c;
    if (initial.indoor_c < min_c-1e-9) {
        result.status=MpcStatus::UnsafeStart;
        return result;
    }
    for(size_t i=0;i<count;i++) {
        if (!valid(p, initial, periods[i])) return result;
    }
    const double terminal_min=std::max(min_c,std::isfinite(controls.terminal_min_c)?
        controls.terminal_min_c:initial.indoor_c);
    const auto verify_negative=[&](MpcStatus approximate) {
        if(!controls.verify_short_fixed_feasibility || p.variable_setpoints ||
           count>exact_fixed_horizon_slots)return interrupted(approximate);
        // Quantized pruning can drop a trajectory near either edge of a
        // bin. Exhaust the small binary tree using the exact replay model
        // and the same deadline. A completed negative search is a proof.
        MpcResult best=interrupted(MpcStatus::Infeasible);
        std::array<uint8_t,exact_fixed_horizon_slots> requests{};
        double best_objective=std::numeric_limits<double>::infinity();
        auto stop=MpcStatus::Ok;
        const auto search=[&](auto&& visit,size_t t,const State& state,double low,
                              double cost,double energy,double penalty,unsigned starts)->void {
            stop=check_interrupt();
            if(stop!=MpcStatus::Ok)return;
            if(t==count) {
                if(state.indoor_c<terminal_min-1e-8)return;
                const double credit=controls.terminal_value_per_c*
                    std::clamp(state.indoor_c-terminal_min,0.0,controls.terminal_value_cap_c);
                const double objective=cost+penalty-credit;
                if(objective>best_objective+1e-8 ||
                   (std::abs(objective-best_objective)<=1e-8 && starts>=best.starts))return;
                best_objective=objective;
                best.status=MpcStatus::Ok;best.count=count;
                best.cost_eur=cost;best.control_penalty=penalty;best.electric_kwh=energy;
                best.minimum_c=low;best.final_c=state.indoor_c;best.starts=starts;
                for(size_t i=0;i<count;++i) {
                    best.heat_16_c[i]=requests[i];
                    best.setpoint_c100[i]=requests[i]?1600:0;
                }
                return;
            }
            const auto& period=periods[t];
            for(bool heat:{false,true}) {
                if(!heat && !controls.permit_off)continue;
                const bool changed=heat!=state.heat_requested;
                const unsigned dwell=state.heat_requested?p.min_heat_minutes:p.min_off_minutes;
                if(changed && state.minutes_in_mode<dwell)continue;
                const auto step=advance(p,state,period,heat);
                const double next_c=step.next.indoor_c;
                if(!std::isfinite(next_c) || !std::isfinite(step.cost_eur) ||
                   !std::isfinite(step.electric_kwh) ||
                   next_c<min_c+period.lower_margin_c-1e-8 ||
                   next_c>p.maximum_indoor_c-period.upper_margin_c+1e-8)continue;
                requests[t]=heat;
                visit(visit,t+1,step.next,std::min(low,next_c),cost+step.cost_eur,
                      energy+step.electric_kwh,penalty+(changed?p.switching_penalty_eur:0),
                      starts+unsigned(changed && heat));
                if(stop!=MpcStatus::Ok)return;
            }
        };
        search(search,0,initial,initial.indoor_c,0,0,0,0);
        if(stop==MpcStatus::Ok)stop=check_interrupt(true);
        return stop==MpcStatus::Ok?best:interrupted(stop);
    };
    const auto quarters=[](unsigned minutes){return (minutes+slot_minutes-1)/slot_minutes;};
    const size_t min_on=quarters(p.min_heat_minutes);
    const size_t min_off=quarters(p.min_off_minutes);
    const size_t age_max=std::max(min_on,min_off);
    const size_t age_dim=age_max+1;
    const double grid_min=p.variable_setpoints?min_c-quantum_c:p.critical_c-1.0;
    const size_t bins=static_cast<size_t>(
        std::ceil((p.maximum_indoor_c-grid_min)/quantum_c))+2;
    // Keep two representatives per quantized bin/mode/dwell state:
    // minimum cost and maximum actual temperature. A cheaper colder state
    // alone can destroy the only exact terminal-feasible trajectory.
    // All allocations, including terminal indexes, obey the byte budget.
    constexpr size_t representatives=2;
    const size_t age_multiplier=actions*representatives;
    if(age_dim==0 || age_dim>=no_parent/age_multiplier ||
       bins>=no_parent/(age_multiplier*age_dim)) {
        result.status=MpcStatus::ResourceLimit;
        return result;
    }
    const size_t states=bins*age_multiplier*age_dim;
    const size_t bytes_per_state=count*sizeof(uint16_t)+
        2*sizeof(Node)+3*sizeof(uint16_t); // terminal + 2 active frontiers
    if(states>=no_parent || states>memory_budget_bytes/bytes_per_state) {
        result.status=MpcStatus::ResourceLimit;
        return result;
    }
    const float grid_min_f=static_cast<float>(grid_min);
    const float inverse_bin=1.0f/static_cast<float>(quantum_c);
    const auto bin_of=[&](float t)->size_t {
        // All admitted temperatures are >= critical_c > grid_min.
        // Half-up rounding matches lround() for these nonnegative bins.
        const float scaled=(t-grid_min_f)*inverse_bin;
        const auto b=static_cast<long>(scaled+0.5f);
        return static_cast<size_t>(std::clamp(b,0L,static_cast<long>(bins-1)));
    };
    MpcWorkspace<Node> current(states,controls),next(states,controls);
    MpcWorkspace<uint16_t> parent(count*states,controls);
    MpcWorkspace<uint16_t> active(states,controls),next_active(states,controls),terminals(states,controls);
    if(!current.valid() || !next.valid() || !parent.valid() ||
       !active.valid() || !next_active.valid() || !terminals.valid())
        return interrupted(MpcStatus::ResourceLimit);
    current.fill(Node{});next.fill(Node{});parent.fill(no_parent);
    const auto required=initial.heat_requested?p.min_heat_minutes:p.min_off_minutes;
    // The initial mode may already be partway through a non-quarter dwell.
    // Encode the first legal quarter boundary, not a rounded-down duration.
    const auto remaining=required-std::min(required,initial.minutes_in_mode);
    const size_t initial_age=std::min<size_t>(remaining?
        quarters(required)-quarters(remaining):
        std::max(quarters(required),initial.minutes_in_mode/slot_minutes),age_max);
    const size_t first=representatives*key(bin_of(initial.indoor_c),
        initial.heat_requested?1:0,initial_age,actions,age_dim);
    current[first]={0.0f,static_cast<float>(initial.indoor_c)};
    // Traverse only reachable quantized states; a full-grid sweep
    // was the dominant runtime cost for cold/price-spike 48h cases.
    if(!active.push_back(static_cast<uint16_t>(first)))
        return interrupted(MpcStatus::ResourceLimit);
    // State-independent physics precomputed once per forecast period.
    // Exact replay below still runs the unmodified advance() model.
    const double exact_alpha=std::exp(-p.loss_kw_per_c*slot_hours/
                                      p.thermal_mass_kwh_per_c);
    const float alpha=static_cast<float>(exact_alpha);
    const float beta=static_cast<float>((1.0-exact_alpha)/p.loss_kw_per_c);
    const float startup_fraction=static_cast<float>(
        1.0-p.startup_delay_minutes/slot_minutes);
    const float standby_heat=static_cast<float>(p.heat_standby_kw);
    const float standby_off=static_cast<float>(p.off_standby_kw);
    const float startup_electric=static_cast<float>(p.startup_electric_kwh);
    const float switching_penalty=static_cast<float>(p.switching_penalty_eur);
    const float width=static_cast<float>(p.variable_setpoints?p.thermostat_band_c:0.5);
    const float setpoint_change_penalty=static_cast<float>(
        p.variable_setpoints?controls.setpoint_change_penalty:0.0);
    // Same HEAT->OFF after-heat term as advance(); 0 leaves the search unchanged.
    const float afterheat=beta*static_cast<float>(p.stop_afterheat_kwh/slot_hours);
    for(size_t t=0;t<count;t++) {
        if(const auto stop=check_interrupt(true);stop!=MpcStatus::Ok)
            return interrupted(stop);
        const auto& period=periods[t];
        const float search_min=static_cast<float>(min_c+period.lower_margin_c);
        const float search_max=static_cast<float>(p.maximum_indoor_c-period.upper_margin_c);
        const float input=static_cast<float>(period.outdoor_c)*(1.0f-alpha) +
            beta*static_cast<float>(period.internal_gain_kw);
        const float thermal_max=static_cast<float>(
            heat_capacity_kw(p,period.outdoor_c)*period.defrost_capacity_factor);
        const float thermal_to_electric=static_cast<float>(
            slot_hours/heat_cop(p,period.outdoor_c));
        const float price=static_cast<float>(period.total_price_eur_per_kwh);
        std::fill(next.begin(),next.end(),Node{});
        next_active.clear();
        bool any=false,frontier_full=false;
        for(const uint16_t from_index:active) {
            const size_t from=from_index;
            if(const auto stop=check_interrupt();stop!=MpcStatus::Ok)
                return interrupted(stop);
            const Node node=current[from];
            if(!std::isfinite(node.objective)) continue;
            const size_t physical_state=from/representatives;
            const size_t age=physical_state%age_dim;
            const size_t prior_action=(physical_state/age_dim)%actions;
            const bool prior_on=prior_action!=0;
            const double prior_setpoint=t==0 && p.variable_setpoints?
                controls.initial_setpoint_c:setpoints[prior_action];
            for(size_t choice=controls.permit_off?0:1;choice<actions;choice++) {
                if(const auto stop=check_interrupt();stop!=MpcStatus::Ok)
                    return interrupted(stop);
                const bool on=choice!=0;
                const bool changed=on!=prior_on;
                if(changed && age<(prior_on?min_on:min_off)) continue;
                const bool starting=on && !prior_on;
                const auto starts=static_cast<uint16_t>(node.starts+unsigned(starting));
                float thermal=on ? thermal_max*(starting&&!p.identified_response?startup_fraction:1.0f) : 0.0f;
                const float demand=p.identified_response&&!p.variable_setpoints?(on?1.0f:0.0f):std::clamp(
                    (static_cast<float>(setpoints[choice])-node.temperature)/width,0.0f,1.0f);
                thermal*=demand;
                const float temp=alpha*node.temperature+input+beta*thermal+
                    (p.identified_response?
                      ((starting?static_cast<float>(p.start_effect_c)*demand:0.0f)+
                       (prior_on&&!on?static_cast<float>(p.stop_effect_c):0.0f)):
                      (prior_on && !on ? afterheat : 0.0f));
                // Small FP32 search tolerance only. Exact FP64 replay below
                // rejects out-of-bounds candidates before returning Ok.
                if(!std::isfinite(temp) ||
                   temp<search_min-1e-4f || temp>search_max+1e-4f)
                    continue;
                const size_t new_age=changed?1:std::min(age+1,age_max);
                const size_t to=representatives*key(bin_of(temp),choice,new_age,actions,age_dim);
                float electricity=static_cast<float>(slot_hours) *
                    (on?standby_heat:standby_off) +
                    (on?thermal*thermal_to_electric:0.0f) +
                    (starting?startup_electric*(p.variable_setpoints?demand:1.0f):0.0f);
                if(p.identified_electric)electricity=static_cast<float>(slot_hours)*std::max(0.0f,
                    static_cast<float>(p.electric_intercept_kw)+
                    (on?static_cast<float>(p.electric_on_kw+p.electric_outdoor_kw_per_c*period.outdoor_c)*demand:0.0f)+
                    (starting?static_cast<float>(p.electric_start_delta_kw)*demand:0.0f));
                const float objective=node.objective+electricity*price+
                    (changed?switching_penalty:0.0f)+
                    (prior_on && on && std::fabs(setpoints[choice]-prior_setpoint)>0.001?
                        setpoint_change_penalty:0.0f);
                if(!std::isfinite(objective)) continue;
                auto retain=[&](size_t slot) {
                    if(!std::isfinite(next[slot].objective) &&
                       !next_active.push_back(static_cast<uint16_t>(slot))) {
                        frontier_full=true;return;
                    }
                    next[slot]={objective,temp,starts};
                    parent[t*states+slot]=static_cast<uint16_t>(from);
                    any=true;
                };
                const auto lower_cost=[&](const Node& incumbent) {
                    return objective<incumbent.objective-1e-6f;
                };
                const auto tied_cost=[&](const Node& incumbent) {
                    return std::abs(objective-incumbent.objective)<=1e-6f;
                };
                // Preserve both a low-cost path and a warm alternative.
                // Break monetary ties by observed request starts.
                const auto& cheap=next[to];
                if(!std::isfinite(cheap.objective) || lower_cost(cheap) ||
                   (tied_cost(cheap) && (starts<cheap.starts ||
                    (starts==cheap.starts && temp>cheap.temperature))))
                    retain(to);
                const auto& warm=next[to+1];
                if(!std::isfinite(warm.objective) || temp>warm.temperature+1e-5f ||
                   (std::abs(temp-warm.temperature)<=1e-5f &&
                    (lower_cost(warm) || (tied_cost(warm) && starts<warm.starts))))
                    retain(to+1);
            }
        }
        if(const auto stop=check_interrupt(true);stop!=MpcStatus::Ok)
            return interrupted(stop);
        if(frontier_full)return interrupted(MpcStatus::ResourceLimit);
        if(!any)return verify_negative(MpcStatus::Infeasible);
        // Preserve the original ascending-index visit order so all DP
        // tie breaks (and therefore benchmark costs) remain identical.
        std::sort(next_active.begin(),next_active.end());
        current.swap(next);
        active.swap(next_active);
    }
    const double end_min=(std::isfinite(controls.terminal_min_c)?
        std::max(min_c,controls.terminal_min_c):std::max(min_c,initial.indoor_c))-1e-8;
    const float search_end_min=static_cast<float>(end_min)-1e-4f;
    for(const uint16_t i:active) {
        if(const auto stop=check_interrupt();stop!=MpcStatus::Ok)
            return interrupted(stop);
        if(std::isfinite(current[i].objective) &&
           current[i].temperature>=search_end_min &&
           !terminals.push_back(i))return interrupted(MpcStatus::ResourceLimit);
    }
    if(terminals.empty())return verify_negative(MpcStatus::Infeasible);
    const auto terminal_objective=[&](uint16_t idx) {
        const double usable=std::clamp(double(current[idx].temperature)-end_min,0.0,
                                      controls.terminal_value_cap_c);
        return double(current[idx].objective)-controls.terminal_value_per_c*usable;
    };
    std::sort(terminals.begin(),terminals.end(),[&](uint16_t a,uint16_t b) {
        const double a_cost=terminal_objective(a),b_cost=terminal_objective(b);
        if(a_cost!=b_cost)return a_cost<b_cost;
        if(current[a].starts!=current[b].starts)return current[a].starts<current[b].starts;
        if(current[a].temperature!=current[b].temperature)
            return current[a].temperature>current[b].temperature;
        return a<b;
    });
    // An approximate DP survivor is not accepted without exact replay.
    // If the cheapest survivor fails, try the next one in cost order.
    for(const uint16_t finalist:terminals) {
        if(const auto stop=check_interrupt();stop!=MpcStatus::Ok)
            return interrupted(stop);
        MpcResult candidate{};
        candidate.count=count;
        size_t at=finalist;
        bool replayable=true;
        for(size_t t=count;t>0;t--) {
            if(const auto stop=check_interrupt();stop!=MpcStatus::Ok)
                return interrupted(stop);
            const size_t physical_state=at/representatives;
            const size_t action=(physical_state/age_dim)%actions;
            candidate.heat_16_c[t-1]=action!=0;
            candidate.setpoint_c100[t-1]=static_cast<uint16_t>(std::lround(setpoints[action]*100));
            const auto prev=parent[(t-1)*states+at];
            if(prev==no_parent) {replayable=false;break;}
            at=prev;
        }
        if(!replayable) continue;
        State replay=initial;
        double lowest=initial.indoor_c,cost=0,electric=0,penalty=0;
        double previous_setpoint=p.variable_setpoints?controls.initial_setpoint_c:16;
        unsigned starts=0;
        for(size_t t=0;t<count;t++) {
            if(const auto stop=check_interrupt();stop!=MpcStatus::Ok)
                return interrupted(stop);
            const bool on=candidate.heat_16_c[t]!=0;
            if(on!=replay.heat_requested) {
                const unsigned required=replay.heat_requested ?
                    p.min_heat_minutes:p.min_off_minutes;
                if(replay.minutes_in_mode<required) {
                    replayable=false;
                    break;
                }
                if(on) starts++;
                penalty+=p.switching_penalty_eur;
            }
            const double setpoint=candidate.setpoint_c100[t]/100.0;
            if(p.variable_setpoints && on && replay.heat_requested &&
               std::abs(previous_setpoint-setpoint)>0.001)
                penalty+=setpoint_change_penalty;
            previous_setpoint=setpoint;
            const auto step=advance_setpoint(p,replay,periods[t],setpoint);
            replay=step.next;
            lowest=std::min(lowest,replay.indoor_c);
            electric+=step.electric_kwh;
            cost+=step.cost_eur;
            if(!std::isfinite(replay.indoor_c) ||
               replay.indoor_c<min_c+periods[t].lower_margin_c-1e-8 ||
               replay.indoor_c>p.maximum_indoor_c-periods[t].upper_margin_c+1e-8) {
                replayable=false;
                break;
            }
        }
        if(!replayable || replay.indoor_c<end_min-1e-8) continue;
        if(const auto stop=check_interrupt(true);stop!=MpcStatus::Ok)
            return interrupted(stop);
        candidate.status=MpcStatus::Ok;
        candidate.cost_eur=cost;
        candidate.control_penalty=penalty;
        candidate.electric_kwh=electric;
        candidate.minimum_c=lowest;
        candidate.final_c=replay.indoor_c;
        candidate.starts=starts;
        return candidate;
    }
    return verify_negative(MpcStatus::ReplayFailed);
}
namespace {

// Roll the existing energy/response model forward for a constant request
// within a tariff slot. The identified 15-minute transient correction is
// represented by an equivalent change at the request boundary. This is a
// phase-model approximation; it needs separate field validation.
struct PhaseReplay {
    Step result{};
    double low_c=0,high_c=0;
};
PhaseReplay request_phase(const Parameters& p,const State& initial,const Period& period,
                         double target,unsigned minutes) {
    const bool heat=target>0;
    const bool start=heat && !initial.heat_requested;
    const bool stop=!heat && initial.heat_requested;
    const double hours=minutes/60.0;
    const double rate=p.loss_kw_per_c/p.thermal_mass_kwh_per_c;
    const double alpha=std::exp(-rate*hours);
    const double alpha_quarter=std::exp(-rate*slot_hours);
    const double width=p.variable_setpoints?p.thermostat_band_c:0.5;
    const double demand=!heat?0.0:p.identified_response && !p.variable_setpoints?
        1.0:std::clamp((target-initial.indoor_c)/width,0.0,1.0);
    const double capacity=heat_capacity_kw(p,period.outdoor_c)*period.defrost_capacity_factor*demand;
    const double delay=(!p.identified_response && start)?
        std::min(hours,p.startup_delay_minutes/60.0):0.0;
    const double active_hours=hours-delay;

    double transient=0;
    if(p.identified_response) {
        if(start)transient=p.start_effect_c*demand;
        if(stop)transient=p.stop_effect_c;
    } else if(stop) {
        transient=-std::expm1(-rate*slot_hours)*p.stop_afterheat_kwh/
                  (slot_hours*p.loss_kw_per_c);
    }

    Step out{};
    out.next={period.outdoor_c+(initial.indoor_c-period.outdoor_c)*alpha+
        (-std::expm1(-rate*hours))*period.internal_gain_kw/p.loss_kw_per_c+
        (-std::expm1(-rate*active_hours))*capacity/p.loss_kw_per_c+
        transient*alpha/alpha_quarter,heat,
        initial.heat_requested==heat?std::min(600u,initial.minutes_in_mode+minutes):minutes};
    out.delivered_thermal_kw=capacity*active_hours/hours;
    out.electric_kwh=hours*(heat?p.heat_standby_kw:p.off_standby_kw)+
        capacity*active_hours/heat_cop(p,period.outdoor_c)+
        (start?p.startup_electric_kwh*(p.variable_setpoints?demand:1.0):0.0);
    if(p.identified_electric) {
        const double running=hours*(p.electric_on_kw+p.electric_outdoor_kw_per_c*period.outdoor_c)*demand;
        const double correction=start?slot_hours*p.electric_start_delta_kw*demand:0.0;
        out.electric_kwh=std::max(0.0,hours*p.electric_intercept_kw+std::max(0.0,running+correction));
    }
    out.cost_eur=out.electric_kwh*period.total_price_eur_per_kwh;
    const double after_transient=initial.indoor_c+transient/alpha_quarter;
    const double idle_alpha=std::exp(-rate*delay);
    const double idle=period.outdoor_c+(after_transient-period.outdoor_c)*idle_alpha+
        (-std::expm1(-rate*delay))*period.internal_gain_kw/p.loss_kw_per_c;
    return {out,std::min({initial.indoor_c,after_transient,idle,out.next.indoor_c}),
                std::max({initial.indoor_c,after_transient,idle,out.next.indoor_c})};
}

} // namespace

Step replay_first_quarter(const Parameters& p,const State& initial,const Period& period,
                         double target,FirstQuarterSwitch timing) {
    if(!timing.minute)return advance_setpoint(p,initial,period,target);
    const auto allowed=[&](double value) {
        return value==0 || (p.variable_setpoints?value>=5 && value<=35:value==16);
    };
    if(timing.minute>=slot_minutes || !valid(p,initial,period) ||
       !allowed(target) || !allowed(timing.next_setpoint_c) ||
       (target>0)==(timing.next_setpoint_c>0))
        return advance_setpoint(p,initial,period,std::numeric_limits<double>::quiet_NaN());
    // Replay the two request phases using the same model as the search.
    const auto left=request_phase(p,initial,period,target,timing.minute).result;
    auto right=request_phase(p,left.next,period,timing.next_setpoint_c,slot_minutes-timing.minute).result;
    right.electric_kwh+=left.electric_kwh;
    right.cost_eur+=left.cost_eur;
    right.delivered_thermal_kw=(left.delivered_thermal_kw*timing.minute+
        right.delivered_thermal_kw*(slot_minutes-timing.minute))/slot_minutes;
    return right;
}

// Keep the trial results and replay frames out of the regular ESP32 path.
[[gnu::noinline]] static MpcResult optimize_with_first_quarter_switch(const Parameters& p,
    const State& initial,const Period* periods,size_t count,size_t memory_budget_bytes,
    const MpcRunControls& controls) {
    const auto clock=controls.monotonic_now_ms?controls.monotonic_now_ms:steady_now_ms;
    const uint64_t started=clock(controls.clock_context);
    auto best=optimize_quarters(p,initial,periods,count,memory_budget_bytes,controls);
    const bool feasible_quarter=best.status==MpcStatus::Ok;
    if((!feasible_quarter && best.status!=MpcStatus::Infeasible && best.status!=MpcStatus::ReplayFailed) ||
       !controls.permit_off || periods[0].defrost_capacity_factor!=1.0)
        return best;

    // Compare plans at the same tariff, comfort band and minimum terminal
    // heat stock. A cooler terminal state must not be booked as savings.
    const double terminal_floor=std::max(p.planning_min_c+p.planning_uncertainty_c,
        std::isfinite(controls.terminal_min_c)?controls.terminal_min_c:initial.indoor_c);
    const double baseline_terminal=feasible_quarter?best.final_c:terminal_floor;
    const double baseline_bill=feasible_quarter?best.cost_eur:std::numeric_limits<double>::infinity();
    const auto objective=[&](const MpcResult& plan) {
        const double stock=std::clamp(plan.final_c-terminal_floor,0.0,controls.terminal_value_cap_c);
        return plan.cost_eur+plan.control_penalty-controls.terminal_value_per_c*stock;
    };
    const auto comfortable=[&](const PhaseReplay& phase) {
        return std::isfinite(phase.result.next.indoor_c) &&
            phase.low_c>=p.planning_min_c+p.planning_uncertainty_c+periods[0].lower_margin_c &&
            phase.high_c<=p.maximum_indoor_c-periods[0].upper_margin_c;
    };
    const auto can_change=[&](const State& state,bool heat) {
        return state.heat_requested==heat || state.minutes_in_mode>=
            (state.heat_requested?p.min_heat_minutes:p.min_off_minutes);
    };
    const std::array<unsigned,3> switch_minutes{7,10,13};
    const size_t targets=p.variable_setpoints?controls.heat_setpoint_count:1;
    auto tail_controls=controls;
    tail_controls.evaluate_first_quarter_switches=false;
    tail_controls.terminal_min_c=baseline_terminal;
    tail_controls.terminal_value_cap_c=std::max(0.0,
        controls.terminal_value_cap_c-(baseline_terminal-terminal_floor));
    for(size_t target=0;target<targets;++target) {
        const double heat=p.variable_setpoints?controls.heat_setpoints_c[target]:16;
        for(bool heat_first:{false,true}) {
            if(!can_change(initial,heat_first))continue;
            const double first=heat_first?heat:0;
            if(controls.hold_initial_first_quarter_request &&
               (heat_first!=initial.heat_requested ||
                (heat_first && p.variable_setpoints &&
                 std::fabs(first-controls.initial_setpoint_c)>0.001)))continue;
            const double second=heat_first?0:heat;
            for(unsigned minute:switch_minutes) {
                if(controls.cancel_requested && controls.cancel_requested(controls.cancel_context))
                    return interrupted(MpcStatus::Cancelled);
                const auto now=clock(controls.clock_context);
                if(now<started || now-started>=controls.runtime_budget_ms)return best;
                tail_controls.runtime_budget_ms=controls.runtime_budget_ms-static_cast<uint32_t>(now-started);
                const unsigned remaining=slot_minutes-minute;
                if(!p.identified_response && !heat_first && remaining<p.startup_delay_minutes)continue;
                const auto left=request_phase(p,initial,periods[0],first,minute);
                if(!comfortable(left) || !can_change(left.result.next,!heat_first))continue;
                const auto right=request_phase(p,left.result.next,periods[0],second,remaining);
                if(!comfortable(right))continue;
                tail_controls.initial_setpoint_c=second;

                MpcResult trial{};
                trial.final_c=right.result.next.indoor_c;
                trial.minimum_c=right.result.next.indoor_c;
                if(count>1) {
                    trial=optimize_quarters(p,right.result.next,periods+1,count-1,memory_budget_bytes,tail_controls);
                    if(trial.status==MpcStatus::Cancelled)return trial;
                    if(trial.status==MpcStatus::Timeout)return best;
                    if(trial.status!=MpcStatus::Ok)continue;
                }
                if(trial.final_c+1e-8<baseline_terminal)continue;
                for(size_t j=count-1;j>0;--j) {
                    trial.heat_16_c[j]=trial.heat_16_c[j-1];
                    trial.setpoint_c100[j]=trial.setpoint_c100[j-1];
                }
                trial.status=MpcStatus::Ok;
                trial.count=count;
                trial.heat_16_c[0]=heat_first;
                trial.setpoint_c100[0]=static_cast<uint16_t>(std::lround(first*100));
                trial.within_first_quarter={minute,second};
                trial.minimum_c=std::min({trial.minimum_c,left.low_c,right.low_c});
                trial.cost_eur+=left.result.cost_eur+right.result.cost_eur;
                if(trial.cost_eur>baseline_bill+1e-8)continue;
                trial.electric_kwh+=left.result.electric_kwh+right.result.electric_kwh;
                trial.starts+=unsigned(!heat_first || !initial.heat_requested);
                trial.control_penalty+=(1+unsigned(heat_first!=initial.heat_requested))*p.switching_penalty_eur;
                if(p.variable_setpoints && heat_first && initial.heat_requested &&
                   std::abs(controls.initial_setpoint_c-first)>0.001)
                    trial.control_penalty+=controls.setpoint_change_penalty;
                const double difference=objective(trial)-objective(best);
                if(best.status!=MpcStatus::Ok || difference<-1e-8 ||
                   (std::abs(difference)<=1e-8 && trial.starts<best.starts))
                    best=trial;
            }
        }
    }
    return best;
}
MpcResult optimize(const Parameters& p,const State& initial,const Period* periods,size_t count,
                   size_t memory_budget_bytes,const MpcRunControls& controls) {
    if(controls.evaluate_first_quarter_switches)
        return optimize_with_first_quarter_switch(p,initial,periods,count,memory_budget_bytes,controls);
    return optimize_quarters(p,initial,periods,count,memory_budget_bytes,controls);
}
} // namespace enevina::cottage
