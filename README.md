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
  static screen `grab()` times out and returns `false`. The FPS figures count new
  frames, not loop iterations.
- `grab()` latency includes the wait for the next desktop frame.
- Access loss (resolution change, full-screen apps, UAC prompts) is logged and
  recovered from automatically on later `grab()` calls.
