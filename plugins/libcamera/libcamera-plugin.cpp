/*
 * SPDX-FileCopyrightText: 2026 Jolla Mobile Ltd
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Design of the libcamera photo-api plugin.
 *
 * Scope: continuous streaming (preview, recording, still capture, raw), with
 * preview/recording frames re-queued as described in Buffers. Controls and
 * metadata are stubs. Still capture is JPEG: the libcamera stream is an
 * encodable YUV source (NV12 preferred, first supported YUV otherwise) and
 * the frame is converted to JPEG by feeding libjpeg's raw compression API
 * the downsampled planes (Y rows pointed at the source, Cb/Cr de-interleaved
 * into half-width rows). No JPEG blob header, no EXIF. If a backend ever
 * natively emits JPEG/MJPEG, pass it through without encoding.
 *
 * libcamera API: built against the old (pre-0.5) libcamera API.
 * Camera::controls() returns a ControlInfoMap with count() but no
 * contains() in all versions, and Camera::properties() a ControlList
 * with get<T>(). controls:: and properties:: are Control<T> objects.
 * Array controls are libcamera::Span<const T> with front() but no at();
 * newer libcamera generates std::span<const T> with dynamic extent
 * (front() and at() work). The toolchain EGL headers have no directly
 * callable eglCreateImageKHR (only the PFNEGLCREATEIMAGEKHRPROC
 * typedef), so the entry point is resolved with eglGetProcAddress()
 * and buffers get EGL_NO_IMAGE when the extension is missing.
 *
 * Threading: no plugin worker thread. libcamera's CameraManager thread is
 * the single event loop: it polls all streaming fds and emits
 * bufferCompleted, requestCompleted and disconnected on that thread. The
 * plugin's signal handlers run photo-api integration directly on that
 * thread, guarded by a per-camera plugin mutex. Never hold the plugin mutex
 * across a libcamera call: Camera::start()/stop() are blocking invokes onto
 * the CameraManager thread and Camera::queueRequest() is a queued invoke
 * that transfers ownership of the Request to the CameraManager thread.
 *
 * Global: one process-global CameraManager, started in
 * photo_plugin_init(), with cameraAdded hotplug and per-camera
 * disconnected hotplug. The core has no camera unregister API, so a
 * removed camera gets notify_disconnected and later open() fails cleanly.
 *
 * Camera: init() fills PhotoCameraInfo from camera properties (facing,
 * orientation, active array). orientation follows Android SENSOR_ORIENTATION
 * semantics (the clockwise angle needed to rotate the output upright in the
 * device's native orientation) and is converted from libcamera's
 * counter-clockwise Rotation as 360 - r. open() = Camera::acquire(), close()
 * = Camera::release().
 *
 * Streams: usage maps to StreamRole (preview/webcam -> Viewfinder,
 * recording -> VideoRecording, still-capture -> StillCapture, raw -> Raw).
 * create_stream() caches the supported formats and the default size from
 * generateConfiguration({role}). enumerate_configs() presents (fourcc =
 * PixelFormat fourcc, size, fps) filtered by the request; the RECOMMENDED
 * pass presents YUV/RGB only, the full pass everything including raw. The
 * RECOMMENDED pass presents the configuration's default size, every
 * enumerated size not exceeding it and, when libcamera exposes a continuous
 * range, that range clamped to the default (when only discrete sizes are
 * exposed, 16:9 and 4:3 crops of the default instead); the full pass
 * presents every enumerated size, the default and the unclamped continuous
 * range when exposed. The filter is exact: a specified size is emitted as
 * that exact size when it is step-aligned (relative to the range minimum,
 * per SizeRange::contains()) and within the range bounds, otherwise the
 * entry is skipped, and an unspecified size emits the continuous range;
 * the step comes from libcamera's StreamFormats::range() and the Unisoc
 * ISP step is not yet wired up in the pipeline, so the reported step is a
 * default until it is. The still-capture stream
 * advertises 'JPEG' at the sizes of its encodable YUV source format.
 * request_streams() builds one CameraConfiguration from all
 * active streams' selected configs, validates it (must be exactly
 * Valid, Adjusted is rejected) and calls configure(), then allocates
 * each stream's buffers with a FrameBufferAllocator (kNumBuffersPerStream
 * per stream, the pipeline requires at least 2 in flight for continuous
 * processing). Each stream requests a stride of its width aligned up to
 * kStrideAlign bytes: the Unisoc pipeline forwards it as the driver's
 * bytesperline, and mesa rejects the unaligned plane strides the driver
 * would otherwise derive when the dma-bufs are imported.
 *
 * Start/stop: Camera::start()/stop() are per-camera. Per-stream start() and
 * stop() keep a running-stream counter: the camera is started when the
 * counter goes 0 -> 1 and stopped when it goes 1 -> 0 and no request is in
 * flight. A running stream
 * gates which completed frames are delivered to the application; request
 * composition is independent of it (see Buffers).
 *
 * Buffers: each FrameBuffer has a state: FREE (in the pool, usable in a
 * request), INFLIGHT (in a queued request), COMPLETED (in the stream's
 * completion queue, awaiting get_next_buffer), ACQUIRED (held by the
 * application). The camera streams continuously: on stream start, on buffer
 * release, and on request completion, requests are queued carrying one FREE
 * buffer of each running non-still stream until every running non-still
 * stream has all kNumBuffersPerStream buffers in flight; a stream without
 * a free buffer is absent from the request, and a request completes when
 * all of its own buffers complete (Request::completeBuffer). Partial
 * requests are handled by the pipelines: rpi queues an internal buffer for a
 * stream the request lacks (PipelineHandlerBase::queueRequestDevice,
 * documented), ipu3 feeds its CIO2 capture stage with the request's raw
 * buffer or an internal buffer and queues only the ImgU outputs the request
 * carries, rkisp1 feeds its main path with an internal buffer when the
 * dewarper is in use and treats the self path as optional, and the simple
 * pipeline without a converter queues only the buffers the request carries
 * to the video node. The simple pipeline with an M2M converter (mtk-mdp)
 * stalls on a request missing any converter stream's buffer:
 * V4L2M2MConverter::queueBuffers() returns -EINVAL and
 * SimpleCameraData::imageBufferReady() ignores it, losing the internal
 * capture buffer; the plugin ignores this libcamera bug, as the converter is
 * not present on the target board. The software ISP variant has the same
 * flaw for a request without any processed buffer
 * (SoftwareIsp::queueBuffers() requires exactly one non-null output,
 * likewise ignored). With kNumBuffersPerStream buffers per stream, up to
 * kNumBuffersPerStream still captures can overlap, one per still buffer,
 * and each capture request also carries the first free buffer of every
 * running non-still stream. The camera idles
 * (started, no request) while every buffer of a running stream is
 * ACQUIRED, and resumes on the next release or start. A completed buffer of
 * a non-running stream is returned to the pool without frame_available().
 * An acquired buffer is never reused in a request. bufferCompleted() moves
 * INFLIGHT -> COMPLETED and, for the still
 * buffer of a still-capture request, encodes the JPEG before creating and
 * binding the PhotoBackendBuffer; frame_available() follows for running
 * streams. requestCompleted() applies the re-queue rule and, for the still
 * request, notifies capture done; the Request is then released.
 *
 * Buffer impl: PluginBuffers are heap-allocated and streams keep pointers
 * to them. A buffer the core has bound outlives stream destroy and is
 * freed by the core's destroy() callback (during stream release if not
 * acquired, later if acquired); stream destroy frees the buffers the core
 * never bound. Preview/recording/raw buffers wrap the FrameBuffer: map()
 * mmaps the dma-buf fd, release() munmaps it and returns the FrameBuffer to
 * the pool. Still-capture JPEG buffers are plugin-owned memory (no mmap),
 * freed in destroy(). create_egl_image() uses eglCreateImageKHR with
 * EGL_EXT_image_dma_buf_import, passing each plane's fd, offset, pitch and
 * modifier for the FrameBuffer's planes plus fourcc (every plane with an fd
 * carries the same modifier as plane 0, as mesa requires), and returns
 * EGL_NO_IMAGE for JPEG buffers.
 *
 * Capture: take_picture() queues a still request carrying the first FREE
 * still buffer plus the free buffers of the running preview streams, and
 * fails if no still buffer is FREE (all captures in flight or JPEGs
 * ACQUIRED).
 * The shutter is notified after the queue succeeds. notify_capture() fires
 * from the still request's requestCompleted (false on encode failure or
 * cancelled frame).
 *
 * Controls/metadata: ZOOM and FOCUS_MODE are implemented (the query
 * function table is null elsewhere): the zoom query reports a [1.0, 4.0]
 * range, the 4.0 bound matching the pipeline ISP maximum upscaling factor,
 * and maps to a ScalerCrop rectangle in sensor array coordinates: the
 * PixelArrayActiveAreas rectangle scaled by 1/zoom, centered and even-
 * aligned; that rectangle is attached as a request control to every queued
 * request, the pipeline transforms it to ISP window coordinates and applies
 * it to all streams. The focus query advertises auto focus only, when the
 * camera exposes an AfMode control; commit updates a control only when its
 * dirty bit is set and moves the AF lock state between UNLOCKED and
 * DISABLED. AF_AREAS are normalized rectangles of the displayed (zoom-
 * cropped) image, converted to sensor-coordinate rectangles clamped to the
 * active area and passed to the IPA as equally weighted AfWindows. Trigger,
 * force_lock and unlock put an AfTrigger (start or cancel) on the next
 * queued preview request and drive the AF lock state from the IPA AfState
 * of completed requests: trigger sets PENDING and, on the trigger request's
 * completion, SEARCHING or LOCKED per the focus state; force_lock sets
 * FORCE_LOCKING and locks on completion; unlock sets UNLOCKED immediately
 * and cancels the scan. Every request carries AfMode: manual, single-shot
 * auto while a trigger or force lock is in flight, and continuous auto
 * while unlocked. Metadata requests return out_valid = false.
 *
 * Frame rate: libcamera has no fps API. enumerate_configs() reports
 * min_fps = 0, max_fps = 30 when FrameDurationLimits is present in the
 * camera's control map, otherwise min_fps == max_fps == 30 (fixed). When
 * controls are implemented, set per-request FrameDurationLimits
 * (1e6/max_fps, min_fps > 0 ? 1e6/min_fps : 0) before queueRequest().
 *
 * Teardown: Camera::stop() completes synchronously; all pending requests
 * are cancelled and their completion signals have fired before it returns,
 * so stop() can drain and unbind all buffers, the allocator frees the
 * FrameBuffers and stream destroy is safe.
 *
 * TODO, missing in libcamera:
 * - No SOF (start of frame) event. The only timing information is per-frame
 *   FrameMetadata.timestamp, the SensorTimestamp metadata and FrameDuration
 *   (out, microseconds, pipeline-reported).
 * - No query of sensor frame-rate capabilities or modes; variable frame
 *   rate support can only be approximated by FrameDurationLimits presence
 *   and reading the effective limits back from metadata.
 * - FrameDuration metadata availability is pipeline-dependent.
 * - No per-stream frame rate enforcement, only the camera-wide
 *   FrameDurationLimits control.
 */

