#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace edge {

struct CameraFormatInfo {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t pixelformat = 0;
    uint32_t num_planes = 0;
    uint32_t stride_y = 0;
    uint32_t stride_uv = 0;
    uint32_t sizeimage_y = 0;
    uint32_t sizeimage_uv = 0;
};

struct CameraFrameView {
    uint64_t seq = 0;
    int64_t mono_ns = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    const uint8_t* y_plane = nullptr;
    uint32_t stride_y = 0;
    const uint8_t* uv_plane = nullptr;
    uint32_t stride_uv = 0;
};

// RK3568 V4L2 Multi-Planar MMAP 采流封装（RAII：析构自动 STREAMOFF + munmap + close）
class V4L2Camera {
public:
    V4L2Camera() = default;
    ~V4L2Camera();

    V4L2Camera(const V4L2Camera&) = delete;
    V4L2Camera& operator=(const V4L2Camera&) = delete;

    bool open_and_start(const std::string& dev_path,
                        uint32_t req_width = 640,
                        uint32_t req_height = 480,
                        uint32_t req_buf_count = 4);
    void stop_and_close();

    // 使用 poll + VIDIOC_DQBUF 抓取一帧，调用 cb 后立刻 VIDIOC_QBUF 归还驱动！
    // 返回：1 抓到有效帧；0 超时无帧；-1 严重错误
    int grab_frame(int timeout_ms, const std::function<void(const CameraFrameView&)>& cb);

    const CameraFormatInfo& format() const { return fmt_; }
    uint64_t captured_frames() const { return frame_seq_; }
    bool is_streaming() const { return streaming_; }

private:
    struct MappedBuffer {
        void* ptr[2] = {nullptr, nullptr};
        size_t len[2] = {0, 0};
    };

    int fd_ = -1;
    bool streaming_ = false;
    uint64_t frame_seq_ = 0;
    CameraFormatInfo fmt_{};
    std::vector<MappedBuffer> buffers_;
};

// 将紧凑 NV12（无行尾 padding，长 = w*h*3/2）编码保存为标准彩色 JPEG（libjpeg-turbo）
bool save_compact_nv12_to_jpeg(const uint8_t* nv12_data,
                               uint32_t width, uint32_t height,
                               const std::string& out_jpg_path,
                               int quality = 85);

// S07 真机采流验收入口：连采 target_frames 帧统计实测 FPS / 帧间隔，并将稳态清晰帧存为 JPEG
int run_s07_camera_capture(const std::string& dev_path,
                           uint32_t width, uint32_t height,
                           uint32_t target_frames,
                           const std::string& out_jpg_path);

}  // namespace edge
