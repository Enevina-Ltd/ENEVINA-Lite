#pragma once
#include <cstdint>
namespace enevina_firmware {
// Local deferral means no request reached MET Norway. Retry on the existing
// minute worker cadence, not the upstream/network failure backoff.
enum class WeatherFetchResult : uint8_t {
    None, LocalBusy, LocalLowMemory, LocalBuffer, Transport, Http, Payload, Success
};
struct WeatherFetchDiagnostic {
    WeatherFetchResult result=WeatherFetchResult::None;
    int http_status=0;
    uint32_t gate_free_internal=0,gate_largest_internal=0;
};
struct WeatherFetchStatus {
    WeatherFetchDiagnostic last{};
    int64_t last_attempt_utc=0,next_retry_utc=0;
    uint32_t local_busy=0,local_low_memory=0,local_buffer=0;
};
inline const char* weather_fetch_result_name(WeatherFetchResult r) {
    switch(r) {
        case WeatherFetchResult::LocalBusy:return "LOCAL_BUSY";
        case WeatherFetchResult::LocalLowMemory:return "LOCAL_LOW_MEMORY";
        case WeatherFetchResult::LocalBuffer:return "LOCAL_BUFFER";
        case WeatherFetchResult::Transport:return "TRANSPORT";
        case WeatherFetchResult::Http:return "HTTP";
        case WeatherFetchResult::Payload:return "PAYLOAD";
        case WeatherFetchResult::Success:return "SUCCESS";
        default:return "NONE";
    }
}
inline int64_t weather_failure_retry_seconds(WeatherFetchDiagnostic d) {
    if(d.result==WeatherFetchResult::LocalBusy ||
       d.result==WeatherFetchResult::LocalLowMemory ||
       d.result==WeatherFetchResult::LocalBuffer)return 60;
    if(d.result==WeatherFetchResult::Success)return 0;
    return d.http_status==429?7200:3600;
}
inline void record_weather_attempt(WeatherFetchStatus& status,
                                   WeatherFetchDiagnostic d,int64_t now) {
    status.last=d;status.last_attempt_utc=now;
    status.next_retry_utc=d.result==WeatherFetchResult::Success?0:
        now+weather_failure_retry_seconds(d);
    if(d.result==WeatherFetchResult::LocalBusy)++status.local_busy;
    if(d.result==WeatherFetchResult::LocalLowMemory)++status.local_low_memory;
    if(d.result==WeatherFetchResult::LocalBuffer)++status.local_buffer;
}
}
