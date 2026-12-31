#pragma once

// TEST ONLY. A live Media Foundation source that behaves like a webcam but
// produces solid red frames, so CI machines without a camera can run the real
// capture pipeline end to end. It offers YUY2 640x480 and 320x240 at 30, 15
// and 60 fps, then 160x120 in YUY2 at 15 and in NV12 at 15 and 30 (for the
// capture format test), and, when CAMERA_DESKTOP_FAKE_CAMERA_LARGE_SIZES=1
// at run time, NV12 sizes up to 5000x4000 (for the resolution preset test).
// It delivers frames in the encoding and at the rate of the selected media
// type, and has camera controls (exposure, gain, white balance and so on)
// that change no picture, but keep what they are set to. Compiled into the plugin only when the
// CAMERA_DESKTOP_FAKE_CAMERA environment variable is set at build time (see
// CMakeLists.txt); release builds never contain it.

#ifdef CAMERA_DESKTOP_FAKE_CAMERA

#include <windows.h>
#include <mfidl.h>

// Symbolic link and friendly name the fake camera is listed under.
constexpr wchar_t kFakeCameraSymbolicLink[] = L"camera_desktop_fake_camera";
constexpr wchar_t kFakeCameraFriendlyName[] = L"Fake Red Camera";

// Creates a new fake camera media source.
HRESULT CreateFakeCameraSource(IMFMediaSource** out);

#endif  // CAMERA_DESKTOP_FAKE_CAMERA