#include <cstdio>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

#include <algorithm>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <vector>

#include <jpeglib.h>

#include <libcamera/camera.h>
#include <libcamera/camera_manager.h>
#include <libcamera/control_ids.h>
#include <libcamera/controls.h>
#include <libcamera/fence.h>
#include <libcamera/framebuffer_allocator.h>
#include <libcamera/formats.h>
#include <libcamera/pixel_format.h>
#include <libcamera/property_ids.h>
#include <libcamera/request.h>
#include <libcamera/stream.h>
#include <photo-backend.h>

using namespace libcamera;

namespace {

constexpr unsigned int kNumBuffersPerStream = 4;

/* Conservative byte alignment for dma-buf plane strides. */
constexpr unsigned int kStrideAlign = 64;

struct JpegFormatInfo {
    unsigned int vertSubSample;
    unsigned int cStrideFactor;
    bool nvSwap;
};

const std::map<libcamera::PixelFormat, JpegFormatInfo> jpegFormatInfo = {
    { formats::NV12,   { 2, 1, false } },
    { formats::NV21,   { 2, 1, true } },
    { formats::NV16,   { 1, 1, false } },
    { formats::NV61,   { 1, 1, true } },
    { formats::NV24,   { 1, 2, false } },
    { formats::NV42,   { 1, 2, true } },
};

class JpegEncoder {
public:
    JpegEncoder()
    {
        compress.err = jpeg_std_error(&jerr);
        jpeg_create_compress(&compress);
    }

    ~JpegEncoder()
    {
        jpeg_destroy_compress(&compress);
    }

    int configure(const libcamera::PixelFormat &format, unsigned int width,
                  unsigned int height, unsigned int stride)
    {
        const auto iter = jpegFormatInfo.find(format);
        if (iter == jpegFormatInfo.end())
            return -ENOTSUP;

        info = &iter->second;
        this->width = width;
        this->height = height;
        this->stride = stride;

        compress.image_width = width;
        compress.image_height = height;
        compress.in_color_space = JCS_YCbCr;
        compress.input_components = 3;

        jpeg_set_defaults(&compress);

        compress.raw_data_in = TRUE;

        return 0;
    }

    int encode(const std::vector<std::span<const uint8_t>> &src, uint8_t *dest,
               size_t destSize, uint8_t **outbuffer, size_t *encodedSize,
               unsigned int quality)
    {
        if (!info || src.size() != 2)
            return -EINVAL;

        unsigned char *destination = dest;
        unsigned long size = destSize;

        jpeg_set_quality(&compress, quality, TRUE);
        jpeg_mem_dest(&compress, &destination, &size);
        jpeg_start_compress(&compress, TRUE);

        compressYuv(src);

        jpeg_finish_compress(&compress);

        *outbuffer = destination;
        *encodedSize = size;

        return 0;
    }

private:
    void compressYuv(const std::vector<std::span<const uint8_t>> &planes)
    {
        /* Feed libjpeg the downsampled planes directly: Y rows point at
         * the source, Cb and Cr are de-interleaved into width/2 rows.
         * One iMCU row (16 source rows) per call.
         */
        unsigned char *srcY = const_cast<unsigned char *>(planes[0].data());
        const unsigned char *srcC = planes[1].data();

        unsigned int cW = width / 2;
        unsigned int cbPos = info->nvSwap ? 1 : 0;
        unsigned int crPos = info->nvSwap ? 0 : 1;
        unsigned int cRows = (height + 1) / 2;

        std::vector<uint8_t> cbBuf(8 * cW);
        std::vector<uint8_t> crBuf(8 * cW);

        JSAMPROW yRow[16];
        JSAMPROW cbRow[8];
        JSAMPROW crRow[8];
        for (unsigned int c = 0; c < 8; c++) {
            cbRow[c] = &cbBuf[c * cW];
            crRow[c] = &crBuf[c * cW];
        }

        for (unsigned int top = 0; top < height; top += 16) {
            for (unsigned int y = 0; y < 16; y++) {
                unsigned int ry = top + y;
                if (ry >= height)
                    ry = height - 1;
                yRow[y] = &srcY[ry * stride];
            }

            for (unsigned int c = 0; c < 8; c++) {
                unsigned int cr = top / 2 + c;
                if (cr >= cRows)
                    cr = cRows - 1;
                const unsigned char *srcRow = srcC + cr * stride;
                uint8_t *cb = &cbBuf[c * cW];
                uint8_t *crOut = &crBuf[c * cW];
                for (unsigned int j = 0; j < cW; j++) {
                    cb[j] = srcRow[cbPos + 2 * j];
                    crOut[j] = srcRow[crPos + 2 * j];
                }
            }

            JSAMPARRAY rows[3];
            rows[0] = yRow;
            rows[1] = cbRow;
            rows[2] = crRow;
            jpeg_write_raw_data(&compress, rows, 16);
        }
    }

    struct jpeg_compress_struct compress;
    struct jpeg_error_mgr jerr;
    const JpegFormatInfo *info = nullptr;
    unsigned int width = 0;
    unsigned int height = 0;
    unsigned int stride = 0;
};

enum BufferState {
    BufferStateFree,
    BufferStateInflight,
    BufferStateCompleted,
    BufferStateAcquired,
};

struct PluginCamera;
struct PluginStream;

struct PluginBuffer : public PhotoBackendBuffer {
    PluginStream *stream;
    libcamera::FrameBuffer *frame = nullptr;
    BufferState state = BufferStateFree;
    bool isJpeg = false;
    uint32_t fourcc = 0;
    uint64_t modifier = 0;
    unsigned int numPlanes = 0;
    unsigned int width = 0;
    unsigned int height = 0;
    unsigned int stride = 0;
    PhotoBufferPlaneInfo planeInfo[3];
    void *mapped = nullptr;
    size_t mappedSize = 0;
    uint8_t *jpeg = nullptr;
    size_t jpegSize = 0;
};

bool bufferMap(PhotoBuffer *buffer)
{
    PluginBuffer *pb = static_cast<PluginBuffer *>(buffer->backend);

    if (pb->jpeg) {
        buffer->planes[0].data = pb->jpeg;
        buffer->planes[0].length = pb->jpegSize;
        return true;
    }

    size_t total = 0;
    for (unsigned int i = 0; i < pb->numPlanes; i++) {
        const auto &plane = pb->frame->planes()[i];
        size_t end = plane.offset + plane.length;
        if (end > total)
            total = end;
    }

    void *base = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED,
                      pb->frame->planes()[0].fd.get(), 0);
    if (base == MAP_FAILED)
        return false;

