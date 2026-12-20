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
#include <vector>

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

    // Waits up to the timeout for the next desktop frame and, if the capture
    // region changed, copies it into `out` as an 8-bit, 3-channel BGR image.
    //
    // Returns false, leaving `out` untouched, when there is nothing new to
    // deliver: no frame arrived within the timeout (the desktop did not
    // change), only the mouse pointer moved, every change was outside the
    // capture region, or the FPS cap (set_max_fps) is holding the frame back.
    // The first frame after construction, a recovery or set_region() is
    // delivered even if nothing changed.
    //
    // Also returns false on error. Errors are logged; lost access and removed
    // devices are recovered from automatically on later calls. While waiting
    // to retry after a failure, grab() blocks for up to the timeout rather
    // than returning at once, so calling it in a loop does not spin.
    bool grab(cv::Mat& out);

    // Same validation as the constructor. On failure, throws and keeps the
    // current region.
    void set_region(const CaptureRegion& region);

    // Caps how many frames a second grab() delivers; 0 (the default) means no
    // cap. grab() still acquires every desktop frame and copies changed ones
    // on the GPU, which is cheap, but maps and converts at most `fps` of them a
    // second, so each frame it returns is the newest one. A change held back
    // by the cap is delivered by a later call even if the screen has gone
    // static by then. Throws std::invalid_argument if fps is negative or not
    // finite.
    void set_max_fps(double fps);

    // Releases the duplication interface, staging texture and device. Safe to
    // call more than once; grab() returns false afterwards.
    void close();

    // Timing of the last successful grab(), in milliseconds:
    // - wait: time spent in AcquireNextFrame waiting for the desktop to
    //   produce a frame.
    // - copy: time from the frame arriving to `out` being filled: checking
    //   the changed rectangles, the GPU copy, Map and the BGRA -> BGR
    //   conversion.
    // Neither includes reinitializing after a failure. With an FPS cap, a
    // frame can be copied on the GPU by one call and delivered by a later
    // one; the figures are those of the delivering call.
    double get_last_wait_ms() const { return wait_ms_.last(); }
    double get_last_copy_ms() const { return copy_ms_.last(); }
    // Means of the same figures over the last (up to) 60 successful grabs.
    double get_avg_wait_ms() const { return wait_ms_.mean(); }
    double get_avg_copy_ms() const { return copy_ms_.mean(); }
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
    using Clock = std::chrono::steady_clock;

    // Mean of the last kHistory values added.
    class RollingMean {
    public:
        void add(double value);
        double mean() const;
        double last() const { return last_; }

    private:
        static constexpr std::size_t kHistory = 60;
        std::array<double, kHistory> values_{};
        std::size_t pos_ = 0;
        std::size_t count_ = 0;
        double last_ = 0.0;
    };

    static void validate(const CaptureRegion& region);
    // Clips `region` to a desktop of the given size. Returns false if nothing
    // of the region is left.
    static bool clip_to_desktop(const CaptureRegion& region, int desktop_width,
                                int desktop_height, D3D11_BOX& box);

    bool initialize();
    // Calls initialize(), first waiting out the retry backoff (for at most the
    // timeout). Returns false if Desktop Duplication is still unavailable.
    bool reinitialize();
    void release_resources();
    void handle_failure(const char* what, HRESULT hr);
    bool ensure_staging_texture(UINT width, UINT height, DXGI_FORMAT format);

    // Copies the capture region of an acquired frame into the staging texture
    // if it may have changed (setting staged_pending_), and releases the
    // frame. Errors are logged and handled here.
    void stage_frame(const DXGI_OUTDUPL_FRAME_INFO& info, const ComPtr<IDXGIResource>& resource,
                     Clock::time_point acquired_at);
    // Sets `touched` to whether any move or dirty rectangle of the acquired
    // frame overlaps `box`. Returns the failing HRESULT on error.
    HRESULT region_touched(const DXGI_OUTDUPL_FRAME_INFO& info, const D3D11_BOX& box,
                           bool& touched);
    // If a staged frame is waiting and the FPS cap allows it, maps it and
    // converts it into `out`. Returns true if `out` was filled.
    bool deliver_staged(cv::Mat& out, double wait_ms, Clock::time_point copy_start);

    // FPS cap helpers. A frame may go out slightly ahead of its slot (see
    // delivery_due_at), but the schedule advances by exactly one interval per
    // delivery, so the average rate never exceeds the cap.
    Clock::time_point delivery_due_at() const;
    bool delivery_due(Clock::time_point now) const;
    void schedule_next_delivery(Clock::time_point delivered_at);
    // AcquireNextFrame timeout: shortened while a staged frame waits for its
    // slot, so it goes out on time even if no newer frame arrives.
    UINT acquire_timeout_ms(Clock::time_point now) const;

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
    Clock::time_point next_init_attempt_{};

    // Copy the next acquired frame even if the region did not change: set
    // after initialize() and set_region(), so the caller gets the (new)
    // region without waiting for something in it to change.
    bool force_copy_ = true;
    // The staging texture holds a copy of the region that has not been
    // delivered yet (the FPS cap held it back).
    bool staged_pending_ = false;
    // Move and dirty rectangles of the acquired frame. Grown to the frame's
    // TotalMetadataBufferSize when needed, never shrunk.
    std::vector<std::byte> metadata_;

    // Zero when there is no FPS cap.
    Clock::duration min_frame_interval_{};
    Clock::time_point next_delivery_{};

    RollingMean wait_ms_;
    RollingMean copy_ms_;
    std::uint64_t frame_count_ = 0;
};
