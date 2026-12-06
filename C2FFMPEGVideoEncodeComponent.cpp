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

#define LOG_TAG "C2FFMPEGVideoEncodeComponent"
#include <log/log.h>
#include <algorithm>
#include <cmath>
#include <mutex>

#include <android-base/properties.h>
#include <SimpleC2Interface.h>
#include "C2FFMPEGVideoEncodeComponent.h"
#include "ffmpeg_utils.h"

#include <aidl/android/hardware/graphics/common/PlaneLayoutComponentType.h>
#include <C2AllocatorGralloc.h>
#include <sys/stat.h>
#include <ui/GraphicBufferMapper.h>
#include <unistd.h>

extern "C" {
#include "libavutil/hwcontext.h"
#include "libavutil/hwcontext_drm.h"
#include "libavutil/imgutils.h"
#include "libavutil/opt.h"
}

namespace android {

static const char* encoderName(enum AVCodecID id) {
    switch (id) {
    case AV_CODEC_ID_H264: return "h264_envideo";
    default:               return nullptr;
    }
}

static int alignUp(int v, int a) { return (v + a - 1) & ~(a - 1); }

// Codec2 colour aspects to FFmpeg's (ISO/IEC 23091-2 code points); unknown values stay
// unspecified, so the VUI only states what the client said
static enum AVColorRange toAvRange(C2Color::range_t r) {
    switch (r) {
    case C2Color::RANGE_FULL:    return AVCOL_RANGE_JPEG;
    case C2Color::RANGE_LIMITED: return AVCOL_RANGE_MPEG;
    default:                     return AVCOL_RANGE_UNSPECIFIED;
    }
}
static enum AVColorPrimaries toAvPrimaries(C2Color::primaries_t p) {
    switch (p) {
    case C2Color::PRIMARIES_BT709:     return AVCOL_PRI_BT709;
    case C2Color::PRIMARIES_BT601_625: return AVCOL_PRI_BT470BG;
    case C2Color::PRIMARIES_BT601_525: return AVCOL_PRI_SMPTE170M;
    case C2Color::PRIMARIES_BT2020:    return AVCOL_PRI_BT2020;
    default:                           return AVCOL_PRI_UNSPECIFIED;
    }
}
static enum AVColorTransferCharacteristic toAvTransfer(C2Color::transfer_t t) {
    switch (t) {
    case C2Color::TRANSFER_170M:   return AVCOL_TRC_SMPTE170M;
    case C2Color::TRANSFER_SRGB:   return AVCOL_TRC_IEC61966_2_1;
    case C2Color::TRANSFER_LINEAR: return AVCOL_TRC_LINEAR;
    case C2Color::TRANSFER_ST2084: return AVCOL_TRC_SMPTE2084;
    case C2Color::TRANSFER_HLG:    return AVCOL_TRC_ARIB_STD_B67;
    default:                       return AVCOL_TRC_UNSPECIFIED;
    }
}
static enum AVColorSpace toAvMatrix(C2Color::matrix_t m) {
    switch (m) {
    case C2Color::MATRIX_BT709:     return AVCOL_SPC_BT709;
    case C2Color::MATRIX_BT601:     return AVCOL_SPC_SMPTE170M;
    case C2Color::MATRIX_BT2020:    return AVCOL_SPC_BT2020_NCL;
    default:                        return AVCOL_SPC_UNSPECIFIED;
    }
}

C2FFMPEGVideoEncodeComponent::C2FFMPEGVideoEncodeComponent(
        const C2FFMPEGComponentInfo* componentInfo,
        const std::shared_ptr<C2FFMPEGVideoEncodeInterface>& intf)
    : SimpleC2Component(std::make_shared<SimpleInterface<C2FFMPEGVideoEncodeInterface>>(
              componentInfo->name, 0, intf)),
      mInfo(componentInfo),
      mIntf(intf) {
    ALOGD("C2FFMPEGVideoEncodeComponent: %s", mInfo->name);
}

C2FFMPEGVideoEncodeComponent::~C2FFMPEGVideoEncodeComponent() {
    closeEncoder();
    if (mFFMPEGInitialized)
        deInitFFmpeg();
}

/*
 * Listed only where the hardware encoder opens: the envideo device, the NVENC channel
 * (kernel driver and firmware) and the FFmpeg encoder. Checked once per process.
 */
bool C2FFMPEGVideoEncodeComponent::isAvailable(const C2FFMPEGComponentInfo* info) {
    static std::once_flag once;
    static bool h264 = false;
    if (info->codecID != AV_CODEC_ID_H264)
        return false;
    std::call_once(once, [] {
        const AVCodec* codec = avcodec_find_encoder_by_name("h264_envideo");
        AVBufferRef *dev = nullptr, *frames = nullptr;
        AVCodecContext* ctx = nullptr;
        if (!codec || av_hwdevice_ctx_create(&dev, AV_HWDEVICE_TYPE_ENVIDEO, nullptr, nullptr, 0) < 0)
            goto done;
        frames = av_hwframe_ctx_alloc(dev);
        if (!frames)
            goto done;
        {
            AVHWFramesContext* fc = (AVHWFramesContext*)frames->data;
            fc->format = AV_PIX_FMT_ENVIDEO;
            fc->sw_format = AV_PIX_FMT_NV12;
            fc->width = 176;
            fc->height = 144;
            if (av_hwframe_ctx_init(frames) < 0)
                goto done;
        }
        ctx = avcodec_alloc_context3(codec);
        if (!ctx)
            goto done;
        ctx->width = 176;
        ctx->height = 144;
        ctx->time_base = AVRational{1, 30};
        ctx->pix_fmt = AV_PIX_FMT_ENVIDEO;
        ctx->hw_frames_ctx = av_buffer_ref(frames);
        h264 = avcodec_open2(ctx, codec, nullptr) == 0;
    done:
        avcodec_free_context(&ctx);
        av_buffer_unref(&frames);
        av_buffer_unref(&dev);
        ALOGI("h264_envideo (NVENC) %s", h264 ? "available" : "not available");
    });
    return h264;
}

c2_status_t C2FFMPEGVideoEncodeComponent::onInit() {
    return C2_OK;   // the encoder opens with the first work, when the size is final
}

c2_status_t C2FFMPEGVideoEncodeComponent::openEncoder() {
    // As the decoders: FFmpeg's own messages to logcat, at debug.ffmpeg.loglevel
    if (!mFFMPEGInitialized) {
        if (initFFmpeg() != C2_OK) {
            ALOGE("openEncoder: FFmpeg initialization failed");
            return C2_NO_INIT;
        }
        mFFMPEGInitialized = true;
    }
    const char* name = encoderName(mInfo->codecID);
    const AVCodec* codec = name ? avcodec_find_encoder_by_name(name) : nullptr;
    if (!codec) {
        ALOGE("openEncoder: no FFmpeg encoder for %s", mInfo->name);
        return C2_NOT_FOUND;
    }

    uint32_t width, height, bitrate;
    C2Config::bitrate_mode_t mode;
    uint32_t quality;
    int qpMin, qpMax;
    float fps;
    int64_t syncUs;
    std::shared_ptr<C2StreamColorAspectsInfo::output> aspects;
    {
        C2InterfaceHelper::Lock lock = mIntf->lock();
        width = mIntf->getWidth();
        height = mIntf->getHeight();
        fps = mIntf->getFrameRate();
        bitrate = mIntf->getBitrate();
        mode = mIntf->getBitrateMode();
        quality = mIntf->getQuality();
        mIntf->getQpRange_l(&qpMin, &qpMax);
        syncUs = mIntf->getSyncFramePeriodUs();
        aspects = mIntf->getCodedColorAspects();
    }
    // Frames at the coded size (edges repeated, see fillFrame); the encoder gets the real
    // size and crops in the SPS (1080 lines coded as 1088)
    int codedW = alignUp(width, 16), codedH = alignUp(height, 16);

    // Input blocks VIC reads itself (uploadBlock) until it has passed its tablet test: off
    // unless vendor.codec2.ffmpeg.enc.zerocopy is true. vic_read_align: the source pitch
    // alignment the device asks for (256 unless set; for measuring whether VIC reads less)
    mZeroCopy = base::GetBoolProperty("vendor.codec2.ffmpeg.enc.zerocopy", false);
    mInputLayouts.clear();
    AVDictionary* devOpts = nullptr;
    std::string readAlign = base::GetProperty("vendor.codec2.ffmpeg.enc.vic_read_align", "");
    if (!readAlign.empty())
        av_dict_set(&devOpts, "vic_read_align", readAlign.c_str(), 0);
    int devErr = av_hwdevice_ctx_create(&mDeviceRef, AV_HWDEVICE_TYPE_ENVIDEO, nullptr, devOpts, 0);
    av_dict_free(&devOpts);
    if (devErr < 0) {
        ALOGE("openEncoder: no envideo device");
        return C2_NO_INIT;
    }
    mFramesRef = av_hwframe_ctx_alloc(mDeviceRef);
    if (!mFramesRef)
        return C2_NO_MEMORY;
    AVHWFramesContext* fc = (AVHWFramesContext*)mFramesRef->data;
    fc->format = AV_PIX_FMT_ENVIDEO;
    fc->sw_format = AV_PIX_FMT_NV12;
    fc->width = codedW;
    fc->height = codedH;
    if (av_hwframe_ctx_init(mFramesRef) < 0) {
        ALOGE("openEncoder: cannot set up %dx%d envideo frames", codedW, codedH);
        return C2_NO_INIT;
    }

    mCtx = avcodec_alloc_context3(codec);
    mSwFrame = av_frame_alloc();
    mPacket = av_packet_alloc();
    if (!mCtx || !mSwFrame || !mPacket)
        return C2_NO_MEMORY;
    mSwFrame->format = AV_PIX_FMT_NV12;
    mSwFrame->width = codedW;
    mSwFrame->height = codedH;
    // The chroma siting both input paths give VIC, so that they produce the same frames
    // (left, as H.264 decoders' frames carry it on the tested VIC download path)
    mSwFrame->chroma_location = AVCHROMA_LOC_LEFT;
    if (av_frame_get_buffer(mSwFrame, 0) < 0)
        return C2_NO_MEMORY;
    // Threads of the CPU input conversion (1: on the component's thread alone)
    unsigned threads = base::GetIntProperty("vendor.codec2.ffmpeg.enc.threads", 4, 1, 8);
    if (threads != mConvertThreads)
        mConverter.reset();
    mConvertThreads = threads;

    mCtx->width = width;
    mCtx->height = height;
    mCtx->time_base = AVRational{1, 1000000};   // Codec2 timestamps are microseconds
    mCtx->framerate = av_d2q(fps, 1000);
    mCtx->pix_fmt = AV_PIX_FMT_ENVIDEO;
    mCtx->hw_frames_ctx = av_buffer_ref(mFramesRef);
    mCtx->bit_rate = bitrate;
    mCtx->max_b_frames = 0;
    // Constant quality (BITRATE_IGNORE): quality 0..100 to QP 51..16. Bitrate modes: the
    // encoder's driver rate control with a 1 s buffer; the interface offers only the modes
    // that met their target on the tablet.
    if (mode == C2Config::BITRATE_IGNORE) {
        av_opt_set_int(mCtx->priv_data, "qp",
                       std::clamp<long>(lround(51 - std::min(quality, 100u) * 0.35), qpMin, qpMax), 0);
        mCtx->bit_rate = 0;
    } else {
        const char* rc = mode == C2Config::BITRATE_CONST_SKIP_ALLOWED ? "cbr_fd" :
                         mode == C2Config::BITRATE_CONST ? "cbr" : "vbr";
        av_opt_set(mCtx->priv_data, "rc", rc, 0);     // not every encoder has it yet
        mCtx->rc_buffer_size = bitrate;
        if (mode == C2Config::BITRATE_CONST || mode == C2Config::BITRATE_CONST_SKIP_ALLOWED)
            mCtx->rc_max_rate = bitrate;
    }
    // the client's QP bounds (MediaFormat video-qp-*-min/max) for the rate control
    mCtx->qmin = qpMin;
    mCtx->qmax = qpMax;
    // Low-latency mode: one picture on the engine at a time, each picture out before the next
    // goes in (the interface declares an input delay of 0 then)
    if (mIntf->getLowLatency()) {
        av_opt_set_int(mCtx->priv_data, "async_depth", 1, 0);
        ALOGI("openEncoder: low-latency mode, one picture in flight");
    }
    mBitrate = bitrate;
    mFrameRate = fps;
    if (syncUs < 0)
        mCtx->gop_size = INT_MAX;               // only the first picture is a sync frame
    else if (syncUs == 0)
        mCtx->gop_size = 1;                     // every picture
    else
        mCtx->gop_size = std::max(1, (int)lround(syncUs * (double)fps / 1e6));
    // Parameter sets go out once as codec-specific data; packets carry the opaque frame index
    mCtx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER | AV_CODEC_FLAG_COPY_OPAQUE;
    if (aspects) {
        mCtx->color_range = toAvRange(aspects->range);
        mCtx->color_primaries = toAvPrimaries(aspects->primaries);
        mCtx->color_trc = toAvTransfer(aspects->transfer);
        mCtx->colorspace = toAvMatrix(aspects->matrix);
    }

    int err = avcodec_open2(mCtx, codec, nullptr);
    if (err < 0) {
        ALOGE("openEncoder: %s refused %dx%d: %s", name, codedW, codedH, av_err2str(err));
        return C2_CORRUPTED;
    }
    ALOGD("openEncoder: %s %ux%u (coded %dx%d) %.2f fps %u bit/s gop %d",
          name, width, height, codedW, codedH, fps, bitrate, mCtx->gop_size);
    return C2_OK;
}

void C2FFMPEGVideoEncodeComponent::closeEncoder() {
    avcodec_free_context(&mCtx);
    av_frame_free(&mSwFrame);
    av_packet_free(&mPacket);
    av_buffer_unref(&mFramesRef);
    av_buffer_unref(&mDeviceRef);
}

c2_status_t C2FFMPEGVideoEncodeComponent::onStop() {
    closeEncoder();
    mCsdSent = false;
    mEOSSignalled = false;
    return C2_OK;
}

void C2FFMPEGVideoEncodeComponent::onReset() {
    onStop();
}

void C2FFMPEGVideoEncodeComponent::onRelease() {
    closeEncoder();
}

c2_status_t C2FFMPEGVideoEncodeComponent::onFlush_sm() {
    // Pictures in flight are dropped with the encoder; it reopens on the next work
    closeEncoder();
    mEOSSignalled = false;
    return C2_OK;
}

/*
 * Input as the client wrote it (YUV 4:2:0, planar or semi-planar, any strides) into the
 * NV12 staging frame, edges repeated up to the coded size, then uploaded to a hardware
 * frame (VIC or CPU, by the envideo device). Gralloc dma-bufs in the encoder's block-linear
 * layout will skip this copy (docs: "Surface input design").
 * The conversion is C2FFMPEGYuvConvert's: NEON where the layout allows, the frame split
 * into slices of rows over a few threads (vendor.codec2.ffmpeg.enc.threads, default 4).
 */
c2_status_t C2FFMPEGVideoEncodeComponent::fillFrame(const C2GraphicView& view, AVFrame* hwFrame) {
    const C2PlanarLayout& layout = view.layout();
    if (layout.type != C2PlanarLayout::TYPE_YUV || layout.numPlanes < 3) {
        ALOGE("fillFrame: input is not YUV (layout type %d)", layout.type);
        return C2_BAD_VALUE;
    }
    const C2PlaneInfo& yp = layout.planes[C2PlanarLayout::PLANE_Y];
    const C2PlaneInfo& up = layout.planes[C2PlanarLayout::PLANE_U];
    const C2PlaneInfo& vp = layout.planes[C2PlanarLayout::PLANE_V];
    if (yp.colInc != 1) {
        ALOGE("fillFrame: luma column increment %d", yp.colInc);
        return C2_BAD_VALUE;
    }
    if (av_frame_make_writable(mSwFrame) < 0)
        return C2_NO_MEMORY;

    // NEON for planar, NV12 and NV21 input, in slices on mConvertThreads threads
    YuvSource src = {
        .y = view.data()[C2PlanarLayout::PLANE_Y],
        .u = view.data()[C2PlanarLayout::PLANE_U],
        .v = view.data()[C2PlanarLayout::PLANE_V],
        .yStride = yp.rowInc, .uStride = up.rowInc, .vStride = vp.rowInc,
        .uColInc = up.colInc, .vColInc = vp.colInc,
        .width = (int)view.width(), .height = (int)view.height(),
    };
    Nv12Dest dst = {
        .y = mSwFrame->data[0], .uv = mSwFrame->data[1],
        .yStride = mSwFrame->linesize[0], .uvStride = mSwFrame->linesize[1],
        .width = mSwFrame->width, .height = mSwFrame->height,
    };
    if (!mConverter && mConvertThreads > 1)
        mConverter = std::make_unique<SliceRunner>(mConvertThreads);
    yuv420ToNv12(src, dst, mConverter.get());

    int err = av_hwframe_get_buffer(mFramesRef, hwFrame, 0);
    if (err >= 0)
        err = av_hwframe_transfer_data(hwFrame, mSwFrame, 0);
    if (err < 0) {
        ALOGE("fillFrame: upload to the hardware frame failed: %s", av_err2str(err));
        return C2_CORRUPTED;
    }
    return C2_OK;
}

/*
 * The input block's plane layout as gralloc's mapper reports it, cached per buffer (by the
 * dma-buf's inode: the input pool recycles a few buffers). 8-bit 4:2:0 in one dma-buf:
 * NV12, NV21 or three planes (described as YUV420 with the U and V offsets in place, YV12
 * included); anything else is not usable.
 */
const C2FFMPEGVideoEncodeComponent::InputLayout* C2FFMPEGVideoEncodeComponent::getInputLayout(
        const native_handle_t* handle, int fd) {
    using aidl::android::hardware::graphics::common::PlaneLayoutComponentType;

    struct stat st;
    if (fstat(fd, &st) != 0)
        return nullptr;
    const auto key = std::make_pair(static_cast<uint64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino));
    auto it = mInputLayouts.find(key);
    if (it != mInputLayouts.end())
        return &it->second;

