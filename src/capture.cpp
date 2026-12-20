#include "capture.hpp"

#include <opencv2/imgproc.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace {

// How long to wait before trying to set up Desktop Duplication again after it
// failed (for example while the secure desktop of a UAC prompt is shown).
constexpr auto kReinitBackoff = std::chrono::milliseconds(500);

// set_max_fps() rejects positive caps below this: the frame interval would
// not fit in a steady_clock duration.
constexpr double kMinMaxFps = 0.001;

unsigned hr_code(HRESULT hr) { return static_cast<unsigned>(hr); }

double to_ms(std::chrono::steady_clock::duration d) {
    return std::chrono::duration<double, std::milli>(d).count();
}

const char* dxgi_error_name(HRESULT hr) {
    switch (hr) {
        case DXGI_ERROR_ACCESS_LOST: return "DXGI_ERROR_ACCESS_LOST";
        case DXGI_ERROR_WAIT_TIMEOUT: return "DXGI_ERROR_WAIT_TIMEOUT";
        case DXGI_ERROR_INVALID_CALL: return "DXGI_ERROR_INVALID_CALL";
        case DXGI_ERROR_MORE_DATA: return "DXGI_ERROR_MORE_DATA";
        case DXGI_ERROR_DEVICE_REMOVED: return "DXGI_ERROR_DEVICE_REMOVED";
        case DXGI_ERROR_DEVICE_RESET: return "DXGI_ERROR_DEVICE_RESET";
        case DXGI_ERROR_UNSUPPORTED: return "DXGI_ERROR_UNSUPPORTED";
        case DXGI_ERROR_NOT_CURRENTLY_AVAILABLE: return "DXGI_ERROR_NOT_CURRENTLY_AVAILABLE";
        case DXGI_ERROR_SESSION_DISCONNECTED: return "DXGI_ERROR_SESSION_DISCONNECTED";
        case E_ACCESSDENIED: return "E_ACCESSDENIED";
        case E_INVALIDARG: return "E_INVALIDARG";
        case E_OUTOFMEMORY: return "E_OUTOFMEMORY";
        default: return "unknown error";
    }
}

std::string region_to_string(const CaptureRegion& r) {
    return "{top=" + std::to_string(r.top) + ", left=" + std::to_string(r.left) +
           ", width=" + std::to_string(r.width) + ", height=" + std::to_string(r.height) + "}";
}

// Whether `rect`, in desktop image coordinates, overlaps `box`. The box is
// clipped to the desktop, so its coordinates fit in a LONG.
bool overlaps(const RECT& rect, const D3D11_BOX& box) {
    return rect.left < static_cast<LONG>(box.right) && static_cast<LONG>(box.left) < rect.right &&
           rect.top < static_cast<LONG>(box.bottom) && static_cast<LONG>(box.top) < rect.bottom;
}

// Calls ReleaseFrame for an acquired frame exactly once, on every path.
class FrameGuard {
public:
    explicit FrameGuard(Microsoft::WRL::ComPtr<IDXGIOutputDuplication> duplication)
        : duplication_(std::move(duplication)) {}
    ~FrameGuard() { release(); }
    FrameGuard(const FrameGuard&) = delete;
    FrameGuard& operator=(const FrameGuard&) = delete;

    void release() {
        if (duplication_) {
            duplication_->ReleaseFrame();
            duplication_.Reset();
        }
    }

private:
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> duplication_;
};

}  // namespace

ScreenCapture::ScreenCapture(const CaptureRegion& region, unsigned timeout_ms)
    : region_(region), timeout_ms_(timeout_ms) {
    validate(region);

    if (!initialize()) {
        throw std::runtime_error("ScreenCapture: could not initialize DXGI Desktop Duplication");
    }

    D3D11_BOX box{};
    if (!clip_to_desktop(region_, desktop_width_, desktop_height_, box)) {
        throw std::out_of_range("ScreenCapture: region " + region_to_string(region_) +
                                " is outside the " + std::to_string(desktop_width_) + "x" +
                                std::to_string(desktop_height_) + " primary monitor");
    }

    spdlog::info("ScreenCapture: capturing {} of the {}x{} primary monitor",
                 region_to_string(region_), desktop_width_, desktop_height_);
}

