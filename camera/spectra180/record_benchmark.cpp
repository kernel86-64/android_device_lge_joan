// SPDX-License-Identifier: Apache-2.0
// Native camera -> MediaCodec byte-buffer benchmark. Does not implement zero-copy.
#include <libcamera/libcamera.h>
#include <libcamera/formats.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaMuxer.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

extern "C" void ABinderProcess_startThreadPool();
using namespace libcamera;
using Clock = std::chrono::steady_clock;

struct Timing {
    std::vector<double> us;
    void add(Clock::time_point start) {
        us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - start).count());
    }
    void print(const char *name) {
        if (us.empty()) return;
        std::sort(us.begin(), us.end());
        double total = 0;
        for (double v : us) total += v;
        fprintf(stderr, "TIMING %s count=%zu mean_us=%.1f p50_us=%.1f p95_us=%.1f max_us=%.1f\n",
                name, us.size(), total / us.size(), us[us.size()/2],
                us[(us.size()-1)*95/100], us.back());
    }
};

struct Mapping {
    void *base = MAP_FAILED;
    size_t length = 0;
    const uint8_t *data = nullptr;
};

struct Benchmark {
    std::shared_ptr<Camera> camera;
    AMediaCodec *codec = nullptr;
    unsigned width, height, stride = 0, target, fps;
    unsigned codecStride = 0, sliceHeight = 0;
    bool codecAsync = std::getenv("JOAN_BENCH_CODEC_ASYNC") != nullptr;
    std::deque<int32_t> inputIndices;
    struct CodecOutput {
        int32_t index = -1;
        AMediaCodecBufferInfo info{};
        AMediaFormat *format = nullptr;
    };
    std::deque<CodecOutput> codecOutputs;
    static void inputAvailable(AMediaCodec *, void *user, int32_t index) {
        auto *self = static_cast<Benchmark *>(user);
        { std::lock_guard lock(self->mutex); self->inputIndices.push_back(index); }
        self->cv.notify_all();
    }
    static void outputAvailable(AMediaCodec *, void *user, int32_t index,
                                AMediaCodecBufferInfo *info) {
        auto *self = static_cast<Benchmark *>(user);
        { std::lock_guard lock(self->mutex); self->codecOutputs.push_back({index, *info, nullptr}); }
        self->cv.notify_all();
    }
    static void formatChanged(AMediaCodec *, void *user, AMediaFormat *format) {
        auto *self = static_cast<Benchmark *>(user);
        auto *copy = AMediaFormat_new();
        if (!copy || AMediaFormat_copy(copy, format) != AMEDIA_OK) {
            if (copy) AMediaFormat_delete(copy);
            self->fail("async format copy failed"); return;
        }
        { std::lock_guard lock(self->mutex); self->codecOutputs.push_back({-1, {}, copy}); }
        self->cv.notify_all();
    }
    static void codecError(AMediaCodec *, void *user, media_status_t status,
                           int32_t action, const char *) {
        fprintf(stderr, "CODEC_ERROR status=%d action=%d\n", status, action);
        static_cast<Benchmark *>(user)->fail("async codec error");
    }
    std::atomic<bool> abort{false}, finished{false}, accept{false};
    std::atomic<unsigned> errors{0};
    struct Pending { Request *request; Clock::time_point ready; };
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<Pending> pending;
    std::map<const FrameBuffer *, Mapping> mappings;
    unsigned submitted = 0, inputTimeouts = 0, maxPending = 0;
    uint64_t firstTs = 0, lastTs = 0, skippedSensorFrames = 0;
    uint32_t lastSequence = 0;
    Timing pendingTime, inputWait, copyTime, queueTime, frameService;

