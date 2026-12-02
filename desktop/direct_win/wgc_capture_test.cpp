// SPDX-License-Identifier: GPL-3.0-only
#include "wgc_capture.h"

#include <d3d11_1.h>
#include <dxgi1_2.h>

#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {
using namespace lume::direct_win;
using namespace std::chrono_literals;

void Require(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}

winrt::com_ptr<IDXGIAdapter1> SelectHardware() {
  winrt::com_ptr<IDXGIFactory1> factory;
  winrt::check_hresult(CreateDXGIFactory1(__uuidof(IDXGIFactory1), factory.put_void()));
  winrt::com_ptr<IDXGIAdapter1> first;
  for (UINT i = 0; ; ++i) {
    winrt::com_ptr<IDXGIAdapter1> adapter;
    const auto result = factory->EnumAdapters1(i, adapter.put());
    if (result == DXGI_ERROR_NOT_FOUND) break;
    winrt::check_hresult(result);
    DXGI_ADAPTER_DESC1 info{};
    winrt::check_hresult(adapter->GetDesc1(&info));
    if (info.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
    if (info.VendorId == 0x10de) return adapter;
    if (!first) first = adapter;
  }
  Require(static_cast<bool>(first), "a real D3D11 adapter is required");
  return first;
}

winrt::com_ptr<ID3D11Device> MakeDevice(IDXGIAdapter1* adapter) {
  winrt::com_ptr<ID3D11Device> device;
  winrt::check_hresult(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
      D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, nullptr));
  return device;
}

HANDLE HandleOf(const LumeFrameDescriptor& descriptor) {
  return reinterpret_cast<HANDLE>(static_cast<intptr_t>(descriptor.native_handle));
}

winrt::com_ptr<ID3D11Texture2D> OpenFrame(ID3D11Device1* consumer, const LumeFrameDescriptor& descriptor) {
  Require(descriptor.handle_kind == LUME_HANDLE_DXGI_SHARED && descriptor.format == LUME_FMT_BGRA8 &&
          descriptor.stride[0] == descriptor.width * 4u &&
          descriptor.decode_done_ts_us >= descriptor.capture_ts_us, "invalid Contract 1 descriptor");
  winrt::com_ptr<ID3D11Texture2D> texture;
  winrt::check_hresult(consumer->OpenSharedResource1(HandleOf(descriptor), __uuidof(ID3D11Texture2D),
                                                   texture.put_void()));
  D3D11_TEXTURE2D_DESC native{};
  texture->GetDesc(&native);
  Require(native.Width == descriptor.width && native.Height == descriptor.height,
          "imported texture dimensions differ from FrameIngress");
  return texture;
}

void RequireClosed(HANDLE handle) {
  DWORD flags = 0;
  Require(!GetHandleInformation(handle, &flags) && GetLastError() == ERROR_INVALID_HANDLE,
          "a retired frame still owns a valid NT handle");
}

struct SharedTexture {
  winrt::com_ptr<ID3D11Texture2D> texture;
  winrt::handle handle;
};

SharedTexture MakeTexture(ID3D11Device* device, UINT width, UINT height) {
  D3D11_TEXTURE2D_DESC info{};
  info.Width = width;
  info.Height = height;
  info.MipLevels = 1;
  info.ArraySize = 1;
  info.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  info.SampleDesc.Count = 1;
  info.Usage = D3D11_USAGE_DEFAULT;
  info.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
  info.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
  SharedTexture texture;
  winrt::check_hresult(device->CreateTexture2D(&info, nullptr, texture.texture.put()));
  winrt::check_hresult(texture.texture.as<IDXGIResource1>()->CreateSharedHandle(
      nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, texture.handle.put()));
  return texture;
}

