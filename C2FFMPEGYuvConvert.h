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

#ifndef C2_FFMPEG_YUV_CONVERT_H
#define C2_FFMPEG_YUV_CONVERT_H

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace android {

/*
 * CPU conversion of encoder input (YUV 4:2:0 as the client wrote it: planar, semi-planar
 * NV12 or NV21, any strides) into NV12 at the coded size, edges repeated. The input path
 * for blocks the device can't read itself. No Android dependencies, so that it can be
 * tested on its own (bit-exact against the scalar reference).
 */
struct YuvSource {
    const uint8_t* y;
    const uint8_t* u;
    const uint8_t* v;
    ptrdiff_t yStride, uStride, vStride;   // bytes from one row to the next
    int uColInc, vColInc;                  // bytes from one chroma sample to the next
    int width, height;                     // the picture
};

struct Nv12Dest {
    uint8_t* y;
    uint8_t* uv;
    ptrdiff_t yStride, uvStride;
    int width, height;                     // coded size, even, at least the picture's
};

// The conversion as the component did it first, one sample at a time (reference)
void yuv420ToNv12Reference(const YuvSource& src, const Nv12Dest& dst);

// Luma rows [row0, row1) of the destination (even numbers) and their chroma rows,
// with NEON for the common layouts; bit-exact with the reference
void yuv420ToNv12Rows(const YuvSource& src, const Nv12Dest& dst, int row0, int row1);

/*
 * Runs fn(0) .. fn(n - 1) on the calling thread and up to `threads - 1` workers, and
 * returns when all are done. The workers live as long as the runner.
 */
class SliceRunner {
public:
    explicit SliceRunner(unsigned threads);
    ~SliceRunner();
    unsigned threads() const { return mWorkers.size() + 1; }
    void run(int n, const std::function<void(int)>& fn);

private:
    void work(std::unique_lock<std::mutex>& lock);
    void loop();

    std::vector<std::thread> mWorkers;
    std::mutex mLock;
    std::condition_variable mStart, mDone;
    const std::function<void(int)>* mFn = nullptr;
    int mCount = 0, mNext = 0, mFinished = 0;
    uint64_t mGeneration = 0;
    bool mQuit = false;
};

// The whole frame in horizontal slices, one per runner thread (runner may be null)
void yuv420ToNv12(const YuvSource& src, const Nv12Dest& dst, SliceRunner* runner);

} // namespace android

#endif // C2_FFMPEG_YUV_CONVERT_H
