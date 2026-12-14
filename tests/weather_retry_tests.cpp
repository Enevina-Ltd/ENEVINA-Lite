#include "firmware/main/weather_retry.hpp"
#include <cassert>
#include <cstdio>
#include <initializer_list>
using namespace enevina_firmware;
int main() {
    WeatherFetchStatus st{};
    constexpr int64_t t=1797108000;
    for(auto r:{WeatherFetchResult::LocalBusy,WeatherFetchResult::LocalLowMemory,WeatherFetchResult::LocalBuffer}) {
        WeatherFetchDiagnostic d{r,0,78712,53236};
        record_weather_attempt(st,d,t);
        assert(st.next_retry_utc==t+60 && st.last_attempt_utc==t);
        assert(st.last.gate_free_internal==78712 && st.last.gate_largest_internal==53236);
    }
    assert(st.local_busy==1 && st.local_low_memory==1 && st.local_buffer==1);
    for(auto r:{WeatherFetchResult::Transport,WeatherFetchResult::Payload,WeatherFetchResult::Http}) {
        record_weather_attempt(st,{r,0,81000,53000},t+60);
        assert(st.next_retry_utc==t+3660);
    }
    record_weather_attempt(st,{WeatherFetchResult::Http,429,81000,53000},t+60);
    assert(st.next_retry_utc==t+7260);
    record_weather_attempt(st,{WeatherFetchResult::Success,304,81000,53000},t+7260);
    assert(st.next_retry_utc==0 && st.local_low_memory==1);
    assert(st.last.http_status==304);
    assert(weather_failure_retry_seconds({WeatherFetchResult::Http,503,0,0})==3600);
    assert(weather_failure_retry_seconds({WeatherFetchResult::Payload,200,0,0})==3600);
    std::puts("PASS weather local admission, upstream backoff, memory diagnostics and success");
}
