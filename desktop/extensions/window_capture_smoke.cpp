#include "wgc_session_impl.h"
#include "rd_log.h"

#include <atomic>
#include <cstdio>
#include <stdexcept>

namespace {

class Observer final : public crossdesk::WgcSession::wgc_session_observer {
 public:
  void OnFrame(const crossdesk::WgcSession::wgc_session_frame& frame, int) override {
    if (!frame.data) return;
    width = frame.width;
    ++frames;
  }
  void FrameAvailable() override {}
  void RepeatFrame(int) override {}

  std::atomic<unsigned> frames{0};
  std::atomic<unsigned> width{0};
};

void Require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

}  // namespace

int main() {
  try {
    winrt::init_apartment();
    crossdesk::InitLogger(".");
    HWND window = CreateWindowExW(0, L"STATIC", L"Lume WGC smoke window",
                                 WS_OVERLAPPEDWINDOW | WS_VISIBLE, 60, 60, 320, 240,
                                 nullptr, nullptr, nullptr, nullptr);
    Require(window != nullptr, "Could not create the test window");
    UpdateWindow(window);
    Observer observer;
    crossdesk::WgcSessionImpl capture(0);
    capture.RegisterObserver(&observer);
    Require(capture.Initialize(window) == 0 && capture.Start(false) == 0,
            "WGC could not start on the test window");
    const auto sample = [&](auto ready, int attempts) {
      while (attempts--) {
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
        capture.Sample(30);
        if (ready()) return true;
        Sleep(10);
      }
      return false;
    };
    Require(sample([&] { return observer.frames != 0; }, 400), "WGC delivered no frames");
    const unsigned original_width = observer.width;
    SetWindowPos(window, nullptr, 0, 0, 460, 300, SWP_NOMOVE | SWP_NOZORDER);
    RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
    Require(sample([&] { return observer.width != original_width; }, 400),
            "WGC frame size did not follow the test window");
    ShowWindow(window, SW_MINIMIZE);
    const unsigned minimized = observer.frames;
    Require(!sample([&] { return observer.frames != minimized; }, 25),
            "WGC emitted frames while the test window was minimized");
    ShowWindow(window, SW_RESTORE);
    RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
    Require(sample([&] { return observer.frames > minimized; }, 400),
            "WGC did not resume after restoring the test window");
    DestroyWindow(window);
    const unsigned closed = observer.frames;
    Require(!sample([&] { return observer.frames != closed; }, 30),
            "WGC emitted frames after the test window closed");
    capture.Stop();
    std::puts("WGC rendered the selected HWND and followed resize, minimize, restore and close");
  } catch (const std::exception& error) {
    std::fprintf(stderr, "WGC smoke test failed: %s\n", error.what());
    return 1;
  }
}