void StressFrameIngress(ID3D11Device* device, ID3D11Device1* consumer) {
  auto backing = MakeTexture(device, 1920, 1080);
  DxgiTile tile(31);
  Require(tile.SubmitShared(backing.texture.get(), backing.handle.get(), 0) == LUME_POOL_ERR_PAUSED,
          "a hidden tile accepted a texture");
  tile.SetVisibility(LUME_DIRECT_VIS_FOCUS);
  LumeFrameDescriptor frames[3]{};
  LumeFrameToken tokens[3]{};
  for (int i = 0; i < 2; ++i) {
    Require(tile.SubmitShared(backing.texture.get(), backing.handle.get(), 0) == LUME_POOL_OK &&
            tile.ConsumeLatest(&frames[i], &tokens[i]) == LUME_POOL_OK, "could not hold consumer frames");
  }
  DWORD before = 0;
  Require(GetProcessHandleCount(GetCurrentProcess(), &before) != FALSE, "could not count native handles");
  constexpr uint64_t burst = 4096;
  const auto started = std::chrono::steady_clock::now();
  for (uint64_t i = 0; i < burst; ++i) {
    Require(tile.SubmitShared(backing.texture.get(), backing.handle.get(), 0) == LUME_POOL_OK,
            "could not replace the pending texture while two were consumed");
    Require(tile.Stats().in_flight == 3, "FrameIngress exceeded its texture budget");
  }
  const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
  DWORD after = 0;
  Require(GetProcessHandleCount(GetCurrentProcess(), &after) != FALSE && after == before + 1,
          "the replaced pending frames left extra native handles");
  const auto busy = tile.Stats();
  Require(busy.superseded_total == burst - 1 && busy.pending == 1 &&
          tile.ConsumeLatest(&frames[2], &tokens[2]) == LUME_POOL_OK && frames[2].frame_seq == burst + 2,
          "the consumer did not receive the newest frame");
  Require(tile.SubmitShared(backing.texture.get(), backing.handle.get(), 0) == LUME_POOL_ERR_FULL,
          "a fourth held frame exceeded the limit");
  Require(static_cast<bool>(OpenFrame(consumer, frames[2])), "consumer could not open the newest handle");
  for (int i = 0; i < 3; ++i) {
    Require(tile.Release(tokens[i]) == LUME_POOL_OK &&
            tile.Release(tokens[i]) == LUME_POOL_ERR_INVALID_TOKEN, "release token was reusable");
    RequireClosed(HandleOf(frames[i]));
  }
  const auto stats = tile.Stats();
  Require(stats.in_flight == 0 && stats.submitted_total == stats.released_total,
          "a shared frame was left outstanding");
  DWORD flags = 0;
  Require(GetHandleInformation(backing.handle.get(), &flags) != FALSE,
          "the producer's original handle was closed by a consumer release");
  std::cout << "DXGI FrameIngress: " << burst << " submissions in " << seconds
            << " s, " << busy.superseded_total << " superseded, peak 3, zero outstanding leases\n";
}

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
  Window() {
    std::promise<HWND> ready;
    auto handle = ready.get_future();
    ui_thread_ = std::thread([ready = std::move(ready)]() mutable {
      try {
        ready.set_value(Create());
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
  static HWND Create() {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW info{};
    info.cbSize = sizeof(info);
    info.hInstance = instance;
    info.lpfnWndProc = WindowProc;
    info.lpszClassName = L"LumeDirectWinSelfTest";
    Require(RegisterClassExW(&info) != 0, "could not register the test capture window");
    const HWND window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, info.lpszClassName,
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

void ReleaseCapture(DxgiTile& tile, const CheckedOut& captured) {
  const HANDLE published = HandleOf(captured.frame);
  winrt::handle identity;
  Require(DuplicateHandle(GetCurrentProcess(), published, GetCurrentProcess(), identity.put(),
                          0, FALSE, DUPLICATE_SAME_ACCESS) != FALSE, "capture handle was not valid");
  Require(CompareObjectHandles(published, identity.get()) != FALSE, "could not compare capture handle");
  Require(tile.Release(captured.token) == LUME_POOL_OK, "could not retire a WGC lease");
  // WGC runs asynchronously and Windows can immediately recycle the numeric
  // handle value for an unrelated kernel object.
  Require(!CompareObjectHandles(published, identity.get()), "retired WGC handle still refers to its texture");
}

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
  Window window;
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
  ReleaseCapture(source.tile(), restored);
  std::cout << "WGC resume: received a fresh 256x128 frame\n";

  test_color = kResizedColor;
  Require(SetWindowPos(window.get(), nullptr, 0, 0, 384, 192,
                       SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE) != FALSE, "could not resize the test window");
  InvalidateRect(window.get(), nullptr, TRUE);
  auto resized = AwaitFrame(source, 384, 192);
  CheckWindowPixel(consumer, resized.frame, kResizedColor);
  CheckWindowPixel(consumer, original.frame, kOriginalColor);
  std::cout << "WGC resize: verified the new 384x192 frame and the previous lease\n";
  ReleaseCapture(source.tile(), resized);
  ReleaseCapture(source.tile(), original);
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
  ReleaseCapture(display.tile(), captured);
  display.SetVisibility(LUME_DIRECT_VIS_HIDDEN);
  Require(display.tile().Stats().in_flight == 0 && !display.Capturing(), "monitor session leaked frames");
  std::cout << "WGC: window pixels verified, hide stopped capture, resume and resize produced fresh frames,"
               " monitor imported, all tested NT handles closed\n";
}

struct WinrtApartment {
  WinrtApartment() { winrt::init_apartment(); }
  ~WinrtApartment() { winrt::uninit_apartment(); }
};

void RunTests() {
  const WinrtApartment apartment;
  const auto adapter = SelectHardware();
  DXGI_ADAPTER_DESC1 name{};
  winrt::check_hresult(adapter->GetDesc1(&name));
  std::wcout << L"D3D11 adapter: " << name.Description << L'\n';
  const auto producer = MakeDevice(adapter.get());
  const auto consumer = MakeDevice(adapter.get()).as<ID3D11Device1>();
  StressFrameIngress(producer.get(), consumer.get());
  TestWgc(producer.get(), consumer.get());
}

}  // namespace

int main() {
  try {
    std::cout << std::unitbuf;
    std::wcout << std::unitbuf;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    RunTests();
    std::cout << "Direct capture self-test passed\n";
    return 0;
  } catch (const winrt::hresult_error& error) {
    std::cerr << "WinRT or DXGI error 0x" << std::hex << static_cast<unsigned>(error.code().value) << '\n';
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
  }
  return 1;
}