    InputLayout layout = {};
    GraphicBufferMapper& mapper = GraphicBufferMapper::get();
    buffer_handle_t imported = nullptr;
    std::vector<ui::PlaneLayout> planes;
    uint64_t modifier = 0x00ffffffffffffffULL;  // DRM_FORMAT_MOD_INVALID
    bool ok = mapper.importBufferNoValidate(handle, &imported) == OK &&
              mapper.getPlaneLayouts(imported, &planes) == OK;
    if (ok && mapper.getPixelFormatModifier(imported, &modifier) != OK)
        modifier = 0x00ffffffffffffffULL;
    if (imported)
        mapper.freeBuffer(imported);

    // Where each component is: plane offset plus the component's offset, sample increment
    struct Comp { int64_t offset = -1; int64_t inc = 0, stride = 0; bool subsampled = false; };
    Comp y, u, v;
    for (const auto& p : ok ? planes : std::vector<ui::PlaneLayout>()) {
        for (const auto& c : p.components) {
            Comp* dst = c.type.value == static_cast<int64_t>(PlaneLayoutComponentType::Y)  ? &y :
                        c.type.value == static_cast<int64_t>(PlaneLayoutComponentType::CB) ? &u :
                        c.type.value == static_cast<int64_t>(PlaneLayoutComponentType::CR) ? &v : nullptr;
            if (!dst || c.offsetInBits % 8 || c.sizeInBits != 8 || p.sampleIncrementInBits % 8)
                continue;
            dst->offset = p.offsetInBytes + c.offsetInBits / 8;
            dst->inc = p.sampleIncrementInBits / 8;
            dst->stride = p.strideInBytes;
            dst->subsampled = p.horizontalSubsampling == 2 && p.verticalSubsampling == 2;
        }
    }
    off_t end = lseek(fd, 0, SEEK_END);
    ok = ok && end > 0 && y.offset >= 0 && y.inc == 1 && u.offset >= 0 && v.offset >= 0 &&
         u.subsampled && v.subsampled && u.stride == v.stride;
    layout.size = ok ? static_cast<size_t>(end) : 0;
    layout.modifier = modifier;
    layout.offsets[0] = y.offset;
    layout.pitches[0] = y.stride;
    if (ok && u.inc == 2 && v.inc == 2 && v.offset == u.offset + 1) {
        layout.fourcc = 'N' | ('V' << 8) | ('1' << 16) | ((uint32_t)'2' << 24);    // DRM_FORMAT_NV12
        layout.planes = 2;
        layout.offsets[1] = u.offset;
    } else if (ok && u.inc == 2 && v.inc == 2 && u.offset == v.offset + 1) {
        layout.fourcc = 'N' | ('V' << 8) | ('2' << 16) | ((uint32_t)'1' << 24);    // DRM_FORMAT_NV21
        layout.planes = 2;
        layout.offsets[1] = v.offset;
    } else if (ok && u.inc == 1 && v.inc == 1) {
        layout.fourcc = 'Y' | ('U' << 8) | ('1' << 16) | ((uint32_t)'2' << 24);    // DRM_FORMAT_YUV420
        layout.planes = 3;
        layout.offsets[1] = u.offset;
        layout.offsets[2] = v.offset;
    }
    layout.pitches[1] = layout.pitches[2] = u.stride;
    if (!layout.planes)
        ALOGI("getInputLayout: no 8-bit 4:2:0 layout in the input buffer (%zu planes)", planes.size());
    return &mInputLayouts.emplace(key, layout).first->second;
}

