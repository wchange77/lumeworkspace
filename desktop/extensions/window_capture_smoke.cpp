#include "wgc_session_impl.h"
#include "rd_log.h"
#include "lume_ext/window_capture_win.h"

#include <atomic>
#include <cstdio>
#include <stdexcept>

namespace {

class Observer final : public crossdesk::WgcSession::wgc_session_observer {
 public:
  void OnFrame(const crossdesk::WgcSession::wgc_session_frame& frame, int) override {
    if (!frame.data) {
      ++empty_frames;
      return;
    }
    width = frame.width;
    ++frames;
  }
  void FrameAvailable() override {}
  void RepeatFrame(int) override {}

  std::atomic<unsigned> frames{0};
  std::atomic<unsigned> empty_frames{0};
  std::atomic<unsigned> width{0};
};

void Require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

LRESULT CALLBACK PaintWindow(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
  if (message != WM_PAINT) return DefWindowProcW(window, message, wparam, lparam);
  PAINTSTRUCT paint{};
  HDC dc = BeginPaint(window, &paint);
  static bool alternate = false;
  HBRUSH brush = GetSysColorBrush(alternate ? COLOR_HIGHLIGHT : COLOR_WINDOW);
  FillRect(dc, &paint.rcPaint, brush);
  EndPaint(window, &paint);
  alternate = !alternate;
  return 0;
}

}  // namespace

int main() {
  try {
    Require(SetEnvironmentVariableW(lume::kWindowTargetEnv, L"1:1") &&
                lume::WindowCaptureRequested(),
            "Nonempty window selection was ignored");
    Require(SetEnvironmentVariableW(lume::kWindowTargetEnv, L"") &&
                !lume::WindowCaptureRequested(),
            "Empty window selection enabled window capture");
    Require(SetEnvironmentVariableW(lume::kWindowTargetEnv, nullptr),
            "Could not clear the test window selection");
    winrt::init_apartment();
    crossdesk::InitLogger(".");
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSW window_class{};
    window_class.lpfnWndProc = PaintWindow;
    window_class.hInstance = instance;
    window_class.lpszClassName = L"LumeWgcSmoke";
    Require(RegisterClassW(&window_class) != 0, "Could not register the test window");
    HWND window = CreateWindowExW(0, window_class.lpszClassName, L"Lume WGC smoke window",
                                 WS_OVERLAPPEDWINDOW | WS_VISIBLE, 60, 60, 320, 240,
                                 nullptr, nullptr, instance, nullptr);
    Require(window != nullptr, "Could not create the test window");
    UpdateWindow(window);
    Observer observer;
    crossdesk::WgcSessionImpl capture(0);
    capture.RegisterObserver(&observer);
    Require(capture.Initialize(window) == 0 && capture.Start(false) == 0,
            "WGC could not start on the test window");
    const auto sample = [&](auto ready, int attempts, bool repaint) {
      while (attempts--) {
        if (repaint) RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
        capture.Sample(30);
        if (ready()) return true;
        Sleep(10);
      }
      return false;
    };
    Require(sample([&] { return observer.frames != 0; }, 400, true), "WGC delivered no frames");
    const unsigned original_width = observer.width;
    Require(SetWindowPos(window, nullptr, 0, 0, 460, 300, SWP_NOMOVE | SWP_NOZORDER) != FALSE,
            "Could not resize the test window");
    Require(sample([&] { return observer.width != original_width; }, 400, true),
            "WGC frame size did not follow the test window");
    for (int cycle = 0; cycle < 2; ++cycle) {
      const unsigned minimized = observer.frames;
      const unsigned blank = observer.empty_frames;
      ShowWindow(window, SW_MINIMIZE);
      Require(sample([&] { return observer.empty_frames > blank; }, 40, false),
              "WGC did not report the minimized transition");
      Require(!sample([&] { return observer.frames != minimized ||
                                   observer.empty_frames != blank + 1; }, 25, false),
              "WGC repeated a frame or transition while minimized");
      ShowWindow(window, SW_RESTORE);
      Require(sample([&] { return observer.frames > minimized; }, 400, true),
              "WGC did not resume after restoring the test window");
    }
    DestroyWindow(window);
    const unsigned closed = observer.frames;
    Require(!sample([&] { return observer.frames != closed; }, 30, false),
            "WGC emitted frames after the test window closed");
    capture.Stop();
    std::puts("WGC rendered the selected HWND and followed resize, minimize, restore and close");
  } catch (const std::exception& error) {
    std::fprintf(stderr, "WGC smoke test failed: %s\n", error.what());
    return 1;
  }
}
