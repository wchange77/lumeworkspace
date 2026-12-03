// SPDX-License-Identifier: GPL-3.0-only
#include "capture_validation.h"

#include <windows.graphics.capture.interop.h>

#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {
using namespace lume::direct_win;
using namespace std::chrono_literals;

constexpr COLORREF kOriginalColor = RGB(20, 115, 231);
constexpr COLORREF kResizedColor = RGB(231, 92, 24);
std::atomic<COLORREF> test_color{kOriginalColor};
LRESULT CALLBACK WindowProc(HWND window, UINT msg, WPARAM wparam, LPARAM lparam) {
  if (msg == WM_PAINT) {
    PAINTSTRUCT paint{};
    HDC dc = BeginPaint(window, &paint);
    HBRUSH brush = CreateSolidBrush(test_color.load());
    FillRect(dc, &paint.rcPaint, brush);
    DeleteObject(brush);
    EndPaint(window, &paint);
    return 0;
  }
  if (msg == WM_DESTROY) {
    PostQuitMessage(0);
    return 0;
  }
  return DefWindowProcW(window, msg, wparam, lparam);
}

class Window {
 public:
  explicit Window(DWORD ex_style) {
    std::promise<HWND> ready;
    auto handle = ready.get_future();
    ui_thread_ = std::thread([ex_style, ready = std::move(ready)]() mutable {
      try {
        ready.set_value(Create(ex_style));
      } catch (...) {
        ready.set_exception(std::current_exception());
        return;
      }
      MSG message{};
      while (GetMessageW(&message, nullptr, 0, 0) > 0) DispatchMessageW(&message);
    });
    try {
      window_ = handle.get();
    } catch (...) {
      ui_thread_.join();
      throw;
    }
  }
  ~Window() { Close(); }
  HWND get() const { return window_; }
  void Close() {
    if (!window_) return;
    PostMessageW(window_, WM_CLOSE, 0, 0);
    ui_thread_.join();
    window_ = nullptr;
  }
 private:
  static HWND Create(DWORD ex_style) {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    static constexpr wchar_t kClassName[] = L"LumeDirectWinSelfTest";
    static const ATOM registered = [instance] {
      WNDCLASSEXW info{};
      info.cbSize = sizeof(info);
      info.hInstance = instance;
      info.lpfnWndProc = WindowProc;
      info.lpszClassName = kClassName;
      return RegisterClassExW(&info);
    }();
    Require(registered != 0, "could not register the test capture window");
    const HWND window = CreateWindowExW(ex_style, kClassName,
        L"LumeWorkspace capture self-test", WS_POPUP, 100, 100, 256, 128,
        nullptr, nullptr, instance, nullptr);
    Require(window != nullptr, "could not create the test capture window");
    ShowWindow(window, SW_SHOWNOACTIVATE);
    UpdateWindow(window);
    return window;
  }
  std::thread ui_thread_;
  HWND window_ = nullptr;
};

struct CheckedOut {
  LumeFrameDescriptor frame{};
  LumeFrameToken token{};
};

CheckedOut AwaitFrame(WgcSource& source, UINT width, UINT height) {
  const auto deadline = std::chrono::steady_clock::now() + 7s;
  do {
    winrt::check_hresult(source.Poll());
    CheckedOut frame;
    if (source.tile().ConsumeLatest(&frame.frame, &frame.token) == LUME_POOL_OK) {
      if (frame.frame.width == width && frame.frame.height == height) return frame;
      Require(source.tile().Release(frame.token) == LUME_POOL_OK, "could not retire a pre-resize frame");
    }
    std::this_thread::sleep_for(5ms);
  } while (std::chrono::steady_clock::now() < deadline);
  const auto stats = source.tile().Stats();
  std::cerr << "Timed out waiting for " << width << 'x' << height << ", submitted=" << stats.submitted_total << '\n';
  throw std::runtime_error("WGC did not deliver the requested target geometry");
}

