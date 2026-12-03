// SPDX-License-Identifier: GPL-3.0-only
#include "wgc_capture.h"

#include <dxgi1_2.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <algorithm>
#include <chrono>
#include <stdexcept>

namespace lume::direct_win {
namespace {

namespace Graphics = winrt::Windows::Graphics;
using Direct3DSurfaceAccess = ::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess;
constexpr auto kCaptureFormat = Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized;

template <class Object>
void Close(Object& object) noexcept {
  if (!object) return;
  try {
    object.Close();
  } catch (const winrt::hresult_error&) {
    // The capture target can close first. Release the COM reference either way.
  }
  object = nullptr;
}

bool ValidVisibility(LumeDirectVisibility visibility) {
  return visibility == LUME_DIRECT_VIS_FOCUS || visibility == LUME_DIRECT_VIS_PERIPHERAL ||
         visibility == LUME_DIRECT_VIS_HIDDEN;
}

uint64_t MonotonicMicros() {
  using namespace std::chrono;
  return static_cast<uint64_t>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

}  // namespace

DxgiTile::DxgiTile(uint32_t tile_id) : tile_id_(tile_id) {
  if (!tile_id) throw std::invalid_argument("tile ID must be nonzero");
  if (lume_frame_pool_create(tile_id, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool_) != LUME_POOL_OK)
    throw std::runtime_error("could not create FrameIngress pool");
  lume_frame_pool_pause(pool_, nullptr);
}

DxgiTile::~DxgiTile() { lume_frame_pool_destroy(pool_); }

void DxgiTile::Lease::Reset() noexcept {
  if (handle && CloseHandle(handle.detach())) ++counts.closed;
  texture = nullptr;
  Close(capture);
}

void DxgiTile::Retire(void* ctx, uint64_t) noexcept { static_cast<Lease*>(ctx)->Reset(); }

void DxgiTile::SetVisibility(LumeDirectVisibility visibility) {
  if (!ValidVisibility(visibility)) throw std::invalid_argument("invalid capture visibility");
  const bool hidden = visibility == LUME_DIRECT_VIS_HIDDEN;
  std::lock_guard lock(mutex_);
  if (hidden == lume_frame_pool_is_paused(pool_)) return;
  if (hidden) lume_frame_pool_pause(pool_, nullptr);
  else lume_frame_pool_resume(pool_);
}

void DxgiTile::Drain() {
  std::lock_guard lock(mutex_);
  lume_frame_pool_drain(pool_, nullptr);
}

LumePoolStatus DxgiTile::SubmitShared(ID3D11Texture2D* texture, HANDLE handle, uint64_t capture_us) {
  return Submit(texture, handle, capture_us, nullptr);
}

LumePoolStatus DxgiTile::Submit(ID3D11Texture2D* texture, HANDLE handle, uint64_t capture_us,
                               const CaptureFrame& capture) {
  if (!texture || !handle || handle == INVALID_HANDLE_VALUE) return LUME_POOL_ERR_INVALID_ARG;
  D3D11_TEXTURE2D_DESC native{};
  texture->GetDesc(&native);
  if (capture) {
    const auto content = capture.ContentSize();
    if (content.Width <= 0 || content.Height <= 0 ||
        static_cast<UINT>(content.Width) != native.Width || static_cast<UINT>(content.Height) != native.Height)
      return LUME_POOL_ERR_INVALID_ARG;
  }
  LumePixelFormat format;
  switch (native.Format) {
    case DXGI_FORMAT_B8G8R8A8_UNORM: format = LUME_FMT_BGRA8; break;
    case DXGI_FORMAT_R8G8B8A8_UNORM: format = LUME_FMT_RGBA8; break;
    default: return LUME_POOL_ERR_INVALID_ARG;
  }
  if (!(native.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE) ||
      native.SampleDesc.Count != 1 || native.ArraySize != 1 ||
      !native.Width || !native.Height || native.Width > UINT32_MAX / 4u)
    return LUME_POOL_ERR_INVALID_ARG;

  std::lock_guard lock(mutex_);
  if (!lume_frame_pool_is_paused(pool_) &&
      (width_ != native.Width || height_ != native.Height || format_ != format)) {
    lume_frame_pool_drain(pool_, nullptr);
    width_ = native.Width;
    height_ = native.Height;
    format_ = format;
  }
  LumeFrameToken reservation = LUME_FRAME_TOKEN_INVALID;
  auto status = lume_frame_pool_acquire(pool_, &reservation);
  if (status != LUME_POOL_OK) return status;

  auto lease = std::find_if(leases_.begin(), leases_.end(),
                            [](const Lease& item) { return !item.handle; });
  if (lease == leases_.end()) {
    lume_frame_pool_cancel_acquire(pool_, reservation);
    return LUME_POOL_ERR_FULL;
  }
  if (!DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), lease->handle.put(),
                       0, FALSE, DUPLICATE_SAME_ACCESS)) {
    lume_frame_pool_cancel_acquire(pool_, reservation);
    return LUME_POOL_ERR_INVALID_ARG;
  }
  ++lease->counts.opened;
  lease->texture.copy_from(texture);
  lease->capture = capture;
  const auto ready_us = MonotonicMicros();
  LumeFrameDescriptor descriptor{};
  descriptor.tile_id = tile_id_;
  descriptor.frame_seq = ++sequence_;
  descriptor.capture_ts_us = capture_us ? capture_us : ready_us;
  descriptor.decode_done_ts_us = (std::max)(descriptor.capture_ts_us, ready_us);
  descriptor.width = width_;
  descriptor.height = height_;
  // DXGI import takes its actual GPU row pitch from the resource itself.
  descriptor.stride[0] = 4u * width_;
  descriptor.format = format_;
  descriptor.handle_kind = LUME_HANDLE_DXGI_SHARED;
  descriptor.native_handle = reinterpret_cast<intptr_t>(lease->handle.get());
  descriptor.release_cb = Retire;
  descriptor.release_ctx = &*lease;
  status = lume_frame_pool_submit(pool_, reservation, &descriptor);
  if (status != LUME_POOL_OK) {
    lease->capture = nullptr;  // The caller still owns the unsubmitted capture frame.
    lease->Reset();
    lume_frame_pool_cancel_acquire(pool_, reservation);
  }
  return status;
}

