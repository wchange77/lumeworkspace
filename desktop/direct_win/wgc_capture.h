// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "lume_direct_capture.h"

#include <windows.h>
#include <d3d11.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>

namespace lume::direct_win {

struct NtHandleStats {
  uint64_t opened = 0;
  uint64_t closed = 0;
};

struct WgcStats {
  uint64_t discarded_frames = 0;
  uint64_t paced_frames = 0;
  NtHandleStats exports;
};

class DxgiTile {
 public:
  explicit DxgiTile(uint32_t tile_id);
  ~DxgiTile();
  DxgiTile(const DxgiTile&) = delete;
  DxgiTile& operator=(const DxgiTile&) = delete;

  void SetVisibility(LumeDirectVisibility visibility);
  void Drain();

  // The caller supplies a texture and its existing NT handle. The published
  // frame owns a duplicate handle and a texture reference until release.
  LumePoolStatus SubmitShared(ID3D11Texture2D* texture, HANDLE handle, uint64_t capture_us);
  LumePoolStatus ConsumeLatest(LumeFrameDescriptor* descriptor, LumeFrameToken* token);
  LumePoolStatus Release(LumeFrameToken token);
  LumeFramePoolStats Stats() const;
  NtHandleStats Handles() const;

 private:
  friend class WgcSource;
  using CaptureFrame = winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame;

  struct Lease {
    winrt::com_ptr<ID3D11Texture2D> texture;
    winrt::handle handle;
    CaptureFrame capture{nullptr};
    NtHandleStats counts;
    void Reset() noexcept;
  };

  LumePoolStatus Submit(ID3D11Texture2D* texture, HANDLE handle, uint64_t capture_us,
                        const CaptureFrame& capture);
  static void Retire(void* ctx, uint64_t frame_seq) noexcept;

  const uint32_t tile_id_;
  mutable std::mutex mutex_;
  std::array<Lease, LUME_FRAME_POOL_MAX_IN_FLIGHT> leases_{};
  LumeFramePool* pool_ = nullptr;
  uint64_t sequence_ = 0;
  UINT width_ = 0, height_ = 0;
  LumePixelFormat format_ = LUME_FMT_BGRA8;
};

// Select one target per source. The creating thread drives control and Poll.
// Consumer threads can use tile() and must finish GPU use before Release.
class WgcSource {
 public:
  WgcSource(ID3D11Device* device, uint32_t tile_id,
            winrt::Windows::Foundation::TimeSpan min_interval = {});
  ~WgcSource();
  void SelectWindow(HWND window);
  void SelectMonitor(HMONITOR monitor);
  void SetVisibility(LumeDirectVisibility visibility);
  HRESULT Poll();
  // After the first Poll starts the session, wait for a frame or target closure.
  void WaitForFrame(DWORD timeout_ms) const;
  bool Capturing() const { return static_cast<bool>(session_); }
  bool SingleWindow() const { return window_ != nullptr; }
  bool Closed() const { return closed_->load() || (window_ && !IsWindow(window_)); }
  bool Minimized() const { return window_ && (IsIconic(window_) || !IsWindowVisible(window_)); }
  winrt::Windows::Graphics::SizeInt32 ContentSize() const { return size_; }
  DxgiTile& tile() { return tile_; }
  WgcStats Stats() const { return stats_; }

 private:
  using CaptureItem = winrt::Windows::Graphics::Capture::GraphicsCaptureItem;
  using CaptureSession = winrt::Windows::Graphics::Capture::GraphicsCaptureSession;
  using CapturePool = winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool;

  void SetTarget(CaptureItem item, HWND window);
  void Start(winrt::Windows::Graphics::SizeInt32 size);
  void Stop() noexcept;
  HANDLE Export(ID3D11Texture2D* texture);

  // Keep a spare capture buffer so Windows can produce a newer frame while
  // the three FrameIngress slots are occupied, including a replaceable pending slot.
  static constexpr int kCaptureBuffers = LUME_FRAME_POOL_MAX_IN_FLIGHT + 1;
  struct ExportedSurface {
    winrt::com_ptr<IUnknown> identity;
    winrt::handle handle;
  };

  DxgiTile tile_;
  winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice device_{nullptr};
  CaptureItem item_{nullptr};
  CaptureItem::Closed_revoker on_close_;
  std::shared_ptr<std::atomic<bool>> closed_ = std::make_shared<std::atomic<bool>>(false);
  std::shared_ptr<winrt::handle> frame_ready_ = std::make_shared<winrt::handle>();
  CapturePool pool_{nullptr};
  CapturePool::FrameArrived_revoker on_frame_;
  CaptureSession session_{nullptr};
  winrt::Windows::Graphics::SizeInt32 size_{};
  std::array<ExportedSurface, kCaptureBuffers> exports_{};
  HWND window_ = nullptr;
  LumeDirectVisibility visibility_ = LUME_DIRECT_VIS_HIDDEN;
  const winrt::Windows::Foundation::TimeSpan min_interval_;
  std::optional<winrt::Windows::Foundation::TimeSpan> next_capture_;
  WgcStats stats_;
};

}  // namespace lume::direct_win