/*
 * Zero-copy input: VIC reads the block's gralloc buffer (the client's YUV as it wrote it)
 * and writes the encoder's hardware frame, with no CPU pass over the pixels. false when
 * that is not possible (layout, pitch, the device), the frame is then filled on the CPU;
 * a refusal of the device moves this encoder to the CPU path for good.
 */
bool C2FFMPEGVideoEncodeComponent::uploadBlock(const C2ConstGraphicBlock& block, AVFrame* hwFrame) {
    const C2Rect crop = block.crop();
    if (crop.left || crop.top)
        return false;   // plane starts would lose their alignment

    // A plain copy of the C2 handle's ints and fds: deleted, not closed
    native_handle_t* handle = UnwrapNativeCodec2GrallocHandle(block.handle());
    if (!handle) {
        mZeroCopy = false;
        return false;
    }
    int fd = handle->numFds > 0 ? handle->data[0] : -1;
    const InputLayout* l = fd >= 0 ? getInputLayout(handle, fd) : nullptr;
    bool done = false;
    if (l && l->planes && block.fence().wait(1000000000LL) != C2_OK) {
        // Not written yet (ByteBuffer input comes without a fence): the CPU path waits
        native_handle_delete(handle);
        return false;
    }
    if (l && l->planes) {
        AVDRMFrameDescriptor desc = {};
        desc.nb_objects = 1;
        desc.objects[0].fd = fd;
        desc.objects[0].size = l->size;
        desc.objects[0].format_modifier = l->modifier;
        desc.nb_layers = 1;
        desc.layers[0].format = l->fourcc;
        desc.layers[0].nb_planes = l->planes;
        for (int i = 0; i < l->planes; i++) {
            desc.layers[0].planes[i].object_index = 0;
            desc.layers[0].planes[i].offset = l->offsets[i];
            desc.layers[0].planes[i].pitch = l->pitches[i];
        }

        AVFrame* src = av_frame_alloc();
        int err = src ? 0 : AVERROR(ENOMEM);
        if (src) {
            // The descriptor lives on the stack for the duration of the transfer
            src->format = AV_PIX_FMT_DRM_PRIME;
            src->width = crop.width;
            src->height = crop.height;
            src->chroma_location = mSwFrame->chroma_location;
            src->data[0] = reinterpret_cast<uint8_t*>(&desc);
            err = av_hwframe_get_buffer(mFramesRef, hwFrame, 0);
            if (err >= 0)
                err = av_hwframe_transfer_data(hwFrame, src, 0);
            av_frame_free(&src);
        }
        if (err >= 0) {
            done = true;
        } else {
            ALOGI("uploadBlock: the device can't read the input blocks (%s, %ux%u, fourcc %#x, "
                  "pitches %zu/%zu), converting on the CPU", av_err2str(err), crop.width,
                  crop.height, l->fourcc, l->pitches[0], l->pitches[1]);
            av_frame_unref(hwFrame);
            mZeroCopy = false;
        }
    } else {
        mZeroCopy = false;
    }
    native_handle_delete(handle);
    return done;
}

