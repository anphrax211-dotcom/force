#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <opencv2/core.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>

// Capture region in pixels, relative to the top-left corner of the primary
// monitor. All fields must be >= 0. A region that extends past the edge of the
// monitor is clipped to it.
struct CaptureRegion {
    int top = 0;
    int left = 0;
    int width = 0;
    int height = 0;
};

// Captures a region of the primary monitor with DXGI Desktop Duplication.
//
// Not thread-safe: call every method from the same thread.
class ScreenCapture {
public:
    // Throws std::invalid_argument if a region field is negative,
    // std::out_of_range if the region lies entirely outside the monitor, and
    // std::runtime_error if Desktop Duplication cannot be initialized.
    // timeout_ms is how long grab() waits for a new desktop frame.
    explicit ScreenCapture(const CaptureRegion& region, unsigned timeout_ms = 100);
    ~ScreenCapture();

    ScreenCapture(const ScreenCapture&) = delete;
    ScreenCapture& operator=(const ScreenCapture&) = delete;
    ScreenCapture(ScreenCapture&&) = delete;
    ScreenCapture& operator=(ScreenCapture&&) = delete;

    // Waits for the next desktop frame and copies the capture region into
    // `out` as an 8-bit, 3-channel BGR image. Returns false, leaving `out`
    // untouched, if no new frame arrived within the timeout (the desktop did
    // not change) or on error. Errors are logged; lost access and removed
    // devices are recovered from automatically on later calls.
    bool grab(cv::Mat& out);

    // Same validation as the constructor. On failure, throws and keeps the
    // current region.
    void set_region(const CaptureRegion& region);

    // Releases the duplication interface, staging texture and device. Safe to
    // call more than once; grab() returns false afterwards.
    void close();

    // Duration of the last successful grab(), in milliseconds. It includes
    // the wait for the desktop to produce a new frame.
    double get_last_capture_ms() const { return last_capture_ms_; }
    // Mean duration of the last (up to) 60 successful grabs, in milliseconds.
    double get_avg_latency_ms() const;
    // frame_count / elapsed_seconds; 0 if elapsed_seconds <= 0.
    double get_fps(double elapsed_seconds) const;
    // Number of successful grabs.
    std::uint64_t get_frame_count() const { return frame_count_; }

    const CaptureRegion& get_region() const { return region_; }
    int get_desktop_width() const { return desktop_width_; }
    int get_desktop_height() const { return desktop_height_; }
    bool is_open() const { return !closed_; }

private:
    template <typename T>
    using ComPtr = Microsoft::WRL::ComPtr<T>;

    static void validate(const CaptureRegion& region);
    // Clips `region` to a desktop of the given size. Returns false if nothing
    // of the region is left.
    static bool clip_to_desktop(const CaptureRegion& region, int desktop_width,
                                int desktop_height, D3D11_BOX& box);

    bool initialize();
    void release_resources();
    void handle_failure(const char* what, HRESULT hr);
    bool ensure_staging_texture(UINT width, UINT height, DXGI_FORMAT format);
    void record_latency(double ms);

    CaptureRegion region_;
    UINT timeout_ms_;

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGIOutputDuplication> duplication_;
    ComPtr<ID3D11Texture2D> staging_;

    int desktop_width_ = 0;
    int desktop_height_ = 0;

    bool closed_ = false;
    bool init_failure_logged_ = false;
    bool clip_warning_logged_ = false;
    std::chrono::steady_clock::time_point next_init_attempt_{};

    static constexpr std::size_t kLatencyHistory = 60;
    std::array<double, kLatencyHistory> latency_history_{};
    std::size_t latency_pos_ = 0;
    std::size_t latency_count_ = 0;
    double last_capture_ms_ = 0.0;
    std::uint64_t frame_count_ = 0;
};