    for (unsigned int i = 0; i < pb->numPlanes; i++) {
        const auto &plane = pb->frame->planes()[i];
        buffer->planes[i].data = static_cast<uint8_t *>(base) + plane.offset;
        buffer->planes[i].length = plane.length;
    }

    pb->mapped = base;
    pb->mappedSize = total;

    return true;
}

void bufferRelease(PhotoBuffer *buffer);

void bufferDestroy(PhotoBackendBuffer *buffer);

void queueFreeBuffers(PluginCamera *pc);

static int32_t afModeFor(PluginCamera *pc);

static PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHR =
        (PFNEGLCREATEIMAGEKHRPROC) eglGetProcAddress("eglCreateImageKHR");

unsigned int planeStride(PluginBuffer *pb, unsigned int i)
{
    if (i == 0)
        return pb->stride;

    const unsigned int len0 = pb->frame->planes()[0].length;
    const unsigned int leni = pb->frame->planes()[i].length;

    if (leni && len0 / leni == 4)
        return pb->stride / 2;

    return pb->stride;
}

EGLImageKHR bufferCreateEglImage(PhotoBuffer *buffer, EGLDisplay dpy,
                                EGLContext ctx)
{
    PluginBuffer *pb = static_cast<PluginBuffer *>(buffer->backend);

    if (pb->isJpeg || !eglCreateImageKHR) {
        static bool logged;
        if (!logged)
            fprintf(stderr,
                    "libcamera-plugin: createEglImage: unavailable (%s), "
                    "fourcc 0x%08x %ux%u\n",
                    pb->isJpeg ? "jpeg" : "eglCreateImageKHR missing",
                    (unsigned) pb->fourcc, (unsigned) pb->width,
                    (unsigned) pb->height);
        logged = true;
        return EGL_NO_IMAGE;
    }

    static const EGLint planeFd[] = {
        EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT,
        EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE3_FD_EXT };
    static const EGLint planeOffset[] = {
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT,
        EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT };
    static const EGLint planePitch[] = {
        EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
        EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT };
    static const EGLint planeModLo[] = {
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
        EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT };
    static const EGLint planeModHi[] = {
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
        EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT };

    EGLint args[48];
    unsigned int n = 0;
    args[n++] = EGL_WIDTH;
    args[n++] = (EGLint) pb->width;
    args[n++] = EGL_HEIGHT;
    args[n++] = (EGLint) pb->height;
    args[n++] = EGL_LINUX_DRM_FOURCC_EXT;
    args[n++] = (EGLint) pb->fourcc;

    for (unsigned int i = 0; i < pb->numPlanes; i++) {
        args[n++] = planeFd[i];
        args[n++] = pb->frame->planes()[i].fd.get();
        args[n++] = planeOffset[i];
        args[n++] = (EGLint) pb->frame->planes()[i].offset;
        args[n++] = planePitch[i];
        args[n++] = (EGLint) planeStride(pb, i);
        args[n++] = planeModLo[i];
        args[n++] = (EGLint) pb->modifier;
        args[n++] = planeModHi[i];
        args[n++] = (EGLint) (pb->modifier >> 32);
    }

    args[n++] = EGL_NONE;

    EGLImageKHR img =
            eglCreateImageKHR(dpy, ctx, EGL_LINUX_DMA_BUF_EXT, NULL, args);

    if (!img) {
        static bool logged;
        if (!logged)
            fprintf(stderr,
                    "libcamera-plugin: createEglImage: failed, fourcc 0x%08x %ux%u, "
                    "stride %u, modifier 0x%llx, planes %u, fd %d, eglError 0x%x\n",
                    (unsigned) pb->fourcc, (unsigned) pb->width,
                    (unsigned) pb->height, (unsigned) pb->stride,
                    (unsigned long long) pb->modifier, (unsigned) pb->numPlanes,
                    (int) pb->frame->planes()[0].fd.get(),
                    (unsigned) eglGetError());
        logged = true;
    }

    return img;
}

const PhotoBufferImpl bufferImpl = {
    .version = PHOTO_BUFFER_LATEST_VERSION,
    .map = bufferMap,
    .release = bufferRelease,
    .create_egl_image = bufferCreateEglImage,
    .destroy = bufferDestroy,
};

bool encodeJpeg(PluginBuffer *pb, const PixelFormat &source)
{
    size_t total = 0;
    for (unsigned int i = 0; i < pb->numPlanes; i++) {
        const auto &plane = pb->frame->planes()[i];
        size_t end = plane.offset + plane.length;
        if (end > total)
            total = end;
    }

    void *base = mmap(nullptr, total, PROT_READ, MAP_SHARED,
                      pb->frame->planes()[0].fd.get(), 0);
    if (base == MAP_FAILED)
        return false;

    std::vector<std::span<const uint8_t>> planes;
    planes.reserve(pb->numPlanes);
    for (unsigned int i = 0; i < pb->numPlanes; i++) {
        const auto &plane = pb->frame->planes()[i];
        planes.push_back({ static_cast<uint8_t *>(base) + plane.offset,
                           plane.length });
    }

    if (pb->numPlanes == 2) {
        const auto iter = jpegFormatInfo.find(source);
        if (iter != jpegFormatInfo.end()) {
            const JpegFormatInfo *ji = &iter->second;

            unsigned int yMin = 255, yMax = 0;
            unsigned int cMin = 255, cMax = 0;

            const uint8_t *y = planes[0].data();
            for (unsigned int i = 0; i < (size_t) pb->height * pb->stride; i++) {
                if (y[i] < yMin)
                    yMin = y[i];
                if (y[i] > yMax)
                    yMax = y[i];
            }

            const uint8_t *c = planes[1].data();
            const unsigned int cRows = (pb->height + ji->vertSubSample - 1) / ji->vertSubSample;
            for (unsigned int i = 0; i < (size_t) cRows * pb->stride * ji->cStrideFactor; i++) {
                if (c[i] < cMin)
                    cMin = c[i];
                if (c[i] > cMax)
                    cMax = c[i];
            }

            fprintf(stderr, "libcamera-plugin: encodeJpeg: %s Y %u..%u, CbCr %u..%u\n",
                    source.toString().c_str(), (unsigned) yMin, (unsigned) yMax,
                    (unsigned) cMin, (unsigned) cMax);
        }
    }

    JpegEncoder encoder;
    if (encoder.configure(source, pb->width, pb->height, pb->stride)) {
        munmap(base, total);
        return false;
    }

    size_t destSize = total * 2 + 16384;
    uint8_t *jpeg = new (std::nothrow) uint8_t[destSize];
    if (!jpeg) {
        munmap(base, total);
        return false;
    }

    uint8_t *out = nullptr;
    size_t jpegSize = 0;
    int ret = encoder.encode(planes, jpeg, destSize, &out, &jpegSize, 95);

    munmap(base, total);

    if (ret) {
        delete[] jpeg;
        return false;
    }

    pb->jpeg = out;
    pb->jpegSize = jpegSize;

    return true;
}

struct PluginCamera : public PhotoBackendCamera {
    std::shared_ptr<libcamera::Camera> camera;
    std::mutex mutex;
    std::unique_ptr<libcamera::FrameBufferAllocator> allocator;
    std::list<PluginStream *> streams;
    uint64_t captureCookie = 0;
    int runningStreams = 0;
    int inflightRequests = 0;
    bool cameraStarted = false;
    bool removed = false;
    float zoom = 1.0f;
    libcamera::Rectangle zoomArea;
    libcamera::Rectangle zoomCrop;
    bool zoomConfigured = false;
    bool afSupported = false;
    unsigned int focusMode = PHOTO_AUTO_FOCUS;
    bool disableContinuousAf = false;
    bool afPending = false;
    int32_t afTrigger = -1;
    libcamera::Request *triggerRequest = nullptr;
    int lastAfState = -1;
    std::vector<libcamera::Rectangle> afWindows;
};

struct PluginStream : public PhotoBackendStream {
    PluginCamera *camera;
    PhotoStreamUsage usage;
    libcamera::StreamRole role;
    libcamera::Stream *libStream = nullptr;
    bool isJpeg;
    libcamera::StreamFormats formats;
    libcamera::Size defaultSize = { 0, 0 };
    libcamera::PixelFormat jpegSource;
    std::map<libcamera::PixelFormat, std::string> nativeFormats;
    std::list<PluginBuffer *> buffers;
    std::list<PluginBuffer *> completed;
    bool running = false;
};

