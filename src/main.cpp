// Test harness for ScreenCapture.
//
// Keys (with the preview window focused):
//   q  quit
//   s  save the current frame as frame_<timestamp>.png
//   r  print how to change the capture region

#include "capture.hpp"

#include <opencv2/highgui.hpp>
#include <opencv2/imgcodecs.hpp>
#include <spdlog/spdlog.h>

#include <chrono>
#include <cstdint>
#include <ctime>
#include <exception>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>

namespace {

using Clock = std::chrono::steady_clock;

constexpr const char* kWindowName = "ScreenCapture test";
// Most frames a second to show; 0 shows every frame in which the region
// changed. On a faster monitor ScreenCapture still acquires every desktop
// frame and only skips reading back the ones over the cap, so each frame
// shown is the newest.
constexpr double kMaxFps = 60.0;
// How long grab() waits for a new desktop frame: about one 60 Hz frame, so
// the window stays responsive while the screen is static.
constexpr unsigned kGrabTimeoutMs = 16;
constexpr std::uint64_t kFirstReportAfter = 10;

std::string timestamp() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
    const auto millis =
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() %
        1000;
    std::tm local{};
    localtime_s(&local, &seconds);
    std::ostringstream os;
    os << std::put_time(&local, "%Y%m%d_%H%M%S") << '_' << std::setw(3) << std::setfill('0')
       << millis;
    return os.str();
}

void print_keys() {
    std::cout << "\nKeys (with the preview window focused):\n"
                 "  q  quit\n"
                 "  s  save the current frame as frame_<timestamp>.png\n"
                 "  r  show how to change the capture region\n\n";
}

void print_region_instructions(const ScreenCapture& capture) {
    const CaptureRegion& r = capture.get_region();
    std::cout << "\nCurrent region: top=" << r.top << " left=" << r.left << " width=" << r.width
              << " height=" << r.height << "\n"
              << "Primary monitor: " << capture.get_desktop_width() << "x"
              << capture.get_desktop_height() << "\n\n"
              << "To change the region, call set_region with new values, for example:\n"
              << "    capture.set_region(CaptureRegion{/*top=*/0, /*left=*/0,\n"
              << "                                     /*width=*/1280, /*height=*/720});\n\n"
              << "Rules:\n"
              << "  - top, left, width and height must all be >= 0,\n"
              << "    otherwise set_region throws std::invalid_argument.\n"
              << "  - Coordinates are pixels from the top-left of the primary monitor.\n"
              << "  - A region that runs past the monitor's edge is clipped to it;\n"
              << "    one entirely outside it throws std::out_of_range.\n"
              << "  - If set_region throws, the old region stays in use.\n"
              << "  - The new size takes effect on the next grab().\n\n"
              << "In this harness, change the CaptureRegion passed to the ScreenCapture\n"
              << "constructor in src/main.cpp and rebuild.\n\n";
}

void save_frame(const cv::Mat& frame) {
    if (frame.empty()) {
        spdlog::warn("No frame captured yet; nothing to save");
        return;
    }
    const std::string path = "frame_" + timestamp() + ".png";
    try {
        if (cv::imwrite(path, frame)) {
            spdlog::info("Saved {}", path);
        } else {
            spdlog::error("Could not save {}", path);
        }
    } catch (const cv::Exception& e) {
        spdlog::error("Could not save {}: {}", path, e.what());
    }
}

}  // namespace

int main() {
    spdlog::set_level(spdlog::level::info);
    spdlog::set_pattern("[%H:%M:%S.%e] [%^%l%$] %v");

    std::unique_ptr<ScreenCapture> capture;
    try {
        capture =
            std::make_unique<ScreenCapture>(CaptureRegion{100, 100, 800, 600}, kGrabTimeoutMs);
        capture->set_max_fps(kMaxFps);
    } catch (const std::exception& e) {
        spdlog::critical("Could not start screen capture: {}", e.what());
        return 1;
    }

    cv::namedWindow(kWindowName, cv::WINDOW_AUTOSIZE);
    print_keys();
    spdlog::info("Note: if the preview window overlaps the captured region, it captures itself.");

    cv::Mat frame;
    bool first_report_done = false;

    const auto start = Clock::now();
    auto last_fps_report = start;
    std::uint64_t frames_at_last_report = 0;

    // No sleep in this loop: grab() blocks in AcquireNextFrame until the
    // desktop produces a frame, which paces the loop to the monitor's refresh
    // rate. Sleeping as well would only make each frame older when it is read.
    while (true) {
        // grab() returns false when the region has not changed (or the FPS cap
        // holds the frame back); keep showing the last frame in that case.
        if (capture->grab(frame)) {
            if (!first_report_done && capture->get_frame_count() >= kFirstReportAfter) {
                spdlog::info("After {} frames: frame shape {}x{}x{} (rows x cols x channels), "
                             "average wait {:.2f} ms, average copy {:.2f} ms",
                             capture->get_frame_count(), frame.rows, frame.cols, frame.channels(),
                             capture->get_avg_wait_ms(), capture->get_avg_copy_ms());
                first_report_done = true;
            }
        }

        if (!frame.empty()) {
            cv::imshow(kWindowName, frame);
        }

        const int key = cv::waitKey(1);
        if (key == 'q' || key == 'Q') {
            break;
        }
        if (key == 's' || key == 'S') {
            save_frame(frame);
        } else if (key == 'r' || key == 'R') {
            print_region_instructions(*capture);
        }

        // Quit if the window was closed with its close button.
        if (cv::getWindowProperty(kWindowName, cv::WND_PROP_VISIBLE) < 1.0) {
            break;
        }

        const auto now = Clock::now();
        if (now - last_fps_report >= std::chrono::seconds(1)) {
            const double window_seconds =
                std::chrono::duration<double>(now - last_fps_report).count();
            const double total_seconds = std::chrono::duration<double>(now - start).count();
            const std::uint64_t frames = capture->get_frame_count();
            spdlog::info("FPS: {:.1f} (last second), {:.1f} (since start) | wait: last {:.2f} ms, "
                         "avg {:.2f} ms | copy: last {:.2f} ms, avg {:.2f} ms",
                         static_cast<double>(frames - frames_at_last_report) / window_seconds,
                         capture->get_fps(total_seconds), capture->get_last_wait_ms(),
                         capture->get_avg_wait_ms(), capture->get_last_copy_ms(),
                         capture->get_avg_copy_ms());
            frames_at_last_report = frames;
            last_fps_report = now;
        }
    }

    capture->close();
    cv::destroyAllWindows();
    return 0;
}
