#include "v4l2_camera.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#ifdef HAVE_LIBJPEG
#include <jpeglib.h>
#endif

#include "v4l2_ring_buffer.hpp"

namespace edge {

namespace {

int64_t now_mono_ns() {
    struct timespec ts {};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

int xioctl(int fd, unsigned long req, void* arg) {
    int r = 0;
    do {
        r = ::ioctl(fd, req, arg);
    } while (r == -1 && errno == EINTR);
    return r;
}

inline uint8_t clamp_u8(int v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return static_cast<uint8_t>(v);
}

}  // namespace

V4L2Camera::~V4L2Camera() { stop_and_close(); }

bool V4L2Camera::open_and_start(const std::string& dev_path,
                                uint32_t req_width,
                                uint32_t req_height,
                                uint32_t req_buf_count) {
    stop_and_close();

    fd_ = ::open(dev_path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd_ < 0) {
        std::fprintf(stderr, "[v4l2] open %s failed: %s\n", dev_path.c_str(), std::strerror(errno));
        return false;
    }

    // 1. 查询驱动能力（必须支持 Multi-Planar 与 Streaming）
    struct v4l2_capability cap {};
    if (xioctl(fd_, VIDIOC_QUERYCAP, &cap) != 0) {
        std::fprintf(stderr, "[v4l2] VIDIOC_QUERYCAP failed: %s\n", std::strerror(errno));
        stop_and_close();
        return false;
    }
    const uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
    if (!(caps & V4L2_CAP_VIDEO_CAPTURE_MPLANE) || !(caps & V4L2_CAP_STREAMING)) {
        std::fprintf(stderr, "[v4l2] device does not support CAPTURE_MPLANE + STREAMING (caps=0x%X)\n", caps);
        stop_and_close();
        return false;
    }

    // 2. 设置 Multi-Planar NV12 格式并读回驱动真实协商结果（含 bytesperline 硬件步幅！）
    struct v4l2_format fmt {};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    fmt.fmt.pix_mp.width = req_width;
    fmt.fmt.pix_mp.height = req_height;
    fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    fmt.fmt.pix_mp.num_planes = 1;

    if (xioctl(fd_, VIDIOC_S_FMT, &fmt) != 0) {
        std::fprintf(stderr, "[v4l2] VIDIOC_S_FMT NV12 %ux%u failed: %s\n",
                     req_width, req_height, std::strerror(errno));
        stop_and_close();
        return false;
    }

    fmt_.width = fmt.fmt.pix_mp.width;
    fmt_.height = fmt.fmt.pix_mp.height;
    fmt_.pixelformat = fmt.fmt.pix_mp.pixelformat;
    fmt_.num_planes = fmt.fmt.pix_mp.num_planes;
    if (fmt_.num_planes < 1 || fmt_.num_planes > 2) {
        std::fprintf(stderr, "[v4l2] unsupported num_planes=%u\n", fmt_.num_planes);
        stop_and_close();
        return false;
    }
    fmt_.stride_y = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
    fmt_.sizeimage_y = fmt.fmt.pix_mp.plane_fmt[0].sizeimage;
    if (fmt_.num_planes == 2) {
        fmt_.stride_uv = fmt.fmt.pix_mp.plane_fmt[1].bytesperline;
        fmt_.sizeimage_uv = fmt.fmt.pix_mp.plane_fmt[1].sizeimage;
    } else {
        fmt_.stride_uv = fmt_.stride_y;
        fmt_.sizeimage_uv = 0;
    }

    // 3. 申请内核 MMAP 环形缓冲区（建议 >= 4 块）
    struct v4l2_requestbuffers req {};
    req.count = req_buf_count;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(fd_, VIDIOC_REQBUFS, &req) != 0 || req.count < 2) {
        std::fprintf(stderr, "[v4l2] VIDIOC_REQBUFS failed (count=%u): %s\n",
                     req.count, std::strerror(errno));
        stop_and_close();
        return false;
    }