LumePoolStatus DxgiTile::ConsumeLatest(LumeFrameDescriptor* descriptor, LumeFrameToken* token) {
  std::lock_guard lock(mutex_);
  return lume_frame_pool_consume_latest(pool_, descriptor, token);
}

LumePoolStatus DxgiTile::Release(LumeFrameToken token) {
  std::lock_guard lock(mutex_);
  return lume_frame_pool_release(pool_, token);
}

LumeFramePoolStats DxgiTile::Stats() const {
  LumeFramePoolStats stats{};
  std::lock_guard lock(mutex_);
  lume_frame_pool_get_stats(pool_, &stats);
  return stats;
}

NtHandleStats DxgiTile::Handles() const {
  std::lock_guard lock(mutex_);
  NtHandleStats stats;
  for (const auto& lease : leases_) {
    stats.opened += lease.counts.opened;
    stats.closed += lease.counts.closed;
  }
  return stats;
}

WgcSource::WgcSource(ID3D11Device* device, uint32_t tile_id,
                     winrt::Windows::Foundation::TimeSpan min_interval)
    : tile_(tile_id), min_interval_(min_interval) {
  if (!device) throw std::invalid_argument("WGC requires a D3D11 device");
  frame_ready_->attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
  winrt::check_bool(static_cast<bool>(*frame_ready_));
  winrt::com_ptr<IDXGIDevice> dxgi;
  winrt::check_hresult(device->QueryInterface(__uuidof(IDXGIDevice), dxgi.put_void()));
  winrt::com_ptr<::IInspectable> native;
  winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi.get(), native.put()));
  device_ = native.as<Graphics::DirectX::Direct3D11::IDirect3DDevice>();
}

WgcSource::~WgcSource() {
  on_close_.revoke();
  Stop();
}

void WgcSource::SelectWindow(HWND window) {
  if (!window || !IsWindow(window)) winrt::throw_hresult(E_INVALIDARG);
  auto factory = winrt::get_activation_factory<CaptureItem, IGraphicsCaptureItemInterop>();
  CaptureItem item{nullptr};
  winrt::check_hresult(factory->CreateForWindow(window, winrt::guid_of<CaptureItem>(), winrt::put_abi(item)));
  SetTarget(std::move(item), window);
}

void WgcSource::SelectMonitor(HMONITOR monitor) {
  if (!monitor) winrt::throw_hresult(E_INVALIDARG);
  auto factory = winrt::get_activation_factory<CaptureItem, IGraphicsCaptureItemInterop>();
  CaptureItem item{nullptr};
  winrt::check_hresult(factory->CreateForMonitor(monitor, winrt::guid_of<CaptureItem>(), winrt::put_abi(item)));
  SetTarget(std::move(item), nullptr);
}

void WgcSource::SetTarget(CaptureItem item, HWND window) {
  if (item_) winrt::throw_hresult(E_ILLEGAL_METHOD_CALL);
  on_close_ = item.Closed(winrt::auto_revoke,
      [flag = closed_, ready = frame_ready_](const auto&, const auto&) noexcept {
        flag->store(true);
        SetEvent(ready->get());
      });
  item_ = std::move(item);
  window_ = window;
}

void WgcSource::SetVisibility(LumeDirectVisibility visibility) {
  if (!ValidVisibility(visibility)) throw std::invalid_argument("invalid capture visibility");
  visibility_ = visibility;
  if (visibility == LUME_DIRECT_VIS_HIDDEN) {
    tile_.SetVisibility(visibility);
    Stop();
  }
}

