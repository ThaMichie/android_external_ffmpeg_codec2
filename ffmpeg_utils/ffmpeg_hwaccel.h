#ifndef FFMPEG_HWACCEL_H
#define FFMPEG_HWACCEL_H

#ifdef __cplusplus
extern "C" {
#endif

#include "libavcodec/avcodec.h"

extern int  ffmpeg_hwaccel_init(AVCodecContext *avctx);
extern void ffmpeg_hwaccel_deinit(AVCodecContext *avctx);
extern int  ffmpeg_hwaccel_get_frame(AVCodecContext *avctx, AVFrame *frame);
// Whether the hardware frame can go straight into a dma-buf (8-bit 4:2:0 frames)
extern int  ffmpeg_hwaccel_can_zero_copy(const AVFrame *frame);
// Writes the hardware frame into a dma-buf holding one NV12 image (plane offsets and
// pitches in bytes), without a copy through system memory. AVERROR(ENOSYS) where the
// device or the buffer layout does not allow it: download with
// ffmpeg_hwaccel_get_frame() then.
extern int  ffmpeg_hwaccel_transfer_to_dmabuf(const AVFrame *frame, int fd, size_t size,
                                              uint64_t modifier, const size_t offsets[2],
                                              const size_t pitches[2]);

#ifdef __cplusplus
};
#endif

#endif