    buffers_.assign(req.count, MappedBuffer{});

    // 4. QUERYBUF + mmap 映射每个平面到用户态，再 QBUF 全部入队
    for (uint32_t i = 0; i < req.count; ++i) {
        struct v4l2_buffer buf {};
        struct v4l2_plane planes[2] {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        buf.length = fmt_.num_planes;
        buf.m.planes = planes;

        if (xioctl(fd_, VIDIOC_QUERYBUF, &buf) != 0) {
            std::fprintf(stderr, "[v4l2] VIDIOC_QUERYBUF[%u] failed: %s\n", i, std::strerror(errno));
            stop_and_close();
            return false;
        }

        for (uint32_t p = 0; p < fmt_.num_planes; ++p) {
            void* addr = ::mmap(nullptr, planes[p].length, PROT_READ | PROT_WRITE, MAP_SHARED,
                                fd_, static_cast<off_t>(planes[p].m.mem_offset));
            if (addr == MAP_FAILED) {
                std::fprintf(stderr, "[v4l2] mmap[%u][%u] failed: %s\n", i, p, std::strerror(errno));
                stop_and_close();
                return false;
            }
            buffers_[i].ptr[p] = addr;
            buffers_[i].len[p] = planes[p].length;
        }

        if (xioctl(fd_, VIDIOC_QBUF, &buf) != 0) {
            std::fprintf(stderr, "[v4l2] initial VIDIOC_QBUF[%u] failed: %s\n", i, std::strerror(errno));
            stop_and_close();
            return false;
        }
    }

    // 5. 开启视频流
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (xioctl(fd_, VIDIOC_STREAMON, &type) != 0) {
        std::fprintf(stderr, "[v4l2] VIDIOC_STREAMON failed: %s\n", std::strerror(errno));
        stop_and_close();
        return false;
    }

    streaming_ = true;
    frame_seq_ = 0;
    return true;
}

void V4L2Camera::stop_and_close() {
    if (fd_ >= 0 && streaming_) {
        enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        (void)xioctl(fd_, VIDIOC_STREAMOFF, &type);
        streaming_ = false;
    }
    for (auto& b : buffers_) {
        for (uint32_t p = 0; p < 2; ++p) {
            if (b.ptr[p] != nullptr && b.len[p] > 0) {
                ::munmap(b.ptr[p], b.len[p]);
                b.ptr[p] = nullptr;
                b.len[p] = 0;
            }
        }
    }
    buffers_.clear();
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

int V4L2Camera::grab_frame(int timeout_ms, const std::function<void(const CameraFrameView&)>& cb) {
    if (fd_ < 0 || !streaming_) return -1;

    struct pollfd pfd {};
    pfd.fd = fd_;
    pfd.events = POLLIN;
    int pret = ::poll(&pfd, 1, timeout_ms);
    if (pret < 0) {
        if (errno == EINTR) return 0;
        return -1;
    }
    if (pret == 0) return 0;
    if (!(pfd.revents & POLLIN)) return -1;

    struct v4l2_buffer buf {};
    struct v4l2_plane planes[2] {};
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.length = fmt_.num_planes;
    buf.m.planes = planes;

    if (xioctl(fd_, VIDIOC_DQBUF, &buf) != 0) {
        if (errno == EAGAIN) return 0;
        std::fprintf(stderr, "[v4l2] VIDIOC_DQBUF failed: %s\n", std::strerror(errno));
        return -1;
    }

    const int64_t ts_ns = now_mono_ns();
    ++frame_seq_;

    if (buf.index < buffers_.size() && cb) {
        const auto& mb = buffers_[buf.index];
        const uint8_t* y_ptr = static_cast<const uint8_t*>(mb.ptr[0]);
        const uint8_t* uv_ptr = (fmt_.num_planes == 2)
                                    ? static_cast<const uint8_t*>(mb.ptr[1])
                                    : (y_ptr + static_cast<size_t>(fmt_.stride_y) * fmt_.height);

        CameraFrameView view;
        view.seq = frame_seq_;
        view.mono_ns = ts_ns;
        view.width = fmt_.width;
        view.height = fmt_.height;
        view.y_plane = y_ptr;
        view.stride_y = fmt_.stride_y;
        view.uv_plane = uv_ptr;
        view.stride_uv = fmt_.stride_uv;
        cb(view);
    }

    // 关键铁律：回调快速按步幅拷走后，立刻 QBUF 归还内核驱动防丢帧！
    if (xioctl(fd_, VIDIOC_QBUF, &buf) != 0) {
        std::fprintf(stderr, "[v4l2] VIDIOC_QBUF[%u] failed: %s\n", buf.index, std::strerror(errno));
        return -1;
    }
    return 1;
}

bool save_compact_nv12_to_jpeg(const uint8_t* nv12_data,
                               uint32_t width, uint32_t height,
                               const std::string& out_jpg_path,
                               int quality) {
#ifndef HAVE_LIBJPEG
    (void)nv12_data; (void)width; (void)height; (void)out_jpg_path; (void)quality;
    std::fprintf(stderr, "[jpeg] compiled without HAVE_LIBJPEG\n");
    return false;
#else
    if (!nv12_data || width == 0 || height == 0) return false;
    FILE* fp = std::fopen(out_jpg_path.c_str(), "wb");
    if (!fp) {
        std::fprintf(stderr, "[jpeg] fopen %s failed: %s\n", out_jpg_path.c_str(), std::strerror(errno));
        return false;
    }

    struct jpeg_compress_struct cinfo {};
    struct jpeg_error_mgr jerr {};
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);
    jpeg_stdio_dest(&cinfo, fp);

    cinfo.image_width = width;
    cinfo.image_height = height;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;

    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, quality, TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    const uint8_t* y_plane = nv12_data;
    const uint8_t* uv_plane = nv12_data + static_cast<size_t>(width) * height;
    std::vector<uint8_t> rgb_row(static_cast<size_t>(width) * 3);

    // BT.601 Full-Range NV12 -> RGB24（匹配 RKISP 实测 quantization: full-range）
    for (uint32_t row = 0; row < height; ++row) {
        const uint8_t* y_line = y_plane + static_cast<size_t>(row) * width;
        const uint8_t* uv_line = uv_plane + static_cast<size_t>(row / 2) * width;
        for (uint32_t col = 0; col < width; ++col) {
            const int y = static_cast<int>(y_line[col]);
            const int u = static_cast<int>(uv_line[(col & ~1U)]) - 128;
            const int v = static_cast<int>(uv_line[(col & ~1U) + 1]) - 128;
            const int r = y + ((359 * v) >> 8);
            const int g = y - ((88 * u + 183 * v) >> 8);
            const int b = y + ((454 * u) >> 8);
            rgb_row[col * 3 + 0] = clamp_u8(r);
            rgb_row[col * 3 + 1] = clamp_u8(g);
            rgb_row[col * 3 + 2] = clamp_u8(b);
        }
        JSAMPROW row_ptr[1] = {rgb_row.data()};
        jpeg_write_scanlines(&cinfo, row_ptr, 1);
    }

    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    std::fclose(fp);
    return true;
#endif
}

int run_s07_camera_capture(const std::string& dev_path,
                           uint32_t width, uint32_t height,
                           uint32_t target_frames,
                           const std::string& out_jpg_path) {
    V4L2Camera cam;
    if (!cam.open_and_start(dev_path, width, height, /*req_buf_count=*/4)) {
        return 1;
    }

    const auto& fmt = cam.format();
    std::printf("=== S07 V4L2 Multi-Planar MMAP Capture (%s) ===\n", dev_path.c_str());
    std::printf("negotiated : %ux%u NV12, num_planes=%u, stride_y=%u, sizeimage=%u\n",
                fmt.width, fmt.height, fmt.num_planes, fmt.stride_y, fmt.sizeimage_y);
    std::fflush(stdout);

    // 接入预分配帧池验证步幅拷贝零动态分配（保留最后几帧供 JPEG 导出）
    const size_t compact_bytes = static_cast<size_t>(fmt.width) * fmt.height * 3 / 2;
    PreEventFramePool pool(/*capacity=*/4, compact_bytes);

    int64_t first_ns = 0;
    int64_t prev_ns = 0;
    int64_t last_ns = 0;
    double min_dt_ms = 1e9;
    double max_dt_ms = 0.0;
    uint32_t got = 0;

    while (got < target_frames) {
        int rc = cam.grab_frame(2000, [&](const CameraFrameView& f) {
            if (got == 0) {
                first_ns = f.mono_ns;
            } else {
                const double dt_ms = static_cast<double>(f.mono_ns - prev_ns) / 1e6;
                if (dt_ms < min_dt_ms) min_dt_ms = dt_ms;
                if (dt_ms > max_dt_ms) max_dt_ms = dt_ms;
            }
            prev_ns = f.mono_ns;
            last_ns = f.mono_ns;
            ++got;

            // 每 6 帧（约 5fps）以及最后一帧拷入预分配帧池，同时验证 stride 去 padding
            if ((got % 6 == 0) || (got == target_frames)) {
                pool.push_frame(f.seq, f.mono_ns, f.width, f.height,
                                f.y_plane, f.stride_y, f.uv_plane, f.stride_uv);
            }
            if ((got % 60) == 0) {
                std::printf("  [cam] captured %u / %u frames (latest_mono=%.3fs)\n",
                            got, target_frames, static_cast<double>(f.mono_ns - first_ns) / 1e9);
                std::fflush(stdout);
            }
        });
        if (rc < 0) {
            std::fprintf(stderr, "[s07] grab_frame error at frame %u\n", got);
            return 1;
        }
        if (rc == 0) {
            std::fprintf(stderr, "[s07] grab_frame timeout at frame %u\n", got);
            return 1;
        }
    }

    cam.stop_and_close();

    const double total_s = (got > 1) ? static_cast<double>(last_ns - first_ns) / 1e9 : 0.0;
    const double fps = (total_s > 0.0) ? static_cast<double>(got - 1) / total_s : 0.0;

    auto snap = pool.snapshot_window(0, last_ns + 1);
    if (snap.empty()) {
        std::fprintf(stderr, "[s07] snapshot pool empty!\n");
        return 1;
    }
    const auto& last_frame = snap.back();

    // 统计紧凑 NV12 Y 亮度分布确认非黑屏/非全零
    const size_t y_len = static_cast<size_t>(last_frame.width) * last_frame.height;
    uint8_t y_min = 255, y_max = 0;
    uint64_t y_sum = 0;
    for (size_t i = 0; i < y_len; ++i) {
        uint8_t v = last_frame.nv12_data[i];
        if (v < y_min) y_min = v;
        if (v > y_max) y_max = v;
        y_sum += v;
    }
    const double y_mean = static_cast<double>(y_sum) / static_cast<double>(y_len);

    const bool jpg_ok = save_compact_nv12_to_jpeg(
        last_frame.nv12_data.data(), last_frame.width, last_frame.height, out_jpg_path, 85);

    std::printf("\n=== S07 OV8858 V4L2 Capture Summary ===\n");
    std::printf("captured_frames : %u\n", got);
    std::printf("elapsed_sec     : %.3f s\n", total_s);
    std::printf("measured_fps    : %.2f fps\n", fps);
    std::printf("frame_dt_ms     : min=%.2f ms, max=%.2f ms\n", min_dt_ms, max_dt_ms);
    std::printf("luminance_Y     : min=%u, max=%u, mean=%.1f\n", y_min, y_max, y_mean);
    std::printf("jpeg_saved      : %s (%s)\n", out_jpg_path.c_str(), jpg_ok ? "OK" : "FAILED");
    return jpg_ok ? 0 : 2;
}

}  // namespace edge
