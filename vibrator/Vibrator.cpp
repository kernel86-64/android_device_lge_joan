/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Pixel-grade Vibrator HAL for the LG V30 (joan) over Dongwoon DW7800 LRA.
 *
 * Synthesizes 8 kHz signed 8-bit PCM LRA waveforms (145 Hz resonance, Q=2.0)
 * with phase-continuous frequency/amplitude envelopes and phase-inverted
 * active braking, streamed directly to /dev/dw7800_vib. Supports:
 *   - Predefined effects (CLICK, DOUBLE_CLICK, TICK, TEXTURE_TICK, HEAVY_CLICK,
 *     THUD, POP)
 *   - Composition primitives (NOOP, CLICK, THUD, SPIN, QUICK_RISE, SLOW_RISE,
 *     QUICK_FALL, LIGHT_TICK, LOW_TICK) for Circle to Search, Material 3, etc.
 *   - PWLE v1 (composePwle) and PWLE v2 (composePwleV2)
 *   - Live amplitude control (setAmplitude) and external audio-coupled gating
 *   - Graceful fallback to FF_RUMBLE (/dev/input/eventX) if /dev/dw7800_vib
 *     is unavailable.
 */

#define LOG_TAG "vibrator.joan"

#include <aidl/android/hardware/vibrator/BnVibrator.h>
#include <android-base/logging.h>
#include <android-base/unique_fd.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace aidl::android::hardware::vibrator {

using ::android::base::unique_fd;

static constexpr char kDeviceName[] = "dw7800-haptics";
static constexpr char kVibDevPath[] = "/dev/dw7800_vib";
static constexpr char kExtCtrlPath[] =
        "/sys/devices/platform/soc@0/c175000.i2c/i2c-2/2-0059/misc/dw7800_haptics/external_control";

#define DW7800_VIB_IOC_STOP _IO('D', 1)

static constexpr int32_t kSampleRate = 8000;
static constexpr int32_t kSamplesPerMs = kSampleRate / 1000;  // 8
static constexpr float kResonantFreqHz = 145.0f;
static constexpr float kQFactor = 2.0f;
static constexpr float kFreqMinHz = 80.0f;
static constexpr float kFreqMaxHz = 220.0f;
static constexpr float kFreqResolutionHz = 5.0f;
static constexpr float kPeakAccelGs = 2.0f;
static constexpr float kTwoPi = 6.28318530717958647692f;

static constexpr int32_t kCompositionDelayMaxMs = 1000;
static constexpr int32_t kCompositionSizeMax = 128;
static constexpr int32_t kPwleDurationMinMs = 5;
static constexpr int32_t kPwleDurationMaxMs = 1000;
static constexpr int32_t kPwleSizeMax = 16;

// Primitive durations in milliseconds (tuned to match Pixel LRA timing)
static constexpr int32_t kDurClickMs = 12;
static constexpr int32_t kDurThudMs = 28;
static constexpr int32_t kDurSpinMs = 133;
static constexpr int32_t kDurQuickRiseMs = 150;
static constexpr int32_t kDurSlowRiseMs = 500;
static constexpr int32_t kDurQuickFallMs = 100;
static constexpr int32_t kDurLightTickMs = 10;
static constexpr int32_t kDurLowTickMs = 12;

#define UNSUPPORTED \
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION)

static inline int8_t clampSample(float v) {
    int32_t s = static_cast<int32_t>(std::lround(v * 127.0f));
    if (s > 127) s = 127;
    if (s < -127) s = -127;
    return static_cast<int8_t>(s);
}

// Lorentzian LRA response normalized to 1.0 at kResonantFreqHz.
static float lraNormalizedResponse(float freqHz) {
    float r = freqHz / kResonantFreqHz;
    float a = 1.0f - r * r;
    float b = r / kQFactor;
    float mag = 1.0f / std::sqrt(a * a + b * b);
    // At r = 1, mag == QFactor. Normalize to 1.0 at resonance.
    return std::clamp(mag / kQFactor, 0.15f, 1.0f);
}

// Append a crisp LRA transient: activeCycles cycles at freqHz with active
// phase-inverted braking over brakeCycles cycles.
static void appendCrispPulse(std::vector<int8_t>& out, float freqHz, float amplitude,
                             float activeCycles, float brakeCycles, float brakeGain) {
    const int32_t activeSamples =
            std::max<int32_t>(1, static_cast<int32_t>(std::lround(activeCycles * kSampleRate / freqHz)));
    const int32_t brakeSamples =
            std::max<int32_t>(0, static_cast<int32_t>(std::lround(brakeCycles * kSampleRate / freqHz)));
    const float phaseStep = kTwoPi * freqHz / kSampleRate;

    double phase = 0.0;
    for (int32_t i = 0; i < activeSamples; ++i) {
        float env = 1.0f;
        // Soft 1.5 ms attack ramp avoids mechanical click on coil energize
        if (i < 12) {
            env = static_cast<float>(i + 1) / 12.0f;
        }
        out.push_back(clampSample(amplitude * env * std::sin(static_cast<float>(phase))));
        phase += phaseStep;
    }

    // Phase-inverted active brake (180 deg shift) to arrest LRA ringing
    for (int32_t i = 0; i < brakeSamples; ++i) {
        float t = static_cast<float>(i) / static_cast<float>(std::max<int32_t>(1, brakeSamples));
        float env = (1.0f - t) * brakeGain;
        out.push_back(clampSample(-amplitude * env * std::sin(static_cast<float>(phase))));
        phase += phaseStep;
    }
}