ScreenCapture::~ScreenCapture() { close(); }

void ScreenCapture::validate(const CaptureRegion& region) {
    if (region.top < 0 || region.left < 0 || region.width < 0 || region.height < 0) {
        throw std::invalid_argument("ScreenCapture: every region field must be >= 0, got " +
                                    region_to_string(region));
    }
}

bool ScreenCapture::clip_to_desktop(const CaptureRegion& region, int desktop_width,
                                    int desktop_height, D3D11_BOX& box) {
    // 64-bit arithmetic: left + width can overflow an int.
    const std::int64_t left = std::min<std::int64_t>(region.left, desktop_width);
    const std::int64_t top = std::min<std::int64_t>(region.top, desktop_height);
    const std::int64_t right =
        std::min<std::int64_t>(std::int64_t{region.left} + region.width, desktop_width);
    const std::int64_t bottom =
        std::min<std::int64_t>(std::int64_t{region.top} + region.height, desktop_height);
    if (right <= left || bottom <= top) {
        return false;
    }
    box.left = static_cast<UINT>(left);
    box.top = static_cast<UINT>(top);
    box.right = static_cast<UINT>(right);
    box.bottom = static_cast<UINT>(bottom);
    box.front = 0;
    box.back = 1;
    return true;
}

bool ScreenCapture::initialize() {
    release_resources();

    // Log the first failure as an error; repeats (while retrying) at debug.
    const auto fail = [this](const char* what, HRESULT hr) {
        if (!init_failure_logged_) {
            spdlog::error("ScreenCapture: {} failed: {} (hr=0x{:08X})", what, dxgi_error_name(hr),
                          hr_code(hr));
            init_failure_logged_ = true;
        } else {
            spdlog::debug("ScreenCapture: {} failed again: {} (hr=0x{:08X})", what,
                          dxgi_error_name(hr), hr_code(hr));
        }
        release_resources();
        next_init_attempt_ = Clock::now() + kReinitBackoff;
        return false;
    };

    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        return fail("CreateDXGIFactory1", hr);
    }

    // The primary monitor is the output whose desktop origin is (0, 0). Search
    // every adapter: on hybrid-GPU laptops it is often not on the default one,
    // and DuplicateOutput fails unless the device is created on the adapter
    // that owns the output.
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput> output;
    ComPtr<IDXGIAdapter1> candidate_adapter;
    for (UINT a = 0;
         !output && factory->EnumAdapters1(a, candidate_adapter.ReleaseAndGetAddressOf()) !=
                        DXGI_ERROR_NOT_FOUND;
         ++a) {
        ComPtr<IDXGIOutput> candidate_output;
        for (UINT o = 0; candidate_adapter->EnumOutputs(
                             o, candidate_output.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND;
             ++o) {
            DXGI_OUTPUT_DESC desc{};
            if (SUCCEEDED(candidate_output->GetDesc(&desc)) && desc.AttachedToDesktop &&
                desc.DesktopCoordinates.left == 0 && desc.DesktopCoordinates.top == 0) {
                adapter = candidate_adapter;
                output = candidate_output;
                break;
            }
        }
    }
    if (!output) {
        return fail("finding the primary monitor", DXGI_ERROR_NOT_FOUND);
    }

    const D3D_FEATURE_LEVEL feature_levels[] = {
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };
    // With an explicit adapter, the driver type must be UNKNOWN.
    hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, feature_levels,
                           static_cast<UINT>(std::size(feature_levels)), D3D11_SDK_VERSION,
                           &device_, nullptr, &context_);
    if (FAILED(hr)) {
        return fail("D3D11CreateDevice", hr);
    }

    ComPtr<IDXGIOutput1> output1;
    hr = output.As(&output1);
    if (FAILED(hr)) {
        return fail("querying IDXGIOutput1 (needs Windows 8 or later)", hr);
    }

    // E_ACCESSDENIED here usually means the secure desktop (UAC prompt, lock
    // screen) is active; DXGI_ERROR_NOT_CURRENTLY_AVAILABLE means too many
    // applications are already duplicating this output.
    hr = output1->DuplicateOutput(device_.Get(), &duplication_);
    if (FAILED(hr)) {
        return fail("IDXGIOutput1::DuplicateOutput", hr);
    }

    DXGI_OUTDUPL_DESC dupl_desc{};
    duplication_->GetDesc(&dupl_desc);
    desktop_width_ = static_cast<int>(dupl_desc.ModeDesc.Width);
    desktop_height_ = static_cast<int>(dupl_desc.ModeDesc.Height);
    if (dupl_desc.Rotation != DXGI_MODE_ROTATION_IDENTITY &&
        dupl_desc.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED) {
        spdlog::warn(
            "ScreenCapture: the primary monitor is rotated; regions are in unrotated "
            "(landscape) coordinates and the image is not rotated back");
    }

    if (init_failure_logged_) {
        spdlog::info("ScreenCapture: Desktop Duplication recovered");
    }
    init_failure_logged_ = false;
    // The screen may have changed while duplication was down: deliver the
    // first frame whatever its dirty rectangles say.
    force_copy_ = true;
    return true;
}

