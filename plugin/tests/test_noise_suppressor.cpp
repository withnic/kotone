#include "test_framework.hpp"

#include "kotone/dsp_engine.hpp"
#include "kotone/noise_suppressor.hpp"
#include "kotone/profile_loader.hpp"

#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace kotone::test {
namespace {

constexpr uint32_t kFs = 48000;

class Lcg {
public:
    explicit Lcg(uint32_t seed) : state_(seed) {}
    double next() {
        state_ = state_ * 1664525u + 1013904223u;
        return (static_cast<double>(state_ >> 8u) / 16777216.0) * 2.0 - 1.0;
    }

private:
    uint32_t state_;
};

double voiced_sample(double t, double f0) {
    double s = 0.0;
    for (int k = 1; static_cast<double>(k) * f0 < 4000.0; ++k) {
        const double kd = static_cast<double>(k);
        s += std::sin(2.0 * kPi * f0 * kd * t + 0.3 * kd) / (kd * kd);
    }
    return s;
}

double rms_db(const std::vector<double>& buf, size_t begin, size_t end) {
    double acc = 0.0;
    for (size_t i = begin; i < end; ++i) {
        acc += buf[i] * buf[i];
    }
    return linear_to_db(std::sqrt(acc / static_cast<double>(end - begin)));
}

std::vector<double> run_ns(const std::vector<double>& in, const NoiseSuppressorConfig& cfg,
                           NoiseSuppressor* out_ns = nullptr) {
    auto local_ns = std::make_unique<NoiseSuppressor>();
    NoiseSuppressor* ns = out_ns != nullptr ? out_ns : local_ns.get();
    ns->reset();
    std::vector<double> out(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        double frame[1] = {in[i]};
        ns->process_frame(frame, 1, cfg);
        out[i] = frame[0];
    }
    return out;
}

NoiseSuppressorParams ns_on(float max_red = 18.0f, bool adaptive = false) {
    NoiseSuppressorParams p;
    p.enabled = true;
    p.adaptive = adaptive;
    p.max_reduction_db = max_red;
    p.threshold_margin_db = 6.0f;
    p.band_floor_dbfs = {-45.0f, -45.0f, -45.0f, -45.0f};
    return p;
}

void test_lr4_flat_summation() {
    NoiseSuppressorParams p = ns_on(0.0f, false);
    const NoiseSuppressorConfig cfg = make_noise_suppressor_config(p, 0.0, 1.0, kFs);

    const std::vector<double> freqs = {100.0, 250.0, 500.0, 1000.0, 2000.0, 3500.0, 5000.0, 8000.0};
    constexpr size_t kN = 12000; // 250 ms
    constexpr size_t kSkip = 4800;

    for (double f : freqs) {
        std::vector<double> in(kN);
        for (size_t i = 0; i < kN; ++i) {
            in[i] = 0.25 * std::sin(2.0 * kPi * f * static_cast<double>(i) / kFs);
        }
        const std::vector<double> out = run_ns(in, cfg);
        const double diff_db = rms_db(out, kSkip, kN) - rms_db(in, kSkip, kN);
        KOTONE_EXPECT_NEAR(diff_db, 0.0, 0.05);
    }
}

void test_ac_and_pc_hum_attenuated() {
    NoiseSuppressorParams p = ns_on(18.0f, false);
    p.band_floor_dbfs = {-38.0f, -42.0f, -44.0f, -44.0f};
    const NoiseSuppressorConfig cfg = make_noise_suppressor_config(p, 0.0, 1.0, kFs);

    constexpr size_t kN = static_cast<size_t>(kFs) * 2;
    Lcg rng(42);
    std::vector<double> in(kN);
    for (size_t i = 0; i < kN; ++i) {
        const double t = static_cast<double>(i) / kFs;
        // PC power hum (120/240 Hz) + broadband AC noise around -42 dBFS
        const double hum =
            0.008 * std::sin(2.0 * kPi * 120.0 * t) + 0.005 * std::sin(2.0 * kPi * 240.0 * t);
        const double ac = 0.007 * rng.next();
        in[i] = hum + ac;
    }

    const std::vector<double> out = run_ns(in, cfg);
    const size_t begin = kFs; // steady state after attack
    const double reduction_db = rms_db(in, begin, kN) - rms_db(out, begin, kN);
    KOTONE_EXPECT_GE(reduction_db, 12.0);
}

void test_speech_preserved_and_silence_reattenuated() {
    NoiseSuppressorParams p = ns_on(18.0f, false);
    p.band_floor_dbfs = {-42.0f, -45.0f, -45.0f, -45.0f};
    const NoiseSuppressorConfig cfg = make_noise_suppressor_config(p, 0.0, 1.0, kFs);

    constexpr size_t kSil = 24000;   // 0.5 s
    constexpr size_t kVoice = 36000; // 0.75 s
    constexpr size_t kN = kSil + kVoice + kSil;
    Lcg rng(99);
    std::vector<double> in(kN);
    for (size_t i = 0; i < kN; ++i) {
        const double t = static_cast<double>(i) / kFs;
        const double noise =
            0.004 * std::sin(2.0 * kPi * 120.0 * t) + 0.004 * rng.next(); // ~ -48 dBFS
        double voice = 0.0;
        if (i >= kSil && i < kSil + kVoice) {
            voice = 0.18 * voiced_sample(t, 160.0); // ~ -21 dBFS
        }
        in[i] = voice + noise;
    }

    const std::vector<double> out = run_ns(in, cfg);

    // Speech region preserved within +-0.5 dB
    const size_t v0 = kSil + 7200;
    const size_t v1 = kSil + kVoice - 2400;
    const double voice_diff_db = rms_db(out, v0, v1) - rms_db(in, v0, v1);
    KOTONE_EXPECT_NEAR(voice_diff_db, 0.0, 0.5);

    // Trailing silence re-attenuated by >= 12 dB
    const size_t s0 = kSil + kVoice + 14400;
    const double sil_red_db = rms_db(in, s0, kN) - rms_db(out, s0, kN);
    KOTONE_EXPECT_GE(sil_red_db, 12.0);
}

void test_adaptive_floor_tracks_noise_up() {
    NoiseSuppressorParams p = ns_on(18.0f, true);
    p.band_floor_dbfs = {-70.0f, -70.0f, -70.0f, -70.0f}; // cold start far below noise
    const NoiseSuppressorConfig cfg = make_noise_suppressor_config(p, 0.0, 1.0, kFs);

    // 10 seconds of steady -42 dBFS broadband + 120 Hz hum noise
    constexpr size_t kN = static_cast<size_t>(kFs) * 10;
    Lcg rng(123);
    std::vector<double> in(kN);
    for (size_t i = 0; i < kN; ++i) {
        const double t = static_cast<double>(i) / kFs;
        in[i] = 0.008 * std::sin(2.0 * kPi * 120.0 * t) + 0.009 * rng.next();
    }

    auto ns = std::make_unique<NoiseSuppressor>();
    run_ns(in, cfg, ns.get());

    // Low band floor must adapt upward substantially from -70 dBFS toward the actual noise level
    const double adapted_low_db = ns->current_floor_dbfs(0);
    KOTONE_EXPECT_GE(adapted_low_db, -55.0);
    KOTONE_EXPECT_LE(adapted_low_db, -30.0);
}

void test_input_gain_amount_and_mix_scaling() {
    NoiseSuppressorParams p = ns_on(20.0f, false);
    p.band_floor_dbfs = {-50.0f, -52.0f, -54.0f, -56.0f};

    // Learned floor shifts by input_gain_db (+10 dB -> -40 dBFS in band 0)
    const NoiseSuppressorConfig shifted = make_noise_suppressor_config(p, 10.0, 1.0, kFs);
    KOTONE_EXPECT_NEAR(10.0 * std::log10(shifted.init_floor_pow[0]), -40.0, 1e-6);

    // Engine scaling by mix_percent and noise_suppression_amount_percent
    VoiceProfile prof = make_default_neutral_profile();
    prof.dsp_params.noise_suppressor = p;

    UiOverrides ov = prof.ui_overrides;
    ov.mix_percent = 50.0f;
    ov.noise_suppression_amount_percent = 80.0f;
    const DspConfigSnapshot snap = build_dsp_snapshot(prof, ov, kFs);
    KOTONE_EXPECT_NEAR(snap.effective_params.noise_suppressor.max_reduction_db, 8.0, 1e-4);
    KOTONE_EXPECT_NEAR(snap.noise_suppressor.max_reduction_db, 8.0, 1e-4);
    KOTONE_EXPECT_TRUE(snap.noise_suppressor.enabled);

    ov.noise_suppression_amount_percent = 0.0f;
    const DspConfigSnapshot zero_snap = build_dsp_snapshot(prof, ov, kFs);
    KOTONE_EXPECT_NEAR(zero_snap.noise_suppressor.max_reduction_db, 0.0, 1e-4);
}

void test_json_compat_roundtrip_and_clamp() {
    // 1.0.0 and 1.1.0 profiles without noise_suppressor keep it disabled
    for (const char* ver : {"1.0.0", "1.1.0"}) {
        const std::string legacy = std::string("{ \"schema_version\": \"") + ver +
                                   "\", \"profile_name\": \"旧\", \"dsp_params\": {} }";
        const ProfileLoadResult old_res = parse_profile_json(legacy, "fallback", kFs);
        KOTONE_EXPECT_TRUE(old_res.error == ErrorCode::Ok);
        KOTONE_EXPECT_FALSE(old_res.profile.dsp_params.noise_suppressor.enabled);
        KOTONE_EXPECT_NEAR(old_res.profile.ui_overrides.noise_suppression_amount_percent, 100.0,
                           1e-6);
    }

    // 1.2.0 round-trip
    VoiceProfile p = make_default_neutral_profile();
    p.profile_name = "エアコン対策";
    p.dsp_params.noise_suppressor.enabled = true;
    p.dsp_params.noise_suppressor.adaptive = false;
    p.dsp_params.noise_suppressor.max_reduction_db = 21.5f;
    p.dsp_params.noise_suppressor.threshold_margin_db = 7.5f;
    p.dsp_params.noise_suppressor.attack_ms = 75.0f;
    p.dsp_params.noise_suppressor.release_ms = 12.0f;
    p.dsp_params.noise_suppressor.hangover_ms = 140.0f;
    p.dsp_params.noise_suppressor.band_floor_dbfs = {-48.0f, -52.5f, -56.0f, -61.5f};
    p.ui_overrides.noise_suppression_amount_percent = 70.0f;

    const std::string json = serialize_profile_json(p);
    const ProfileLoadResult res = parse_profile_json(json, "fallback", kFs);
    KOTONE_EXPECT_TRUE(res.error == ErrorCode::Ok);
    KOTONE_EXPECT_EQ(res.profile.schema_version, std::string("1.2.0"));
    const NoiseSuppressorParams& q = res.profile.dsp_params.noise_suppressor;
    KOTONE_EXPECT_TRUE(q.enabled);
    KOTONE_EXPECT_FALSE(q.adaptive);
    KOTONE_EXPECT_NEAR(q.max_reduction_db, 21.5, 1e-4);
    KOTONE_EXPECT_NEAR(q.threshold_margin_db, 7.5, 1e-4);
    KOTONE_EXPECT_NEAR(q.attack_ms, 75.0, 1e-4);
    KOTONE_EXPECT_NEAR(q.release_ms, 12.0, 1e-4);
    KOTONE_EXPECT_NEAR(q.hangover_ms, 140.0, 1e-4);
    KOTONE_EXPECT_NEAR(q.band_floor_dbfs[0], -48.0, 1e-4);
    KOTONE_EXPECT_NEAR(q.band_floor_dbfs[1], -52.5, 1e-4);
    KOTONE_EXPECT_NEAR(q.band_floor_dbfs[2], -56.0, 1e-4);
    KOTONE_EXPECT_NEAR(q.band_floor_dbfs[3], -61.5, 1e-4);
    KOTONE_EXPECT_NEAR(res.profile.ui_overrides.noise_suppression_amount_percent, 70.0, 1e-4);

    // Out-of-range values clamped
    const std::string wild =
        "{ \"schema_version\": \"1.2.0\", \"profile_name\": \"w\", \"dsp_params\": {"
        " \"noise_suppressor\": { \"enabled\": true, \"max_reduction_db\": 99,"
        " \"threshold_margin_db\": -5, \"attack_ms\": 1, \"release_ms\": 500,"
        " \"hangover_ms\": 999, \"band_floor_dbfs\": [-120, -5, -50, -60] } },"
        " \"ui_overrides\": { \"noise_suppression_amount_percent\": 200 } }";
    const ProfileLoadResult w = parse_profile_json(wild, "fallback", kFs);
    KOTONE_EXPECT_TRUE(w.error == ErrorCode::Ok);
    const NoiseSuppressorParams& wc = w.profile.dsp_params.noise_suppressor;
    KOTONE_EXPECT_NEAR(wc.max_reduction_db, 36.0, 1e-4);
    KOTONE_EXPECT_NEAR(wc.threshold_margin_db, 0.0, 1e-4);
    KOTONE_EXPECT_NEAR(wc.attack_ms, 5.0, 1e-4);
    KOTONE_EXPECT_NEAR(wc.release_ms, 100.0, 1e-4);
    KOTONE_EXPECT_NEAR(wc.hangover_ms, 500.0, 1e-4);
    KOTONE_EXPECT_NEAR(wc.band_floor_dbfs[0], -90.0, 1e-4);
    KOTONE_EXPECT_NEAR(wc.band_floor_dbfs[1], -20.0, 1e-4);
    KOTONE_EXPECT_NEAR(w.profile.ui_overrides.noise_suppression_amount_percent, 100.0, 1e-4);
}

void test_engine_finite_at_all_sample_rates() {
    VoiceProfile p = make_default_neutral_profile();
    p.dsp_params.noise_suppressor = ns_on(18.0f, true);
    for (uint32_t fs : {8000u, 44100u, 48000u, 96000u, 192000u}) {
        auto engine = std::make_unique<DspEngine>(fs);
        KOTONE_EXPECT_TRUE(engine->apply_profile(p));
        Lcg rng(fs + 7);
        std::vector<float> l(fs / 2);
        std::vector<float> r(fs / 2);
        for (size_t i = 0; i < l.size(); ++i) {
            const double v = 0.08 * rng.next();
            l[i] = static_cast<float>(v);
            r[i] = static_cast<float>(-v);
        }
        float* chans[2] = {l.data(), r.data()};
        engine->process(chans, 2, static_cast<uint32_t>(l.size()));
        bool finite = true;
        for (size_t i = 0; i < l.size(); ++i) {
            finite = finite && std::isfinite(l[i]) && std::isfinite(r[i]);
        }
        KOTONE_EXPECT_TRUE(finite);
        KOTONE_EXPECT_EQ(engine->non_finite_count(), static_cast<uint64_t>(0));
    }
}

} // namespace

void run_noise_suppressor_tests(int& passed, int& failed) {
    run_case("noise_suppressor_lr4_flat_summation", test_lr4_flat_summation, passed, failed);
    run_case("noise_suppressor_ac_and_pc_hum_attenuated", test_ac_and_pc_hum_attenuated, passed,
             failed);
    run_case("noise_suppressor_speech_preserved_and_silence_reattenuated",
             test_speech_preserved_and_silence_reattenuated, passed, failed);
    run_case("noise_suppressor_adaptive_floor_tracks_noise_up", test_adaptive_floor_tracks_noise_up,
             passed, failed);
    run_case("noise_suppressor_input_gain_amount_and_mix_scaling",
             test_input_gain_amount_and_mix_scaling, passed, failed);
    run_case("noise_suppressor_json_compat_roundtrip_and_clamp",
             test_json_compat_roundtrip_and_clamp, passed, failed);
    run_case("noise_suppressor_engine_finite_at_all_sample_rates",
             test_engine_finite_at_all_sample_rates, passed, failed);
}

} // namespace kotone::test