// Append a phase-continuous frequency/amplitude sweep with optional braking tail.
static void appendSweep(std::vector<int8_t>& out, int32_t durationMs, float startFreqHz,
                        float endFreqHz, float startAmp, float endAmp, float curveExp,
                        bool addBrake, double& phase) {
    const int32_t totalSamples = durationMs * kSamplesPerMs;
    const int32_t brakeSamples = addBrake ? 28 : 0;  // ~3.5 ms (0.5 cycle @ 145 Hz)
    const int32_t bodySamples = std::max<int32_t>(0, totalSamples - brakeSamples);

    for (int32_t i = 0; i < bodySamples; ++i) {
        float t = bodySamples > 1
                          ? static_cast<float>(i) / static_cast<float>(bodySamples - 1)
                          : 1.0f;
        float shaped = (curveExp == 1.0f) ? t : std::pow(t, curveExp);
        float freq = startFreqHz + (endFreqHz - startFreqHz) * shaped;
        float amp = startAmp + (endAmp - startAmp) * shaped;
        out.push_back(clampSample(amp * std::sin(static_cast<float>(phase))));
        phase += kTwoPi * freq / kSampleRate;
    }

    if (brakeSamples > 0) {
        const float brakeStep = kTwoPi * endFreqHz / kSampleRate;
        for (int32_t i = 0; i < brakeSamples; ++i) {
            float t = static_cast<float>(i) / static_cast<float>(brakeSamples);
            float env = endAmp * 0.45f * (1.0f - t);
            out.push_back(clampSample(-env * std::sin(static_cast<float>(phase))));
            phase += brakeStep;
        }
    }
}

static void padOrTrimToMs(std::vector<int8_t>& buf, size_t startOffset, int32_t targetMs) {
    const size_t targetSize = startOffset + static_cast<size_t>(targetMs * kSamplesPerMs);
    if (buf.size() < targetSize) {
        buf.resize(targetSize, 0);
    } else if (buf.size() > targetSize) {
        buf.resize(targetSize);
    }
}

static bool synthesizePrimitive(CompositePrimitive primitive, float scale,
                                std::vector<int8_t>& out) {
    const size_t start = out.size();
    // Keep very low scales gently perceptible on LRA (per AIDL spec: 0.0 is
    // minimum "feelable" amplitude when scale > 0).
    const float amp = (scale <= 0.0f) ? 0.0f : std::clamp(0.15f + 0.85f * scale, 0.0f, 1.0f);
    double phase = 0.0;

    switch (primitive) {
        case CompositePrimitive::NOOP:
            return true;

        case CompositePrimitive::CLICK:
            appendCrispPulse(out, 145.0f, amp, 1.35f, 0.45f, 0.50f);
            padOrTrimToMs(out, start, kDurClickMs);
            return true;

        case CompositePrimitive::THUD:
            appendSweep(out, kDurThudMs, 122.0f, 96.0f, amp, amp * 0.10f, 0.75f, true, phase);
            padOrTrimToMs(out, start, kDurThudMs);
            return true;

        case CompositePrimitive::SPIN: {
            // Pixel-style dual rotating momentum swells (60 ms + 13 ms gap + 60 ms)
            appendSweep(out, 30, 125.0f, 155.0f, amp * 0.25f, amp * 0.90f, 1.3f, false, phase);
            appendSweep(out, 30, 155.0f, 130.0f, amp * 0.90f, amp * 0.20f, 0.9f, false, phase);
            out.resize(out.size() + 13 * kSamplesPerMs, 0);
            phase = 0.0;
            appendSweep(out, 30, 130.0f, 160.0f, amp * 0.30f, amp * 1.00f, 1.3f, false, phase);
            appendSweep(out, 30, 160.0f, 125.0f, amp * 1.00f, amp * 0.10f, 0.8f, true, phase);
            padOrTrimToMs(out, start, kDurSpinMs);
            return true;
        }

        case CompositePrimitive::QUICK_RISE:
            appendSweep(out, kDurQuickRiseMs, 115.0f, 158.0f, amp * 0.10f, amp, 1.6f, true, phase);
            padOrTrimToMs(out, start, kDurQuickRiseMs);
            return true;

        case CompositePrimitive::SLOW_RISE:
            // Signature smooth crescendo (Circle to Search / Assistant long-press)
            appendSweep(out, kDurSlowRiseMs, 105.0f, 160.0f, amp * 0.06f, amp, 1.85f, true, phase);
            padOrTrimToMs(out, start, kDurSlowRiseMs);
            return true;

        case CompositePrimitive::QUICK_FALL:
            appendSweep(out, kDurQuickFallMs, 158.0f, 108.0f, amp, amp * 0.06f, 0.7f, true, phase);
            padOrTrimToMs(out, start, kDurQuickFallMs);
            return true;

        case CompositePrimitive::LIGHT_TICK:
            appendCrispPulse(out, 155.0f, amp * 0.72f, 1.0f, 0.40f, 0.45f);
            padOrTrimToMs(out, start, kDurLightTickMs);
            return true;

        case CompositePrimitive::LOW_TICK:
            appendCrispPulse(out, 118.0f, amp * 0.78f, 1.15f, 0.45f, 0.45f);
            padOrTrimToMs(out, start, kDurLowTickMs);
            return true;

        default:
            return false;
    }
}