bool ScreenCapture::reinitialize() {
    const auto now = Clock::now();
    if (now < next_init_attempt_) {
        // Block for up to the timeout, as when waiting for a frame, instead of
        // returning at once: a caller that loops on grab() would otherwise spin
        // until the backoff ends.
        std::this_thread::sleep_for(std::min<Clock::duration>(
            next_init_attempt_ - now, std::chrono::milliseconds(timeout_ms_)));
        if (Clock::now() < next_init_attempt_) {
            return false;
        }
    }
    return initialize();
}

void ScreenCapture::release_resources() {
    // A frame the FPS cap was holding back goes with the staging texture; the
    // next initialize() sets force_copy_, so the next frame replaces it.
    staged_pending_ = false;
    staging_.Reset();
    duplication_.Reset();
    if (context_) {
        context_->ClearState();
        context_->Flush();
    }
    context_.Reset();
    device_.Reset();
}

void ScreenCapture::close() {
    if (closed_) {
        return;
    }
    release_resources();
    closed_ = true;
    spdlog::debug("ScreenCapture: closed");
}

void ScreenCapture::handle_failure(const char* what, HRESULT hr) {
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        // A mode change, a full-screen application, or a switch to the secure
        // desktop. The duplication interface must be recreated.
        spdlog::warn("ScreenCapture: {}: DXGI_ERROR_ACCESS_LOST; reinitializing", what);
    } else if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        const HRESULT reason = device_ ? device_->GetDeviceRemovedReason() : hr;
        spdlog::error("ScreenCapture: {}: {} (reason hr=0x{:08X}); reinitializing", what,
                      dxgi_error_name(hr), hr_code(reason));
    } else {
        spdlog::error("ScreenCapture: {} failed: {} (hr=0x{:08X}); reinitializing", what,
                      dxgi_error_name(hr), hr_code(hr));
    }
    // The next grab() sets everything up again.
    release_resources();
}

bool ScreenCapture::ensure_staging_texture(UINT width, UINT height, DXGI_FORMAT format) {
    if (staging_) {
        D3D11_TEXTURE2D_DESC current{};
        staging_->GetDesc(&current);
        if (current.Width == width && current.Height == height && current.Format == format) {
            return true;
        }
        staging_.Reset();
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;

    const HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &staging_);
    if (FAILED(hr)) {
        handle_failure("CreateTexture2D (staging)", hr);
        return false;
    }
    return true;
}

