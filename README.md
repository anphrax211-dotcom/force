# force

Screen capture for the primary monitor on Windows, using DXGI Desktop Duplication
(Direct3D 11). Frames come back as BGR `cv::Mat` images.

## Requirements

- Windows 8 or later, Visual Studio 2019+ (or another MSVC toolchain), CMake 3.20+
- OpenCV and spdlog. The easiest way to get them is [vcpkg](https://vcpkg.io):
  `vcpkg.json` lists both, and vcpkg installs them during configure.
  If spdlog is not found, CMake fetches it with FetchContent.

## Build

```powershell
cmake -B build -S . -DCMAKE_TOOLCHAIN_FILE=$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake
cmake --build build --config Release
.\build\Release\capture_test.exe
```

Without vcpkg, install OpenCV yourself and pass `-DOpenCV_DIR=<path to OpenCVConfig.cmake>`.

## Test harness keys

| Key | Action |
| --- | --- |
| `q` | Quit |
| `s` | Save the current frame as `frame_<timestamp>.png` |
| `r` | Print how to change the capture region |

## Notes

- Desktop Duplication only delivers a frame when something on screen changes, so on a
  static screen `grab()` times out and returns `false`. `grab()` also returns `false`,
  without copying anything, when only the mouse pointer moved or when every change was
  outside the capture region (it checks the frame's move and dirty rectangles). The
  first frame after start-up, a recovery or `set_region()` is always delivered. The FPS
  figures count frames in which the region changed, not loop iterations.
- Timing is split in two: `get_last_wait_ms()` / `get_avg_wait_ms()` is the time spent
  waiting for the desktop to produce a frame, and `get_last_copy_ms()` /
  `get_avg_copy_ms()` is the work after it arrives (GPU copy, `Map`, BGRA to BGR
  conversion). Neither includes recovering from a failure.
- `set_max_fps(fps)` caps how many frames a second `grab()` returns (the harness uses
  60). It still acquires every desktop frame and copies changed ones on the GPU, but only
  reads back and converts the ones it returns, so each is the newest available. A change
  held back by the cap is returned by a later call even if the screen has gone static.
- The harness loop does not sleep: `grab()` blocks until the next desktop frame, which
  paces the loop to the monitor's refresh rate.
- Access loss (resolution change, full-screen apps, UAC prompts) is logged and
  recovered from automatically on later `grab()` calls.
