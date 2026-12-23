#pragma once
// The host's audio: an XAudio2 voice the engine's mix plays through, and XAudio2's reverb run as a processor
#include <cstdint>
#include <memory>

namespace audio {

constexpr uint32_t kOutputRate = 48000;
// the console's master: front left, front right, centre, sub, back left, back right
constexpr uint32_t kChannels = 6;

// false and silent when no device opens
bool OpenOutput();
uint32_t QueuedBuffers();
// interleaved float frames of kChannels, played as the audio output setting says
void Submit(const float* samples, uint32_t frames);
// stereo float frames on the front pair, for game copies of the XAudio HLE that fold to stereo themselves
void SubmitStereo(const float* samples, uint32_t frames);

// the audio output setting, any thread; a change applies at the next submit
constexpr uint32_t kOutputAuto = 0;  // best supported speaker layout
constexpr uint32_t kOutputStereo = 1;
constexpr uint32_t kOutputSurround = 2;
constexpr uint32_t kOutputMono = 3;
constexpr uint32_t kOutputSurround71 = 4;
void SetOutputMode(uint32_t mode);
// the host voice stops, so its queue stops draining and the mixer waits
void SetPaused(bool paused);

// I3DL2 reverb parameters used by the library's older mappings.
struct I3dl2 {
    int32_t room;
    int32_t room_hf;
    float rolloff;
    float decay;
    float decay_hf;
    int32_t reflections;
    float reflections_delay;
    int32_t reverb;
    float reverb_delay;
    float diffusion;
    float density;
    float hf_reference;
};

// Native reverb parameters in host units; defaults match XAudio2's documented defaults.
struct NativeReverb {
    uint32_t reflections_delay = 5;
    uint8_t reverb_delay = 5;
    uint8_t rear_delay = 5;
    uint8_t position_left = 6;
    uint8_t position_right = 6;
    uint8_t position_matrix_left = 27;
    uint8_t position_matrix_right = 27;
    uint8_t early_diffusion = 8;
    uint8_t late_diffusion = 8;
    uint8_t low_eq_gain = 8;
    uint8_t low_eq_cutoff = 4;
    uint8_t high_eq_gain = 8;
    uint8_t high_eq_cutoff = 4;
    float room_filter_freq = 5000;
    float room_filter_main = 0;
    float room_filter_hf = 0;
    float reflections_gain = 0;
    float reverb_gain = 0;
    float decay = 1;
    float density = 100;
    float room_size = 100;
};

class Reverb {
public:
    virtual ~Reverb() = default;
    virtual uint32_t InChannels() const = 0;
    virtual uint32_t OutChannels() const = 0;
    virtual void Set(const I3dl2& p) = 0;
    virtual void Set(const NativeReverb& p) = 0;
    // interleaved float, frames at most what it was made for
    virtual void Process(const float* in, float* out, uint32_t frames) = 0;
};

// a reverb as near the channels in and out as the host's takes; null when none can be made
std::unique_ptr<Reverb> MakeReverb(uint32_t in, uint32_t out, uint32_t frames);

}  // namespace audio
