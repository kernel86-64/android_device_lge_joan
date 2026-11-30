// SPDX-License-Identifier: Apache-2.0
#include <android/native_window.h>
#include <atomic>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraMetadataTags.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaMuxer.h>
#include <thread>
#include <unistd.h>
extern "C" void ABinderProcess_startThreadPool();
struct State {
  std::atomic<bool> failed{false}, closed{false}, stopping{false};
  std::atomic<unsigned> frames{0};
  std::atomic<int64_t> first{0}, last{0};
};
static void disconnected(void *ctx, ACameraDevice *) {
  static_cast<State *>(ctx)->failed = true;
}
static void deviceError(void *ctx, ACameraDevice *, int error) {
  fprintf(stderr, "CAMERA_ERROR %d\n", error);
  static_cast<State *>(ctx)->failed = true;
}
static void closed(void *ctx, ACameraCaptureSession *) {
  static_cast<State *>(ctx)->closed = true;
}
static void ready(void *, ACameraCaptureSession *) {}
static void completed(void *ctx, ACameraCaptureSession *, ACaptureRequest *,
                      const ACameraMetadata *result) {
  auto *state = static_cast<State *>(ctx);
  ACameraMetadata_const_entry entry;
  if (ACameraMetadata_getConstEntry(result, ACAMERA_SENSOR_TIMESTAMP, &entry) ==
          ACAMERA_OK &&
      entry.count) {
    int64_t ts = entry.data.i64[0];
    if (state->frames.fetch_add(1) == 0)
      state->first = ts;
    state->last = ts;
  }
}
static void captureFailed(void *ctx, ACameraCaptureSession *, ACaptureRequest *,
                          ACameraCaptureFailure *failure) {
  if (!static_cast<State *>(ctx)->stopping) {
    fprintf(stderr, "CAPTURE_FAILED reason=%d\n", failure->reason);
    static_cast<State *>(ctx)->failed = true;
  }
}
int main(int argc, char **argv) {
  if (argc < 6) {
    fprintf(stderr, "usage: WIDTH HEIGHT FPS SECONDS FILE.mp4\n");
    return 1;
  }
  int w = atoi(argv[1]), h = atoi(argv[2]), fps = atoi(argv[3]),
      seconds = atoi(argv[4]);
  if (w <= 0 || h <= 0 || fps <= 0 || seconds <= 0 || seconds > 20)
    return 1;
  ABinderProcess_startThreadPool();
  State state;
  auto codec = AMediaCodec_createCodecByName("c2.v4l2.avc.encoder");
  if (!codec)
    return 2;
  auto fmt = AMediaFormat_new();
  AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, "video/avc");
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, w);
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, h);
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_FRAME_RATE, fps);
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_BIT_RATE, 24000000);
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 1);
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, 0x7f000789);
  auto res = AMediaCodec_configure(codec, fmt, nullptr, nullptr,
                                   AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
  AMediaFormat_delete(fmt);
  fprintf(stderr, "codec configure %d\n", res);
  if (res)
    return 3;
  ANativeWindow *window = nullptr;
  res = AMediaCodec_createInputSurface(codec, &window);
  fprintf(stderr, "input surface %d window=%p\n", res, window);
  if (res || !window)
    return 4;
  res = AMediaCodec_start(codec);
  fprintf(stderr, "codec start %d\n", res);
  if (res)
    return 5;
  int fd = open(argv[5], O_CREAT | O_TRUNC | O_WRONLY, 0644);
  auto mux =
      fd < 0 ? nullptr : AMediaMuxer_new(fd, AMEDIAMUXER_OUTPUT_FORMAT_MPEG_4);
  if (!mux)
    return 6;
  std::atomic<bool> stop{false}, eos{false};
  unsigned encoded = 0, muxErrors = 0;
  int track = -1;
  std::thread output([&] {
    while (!stop && !eos) {
      AMediaCodecBufferInfo info{};
      auto index = AMediaCodec_dequeueOutputBuffer(codec, &info, 10000);
      if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
        auto f = AMediaCodec_getOutputFormat(codec);
        track = AMediaMuxer_addTrack(mux, f);
        AMediaFormat_delete(f);
        if (track < 0 || AMediaMuxer_start(mux)) {
          muxErrors++;
          state.failed = true;
          break;
        }
      } else if (index >= 0) {
        size_t cap = 0;
        auto p = AMediaCodec_getOutputBuffer(codec, index, &cap);
        if (info.size > 0 &&
            !(info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG)) {
          if (!p || track < 0 ||
              AMediaMuxer_writeSampleData(mux, track, p, &info))
            muxErrors++;
          encoded++;
        }
        eos = info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM;
        AMediaCodec_releaseOutputBuffer(codec, index, false);
      } else if (index != AMEDIACODEC_INFO_TRY_AGAIN_LATER &&
                 index != AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
        fprintf(stderr, "output error %zd\n", index);
        state.failed = true;
        break;
      }
    }
  });
  auto manager = ACameraManager_create();
  ACameraDevice *device = nullptr;
  ACameraCaptureSession *session = nullptr;
  ACaptureRequest *request = nullptr;
  ACameraOutputTarget *target = nullptr;
  ACaptureSessionOutputContainer *container = nullptr;
  ACaptureSessionOutput *sessionOutput = nullptr;
  ACameraDevice_StateCallbacks deviceCallbacks{};
  deviceCallbacks.context = &state;
  deviceCallbacks.onDisconnected = disconnected;
  deviceCallbacks.onError = deviceError;
  auto status =
      ACameraManager_openCamera(manager, "0", &deviceCallbacks, &device);
  fprintf(stderr, "camera open %d\n", status);
  if (!status) {
    status =
        ACameraDevice_createCaptureRequest(device, TEMPLATE_RECORD, &request);
  }
  if (!status) {
    int32_t range[] = {fps, fps};
    status = ACaptureRequest_setEntry_i32(
        request, ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, 2, range);
  }
  if (!status)
    status = ACameraOutputTarget_create(window, &target);
  if (!status)
    status = ACaptureRequest_addTarget(request, target);
  if (!status)
    status = ACaptureSessionOutputContainer_create(&container);
  if (!status)
    status = ACaptureSessionOutput_create(window, &sessionOutput);
  if (!status)
    status = ACaptureSessionOutputContainer_add(container, sessionOutput);
  ACameraCaptureSession_stateCallbacks sessionCallbacks{&state, closed, ready,
                                                        ready};
  if (!status)
    status = ACameraDevice_createCaptureSession(device, container,
                                                &sessionCallbacks, &session);
  fprintf(stderr, "camera session %d\n", status);
  if (!status) {
    ACameraCaptureSession_captureCallbacks callbacks{};
    callbacks.context = &state;
    callbacks.onCaptureCompleted = completed;
    callbacks.onCaptureFailed = captureFailed;
    int sequence;
    status = ACameraCaptureSession_setRepeatingRequest(session, &callbacks, 1,
                                                       &request, &sequence);
    fprintf(stderr, "camera repeating %d\n", status);
  }
  if (!status) {
    for (int n = 0; n < seconds * 100 && !state.failed; n++)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  state.stopping = true;
  if (session) {
    ACameraCaptureSession_stopRepeating(session);
    ACameraCaptureSession_abortCaptures(session);
    ACameraCaptureSession_close(session);
  }
  if (device)
    ACameraDevice_close(device);
  if (session)
    for (int n = 0; n < 200 && !state.closed; n++)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
  if (request)
    ACaptureRequest_free(request);
  if (target)
    ACameraOutputTarget_free(target);
  if (container)
    ACaptureSessionOutputContainer_free(container);
  if (sessionOutput)
    ACaptureSessionOutput_free(sessionOutput);
  ACameraManager_delete(manager);
  res = AMediaCodec_signalEndOfInputStream(codec);
  fprintf(stderr, "signal EOS %d\n", res);
  for (int n = 0; n < 500 && !eos && !state.failed; n++)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  stop = true;
  output.join();
  if (track >= 0 && AMediaMuxer_stop(mux))
    muxErrors++;
  AMediaMuxer_delete(mux);
  if (fsync(fd))
    muxErrors++;
  close(fd);
  AMediaCodec_stop(codec);
  AMediaCodec_delete(codec);
  ANativeWindow_release(window);
  double rate =
      state.frames > 1 && state.last > state.first
          ? (state.frames - 1) * 1e9 / double(state.last - state.first)
          : 0;
  fprintf(stderr,
          "RESULT status=%d frames=%u encoded=%u eos=%d camera_error=%d "
          "mux_errors=%u capture_fps=%.3f\n",
          status, state.frames.load(), encoded, eos.load(), state.failed.load(),
          muxErrors, rate);
  return status || state.failed || muxErrors || !eos || !encoded ? 7 : 0;
}
