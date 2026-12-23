#pragma once
// Keep the XDK-facing API and reverb units identical on both hosts.
#include "runtime/audio/xaudio2.h"

namespace audio {

constexpr uint32_t kOutputMax = kOutputSurround71;
struct OutputStatus {
    uint32_t requested_mode = kOutputAuto;
    uint32_t active_mode = kOutputStereo;
    uint32_t device_channels = 0;
    uint32_t device_mask = 0;
    bool ready = false;
    bool expanded = false; // 5.1 source routed to a 7.1 endpoint, not discrete 7.1 source content
    bool fallback = false;
    bool pending = false;
    int32_t error = 0; // last output configuration/submit failure, HRESULT; zero on success
};
OutputStatus GetOutputStatus();

}  // namespace audio