c2_status_t C2FFMPEGVideoEncodeComponent::sendFrame(const std::unique_ptr<C2Work>& work) {
    std::shared_ptr<C2Buffer> buffer = work->input.buffers.front();
    const C2ConstGraphicBlock block = buffer->data().graphicBlocks().front();

    AVFrame* frame = av_frame_alloc();
    if (!frame)
        return C2_NO_MEMORY;
    const bool zeroCopy = mZeroCopy && uploadBlock(block, frame);
    if (mInputPath != (zeroCopy ? 1 : 2)) {
        mInputPath = zeroCopy ? 1 : 2;
        ALOGI("sendFrame: input %ux%u %s", block.crop().width, block.crop().height,
              zeroCopy ? "zero-copy: VIC reads the input block"
                       : "on the CPU: block mapped, converted and uploaded");
    }
    if (!zeroCopy) {
        // The CPU path: the block mapped for reading, converted and uploaded
        C2GraphicView view = block.map().get();
        if (view.error() != C2_OK) {
            ALOGE("sendFrame: cannot map the input block: %d", view.error());
            av_frame_free(&frame);
            return C2_CORRUPTED;
        }
        c2_status_t res = fillFrame(view, frame);
        if (res != C2_OK) {
            av_frame_free(&frame);
            return res;
        }
    }
    frame->pts = work->input.ordinal.timestamp.peekll();
    frame->opaque = (void*)(uintptr_t)work->input.ordinal.frameIndex.peeku();

    bool syncRequested;
    uint32_t bitrate;
    float fps;
    {
        C2InterfaceHelper::Lock lock = mIntf->lock();
        syncRequested = mIntf->getRequestSync_l()->value;
        bitrate = mIntf->getBitrate();
        fps = mIntf->getFrameRate();
    }   // config() takes the same lock
    // Bitrate and frame rate may change while running: the encoder fills its rate-control
    // set-up from the context for each picture, so the change applies from this frame on
    // (pictures already queued on the engine keep the old values)
    if (bitrate != mBitrate || fps != mFrameRate) {
        ALOGD("sendFrame: %u -> %u bit/s, %.2f -> %.2f fps", mBitrate, bitrate, mFrameRate, fps);
        mCtx->bit_rate = bitrate;
        if (mCtx->rc_max_rate)
            mCtx->rc_max_rate = bitrate;
        if (mCtx->rc_buffer_size)
            mCtx->rc_buffer_size = bitrate;
        mCtx->framerate = av_d2q(fps, 1000);
        mBitrate = bitrate;
        mFrameRate = fps;
    }
    if (syncRequested) {
        frame->pict_type = AV_PICTURE_TYPE_I;   // hw_base_encode makes it an IDR
        C2StreamRequestSyncFrameTuning::output clear(0u, C2_FALSE);
        std::vector<std::unique_ptr<C2SettingResult>> failures;
        mIntf->config({&clear}, C2_MAY_BLOCK, &failures);
    }

    int err = avcodec_send_frame(mCtx, frame);
    av_frame_free(&frame);
    if (err < 0) {
        ALOGE("sendFrame: %s", av_err2str(err));
        return C2_CORRUPTED;
    }
    return C2_OK;
}

