/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define LOG_TAG "C2FFMPEGVideoEncodeInterface"
#include <log/log.h>
#include <algorithm>

#include <media/stagefright/foundation/MediaDefs.h>
#include "C2FFMPEGVideoEncodeInterface.h"
#include <android-C2Buffer.h>  // after C2Buffer.h

namespace android {

/*
 * Sizes the hardware encoder has been measured to take. Raised only with a measurement
 * on the tablet: the minimum is CTS's smallest size.
 */
// What was measured on the tablet: 128x96 to 3840x2160, up to 20 Mbit/s (media_codecs
// declares the same)
constexpr uint32_t kMinWidth = 128, kMinHeight = 96;
constexpr uint32_t kMaxWidth = 3840, kMaxHeight = 2160;
constexpr uint32_t kMinBitrate = 4096, kMaxBitrate = 20000000;

C2FFMPEGVideoEncodeInterface::C2FFMPEGVideoEncodeInterface(
        const C2FFMPEGComponentInfo* componentInfo,
        const std::shared_ptr<C2ReflectorHelper>& helper)
    : SimpleInterface<void>::BaseParams(
        helper,
        componentInfo->name,
        C2Component::KIND_ENCODER,
        C2Component::DOMAIN_VIDEO,
        componentInfo->mediaType) {
    noPrivateBuffers();
    noInputReferences();
    noOutputReferences();
    noTimeStretch();
    setDerivedInstance(this);

    addParameter(
            DefineParam(mAttrib, C2_PARAMKEY_COMPONENT_ATTRIBUTES)
            .withConstValue(new C2ComponentAttributesSetting(C2Component::ATTRIB_IS_TEMPORAL))
            .build());

    // Input buffers are read by the CPU (conversion) or by VIC (their dma-buf): gralloc's
    // video encoder usage, as hardware encoders ask for, lets the allocator lay them out
    // for the hardware (on Tegra: pitches VIC reads)
    addParameter(
            DefineParam(mUsage, C2_PARAMKEY_INPUT_STREAM_USAGE)
            .withConstValue(new C2StreamUsageTuning::input(
                    0u, (uint64_t)(C2MemoryUsage::CPU_READ | C2AndroidMemoryUsage::HW_CODEC_READ)))
            .build());

    // Low-latency mode (MediaFormat low-latency): each picture's output before the next input
    addParameter(
            DefineParam(mLowLatency, C2_PARAMKEY_LOW_LATENCY_MODE)
            .withDefault(new C2GlobalLowLatencyModeTuning(false))
            .withFields({C2F(mLowLatency, value)})
            .withSetter(Setter<decltype(*mLowLatency)>::NonStrictValueWithNoDeps)
            .build());

    // One picture in flight on the engine while the next is prepared (async_depth 2), none in
    // low-latency mode (async_depth 1)
    addParameter(
            DefineParam(mActualInputDelay, C2_PARAMKEY_INPUT_DELAY)
            .withDefault(new C2PortActualDelayTuning::input(1u))
            .withFields({C2F(mActualInputDelay, value).inRange(0, 1)})
            .withSetter(InputDelaySetter, mLowLatency)
            .build());

    addParameter(
            DefineParam(mSize, C2_PARAMKEY_PICTURE_SIZE)
            .withDefault(new C2StreamPictureSizeInfo::input(0u, 320, 240))
            .withFields({
                C2F(mSize, width).inRange(kMinWidth, kMaxWidth, 2),
                C2F(mSize, height).inRange(kMinHeight, kMaxHeight, 2),
            })
            .withSetter(SizeSetter)
            .build());

    addParameter(
            DefineParam(mFrameRate, C2_PARAMKEY_FRAME_RATE)
            .withDefault(new C2StreamFrameRateInfo::output(0u, 30.))
            .withFields({C2F(mFrameRate, value).greaterThan(0.)})
            .withSetter(Setter<decltype(*mFrameRate)>::StrictValueWithNoDeps)
            .build());

    addParameter(
            DefineParam(mBitrate, C2_PARAMKEY_BITRATE)
            .withDefault(new C2StreamBitrateInfo::output(0u, 2000000))
            .withFields({C2F(mBitrate, value).inRange(kMinBitrate, kMaxBitrate)})
            .withSetter(BitrateSetter)
            .build());

    /*
     * Declared modes are the measured ones only, as in media_codecs: constant quality
     * (MediaCodec CQ, which the framework maps to BITRATE_IGNORE), and VBR and CBR,
     * which met their target on the tablet (within 2.4 %, no buffer overflow). CBR
     * with frame dropping/filler (CBR_FD) waits until its filler path has been
     * exercised.
     */
    addParameter(
            DefineParam(mBitrateMode, C2_PARAMKEY_BITRATE_MODE)
            .withDefault(new C2StreamBitrateModeTuning::output(0u, C2Config::BITRATE_VARIABLE))
            .withFields({C2F(mBitrateMode, value).oneOf({
                    C2Config::BITRATE_IGNORE, C2Config::BITRATE_VARIABLE, C2Config::BITRATE_CONST})})
            .withSetter(Setter<decltype(*mBitrateMode)>::StrictValueWithNoDeps)
            .build());

    // Constant quality: 0 (smallest) to 100 (best), mapped to the encoder's QP
    addParameter(
            DefineParam(mQuality, C2_PARAMKEY_QUALITY)
            .withDefault(new C2StreamQualityTuning::output(0u, 80))
            .withFields({C2F(mQuality, value).inRange(0, 100)})
            .withSetter(Setter<decltype(*mQuality)>::NonStrictValueWithNoDeps)
            .build());

    // QP bounds per picture type (MediaFormat video-qp-*-min/max), clamped to H.264's 1..51
    addParameter(
            DefineParam(mPictureQuantization, C2_PARAMKEY_PICTURE_QUANTIZATION)
            .withDefault(C2StreamPictureQuantizationTuning::output::AllocShared(0 /* flex */, 0u))
            .withFields({
                C2F(mPictureQuantization, m.values[0].type_).oneOf(
                        {C2Config::I_FRAME, C2Config::P_FRAME, C2Config::B_FRAME}),
                C2F(mPictureQuantization, m.values[0].min).any(),
                C2F(mPictureQuantization, m.values[0].max).any()})
            .withSetter(PictureQuantizationSetter)
            .build());

    // GOP: the encoder codes I and P pictures only, so B-frame requests are clamped to 0 (no
    // reordering; the input delay above counts pictures on the engine)
    addParameter(
            DefineParam(mGop, C2_PARAMKEY_GOP)
            .withDefault(C2StreamGopTuning::output::AllocShared(0 /* flex */, 0u))
            .withFields({C2F(mGop, m.values[0].type_).any(), C2F(mGop, m.values[0].count).any()})
            .withSetter(GopSetter)
            .build());

    // Intra refresh: not offered until the firmware's mode is measured
    addParameter(
            DefineParam(mIntraRefresh, C2_PARAMKEY_INTRA_REFRESH)
            .withConstValue(new C2StreamIntraRefreshTuning::output(
                    0u, C2Config::INTRA_REFRESH_DISABLED, 0.))
            .build());

    // Constrained Baseline / Baseline (CAVLC, frame pictures, no B): what the engine writes today
    addParameter(
            DefineParam(mProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
            .withDefault(new C2StreamProfileLevelInfo::output(0u,
                    C2Config::PROFILE_AVC_CONSTRAINED_BASELINE, C2Config::LEVEL_AVC_4_1))
            .withFields({
                C2F(mProfileLevel, profile).oneOf({
                        C2Config::PROFILE_AVC_CONSTRAINED_BASELINE,
                        C2Config::PROFILE_AVC_BASELINE}),
                C2F(mProfileLevel, level).oneOf({
                        C2Config::LEVEL_AVC_1, C2Config::LEVEL_AVC_1B, C2Config::LEVEL_AVC_1_1,
                        C2Config::LEVEL_AVC_1_2, C2Config::LEVEL_AVC_1_3,
                        C2Config::LEVEL_AVC_2, C2Config::LEVEL_AVC_2_1, C2Config::LEVEL_AVC_2_2,
                        C2Config::LEVEL_AVC_3, C2Config::LEVEL_AVC_3_1, C2Config::LEVEL_AVC_3_2,
                        C2Config::LEVEL_AVC_4, C2Config::LEVEL_AVC_4_1, C2Config::LEVEL_AVC_4_2,
                        C2Config::LEVEL_AVC_5, C2Config::LEVEL_AVC_5_1}),
            })
            .withSetter(ProfileLevelSetter, mSize, mFrameRate, mBitrate)
            .build());

    addParameter(
            DefineParam(mSyncFramePeriod, C2_PARAMKEY_SYNC_FRAME_INTERVAL)
            .withDefault(new C2StreamSyncFrameIntervalTuning::output(0u, 1000000))
            .withFields({C2F(mSyncFramePeriod, value).any()})
            .withSetter(Setter<decltype(*mSyncFramePeriod)>::StrictValueWithNoDeps)
            .build());

    addParameter(
            DefineParam(mRequestSync, C2_PARAMKEY_REQUEST_SYNC_FRAME)
            .withDefault(new C2StreamRequestSyncFrameTuning::output(0u, C2_FALSE))
            .withFields({C2F(mRequestSync, value).oneOf({C2_FALSE, C2_TRUE})})
            .withSetter(Setter<decltype(*mRequestSync)>::NonStrictValueWithNoDeps)
            .build());

    addParameter(
            DefineParam(mColorAspects, C2_PARAMKEY_COLOR_ASPECTS)
            .withDefault(new C2StreamColorAspectsInfo::input(
                    0u, C2Color::RANGE_UNSPECIFIED, C2Color::PRIMARIES_UNSPECIFIED,
                    C2Color::TRANSFER_UNSPECIFIED, C2Color::MATRIX_UNSPECIFIED))
            .withFields({
                C2F(mColorAspects, range).inRange(
                        C2Color::RANGE_UNSPECIFIED, C2Color::RANGE_OTHER),
                C2F(mColorAspects, primaries).inRange(
                        C2Color::PRIMARIES_UNSPECIFIED, C2Color::PRIMARIES_OTHER),
                C2F(mColorAspects, transfer).inRange(
                        C2Color::TRANSFER_UNSPECIFIED, C2Color::TRANSFER_OTHER),
                C2F(mColorAspects, matrix).inRange(
                        C2Color::MATRIX_UNSPECIFIED, C2Color::MATRIX_OTHER)})
            .withSetter(ColorAspectsSetter)
            .build());

    addParameter(
            DefineParam(mCodedColorAspects, C2_PARAMKEY_VUI_COLOR_ASPECTS)
            .withDefault(new C2StreamColorAspectsInfo::output(
                    0u, C2Color::RANGE_LIMITED, C2Color::PRIMARIES_UNSPECIFIED,
                    C2Color::TRANSFER_UNSPECIFIED, C2Color::MATRIX_UNSPECIFIED))
            .withFields({
                C2F(mCodedColorAspects, range).inRange(
                        C2Color::RANGE_UNSPECIFIED, C2Color::RANGE_OTHER),
                C2F(mCodedColorAspects, primaries).inRange(
                        C2Color::PRIMARIES_UNSPECIFIED, C2Color::PRIMARIES_OTHER),
                C2F(mCodedColorAspects, transfer).inRange(
                        C2Color::TRANSFER_UNSPECIFIED, C2Color::TRANSFER_OTHER),
                C2F(mCodedColorAspects, matrix).inRange(
                        C2Color::MATRIX_UNSPECIFIED, C2Color::MATRIX_OTHER)})
            .withSetter(CodedColorAspectsSetter, mColorAspects)
            .build());

    addParameter(
            DefineParam(mPrependHeaderMode, C2_PARAMKEY_PREPEND_HEADER_MODE)
            .withDefault(new C2PrependHeaderModeSetting(C2Config::PREPEND_HEADER_TO_NONE))
            .withFields({C2F(mPrependHeaderMode, value).oneOf({
                    C2Config::PREPEND_HEADER_TO_NONE, C2Config::PREPEND_HEADER_TO_ALL_SYNC})})
            .withSetter(Setter<decltype(*mPrependHeaderMode)>::StrictValueWithNoDeps)
            .build());
}

C2R C2FFMPEGVideoEncodeInterface::SizeSetter(bool mayBlock __unused,
        const C2P<C2StreamPictureSizeInfo::input>& oldMe,
        C2P<C2StreamPictureSizeInfo::input>& me) {
    C2R res = C2R::Ok();
    if (!me.F(me.v.width).supportsAtAll(me.v.width)) {
        res = res.plus(C2SettingResultBuilder::BadValue(me.F(me.v.width)));
        me.set().width = oldMe.v.width;
    }
    if (!me.F(me.v.height).supportsAtAll(me.v.height)) {
        res = res.plus(C2SettingResultBuilder::BadValue(me.F(me.v.height)));
        me.set().height = oldMe.v.height;
    }
    return res;
}

C2R C2FFMPEGVideoEncodeInterface::BitrateSetter(bool mayBlock __unused,
        C2P<C2StreamBitrateInfo::output>& me) {
    if (me.v.value < kMinBitrate)
        me.set().value = kMinBitrate;
    else if (me.v.value > kMaxBitrate)
        me.set().value = kMaxBitrate;
    return C2R::Ok();
}

// QP bounds: each entry's min and max within H.264's 1..51, min not above max
C2R C2FFMPEGVideoEncodeInterface::PictureQuantizationSetter(bool mayBlock __unused,
        C2P<C2StreamPictureQuantizationTuning::output>& me) {
    for (size_t i = 0; i < me.v.flexCount(); ++i) {
        int32_t qmax = std::clamp<int32_t>(me.v.m.values[i].max, 1, 51);
        int32_t qmin = std::clamp<int32_t>(me.v.m.values[i].min, 1, qmax);
        me.set().m.values[i].max = qmax;
        me.set().m.values[i].min = qmin;
    }
    return C2R::Ok();
}

// Pictures on the engine before the first output: none in low-latency mode
C2R C2FFMPEGVideoEncodeInterface::InputDelaySetter(
        bool /* mayBlock */, C2P<C2PortActualDelayTuning::input>& me,
        const C2P<C2GlobalLowLatencyModeTuning>& lowLatency) {
    me.set().value = lowLatency.v.value ? 0 : 1;
    return C2R::Ok();
}

// No B pictures: a layer of P and B pictures keeps its P pictures only
C2R C2FFMPEGVideoEncodeInterface::GopSetter(bool mayBlock __unused,
        C2P<C2StreamGopTuning::output>& me) {
    for (size_t i = 0; i < me.v.flexCount(); ++i) {
        if (me.v.m.values[i].type_ == C2Config::picture_type_t(C2Config::P_FRAME | C2Config::B_FRAME) &&
                me.v.m.values[i].count != 0)
            me.set().m.values[i].count = 0;
    }
    return C2R::Ok();
}

// QP bounds that hold for every coded picture type (I and P): the encoder has one range
void C2FFMPEGVideoEncodeInterface::getQpRange_l(int* qmin, int* qmax) const {
    int lo = 1, hi = 51;
    for (size_t i = 0; i < mPictureQuantization->flexCount(); ++i) {
        const C2PictureQuantizationStruct& q = mPictureQuantization->m.values[i];
        if (q.type_ == C2Config::I_FRAME || q.type_ == C2Config::P_FRAME) {
            lo = std::max<int>(lo, q.min);
            hi = std::min<int>(hi, q.max);
        }
    }
    if (lo > hi)
        lo = hi;
    *qmin = lo;
    *qmax = hi;
}

// H.264 Table A-1 (Baseline): macroblocks per second, macroblocks per frame, kbit/s
static const struct {
    C2Config::level_t level;
    uint32_t maxMbps, maxFs, maxBrKbps;
} kAvcLevels[] = {
    { C2Config::LEVEL_AVC_1,     1485,   99,    64 },
    { C2Config::LEVEL_AVC_1B,    1485,   99,   128 },
    { C2Config::LEVEL_AVC_1_1,   3000,  396,   192 },
    { C2Config::LEVEL_AVC_1_2,   6000,  396,   384 },
    { C2Config::LEVEL_AVC_1_3,  11880,  396,   768 },
    { C2Config::LEVEL_AVC_2,    11880,  396,  2000 },
    { C2Config::LEVEL_AVC_2_1,  19800,  792,  4000 },
    { C2Config::LEVEL_AVC_2_2,  20250, 1620,  4000 },
    { C2Config::LEVEL_AVC_3,    40500, 1620, 10000 },
    { C2Config::LEVEL_AVC_3_1, 108000, 3600, 14000 },
    { C2Config::LEVEL_AVC_3_2, 216000, 5120, 20000 },
    { C2Config::LEVEL_AVC_4,   245760, 8192, 20000 },
    { C2Config::LEVEL_AVC_4_1, 245760, 8192, 50000 },
    { C2Config::LEVEL_AVC_4_2, 522240, 8704, 50000 },
    { C2Config::LEVEL_AVC_5,   589824, 22080, 135000 },
    { C2Config::LEVEL_AVC_5_1, 983040, 36864, 240000 },
};

// The client's level if it fits the stream, else the lowest level that does (as AOSP's
// software encoders do)
C2R C2FFMPEGVideoEncodeInterface::ProfileLevelSetter(bool mayBlock __unused,
        C2P<C2StreamProfileLevelInfo::output>& me,
        const C2P<C2StreamPictureSizeInfo::input>& size,
        const C2P<C2StreamFrameRateInfo::output>& frameRate,
        const C2P<C2StreamBitrateInfo::output>& bitrate) {
    if (!me.F(me.v.profile).supportsAtAll(me.v.profile))
        me.set().profile = C2Config::PROFILE_AVC_CONSTRAINED_BASELINE;

    uint32_t mbs = ((size.v.width + 15) / 16) * ((size.v.height + 15) / 16);
    float mbps = mbs * frameRate.v.value;
    uint32_t kbps = (bitrate.v.value + 999) / 1000;
    auto fits = [&](const auto& l) {
        return mbs <= l.maxFs && mbps <= l.maxMbps && kbps <= l.maxBrKbps;
    };
    for (const auto& l : kAvcLevels)
        if (l.level == me.v.level && fits(l))
            return C2R::Ok();
    for (const auto& l : kAvcLevels) {
        if (fits(l)) {
            me.set().level = l.level;
            return C2R::Ok();
        }
    }
    ALOGD("no level fits %ux%u at %.1f fps, %u bit/s; using the highest",
          size.v.width, size.v.height, frameRate.v.value, bitrate.v.value);
    me.set().level = C2Config::LEVEL_AVC_4_2;
    return C2R::Ok();
}

C2R C2FFMPEGVideoEncodeInterface::ColorAspectsSetter(bool mayBlock __unused,
        C2P<C2StreamColorAspectsInfo::input>& me) {
    if (me.v.range > C2Color::RANGE_OTHER) me.set().range = C2Color::RANGE_OTHER;
    if (me.v.primaries > C2Color::PRIMARIES_OTHER) me.set().primaries = C2Color::PRIMARIES_OTHER;
    if (me.v.transfer > C2Color::TRANSFER_OTHER) me.set().transfer = C2Color::TRANSFER_OTHER;
    if (me.v.matrix > C2Color::MATRIX_OTHER) me.set().matrix = C2Color::MATRIX_OTHER;
    return C2R::Ok();
}

// What goes into the VUI: the input's aspects as given (the client's, or the buffers')
C2R C2FFMPEGVideoEncodeInterface::CodedColorAspectsSetter(bool mayBlock __unused,
        C2P<C2StreamColorAspectsInfo::output>& me,
        const C2P<C2StreamColorAspectsInfo::input>& coded) {
    me.set().range = coded.v.range;
    me.set().primaries = coded.v.primaries;
    me.set().transfer = coded.v.transfer;
    me.set().matrix = coded.v.matrix;
    return C2R::Ok();
}

} // namespace android
