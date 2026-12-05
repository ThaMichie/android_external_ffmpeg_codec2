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

#include "C2FFMPEGYuvConvert.h"

#include <algorithm>
#include <cstring>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define C2_YUV_NEON 1
#endif

namespace android {

void yuv420ToNv12Reference(const YuvSource& src, const Nv12Dest& dst) {
    int w = src.width, h = src.height;
    int cw = (w + 1) / 2, ch = (h + 1) / 2;
    for (int r = 0; r < dst.height; r++) {
        const uint8_t* s = src.y + (ptrdiff_t)std::min(r, h - 1) * src.yStride;
        memcpy(dst.y + (ptrdiff_t)r * dst.yStride, s, w);
        memset(dst.y + (ptrdiff_t)r * dst.yStride + w, s[w - 1], dst.width - w);
    }
    for (int r = 0; r < dst.height / 2; r++) {
        int sr = std::min(r, ch - 1);
        const uint8_t* su = src.u + (ptrdiff_t)sr * src.uStride;
        const uint8_t* sv = src.v + (ptrdiff_t)sr * src.vStride;
        uint8_t* d = dst.uv + (ptrdiff_t)r * dst.uvStride;
        for (int c = 0; c < dst.width / 2; c++) {
            int sc = std::min(c, cw - 1);
            d[2 * c]     = su[sc * src.uColInc];
            d[2 * c + 1] = sv[sc * src.vColInc];
        }
    }
}

// n U/V pairs from two planes
static void interleaveRow(uint8_t* d, const uint8_t* u, const uint8_t* v, int n) {
    int c = 0;
#ifdef C2_YUV_NEON
    for (; c + 16 <= n; c += 16) {
        uint8x16x2_t uv;
        uv.val[0] = vld1q_u8(u + c);
        uv.val[1] = vld1q_u8(v + c);
        vst2q_u8(d + 2 * c, uv);
    }
    if (c + 8 <= n) {
        uint8x8x2_t uv;
        uv.val[0] = vld1_u8(u + c);
        uv.val[1] = vld1_u8(v + c);
        vst2_u8(d + 2 * c, uv);
        c += 8;
    }
#endif
    for (; c < n; c++) {
        d[2 * c]     = u[c];
        d[2 * c + 1] = v[c];
    }
}

// n pairs, V first in the source (NV21), U first in the destination
static void swapPairsRow(uint8_t* d, const uint8_t* vu, int n) {
    int c = 0;
#ifdef C2_YUV_NEON
    for (; c + 16 <= n; c += 16) {
        vst1q_u8(d + 2 * c,      vrev16q_u8(vld1q_u8(vu + 2 * c)));
        vst1q_u8(d + 2 * c + 16, vrev16q_u8(vld1q_u8(vu + 2 * c + 16)));
    }
#endif
    for (; c < n; c++) {
        d[2 * c]     = vu[2 * c + 1];
        d[2 * c + 1] = vu[2 * c];
    }
}

// Any layout, one sample at a time
static void gatherRow(uint8_t* d, const uint8_t* u, int uInc, const uint8_t* v, int vInc, int n) {
    for (int c = 0; c < n; c++) {
        d[2 * c]     = u[c * uInc];
        d[2 * c + 1] = v[c * vInc];
    }
}

void yuv420ToNv12Rows(const YuvSource& src, const Nv12Dest& dst, int row0, int row1) {
    int w = src.width, h = src.height;
    int cw = (w + 1) / 2, ch = (h + 1) / 2;
    int pairs = dst.width / 2;

    // Luma: libc's memcpy is vectorised already; the columns past the picture repeat
    // its last sample, the rows past it its last row
    for (int r = row0; r < row1; r++) {
        const uint8_t* s = src.y + (ptrdiff_t)std::min(r, h - 1) * src.yStride;
        uint8_t* d = dst.y + (ptrdiff_t)r * dst.yStride;
        memcpy(d, s, w);
        if (dst.width > w)
            memset(d + w, s[w - 1], dst.width - w);
    }

    const bool nv12 = src.uColInc == 2 && src.vColInc == 2 && src.v == src.u + 1 &&
                      src.uStride == src.vStride;
    const bool nv21 = src.uColInc == 2 && src.vColInc == 2 && src.u == src.v + 1 &&
                      src.uStride == src.vStride;
    const bool planar = src.uColInc == 1 && src.vColInc == 1;
    for (int r = row0 / 2; r < row1 / 2; r++) {
        int sr = std::min(r, ch - 1);
        const uint8_t* su = src.u + (ptrdiff_t)sr * src.uStride;
        const uint8_t* sv = src.v + (ptrdiff_t)sr * src.vStride;
        uint8_t* d = dst.uv + (ptrdiff_t)r * dst.uvStride;
        int n = std::min(cw, pairs);
        if (nv12)
            memcpy(d, su, 2 * n);
        else if (nv21)
            swapPairsRow(d, sv, n);
        else if (planar)
            interleaveRow(d, su, sv, n);
        else
            gatherRow(d, su, src.uColInc, sv, src.vColInc, n);
        if (pairs > n) {
            // the last pair again up to the coded width
            uint8_t lu = d[2 * n - 2], lv = d[2 * n - 1];
            for (int c = n; c < pairs; c++) {
                d[2 * c]     = lu;
                d[2 * c + 1] = lv;
            }
        }
    }
}

SliceRunner::SliceRunner(unsigned threads) {
    for (unsigned i = 1; i < threads; i++)
        mWorkers.emplace_back([this] { loop(); });
}

SliceRunner::~SliceRunner() {
    {
        std::lock_guard<std::mutex> lock(mLock);
        mQuit = true;
    }
    mStart.notify_all();
    for (auto& t : mWorkers)
        t.join();
}

// Takes slices until none is left; called with the lock held, returns with it held
void SliceRunner::work(std::unique_lock<std::mutex>& lock) {
    while (mNext < mCount) {
        int i = mNext++;
        const std::function<void(int)>* fn = mFn;
        lock.unlock();
        (*fn)(i);
        lock.lock();
        if (++mFinished == mCount)
            mDone.notify_all();
    }
}

void SliceRunner::loop() {
    uint64_t seen = 0;
    std::unique_lock<std::mutex> lock(mLock);
    for (;;) {
        mStart.wait(lock, [&] { return mQuit || mGeneration != seen; });
        if (mQuit)
            return;
        seen = mGeneration;
        work(lock);
    }
}

void SliceRunner::run(int n, const std::function<void(int)>& fn) {
    if (n <= 0)
        return;
    std::unique_lock<std::mutex> lock(mLock);
    mFn = &fn;
    mCount = n;
    mNext = 0;
    mFinished = 0;
    mGeneration++;
    if (n > 1)
        mStart.notify_all();
    work(lock);
    mDone.wait(lock, [&] { return mFinished == mCount; });
    mFn = nullptr;
    mCount = 0;
}

void yuv420ToNv12(const YuvSource& src, const Nv12Dest& dst, SliceRunner* runner) {
    int slices = runner ? (int)runner->threads() : 1;
    // Slices of whole chroma rows (two luma rows), at least 16 luma rows each
    slices = std::max(1, std::min(slices, dst.height / 16));
    if (slices == 1) {
        yuv420ToNv12Rows(src, dst, 0, dst.height);
        return;
    }
    int step = ((dst.height / 2 + slices - 1) / slices) * 2;
    runner->run(slices, [&](int i) {
        int row0 = std::min(i * step, dst.height), row1 = std::min(row0 + step, dst.height);
        if (row0 < row1)
            yuv420ToNv12Rows(src, dst, row0, row1);
    });
}

} // namespace android