void C2FFMPEGVideoEncodeComponent::finishPacket(
        const std::unique_ptr<C2Work>& work,
        const std::shared_ptr<C2BlockPool>& pool,
        const AVPacket* pkt) {
    uint64_t index = (uint64_t)(uintptr_t)pkt->opaque;
    bool key = pkt->flags & AV_PKT_FLAG_KEY;
    bool prepend = key && mIntf->getPrependHeaderMode() == C2Config::PREPEND_HEADER_TO_ALL_SYNC;
    size_t hlen = prepend ? mCtx->extradata_size : 0;

    std::shared_ptr<C2LinearBlock> block;
    C2MemoryUsage usage = {C2MemoryUsage::CPU_READ, C2MemoryUsage::CPU_WRITE};
    c2_status_t err = pool->fetchLinearBlock(hlen + pkt->size, usage, &block);
    std::shared_ptr<C2Buffer> buffer;
    if (err == C2_OK) {
        C2WriteView wView = block->map().get();
        if (wView.error() == C2_OK) {
            memcpy(wView.data(), mCtx->extradata, hlen);
            memcpy(wView.data() + hlen, pkt->data, pkt->size);
            buffer = C2Buffer::CreateLinearBuffer(block->share(0, hlen + pkt->size, C2Fence()));
            if (key)
                buffer->setInfo(std::make_shared<C2StreamPictureTypeMaskInfo::output>(
                        0u /* stream id */, C2Config::SYNC_FRAME));
        } else {
            err = wView.error();
        }
    }
    std::unique_ptr<C2StreamInitDataInfo::output> csd;
    if (!mCsdSent && mCtx->extradata_size > 0) {
        csd = C2StreamInitDataInfo::output::AllocUnique(mCtx->extradata_size, 0u);
        if (csd) {
            memcpy(csd->m.value, mCtx->extradata, mCtx->extradata_size);
            mCsdSent = true;
        }
    }

    auto fill = [&buffer, &csd, err](const std::unique_ptr<C2Work>& w) {
        w->worklets.front()->output.flags = (C2FrameData::flags_t)0;
        w->worklets.front()->output.buffers.clear();
        w->worklets.front()->output.ordinal = w->input.ordinal;
        if (csd)
            w->worklets.front()->output.configUpdate.push_back(std::move(csd));
        if (buffer)
            w->worklets.front()->output.buffers.push_back(buffer);
        w->workletsProcessed = 1u;
        w->result = err == C2_OK ? C2_OK : C2_CORRUPTED;
    };
    if (work && work->input.ordinal.frameIndex.peeku() == index)
        fill(work);
    else
        finish(index, fill);
}