void bufferRelease(PhotoBuffer *buffer)
{
    PluginBuffer *pb = static_cast<PluginBuffer *>(buffer->backend);
    PluginCamera *pc = pb->stream->camera;

    if (pb->mapped) {
        munmap(pb->mapped, pb->mappedSize);
        pb->mapped = nullptr;
        pb->mappedSize = 0;
    }

    {
        std::lock_guard<std::mutex> lock(pc->mutex);
        pb->state = BufferStateFree;
    }

    queueFreeBuffers(pc);
}

void bufferDestroy(PhotoBackendBuffer *buffer)
{
    PluginBuffer *pb = static_cast<PluginBuffer *>(buffer);

    if (pb->mapped) {
        munmap(pb->mapped, pb->mappedSize);
        pb->mapped = nullptr;
        pb->mappedSize = 0;
    }

    delete[] pb->jpeg;

    if (pb->stream) {
        std::lock_guard<std::mutex> lock(pb->stream->camera->mutex);
        pb->stream->buffers.remove(pb);
    }

    delete pb;
}

void queueFreeBuffers(PluginCamera *pc)
{
    for (;;) {
        std::vector<PluginBuffer *> bufs;

        {
            std::lock_guard<std::mutex> lock(pc->mutex);

            if (!pc->cameraStarted)
                return;

            for (auto *ps : pc->streams) {
                if (ps->isJpeg || !ps->running)
                    continue;

                for (auto *pb : ps->buffers)
                    if (pb->state == BufferStateFree) {
                        pb->state = BufferStateInflight;
                        bufs.push_back(pb);
                        break;
                    }
            }
        }

        if (bufs.empty())
            return;

        auto request = pc->camera->createRequest(0);

        bool haveCrop;
        bool afSupported;
        libcamera::Rectangle crop;
        int32_t afMode;
        std::vector<libcamera::Rectangle> afWindows;
        int32_t afTrigger = -1;
        {
            std::lock_guard<std::mutex> lock(pc->mutex);
            haveCrop = pc->zoomConfigured;
            crop = pc->zoomCrop;
            afSupported = pc->afSupported;
            afMode = afModeFor(pc);
            afWindows = pc->afWindows;
            if (pc->afPending) {
                pc->afPending = false;
                afTrigger = pc->afTrigger;
            }
        }

        if (haveCrop)
            request->controls().set(controls::ScalerCrop, crop);

        if (afSupported)
            request->controls().set(controls::AfMode, afMode);

        if (!afWindows.empty()) {
            request->controls().set(controls::AfMetering, controls::AfMeteringWindows);
            libcamera::Span<const libcamera::Rectangle> windows(afWindows);
            request->controls().set(controls::AfWindows, windows);
        }

        if (afTrigger != -1)
            request->controls().set(controls::AfTrigger, afTrigger);

        for (auto *pb : bufs)
            request->addBuffer(pb->stream->libStream, pb->frame);

        int ret = pc->camera->queueRequest(request.get());

        {
            std::lock_guard<std::mutex> lock(pc->mutex);

            if (ret) {
                fprintf(stderr, "libcamera-plugin: queueFreeBuffers: queueRequest = %d\n",
                        ret);
                for (auto *pb : bufs)
                    pb->state = BufferStateFree;
                return;
            } else {
                if (afTrigger != -1)
                    pc->triggerRequest = request.get();
                request.release();
                pc->inflightRequests++;
            }
        }
    }
}

libcamera::StreamRole usageToRole(PhotoStreamUsage usage)
{
    switch (usage) {
    case PHOTO_STREAM_USAGE_PREVIEW:
    case PHOTO_STREAM_USAGE_WEBCAM:
        return libcamera::StreamRole::Viewfinder;
    case PHOTO_STREAM_USAGE_RECORDING:
        return libcamera::StreamRole::VideoRecording;
    case PHOTO_STREAM_USAGE_STILL_CAPTURE:
        return libcamera::StreamRole::StillCapture;
    case PHOTO_STREAM_USAGE_RAW:
        return libcamera::StreamRole::Raw;
    }

    return libcamera::StreamRole::Viewfinder;
}

void streamEnumerate(PhotoStream *stream, const PhotoConfig *filter,
                     PhotoConfigIteratorCallback cb, void *userdata,
                     PhotoStreamConfigFlags flags, PhotoAvailableConfig *info);
bool streamStart(PhotoStream *stream);
void streamStop(PhotoStream *stream);
bool streamTakePicture(PhotoStream *stream);
PhotoBuffer *streamGetNextBuffer(PhotoStream *stream, int num_meta_reqs,
                                 PhotoMetadataRequest *meta_reqs);
void streamDestroy(PhotoBackendStream *stream);

const PhotoStreamImpl streamImpl = {
    .version = PHOTO_STREAM_LATEST_VERSION,
    .enumerate_configs = streamEnumerate,
    .start = streamStart,
    .stop = streamStop,
    .take_picture = streamTakePicture,
    .get_next_buffer = streamGetNextBuffer,
    .destroy = streamDestroy,
};

PhotoStream *streamCreate(PhotoCamera *camera, PhotoStreamUsage usage)
{
    PluginCamera *pc = static_cast<PluginCamera *>(camera->backend);

    {
        std::lock_guard<std::mutex> lock(pc->mutex);

        if (pc->removed)
            return nullptr;
    }

    auto config = pc->camera->generateConfiguration({ usageToRole(usage) });
    if (!config) {
        fprintf(stderr, "libcamera-plugin: streamCreate: no configuration for usage %d\n",
                (int) usage);
        return nullptr;
    }

    if (config->at(0).formats().pixelformats().empty()) {
        fprintf(stderr, "libcamera-plugin: streamCreate: no formats for usage %d\n",
                (int) usage);
        return nullptr;
    }

    PluginStream *ps = new PluginStream;
    ps->camera = pc;
    ps->usage = usage;
    ps->role = usageToRole(usage);
    ps->isJpeg = usage == PHOTO_STREAM_USAGE_STILL_CAPTURE;
    ps->formats = config->at(0).formats();
    ps->defaultSize = config->at(0).size;

    for (const auto &pf : ps->formats.pixelformats())
        ps->nativeFormats[pf] = pf.toString();

    if (ps->isJpeg) {
        const auto &pfs = ps->formats.pixelformats();
        auto found = std::find(pfs.begin(), pfs.end(), formats::MJPEG);
        if (found != pfs.end()) {
            ps->jpegSource = *found;
        } else {
            for (const auto &jf : jpegFormatInfo) {
                found = std::find(pfs.begin(), pfs.end(), jf.first);
                if (found != pfs.end()) {
                    ps->jpegSource = *found;
                    break;
                }
            }
        }

        if (ps->jpegSource.fourcc() == 0) {
            fprintf(stderr,
                    "libcamera-plugin: streamCreate: no JPEG source format, available:");
            for (const auto &pf : ps->formats.pixelformats())
                fprintf(stderr, " %s", pf.toString().c_str());
            fprintf(stderr, "\n");
            delete ps;
            return nullptr;
        }

        fprintf(stderr, "libcamera-plugin: streamCreate: usage %d, JPEG source %s\n",
                (int) usage, ps->jpegSource.toString().c_str());
    }

    {
        std::lock_guard<std::mutex> lock(pc->mutex);
        pc->streams.push_back(ps);
    }

    photo_backend_init_stream(pc, ps, usage, &streamImpl);

    return ps->photo_stream;
}