void CheckWindowPixel(ID3D11Device1* consumer, const LumeFrameDescriptor& frame, COLORREF expected) {
  auto texture = OpenFrame(consumer, frame);
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = 1;
  desc.Height = 1;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_STAGING;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  winrt::com_ptr<ID3D11Texture2D> staging;
  winrt::check_hresult(consumer->CreateTexture2D(&desc, nullptr, staging.put()));
  winrt::com_ptr<ID3D11DeviceContext> context;
  consumer->GetImmediateContext(context.put());
  const UINT x = frame.width / 2, y = frame.height / 2;
  const D3D11_BOX center{x, y, 0, x + 1, y + 1, 1};
  // Pixel readback is limited to this test window. Production exports the
  // original WGC resource.
  context->CopySubresourceRegion(staging.get(), 0, 0, 0, 0, texture.get(), 0, &center);
  D3D11_MAPPED_SUBRESOURCE mapped{};
  winrt::check_hresult(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
  const auto* pixel = static_cast<const uint8_t*>(mapped.pData);
  const auto near_channel = [](int observed, int target) { return std::abs(observed - target) < 32; };
  const bool colored = near_channel(pixel[0], GetBValue(expected)) && near_channel(pixel[1], GetGValue(expected)) &&
                       near_channel(pixel[2], GetRValue(expected));
  context->Unmap(staging.get(), 0);
  Require(colored, "imported WGC window did not contain the test pattern");
}

void TestWgc(ID3D11Device* device, ID3D11Device1* consumer) {
  Window window(WS_EX_APPWINDOW);
  WgcSource source(device, 32);
  source.SelectWindow(window.get());
  Require(source.SingleWindow() && source.Poll() == S_FALSE && !source.Capturing(),
          "window capture was active before visible policy");
  source.SetVisibility(LUME_DIRECT_VIS_FOCUS);
  auto original = AwaitFrame(source, 256, 128);
  CheckWindowPixel(consumer, original.frame, kOriginalColor);
  std::cout << "WGC window: imported the original 256x128 texture and verified the test pattern\n";
  source.SetVisibility(LUME_DIRECT_VIS_HIDDEN);
  for (int i = 0; i < 10; ++i)
    Require(source.Poll() == S_FALSE && !source.Capturing(), "hidden tile retained a WGC session");
  Require(source.tile().Stats().paused && source.tile().Stats().pending == 0 &&
          source.tile().Stats().consumed == 1, "hide did not drain pending frames safely");
  CheckWindowPixel(consumer, original.frame, kOriginalColor);
  std::cout << "WGC hide: capture stopped and checked-out texture remained readable\n";

  source.SetVisibility(LUME_DIRECT_VIS_PERIPHERAL);
  auto restored = AwaitFrame(source, 256, 128);
  Require(restored.frame.frame_seq > original.frame.frame_seq, "resume sent an old capture");
  CheckWindowPixel(consumer, restored.frame, kOriginalColor);
  VerifyRelease(source.tile(), restored.frame, restored.token);
  std::cout << "WGC resume: received a fresh 256x128 frame\n";

  test_color = kResizedColor;
  Require(SetWindowPos(window.get(), nullptr, 0, 0, 384, 192,
                       SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE) != FALSE, "could not resize the test window");
  InvalidateRect(window.get(), nullptr, TRUE);
  auto resized = AwaitFrame(source, 384, 192);
  CheckWindowPixel(consumer, resized.frame, kResizedColor);
  CheckWindowPixel(consumer, original.frame, kOriginalColor);
  std::cout << "WGC resize: verified the new 384x192 frame and the previous lease\n";
  VerifyRelease(source.tile(), resized.frame, resized.token);
  VerifyRelease(source.tile(), original.frame, original.token);
  window.Close();
  Require(source.Poll() == DXGI_ERROR_ACCESS_LOST && !source.Capturing() &&
          source.tile().Stats().in_flight == 0, "closing a window did not terminate its tile");

  const HMONITOR monitor = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO bounds{sizeof(bounds)};
  Require(GetMonitorInfoW(monitor, &bounds) != FALSE, "could not find monitor bounds");
  WgcSource display(device, 33);
  display.SelectMonitor(monitor);
  display.SetVisibility(LUME_DIRECT_VIS_FOCUS);
  auto captured = AwaitFrame(display, static_cast<UINT>(bounds.rcMonitor.right - bounds.rcMonitor.left),
                             static_cast<UINT>(bounds.rcMonitor.bottom - bounds.rcMonitor.top));
  Require(!display.SingleWindow() && static_cast<bool>(OpenFrame(consumer, captured.frame)),
          "monitor was not captured as its own source");
  VerifyRelease(display.tile(), captured.frame, captured.token);
  display.SetVisibility(LUME_DIRECT_VIS_HIDDEN);
  Require(display.tile().Stats().in_flight == 0 && !display.Capturing(), "monitor session leaked frames");
  std::cout << "WGC live capture: PASS (window closed, monitor imported, all tested NT handles closed)\n";
}

void TestSpecialWindowSelection() {
  Window window(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE);
  using winrt::Windows::Graphics::Capture::GraphicsCaptureItem;
  const auto factory = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
  GraphicsCaptureItem item{nullptr};
  const HRESULT result = factory->CreateForWindow(window.get(), winrt::guid_of<GraphicsCaptureItem>(),
                                                   winrt::put_abi(item));
  if (FAILED(result)) {
    std::cout << "WGC special window: CreateForWindow (target selection) rejected, HRESULT=0x"
              << std::hex << static_cast<unsigned>(result) << std::dec << '\n';
    return;
  }
  Require(static_cast<bool>(item), "CreateForWindow returned no capture item for the special window");
  std::cout << "WGC special window: CreateForWindow (target selection) accepted\n";
}

bool HasActiveInputDesktop() {
  USEROBJECTFLAGS station{};
  BOOL receives_input = FALSE;
  return GetUserObjectInformationW(GetProcessWindowStation(), UOI_FLAGS, &station, sizeof(station), nullptr) &&
         (station.dwFlags & WSF_VISIBLE) != 0 &&
         GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_IO,
                                   &receives_input, sizeof(receives_input), nullptr) && receives_input;
}

void RunTests() {
  const WinrtApartment apartment;
  const auto adapter = SelectHardware();
  DXGI_ADAPTER_DESC1 name{};
  winrt::check_hresult(adapter->GetDesc1(&name));
  std::wcout << L"D3D11 adapter: " << name.Description << L'\n';
  const auto producer = MakeDevice(adapter.get());
  const auto consumer = MakeDevice(adapter.get()).as<ID3D11Device1>();
  TestFrameIngress(producer.get(), consumer.get());
  TestWgc(producer.get(), consumer.get());
  TestSpecialWindowSelection();
}

}  // namespace

int main() {
  try {
    std::cout << std::unitbuf;
    std::wcout << std::unitbuf;
    if (!HasActiveInputDesktop()) {
      std::cout << "WGC live capture: SKIP (no active interactive desktop)\n";
      return 0;
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    RunTests();
    return 0;
  } catch (const winrt::hresult_error& error) {
    std::cerr << "WinRT or DXGI error 0x" << std::hex << static_cast<unsigned>(error.code().value) << '\n';
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
  }
  return 1;
}