bool ScreenCapture::grab(cv::Mat& out) {
    if (closed_) {
        spdlog::error("ScreenCapture: grab() called after close()");
        return false;
    }

    if (!duplication_ && !reinitialize()) {
        return false;
    }

    // Timing starts here, after any reinitialization, so neither the wait
    // nor the copy figure includes it.
    const auto wait_start = Clock::now();
    const UINT timeout = acquire_timeout_ms(wait_start);
    DXGI_OUTDUPL_FRAME_INFO frame_info{};
    ComPtr<IDXGIResource> desktop_resource;
    const HRESULT hr = duplication_->AcquireNextFrame(timeout, &frame_info, &desktop_resource);
    const auto acquired_at = Clock::now();
    const double wait_ms = to_ms(acquired_at - wait_start);

    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        // Normal when nothing on screen changed, so not logged as an error. A
        // frame the FPS cap held back may be due now.
        if (!staged_pending_) {
            spdlog::debug(
                "ScreenCapture: AcquireNextFrame timed out after {} ms (screen unchanged)",
                timeout);
        }
        return deliver_staged(out, wait_ms, acquired_at);
    }
    if (FAILED(hr)) {
        handle_failure("AcquireNextFrame", hr);
        return false;
    }

    // On a hard failure stage_frame releases everything, which clears
    // staged_pending_, so deliver_staged returns false.
    stage_frame(frame_info, desktop_resource, acquired_at);
    return deliver_staged(out, wait_ms, acquired_at);
}

void ScreenCapture::stage_frame(const DXGI_OUTDUPL_FRAME_INFO& info,
                                const ComPtr<IDXGIResource>& resource,
                                Clock::time_point acquired_at) {
    FrameGuard frame_guard(duplication_);

    // A zero LastPresentTime means only the mouse pointer changed. The pointer
    // is not part of the desktop image, so the image is the same as before.
    if (info.LastPresentTime.QuadPart == 0 && !force_copy_) {
        return;
    }

    ComPtr<ID3D11Texture2D> desktop_texture;
    HRESULT hr = resource.As(&desktop_texture);
    if (FAILED(hr)) {
        frame_guard.release();
        handle_failure("querying the desktop texture", hr);
        return;
    }

    D3D11_TEXTURE2D_DESC desktop_desc{};
    desktop_texture->GetDesc(&desktop_desc);
    desktop_width_ = static_cast<int>(desktop_desc.Width);
    desktop_height_ = static_cast<int>(desktop_desc.Height);

    if (desktop_desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM &&
        desktop_desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
        spdlog::error("ScreenCapture: unsupported desktop format {}",
                      static_cast<int>(desktop_desc.Format));
        return;
    }

    D3D11_BOX box{};
    if (!clip_to_desktop(region_, desktop_width_, desktop_height_, box)) {
        spdlog::error("ScreenCapture: region {} is outside the {}x{} primary monitor",
                      region_to_string(region_), desktop_width_, desktop_height_);
        return;
    }
    const UINT width = box.right - box.left;
    const UINT height = box.bottom - box.top;
    if (!clip_warning_logged_ &&
        (width != static_cast<UINT>(region_.width) || height != static_cast<UINT>(region_.height))) {
        spdlog::warn("ScreenCapture: region {} extends past the {}x{} monitor; captured size is {}x{}",
                     region_to_string(region_), desktop_width_, desktop_height_, width, height);
        clip_warning_logged_ = true;
    }

    if (!force_copy_) {
        bool touched = false;
        hr = region_touched(info, box, touched);
        if (FAILED(hr)) {
            frame_guard.release();
            handle_failure("reading the frame's changed rectangles", hr);
            return;
        }
        if (!touched) {
            return;  // everything that changed is outside the capture region
        }
    }

    if (!ensure_staging_texture(width, height, desktop_desc.Format)) {
        return;  // handle_failure logged it; the guard still releases the frame.
    }

    context_->CopySubresourceRegion(staging_.Get(), 0, 0, 0, 0, desktop_texture.Get(), 0, &box);
    if (!delivery_due(acquired_at)) {
        // The FPS cap holds this frame back, so no Map follows right away to
        // push the copy to the GPU: submit it before the frame is released.
        context_->Flush();
    }
    // Release the frame now so DXGI can produce the next one.
    frame_guard.release();
    staged_pending_ = true;
    force_copy_ = false;
}