void streamEnumerate(PhotoStream *stream, const PhotoConfig *filter,
                     PhotoConfigIteratorCallback cb, void *userdata,
                     PhotoStreamConfigFlags flags, PhotoAvailableConfig *info)
{
    PluginStream *ps = static_cast<PluginStream *>(stream->backend);
    PluginCamera *pc = ps->camera;
    std::lock_guard<std::mutex> lock(pc->mutex);

    int minFps = pc->camera->controls().count(controls::FrameDurationLimits.id())
                ? 0 : 30;

    auto emit = [&](uint32_t fourcc, const libcamera::PixelFormat &source,
                    const libcamera::SizeRange &range)
    {
        PhotoConfigIntRange w, h;

        if (filter && filter->width >= 0) {
            if (filter->width < (int) range.min.width ||
                filter->width > (int) range.max.width ||
                (range.hStep != 0 &&
                 (filter->width - (int) range.min.width) % (int) range.hStep != 0))
                return;
            w = { filter->width, filter->width, (int) range.hStep };
        } else {
            w = { (int) range.min.width, (int) range.max.width, (int) range.hStep };
        }

        if (filter && filter->height >= 0) {
            if (filter->height < (int) range.min.height ||
                filter->height > (int) range.max.height ||
                (range.vStep != 0 &&
                 (filter->height - (int) range.min.height) % (int) range.vStep != 0))
                return;
            h = { filter->height, filter->height, (int) range.vStep };
        } else {
            h = { (int) range.min.height, (int) range.max.height, (int) range.vStep };
        }

        if (filter) {
            if (filter->format != 0 && filter->format != fourcc)
                return;
            if (filter->min_fps >= 0 && 30 < filter->min_fps)
                return;
            if (filter->max_fps >= 0 && minFps > filter->max_fps)
                return;
        }

        PhotoAvailableConfig cfg;
        cfg.format = fourcc;
        cfg.width = w;
        cfg.height = h;
        cfg.min_fps = { minFps, 30, 1 };
        cfg.max_fps = { minFps, 30, 1 };
        cfg.native_format = ps->nativeFormats.at(source).c_str();

        cb(userdata, &cfg);
        *info = cfg;
    };

    auto emitCrop = [&](uint32_t fourcc, const libcamera::PixelFormat &source,
                        unsigned int num, unsigned int den)
    {
        const libcamera::Size &d = ps->defaultSize;
        libcamera::Size c;

        if (d.width * den >= d.height * num) {
            c = { (d.height * num / den / 2) * 2, d.height };
        } else {
            c = { d.width, (d.width * den / num / 2) * 2 };
        }

        if (c.width && c.height && (c.width != d.width || c.height != d.height))
            emit(fourcc, source, libcamera::SizeRange(c));
    };

    auto enumerateFormat = [&](uint32_t fourcc, const libcamera::PixelFormat &source)
    {
        const libcamera::SizeRange range = ps->formats.range(source);
        const bool continuous = range.min != range.max;

        if (flags & PHOTO_STREAM_CONFIG_RECOMMENDED) {
            emit(fourcc, source, libcamera::SizeRange(ps->defaultSize));

            for (const auto &size : ps->formats.sizes(source))
                if (size.width <= ps->defaultSize.width &&
                    size.height <= ps->defaultSize.height &&
                    (size.width != ps->defaultSize.width ||
                     size.height != ps->defaultSize.height))
                    emit(fourcc, source, libcamera::SizeRange(size));

            if (continuous) {
                libcamera::SizeRange clamped = range;
                if (clamped.max.width > ps->defaultSize.width ||
                    clamped.max.height > ps->defaultSize.height)
                    clamped.max = ps->defaultSize;
                emit(fourcc, source, clamped);
            } else {
                emitCrop(fourcc, source, 16, 9);
                emitCrop(fourcc, source, 4, 3);
            }
        } else {
            std::vector<libcamera::Size> sizes = ps->formats.sizes(source);

            for (const auto &size : sizes)
                emit(fourcc, source, libcamera::SizeRange(size));

            if (std::find(sizes.begin(), sizes.end(), ps->defaultSize) == sizes.end())
                emit(fourcc, source, libcamera::SizeRange(ps->defaultSize));

            if (continuous) {
                emit(fourcc, source, range);
            } else {
                emitCrop(fourcc, source, 16, 9);
                emitCrop(fourcc, source, 4, 3);
            }
        }
    };

    if (ps->isJpeg)
        enumerateFormat(0x4745504a, ps->jpegSource);

    for (const auto &pf : ps->formats.pixelformats()) {
        if ((flags & PHOTO_STREAM_CONFIG_RECOMMENDED) &&
            jpegFormatInfo.find(pf) == jpegFormatInfo.end())
            continue;

        enumerateFormat(pf.fourcc(), pf);
    }
}

bool streamStart(PhotoStream *stream)
{
    PluginStream *ps = static_cast<PluginStream *>(stream->backend);
    PluginCamera *pc = ps->camera;
    bool startCamera;

    {
        std::lock_guard<std::mutex> lock(pc->mutex);
        startCamera = !pc->cameraStarted;
    }

    if (startCamera) {
        int ret = pc->camera->start(nullptr);
        fprintf(stderr, "libcamera-plugin: streamStart: start = %d\n", ret);
        if (ret)
            return false;
    }

    {
        std::lock_guard<std::mutex> lock(pc->mutex);
        pc->cameraStarted = true;
        ps->running = true;
        pc->runningStreams++;
    }

    queueFreeBuffers(pc);

    return true;
}

void streamStop(PhotoStream *stream)
{
    PluginStream *ps = static_cast<PluginStream *>(stream->backend);
    PluginCamera *pc = ps->camera;
    bool stopCamera;

    {
        std::lock_guard<std::mutex> lock(pc->mutex);

        if (!ps->running)
            return;

        ps->running = false;
        pc->runningStreams--;
        stopCamera = pc->runningStreams == 0 && pc->inflightRequests == 0;
    }

    if (stopCamera) {
        pc->camera->stop();

        std::lock_guard<std::mutex> lock(pc->mutex);
        pc->cameraStarted = false;
    }

    photo_backend_stream_stopped(ps);
}

bool streamTakePicture(PhotoStream *stream)
{
    PluginStream *ps = static_cast<PluginStream *>(stream->backend);
    PluginCamera *pc = ps->camera;
    PhotoCamera *camera = stream->camera;

    PluginBuffer *stillBuf = nullptr;
    std::vector<PluginBuffer *> bufs;
    uint64_t cookie;
    bool startCamera;

    {
        std::lock_guard<std::mutex> lock(pc->mutex);

        for (auto *pb : ps->buffers)
            if (pb->state == BufferStateFree) {
                stillBuf = pb;
                break;
            }

        if (!stillBuf) {
            fprintf(stderr, "libcamera-plugin: takePicture: no free still buffer\n");
            return false;
        }

        cookie = ++pc->captureCookie;

        for (int i = 0; i < camera->num_streams; i++) {
            if (camera->streams[i] == stream)
                continue;

            PluginStream *other = static_cast<PluginStream *>(camera->streams[i]->backend);
            if (!other->running)
                continue;

            for (auto *pb : other->buffers)
                if (pb->state == BufferStateFree) {
                    bufs.push_back(pb);
                    break;
                }
        }

        startCamera = !pc->cameraStarted;
    }

    if (startCamera) {
        int ret = pc->camera->start(nullptr);
        fprintf(stderr, "libcamera-plugin: takePicture: start = %d\n", ret);
        if (ret)
            return false;

        std::lock_guard<std::mutex> lock(pc->mutex);
        pc->cameraStarted = true;
    }

    {
        std::lock_guard<std::mutex> lock(pc->mutex);
        stillBuf->state = BufferStateInflight;
        for (auto *pb : bufs)
            pb->state = BufferStateInflight;
    }

    auto request = pc->camera->createRequest(cookie);

    bool haveCrop;
    bool afSupported;
    libcamera::Rectangle crop;
    int32_t afMode;
    std::vector<libcamera::Rectangle> afWindows;
    {
        std::lock_guard<std::mutex> lock(pc->mutex);
        haveCrop = pc->zoomConfigured;
        crop = pc->zoomCrop;
        afSupported = pc->afSupported;
        afMode = afModeFor(pc);
        afWindows = pc->afWindows;
    }

    if (haveCrop)
        request->controls().set(controls::ScalerCrop, crop);

    if (afSupported)
        request->controls().set(controls::AfMode, afMode);

    if (!afWindows.empty()) {
        request->controls().set(controls::AfMetering, controls::AfMeteringWindows);
        libcamera::Span<const libcamera::Rectangle> windows(afWindows);
        request->controls().set(controls::AfWindows, windows);
    }

    request->addBuffer(ps->libStream, stillBuf->frame);
    for (auto *pb : bufs)
        request->addBuffer(pb->stream->libStream, pb->frame);

    int ret = pc->camera->queueRequest(request.get());
    fprintf(stderr, "libcamera-plugin: takePicture: queueRequest = %d\n", ret);

    {
        std::lock_guard<std::mutex> lock(pc->mutex);

        if (ret) {
            stillBuf->state = BufferStateFree;
            for (auto *pb : bufs)
                pb->state = BufferStateFree;
            return false;
        }

        request.release();
        pc->inflightRequests++;
    }

    photo_backend_notify_shutter(pc);

    return true;
}

PhotoBuffer *streamGetNextBuffer(PhotoStream *stream, int num_meta_reqs,
                                 PhotoMetadataRequest *meta_reqs)
{
    PluginStream *ps = static_cast<PluginStream *>(stream->backend);
    PluginCamera *pc = ps->camera;

    std::lock_guard<std::mutex> lock(pc->mutex);

    if (ps->completed.empty())
        return nullptr;

    PluginBuffer *pb = *ps->completed.begin();
    ps->completed.erase(ps->completed.begin());
    pb->state = BufferStateAcquired;

    for (int i = 0; i < num_meta_reqs; i++)
        meta_reqs[i].out_valid = false;

    return pb->photo_buffer;
}

void streamDestroy(PhotoBackendStream *stream)
{
    PluginStream *ps = static_cast<PluginStream *>(stream);
    PluginCamera *pc = ps->camera;

    {
        std::lock_guard<std::mutex> lock(pc->mutex);
        pc->streams.remove(ps);
    }

    for (auto *pb : ps->buffers) {
        pb->stream = nullptr;

        if (!pb->photo_buffer)
            delete pb;
    }

    delete ps;
}

