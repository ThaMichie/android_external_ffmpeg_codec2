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

#ifndef C2_FFMPEG_VIDEO_ENCODE_COMPONENT_H
#define C2_FFMPEG_VIDEO_ENCODE_COMPONENT_H

#include <map>
#include <memory>
#include <utility>
#include <SimpleC2Component.h>
#include "C2FFMPEGCommon.h"
#include "C2FFMPEGVideoEncodeInterface.h"
#include "C2FFMPEGYuvConvert.h"

namespace android {

/*
 * Video encoding through an FFmpeg hardware encoder (h264_envideo: NVENC on the Tegra X1).
 * Each input graphic block becomes one hardware frame; each packet becomes one linear
 * output block of the work it came from (no B-frames, so packets come out in input order).
 */
class C2FFMPEGVideoEncodeComponent : public SimpleC2Component {
public:
    explicit C2FFMPEGVideoEncodeComponent(
        const C2FFMPEGComponentInfo* componentInfo,
        const std::shared_ptr<C2FFMPEGVideoEncodeInterface>& intf);
    virtual ~C2FFMPEGVideoEncodeComponent();

    // Whether the device has the hardware encoder at all (the store lists it only then)
    static bool isAvailable(const C2FFMPEGComponentInfo* componentInfo);

protected:
    c2_status_t onInit() override;
    c2_status_t onStop() override;
    void onReset() override;
    void onRelease() override;
    c2_status_t onFlush_sm() override;
    void process(
        const std::unique_ptr<C2Work> &work,
        const std::shared_ptr<C2BlockPool> &pool) override;
    c2_status_t drain(
        uint32_t drainMode,
        const std::shared_ptr<C2BlockPool> &pool) override;

private:
    c2_status_t openEncoder();
    void closeEncoder();
    c2_status_t fillFrame(const C2GraphicView& view, AVFrame* hwFrame);
    c2_status_t fillFrameRgb(const C2GraphicView& view, AVFrame* hwFrame);
    // Plane layout of an input buffer (gralloc mapper), for VIC to read it as a dma-buf
    struct InputLayout {
        uint32_t fourcc = 0;    // DRM format: NV12, NV21 or YUV420 (0: not usable)
        int planes = 0;
        size_t size = 0;
        uint64_t modifier = 0;
        size_t offsets[3] = {}, pitches[3] = {};
    };
    const InputLayout* getInputLayout(const native_handle_t* handle, int fd);
    bool uploadBlock(const C2ConstGraphicBlock& block, AVFrame* hwFrame);
    c2_status_t sendFrame(const std::unique_ptr<C2Work>& work);
    c2_status_t receivePackets(
        const std::unique_ptr<C2Work>& work,
        const std::shared_ptr<C2BlockPool>& pool,
        bool draining);
    void finishPacket(
        const std::unique_ptr<C2Work>& work,
        const std::shared_ptr<C2BlockPool>& pool,
        const AVPacket* pkt);

    const C2FFMPEGComponentInfo* mInfo;
    std::shared_ptr<C2FFMPEGVideoEncodeInterface> mIntf;
    AVCodecContext* mCtx = nullptr;
    AVBufferRef* mDeviceRef = nullptr;
    AVBufferRef* mFramesRef = nullptr;
    AVFrame* mSwFrame = nullptr;
    AVPacket* mPacket = nullptr;
    bool mCsdSent = false;
    bool mEOSSignalled = false;
    bool mFFMPEGInitialized = false;   // initFFmpeg(): FFmpeg's log to logcat
    uint32_t mBitrate = 0;    // what the encoder was last given
    float mFrameRate = 0;
    // Threads of the CPU input conversion, started with its first use
    unsigned mConvertThreads = 1;
    std::unique_ptr<SliceRunner> mConverter;
    // RGB input (screen recording): the matrix and range it is converted with, from the
    // colour aspects, and one swscale context per conversion slice
    C2Color::matrix_t mRgbMatrix = C2Color::MATRIX_UNSPECIFIED;
    C2Color::range_t mRgbRange = C2Color::RANGE_UNSPECIFIED;
    std::vector<struct SwsContext*> mRgbSws;
    std::vector<uint8_t> mRgbTail;   // an odd last row, twice
    bool mRgbLogged = false;
    // VIC reads the input blocks (vendor.codec2.ffmpeg.enc.zerocopy) until a block layout
    // or the device refuses; then the CPU converts them
    bool mZeroCopy = false;
    int mInputPath = 0;   // last logged input path: 1 zero-copy, 2 CPU
    std::map<std::pair<uint64_t, uint64_t>, InputLayout> mInputLayouts;
};

} // namespace android

#endif // C2_FFMPEG_VIDEO_ENCODE_COMPONENT_H
