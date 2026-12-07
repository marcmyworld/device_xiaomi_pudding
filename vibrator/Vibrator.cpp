/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "vibratorfeature-wrapper"

#include "Vibrator.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>
#include <android/binder_parcel.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <optional>

namespace aidl::android::hardware::vibrator {

using VibratorConfig = Vibrator::VibratorConfig;

namespace {

struct PrimitiveEffect {
    CompositePrimitive primitive;
    int32_t effectId;
    int32_t durationMs;
};

constexpr PrimitiveEffect kPrimitiveEffects[] = {
        {CompositePrimitive::NOOP, -1, 0},
        {CompositePrimitive::CLICK, 88, 15},
        {CompositePrimitive::THUD, 163, 23},
        {CompositePrimitive::SPIN, 170, 196},
        {CompositePrimitive::QUICK_RISE, 162, 31},
        {CompositePrimitive::SLOW_RISE, 57, 215},
        {CompositePrimitive::QUICK_FALL, 188, 25},
        {CompositePrimitive::LIGHT_TICK, 86, 10},
        {CompositePrimitive::LOW_TICK, 86, 10},
};

constexpr int32_t kCompositionDelayMaxMs = 1000;
constexpr int32_t kCompositionSizeMax = 32;
// Short one-shots (e.g., 20-25 ms legacy app taps) are optionally shaped into crisp click
// waveforms, while longer timed bursts (e.g., 100 ms notifications) stay amplitude-scaled.
constexpr int32_t kShortPulseThresholdMs = 35;

constexpr std::array<int32_t, 33> kAllowedEffectIds = {
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 11, 57, 84, 86, 88, 91, 92, 102, 162, 163, 165, 166,
        167, 168, 169, 170, 171, 172, 181, 183, 185, 186,
};

constexpr std::array<int32_t, 4> kExtraAllowedIds = {187, 188, 190, 203};

bool isAllowedEffectId(int32_t effectId) {
    return std::find(kAllowedEffectIds.begin(), kAllowedEffectIds.end(), effectId) !=
                   kAllowedEffectIds.end() ||
           std::find(kExtraAllowedIds.begin(), kExtraAllowedIds.end(), effectId) !=
                   kExtraAllowedIds.end();
}

int32_t sanitizeEffectId(int32_t effectId, int32_t fallback) {
    return isAllowedEffectId(effectId) ? effectId : fallback;
}

constexpr int32_t kMinStrengthPct = VibratorConfig::STRENGTH_MIN;
constexpr int32_t kMaxGainPct = VibratorConfig::STRENGTH_STRONG;
constexpr int32_t kMaxFloorPct = 45;

int32_t clampStrengthPct(int32_t pct) {
    if (pct <= VibratorConfig::STRENGTH_OFF) return VibratorConfig::STRENGTH_OFF;
    return std::clamp<int32_t>(pct, kMinStrengthPct, kMaxGainPct);
}

int32_t clampFloorPct(int32_t pct) {
    return std::clamp<int32_t>(pct, kMinStrengthPct, kMaxFloorPct);
}

int32_t sanitizeGainCurve(int32_t curve) {
    if (curve == VibratorConfig::CURVE_DYNAMIC || curve == VibratorConfig::CURVE_LINEAR) {
        return curve;
    }
    return VibratorConfig::CURVE_CAP;
}

int32_t effectStrengthToPct(EffectStrength strength) {
    switch (strength) {
        case EffectStrength::LIGHT:
            return VibratorConfig::STRENGTH_LIGHT;
        case EffectStrength::MEDIUM:
            return VibratorConfig::STRENGTH_MEDIUM;
        case EffectStrength::STRONG:
        default:
            return VibratorConfig::STRENGTH_STRONG;
    }
}

// Nearest stock strength of a gain.
EffectStrength pctToEffectStrength(int32_t pct) {
    constexpr int32_t kLightMid =
            (static_cast<int32_t>(VibratorConfig::STRENGTH_LIGHT) +
             static_cast<int32_t>(VibratorConfig::STRENGTH_MEDIUM)) /
            2;
    constexpr int32_t kMediumMid =
            (static_cast<int32_t>(VibratorConfig::STRENGTH_MEDIUM) +
             static_cast<int32_t>(VibratorConfig::STRENGTH_STRONG)) /
            2;
    if (pct < kLightMid) return EffectStrength::LIGHT;
    if (pct < kMediumMid) return EffectStrength::MEDIUM;
    return EffectStrength::STRONG;
}

// Gain model: slider drag textures always scale linearly (ceiling * scale down to 1%) so subtle
// sub-30% progressions stay smooth. Discrete effects follow cfg.gainCurve:
//   - CURVE_CAP:     classic ceiling-cap (clamped to [minGainFloor, ceiling])
//   - CURVE_DYNAMIC: floor + (ceiling - floor) * intensity
//   - CURVE_LINEAR:  ceiling * intensity down to 1%
std::optional<int32_t> categoryCeilingPct(int32_t maxStrengthPct) {
    const int32_t pct = clampStrengthPct(maxStrengthPct);
    if (pct <= VibratorConfig::STRENGTH_OFF) return std::nullopt;
    return pct;
}

int32_t scaleToLinearGainPct(float intensity, int32_t ceilingPct) {
    const float clamped = std::clamp(intensity, 0.0f, 1.0f);
    return std::max(1, static_cast<int32_t>(std::lround(static_cast<float>(ceilingPct) * clamped)));
}

int32_t discreteIntensityToGainPct(const VibratorConfig& cfg, float intensity, int32_t ceilingPct) {
    const float clamped = std::clamp(intensity, 0.0f, 1.0f);
    const int32_t floorPct = std::min(clampFloorPct(cfg.minGainFloor), ceilingPct);
    switch (cfg.gainCurve) {
        case VibratorConfig::CURVE_LINEAR:
            return scaleToLinearGainPct(clamped, ceilingPct);
        case VibratorConfig::CURVE_DYNAMIC:
            return static_cast<int32_t>(std::lround(
                    static_cast<float>(floorPct) +
                    static_cast<float>(ceilingPct - floorPct) * clamped));
        case VibratorConfig::CURVE_CAP:
        default: {
            const int32_t rawPct =
                    static_cast<int32_t>(std::lround(static_cast<float>(kMaxGainPct) * clamped));
            return std::clamp(rawPct, floorPct, ceilingPct);
        }
    }
}

int32_t prebakedStrengthGainPct(const VibratorConfig& cfg, EffectStrength strength,
                                int32_t ceilingPct) {
    const int32_t reqPct = effectStrengthToPct(strength);
    const int32_t floorPct = std::min(clampFloorPct(cfg.minGainFloor), ceilingPct);
    switch (cfg.gainCurve) {
        case VibratorConfig::CURVE_LINEAR:
            return scaleToLinearGainPct(
                    static_cast<float>(reqPct) / static_cast<float>(kMaxGainPct), ceilingPct);
        case VibratorConfig::CURVE_DYNAMIC: {
            const float t = static_cast<float>(reqPct - VibratorConfig::STRENGTH_LIGHT) /
                            static_cast<float>(kMaxGainPct - VibratorConfig::STRENGTH_LIGHT);
            return static_cast<int32_t>(std::lround(
                    static_cast<float>(floorPct) +
                    static_cast<float>(ceilingPct - floorPct) * std::clamp(t, 0.0f, 1.0f)));
        }
        case VibratorConfig::CURVE_CAP:
        default:
            return std::clamp(reqPct, floorPct, ceilingPct);
    }
}

// SystemUI drag textures (brightness and volume sliders) are low ticks whose scale follows the
// slider position (up to 0.2) and the drag speed (up to 0.15), so it stays below this value;
// they use the slider waveform.
constexpr float kTextureScaleMax = 0.35f;

// Waveform of the drag textures in the presets: a short, crisp key tick (181_signalKeyUnit), so
// both the strength and the tick rate of a drag stay noticeable.
constexpr int32_t kSliderEffectId = 181;

bool isTexture(CompositePrimitive primitive, float scale) {
    return (primitive == CompositePrimitive::LIGHT_TICK ||
            primitive == CompositePrimitive::LOW_TICK) &&
           scale <= kTextureScaleMax;
}

VibratorConfig makeBalancedConfig() {
    VibratorConfig cfg;
    cfg.profile = VibratorConfig::PROFILE_BALANCED;
    cfg.stockSliderSafety = true;
    cfg.scaleBias = 0;
    cfg.clickEffectId = 88;
    cfg.clickMaxStrength = VibratorConfig::STRENGTH_MEDIUM;
    cfg.tickEffectId = 86;
    cfg.tickMaxStrength = VibratorConfig::STRENGTH_MEDIUM;
    cfg.heavyEffectId = 163;
    cfg.heavyMaxStrength = VibratorConfig::STRENGTH_STRONG;
    cfg.sliderEffectId = kSliderEffectId;
    cfg.sliderStrength = VibratorConfig::STRENGTH_STRONG;
    cfg.quickRiseEffectId = 162;
    cfg.quickRiseMaxStrength = VibratorConfig::STRENGTH_STRONG;
    cfg.quickFallEffectId = 188;
    cfg.quickFallMaxStrength = VibratorConfig::STRENGTH_MEDIUM;
    cfg.slowRiseEffectId = 57;
    cfg.slowRiseMaxStrength = VibratorConfig::STRENGTH_MEDIUM;
    cfg.spinEffectId = 170;
    cfg.spinMaxStrength = VibratorConfig::STRENGTH_MEDIUM;
    cfg.timedMaxStrength = VibratorConfig::STRENGTH_MEDIUM;
    cfg.shapeShortPulses = true;
    return cfg;
}

VibratorConfig makeCrispTightConfig() {
    VibratorConfig cfg = makeBalancedConfig();
    cfg.profile = VibratorConfig::PROFILE_CRISP_TIGHT;
    cfg.clickEffectId = 6;
    cfg.clickMaxStrength = VibratorConfig::STRENGTH_STRONG;
    cfg.tickEffectId = 86;
    cfg.tickMaxStrength = VibratorConfig::STRENGTH_LIGHT;
    cfg.heavyEffectId = 88;
    cfg.heavyMaxStrength = VibratorConfig::STRENGTH_STRONG;
    cfg.sliderEffectId = kSliderEffectId;
    cfg.sliderStrength = VibratorConfig::STRENGTH_STRONG;
    cfg.quickRiseEffectId = 188;
    cfg.timedMaxStrength = 40;
    return cfg;
}

VibratorConfig makeThinLightConfig() {
    VibratorConfig cfg = makeBalancedConfig();
    cfg.profile = VibratorConfig::PROFILE_THIN_LIGHT;
    cfg.clickEffectId = 92;
    cfg.clickMaxStrength = VibratorConfig::STRENGTH_MEDIUM;
    cfg.tickEffectId = 92;
    cfg.tickMaxStrength = VibratorConfig::STRENGTH_LIGHT;
    cfg.heavyEffectId = 188;
    cfg.heavyMaxStrength = VibratorConfig::STRENGTH_MEDIUM;
    cfg.sliderEffectId = kSliderEffectId;
    cfg.sliderStrength = VibratorConfig::STRENGTH_STRONG;
    cfg.quickRiseEffectId = 188;
    cfg.quickRiseMaxStrength = VibratorConfig::STRENGTH_LIGHT;
    cfg.timedMaxStrength = VibratorConfig::STRENGTH_LIGHT;
    return cfg;
}

VibratorConfig makeStockConfig() {
    VibratorConfig cfg;
    cfg.profile = VibratorConfig::PROFILE_STOCK;
    cfg.scaleBias = 0;
    cfg.clickEffectId = 0;
    cfg.clickMaxStrength = VibratorConfig::STRENGTH_STRONG;
    cfg.tickEffectId = 7;
    cfg.tickMaxStrength = VibratorConfig::STRENGTH_STRONG;
    cfg.heavyEffectId = 5;
    cfg.heavyMaxStrength = VibratorConfig::STRENGTH_STRONG;
    cfg.sliderEffectId = kSliderEffectId;
    cfg.sliderStrength = VibratorConfig::STRENGTH_STRONG;
    cfg.quickRiseEffectId = 4;
    cfg.quickRiseMaxStrength = VibratorConfig::STRENGTH_STRONG;
    cfg.quickFallEffectId = 6;
    cfg.quickFallMaxStrength = VibratorConfig::STRENGTH_STRONG;
    cfg.slowRiseEffectId = 5;
    cfg.slowRiseMaxStrength = VibratorConfig::STRENGTH_STRONG;
    cfg.spinEffectId = 3;
    cfg.spinMaxStrength = VibratorConfig::STRENGTH_STRONG;
    cfg.timedMaxStrength = VibratorConfig::STRENGTH_STRONG;
    cfg.shapeShortPulses = false;
    cfg.gainCurve = VibratorConfig::CURVE_LINEAR;
    cfg.minGainFloor = VibratorConfig::STRENGTH_LIGHT;
    return cfg;
}

VibratorConfig sanitizeConfig(const VibratorConfig& in) {
    const VibratorConfig defaults = makeBalancedConfig();
    VibratorConfig out = in;
    const bool validProfile =
            in.profile == VibratorConfig::PROFILE_BALANCED ||
            in.profile == VibratorConfig::PROFILE_STOCK ||
            in.profile == VibratorConfig::PROFILE_CRISP_TIGHT ||
            in.profile == VibratorConfig::PROFILE_THIN_LIGHT ||
            in.profile == VibratorConfig::PROFILE_CUSTOM;
    out.profile = validProfile ? in.profile : VibratorConfig::PROFILE_STOCK;
    out.scaleBias = std::clamp(in.scaleBias, -2, 2);
    out.clickEffectId = sanitizeEffectId(in.clickEffectId, defaults.clickEffectId);
    out.clickMaxStrength = clampStrengthPct(in.clickMaxStrength);
    out.tickEffectId = sanitizeEffectId(in.tickEffectId, defaults.tickEffectId);
    out.tickMaxStrength = clampStrengthPct(in.tickMaxStrength);
    out.heavyEffectId = sanitizeEffectId(in.heavyEffectId, defaults.heavyEffectId);
    out.heavyMaxStrength = clampStrengthPct(in.heavyMaxStrength);
    out.sliderEffectId = sanitizeEffectId(in.sliderEffectId, defaults.sliderEffectId);
    out.sliderStrength = clampStrengthPct(in.sliderStrength);
    out.quickRiseEffectId = sanitizeEffectId(in.quickRiseEffectId, defaults.quickRiseEffectId);
    out.quickRiseMaxStrength = clampStrengthPct(in.quickRiseMaxStrength);
    out.quickFallEffectId = sanitizeEffectId(in.quickFallEffectId, defaults.quickFallEffectId);
    out.quickFallMaxStrength = clampStrengthPct(in.quickFallMaxStrength);
    out.slowRiseEffectId = sanitizeEffectId(in.slowRiseEffectId, defaults.slowRiseEffectId);
    out.slowRiseMaxStrength = clampStrengthPct(in.slowRiseMaxStrength);
    out.spinEffectId = sanitizeEffectId(in.spinEffectId, defaults.spinEffectId);
    out.spinMaxStrength = clampStrengthPct(in.spinMaxStrength);
    out.timedMaxStrength = clampStrengthPct(in.timedMaxStrength);
    out.shapeShortPulses = in.shapeShortPulses;
    out.gainCurve = sanitizeGainCurve(in.gainCurve);
    out.minGainFloor = clampFloorPct(in.minGainFloor);
    return out;
}

VibratorConfig resolveEffectiveConfig(const VibratorConfig& cfg) {
    VibratorConfig out;
    switch (cfg.profile) {
        case VibratorConfig::PROFILE_BALANCED:
            out = makeBalancedConfig();
            break;
        case VibratorConfig::PROFILE_CRISP_TIGHT:
            out = makeCrispTightConfig();
            break;
        case VibratorConfig::PROFILE_THIN_LIGHT:
            out = makeThinLightConfig();
            break;
        case VibratorConfig::PROFILE_CUSTOM:
            return cfg;
        case VibratorConfig::PROFILE_STOCK:
        default:
            return makeStockConfig();
    }
    out.gainCurve = cfg.gainCurve;
    out.minGainFloor = cfg.minGainFloor;
    return out;
}

const PrimitiveEffect* findPrimitive(CompositePrimitive primitive) {
    for (const auto& entry : kPrimitiveEffects) {
        if (entry.primitive == primitive) return &entry;
    }
    return nullptr;
}

bool mapPrebakedEffect(const VibratorConfig& cfg, Effect effect, EffectStrength strength,
                       Effect* outEffect, int32_t* outGainPct) {
    *outEffect = effect;
    *outGainPct = effectStrengthToPct(strength);

    if (cfg.profile == VibratorConfig::PROFILE_STOCK) {
        return true;
    }

    int32_t mappedId;
    int32_t maxStrengthPct;
    switch (effect) {
        case Effect::CLICK:
        case Effect::POP:
            mappedId = cfg.clickEffectId;
            maxStrengthPct = cfg.clickMaxStrength;
            break;
        case Effect::DOUBLE_CLICK:
        case Effect::THUD:
        case Effect::HEAVY_CLICK:
            mappedId = cfg.heavyEffectId;
            maxStrengthPct = cfg.heavyMaxStrength;
            break;
        case Effect::TICK:
            mappedId = cfg.tickEffectId;
            maxStrengthPct = cfg.tickMaxStrength;
            break;
        case Effect::TEXTURE_TICK:
            mappedId = cfg.sliderEffectId;
            maxStrengthPct = cfg.sliderStrength;
            break;
        default:
            // Not a tunable category: played as requested.
            return true;
    }

    const std::optional<int32_t> ceilingPct = categoryCeilingPct(maxStrengthPct);
    if (!ceilingPct || mappedId < 0) return false;
    *outEffect = static_cast<Effect>(mappedId);
    *outGainPct = prebakedStrengthGainPct(cfg, strength, *ceilingPct);
    return true;
}

bool resolvePrimitivePlay(const VibratorConfig& cfg, const PrimitiveEffect* entry, float scale,
                          int32_t* outEffectId, int32_t* outGainPct) {
    if (entry->primitive == CompositePrimitive::NOOP || scale <= 0.0f) return false;

    // The bias moves the intensity by 0.1 per step; a requested primitive never goes silent.
    const float intensity =
            std::clamp(scale + static_cast<float>(cfg.scaleBias) * 0.10f, 0.01f, 1.0f);

    if (isTexture(entry->primitive, scale)) {
        const std::optional<int32_t> ceilingPct = categoryCeilingPct(cfg.sliderStrength);
        const int32_t effectId = cfg.sliderEffectId;
        if (!ceilingPct || effectId < 0) return false;
        *outEffectId = effectId;
        *outGainPct = scaleToLinearGainPct(intensity, *ceilingPct);
        return true;
    }

    int32_t effectId = entry->effectId;
    int32_t maxStrengthPct = kMaxGainPct;
    if (cfg.profile == VibratorConfig::PROFILE_STOCK) {
        effectId = static_cast<int32_t>(entry->primitive);
    } else {
        switch (entry->primitive) {
            case CompositePrimitive::LIGHT_TICK:
            case CompositePrimitive::LOW_TICK:
                effectId = cfg.tickEffectId;
                maxStrengthPct = cfg.tickMaxStrength;
                break;
            case CompositePrimitive::CLICK:
                effectId = cfg.clickEffectId;
                maxStrengthPct = cfg.clickMaxStrength;
                break;
            case CompositePrimitive::THUD:
                effectId = cfg.heavyEffectId;
                maxStrengthPct = cfg.heavyMaxStrength;
                break;
            case CompositePrimitive::QUICK_RISE:
                effectId = cfg.quickRiseEffectId;
                maxStrengthPct = cfg.quickRiseMaxStrength;
                break;
            case CompositePrimitive::QUICK_FALL:
                effectId = cfg.quickFallEffectId;
                maxStrengthPct = cfg.quickFallMaxStrength;
                break;
            case CompositePrimitive::SLOW_RISE:
                effectId = cfg.slowRiseEffectId;
                maxStrengthPct = cfg.slowRiseMaxStrength;
                break;
            case CompositePrimitive::SPIN:
                effectId = cfg.spinEffectId;
                maxStrengthPct = cfg.spinMaxStrength;
                break;
            default:
                break;
        }
    }

    const std::optional<int32_t> ceilingPct = categoryCeilingPct(maxStrengthPct);
    if (!ceilingPct || effectId < 0) return false;
    *outEffectId = effectId;
    *outGainPct = discreteIntensityToGainPct(cfg, intensity, *ceilingPct);
    return true;
}

void* dummyExtCreate(void*) { return nullptr; }
void dummyExtDestroy(void*) {}
binder_status_t dummyExtTransact(AIBinder*, transaction_code_t, const AParcel*, AParcel*) {
    return STATUS_UNKNOWN_TRANSACTION;
}

ndk::ScopedAStatus unsupported() {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

}  // namespace

Vibrator::Vibrator(std::shared_ptr<IVibrator> hal)
    : mHal(std::move(hal)), mConfig(makeStockConfig()) {
    if (mHal != nullptr) {
        AIBinder* rawExt = nullptr;
        if (AIBinder_getExtension(mHal->asBinder().get(), &rawExt) == STATUS_OK &&
            rawExt != nullptr) {
            AIBinder_Class* extClass = AIBinder_Class_define(
                    "vendor.hardware.vibratorfeature.IVibratorExt", dummyExtCreate,
                    dummyExtDestroy, dummyExtTransact);
            if (extClass != nullptr && AIBinder_associateClass(rawExt, extClass)) {
                mExtBinder.set(rawExt);
                LOG(INFO) << "Attached IVibratorExt extension for continuous gain scaling";
            } else {
                AIBinder_decStrong(rawExt);
            }
        }
    }
}

void Vibrator::sendAmplitudeExtLocked(float amplitude, int32_t mode) {
    if (mExtBinder.get() == nullptr) return;
    AParcel* in = nullptr;
    AParcel* out = nullptr;
    if (AIBinder_prepareTransaction(mExtBinder.get(), &in) != STATUS_OK || in == nullptr) {
        return;
    }
    AParcel_writeFloat(in, amplitude);
    AParcel_writeInt32(in, mode);
    if (AIBinder_transact(mExtBinder.get(), FIRST_CALL_TRANSACTION + 4, &in, &out, 0) ==
        STATUS_OK) {
        AStatus* st = nullptr;
        if (out != nullptr && AParcel_readStatusHeader(out, &st) == STATUS_OK && st != nullptr) {
            AStatus_delete(st);
        }
    }
    if (out != nullptr) AParcel_delete(out);
}

ndk::ScopedAStatus Vibrator::performWithGainLocked(
        Effect effect, int32_t gainPct, const std::shared_ptr<IVibratorCallback>& callback,
        int32_t* durationMs) {
    const int32_t clamped = std::clamp(gainPct, 1, kMaxGainPct);
    // Exact preset steps (30/50/100) map directly to LIGHT/MEDIUM/STRONG with zero extra IPC;
    // without the extension the gain is rounded to the nearest of them.
    if (clamped == VibratorConfig::STRENGTH_LIGHT || clamped == VibratorConfig::STRENGTH_MEDIUM ||
        clamped == VibratorConfig::STRENGTH_STRONG || mExtBinder.get() == nullptr) {
        return mHal->perform(effect, pctToEffectStrength(clamped), callback, durationMs);
    }
    const float amp = static_cast<float>(clamped) / 100.0f;
    // Xiaomi's vibratorfeature HAL overrides perform() gain when both LowPower(3) and Once(1)
    // multipliers are set; restore LowPower(3)=1.0f immediately afterwards so stock calls stay intact.
    sendAmplitudeExtLocked(amp, 3);
    sendAmplitudeExtLocked(amp, 1);
    auto status = mHal->perform(effect, EffectStrength::STRONG, callback, durationMs);
    sendAmplitudeExtLocked(1.0f, 3);
    return status;
}

Vibrator::~Vibrator() {
    stopComposition();
}

VibratorConfig Vibrator::getConfig() const {
    std::lock_guard<std::mutex> lock(mConfigLock);
    return mConfig;
}

void Vibrator::setConfig(const VibratorConfig& config) {
    std::lock_guard<std::mutex> lock(mConfigLock);
    mConfig = sanitizeConfig(config);
    LOG(INFO) << "Updated haptic config: profile=" << mConfig.profile
              << " click=" << mConfig.clickEffectId << "/" << mConfig.clickMaxStrength
              << " tick=" << mConfig.tickEffectId << "/" << mConfig.tickMaxStrength
              << " heavy=" << mConfig.heavyEffectId << "/" << mConfig.heavyMaxStrength
              << " slider=" << mConfig.sliderEffectId << "/" << mConfig.sliderStrength
              << " rise=" << mConfig.quickRiseEffectId << "/" << mConfig.quickRiseMaxStrength
              << " fall=" << mConfig.quickFallEffectId << "/" << mConfig.quickFallMaxStrength
              << " slow=" << mConfig.slowRiseEffectId << "/" << mConfig.slowRiseMaxStrength
              << " spin=" << mConfig.spinEffectId << "/" << mConfig.spinMaxStrength
              << " timed=" << mConfig.timedMaxStrength
              << (mConfig.shapeShortPulses ? "/shaped" : "/raw")
              << " curve=" << mConfig.gainCurve
              << " floor=" << mConfig.minGainFloor
              << " bias=" << mConfig.scaleBias;
}

void Vibrator::resetConfig() {
    setConfig(makeStockConfig());
}

ndk::ScopedAStatus Vibrator::getCapabilities(int32_t* _aidl_return) {
    auto status = mHal->getCapabilities(_aidl_return);
    if (status.isOk()) *_aidl_return |= IVibrator::CAP_COMPOSE_EFFECTS;
    return status;
}

ndk::ScopedAStatus Vibrator::off() {
    stopComposition();
    std::lock_guard<std::mutex> halLock(mHalLock);
    return mHal->off();
}

ndk::ScopedAStatus Vibrator::on(int32_t timeoutMs,
                                const std::shared_ptr<IVibratorCallback>& callback) {
    stopComposition();
    const VibratorConfig cfg = resolveEffectiveConfig(getConfig());
    if (cfg.profile == VibratorConfig::PROFILE_STOCK) {
        std::lock_guard<std::mutex> halLock(mHalLock);
        return mHal->on(timeoutMs, callback);
    }

    const std::optional<int32_t> ceilingPct = categoryCeilingPct(cfg.timedMaxStrength);
    if (!ceilingPct) {
        {
            std::lock_guard<std::mutex> lock(mLock);
            mTimedMuted = true;
        }
        if (callback != nullptr) callback->onComplete();
        return ndk::ScopedAStatus::ok();
    }

    if (cfg.shapeShortPulses && cfg.clickEffectId >= 0 && timeoutMs > 0 &&
        timeoutMs <= kShortPulseThresholdMs) {
        // SetAmplitudeVibratorStep invokes setAmplitude() right after on() returns; hand off to
        // the worker so the shaped click uses the requested step amplitude.
        std::lock_guard<std::mutex> lock(mLock);
        mStop = false;
        mPendingShortPulse = true;
        mShortPulseAmpReady = false;
        mShapedPulsePlaying = false;
        mTimedMuted = false;
        mPendingShortAmp = 1.0f;
        mPendingShortCfg = cfg;
        mPendingShortCallback = callback;
        mThread = std::thread(&Vibrator::playPendingShortPulse, this);
        return ndk::ScopedAStatus::ok();
    }

    std::lock_guard<std::mutex> halLock(mHalLock);
    mHal->setAmplitude(static_cast<float>(*ceilingPct) / 100.0f);
    return mHal->on(timeoutMs, callback);
}

ndk::ScopedAStatus Vibrator::perform(Effect effect, EffectStrength strength,
                                     const std::shared_ptr<IVibratorCallback>& callback,
                                     int32_t* _aidl_return) {
    stopComposition();
    const VibratorConfig cfg = resolveEffectiveConfig(getConfig());
    Effect mappedEffect;
    int32_t mappedGainPct = 100;
    if (!mapPrebakedEffect(cfg, effect, strength, &mappedEffect, &mappedGainPct)) {
        *_aidl_return = 0;
        if (callback != nullptr) callback->onComplete();
        return ndk::ScopedAStatus::ok();
    }
    std::lock_guard<std::mutex> halLock(mHalLock);
    if (cfg.profile == VibratorConfig::PROFILE_STOCK) {
        return mHal->perform(mappedEffect, strength, callback, _aidl_return);
    }
    return performWithGainLocked(mappedEffect, mappedGainPct, callback, _aidl_return);
}

ndk::ScopedAStatus Vibrator::getSupportedEffects(std::vector<Effect>* _aidl_return) {
    return mHal->getSupportedEffects(_aidl_return);
}

ndk::ScopedAStatus Vibrator::setAmplitude(float amplitude) {
    if (!std::isfinite(amplitude) || amplitude <= 0.0f || amplitude > 1.0f) {
        std::lock_guard<std::mutex> halLock(mHalLock);
        return mHal->setAmplitude(amplitude);
    }

    {
        std::lock_guard<std::mutex> lock(mLock);
        if (mTimedMuted || mShapedPulsePlaying) {
            return ndk::ScopedAStatus::ok();
        }
        if (mPendingShortPulse) {
            mPendingShortAmp = amplitude;
            mShortPulseAmpReady = true;
            mShapedPulsePlaying = true;
            mCv.notify_all();
            return ndk::ScopedAStatus::ok();
        }
    }

    const VibratorConfig cfg = resolveEffectiveConfig(getConfig());
    if (cfg.profile == VibratorConfig::PROFILE_STOCK) {
        std::lock_guard<std::mutex> halLock(mHalLock);
        return mHal->setAmplitude(amplitude);
    }
    const std::optional<int32_t> ceilingPct = categoryCeilingPct(cfg.timedMaxStrength);
    if (!ceilingPct) {
        return ndk::ScopedAStatus::ok();
    }
    const float scaled =
            std::clamp(amplitude * (static_cast<float>(*ceilingPct) / 100.0f), 0.01f, 1.0f);
    std::lock_guard<std::mutex> halLock(mHalLock);
    return mHal->setAmplitude(scaled);
}

ndk::ScopedAStatus Vibrator::setExternalControl(bool enabled) {
    return mHal->setExternalControl(enabled);
}

ndk::ScopedAStatus Vibrator::getCompositionDelayMax(int32_t* _aidl_return) {
    *_aidl_return = kCompositionDelayMaxMs;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getCompositionSizeMax(int32_t* _aidl_return) {
    *_aidl_return = kCompositionSizeMax;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedPrimitives(std::vector<CompositePrimitive>* _aidl_return) {
    _aidl_return->clear();
    for (const auto& entry : kPrimitiveEffects) _aidl_return->push_back(entry.primitive);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getPrimitiveDuration(CompositePrimitive primitive,
                                                  int32_t* _aidl_return) {
    const PrimitiveEffect* entry = findPrimitive(primitive);
    if (entry == nullptr) return unsupported();
    *_aidl_return = entry->durationMs;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::compose(const std::vector<CompositeEffect>& composite,
                                     const std::shared_ptr<IVibratorCallback>& callback) {
    if (composite.empty() || composite.size() > kCompositionSizeMax) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    for (const auto& e : composite) {
        if (e.delayMs < 0 || e.delayMs > kCompositionDelayMaxMs || e.scale < 0.0f ||
            e.scale > 1.0f) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        if (findPrimitive(e.primitive) == nullptr) return unsupported();
    }

    const VibratorConfig cfg = resolveEffectiveConfig(getConfig());
    stopComposition();
    std::lock_guard<std::mutex> lock(mLock);
    mStop = false;
    mThread = std::thread(&Vibrator::playComposition, this, composite, cfg, callback);
    return ndk::ScopedAStatus::ok();
}

void Vibrator::playComposition(std::vector<CompositeEffect> composite,
                               VibratorConfig config,
                               std::shared_ptr<IVibratorCallback> callback) {
    int32_t offOverheadMs = 0;

    for (size_t i = 0; i < composite.size(); ++i) {
        const auto& e = composite[i];
        int32_t delayMs = std::max(0, e.delayMs - offOverheadMs);
        offOverheadMs = 0;

        if (delayMs > 0 && !waitFor(delayMs)) return;

        const PrimitiveEffect* entry = findPrimitive(e.primitive);
        int32_t effectId = -1;
        int32_t gainPct = 30;
        if (!resolvePrimitivePlay(config, entry, e.scale, &effectId, &gainPct)) continue;

        int32_t durationMs = 0;
        ndk::ScopedAStatus status = ndk::ScopedAStatus::ok();
        {
            std::lock_guard<std::mutex> halLock(mHalLock);
            status = performWithGainLocked(static_cast<Effect>(effectId), gainPct, nullptr,
                                           &durationMs);
        }
        if (!status.isOk()) {
            LOG(WARNING) << "perform(" << effectId << ") failed: " << status.getDescription();
            continue;
        }

        if (!waitFor(durationMs > 0 ? durationMs : entry->durationMs)) {
            mHal->off();
            return;
        }

        // VibratorCL rejects subsequent perform() calls with EX_UNSUPPORTED_OPERATION while
        // ActiveUsecase is still set; call off() between primitives and account for its
        // minimum-interval guard sleep against the next primitive's delay.
        if (i + 1 < composite.size()) {
            auto offStart = std::chrono::steady_clock::now();
            mHal->off();
            offOverheadMs = static_cast<int32_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - offStart)
                            .count());
        }
    }
    if (callback != nullptr) callback->onComplete();
}

void Vibrator::playPendingShortPulse() {
    VibratorConfig cfg;
    float amp = 1.0f;
    std::shared_ptr<IVibratorCallback> callback;
    {
        std::unique_lock<std::mutex> lock(mLock);
        mCv.wait_for(lock, std::chrono::milliseconds(4),
                     [this] { return mStop || mShortPulseAmpReady; });
        if (mStop) return;
        amp = mPendingShortAmp;
        cfg = mPendingShortCfg;
        callback = std::move(mPendingShortCallback);
        mPendingShortPulse = false;
        mShapedPulsePlaying = true;
    }

    const std::optional<int32_t> ceilingPct = categoryCeilingPct(cfg.timedMaxStrength);
    if (!ceilingPct || cfg.clickEffectId < 0) {
        if (callback != nullptr) callback->onComplete();
        return;
    }

    const int32_t gainPct = std::max(1, discreteIntensityToGainPct(cfg, amp, *ceilingPct));
    int32_t durationMs = 0;
    std::lock_guard<std::mutex> halLock(mHalLock);
    auto status = performWithGainLocked(static_cast<Effect>(cfg.clickEffectId), gainPct, callback,
                                        &durationMs);
    if (!status.isOk()) {
        LOG(WARNING) << "short-pulse perform(" << cfg.clickEffectId
                     << ") failed: " << status.getDescription();
        if (callback != nullptr) callback->onComplete();
    }
}

bool Vibrator::waitFor(int32_t timeoutMs) {
    std::unique_lock<std::mutex> lock(mLock);
    mCv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this] { return mStop; });
    return !mStop;
}

void Vibrator::stopComposition() {
    std::thread thread;
    {
        std::lock_guard<std::mutex> lock(mLock);
        mStop = true;
        mPendingShortPulse = false;
        mShortPulseAmpReady = false;
        mShapedPulsePlaying = false;
        mTimedMuted = false;
        mPendingShortCallback.reset();
        thread = std::move(mThread);
    }
    mCv.notify_all();
    if (thread.joinable()) thread.join();
}

ndk::ScopedAStatus Vibrator::getSupportedAlwaysOnEffects(std::vector<Effect>* _aidl_return) {
    return mHal->getSupportedAlwaysOnEffects(_aidl_return);
}

ndk::ScopedAStatus Vibrator::alwaysOnEnable(int32_t id, Effect effect, EffectStrength strength) {
    return mHal->alwaysOnEnable(id, effect, strength);
}

ndk::ScopedAStatus Vibrator::alwaysOnDisable(int32_t id) {
    return mHal->alwaysOnDisable(id);
}

ndk::ScopedAStatus Vibrator::getResonantFrequency(float* _aidl_return) {
    return mHal->getResonantFrequency(_aidl_return);
}

ndk::ScopedAStatus Vibrator::getQFactor(float* _aidl_return) {
    return mHal->getQFactor(_aidl_return);
}

ndk::ScopedAStatus Vibrator::getFrequencyResolution(float* _aidl_return) {
    return mHal->getFrequencyResolution(_aidl_return);
}

ndk::ScopedAStatus Vibrator::getFrequencyMinimum(float* _aidl_return) {
    return mHal->getFrequencyMinimum(_aidl_return);
}

ndk::ScopedAStatus Vibrator::getBandwidthAmplitudeMap(std::vector<float>* _aidl_return) {
    return mHal->getBandwidthAmplitudeMap(_aidl_return);
}

ndk::ScopedAStatus Vibrator::getPwlePrimitiveDurationMax(int32_t* _aidl_return) {
    return mHal->getPwlePrimitiveDurationMax(_aidl_return);
}

ndk::ScopedAStatus Vibrator::getPwleCompositionSizeMax(int32_t* _aidl_return) {
    return mHal->getPwleCompositionSizeMax(_aidl_return);
}

ndk::ScopedAStatus Vibrator::getSupportedBraking(std::vector<Braking>* _aidl_return) {
    return mHal->getSupportedBraking(_aidl_return);
}

ndk::ScopedAStatus Vibrator::composePwle(const std::vector<PrimitivePwle>& composite,
                                         const std::shared_ptr<IVibratorCallback>& callback) {
    return mHal->composePwle(composite, callback);
}

VibratorTuner::VibratorTuner(std::shared_ptr<Vibrator> vibrator)
    : mVibrator(std::move(vibrator)) {}

ndk::ScopedAStatus VibratorTuner::getConfig(Vibrator::VibratorConfig* _aidl_return) {
    *_aidl_return = mVibrator->getConfig();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus VibratorTuner::setConfig(const Vibrator::VibratorConfig& config) {
    mVibrator->setConfig(config);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus VibratorTuner::resetToDefault() {
    mVibrator->resetConfig();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus VibratorTuner::getResonantFrequency(float* _aidl_return) {
    float f0 = 0.0f;
    if (mVibrator->getResonantFrequency(&f0).isOk() && std::isfinite(f0) && f0 > 0.0f) {
        *_aidl_return = f0;
        return ndk::ScopedAStatus::ok();
    }
    std::string raw;
    if (::android::base::ReadFileToString("/mnt/vendor/persist/haptics/vib_cal_f0", &raw)) {
        int32_t tenthHz = 0;
        if (::android::base::ParseInt(::android::base::Trim(raw), &tenthHz) && tenthHz > 0) {
            *_aidl_return = static_cast<float>(tenthHz) / 10.0f;
            return ndk::ScopedAStatus::ok();
        }
    }
    *_aidl_return = 0.0f;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus VibratorTuner::getQFactor(float* _aidl_return) {
    float q = 0.0f;
    if (mVibrator->getQFactor(&q).isOk() && std::isfinite(q) && q > 0.0f) {
        *_aidl_return = q;
    } else {
        *_aidl_return = 0.0f;
    }
    return ndk::ScopedAStatus::ok();
}

}  // namespace aidl::android::hardware::vibrator