bool cameraOpen(PhotoCamera *camera)
{
    PluginCamera *pc = static_cast<PluginCamera *>(camera->backend);

    {
        std::lock_guard<std::mutex> lock(pc->mutex);
        if (pc->removed)
            return false;
    }

    int ret = pc->camera->acquire();
    fprintf(stderr, "libcamera-plugin: open: acquire = %d\n", ret);
    if (ret)
        return false;

    {
        std::lock_guard<std::mutex> lock(pc->mutex);
        pc->afSupported = pc->camera->controls().count(controls::AfMode.id()) != 0;
        pc->focusMode = camera->focus_mode;
        pc->disableContinuousAf = false;
        pc->afPending = false;
        pc->afTrigger = -1;
        pc->triggerRequest = nullptr;
        pc->lastAfState = -1;
        pc->afWindows.clear();
    }

    photo_backend_begin_state_change(pc);
    PhotoControlLockState state = pc->afSupported
            ? PHOTO_CONTROL_STATE_UNLOCKED
            : PHOTO_CONTROL_STATE_DISABLED;
    bool changed = camera->lock_states[PHOTO_CONTROL_LOCK_ID_AF] != state;
    camera->lock_states[PHOTO_CONTROL_LOCK_ID_AF] = state;
    photo_backend_end_state_change(pc, changed);

    return true;
}

void cameraClose(PhotoCamera *camera)
{
    static_cast<PluginCamera *>(camera->backend)->camera->release();
}

void cameraDestroy(PhotoBackendCamera *camera)
{
    delete static_cast<PluginCamera *>(camera);
}

bool cameraRequestStreams(PhotoCamera *camera)
{
    PluginCamera *pc = static_cast<PluginCamera *>(camera->backend);

    std::vector<PluginStream *> streams;

    {
        std::lock_guard<std::mutex> lock(pc->mutex);

        for (int i = 0; i < camera->num_streams; i++)
            streams.push_back(static_cast<PluginStream *>(camera->streams[i]->backend));
    }

    fprintf(stderr, "libcamera-plugin: request_streams: %zu stream(s)\n",
            streams.size());

    for (size_t i = 0; i < streams.size(); i++) {
        const PhotoFixedConfig *scfg = camera->streams[i]->config;
        fprintf(stderr,
                "libcamera-plugin:   stream %zu: role %d, usage %d, 0x%08x %ux%u\n",
                i, (int) streams[i]->role, (int) streams[i]->usage, scfg->format,
                (unsigned) scfg->width, (unsigned) scfg->height);
    }

    if (streams.empty()) {
        fprintf(stderr, "libcamera-plugin: request_streams: no streams, fail\n");
        return false;
    }

    std::vector<StreamRole> roles;
    for (auto *ps : streams)
        roles.push_back(ps->role);

    auto config = pc->camera->generateConfiguration(roles);
    if (!config) {
        fprintf(stderr,
                "libcamera-plugin: request_streams: generateConfiguration failed, fail\n");
        return false;
    }

    for (size_t i = 0; i < streams.size(); i++) {
        StreamConfiguration &cfg = config->at(i);
        const PhotoFixedConfig *scfg = camera->streams[i]->config;

        if (scfg->format == 0x4745504a) {
            cfg.pixelFormat = streams[i]->jpegSource;
        } else {
            cfg.pixelFormat = PixelFormat(scfg->format, 0);
        }

        cfg.size.width = scfg->width;
        cfg.size.height = scfg->height;
        cfg.stride = (scfg->width + kStrideAlign - 1) & ~(kStrideAlign - 1);
        cfg.frameSize = 0;
        cfg.bufferCount = kNumBuffersPerStream;
    }

    for (size_t i = 0; i < streams.size(); i++) {
        const StreamFormats &fmts = config->at(i).formats();

        fprintf(stderr, "libcamera-plugin:   stream %zu supports:", i);
        for (const auto &pf : fmts.pixelformats())
            fprintf(stderr, " %s", pf.toString().c_str());
        fprintf(stderr, "\n");

        for (const auto &pf : fmts.pixelformats())
            for (const auto &size : fmts.sizes(pf))
                fprintf(stderr, "libcamera-plugin:     %s %ux%u\n",
                        pf.toString().c_str(), (unsigned) size.width,
                        (unsigned) size.height);
    }

    if (config->validate() != CameraConfiguration::Valid) {
        fprintf(stderr, "libcamera-plugin: request_streams: validation failed, fail\n");
        return false;
    }

    int ret = pc->camera->configure(config.get());
    if (ret) {
        fprintf(stderr, "libcamera-plugin: request_streams: configure failed: %d, fail\n",
                ret);
        return false;
    }

    fprintf(stderr, "libcamera-plugin: request_streams: configure ok, AfMode in camera controls = %zu\n",
            pc->camera->controls().count(controls::AfMode.id()));

    auto allocator = std::make_unique<FrameBufferAllocator>(pc->camera);

    for (size_t i = 0; i < streams.size(); i++) {
        ret = allocator->allocate(config->at(i).stream());
        if (ret < 0) {
            fprintf(stderr,
                    "libcamera-plugin: request_streams: allocate failed for stream %zu: %d, fail\n",
                    i, ret);
            return false;
        }
    }

    size_t numBuffers = 0;

    {
        std::lock_guard<std::mutex> lock(pc->mutex);
        pc->allocator = std::move(allocator);

        for (size_t i = 0; i < streams.size(); i++) {
            PluginStream *ps = streams[i];
            const StreamConfiguration &cfg = config->at(i);

            ps->libStream = cfg.stream();

            for (const auto &fb : pc->allocator->buffers(cfg.stream())) {
                numBuffers++;
                PluginBuffer *pb = new PluginBuffer{};
                ps->buffers.push_back(pb);
                pb->stream = ps;
                pb->frame = fb.get();
                pb->isJpeg = ps->isJpeg;
                pb->width = cfg.size.width;
                pb->height = cfg.size.height;
                pb->stride = cfg.stride;
                pb->fourcc = camera->streams[i]->config->format == 0x4745504a
                                ? 0x4745504a
                                : cfg.pixelFormat.fourcc();
                pb->modifier = cfg.pixelFormat.modifier();
                pb->numPlanes = fb->planes().size();
                pb->planeInfo[0] = { .stride = (size_t) cfg.stride,
                                     .max_length = fb->planes()[0].length };
                fb->setCookie(reinterpret_cast<uint64_t>(pb));
            }
        }
    }

    fprintf(stderr, "libcamera-plugin: request_streams: ok, %zu buffer(s)\n",
            numBuffers);

    return true;
}

void cameraReleaseStreams(PhotoCamera *camera)
{
    PluginCamera *pc = static_cast<PluginCamera *>(camera->backend);

    bool stopCamera;
    std::vector<PluginBuffer *> toUnbind;

    {
        std::lock_guard<std::mutex> lock(pc->mutex);

        stopCamera = pc->cameraStarted;

        for (int i = 0; i < camera->num_streams; i++) {
            PluginStream *ps = static_cast<PluginStream *>(camera->streams[i]->backend);
            ps->running = false;

            for (auto *pb : ps->buffers)
                if (pb->photo_buffer)
                    toUnbind.push_back(pb);
        }
    }

    if (stopCamera)
        pc->camera->stop();

    {
        std::lock_guard<std::mutex> lock(pc->mutex);
        pc->cameraStarted = false;
        pc->runningStreams = 0;
        pc->inflightRequests = 0;
    }

    for (auto *pb : toUnbind)
        photo_backend_unbind_buffer(pb);

    std::lock_guard<std::mutex> lock(pc->mutex);
    pc->allocator.reset();
}

/* Matches the pipeline ISP maximum upscaling factor. */
constexpr float kMaxZoom = 4.0f;

static libcamera::Rectangle zoomToCrop(const libcamera::Rectangle &area, float zoom)
{
    if (zoom < 1.0f)
        zoom = 1.0f;

    int w = (int) (area.width / zoom);
    int h = (int) (area.height / zoom);

    w = (w / 2) * 2;
    h = (h / 2) * 2;
    if (w < 2)
        w = 2;
    if (h < 2)
        h = 2;

    return libcamera::Rectangle(area.x + (area.width - w) / 2,
                                area.y + (area.height - h) / 2,
                                w, h);
}

static void configureZoom(PluginCamera *pc)
{
    if (pc->zoomConfigured)
        return;

    auto areas = pc->camera->properties().get(properties::PixelArrayActiveAreas);
    if (!areas || areas->empty())
        return;

    pc->zoomArea = areas->front();
    pc->zoomConfigured = true;
    pc->zoomCrop = zoomToCrop(pc->zoomArea, pc->zoom);
}

