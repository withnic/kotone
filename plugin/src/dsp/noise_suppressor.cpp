#include "kotone/noise_suppressor.hpp"

#include <algorithm>
#include <cmath>

namespace kotone {
namespace {

constexpr double kButterworthQ = 0.7071067811865476;

double tc_coeff(double ms, double fs) noexcept {
    if (!std::isfinite(ms) || ms <= 0.0) {
        return 0.0;
    }
    return std::exp(-1.0 / (fs * ms * 0.001));
}

uint32_t ms_to_samples(double ms, double fs) noexcept {
    const double v = std::round(ms * 0.001 * fs);
    if (!std::isfinite(v) || v < 0.0) {
        return 0;
    }
    return static_cast<uint32_t>(std::min(v, 1048576.0));
}

double clamp_scale(double s) noexcept {
    if (!std::isfinite(s)) {
        return 1.0;
    }
    return std::clamp(s, 0.0, 1.0);
}

double non_negative_finite(double v) noexcept {
    return (std::isfinite(v) && v > 0.0) ? v : 0.0;
}

double smoothstep(double t) noexcept {
    const double x = std::clamp(t, 0.0, 1.0);
    return x * x * (3.0 - 2.0 * x);
}

} // namespace

NoiseSuppressorConfig make_noise_suppressor_config(const NoiseSuppressorParams& params,
                                                   double input_gain_db, double reduction_scale,
                                                   uint32_t sample_rate) noexcept {
    const double fs = static_cast<double>(sanitize_sample_rate(sample_rate));
    const double gain_db = std::isfinite(input_gain_db) ? input_gain_db : 0.0;
    const double max_fc = fs * 0.4;

    NoiseSuppressorConfig c;
    c.enabled = params.enabled;
    c.adaptive = params.adaptive;

    const double f0 = std::clamp(kNoiseCrossoverHz[0], 20.0, max_fc);
    const double f1 = std::clamp(kNoiseCrossoverHz[1], 20.0, max_fc);
    const double f2 = std::clamp(kNoiseCrossoverHz[2], 20.0, max_fc);
    const std::array<double, 3> freqs = {f0, f1, f2};

    for (size_t i = 0; i < 3; ++i) {
        c.lp[i] = BiquadCoeffs::lowpass(fs, freqs[i], kButterworthQ);
        c.hp[i] = BiquadCoeffs::highpass(fs, freqs[i], kButterworthQ);
    }
    c.ap_low = BiquadCoeffs::allpass(fs, f2, kButterworthQ);
    c.ap_high = BiquadCoeffs::allpass(fs, f0, kButterworthQ);

    for (uint32_t k = 0; k < kNoiseBandCount; ++k) {
        const double floor_db =
            std::clamp(static_cast<double>(params.band_floor_dbfs[k]) + gain_db, -140.0, 0.0);
        const double floor_pow = std::pow(10.0, floor_db / 10.0);
        c.init_floor_pow[k] = std::clamp(floor_pow, kNoiseFloorMinPow, kNoiseFloorMaxPow);
    }

    const double raw_red =
        std::isfinite(params.max_reduction_db) ? static_cast<double>(params.max_reduction_db) : 0.0;
    c.max_reduction_db = std::clamp(raw_red * clamp_scale(reduction_scale), 0.0, 36.0);
    c.threshold_margin_db = std::clamp(std::isfinite(params.threshold_margin_db)
                                           ? static_cast<double>(params.threshold_margin_db)
                                           : 6.0,
                                       0.0, 24.0);
    c.speech_voice_snr_db = c.threshold_margin_db + 6.0;

    c.env_attack_coeff = tc_coeff(5.0, fs);
    c.env_release_coeff = tc_coeff(30.0, fs);
    c.gain_attack_coeff = tc_coeff(static_cast<double>(params.attack_ms), fs);
    c.gain_release_coeff = tc_coeff(static_cast<double>(params.release_ms), fs);
    c.floor_down_coeff = tc_coeff(150.0, fs);
    c.floor_up_coeff = tc_coeff(4000.0, fs);
    c.floor_up_max_step = 10.0; // +10 dB max per minimum-tracking window

    c.hangover_samples = ms_to_samples(static_cast<double>(params.hangover_ms), fs);
    c.warmup_samples = ms_to_samples(30.0, fs);
    c.min_track_window_samples = std::max<uint32_t>(1u, ms_to_samples(1000.0, fs));

    return c;
}

NoiseSuppressor::NoiseSuppressor() noexcept {
    reset();
}

void NoiseSuppressor::reset() noexcept {
    for (auto& xo : crossovers_) {
        xo.reset();
    }
    env_pow_.fill(0.0);
    floor_pow_.fill(1e-6);
    last_init_floor_pow_.fill(0.0);
    window_min_pow_.fill(kNoiseFloorMaxPow);
    band_gain_.fill(1.0);
    voice_hang_ = 0;
    sample_count_ = 0;
    window_pos_ = 0;
    initialized_ = false;
}

void NoiseSuppressor::process_frame(double* frame, uint32_t num_channels,
                                    const NoiseSuppressorConfig& cfg) noexcept {
    if (!cfg.enabled || frame == nullptr) {
        return;
    }

    const uint32_t ch_count = std::min(num_channels, kMaxChannels);
    if (ch_count == 0) {
        return;
    }

    bool floor_seed_changed = !initialized_;
    for (uint32_t k = 0; k < kNoiseBandCount; ++k) {
        if (std::abs(cfg.init_floor_pow[k] - last_init_floor_pow_[k]) > 1e-12) {
            floor_seed_changed = true;
            break;
        }
    }
    if (floor_seed_changed || !cfg.adaptive) {
        for (uint32_t k = 0; k < kNoiseBandCount; ++k) {
            floor_pow_[k] = cfg.init_floor_pow[k];
            last_init_floor_pow_[k] = cfg.init_floor_pow[k];
        }
        if (floor_seed_changed) {
            window_min_pow_.fill(kNoiseFloorMaxPow);
            sample_count_ = 0;
            window_pos_ = 0;
            initialized_ = true;
        }
    }

    // 1. Split every active channel into 4 phase-aligned LR4 bands
    std::array<std::array<double, kNoiseBandCount>, kMaxChannels> bands{};
    std::array<double, kNoiseBandCount> mono_band{};

    for (uint32_t ch = 0; ch < ch_count; ++ch) {
        const double x = std::isfinite(frame[ch]) ? frame[ch] : 0.0;
        ChannelCrossover& xo = crossovers_[ch];

        // Split 1 @ f1 (1000 Hz)
        double low_half = xo.split1_lp[0].process(x, cfg.lp[1]);
        low_half = xo.split1_lp[1].process(low_half, cfg.lp[1]);

        double high_half = xo.split1_hp[0].process(x, cfg.hp[1]);
        high_half = xo.split1_hp[1].process(high_half, cfg.hp[1]);

        // Phase alignment allpass filters for exact 0 dB flat summation
        low_half = xo.align_low_ap.process(low_half, cfg.ap_low);
        high_half = xo.align_high_ap.process(high_half, cfg.ap_high);

        // Split 0 @ f0 (250 Hz) -> Band 0, Band 1
        double b0 = xo.split0_lp[0].process(low_half, cfg.lp[0]);
        b0 = xo.split0_lp[1].process(b0, cfg.lp[0]);
        double b1 = xo.split0_hp[0].process(low_half, cfg.hp[0]);
        b1 = xo.split0_hp[1].process(b1, cfg.hp[0]);

        // Split 2 @ f2 (3500 Hz) -> Band 2, Band 3
        double b2 = xo.split2_lp[0].process(high_half, cfg.lp[2]);
        b2 = xo.split2_lp[1].process(b2, cfg.lp[2]);
        double b3 = xo.split2_hp[0].process(high_half, cfg.hp[2]);
        b3 = xo.split2_hp[1].process(b3, cfg.hp[2]);

        bands[ch][0] = b0;
        bands[ch][1] = b1;
        bands[ch][2] = b2;
        bands[ch][3] = b3;

        for (uint32_t k = 0; k < kNoiseBandCount; ++k) {
            mono_band[k] += bands[ch][k];
        }
    }

    const double inv_ch = 1.0 / static_cast<double>(ch_count);
    std::array<double, kNoiseBandCount> snr_db{};

    // 2. Stereo-linked envelope tracking and adaptive noise floor estimation
    for (uint32_t k = 0; k < kNoiseBandCount; ++k) {
        const double m = mono_band[k] * inv_ch;
        const double p = non_negative_finite(m * m);

        const double env_coeff = (p > env_pow_[k]) ? cfg.env_attack_coeff : cfg.env_release_coeff;
        env_pow_[k] = non_negative_finite(env_coeff * env_pow_[k] + (1.0 - env_coeff) * p);

        if (cfg.adaptive && sample_count_ >= cfg.warmup_samples) {
            if (env_pow_[k] < floor_pow_[k]) {
                floor_pow_[k] = cfg.floor_down_coeff * floor_pow_[k] +
                                (1.0 - cfg.floor_down_coeff) * env_pow_[k];
            } else if (env_pow_[k] < floor_pow_[k] * 4.0 || voice_hang_ == 0) {
                floor_pow_[k] =
                    cfg.floor_up_coeff * floor_pow_[k] + (1.0 - cfg.floor_up_coeff) * env_pow_[k];
            }
            if (env_pow_[k] < window_min_pow_[k]) {
                window_min_pow_[k] = env_pow_[k];
            }
            floor_pow_[k] = std::clamp(floor_pow_[k], kNoiseFloorMinPow, kNoiseFloorMaxPow);
        }

        const double env_safe = std::max(env_pow_[k], 1e-18);
        const double flr_safe = std::max(floor_pow_[k], 1e-18);
        snr_db[k] = 10.0 * std::log10(env_safe / flr_safe);
    }

    if (sample_count_ < cfg.warmup_samples) {
        ++sample_count_;
    } else if (cfg.adaptive) {
        // Periodic minimum-statistics update prevents deadlock when steady noise starts
        // far above the initial floor (e.g. AC turns on or cold-start profile).
        ++window_pos_;
        if (window_pos_ >= cfg.min_track_window_samples) {
            window_pos_ = 0;
            for (uint32_t k = 0; k < kNoiseBandCount; ++k) {
                if (window_min_pow_[k] > floor_pow_[k]) {
                    const double target =
                        std::min(window_min_pow_[k], floor_pow_[k] * cfg.floor_up_max_step);
                    floor_pow_[k] = std::clamp(target, kNoiseFloorMinPow, kNoiseFloorMaxPow);
                }
                window_min_pow_[k] = kNoiseFloorMaxPow;
            }
        }
    }

    // 3. Mid-band voice activity coupling (protects vocal harmonics during speech)
    if (snr_db[1] > cfg.speech_voice_snr_db || snr_db[2] > cfg.speech_voice_snr_db) {
        voice_hang_ = cfg.hangover_samples;
    } else if (voice_hang_ > 0) {
        --voice_hang_;
    }

    const double band_max_red =
        (voice_hang_ > 0) ? (cfg.max_reduction_db * 0.65) : cfg.max_reduction_db;
    const double hi = cfg.threshold_margin_db + 0.5 * kNoiseKneeDb;
    const double lo = cfg.threshold_margin_db - 0.5 * kNoiseKneeDb;

    // 4. Smooth soft-knee per-band gain computation
    for (uint32_t k = 0; k < kNoiseBandCount; ++k) {
        double red_db = 0.0;
        if (band_max_red > 1e-6) {
            if (snr_db[k] >= hi) {
                red_db = 0.0;
            } else if (snr_db[k] <= lo) {
                red_db = band_max_red;
            } else {
                const double t = (hi - snr_db[k]) / kNoiseKneeDb;
                red_db = band_max_red * smoothstep(t);
            }
        }

        const double target_gain = db_to_linear(-red_db);
        const double gain_coeff =
            (target_gain < band_gain_[k]) ? cfg.gain_attack_coeff : cfg.gain_release_coeff;
        band_gain_[k] = gain_coeff * band_gain_[k] + (1.0 - gain_coeff) * target_gain;
        if (!std::isfinite(band_gain_[k])) {
            band_gain_[k] = 1.0;
        }
    }

    // 5. Reconstruct each channel
    for (uint32_t ch = 0; ch < ch_count; ++ch) {
        double sum = 0.0;
        for (uint32_t k = 0; k < kNoiseBandCount; ++k) {
            sum += bands[ch][k] * band_gain_[k];
        }
        frame[ch] = std::isfinite(sum) ? sum : 0.0;
    }
}

double NoiseSuppressor::last_band_gain_db(uint32_t band) const noexcept {
    if (band >= kNoiseBandCount) {
        return 0.0;
    }
    return linear_to_db(band_gain_[band]);
}

double NoiseSuppressor::current_floor_dbfs(uint32_t band) const noexcept {
    if (band >= kNoiseBandCount) {
        return -90.0;
    }
    return 10.0 * std::log10(std::max(floor_pow_[band], 1e-18));
}

} // namespace kotone