c2_status_t C2FFMPEGVideoEncodeComponent::receivePackets(
        const std::unique_ptr<C2Work>& work,
        const std::shared_ptr<C2BlockPool>& pool,
        bool draining) {
    for (;;) {
        int err = avcodec_receive_packet(mCtx, mPacket);
        if (err == AVERROR(EAGAIN) && !draining)
            return C2_OK;
        if (err == AVERROR_EOF || (err == AVERROR(EAGAIN) && draining))
            return C2_OK;
        if (err < 0) {
            ALOGE("receivePackets: %s", av_err2str(err));
            return C2_CORRUPTED;
        }
        finishPacket(work, pool, mPacket);
        av_packet_unref(mPacket);
    }
}

void C2FFMPEGVideoEncodeComponent::process(
        const std::unique_ptr<C2Work>& work,
        const std::shared_ptr<C2BlockPool>& pool) {
    work->result = C2_OK;
    work->workletsProcessed = 0u;
    work->worklets.front()->output.flags = (C2FrameData::flags_t)0;
    bool eos = work->input.flags & C2FrameData::FLAG_END_OF_STREAM;

    if (mEOSSignalled) {
        ALOGE("process: work after end of stream");
        work->result = C2_BAD_VALUE;
        work->workletsProcessed = 1u;
        return;
    }
    // A stream that ends before its first frame: nothing to encode, no encoder to open
    // (CTS CodecEncoderTest#testOnlyEos; flushing an encoder that got no frame failed)
    if (!mCtx && work->input.buffers.empty()) {
        work->workletsProcessed = 1u;
        if (eos) {
            mEOSSignalled = true;
            work->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
        }
        return;
    }
    if (!mCtx) {
        c2_status_t res = openEncoder();
        if (res != C2_OK) {
            closeEncoder();
            work->result = res;
            work->workletsProcessed = 1u;
            return;
        }
    }

    c2_status_t res = C2_OK;
    if (!work->input.buffers.empty())
        res = sendFrame(work);
    if (res == C2_OK)
        res = receivePackets(work, pool, false);
    if (res == C2_OK && eos) {
        avcodec_send_frame(mCtx, nullptr);
        res = receivePackets(work, pool, true);
        mEOSSignalled = true;
    }
    if (res != C2_OK) {
        work->result = res;
        work->workletsProcessed = 1u;
        return;
    }
    // No output of its own (empty input, or its packet is still on the engine)
    if (work->input.buffers.empty() || eos)
        work->workletsProcessed = 1u;
    if (eos)
        work->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
}

c2_status_t C2FFMPEGVideoEncodeComponent::drain(
        uint32_t drainMode,
        const std::shared_ptr<C2BlockPool>& pool) {
    if (drainMode == NO_DRAIN)
        return C2_OK;
    if (drainMode == DRAIN_CHAIN)
        return C2_OMITTED;
    if (!mCtx)
        return C2_OK;
    avcodec_send_frame(mCtx, nullptr);
    c2_status_t res = receivePackets(nullptr, pool, true);
    // The encoder takes no more frames after a drain: reopen with the next work
    closeEncoder();
    return res;
}

} // namespace android