void cameraQueryZoom(PhotoCamera *camera)
{
    PluginCamera *pc = static_cast<PluginCamera *>(camera->backend);

    std::lock_guard<std::mutex> lock(pc->mutex);

    configureZoom(pc);
    if (!pc->zoomConfigured)
        return;

    camera->zoom_info = { 1.0f, kMaxZoom, 0.01f };
}

/*
 * Converts the metering areas from normalized coordinates of the displayed
 * (zoom-cropped) image to sensor array coordinates.
 */
static void updateAfWindows(PluginCamera *pc)
{
    const PhotoControlMeteringAreas &areas = pc->photo_camera->af_areas;
    int count = areas.count;
    if (count < 0)
        count = 0;

    std::vector<libcamera::Rectangle> windows;

    for (int i = 0; i < count; i++) {
        const PhotoControlMeteringRect &r = areas.rects[i];

        int x0 = pc->zoomCrop.x + (int) (r.left * pc->zoomCrop.width);
        int y0 = pc->zoomCrop.y + (int) (r.top * pc->zoomCrop.height);
        int x1 = pc->zoomCrop.x + (int) (r.right * pc->zoomCrop.width);
        int y1 = pc->zoomCrop.y + (int) (r.bottom * pc->zoomCrop.height);

        if (x1 < x0)
            std::swap(x0, x1);
        if (y1 < y0)
            std::swap(y0, y1);

        x0 = std::max(x0, (int) pc->zoomArea.x);
        y0 = std::max(y0, (int) pc->zoomArea.y);
        x1 = std::min(x1, (int) (pc->zoomArea.x + pc->zoomArea.width));
        y1 = std::min(y1, (int) (pc->zoomArea.y + pc->zoomArea.height));

        if (x1 > x0 && y1 > y0)
            windows.emplace_back(x0, y0, x1 - x0, y1 - y0);
    }

    pc->afWindows = std::move(windows);
}

static int32_t afModeFor(PluginCamera *pc)
{
    if (pc->focusMode != PHOTO_AUTO_FOCUS)
        return controls::AfModeManual;

    return pc->disableContinuousAf ? controls::AfModeAuto
                                   : controls::AfModeContinuous;
}

static bool canQueueAfAction(PluginCamera *pc)
{
    if (!pc->cameraStarted)
        return false;

    for (auto *ps : pc->streams)
        if (ps->running && !ps->isJpeg)
            return true;

    return false;
}

static bool processAfResult(PluginCamera *pc, PhotoCamera *camera,
                            bool isTrigger, int afState)
{
    PhotoControlLockState *state = &camera->lock_states[PHOTO_CONTROL_LOCK_ID_AF];

    if (isTrigger) {
        if (*state == PHOTO_CONTROL_STATE_FORCE_LOCKING) {
            *state = PHOTO_CONTROL_STATE_LOCKED;
        } else if (*state == PHOTO_CONTROL_STATE_PENDING) {
            switch (afState) {
            case controls::AfStateScanning:
                *state = PHOTO_CONTROL_STATE_SEARCHING;
                break;
            case controls::AfStateFocused:
            case controls::AfStateFailed:
                *state = PHOTO_CONTROL_STATE_LOCKED;
                break;
            default:
                *state = PHOTO_CONTROL_STATE_UNLOCKED;
                pc->disableContinuousAf = false;
                break;
            }
        } else {
            return false;
        }
    } else if (*state == PHOTO_CONTROL_STATE_SEARCHING &&
               (afState == controls::AfStateFocused ||
                afState == controls::AfStateFailed)) {
        *state = PHOTO_CONTROL_STATE_LOCKED;
    } else {
        return false;
    }

    return true;
}

void cameraQueryFocusMode(PhotoCamera *camera)
{
    PluginCamera *pc = static_cast<PluginCamera *>(camera->backend);

    std::lock_guard<std::mutex> lock(pc->mutex);

    memset(camera->focus_mode_info, 0, sizeof(camera->focus_mode_info));

    if (pc->afSupported)
        camera->focus_mode_info[0].data |= 1u << PHOTO_AUTO_FOCUS;
}

static void (**cameraControlQueries(void))(PhotoCamera *)
{
    static void (*table[PHOTO_CONTROL_ID_NUM])(PhotoCamera *) = { };
    table[PHOTO_CONTROL_ZOOM] = cameraQueryZoom;
    table[PHOTO_CONTROL_FOCUS_MODE] = cameraQueryFocusMode;
    return table;
}

void cameraUpdateParams(PhotoCamera *camera)
{
    PluginCamera *pc = static_cast<PluginCamera *>(camera->backend);

    bool zoomDirty = photo_check_bit(camera->dirty, PHOTO_CONTROL_ZOOM);
    bool focusDirty = photo_check_bit(camera->dirty, PHOTO_CONTROL_FOCUS_MODE);
    bool areasDirty = photo_check_bit(camera->dirty, PHOTO_CONTROL_AF_AREAS);

    if (!zoomDirty && !focusDirty && !areasDirty)
        return;

    {
        std::lock_guard<std::mutex> lock(pc->mutex);

        if (zoomDirty) {
            configureZoom(pc);
            if (pc->zoomConfigured) {
                pc->zoom = camera->zoom;
                pc->zoomCrop = zoomToCrop(pc->zoomArea, pc->zoom);
            }
        }

        if (focusDirty) {
            pc->focusMode = camera->focus_mode;
            pc->disableContinuousAf = false;
        }

        if ((areasDirty || zoomDirty) && pc->zoomConfigured)
            updateAfWindows(pc);
    }

    if (focusDirty) {
        photo_backend_begin_state_change(pc);

        PhotoControlLockState state = (pc->afSupported &&
                                       camera->focus_mode == PHOTO_AUTO_FOCUS)
                ? PHOTO_CONTROL_STATE_UNLOCKED
                : PHOTO_CONTROL_STATE_DISABLED;

        bool changed = camera->lock_states[PHOTO_CONTROL_LOCK_ID_AF] != state;
        camera->lock_states[PHOTO_CONTROL_LOCK_ID_AF] = state;
        photo_backend_end_state_change(pc, changed);
    }
}

void cameraTrigger(PhotoCamera *camera, PhotoControlLockMask locks)
{
    if (!(locks & PHOTO_CONTROL_LOCK_BIT_AF))
        return;

    PluginCamera *pc = static_cast<PluginCamera *>(camera->backend);

    bool canQueue;
    {
        std::lock_guard<std::mutex> lock(pc->mutex);
        canQueue = canQueueAfAction(pc);
    }

    if (!canQueue)
        return;

    photo_backend_begin_state_change(pc);

    bool pending;
    {
        std::lock_guard<std::mutex> lock(pc->mutex);

        if (camera->lock_states[PHOTO_CONTROL_LOCK_ID_AF] != PHOTO_CONTROL_STATE_DISABLED) {
            pc->afPending = true;
            pc->afTrigger = controls::AfTriggerStart;
            pc->disableContinuousAf = true;
            camera->lock_states[PHOTO_CONTROL_LOCK_ID_AF] = PHOTO_CONTROL_STATE_PENDING;
            fprintf(stderr, "libcamera-plugin: trigger: PENDING\n");
        }

        pending = camera->lock_states[PHOTO_CONTROL_LOCK_ID_AF] == PHOTO_CONTROL_STATE_PENDING;
    }

    photo_backend_end_state_change(pc, pending);
}

void cameraForceLock(PhotoCamera *camera, PhotoControlLockMask locks)
{
    if (!(locks & PHOTO_CONTROL_LOCK_BIT_AF))
        return;

    PluginCamera *pc = static_cast<PluginCamera *>(camera->backend);

    bool canQueue;
    {
        std::lock_guard<std::mutex> lock(pc->mutex);
        canQueue = canQueueAfAction(pc);
    }

    if (!canQueue)
        return;

    photo_backend_begin_state_change(pc);

    bool forceLocking;
    {
        std::lock_guard<std::mutex> lock(pc->mutex);

        PhotoControlLockState state = camera->lock_states[PHOTO_CONTROL_LOCK_ID_AF];

        if (state != PHOTO_CONTROL_STATE_LOCKED &&
            state != PHOTO_CONTROL_STATE_DISABLED) {
            pc->afPending = true;
            pc->afTrigger = controls::AfTriggerCancel;
            pc->disableContinuousAf = true;
            camera->lock_states[PHOTO_CONTROL_LOCK_ID_AF] = PHOTO_CONTROL_STATE_FORCE_LOCKING;
            fprintf(stderr, "libcamera-plugin: force_lock: FORCE_LOCKING\n");
        }

        forceLocking = camera->lock_states[PHOTO_CONTROL_LOCK_ID_AF] == PHOTO_CONTROL_STATE_FORCE_LOCKING;
    }

    photo_backend_end_state_change(pc, forceLocking);
}

