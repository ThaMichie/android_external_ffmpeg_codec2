/*
 * Copyright 2022 Michael Goffioul <michael.goffioul@gmail.com>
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

#define LOG_TAG "C2FFMPEGVideoDecodeComponent"
#include <android-base/properties.h>
#include <log/log.h>
#include <algorithm>
#include <optional>

#include <SimpleC2Interface.h>
#include "C2FFMPEGVideoDecodeComponent.h"
#include "ffmpeg_hwaccel.h"
#include "libavutil/pixdesc.h"

#include <android/hardware/graphics/common/1.0/types.h>
#include <aidl/android/hardware/graphics/common/PlaneLayoutComponentType.h>
#include <C2AllocatorGralloc.h>
#include <sys/stat.h>
#include <ui/GraphicBufferMapper.h>
#include <unistd.h>

using android::hardware::graphics::common::V1_0::BufferUsage;

#define DEBUG_FRAMES 0
#define DEBUG_WORKQUEUE 0
#define DEBUG_EXTRADATA 0

namespace android {

// Frames come from hardware: a hardware decoder (AV_CODEC_CAP_HARDWARE) or a software
// decoder running a hwaccel (envideo on the Tegra X1: NVDEC). Both download NV12/P010,
// so both get YUV 4:2:0 semi-planar output buffers and getOutputBuffer() copies planes
// instead of converting to planar YV12 with swscale.
static bool hasHwOutput(const AVCodecContext* ctx) {
    return (ctx->codec->capabilities & AV_CODEC_CAP_HARDWARE) || ctx->hw_device_ctx;
}

C2FFMPEGVideoDecodeComponent::C2FFMPEGVideoDecodeComponent(
        const C2FFMPEGComponentInfo* componentInfo,
        const std::shared_ptr<C2FFMPEGVideoDecodeInterface>& intf)
    : SimpleC2Component(std::make_shared<SimpleInterface<C2FFMPEGVideoDecodeInterface>>(componentInfo->name, 0, intf)),
      mInfo(componentInfo),
      mIntf(intf),
      mCodecID(componentInfo->codecID),
      mCtx(NULL),
      mImgConvertCtx(NULL),
      mFrame(NULL),
      mPacket(NULL),
      mFFMPEGInitialized(false),
      mCodecAlreadyOpened(false),
      mExtradataReady(false),
      mEOSSignalled(false) {
    ALOGD("C2FFMPEGVideoDecodeComponent: mediaType = %s", componentInfo->mediaType);
}

C2FFMPEGVideoDecodeComponent::~C2FFMPEGVideoDecodeComponent() {
    ALOGD("~C2FFMPEGVideoDecodeComponent: mCtx = %p", mCtx);
    onRelease();
}

c2_status_t C2FFMPEGVideoDecodeComponent::initDecoder() {
    mCodedPrimaries = mCodedTransfer = mCodedMatrix = mCodedRange = -1;
    mOutputHalFormat = 0;
    // Zero-copy output is off until it has passed its tablet test (rollout switch, read
    // when the decoder starts; the copy path is the default)
    mZeroCopy = base::GetBoolProperty("vendor.codec2.ffmpeg.zerocopy", false);
    mBlockLayouts.clear();
    if (! mFFMPEGInitialized) {
        if (initFFmpeg() != C2_OK) {
            ALOGE("initDecoder: FFMPEG initialization failed.");
            return C2_NO_INIT;
        }
        mFFMPEGInitialized = true;
    }

    mCtx = avcodec_alloc_context3(NULL);
    if (! mCtx) {
        ALOGE("initDecoder: avcodec_alloc_context failed.");
        return C2_NO_MEMORY;
    }

    C2StreamPictureSizeInfo::output size(0u, 320, 240);
    c2_status_t err = mIntf->query({ &size }, {}, C2_DONT_BLOCK, nullptr);
    if (err != C2_OK) {
        ALOGE("initDecoder: cannot query picture size, err = %d", err);
    }

    mCtx->codec_type = AVMEDIA_TYPE_VIDEO;
    mCtx->codec_id = mCodecID;
    mCtx->extradata_size = 0;
    mCtx->extradata = NULL;
    mCtx->width = size.width;
    mCtx->height = size.height;

    mCtx->workaround_bugs   = 1;
    mCtx->idct_algo         = 0;
    mCtx->skip_frame        = AVDISCARD_DEFAULT;
    mCtx->skip_idct         = AVDISCARD_DEFAULT;
    mCtx->skip_loop_filter  = AVDISCARD_DEFAULT;
    mCtx->error_concealment = 3;
    mCtx->thread_count      = base::GetIntProperty("debug.ffmpeg_codec2.threads", 0);

    if (base::GetBoolProperty("debug.ffmpeg_codec2.fast", false)) {
        mCtx->flags2 |= AV_CODEC_FLAG2_FAST;
    }

    ALOGD("initDecoder: %p [%s], %d x %d, %s",
          mCtx, avcodec_get_name(mCtx->codec_id), size.width, size.height, mInfo->mediaType);

    return C2_OK;
}

void C2FFMPEGVideoDecodeComponent::findDecoders() {
    void *iter = NULL;
    const AVCodec *codec;

    // Iterate through all compiled FFmpeg codecs dynamically
    while ((codec = av_codec_iterate(&iter))) {
        if (!av_codec_is_decoder(codec) || codec->id != mCodecID ||
            !(codec->capabilities & AV_CODEC_CAP_HARDWARE))
            continue;

        mCtx->codec = codec;
        ffmpeg_hwaccel_init(mCtx);

        if (avcodec_open2(mCtx, mCtx->codec, NULL) == 0)
            return;

        onReset();
    }

    // Should be the software decoder
    mCtx->codec = avcodec_find_decoder(mCodecID);
    ffmpeg_hwaccel_init(mCtx);

    if (avcodec_open2(mCtx, mCtx->codec, NULL) < 0)
        onReset();
}

c2_status_t C2FFMPEGVideoDecodeComponent::openDecoder() {
    if (mCodecAlreadyOpened) {
        return C2_OK;
    }

    // Can't change extradata after opening the decoder.
#if DEBUG_EXTRADATA
    ALOGD("openDecoder: extradata_size = %d", mCtx->extradata_size);
#endif
    mExtradataReady = true;

    // Find decoder again as codec_id may have changed.
    findDecoders();
    if (! mCtx->codec) {
        ALOGE("openDecoder: ffmpeg video decoder failed to find codec %d", mCtx->codec_id);
        return C2_NOT_FOUND;
    }
    mCodecAlreadyOpened = true;

    ALOGD("openDecoder: opening ffmpeg decoder(%s): threads = %d, hw = %s",
          avcodec_get_name(mCtx->codec_id), mCtx->thread_count, mCtx->hw_device_ctx ? "yes" : "no");

    ALOGD("openDecoder: open ffmpeg video decoder(%s) profile(%s) success, caps = %08x",
          avcodec_get_name(mCtx->codec_id),
          avcodec_profile_name(mCtx->codec_id, mCtx->profile),
          mCtx->codec->capabilities);

    mFrame = av_frame_alloc();
    if (! mFrame) {
        ALOGE("openDecoder: oom for video frame");
        return C2_NO_MEMORY;
    }

    return C2_OK;
}

void C2FFMPEGVideoDecodeComponent::deInitDecoder() {
    ALOGD("%p deInitDecoder: %p", this, mCtx);
    if (mCtx) {
        if (avcodec_is_open(mCtx)) {
            avcodec_flush_buffers(mCtx);
        }
        ffmpeg_hwaccel_deinit(mCtx);
        avcodec_free_context(&mCtx);
        mCodecAlreadyOpened = false;
    }
    if (mFrame) {
        av_frame_free(&mFrame);
        mFrame = NULL;
    }
    if (mPacket) {
        av_packet_free(&mPacket);
        mPacket = NULL;
    }
    if (mImgConvertCtx) {
        sws_freeContext(mImgConvertCtx);
        mImgConvertCtx = NULL;
    }
    mEOSSignalled = false;
    mExtradataReady = false;
    mPendingWorkQueue.clear();
}

c2_status_t C2FFMPEGVideoDecodeComponent::processCodecConfig(C2ReadView* inBuffer) {
    int orig_extradata_size = mCtx->extradata_size;
    int add_extradata_size = inBuffer->capacity();

#if DEBUG_EXTRADATA
    ALOGD("processCodecConfig: add = %u, current = %d", add_extradata_size, orig_extradata_size);
#endif
    if (! mExtradataReady) {
        mCtx->extradata_size += add_extradata_size;
        mCtx->extradata = (uint8_t *) realloc(mCtx->extradata, mCtx->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (! mCtx->extradata) {
            ALOGE("processCodecConfig: ffmpeg video decoder failed to alloc extradata memory.");
            return C2_NO_MEMORY;
        }
        memcpy(mCtx->extradata + orig_extradata_size, inBuffer->data(), add_extradata_size);
        memset(mCtx->extradata + mCtx->extradata_size, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    }
    else {
        ALOGW("processCodecConfig: decoder is already opened, ignoring...");
    }

    return C2_OK;
}

c2_status_t C2FFMPEGVideoDecodeComponent::sendInputBuffer(
        C2ReadView *inBuffer, int64_t timestamp) {
    if (!mPacket) {
        mPacket = av_packet_alloc();
        if (!mPacket) {
            ALOGE("sendInputBuffer: oom for video packet");
            return C2_NO_MEMORY;
        }
    }

    mPacket->data = inBuffer ? const_cast<uint8_t *>(inBuffer->data()) : NULL;
    mPacket->size = inBuffer ? inBuffer->capacity() : 0;
    mPacket->pts = timestamp;
    mPacket->dts = AV_NOPTS_VALUE;

    int err = avcodec_send_packet(mCtx, mPacket);

    if (err < 0 && err != AVERROR(EAGAIN) && err != AVERROR_EOF &&
        mCtx->codec->capabilities & AV_CODEC_CAP_HARDWARE) {
        onReset();

        // Should be the software decoder
        mCtx->codec = avcodec_find_decoder(mCodecID);
        ffmpeg_hwaccel_init(mCtx);

        if (avcodec_open2(mCtx, mCtx->codec, NULL) < 0) {
            av_packet_unref(mPacket);
            return C2_BAD_STATE; // SW initialization failed
        }

        // Resubmit the exact same packet to the new SW decoder seamlessly
        err = avcodec_send_packet(mCtx, mPacket);
    }

    av_packet_unref(mPacket);

    if (err < 0) {
        ALOGE("sendInputBuffer: failed to send data (%d) to decoder: %s (%08x)",
              inBuffer->capacity(), av_err2str(err), err);
        if (err == AVERROR(EAGAIN)) {
            // Frames must be read first, notify main decoding loop.
            ALOGD("sendInputBuffer: returning C2_BAD_STATE");
            return C2_BAD_STATE;
        }
        // Otherwise don't send error to client.
    }

    return C2_OK;
}

c2_status_t C2FFMPEGVideoDecodeComponent::receiveFrame(bool* hasPicture) {
    int err = avcodec_receive_frame(mCtx, mFrame);

    *hasPicture = false;
    if (err == 0) {
        // Hardware frames that can go straight into the output block stay on the device
        if (!mZeroCopy || !ffmpeg_hwaccel_can_zero_copy(mFrame))
            err = ffmpeg_hwaccel_get_frame(mCtx, mFrame);
        if (err == 0) {
            *hasPicture = true;
        } else {
            ALOGE("receiveFrame: failed to receive frame from HW decoder err = %d", err);
            // Don't send error to client, skip frame!
        }
    } else if (err != AVERROR(EAGAIN) && err != AVERROR_EOF) {
        ALOGE("receiveFrame: failed to receive frame from decoder err = %d", err);
        // Don't report error to client.
    }

    return C2_OK;
}

// FFmpeg's colour code points (AVCOL_*, ISO/IEC 23091-2) to Codec2's, as AOSP's
// ColorUtils::convertIsoColorAspectsToCodecAspects and C2Mapper map them
static C2Color::primaries_t toC2Primaries(int v) {
    switch (v) {
        case AVCOL_PRI_RESERVED0:
        case AVCOL_PRI_UNSPECIFIED: return C2Color::PRIMARIES_UNSPECIFIED;
        case AVCOL_PRI_BT709:       return C2Color::PRIMARIES_BT709;
        case AVCOL_PRI_BT470M:      return C2Color::PRIMARIES_BT470_M;
        case AVCOL_PRI_BT470BG:     return C2Color::PRIMARIES_BT601_625;
        case AVCOL_PRI_SMPTE170M:
        case AVCOL_PRI_SMPTE240M:   return C2Color::PRIMARIES_BT601_525;
        case AVCOL_PRI_FILM:        return C2Color::PRIMARIES_GENERIC_FILM;
        case AVCOL_PRI_BT2020:      return C2Color::PRIMARIES_BT2020;
        case AVCOL_PRI_SMPTE431:    return C2Color::PRIMARIES_RP431;
        case AVCOL_PRI_SMPTE432:    return C2Color::PRIMARIES_EG432;
        case AVCOL_PRI_EBU3213:     return C2Color::PRIMARIES_EBU3213;
        default:                    return C2Color::PRIMARIES_OTHER;
    }
}

static C2Color::transfer_t toC2Transfer(int v) {
    switch (v) {
        case AVCOL_TRC_RESERVED0:
        case AVCOL_TRC_UNSPECIFIED:  return C2Color::TRANSFER_UNSPECIFIED;
        case AVCOL_TRC_BT709:
        case AVCOL_TRC_SMPTE170M:
        case AVCOL_TRC_BT2020_10:
        case AVCOL_TRC_BT2020_12:    return C2Color::TRANSFER_170M;
        case AVCOL_TRC_GAMMA22:      return C2Color::TRANSFER_GAMMA22;
        case AVCOL_TRC_GAMMA28:      return C2Color::TRANSFER_GAMMA28;
        case AVCOL_TRC_SMPTE240M:    return C2Color::TRANSFER_240M;
        case AVCOL_TRC_LINEAR:       return C2Color::TRANSFER_LINEAR;
        case AVCOL_TRC_IEC61966_2_4: return C2Color::TRANSFER_XVYCC;
        case AVCOL_TRC_BT1361_ECG:   return C2Color::TRANSFER_BT1361;
        case AVCOL_TRC_IEC61966_2_1: return C2Color::TRANSFER_SRGB;
        case AVCOL_TRC_SMPTE2084:    return C2Color::TRANSFER_ST2084;
        case AVCOL_TRC_SMPTE428:     return C2Color::TRANSFER_ST428;
        case AVCOL_TRC_ARIB_STD_B67: return C2Color::TRANSFER_HLG;
        default:                     return C2Color::TRANSFER_OTHER;
    }
}

static C2Color::matrix_t toC2Matrix(int v) {
    switch (v) {
        case AVCOL_SPC_UNSPECIFIED: return C2Color::MATRIX_UNSPECIFIED;
        case AVCOL_SPC_BT709:       return C2Color::MATRIX_BT709;
        case AVCOL_SPC_FCC:         return C2Color::MATRIX_FCC47_73_682;
        case AVCOL_SPC_BT470BG:
        case AVCOL_SPC_SMPTE170M:   return C2Color::MATRIX_BT601;
        case AVCOL_SPC_SMPTE240M:   return C2Color::MATRIX_240M;
        case AVCOL_SPC_BT2020_NCL:  return C2Color::MATRIX_BT2020;
        case AVCOL_SPC_BT2020_CL:   return C2Color::MATRIX_BT2020_CONSTANT;
        default:                    return C2Color::MATRIX_OTHER;
    }
}

static C2Color::range_t toC2Range(int v) {
    switch (v) {
        case AVCOL_RANGE_MPEG: return C2Color::RANGE_LIMITED;
        case AVCOL_RANGE_JPEG: return C2Color::RANGE_FULL;
        // no full-range flag in the bitstream means limited range (as AOSP reads VUI)
        default:               return C2Color::RANGE_LIMITED;
    }
}

// Publish the bitstream's colour description when it changes, so the output buffers
// (and from them the layer's dataspace) carry it instead of a guess from the frame size
void C2FFMPEGVideoDecodeComponent::updateColorAspects() {
    if (mFrame->color_primaries == mCodedPrimaries && mFrame->color_trc == mCodedTransfer &&
        mFrame->colorspace == mCodedMatrix && mFrame->color_range == mCodedRange) {
        return;
    }
    mCodedPrimaries = mFrame->color_primaries;
    mCodedTransfer = mFrame->color_trc;
    mCodedMatrix = mFrame->colorspace;
    mCodedRange = mFrame->color_range;

    C2StreamColorAspectsInfo::input coded(0u, toC2Range(mCodedRange),
            toC2Primaries(mCodedPrimaries), toC2Transfer(mCodedTransfer),
            toC2Matrix(mCodedMatrix));
    std::vector<std::unique_ptr<C2SettingResult>> failures;
    c2_status_t err = mIntf->config({ &coded }, C2_MAY_BLOCK, &failures);
    if (err != C2_OK) {
        ALOGW("updateColorAspects: config failed err = %d", err);
    }
}

// Zero-copy output: the hardware frame is written into the block's gralloc buffer by the
// device (envideo: VIC), with no download to system memory and no CPU copy. Needs the
// block's plane layout, which gralloc's mapper reports; a layout the device can't write
// (e.g. a pitch VIC can't use) turns zero-copy off for this decoder instance.
bool C2FFMPEGVideoDecodeComponent::writeHwFrameToBlock(
        const std::shared_ptr<C2GraphicBlock>& block) {
    using aidl::android::hardware::graphics::common::PlaneLayoutComponentType;

    // A plain copy of the C2 handle's ints and fds: deleted, not closed
    native_handle_t* handle = UnwrapNativeCodec2GrallocHandle(block->handle());
    if (!handle) {
        mZeroCopy = false;
        return false;
    }

    bool written = false;
    int fd = handle->numFds > 0 ? handle->data[0] : -1;
    struct stat st;
    if (fd >= 0 && fstat(fd, &st) == 0) {
        const auto key = std::make_pair(static_cast<uint64_t>(st.st_dev),
                                        static_cast<uint64_t>(st.st_ino));
        auto it = mBlockLayouts.find(key);
        if (it == mBlockLayouts.end()) {
            GraphicBufferMapper& mapper = GraphicBufferMapper::get();
            buffer_handle_t imported = nullptr;
            std::vector<ui::PlaneLayout> planes;
            uint64_t modifier = 0x00ffffffffffffffULL; // DRM_FORMAT_MOD_INVALID
            bool ok = mapper.importBufferNoValidate(handle, &imported) == OK &&
                      mapper.getPlaneLayouts(imported, &planes) == OK;
            if (ok && mapper.getPixelFormatModifier(imported, &modifier) != OK)
                modifier = 0x00ffffffffffffffULL;
            if (imported)
                mapper.freeBuffer(imported);

            // NV12: luma, then interleaved chroma with Cb first
            ok = ok && planes.size() == 2;
            if (ok) {
                ok = false;
                for (const auto& c : planes[1].components) {
                    if (c.type.value == static_cast<int64_t>(PlaneLayoutComponentType::CB))
                        ok = c.offsetInBits == 0;
                }
            }
            off_t end = ok ? lseek(fd, 0, SEEK_END) : -1;
            if (end <= 0) {
                ALOGI("writeHwFrameToBlock: no usable NV12 plane layout, copying frames");
                mZeroCopy = false;
            } else {
                BlockLayout layout = {
                    .size = static_cast<size_t>(end),
                    .modifier = modifier,
                    .offsets = { static_cast<size_t>(planes[0].offsetInBytes),
                                 static_cast<size_t>(planes[1].offsetInBytes) },
                    .pitches = { static_cast<size_t>(planes[0].strideInBytes),
                                 static_cast<size_t>(planes[1].strideInBytes) },
                };
                it = mBlockLayouts.emplace(key, layout).first;
            }
        }

        if (it != mBlockLayouts.end()) {
            const BlockLayout& l = it->second;
            int err = ffmpeg_hwaccel_transfer_to_dmabuf(mFrame, fd, l.size, l.modifier,
                                                        l.offsets, l.pitches);
            if (err == 0) {
                written = true;
            } else {
                char msg[AV_ERROR_MAX_STRING_SIZE] = {};
                av_strerror(err, msg, sizeof(msg));
                ALOGI("writeHwFrameToBlock: the device can't write this block (%s), copying frames",
                      msg);
                mZeroCopy = false;
            }
        }
    } else {
        mZeroCopy = false;
    }

    native_handle_delete(handle);
    return written;
}

c2_status_t C2FFMPEGVideoDecodeComponent::getOutputBuffer(C2GraphicView* outBuffer) {
    uint8_t* data[4];
    int linesize[4];
    C2PlanarLayout layout = outBuffer->layout();
    struct SwsContext* currentImgConvertCtx = mImgConvertCtx;
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get((AVPixelFormat)mFrame->format);
    enum AVPixelFormat outpixfmt = AV_PIX_FMT_NV12;
    // the block's format decides: P010 only when the client asked for it, otherwise
    // swscale converts 10-bit frames to 8 bits
    if (mOutputHalFormat == HAL_PIXEL_FORMAT_YCBCR_P010)
        outpixfmt = AV_PIX_FMT_P010;
    else if (!hasHwOutput(mCtx) ||
        layout.planes[C2PlanarLayout::PLANE_U].colInc == 1)
        outpixfmt = AV_PIX_FMT_YUV420P;
    (void)desc;

    data[0] = outBuffer->data()[C2PlanarLayout::PLANE_Y];
    data[1] = outBuffer->data()[C2PlanarLayout::PLANE_U];
    linesize[0] = layout.planes[C2PlanarLayout::PLANE_Y].rowInc;
    linesize[1] = layout.planes[C2PlanarLayout::PLANE_U].rowInc;

    if (outpixfmt == AV_PIX_FMT_YUV420P) {
        data[2] = outBuffer->data()[C2PlanarLayout::PLANE_V];
        linesize[2] = layout.planes[C2PlanarLayout::PLANE_V].rowInc;
    }

    mImgConvertCtx = sws_getCachedContext(currentImgConvertCtx,
           mFrame->width, mFrame->height, (AVPixelFormat)mFrame->format,
           mFrame->width, mFrame->height, outpixfmt,
           SWS_BICUBIC, NULL, NULL, NULL);
    if (mImgConvertCtx && mImgConvertCtx != currentImgConvertCtx) {
        ALOGD("getOutputBuffer: created video converter - %s => %s",
              av_get_pix_fmt_name((AVPixelFormat)mFrame->format), av_get_pix_fmt_name(outpixfmt));

    } else if (! mImgConvertCtx) {
        ALOGE("getOutputBuffer: cannot initialize the conversion context");
        return C2_NO_MEMORY;
    }

    sws_scale(mImgConvertCtx, mFrame->data, mFrame->linesize,
              0, mFrame->height, data, linesize);

    return C2_OK;
}

static void fillEmptyWork(const std::unique_ptr<C2Work>& work) {
    work->worklets.front()->output.flags =
        (C2FrameData::flags_t)(work->input.flags & C2FrameData::FLAG_END_OF_STREAM);
    work->worklets.front()->output.buffers.clear();
    work->worklets.front()->output.ordinal = work->input.ordinal;
    work->workletsProcessed = 1u;
    work->result = C2_OK;
#if DEBUG_WORKQUEUE
    ALOGD("WorkQueue: drop idx=%" PRIu64 ", ts=%" PRIu64,
          work->input.ordinal.frameIndex.peeku(), work->input.ordinal.timestamp.peeku());
#endif
}

static bool comparePendingWork(const PendingWork& w1, const PendingWork& w2) {
    return w1.second < w2.second;
}

void C2FFMPEGVideoDecodeComponent::pushPendingWork(const std::unique_ptr<C2Work>& work) {
    uint32_t outputDelay = mIntf->getOutputDelay();

    if (mPendingWorkQueue.size() >= outputDelay) {
        uint32_t newOutputDelay = outputDelay;
        std::vector<std::unique_ptr<C2Param>> configUpdate;

        switch (mCtx->codec_id) {
            case AV_CODEC_ID_HEVC:
            case AV_CODEC_ID_H264:
                // Increase output delay step-wise.
                if (outputDelay >= 18u) {
                    newOutputDelay = 34u;
                } else if (outputDelay >= 8u) {
                    newOutputDelay = 18u;
                } else {
                    newOutputDelay = 8u;
                }
                break;
            default:
                // Other codecs use constant output delay.
                break;
        }

        if (newOutputDelay != outputDelay) {
            C2PortActualDelayTuning::output delay(newOutputDelay);
            std::vector<std::unique_ptr<C2SettingResult>> failures;
            int err;

            err = mIntf->config({ &delay }, C2_MAY_BLOCK, &failures);
            if (err == C2_OK) {
                ALOGD("WorkQueue: queue full, output delay set to %u", newOutputDelay);
                configUpdate.push_back(C2Param::Copy(delay));
            } else {
                ALOGE("WorkQueue: output delay update to %u failed err = %d",
                      newOutputDelay, err);
            }
        }

        auto fillEmptyWorkWithConfigUpdate = [&configUpdate](const std::unique_ptr<C2Work>& work) {
            fillEmptyWork(work);
            work->worklets.front()->output.configUpdate = std::move(configUpdate);
        };

        finish(mPendingWorkQueue.front().first, fillEmptyWorkWithConfigUpdate);
        mPendingWorkQueue.pop_front();
    }
#if DEBUG_WORKQUEUE
    ALOGD("WorkQueue: push idx=%" PRIu64 ", ts=%" PRIu64,
          work->input.ordinal.frameIndex.peeku(), work->input.ordinal.timestamp.peeku());
#endif
    mPendingWorkQueue.push_back(PendingWork(work->input.ordinal.frameIndex.peeku(),
                                            work->input.ordinal.timestamp.peeku()));
    std::sort(mPendingWorkQueue.begin(), mPendingWorkQueue.end(), comparePendingWork);
}

void C2FFMPEGVideoDecodeComponent::popPendingWork(const std::unique_ptr<C2Work>& work) {
    uint64_t index = work->input.ordinal.frameIndex.peeku();
    auto it = std::find_if(mPendingWorkQueue.begin(), mPendingWorkQueue.end(),
                           [index](const PendingWork& pWork) { return index == pWork.first; });

#if DEBUG_WORKQUEUE
    ALOGD("WorkQueue: pop idx=%" PRIu64 ", ts=%" PRIu64,
          work->input.ordinal.frameIndex.peeku(), work->input.ordinal.timestamp.peeku());
#endif

    if (it != mPendingWorkQueue.end()) {
        mPendingWorkQueue.erase(it);
    }
#if DEBUG_WORKQUEUE
    else {
        ALOGD("WorkQueue: pop work not found idx=%" PRIu64 ", ts=%" PRIu64,
              work->input.ordinal.frameIndex.peeku(), work->input.ordinal.timestamp.peeku());
    }
#endif
    prunePendingWorksUntil(work);
}

void C2FFMPEGVideoDecodeComponent::prunePendingWorksUntil(const std::unique_ptr<C2Work>& work) {
#if DEBUG_WORKQUEUE
    ALOGD("WorkQueue: prune until idx=%" PRIu64 ", ts=%" PRIu64,
          work->input.ordinal.frameIndex.peeku(), work->input.ordinal.timestamp.peeku());
#endif
    // Drop all works with a PTS earlier than provided argument.
    while (mPendingWorkQueue.size() > 0 &&
           mPendingWorkQueue.front().second < work->input.ordinal.timestamp.peeku()) {
        finish(mPendingWorkQueue.front().first, fillEmptyWork);
        mPendingWorkQueue.pop_front();
    }
}

c2_status_t C2FFMPEGVideoDecodeComponent::onInit() {
    ALOGD("onInit");
    return initDecoder();
}

c2_status_t C2FFMPEGVideoDecodeComponent::onStop() {
    ALOGD("onStop");
    // A stopped component can be started again without a reset (MediaCodec
    // stop() -> configure() -> start()). Return to the state after onInit(), as
    // AOSP's soft decoders do in onStop(): otherwise mEOSSignalled from the last
    // session makes process() ignore every new work item.
    deInitDecoder();
    return initDecoder();
}

void C2FFMPEGVideoDecodeComponent::onReset() {
    ALOGD("onReset");
    deInitDecoder();
    initDecoder();
}

void C2FFMPEGVideoDecodeComponent::onRelease() {
    ALOGD("onRelease");
    deInitDecoder();
    if (mFFMPEGInitialized) {
        deInitFFmpeg();
        mFFMPEGInitialized = false;
    }
}

c2_status_t C2FFMPEGVideoDecodeComponent::onFlush_sm() {
    ALOGD("onFlush_sm");
    if (mCtx && avcodec_is_open(mCtx)) {
        // Make sure that the next buffer output does not still
        // depend on fragments from the last one decoded.
        avcodec_flush_buffers(mCtx);
        mEOSSignalled = false;
    }
    return C2_OK;
}

c2_status_t C2FFMPEGVideoDecodeComponent::outputFrame(
    const std::unique_ptr<C2Work>& work,
    const std::shared_ptr<C2BlockPool> &pool
) {
    c2_status_t err;
    std::vector<std::unique_ptr<C2Param>> configUpdate;

#if DEBUG_FRAMES
    ALOGD("outputFrame: pts=%" PRId64 " dts=%" PRId64 " ts=%" PRId64 " - %d x %d (%x)",
          mFrame->pts, mFrame->pkt_dts, mFrame->best_effort_timestamp, mFrame->width, mFrame->height, mFrame->format);
#endif

    if (mFrame->width != mIntf->getWidth() || mFrame->height != mIntf->getHeight()) {
        ALOGD("outputFrame: video params changed - %d x %d (%x)", mFrame->width, mFrame->height, mFrame->format);

        C2StreamPictureSizeInfo::output size(0u, mFrame->width, mFrame->height);
        std::vector<std::unique_ptr<C2SettingResult>> failures;

        err = mIntf->config({ &size }, C2_MAY_BLOCK, &failures);
        if (err == OK) {
            configUpdate.push_back(C2Param::Copy(size));
            mCtx->width = mFrame->width;
            mCtx->height = mFrame->height;
        } else {
            ALOGE("outputFrame: config update failed err = %d", err);
            return C2_CORRUPTED;
        }
    }

    updateColorAspects();

    // A hardware frame (zero-copy) has the frames context's software format
    AVPixelFormat swFormat = (AVPixelFormat)mFrame->format;
    if (mFrame->hw_frames_ctx)
        swFormat = ((const AVHWFramesContext *)mFrame->hw_frames_ctx->data)->sw_format;
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(swFormat);
    int32_t bufpixfmt = HAL_PIXEL_FORMAT_YCBCR_420_888;
    // getOutputBuffer() fills the block on the CPU, so CPU_WRITE belongs in the usage
    // for hardware frames too (gralloc may refuse a CPU lock the usage did not ask for)
    uint64_t usage = static_cast<uint64_t>(C2MemoryUsage::CPU_READ) |
                     static_cast<uint64_t>(C2MemoryUsage::CPU_WRITE) |
                     static_cast<uint64_t>(BufferUsage::VIDEO_DECODER);
    if (desc && desc->comp[0].depth == 10 &&
        mIntf->getPixelFormatInfo()->value == HAL_PIXEL_FORMAT_YCBCR_P010) {
        // 10-bit output, as the client configured (both hw and sw frames)
        bufpixfmt = HAL_PIXEL_FORMAT_YCBCR_P010;
    } else if (!hasHwOutput(mCtx)) {
        bufpixfmt = HAL_PIXEL_FORMAT_YV12;
        usage = static_cast<uint64_t>(C2MemoryUsage::CPU_READ) |
                static_cast<uint64_t>(C2MemoryUsage::CPU_WRITE);
    }
    if (bufpixfmt != mOutputHalFormat) {
        // tell the client which format the buffers now have (CCodec sizes and converts
        // its output buffers from it); YV12 and flexible 4:2:0 are both 8-bit 4:2:0
        int32_t clientFormat = bufpixfmt == HAL_PIXEL_FORMAT_YCBCR_P010
                ? HAL_PIXEL_FORMAT_YCBCR_P010 : HAL_PIXEL_FORMAT_YCBCR_420_888;
        C2StreamPixelFormatInfo::output pixelFormat(0u, clientFormat);
        configUpdate.push_back(C2Param::Copy(pixelFormat));
        mOutputHalFormat = bufpixfmt;
    }

    const C2MemoryUsage memoryUsage(usage);
    std::shared_ptr<C2GraphicBlock> block;

    err = pool->fetchGraphicBlock(mFrame->width, mFrame->height, bufpixfmt, memoryUsage, &block);

    if (err != C2_OK) {
        ALOGE("outputFrame: failed to fetch graphic block %d x %d (%x) err = %d",
              mFrame->width, mFrame->height, bufpixfmt, err);
        return C2_CORRUPTED;
    }

    bool written = false;
    if (mFrame->hw_frames_ctx) {
        written = writeHwFrameToBlock(block);
        if (!written) {
            int dlErr = ffmpeg_hwaccel_get_frame(mCtx, mFrame);
            if (dlErr < 0) {
                ALOGE("outputFrame: failed to download the frame err = %d", dlErr);
                return C2_CORRUPTED;
            }
        }
    }

    // The CPU mapping stays alive until the buffer has gone out, as before zero-copy
    std::optional<C2GraphicView> wView;
    if (written) {
        err = C2_OK;
    } else {
        wView.emplace(block->map().get());

        err = wView->error();
        if (err != C2_OK) {
            ALOGE("outputFrame: graphic view map failed err = %d", err);
            return C2_CORRUPTED;
        }

        err = getOutputBuffer(&*wView);
    }
    if (err == C2_OK) {
        std::shared_ptr<C2Buffer> buffer = createGraphicBuffer(std::move(block), C2Rect(mFrame->width, mFrame->height));

        buffer->setInfo(mIntf->getPixelFormatInfo());
        buffer->setInfo(mIntf->getColorAspects());

        if (work && c2_cntr64_t(mFrame->best_effort_timestamp) == work->input.ordinal.frameIndex) {
            prunePendingWorksUntil(work);
            work->worklets.front()->output.configUpdate = std::move(configUpdate);
            work->worklets.front()->output.buffers.clear();
            work->worklets.front()->output.buffers.push_back(buffer);
            work->worklets.front()->output.ordinal = work->input.ordinal;
            work->workletsProcessed = 1u;
            work->result = C2_OK;
        } else {
            auto fillWork = [buffer, &configUpdate, this](const std::unique_ptr<C2Work>& work) {
                popPendingWork(work);
                work->worklets.front()->output.configUpdate = std::move(configUpdate);
                work->worklets.front()->output.flags = (C2FrameData::flags_t)0;
                work->worklets.front()->output.buffers.clear();
                work->worklets.front()->output.buffers.push_back(buffer);
                work->worklets.front()->output.ordinal = work->input.ordinal;
                work->workletsProcessed = 1u;
                work->result = C2_OK;
#if DEBUG_FRAMES
                ALOGD("outputFrame: work(finish) idx=%" PRIu64 ", processed=%u, result=%d",
                      work->input.ordinal.frameIndex.peeku(), work->workletsProcessed, work->result);
#endif
            };

            finish(mFrame->best_effort_timestamp, fillWork);
        }
    } else {
        return err;
    }

    return C2_OK;
}

void C2FFMPEGVideoDecodeComponent::process(
    const std::unique_ptr<C2Work> &work,
    const std::shared_ptr<C2BlockPool> &pool
) {
    size_t inSize = 0u;
    bool eos = (work->input.flags & C2FrameData::FLAG_END_OF_STREAM);
    C2ReadView rView = mDummyReadView;
    bool hasInputBuffer = false;

    if (! work->input.buffers.empty()) {
        rView = work->input.buffers[0]->data().linearBlocks().front().map().get();
        inSize = rView.capacity();
        hasInputBuffer = true;
    }

#if DEBUG_FRAMES
    ALOGD("process: input flags=%08x ts=%lu idx=%lu #buf=%lu[%lu] #conf=%lu #info=%lu",
          work->input.flags, work->input.ordinal.timestamp.peeku(), work->input.ordinal.frameIndex.peeku(),
          work->input.buffers.size(), inSize, work->input.configUpdate.size(), work->input.infoBuffers.size());
#endif

    if (mEOSSignalled) {
        ALOGE("process: ignoring work while EOS reached");
        work->workletsProcessed = 0u;
        work->result = C2_BAD_VALUE;
        return;
    }

    if (hasInputBuffer && rView.error()) {
        ALOGE("process: read view map failed err = %d", rView.error());
        work->workletsProcessed = 0u;
        work->result = rView.error();
        return;
    }

    // In all cases the work is marked as completed.
    //
    // There is not always a 1:1 mapping between input and output frames, in particular for
    // interlaced content. Keeping the corresponding worklets in the queue quickly fills it
    // in and stalls the decoder. But there's no obvious mechanism to determine, from
    // FFMPEG API, whether a given packet will produce an output frame and the worklet should
    // be kept around so it can be completed when the frame is produced.
    //
    // NOTE: This has an impact on the drain operation.

    work->result = C2_OK;
    work->worklets.front()->output.flags = (C2FrameData::flags_t)0;
    work->workletsProcessed = 0u;

    if (inSize || (eos && mCodecAlreadyOpened)) {
        c2_status_t err = C2_OK;

        if (work->input.flags & C2FrameData::FLAG_CODEC_CONFIG) {
            work->workletsProcessed = 1u;
            work->result = processCodecConfig(&rView);
            return;
        }

        if (! mCodecAlreadyOpened) {
            err = openDecoder();
            if (err != C2_OK) {
                work->workletsProcessed = 1u;
                work->result = err;
                return;
            }
        }

        bool inputConsumed = false;
        bool outputAvailable = true;
        bool hasPicture = false;
#if DEBUG_FRAMES
        int outputFrameCount = 0;
#endif

        while (!inputConsumed || outputAvailable) {
            if (!inputConsumed) {
                err = sendInputBuffer(&rView, work->input.ordinal.frameIndex.peekll());
                if (err == C2_OK) {
                    inputConsumed = true;
                    outputAvailable = true;
                    work->input.buffers.clear();
                } else if (err != C2_BAD_STATE) {
                    work->workletsProcessed = 1u;
                    work->result = err;
                    return;
                }
            }

            if (outputAvailable) {
                hasPicture = false;
                err = receiveFrame(&hasPicture);
                if (err != C2_OK) {
                    work->workletsProcessed = 1u;
                    work->result = err;
                    return;
                }

                if (hasPicture) {
                    err = outputFrame(work, pool);
                    if (err != C2_OK) {
                        work->workletsProcessed = 1u;
                        work->result = err;
                        return;
                    }
#if DEBUG_FRAMES
                    else {
                        outputFrameCount++;
                    }
#endif
                }
                else {
#if DEBUG_FRAMES
                    if (!outputFrameCount) {
                        ALOGD("process: no frame");
                    }
#endif
                    outputAvailable = false;
                }
            }
        }
    }
#if DEBUG_FRAMES
    else {
        ALOGD("process: empty work");
    }
#endif

    if (eos) {
        mEOSSignalled = true;
        work->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
        work->workletsProcessed = 1u;
    }

    if (work->workletsProcessed == 0u) {
        pushPendingWork(work);
    }

#if DEBUG_FRAMES
    ALOGD("process: work(end) idx=%" PRIu64 ", processed=%u, result=%d",
          work->input.ordinal.frameIndex.peeku(), work->workletsProcessed, work->result);
#endif
}

c2_status_t C2FFMPEGVideoDecodeComponent::drain(
    uint32_t drainMode,
    const std::shared_ptr<C2BlockPool>& pool
) {
    ALOGD("drain: mode = %u", drainMode);

    if (drainMode == NO_DRAIN) {
        ALOGW("drain: NO_DRAIN is no-op");
        return C2_OK;
    }
    if (drainMode == DRAIN_CHAIN) {
        ALOGW("drain: DRAIN_CHAIN not supported");
        return C2_OMITTED;
    }
    if (! mCodecAlreadyOpened) {
        ALOGW("drain: codec not opened yet");
        return C2_OK;
    }

    bool hasPicture = false;
    c2_status_t err = C2_OK;

    err = sendInputBuffer(NULL, 0);
    while (err == C2_OK) {
        hasPicture = false;
        err = receiveFrame(&hasPicture);
        if (hasPicture) {
            // Ignore errors at this point, just drain the decoder.
            outputFrame(nullptr, pool);
        } else {
            err = C2_NOT_FOUND;
        }
    }

    return C2_OK;
}

} // namespace android
