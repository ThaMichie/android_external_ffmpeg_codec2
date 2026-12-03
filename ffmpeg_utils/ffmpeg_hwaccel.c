#define DEBUG_HWACCEL 0
#define LOG_TAG "HWACCEL"
#include <cutils/log.h>
#include <cutils/properties.h>

#include "ffmpeg_hwaccel.h"
#include "libavutil/hwcontext.h"
#include "libavutil/hwcontext_drm.h"
#include "libavutil/opt.h"
#include "libavutil/pixdesc.h"

int ffmpeg_hwaccel_init(AVCodecContext *avctx) {
    // Find codec information. At this point, AVCodecContext.codec may not be
    // set yet, so retrieve our own version using AVCodecContext.codec_id.
    const AVCodec* codec = avcodec_find_decoder(avctx->codec_id);
    if (!codec) {
        ALOGE("ffmpeg_hwaccel_init: codec not found = %d", avctx->codec_id);
        return 0;
    }

    // Find a working HW configuration for this codec.
    for (int i = 0;; i++) {
        const AVCodecHWConfig* config = avcodec_get_hw_config(codec, i);
        if (!config) {
            // No more HW configs available.
            break;
        }

        // Try to initialize HW device.
        if (av_hwdevice_ctx_create(&avctx->hw_device_ctx, config->device_type, NULL, NULL, 0) < 0) {
            // Initialization failed, skip this HW config.
            ALOGD_IF(DEBUG_HWACCEL, "ffmpeg_hwaccel_init: failed to initialize HW device %s",
                     av_hwdevice_get_type_name(config->device_type));
            continue;
        }

        // Use refcounted frames.
        av_opt_set_int(avctx, "refcounted_frames", 1, 0);
        // Don't use multithreading.
        avctx->thread_count = 1;

        // HW device created, stop here.
        ALOGD("ffmpeg_hwaccel_init: %p [%s], hw device = %s", avctx, codec->name,
              av_hwdevice_get_type_name(config->device_type));
        break;
    }

    if (!avctx->hw_device_ctx) {
        ALOGD("ffmpeg_hwaccel_init: no HW accel found for codec = %s", codec->name);
    }

    return 0;
}

void ffmpeg_hwaccel_deinit(AVCodecContext *avctx __unused) {
}

// Whether the frame's hardware context can download to fmt. Hardware contexts that only
// offer their own software format (envideo: NV12 or P010) refuse anything else
// with ENOSYS, and every frame would be dropped.
static int ffmpeg_hwaccel_can_transfer(const AVFrame *frame, enum AVPixelFormat fmt) {
    enum AVPixelFormat *formats = NULL;
    int ok = 0;

    if (av_hwframe_transfer_get_formats(frame->hw_frames_ctx, AV_HWFRAME_TRANSFER_DIRECTION_FROM,
                                        &formats, 0) < 0)
        return 1; // can't tell: try it
    for (int i = 0; formats[i] != AV_PIX_FMT_NONE; i++) {
        if (formats[i] == fmt) {
            ok = 1;
            break;
        }
    }
    av_freep(&formats);
    return ok;
}

int ffmpeg_hwaccel_get_frame(AVCodecContext *avctx, AVFrame *frame) {
    if (!frame->hw_frames_ctx) {
        // Frame is not hw-accel
        return 0;
    }

    AVFrame* output;
    int err;

    output = av_frame_alloc();
    if (!output) {
        return AVERROR(ENOMEM);
    }

    // The bit depth is the frames context's software format's: frame->format is the
    // hardware format (no components).
    const AVHWFramesContext *frames = (const AVHWFramesContext *)frame->hw_frames_ctx->data;
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(frames->sw_format);
    output->format = AV_PIX_FMT_NV12;
    // A hwaccel inside a software decoder (envideo) gets semi-planar output buffers
    // like a hardware decoder (C2FFMPEGVideoDecodeComponent's hasHwOutput())
    if (!(avctx->codec->capabilities & AV_CODEC_CAP_HARDWARE) && !avctx->hw_device_ctx)
        output->format = AV_PIX_FMT_YUV420P;
    else if (desc && (desc->comp[0].depth == 10))
        output->format = AV_PIX_FMT_P010;

    // Otherwise download in the format the device offers first; getOutputBuffer()
    // converts it to the output buffer's layout with swscale.
    if (!ffmpeg_hwaccel_can_transfer(frame, output->format)) {
        ALOGD_IF(DEBUG_HWACCEL, "ffmpeg_hwaccel_get_frame: %s not offered, using the device's format",
                 av_get_pix_fmt_name(output->format));
        output->format = AV_PIX_FMT_NONE;
    }

    err = av_hwframe_transfer_data(output, frame, 0);
    if (err < 0) {
        ALOGE("ffmpeg_hwaccel_get_frame failed to transfer data: %s (%08x)",
              av_err2str(err), err);
        goto fail;
    }

    err = av_frame_copy_props(output, frame);
    if (err < 0) {
        ALOGE("ffmpeg_hwaccel_get_frame failed to copy frame properties: %s (%08x)",
              av_err2str(err), err);
        goto fail;
    }

    av_frame_unref(frame);
    av_frame_move_ref(frame, output);
    av_frame_free(&output);

    return 0;

fail:
    av_frame_free(&output);
    return err;
}

int ffmpeg_hwaccel_can_zero_copy(const AVFrame *frame) {
    if (!frame->hw_frames_ctx)
        return 0;
    const AVHWFramesContext *frames = (const AVHWFramesContext *)frame->hw_frames_ctx->data;
    return frames->sw_format == AV_PIX_FMT_NV12;
}

static void ffmpeg_hwaccel_no_free(void *opaque __unused, uint8_t *data __unused) {
}

int ffmpeg_hwaccel_transfer_to_dmabuf(const AVFrame *frame, int fd, size_t size,
                                      uint64_t modifier, const size_t offsets[2],
                                      const size_t pitches[2]) {
    AVDRMFrameDescriptor desc = {0};
    AVFrame *output;
    int err;

    if (!ffmpeg_hwaccel_can_zero_copy(frame))
        return AVERROR(ENOSYS);

    desc.nb_objects = 1;
    desc.objects[0].fd = fd;
    desc.objects[0].size = size;
    desc.objects[0].format_modifier = modifier;
    desc.nb_layers = 1;
    desc.layers[0].format = ('N' | ('V' << 8) | ('1' << 16) | ((uint32_t)'2' << 24)); // DRM_FORMAT_NV12
    desc.layers[0].nb_planes = 2;
    for (int i = 0; i < 2; i++) {
        desc.layers[0].planes[i].object_index = 0;
        desc.layers[0].planes[i].offset = offsets[i];
        desc.layers[0].planes[i].pitch = pitches[i];
    }

    output = av_frame_alloc();
    if (!output)
        return AVERROR(ENOMEM);

    // The descriptor lives on the stack for the duration of the transfer
    output->format = AV_PIX_FMT_DRM_PRIME;
    output->width = frame->width;
    output->height = frame->height;
    output->data[0] = (uint8_t *)&desc;
    output->buf[0] = av_buffer_create((uint8_t *)&desc, sizeof(desc), ffmpeg_hwaccel_no_free, NULL, 0);
    if (!output->buf[0]) {
        av_frame_free(&output);
        return AVERROR(ENOMEM);
    }

    err = av_hwframe_transfer_data(output, frame, 0);
    av_frame_free(&output);
    return err;
}