void cameraUnlock(PhotoCamera *camera, PhotoControlLockMask locks)
{
    if (!(locks & PHOTO_CONTROL_LOCK_BIT_AF))
        return;

    PluginCamera *pc = static_cast<PluginCamera *>(camera->backend);

    bool canQueue;
    {
        std::lock_guard<std::mutex> lock(pc->mutex);
        canQueue = canQueueAfAction(pc);
    }

    if (!canQueue)
        return;

    photo_backend_begin_state_change(pc);

    bool unlocked;
    {
        std::lock_guard<std::mutex> lock(pc->mutex);

        PhotoControlLockState state = camera->lock_states[PHOTO_CONTROL_LOCK_ID_AF];

        if (state != PHOTO_CONTROL_STATE_UNLOCKED &&
            state != PHOTO_CONTROL_STATE_DISABLED) {
            pc->afPending = true;
            pc->afTrigger = controls::AfTriggerCancel;
            pc->disableContinuousAf = false;
            camera->lock_states[PHOTO_CONTROL_LOCK_ID_AF] = PHOTO_CONTROL_STATE_UNLOCKED;
            fprintf(stderr, "libcamera-plugin: unlock: UNLOCKED\n");
        }

        unlocked = camera->lock_states[PHOTO_CONTROL_LOCK_ID_AF] == PHOTO_CONTROL_STATE_UNLOCKED;
    }

    photo_backend_end_state_change(pc, unlocked);
}

void onBufferCompleted(Request *request, FrameBuffer *frame)
{
    PluginBuffer *pb = reinterpret_cast<PluginBuffer *>(frame->cookie());
    PluginStream *ps = pb->stream;
    PluginCamera *pc = ps->camera;

    bool encode = false;
    PixelFormat source;

    {
        std::lock_guard<std::mutex> lock(pc->mutex);
        if (frame->metadata().status == FrameMetadata::FrameCancelled) {
            fprintf(stderr, "libcamera-plugin: bufferCompleted: frame cancelled, request %lu\n",
                    (unsigned long) request->cookie());
            pb->state = BufferStateFree;
            return;
        }
        encode = ps->isJpeg && ps->jpegSource != formats::MJPEG;
        source = ps->jpegSource;
    }

    bool ok = true;
    if (encode)
        ok = encodeJpeg(pb, source);

    bool needInit = false;
    bool running = false;
    bool isJpeg = false;
    PhotoBufferPlaneInfo plane;

    {
        std::lock_guard<std::mutex> lock(pc->mutex);
        if (!ok) {
            fprintf(stderr, "libcamera-plugin: bufferCompleted: JPEG encode failed, source %s\n",
                    source.toString().c_str());
            pb->state = BufferStateFree;
            return;
        }

        pb->state = BufferStateCompleted;

        if (!pb->photo_buffer) {
            needInit = true;
            if (pb->jpeg) {
                plane = { .stride = pb->jpegSize, .max_length = pb->jpegSize };
            } else {
                plane = pb->planeInfo[0];
            }
        }

        running = ps->running;
        isJpeg = ps->isJpeg;
    }

    if (needInit)
        photo_backend_init_buffer(ps, pb, 1, &plane, &bufferImpl);

    photo_backend_bind_buffer(pb);

    {
        std::lock_guard<std::mutex> lock(pc->mutex);

        if (running || isJpeg)
            ps->completed.push_back(pb);
        else
            pb->state = BufferStateFree;
    }

    if (running)
        photo_backend_frame_available(ps);
}

void onRequestCompleted(Request *request)
{
    PluginBuffer *still = nullptr;
    PluginCamera *pc = nullptr;

    for (const auto &entry : request->buffers()) {
        PluginBuffer *pb = reinterpret_cast<PluginBuffer *>(entry.second->cookie());
        if (pb->stream->isJpeg)
            still = pb;
        if (!pc)
            pc = pb->stream->camera;
    }

    if (!pc) {
        delete request;
        return;
    }

    int afState = 0;
    bool isTrigger = false;
    bool notifyCapture = false;
    bool captureSuccess = false;
    unsigned long captureCookie = 0;
    int inflight = 0;
    size_t numBuffers = 0;

    {
        std::lock_guard<std::mutex> lock(pc->mutex);

        pc->inflightRequests--;
        inflight = pc->inflightRequests;
        numBuffers = request->buffers().size();
        captureCookie = pc->captureCookie;

        afState = pc->lastAfState;
        if (auto state = request->metadata().get(controls::AfState))
            afState = *state;
        pc->lastAfState = afState;

        isTrigger = request == pc->triggerRequest;
        if (isTrigger)
            pc->triggerRequest = nullptr;

        if (still && request->cookie() == pc->captureCookie) {
            notifyCapture = true;
            captureSuccess = request->status() != Request::RequestCancelled &&
                            (still->jpeg != nullptr ||
                             still->stream->jpegSource == formats::MJPEG);
        }
    }

    photo_backend_begin_state_change(pc);

    bool afChanged;
    int afLockState;
    {
        std::lock_guard<std::mutex> lock(pc->mutex);
        afChanged = processAfResult(pc, pc->photo_camera, isTrigger, afState);
        afLockState = pc->photo_camera->lock_states[PHOTO_CONTROL_LOCK_ID_AF];
    }

    photo_backend_end_state_change(pc, afChanged);

    if (afChanged)
        fprintf(stderr, "libcamera-plugin: requestCompleted: AF %d -> %d, trigger %d\n",
                (int) afState, (int) afLockState, (int) isTrigger);

    fprintf(stderr,
            "libcamera-plugin: requestCompleted: cookie %lu, status %d, %zu buffer(s), "
            "captureCookie %lu, inflight %d\n",
            (unsigned long) request->cookie(), (int) request->status(),
            numBuffers, (unsigned long) captureCookie, inflight);

    if (notifyCapture) {
        fprintf(stderr,
                "libcamera-plugin: requestCompleted: capture success %d, cookie %lu, "
                "captureCookie %lu\n",
                (int) captureSuccess, (unsigned long) request->cookie(),
                (unsigned long) captureCookie);

        photo_backend_notify_capture(pc, captureSuccess);
    }

    queueFreeBuffers(pc);

    delete request;
}

void onDisconnected(PluginCamera *pc)
{
    {
        std::lock_guard<std::mutex> lock(pc->mutex);
        pc->removed = true;
    }

    photo_backend_notify_disconnected(pc);
}

bool cameraInit(PhotoCamera *camera)
{
    PluginCamera *pc = static_cast<PluginCamera *>(camera->backend);

    const ControlList &props = pc->camera->properties();

    if (auto location = props.get(properties::Location))
        switch (*location) {
        case 0:
            camera->info->facing = PHOTO_CAMERA_FACING_FRONT;
            break;
        case 1:
            camera->info->facing = PHOTO_CAMERA_FACING_BACK;
            break;
        default:
            camera->info->facing = PHOTO_CAMERA_FACING_UNKNOWN;
            break;
        }

    if (auto rotation = props.get(properties::Rotation))
        camera->info->orientation = (360 - *rotation) % 360;

    if (auto areas = props.get(properties::PixelArrayActiveAreas)) {
        if (!areas->empty()) {
            camera->info->active_array_width = areas->front().width;
            camera->info->active_array_height = areas->front().height;
        }
    }

    pc->camera->bufferCompleted.connect(onBufferCompleted);
    pc->camera->requestCompleted.connect(onRequestCompleted);
    pc->camera->disconnected.connect(pc, [pc](void) { onDisconnected(pc); });

    return true;
}

const PhotoCameraImpl cameraImpl = {
    .version = PHOTO_CAMERA_LATEST_VERSION,
    .init = cameraInit,
    .destroy = cameraDestroy,
    .open = cameraOpen,
    .close = cameraClose,
    .update_params = cameraUpdateParams,
    .trigger = cameraTrigger,
    .force_lock = cameraForceLock,
    .unlock = cameraUnlock,
    .create_stream = streamCreate,
    .request_streams = cameraRequestStreams,
    .release_streams = cameraReleaseStreams,
    .num_controls = PHOTO_CONTROL_ID_NUM,
    .query_control = cameraControlQueries()
};

void onCameraAdded(std::shared_ptr<libcamera::Camera> camera)
{
    PluginCamera *pc = new PluginCamera;
    pc->camera = std::move(camera);

    photo_backend_register_camera(pc, pc->camera->id().c_str(),
                                  &cameraImpl);
}

extern "C" void photo_plugin_init()
{
    static bool started;
    if (started)
        return;

    static CameraManager manager;

    manager.cameraAdded.connect(onCameraAdded);
    manager.start();
    started = true;
}

}
