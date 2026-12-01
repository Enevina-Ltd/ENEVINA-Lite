#pragma once
#include <cstdint>
#include <esp_timer.h>

namespace enevina {struct PumpRoomState;}
void cottage_record_learning_request(const enevina::PumpRoomState& sample);

// Expand the adapter's Arduino millis() receipt across the 32-bit wrap.
// A receipt is passed only after the adapter's own freshness check.
inline uint64_t cottage_request_receipt_ms(uint32_t receipt) {
    const auto now=static_cast<uint64_t>(esp_timer_get_time()/1000);
    return now-static_cast<uint32_t>(static_cast<uint32_t>(now)-receipt);
}
