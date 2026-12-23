#pragma once

#include "kotone/biquad.hpp"
#include "kotone/dsp_types.hpp"

#include <array>
#include <cstdint>

namespace kotone {

// Shared crossover frequencies (Hz). These MUST match profiler/kotone_profiler/noise.py so that
// learned per-band noise floors align exactly inside the real-time OBS plugin.
constexpr std::array<double, 3> kNoiseCrossoverHz = {250.0, 1000.0, 3500.0};
constexpr double kNoiseFloorMinPow = 1e-9; // -90 dBFS
constexpr double kNoiseFloorMaxPow = 1e-2; // -20 dBFS
constexpr double kNoiseKneeDb = 8.0;

// Precomputed (UI-thread) configuration for NoiseSuppressor; trivially copyable, zero heap.
struct NoiseSuppressorConfig {
    bool enabled = false;
    bool adaptive = true;

    std::array<BiquadCoeffs, 3> lp{};
    std::array<BiquadCoeffs, 3> hp{};
    BiquadCoeffs ap_low{};  // allpass at f2 to phase-align low half (bands 0+1)
    BiquadCoeffs ap_high{}; // allpass at f0 to phase-align high half (bands 2+3)

    std::array<double, kNoiseBandCount> init_floor_pow = {1e-6, 1e-6, 1e-6, 1e-6};
    double max_reduction_db = 0.0;
    double threshold_margin_db = 6.0;
    double speech_voice_snr_db = 12.0;

    double env_attack_coeff = 0.0;
    double env_release_coeff = 0.0;
    double gain_attack_coeff = 0.0;
    double gain_release_coeff = 0.0;
    double floor_down_coeff = 0.0;
    double floor_up_coeff = 0.0;
    double floor_up_max_step = 10.0; // max +10 dB upward adaptation per window

    uint32_t hangover_samples = 4800;
    uint32_t warmup_samples = 1440;
    uint32_t min_track_window_samples = 48000; // 1.0 s minimum-statistics window
};

// Builds a NoiseSuppressorConfig off the audio thread. reduction_scale in [0, 1] scales
// max_reduction_db (e.g. mix and UI slider). input_gain_db shifts learned floor levels because
// this stage runs after Input Trim and HPF.
NoiseSuppressorConfig make_noise_suppressor_config(const NoiseSuppressorParams& params,
                                                   double input_gain_db, double reduction_scale,
                                                   uint32_t sample_rate) noexcept;

// Zero-added-latency, stereo-linked, 4-band Linkwitz-Riley (LR4) ambient noise suppressor.
// Targets steady AC airflow/hiss and PC fan/hum while preserving active speech harmonics.
// All state is fixed-size: process_frame() performs zero allocation, I/O, or locking.
class NoiseSuppressor {
public:
    NoiseSuppressor() noexcept;
    void reset() noexcept;

    // Processes one multi-channel frame in place with zero added latency.
    void process_frame(double* frame, uint32_t num_channels,
                       const NoiseSuppressorConfig& cfg) noexcept;

    double last_band_gain_db(uint32_t band) const noexcept;
    double current_floor_dbfs(uint32_t band) const noexcept;

private:
    struct ChannelCrossover {
        std::array<BiquadState, 2> split1_lp{}; // f1 = 1000 Hz
        std::array<BiquadState, 2> split1_hp{};
        BiquadState align_low_ap{};             // f2 = 3500 Hz
        BiquadState align_high_ap{};            // f0 = 250 Hz
        std::array<BiquadState, 2> split0_lp{}; // f0 = 250 Hz (Band 0)
        std::array<BiquadState, 2> split0_hp{}; // f0 = 250 Hz (Band 1)
        std::array<BiquadState, 2> split2_lp{}; // f2 = 3500 Hz (Band 2)
        std::array<BiquadState, 2> split2_hp{}; // f2 = 3500 Hz (Band 3)

        void reset() noexcept {
            for (auto& s : split1_lp) {
                s.reset();
            }
            for (auto& s : split1_hp) {
                s.reset();
            }
            align_low_ap.reset();
            align_high_ap.reset();
            for (auto& s : split0_lp) {
                s.reset();
            }
            for (auto& s : split0_hp) {
                s.reset();
            }
            for (auto& s : split2_lp) {
                s.reset();
            }
            for (auto& s : split2_hp) {
                s.reset();
            }
        }
    };

    std::array<ChannelCrossover, kMaxChannels> crossovers_{};
    std::array<double, kNoiseBandCount> env_pow_{};
    std::array<double, kNoiseBandCount> floor_pow_{};
    std::array<double, kNoiseBandCount> last_init_floor_pow_{};
    std::array<double, kNoiseBandCount> window_min_pow_{};
    std::array<double, kNoiseBandCount> band_gain_{};
    uint32_t voice_hang_ = 0;
    uint32_t sample_count_ = 0;
    uint32_t window_pos_ = 0;
    bool initialized_ = false;
};

} // namespace kotone