void WgcSource::Start(Graphics::SizeInt32 size) {
  if (size.Width <= 0 || size.Height <= 0) winrt::throw_hresult(E_INVALIDARG);
  size_ = size;
  pool_ = CapturePool::CreateFreeThreaded(device_, kCaptureFormat, kCaptureBuffers, size_);
  on_frame_ = pool_.FrameArrived(winrt::auto_revoke,
      [ready = frame_ready_](const auto&, const auto&) noexcept { SetEvent(ready->get()); });
  session_ = pool_.CreateCaptureSession(item_);
  session_.IsCursorCaptureEnabled(false);
  next_capture_.reset();
  if (min_interval_.count() > 0) {
    if (auto pacing = session_.try_as<Graphics::Capture::IGraphicsCaptureSession5>()) {
      pacing.MinUpdateInterval(min_interval_);
    } else {
      next_capture_.emplace();
    }
  }
  session_.StartCapture();
  tile_.SetVisibility(visibility_);
}

void WgcSource::Stop() noexcept {
  on_frame_.revoke();
  Close(session_);
  Close(pool_);
  for (auto& exported : exports_) {
    if (exported.handle && CloseHandle(exported.handle.detach())) ++stats_.exports.closed;
    exported.identity = nullptr;
  }
}

void WgcSource::WaitForFrame(DWORD timeout_ms) const {
  if (WaitForSingleObject(frame_ready_->get(), timeout_ms) == WAIT_FAILED) winrt::throw_last_error();
}

HANDLE WgcSource::Export(ID3D11Texture2D* texture) {
  winrt::com_ptr<IUnknown> identity;
  winrt::check_hresult(texture->QueryInterface(__uuidof(IUnknown), identity.put_void()));
  auto vacancy = exports_.end();
  for (auto slot = exports_.begin(); slot != exports_.end(); ++slot) {
    if (slot->identity.get() == identity.get()) return slot->handle.get();
    if (!slot->identity && vacancy == exports_.end()) vacancy = slot;
  }
  if (vacancy == exports_.end()) winrt::throw_hresult(E_UNEXPECTED);
  winrt::com_ptr<IDXGIResource1> resource;
  winrt::check_hresult(texture->QueryInterface(__uuidof(IDXGIResource1), resource.put_void()));
  winrt::check_hresult(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ,
                                                     nullptr, vacancy->handle.put()));
  vacancy->identity = std::move(identity);
  ++stats_.exports.opened;
  return vacancy->handle.get();
}

HRESULT WgcSource::Poll() {
  if (!item_) return E_ILLEGAL_METHOD_CALL;
  const bool lost = closed_->load() || (window_ && !IsWindow(window_));
  if (lost) {
    closed_->store(true);
    // Detach the target notification before closing its session.
    on_close_.revoke();
  }
  if (lost || visibility_ == LUME_DIRECT_VIS_HIDDEN ||
      (window_ && (IsIconic(window_) || !IsWindowVisible(window_)))) {
    tile_.SetVisibility(LUME_DIRECT_VIS_HIDDEN);
    Stop();
    return lost ? DXGI_ERROR_ACCESS_LOST : S_FALSE;
  }
  Graphics::Capture::Direct3D11CaptureFrame frame{nullptr};
  try {
    if (!session_) Start(item_.Size());
    for (int i = 0; i < kCaptureBuffers; ++i) {
      auto next = pool_.TryGetNextFrame();
      if (!next) break;
      if (frame) ++stats_.discarded_frames;
      Close(frame);
      frame = std::move(next);
    }
    if (!frame) return S_FALSE;
    const auto actual = frame.ContentSize();
    if (actual.Width != size_.Width || actual.Height != size_.Height) {
      ++stats_.discarded_frames;
      Close(frame);
      tile_.Drain();
      // Start a fresh pool so resized static windows get an initial frame,
      // and checked-out leases retain surfaces from the previous generation.
      Stop();
      if (actual.Width <= 0 || actual.Height <= 0) return S_FALSE;
      Start(actual);
      return S_FALSE;
    }

    const auto timestamp = frame.SystemRelativeTime();
    if (next_capture_ && timestamp < *next_capture_) {
      ++stats_.paced_frames;
      Close(frame);
      return S_FALSE;
    }
    auto access = frame.Surface().as<Direct3DSurfaceAccess>();
    winrt::com_ptr<ID3D11Texture2D> texture;
    winrt::check_hresult(access->GetInterface(__uuidof(ID3D11Texture2D), texture.put_void()));
    const auto captured = std::chrono::duration_cast<std::chrono::microseconds>(timestamp).count();
    if (captured <= 0) winrt::throw_hresult(E_UNEXPECTED);
    const auto status = tile_.Submit(texture.get(), Export(texture.get()), static_cast<uint64_t>(captured), frame);
    if (status == LUME_POOL_OK) {
      if (next_capture_) *next_capture_ = timestamp + min_interval_;
      return S_OK;  // The lease keeps the source buffer pinned.
    }
    ++stats_.discarded_frames;
    Close(frame);
    return status == LUME_POOL_ERR_FULL || status == LUME_POOL_ERR_PAUSED ? S_FALSE : E_FAIL;
  } catch (const winrt::hresult_error& error) {
    Close(frame);
    tile_.SetVisibility(LUME_DIRECT_VIS_HIDDEN);
    Stop();
    return error.code();
  }
}

}  // namespace lume::direct_win