HRESULT ScreenCapture::region_touched(const DXGI_OUTDUPL_FRAME_INFO& info, const D3D11_BOX& box,
                                      bool& touched) {
    touched = false;
    if (info.TotalMetadataBufferSize == 0) {
        // The image changed (the caller checked LastPresentTime) but nothing
        // says where: assume the region changed.
        touched = true;
        return S_OK;
    }

    if (metadata_.size() < info.TotalMetadataBufferSize) {
        metadata_.resize(info.TotalMetadataBufferSize);
    }
    const UINT capacity = static_cast<UINT>(metadata_.size());
    // The two lists are read into the same buffer one after the other; each
    // fits, since TotalMetadataBufferSize covers both.
    UINT used = 0;

    // A move changes the pixels at its destination. An area it uncovers is
    // reported as a dirty rectangle.
    HRESULT hr = duplication_->GetFrameMoveRects(
        capacity, reinterpret_cast<DXGI_OUTDUPL_MOVE_RECT*>(metadata_.data()), &used);
    if (FAILED(hr)) {
        return hr;
    }
    const auto* moves = reinterpret_cast<const DXGI_OUTDUPL_MOVE_RECT*>(metadata_.data());
    const auto* moves_end = moves + used / sizeof(DXGI_OUTDUPL_MOVE_RECT);
    if (std::any_of(moves, moves_end, [&box](const DXGI_OUTDUPL_MOVE_RECT& move) {
            return overlaps(move.DestinationRect, box);
        })) {
        touched = true;
        return S_OK;
    }

    hr = duplication_->GetFrameDirtyRects(capacity, reinterpret_cast<RECT*>(metadata_.data()),
                                          &used);
    if (FAILED(hr)) {
        return hr;
    }
    const auto* dirty = reinterpret_cast<const RECT*>(metadata_.data());
    const auto* dirty_end = dirty + used / sizeof(RECT);
    touched = std::any_of(dirty, dirty_end,
                          [&box](const RECT& rect) { return overlaps(rect, box); });
    return S_OK;
}

bool ScreenCapture::deliver_staged(cv::Mat& out, double wait_ms, Clock::time_point copy_start) {
    if (!staged_pending_ || !delivery_due(copy_start)) {
        return false;
    }
    // Not retried if anything below fails: retrying would fail the same way,
    // and with the timeout at 0 while a frame is due, a caller looping on
    // grab() would spin. On failure the next acquired frame is copied instead.
    staged_pending_ = false;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT hr = context_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        handle_failure("ID3D11DeviceContext::Map", hr);  // initialize() sets force_copy_
        return false;
    }

    D3D11_TEXTURE2D_DESC desc{};
    staging_->GetDesc(&desc);
    bool ok = true;
    try {
        const cv::Mat bgra(static_cast<int>(desc.Height), static_cast<int>(desc.Width), CV_8UC4,
                           mapped.pData, mapped.RowPitch);
        cv::cvtColor(bgra, out, cv::COLOR_BGRA2BGR);
    } catch (const cv::Exception& e) {
        spdlog::error("ScreenCapture: converting the frame failed: {}", e.what());
        ok = false;
    }
    context_->Unmap(staging_.Get(), 0);

    if (!ok) {
        force_copy_ = true;
        return false;
    }

    wait_ms_.add(wait_ms);
    copy_ms_.add(to_ms(Clock::now() - copy_start));
    schedule_next_delivery(copy_start);
    ++frame_count_;
    return true;
}

