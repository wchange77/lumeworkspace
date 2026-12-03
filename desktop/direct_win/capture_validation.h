// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "wgc_capture.h"

#include <d3d11_1.h>
#include <dxgi1_6.h>

#include <stdexcept>

namespace lume::direct_win {

inline void Require(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}

inline winrt::com_ptr<IDXGIAdapter1> SelectHardware() {
  winrt::com_ptr<IDXGIFactory6> factory;
  winrt::check_hresult(CreateDXGIFactory1(__uuidof(IDXGIFactory6), factory.put_void()));
  for (UINT i = 0; ; ++i) {
    winrt::com_ptr<IDXGIAdapter1> adapter;
    const auto result = factory->EnumAdapterByGpuPreference(
        i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, __uuidof(IDXGIAdapter1), adapter.put_void());
    if (result == DXGI_ERROR_NOT_FOUND) throw std::runtime_error("a real D3D11 adapter is required");
    winrt::check_hresult(result);
    DXGI_ADAPTER_DESC1 info{};
    winrt::check_hresult(adapter->GetDesc1(&info));
    if (!(info.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) return adapter;
  }
}

inline winrt::com_ptr<ID3D11Device> MakeDevice(IDXGIAdapter1* adapter) {
  winrt::com_ptr<ID3D11Device> device;
  winrt::check_hresult(D3D11CreateDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_WARP,
      nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
      device.put(), nullptr, nullptr));
  return device;
}

inline HANDLE HandleOf(const LumeFrameDescriptor& descriptor) {
  return reinterpret_cast<HANDLE>(static_cast<intptr_t>(descriptor.native_handle));
}

inline winrt::com_ptr<ID3D11Texture2D> OpenFrame(ID3D11Device1* consumer,
                                              const LumeFrameDescriptor& descriptor) {
  Require(descriptor.handle_kind == LUME_HANDLE_DXGI_SHARED && descriptor.format == LUME_FMT_BGRA8 &&
          descriptor.stride[0] == descriptor.width * 4u &&
          descriptor.decode_done_ts_us >= descriptor.capture_ts_us, "invalid Contract 1 descriptor");
  winrt::com_ptr<ID3D11Texture2D> texture;
  winrt::check_hresult(consumer->OpenSharedResource1(HandleOf(descriptor), __uuidof(ID3D11Texture2D),
                                                   texture.put_void()));
  D3D11_TEXTURE2D_DESC native{};
  texture->GetDesc(&native);
  Require(native.Width == descriptor.width && native.Height == descriptor.height &&
          native.Format == DXGI_FORMAT_B8G8R8A8_UNORM, "imported texture differs from FrameIngress");
  return texture;
}

inline void VerifyRelease(DxgiTile& tile, const LumeFrameDescriptor& frame, LumeFrameToken token) {
  const HANDLE published = HandleOf(frame);
  winrt::handle identity;
  winrt::check_bool(DuplicateHandle(GetCurrentProcess(), published, GetCurrentProcess(), identity.put(),
                                   0, FALSE, DUPLICATE_SAME_ACCESS));
  winrt::check_bool(CompareObjectHandles(published, identity.get()));
  Require(tile.Release(token) == LUME_POOL_OK, "could not retire a DXGI lease");
  // The capture thread can recycle the numeric handle for a different object.
  Require(!CompareObjectHandles(published, identity.get()), "retired NT handle still refers to its texture");
}

struct WinrtApartment {
  WinrtApartment() { winrt::init_apartment(); }
  ~WinrtApartment() { winrt::uninit_apartment(); }
};

void TestFrameIngress(ID3D11Device* device, ID3D11Device1* consumer);

}  // namespace lume::direct_win