    bool mapBuffers(const std::vector<std::unique_ptr<FrameBuffer>> &buffers) {
        for (auto &buffer : buffers) {
            if (buffer->planes().size() != 1) return false;
            const auto &p = buffer->planes()[0];
            if (p.length < size_t(stride) * height * 3 / 2) return false;
            size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
            size_t offset = p.offset / page * page, skip = p.offset - offset;
            Mapping m;
            m.length = p.length + skip;
            m.base = mmap(nullptr, m.length, PROT_READ, MAP_SHARED, p.fd.get(), offset);
            if (m.base == MAP_FAILED) return false;
            m.data = static_cast<const uint8_t *>(m.base) + skip;
            mappings.emplace(buffer.get(), m);
        }
        return true;
    }
    void unmapBuffers() {
        for (auto &[buffer, m] : mappings) munmap(m.base, m.length);
        mappings.clear();
    }
    // Direct libcamera callback: only enqueue ownership of a completed request.
    // No codec calls, mappings, copies or per-frame logging in this thread.
    void complete(Request *request) {
        if (!accept || request->status() == Request::RequestCancelled) return;
        {
            std::lock_guard lock(mutex);
            if (!accept) return;
            pending.push_back({request, Clock::now()});
            maxPending = std::max(maxPending, static_cast<unsigned>(pending.size()));
        }
        cv.notify_all();
    }
    void fail(const char *message) {
        fprintf(stderr, "ERROR %s\n", message);
        {
            std::lock_guard lock(mutex);
            errors++; abort = true; finished = true;
        }
        cv.notify_all();
    }
    void worker() {
        while (!abort && submitted < target) {
            Pending job;
            {
                std::unique_lock lock(mutex);
                cv.wait(lock, [&] { return abort || !pending.empty(); });
                if (abort) return;
                job = pending.front(); pending.pop_front();
            }
            pendingTime.add(job.ready);
            auto serviceStart = Clock::now();
            auto *buffer = job.request->buffers().begin()->second;
            if (buffer->metadata().status != FrameMetadata::FrameSuccess) {
                fail("capture buffer failed"); return;
            }
            auto waitStart = Clock::now();
            ssize_t index = AMEDIACODEC_INFO_TRY_AGAIN_LATER;
            if (codecAsync) {
                std::unique_lock lock(mutex);
                cv.wait(lock, [&] { return abort || !inputIndices.empty(); });
                if (!abort) { index = inputIndices.front(); inputIndices.pop_front(); }
            } else {
                while (!abort && index == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
                    index = AMediaCodec_dequeueInputBuffer(codec, 2000);
                    if (index == AMEDIACODEC_INFO_TRY_AGAIN_LATER) inputTimeouts++;
                }
            }
            inputWait.add(waitStart);
            if (abort) return;
            if (index < 0) { fail("codec input dequeue failed"); return; }
            // CCodec finalizes byte-buffer stride after its first allocation.
            if (!codecStride) {
                auto *format = AMediaCodec_getInputFormat(codec);
                int32_t s = width, h = height;
                if (!format) { fail("codec input format missing"); return; }
                AMediaFormat_getInt32(format, "stride", &s);
                AMediaFormat_getInt32(format, "slice-height", &h);
                AMediaFormat_delete(format);
                if (s < int32_t(width) || h < int32_t(height)) {
                    fail("invalid codec input layout"); return;
                }
                codecStride = s; sliceHeight = h;
            }
            size_t capacity = 0;
            auto *dest = AMediaCodec_getInputBuffer(codec, index, &capacity);
            // ByteBuffer ends at the last visible UV byte; its final row
            // need not include stride padding (e.g. 2328-wide gralloc).
            size_t bytes = size_t(codecStride) * (sliceHeight + height/2 - 1) + width;
            auto mapping = mappings.find(buffer);
            if (!dest || capacity < bytes || mapping == mappings.end()) {
                fprintf(stderr, "LAYOUT capacity=%zu required=%zu stride=%u slice=%u image=%ux%u mapping=%d\n",
                        capacity, bytes, codecStride, sliceHeight, width, height, mapping != mappings.end());
                fail("codec input capacity or mapping mismatch"); return;
            }
            auto copyStart = Clock::now();
            const uint8_t *y = mapping->second.data, *uv = y + size_t(stride) * height;
            uint8_t *destUV = dest + size_t(codecStride) * sliceHeight;
            if (stride == codecStride) {
                // Source is this benchmark's private native DMA allocation.
                // Equal strides permit copying row padding as well as pixels.
                memcpy(dest, y, size_t(stride) * height);
                memcpy(destUV, uv, size_t(stride) * (height/2-1) + width);
            } else {
                for (unsigned row = 0; row < height; row++) {
                    memcpy(dest + size_t(row)*codecStride, y + size_t(row)*stride, width);
                    memset(dest + size_t(row)*codecStride + width, 0, codecStride-width);
                }
                for (unsigned row = 0; row < height/2; row++) {
                    memcpy(destUV + size_t(row)*codecStride, uv + size_t(row)*stride, width);
                    if (row+1 < height/2)
                        memset(destUV + size_t(row)*codecStride + width, 128, codecStride-width);
                }
            }
            // Only initialize padding; visible pixels have just been copied.
            memset(dest + size_t(codecStride)*height, 0,
                   size_t(codecStride)*(sliceHeight-height));
            copyTime.add(copyStart);
            uint64_t timestamp = buffer->metadata().timestamp / 1000;
            uint32_t sequence = buffer->metadata().sequence;
            if (!submitted) firstTs = timestamp;
            else {
                if (timestamp <= lastTs) { fail("non-monotonic capture timestamp"); return; }
                uint32_t distance = sequence - lastSequence;
                if (distance > 1 && distance < 0x80000000u) skippedSensorFrames += distance-1;
            }
            lastTs = timestamp; lastSequence = sequence;
            auto queueStart = Clock::now();
            auto result = AMediaCodec_queueInputBuffer(codec, index, 0, bytes, timestamp-firstTs,
                submitted+1 == target ? AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM : 0);
            queueTime.add(queueStart);
            if (result != AMEDIA_OK) { fail("codec input queue failed"); return; }
            submitted++;
            if (submitted < target && !abort) {
                job.request->reuse(Request::ReuseBuffers);
                job.request->controls().set(controls::FrameDurationLimits,
                    std::array<int64_t,2>{1000000/fps, 1000000/fps});
                if (camera->queueRequest(job.request)) { fail("camera requeue failed"); return; }
            }
            frameService.add(serviceStart);
        }
        {
            std::lock_guard lock(mutex);
            finished = true;
        }
        cv.notify_all();
    }
};