void ScreenCapture::set_region(const CaptureRegion& region) {
    validate(region);

    if (desktop_width_ > 0 && desktop_height_ > 0) {
        D3D11_BOX box{};
        if (!clip_to_desktop(region, desktop_width_, desktop_height_, box)) {
            throw std::out_of_range("ScreenCapture: region " + region_to_string(region) +
                                    " is outside the " + std::to_string(desktop_width_) + "x" +
                                    std::to_string(desktop_height_) + " primary monitor");
        }
    }

    region_ = region;
    clip_warning_logged_ = false;
    // The staging texture is recreated at the new size by the next grab(). A
    // frame held back for the old region is dropped, and the next frame is
    // delivered even if nothing in the new region changed.
    staging_.Reset();
    staged_pending_ = false;
    force_copy_ = true;
    spdlog::info("ScreenCapture: region set to {}", region_to_string(region_));
}

void ScreenCapture::set_max_fps(double fps) {
    if (!(fps == 0.0 || (std::isfinite(fps) && fps >= kMinMaxFps))) {
        throw std::invalid_argument(
            "ScreenCapture: max FPS must be 0 (no cap) or a finite number >= " +
            std::to_string(kMinMaxFps) + ", got " + std::to_string(fps));
    }
    if (fps == 0.0) {
        min_frame_interval_ = Clock::duration::zero();
        spdlog::info("ScreenCapture: no frame-rate cap");
    } else {
        min_frame_interval_ =
            std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / fps));
        spdlog::info("ScreenCapture: delivering at most {:g} frames a second", fps);
    }
    next_delivery_ = Clock::time_point{};
}

ScreenCapture::Clock::time_point ScreenCapture::delivery_due_at() const {
    // Frames arrive only at the monitor's refresh boundaries, with some jitter.
    // Letting one go up to a quarter interval early keeps a monitor that runs
    // at (or just above) the cap from dropping frames that arrive a fraction
    // of a millisecond before their slot.
    return next_delivery_ - min_frame_interval_ / 4;
}

bool ScreenCapture::delivery_due(Clock::time_point now) const {
    return min_frame_interval_ == Clock::duration::zero() || now >= delivery_due_at();
}

void ScreenCapture::schedule_next_delivery(Clock::time_point now) {
    if (min_frame_interval_ == Clock::duration::zero()) {
        return;
    }
    // Advance by a fixed step rather than restarting from `now`: frames only
    // come at refresh boundaries, so timing each interval from the last
    // delivery would settle below the cap (48 FPS instead of 60 on a 144 Hz
    // monitor).
    next_delivery_ += min_frame_interval_;
    if (next_delivery_ <= now) {
        // Fell behind (the screen was static, or frames come slower than the
        // cap): start again from now rather than catching up with a burst.
        next_delivery_ = now + min_frame_interval_;
    }
}

UINT ScreenCapture::acquire_timeout_ms(Clock::time_point now) const {
    if (!staged_pending_) {
        return timeout_ms_;
    }
    if (delivery_due(now)) {
        return 0;  // only pick up a newer frame if one is already waiting
    }
    const auto until_due =
        std::chrono::ceil<std::chrono::milliseconds>(delivery_due_at() - now).count();
    return static_cast<UINT>(std::min<std::chrono::milliseconds::rep>(until_due, timeout_ms_));
}

void ScreenCapture::RollingMean::add(double value) {
    last_ = value;
    values_[pos_] = value;
    pos_ = (pos_ + 1) % kHistory;
    count_ = std::min(count_ + 1, kHistory);
}

double ScreenCapture::RollingMean::mean() const {
    if (count_ == 0) {
        return 0.0;
    }
    double sum = 0.0;
    for (std::size_t i = 0; i < count_; ++i) {
        sum += values_[i];
    }
    return sum / static_cast<double>(count_);
}

double ScreenCapture::get_fps(double elapsed_seconds) const {
    if (elapsed_seconds <= 0.0) {
        return 0.0;
    }
    return static_cast<double>(frame_count_) / elapsed_seconds;
}