static bool getPrimitiveDurationMs(CompositePrimitive primitive, int32_t* outMs) {
    switch (primitive) {
        case CompositePrimitive::NOOP:
            *outMs = 0;
            return true;
        case CompositePrimitive::CLICK:
            *outMs = kDurClickMs;
            return true;
        case CompositePrimitive::THUD:
            *outMs = kDurThudMs;
            return true;
        case CompositePrimitive::SPIN:
            *outMs = kDurSpinMs;
            return true;
        case CompositePrimitive::QUICK_RISE:
            *outMs = kDurQuickRiseMs;
            return true;
        case CompositePrimitive::SLOW_RISE:
            *outMs = kDurSlowRiseMs;
            return true;
        case CompositePrimitive::QUICK_FALL:
            *outMs = kDurQuickFallMs;
            return true;
        case CompositePrimitive::LIGHT_TICK:
            *outMs = kDurLightTickMs;
            return true;
        case CompositePrimitive::LOW_TICK:
            *outMs = kDurLowTickMs;
            return true;
        default:
            return false;
    }
}

class Vibrator : public BnVibrator {
  public:
    Vibrator() {
        mFd = openInputDevice();
        mVibFd = openVibDevice();
        mWorkerThread = std::thread([this] { workerLoop(); });
    }