int main(int argc, char **argv) {
    if (argc < 6) {
        fprintf(stderr, "usage: %s WIDTH HEIGHT FPS FRAMES OUTPUT.mp4 [BUFFERS=4]\n", argv[0]);
        return 1;
    }
    Benchmark b;
    b.width = std::strtoul(argv[1], nullptr, 10);
    b.height = std::strtoul(argv[2], nullptr, 10);
    b.fps = std::strtoul(argv[3], nullptr, 10);
    b.target = std::strtoul(argv[4], nullptr, 10);
    unsigned buffers = argc > 6 ? std::strtoul(argv[6], nullptr, 10) : 4;
    if (!b.width || !b.height || (b.width&1) || (b.height&1) || !b.fps ||
        b.fps > 240 || !b.target || buffers < 4 || buffers > 16) return 1;
    ABinderProcess_startThreadPool();
    b.codec = AMediaCodec_createCodecByName("c2.v4l2.avc.encoder");
    if (!b.codec) return 2;
    auto *format = AMediaFormat_new();
    AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, "video/avc");
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, b.width);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, b.height);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_FRAME_RATE, b.fps);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_BIT_RATE, 24000000);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_COLOR_FORMAT, 21);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 1);
    auto result = AMediaCodec_configure(b.codec, format, nullptr, nullptr,
                                       AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
    AMediaFormat_delete(format);
    if (result == AMEDIA_OK && b.codecAsync) {
        AMediaCodecOnAsyncNotifyCallback callbacks = {
            Benchmark::inputAvailable, Benchmark::outputAvailable,
            Benchmark::formatChanged, Benchmark::codecError
        };
        result = AMediaCodec_setAsyncNotifyCallback(b.codec, callbacks, &b);
    }
    if (result != AMEDIA_OK || AMediaCodec_start(b.codec) != AMEDIA_OK) {
        AMediaCodec_delete(b.codec); return 3;
    }
    int fd = open(argv[5], O_CREAT|O_TRUNC|O_WRONLY, 0644);
    auto *muxer = fd < 0 ? nullptr : AMediaMuxer_new(fd, AMEDIAMUXER_OUTPUT_FORMAT_MPEG_4);
    if (!muxer) {
        if (fd >= 0) close(fd);
        AMediaCodec_stop(b.codec); AMediaCodec_delete(b.codec); return 4;
    }
    std::atomic<bool> stopOutput{false}, eos{false};
    unsigned encoded = 0, muxErrors = 0;
    int track = -1;
    Timing muxTime;
    std::thread output([&] {
        while (!stopOutput && !eos) {
            AMediaCodecBufferInfo info{};
            ssize_t index;
            AMediaFormat *callbackFormat = nullptr;
            if (b.codecAsync) {
                std::unique_lock lock(b.mutex);
                b.cv.wait_for(lock, std::chrono::milliseconds(20), [&] {
                    return stopOutput || !b.codecOutputs.empty();
                });
                if (stopOutput) break;
                if (b.codecOutputs.empty()) continue;
                auto event = b.codecOutputs.front(); b.codecOutputs.pop_front();
                callbackFormat = event.format;
                index = callbackFormat ? AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED : event.index;
                info = event.info;
            } else {
                index = AMediaCodec_dequeueOutputBuffer(b.codec, &info, 10000);
            }
            if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                auto *f = callbackFormat ? callbackFormat : AMediaCodec_getOutputFormat(b.codec);
                track = f ? AMediaMuxer_addTrack(muxer, f) : -1;
                if (f) AMediaFormat_delete(f);
                if (track < 0 || AMediaMuxer_start(muxer) != AMEDIA_OK) {
                    muxErrors++; b.fail("muxer start failed"); return;
                }
            } else if (index >= 0) {
                size_t capacity = 0;
                auto *data = AMediaCodec_getOutputBuffer(b.codec, index, &capacity);
                if (info.size > 0 && !(info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG)) {
                    auto start = Clock::now();
                    if (!data || info.offset < 0 || size_t(info.offset)+info.size > capacity ||
                        track < 0 || AMediaMuxer_writeSampleData(muxer, track, data, &info) != AMEDIA_OK)
                        muxErrors++;
                    muxTime.add(start); encoded++;
                }
                bool last = info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM;
                AMediaCodec_releaseOutputBuffer(b.codec, index, false);
                eos = last;
            } else if (index != AMEDIACODEC_INFO_TRY_AGAIN_LATER &&
                       index != AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
                b.fail("codec output dequeue failed"); return;
            }
        }
    });

    CameraManager manager;
    int status = manager.start();
    bool acquired = false, streaming = false;
    std::unique_ptr<CameraConfiguration> config;
    std::unique_ptr<FrameBufferAllocator> allocator;
    std::vector<std::unique_ptr<Request>> requests;
    std::thread worker;
    if (!status) {
        for (auto &camera : manager.cameras())
            if (camera->id().ends_with("camera@10")) b.camera = camera;
        if (!b.camera) status = 5;
    }
    if (!status) { status = b.camera->acquire(); acquired = !status; }
    if (!status) {
        config = b.camera->generateConfiguration({StreamRole::VideoRecording});
        if (!config || config->empty()) status = 6;
    }
    if (!status) {
        auto &s = config->at(0);
        s.size = {b.width,b.height}; s.pixelFormat = formats::NV12; s.bufferCount = buffers;
        if (config->validate() == CameraConfiguration::Invalid ||
            s.size != Size(b.width,b.height) || s.pixelFormat != formats::NV12) status = 6;
        else status = b.camera->configure(config.get());
        b.stride = s.stride;
        if (!status) {
            allocator = std::make_unique<FrameBufferAllocator>(b.camera);
            if (allocator->allocate(s.stream()) < 0 ||
                !b.mapBuffers(allocator->buffers(s.stream()))) status = 7;
        }
        if (!status) {
            b.camera->requestCompleted.connect(&b, &Benchmark::complete);
            for (auto &buffer : allocator->buffers(s.stream())) {
                auto request = b.camera->createRequest();
                if (!request || request->addBuffer(s.stream(), buffer.get())) { status=8; break; }
                request->controls().set(controls::FrameDurationLimits,
                    std::array<int64_t,2>{1000000/b.fps, 1000000/b.fps});
                requests.push_back(std::move(request));
            }
        }
    }
    if (!status) {
        b.accept = true; worker = std::thread([&] { b.worker(); });
        status = b.camera->start(); streaming = !status;
        if (!status) {
            for (auto &request : requests)
                if ((status = b.camera->queueRequest(request.get()))) break;
        }
        if (!status) {
            std::unique_lock lock(b.mutex);
            if (!b.cv.wait_for(lock, std::chrono::seconds(30), [&] { return b.finished.load(); }))
                status = 9;
        }
    }
    {
        std::lock_guard lock(b.mutex);
        b.accept = false; b.abort = true;
    }
    b.cv.notify_all();
    if (worker.joinable()) worker.join();
    if (streaming) b.camera->stop();
    requests.clear(); b.unmapBuffers(); allocator.reset(); config.reset();
    if (acquired) b.camera->release();
    b.camera.reset(); manager.stop();
    if (!status && !b.errors)
        for (unsigned i=0; i<250 && !eos; i++) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    { std::lock_guard lock(b.mutex); stopOutput = true; }
    b.cv.notify_all(); output.join();
    if (track >= 0 && AMediaMuxer_stop(muxer) != AMEDIA_OK) muxErrors++;
    AMediaMuxer_delete(muxer);
    if (fsync(fd)) muxErrors++;
    close(fd);
    AMediaCodec_stop(b.codec); AMediaCodec_delete(b.codec);
    for (auto &event : b.codecOutputs)
        if (event.format) AMediaFormat_delete(event.format);
    double measured = b.submitted > 1 && b.lastTs > b.firstTs ?
        (b.submitted-1)*1000000.0/(b.lastTs-b.firstTs) : 0;
    fprintf(stderr, "RESULT status=%d submitted=%u encoded=%u capture_sequence_gaps=%llu input_timeouts=%u max_pending=%u errors=%u mux_errors=%u eos=%d fps=%.3f\n",
            status, b.submitted, encoded, static_cast<unsigned long long>(b.skippedSensorFrames),
            b.inputTimeouts, b.maxPending, b.errors.load(), muxErrors, eos.load(), measured);
    b.pendingTime.print("completed_queue_wait"); b.inputWait.print("codec_input_wait");
    b.copyTime.print("pixel_copy"); b.queueTime.print("codec_input_queue");
    b.frameService.print("worker_service"); muxTime.print("mux_write");
    return status || b.errors || muxErrors || !eos || encoded != b.target ? 10 : 0;
}