    ~Vibrator() override {
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mShutdown = true;
            cancelActiveLocked();
        }
        mCv.notify_all();
        if (mWorkerThread.joinable()) {
            mWorkerThread.join();
        }
    }

    ndk::ScopedAStatus getCapabilities(int32_t* caps) override {
        int32_t base = IVibrator::CAP_ON_CALLBACK | IVibrator::CAP_PERFORM_CALLBACK |
                       IVibrator::CAP_AMPLITUDE_CONTROL | IVibrator::CAP_EXTERNAL_CONTROL |
                       IVibrator::CAP_GET_RESONANT_FREQUENCY | IVibrator::CAP_GET_Q_FACTOR;
        if (ensureVibFd()) {
            base |= IVibrator::CAP_COMPOSE_EFFECTS | IVibrator::CAP_FREQUENCY_CONTROL |
                    IVibrator::CAP_COMPOSE_PWLE_EFFECTS | IVibrator::CAP_COMPOSE_PWLE_EFFECTS_V2;
        }
        *caps = base;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus off() override {
        std::lock_guard<std::mutex> lock(mMutex);
        cancelActiveLocked();
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus on(int32_t timeoutMs,
                          const std::shared_ptr<IVibratorCallback>& callback) override {
        if (timeoutMs <= 0) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        if (ensureVibFd()) {
            Job job;
            job.type = JobType::TONE;
            job.durationMs = timeoutMs;
            job.callback = callback;
            submitJob(std::move(job));
            return ndk::ScopedAStatus::ok();
        }
        return vibrateFallback(timeoutMs, callback);
    }

    ndk::ScopedAStatus perform(Effect effect, EffectStrength strength,
                               const std::shared_ptr<IVibratorCallback>& callback,
                               int32_t* durationMs) override {
        float amp = 1.0f;
        switch (strength) {
            case EffectStrength::LIGHT:
                amp = 0.50f;
                break;
            case EffectStrength::MEDIUM:
                amp = 0.75f;
                break;
            case EffectStrength::STRONG:
                amp = 1.0f;
                break;
            default:
                UNSUPPORTED;
        }

        if (!ensureVibFd()) {
            // Fallback to FF_RUMBLE
            int32_t ms = 0;
            switch (effect) {
                case Effect::TICK:
                case Effect::TEXTURE_TICK:
                    ms = 10;
                    break;
                case Effect::CLICK:
                    ms = 15;
                    break;
                case Effect::HEAVY_CLICK:
                    ms = 25;
                    break;
                case Effect::DOUBLE_CLICK:
                    ms = 60;
                    break;
                case Effect::THUD:
                    ms = 28;
                    break;
                case Effect::POP:
                    ms = 15;
                    break;
                default:
                    UNSUPPORTED;
            }
            mLiveAmplitude.store(amp, std::memory_order_relaxed);
            *durationMs = ms;
            return vibrateFallback(ms, callback);
        }

        std::vector<int8_t> pcm;
        int32_t ms = 0;
        double phase = 0.0;

        switch (effect) {
            case Effect::TEXTURE_TICK:
                ms = 8;
                appendCrispPulse(pcm, 155.0f, amp * 0.65f, 0.85f, 0.35f, 0.45f);
                padOrTrimToMs(pcm, 0, ms);
                break;

            case Effect::TICK:
                ms = 10;
                appendCrispPulse(pcm, 150.0f, amp * 0.82f, 1.0f, 0.45f, 0.45f);
                padOrTrimToMs(pcm, 0, ms);
                break;

            case Effect::CLICK:
                ms = 12;
                appendCrispPulse(pcm, 145.0f, amp, 1.35f, 0.45f, 0.50f);
                padOrTrimToMs(pcm, 0, ms);
                break;

            case Effect::HEAVY_CLICK:
                ms = 18;
                appendCrispPulse(pcm, 138.0f, amp, 2.0f, 0.55f, 0.55f);
                padOrTrimToMs(pcm, 0, ms);
                break;

            case Effect::DOUBLE_CLICK: {
                ms = 70;
                appendCrispPulse(pcm, 145.0f, amp * 0.92f, 1.35f, 0.45f, 0.50f);
                padOrTrimToMs(pcm, 0, 12);
                pcm.resize(58 * kSamplesPerMs, 0);  // 46 ms crisp gap
                appendCrispPulse(pcm, 145.0f, amp, 1.35f, 0.45f, 0.50f);
                padOrTrimToMs(pcm, 0, ms);
                break;
            }

            case Effect::THUD:
                ms = kDurThudMs;
                appendSweep(pcm, ms, 122.0f, 96.0f, amp, amp * 0.10f, 0.75f, true, phase);
                padOrTrimToMs(pcm, 0, ms);
                break;

            case Effect::POP:
                ms = 15;
                appendSweep(pcm, ms, 120.0f, 165.0f, amp * 0.40f, amp, 1.2f, true, phase);
                padOrTrimToMs(pcm, 0, ms);
                break;

            default:
                UNSUPPORTED;
        }

        *durationMs = ms;
        Job job;
        job.type = JobType::PCM;
        job.pcm = std::move(pcm);
        job.durationMs = ms;
        job.callback = callback;
        submitJob(std::move(job));
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus performVendorEffect(const VendorEffect&,
                                           const std::shared_ptr<IVibratorCallback>&) override {
        UNSUPPORTED;
    }

    ndk::ScopedAStatus getSupportedEffects(std::vector<Effect>* effects) override {
        *effects = {Effect::CLICK,       Effect::DOUBLE_CLICK, Effect::TICK, Effect::THUD,
                    Effect::POP,         Effect::HEAVY_CLICK,  Effect::TEXTURE_TICK};
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setAmplitude(float amplitude) override {
        if (mExternalControl.load(std::memory_order_acquire)) {
            UNSUPPORTED;
        }
        if (amplitude <= 0.0f || amplitude > 1.0f || std::isnan(amplitude)) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        mLiveAmplitude.store(amplitude, std::memory_order_relaxed);
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus setExternalControl(bool enabled) override {
        std::lock_guard<std::mutex> lock(mMutex);
        mExternalControl.store(enabled, std::memory_order_release);
        if (enabled) {
            cancelActiveLocked();
        }
        unique_fd fd(open(kExtCtrlPath, O_WRONLY | O_CLOEXEC));
        if (fd >= 0) {
            const char val = enabled ? '1' : '0';
            (void)write(fd, &val, 1);
        } else {
            PLOG(WARNING) << "cannot open " << kExtCtrlPath;
        }
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getCompositionDelayMax(int32_t* maxDelayMs) override {
        *maxDelayMs = kCompositionDelayMaxMs;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getCompositionSizeMax(int32_t* maxSize) override {
        *maxSize = kCompositionSizeMax;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getSupportedPrimitives(std::vector<CompositePrimitive>* p) override {
        if (!ensureVibFd()) {
            p->clear();
            return ndk::ScopedAStatus::ok();
        }
        *p = {
                CompositePrimitive::NOOP,       CompositePrimitive::CLICK,
                CompositePrimitive::THUD,       CompositePrimitive::SPIN,
                CompositePrimitive::QUICK_RISE, CompositePrimitive::SLOW_RISE,
                CompositePrimitive::QUICK_FALL, CompositePrimitive::LIGHT_TICK,
                CompositePrimitive::LOW_TICK,
        };
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getPrimitiveDuration(CompositePrimitive primitive,
                                            int32_t* durationMs) override {
        if (!ensureVibFd()) {
            UNSUPPORTED;
        }
        if (!getPrimitiveDurationMs(primitive, durationMs)) {
            UNSUPPORTED;
        }
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus compose(const std::vector<CompositeEffect>& composite,
                               const std::shared_ptr<IVibratorCallback>& callback) override {
        if (!ensureVibFd()) {
            UNSUPPORTED;
        }
        if (composite.empty() || static_cast<int32_t>(composite.size()) > kCompositionSizeMax) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }

        std::vector<int8_t> pcm;
        int32_t totalMs = 0;

        for (const auto& effect : composite) {
            if (effect.delayMs < 0 || effect.delayMs > kCompositionDelayMaxMs) {
                return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
            }
            if (effect.scale < 0.0f || effect.scale > 1.0f || std::isnan(effect.scale)) {
                return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
            }
            int32_t primMs = 0;
            if (!getPrimitiveDurationMs(effect.primitive, &primMs)) {
                UNSUPPORTED;
            }
            if (effect.delayMs > 0) {
                pcm.resize(pcm.size() + static_cast<size_t>(effect.delayMs * kSamplesPerMs), 0);
                totalMs += effect.delayMs;
            }
            if (primMs > 0) {
                synthesizePrimitive(effect.primitive, effect.scale, pcm);
                totalMs += primMs;
            }
        }

        Job job;
        job.type = JobType::PCM;
        job.pcm = std::move(pcm);
        job.durationMs = totalMs;
        job.callback = callback;
        submitJob(std::move(job));
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getSupportedAlwaysOnEffects(std::vector<Effect>* e) override {
        e->clear();
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus alwaysOnEnable(int32_t, Effect, EffectStrength) override { UNSUPPORTED; }
    ndk::ScopedAStatus alwaysOnDisable(int32_t) override { UNSUPPORTED; }

    ndk::ScopedAStatus getResonantFrequency(float* resonantFreqHz) override {
        *resonantFreqHz = kResonantFreqHz;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getQFactor(float* qFactor) override {
        *qFactor = kQFactor;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getFrequencyResolution(float* freqResolutionHz) override {
        if (!ensureVibFd()) UNSUPPORTED;
        *freqResolutionHz = kFreqResolutionHz;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getFrequencyMinimum(float* freqMinimumHz) override {
        if (!ensureVibFd()) UNSUPPORTED;
        *freqMinimumHz = kFreqMinHz;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getBandwidthAmplitudeMap(std::vector<float>* map) override {
        if (!ensureVibFd()) UNSUPPORTED;
        map->clear();
        for (float f = kFreqMinHz; f <= kFreqMaxHz + 0.01f; f += kFreqResolutionHz) {
            map->push_back(lraNormalizedResponse(f));
        }
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getPwlePrimitiveDurationMax(int32_t* durationMs) override {
        if (!ensureVibFd()) UNSUPPORTED;
        *durationMs = kPwleDurationMaxMs;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getPwleCompositionSizeMax(int32_t* maxSize) override {
        if (!ensureVibFd()) UNSUPPORTED;
        *maxSize = kPwleSizeMax;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getSupportedBraking(std::vector<Braking>* braking) override {
        if (!ensureVibFd()) UNSUPPORTED;
        *braking = {Braking::NONE, Braking::CLAB};
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus composePwle(const std::vector<PrimitivePwle>& composite,
                                   const std::shared_ptr<IVibratorCallback>& callback) override {
        if (!ensureVibFd()) UNSUPPORTED;
        if (composite.empty() || static_cast<int32_t>(composite.size()) > kPwleSizeMax) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }

        std::vector<int8_t> pcm;
        int32_t totalMs = 0;
        double phase = 0.0;
        float lastFreq = kResonantFreqHz;
        float lastAmp = 0.0f;

        for (const auto& prim : composite) {
            if (prim.getTag() == PrimitivePwle::active) {
                const auto& a = prim.get<PrimitivePwle::active>();
                if (a.duration <= 0 || a.duration > kPwleDurationMaxMs ||
                    a.startAmplitude < 0.0f || a.startAmplitude > 1.0f ||
                    std::isnan(a.startAmplitude) ||
                    a.endAmplitude < 0.0f || a.endAmplitude > 1.0f ||
                    std::isnan(a.endAmplitude) ||
                    a.startFrequency < kFreqMinHz || a.startFrequency > kFreqMaxHz ||
                    std::isnan(a.startFrequency) ||
                    a.endFrequency < kFreqMinHz || a.endFrequency > kFreqMaxHz ||
                    std::isnan(a.endFrequency)) {
                    return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
                }
                appendSweep(pcm, a.duration, a.startFrequency, a.endFrequency, a.startAmplitude,
                            a.endAmplitude, 1.0f, false, phase);
                lastFreq = a.endFrequency;
                lastAmp = a.endAmplitude;
                totalMs += a.duration;
            } else if (prim.getTag() == PrimitivePwle::braking) {
                const auto& b = prim.get<PrimitivePwle::braking>();
                if (b.duration <= 0 || b.duration > kPwleDurationMaxMs ||
                    (b.braking != Braking::NONE && b.braking != Braking::CLAB)) {
                    return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
                }
                int32_t remSamples = b.duration * kSamplesPerMs;
                if (b.braking == Braking::CLAB && lastAmp > 0.05f) {
                    int32_t brakeSamples = std::min<int32_t>(28, remSamples);
                    float step = kTwoPi * lastFreq / kSampleRate;
                    for (int32_t i = 0; i < brakeSamples; ++i) {
                        float t = static_cast<float>(i) / static_cast<float>(brakeSamples);
                        float env = lastAmp * 0.45f * (1.0f - t);
                        pcm.push_back(clampSample(-env * std::sin(static_cast<float>(phase))));
                        phase += step;
                    }
                    remSamples -= brakeSamples;
                }
                if (remSamples > 0) {
                    pcm.resize(pcm.size() + static_cast<size_t>(remSamples), 0);
                }
                lastAmp = 0.0f;
                phase = 0.0;
                totalMs += b.duration;
            } else {
                return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
            }
        }

        Job job;
        job.type = JobType::PCM;
        job.pcm = std::move(pcm);
        job.durationMs = totalMs;
        job.callback = callback;
        submitJob(std::move(job));
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getFrequencyToOutputAccelerationMap(
            std::vector<FrequencyAccelerationMapEntry>* map) override {
        if (!ensureVibFd()) UNSUPPORTED;
        map->clear();
        for (float f = kFreqMinHz; f <= kFreqMaxHz + 0.01f; f += kFreqResolutionHz) {
            FrequencyAccelerationMapEntry entry;
            entry.frequencyHz = f;
            entry.maxOutputAccelerationGs = kPeakAccelGs * lraNormalizedResponse(f);
            map->push_back(entry);
        }
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getPwleV2PrimitiveDurationMaxMillis(int32_t* durationMs) override {
        if (!ensureVibFd()) UNSUPPORTED;
        *durationMs = kPwleDurationMaxMs;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getPwleV2PrimitiveDurationMinMillis(int32_t* durationMs) override {
        if (!ensureVibFd()) UNSUPPORTED;
        *durationMs = kPwleDurationMinMs;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getPwleV2CompositionSizeMax(int32_t* maxSize) override {
        if (!ensureVibFd()) UNSUPPORTED;
        *maxSize = kPwleSizeMax;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus composePwleV2(const CompositePwleV2& composite,
                                     const std::shared_ptr<IVibratorCallback>& callback) override {
        if (!ensureVibFd()) UNSUPPORTED;
        const auto& pts = composite.pwlePrimitives;
        if (pts.empty() || static_cast<int32_t>(pts.size()) > kPwleSizeMax) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }

        std::vector<int8_t> pcm;
        int32_t totalMs = 0;
        double phase = 0.0;
        float prevAmp = 0.0f;
        float prevFreq = kResonantFreqHz;

        for (size_t i = 0; i < pts.size(); ++i) {
            const auto& p = pts[i];
            if (p.amplitude < 0.0f || p.amplitude > 1.0f || std::isnan(p.amplitude) ||
                p.frequencyHz < kFreqMinHz || p.frequencyHz > kFreqMaxHz ||
                std::isnan(p.frequencyHz) || p.timeMillis < 0 ||
                p.timeMillis > kPwleDurationMaxMs) {
                return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
            }
            if (i == 0 && p.timeMillis == 0) {
                prevAmp = p.amplitude;
                prevFreq = p.frequencyHz;
                continue;
            }
            if (p.timeMillis > 0) {
                if (i == 0) {
                    prevFreq = p.frequencyHz;
                }
                appendSweep(pcm, p.timeMillis, prevFreq, p.frequencyHz, prevAmp, p.amplitude, 1.0f,
                            false, phase);
                totalMs += p.timeMillis;
            }
            prevAmp = p.amplitude;
            prevFreq = p.frequencyHz;
        }

        // Gentle brake if the final PWLE point ended non-zero
        if (prevAmp > 0.05f) {
            float step = kTwoPi * prevFreq / kSampleRate;
            for (int32_t i = 0; i < 24; ++i) {
                float env = prevAmp * 0.45f * (1.0f - static_cast<float>(i) / 24.0f);
                pcm.push_back(clampSample(-env * std::sin(static_cast<float>(phase))));
                phase += step;
            }
            totalMs += 3;
        }

        Job job;
        job.type = JobType::PCM;
        job.pcm = std::move(pcm);
        job.durationMs = totalMs;
        job.callback = callback;
        submitJob(std::move(job));
        return ndk::ScopedAStatus::ok();
    }

  private:
    enum class JobType { NONE, PCM, TONE };

    struct Job {
        JobType type = JobType::NONE;
        std::vector<int8_t> pcm;
        int32_t durationMs = 0;
        std::shared_ptr<IVibratorCallback> callback;
        uint64_t generation = 0;
    };

    static unique_fd openInputDevice() {
        std::unique_ptr<DIR, decltype(&closedir)> dir(opendir("/dev/input"), closedir);
        if (!dir) return unique_fd();
        while (struct dirent* ent = readdir(dir.get())) {
            char name[64] = {};
            std::string path = std::string("/dev/input/") + ent->d_name;
            if (strncmp(ent->d_name, "event", 5)) continue;
            unique_fd fd(open(path.c_str(), O_RDWR | O_CLOEXEC));
            if (fd < 0) continue;
            if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0 && !strcmp(name, kDeviceName)) {
                LOG(INFO) << "using input " << path;
                return fd;
            }
        }
        return unique_fd();
    }

    static unique_fd openVibDevice() {
        unique_fd fd(open(kVibDevPath, O_WRONLY | O_CLOEXEC));
        if (fd >= 0) {
            LOG(INFO) << "using PCM vibrator " << kVibDevPath;
        }
        return fd;
    }

    bool ensureVibFd() {
        std::lock_guard<std::mutex> lock(mVibFdMutex);
        if (mVibFd < 0) {
            mVibFd = openVibDevice();
        }
        return mVibFd >= 0;
    }

    void stopHardwareLocked() {
        {
            std::lock_guard<std::mutex> fl(mVibFdMutex);
            if (mVibFd >= 0) {
                (void)ioctl(mVibFd, DW7800_VIB_IOC_STOP);
            }
        }
        if (mFd >= 0 && mEffectId >= 0) {
            struct input_event ev = {};
            ev.type = EV_FF;
            ev.code = mEffectId;
            ev.value = 0;
            (void)write(mFd, &ev, sizeof(ev));
        }
    }

    void cancelActiveLocked() {
        mGeneration.fetch_add(1, std::memory_order_release);
        mPendingJob.reset();
        stopHardwareLocked();
        mCv.notify_all();
    }

    void submitJob(Job&& job) {
        std::lock_guard<std::mutex> lock(mMutex);
        uint64_t gen = mGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
        stopHardwareLocked();
        job.generation = gen;
        mPendingJob = std::move(job);
        mCv.notify_all();
    }

    bool writeAllVib(const int8_t* data, size_t len, uint64_t gen) {
        size_t off = 0;
        while (off < len) {
            if (mGeneration.load(std::memory_order_acquire) != gen) {
                return false;
            }
            size_t chunk = std::min<size_t>(len - off, 320);  // 40 ms chunks
            int fd;
            {
                std::lock_guard<std::mutex> fl(mVibFdMutex);
                fd = mVibFd.get();
            }
            if (fd < 0) return false;
            ssize_t n = write(fd, data + off, chunk);
            if (n <= 0) {
                if (errno == EINTR) continue;
                return false;
            }
            off += static_cast<size_t>(n);
        }
        return true;
    }

    void workerLoop() {
        while (true) {
            Job job;
            {
                std::unique_lock<std::mutex> lock(mMutex);
                mCv.wait(lock, [this] { return mShutdown || mPendingJob.has_value(); });
                if (mShutdown) return;
                job = std::move(*mPendingJob);
                mPendingJob.reset();
            }

            const auto startTime = std::chrono::steady_clock::now();
            bool completed = false;

            if (job.type == JobType::PCM) {
                completed = writeAllVib(job.pcm.data(), job.pcm.size(), job.generation);
                if (completed && job.durationMs > 0) {
                    const auto endTime =
                            startTime + std::chrono::milliseconds(job.durationMs);
                    std::unique_lock<std::mutex> lock(mMutex);
                    mCv.wait_until(lock, endTime, [this, &job] {
                        return mShutdown ||
                               mGeneration.load(std::memory_order_acquire) != job.generation;
                    });
                    completed = !mShutdown &&
                                mGeneration.load(std::memory_order_acquire) == job.generation;
                }
            } else if (job.type == JobType::TONE) {
                // Stream 145 Hz sine in 20 ms chunks, respecting live setAmplitude()
                const int32_t totalSamples = job.durationMs * kSamplesPerMs;
                const float step = kTwoPi * kResonantFreqHz / kSampleRate;
                double phase = 0.0;
                int8_t buf[160];  // 20 ms
                int32_t sent = 0;
                completed = true;

                while (sent < totalSamples) {
                    if (mGeneration.load(std::memory_order_acquire) != job.generation) {
                        completed = false;
                        break;
                    }
                    int32_t n = std::min<int32_t>(160, totalSamples - sent);
                    float amp = mLiveAmplitude.load(std::memory_order_relaxed);
                    for (int32_t i = 0; i < n; ++i) {
                        float env = 1.0f;
                        if (sent + i < 12) {
                            env = static_cast<float>(sent + i + 1) / 12.0f;
                        }
                        buf[i] = clampSample(amp * env * std::sin(static_cast<float>(phase)));
                        phase += step;
                    }
                    if (!writeAllVib(buf, static_cast<size_t>(n), job.generation)) {
                        completed = false;
                        break;
                    }
                    sent += n;
                    // Pace streaming so kernel FIFO holds at most ~60 ms ahead
                    const auto targetElapsed =
                            std::chrono::milliseconds(std::max<int32_t>(0, (sent / kSamplesPerMs) - 60));
                    const auto wakeAt = startTime + targetElapsed;
                    if (wakeAt > std::chrono::steady_clock::now()) {
                        std::unique_lock<std::mutex> lock(mMutex);
                        mCv.wait_until(lock, wakeAt, [this, &job] {
                            return mShutdown ||
                                   mGeneration.load(std::memory_order_acquire) != job.generation;
                        });
                        if (mShutdown ||
                            mGeneration.load(std::memory_order_acquire) != job.generation) {
                            completed = false;
                            break;
                        }
                    }
                }

                if (completed) {
                    // Brief active brake at end of tone
                    float amp = mLiveAmplitude.load(std::memory_order_relaxed);
                    int8_t brake[24];
                    for (int32_t i = 0; i < 24; ++i) {
                        float env = amp * 0.45f * (1.0f - static_cast<float>(i) / 24.0f);
                        brake[i] = clampSample(-env * std::sin(static_cast<float>(phase)));
                        phase += step;
                    }
                    (void)writeAllVib(brake, sizeof(brake), job.generation);

                    const auto endTime =
                            startTime + std::chrono::milliseconds(job.durationMs + 3);
                    std::unique_lock<std::mutex> lock(mMutex);
                    mCv.wait_until(lock, endTime, [this, &job] {
                        return mShutdown ||
                               mGeneration.load(std::memory_order_acquire) != job.generation;
                    });
                    completed = !mShutdown &&
                                mGeneration.load(std::memory_order_acquire) == job.generation;
                }
            }

            if (completed && job.callback) {
                job.callback->onComplete();
            }
        }
    }

    ndk::ScopedAStatus vibrateFallback(int32_t ms,
                                       const std::shared_ptr<IVibratorCallback>& callback) {
        std::lock_guard<std::mutex> lock(mMutex);
        if (mFd < 0) mFd = openInputDevice();
        if (mFd < 0) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_SERVICE_SPECIFIC);
        }
        cancelActiveLocked();

        struct ff_effect effect = {};
        effect.type = FF_RUMBLE;
        effect.id = mEffectId;
        effect.u.rumble.strong_magnitude = static_cast<uint16_t>(
                mLiveAmplitude.load(std::memory_order_relaxed) * 0xffff);
        effect.replay.length = static_cast<uint16_t>(std::min(ms, 0xffff));
        if (ioctl(mFd, EVIOCSFF, &effect) < 0) {
            PLOG(ERROR) << "EVIOCSFF";
            return ndk::ScopedAStatus::fromExceptionCode(EX_SERVICE_SPECIFIC);
        }
        mEffectId = effect.id;

        struct input_event ev = {};
        ev.type = EV_FF;
        ev.code = mEffectId;
        ev.value = 1;
        if (write(mFd, &ev, sizeof(ev)) != sizeof(ev)) {
            PLOG(ERROR) << "play";
            return ndk::ScopedAStatus::fromExceptionCode(EX_SERVICE_SPECIFIC);
        }

        if (callback) {
            uint64_t gen = mGeneration.load(std::memory_order_acquire);
            std::thread([this, ms, callback, gen] {
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                if (mGeneration.load(std::memory_order_acquire) == gen) {
                    callback->onComplete();
                }
            }).detach();
        }
        return ndk::ScopedAStatus::ok();
    }

    std::mutex mMutex;
    std::mutex mVibFdMutex;
    std::condition_variable mCv;
    unique_fd mFd;
    unique_fd mVibFd;
    int16_t mEffectId = -1;
    std::atomic<float> mLiveAmplitude{1.0f};
    std::atomic<bool> mExternalControl{false};
    std::atomic<uint64_t> mGeneration{0};
    std::optional<Job> mPendingJob;
    bool mShutdown = false;
    std::thread mWorkerThread;
};

}  // namespace aidl::android::hardware::vibrator

int main() {
    using aidl::android::hardware::vibrator::Vibrator;

    ABinderProcess_setThreadPoolMaxThreadCount(0);
    auto vib = ndk::SharedRefBase::make<Vibrator>();
    const std::string instance = std::string(Vibrator::descriptor) + "/default";
    CHECK_EQ(AServiceManager_addService(vib->asBinder().get(), instance.c_str()), STATUS_OK);
    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;
}
