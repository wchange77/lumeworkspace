// SPDX-License-Identifier: GPL-3.0-only
#include "capture_validation.h"

#include <iostream>

namespace lume::direct_win {

void TestFrameIngress(ID3D11Device* device, ID3D11Device1* consumer) {
  D3D11_TEXTURE2D_DESC info{};
  info.Width = 64;
  info.Height = 64;
  info.MipLevels = 1;
  info.ArraySize = 1;
  info.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  info.SampleDesc.Count = 1;
  info.Usage = D3D11_USAGE_DEFAULT;
  info.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
  info.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
  winrt::com_ptr<ID3D11Texture2D> backing;
  winrt::check_hresult(device->CreateTexture2D(&info, nullptr, backing.put()));
  winrt::handle shared;
  winrt::check_hresult(backing.as<IDXGIResource1>()->CreateSharedHandle(
      nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, shared.put()));
  DxgiTile tile(31);
  Require(tile.SubmitShared(backing.get(), shared.get(), 0) == LUME_POOL_ERR_PAUSED,
          "a hidden tile accepted a texture");
  tile.SetVisibility(LUME_DIRECT_VIS_FOCUS);
  LumeFrameDescriptor frames[3]{};
  LumeFrameToken tokens[3]{};
  for (int i = 0; i < 2; ++i) {
    Require(tile.SubmitShared(backing.get(), shared.get(), 0) == LUME_POOL_OK &&
            tile.ConsumeLatest(&frames[i], &tokens[i]) == LUME_POOL_OK, "could not hold consumer frames");
    const auto handles = tile.Handles();
    Require(handles.opened == static_cast<uint64_t>(i + 1) && handles.closed == 0,
            "lease did not own exactly one NT handle");
  }
  constexpr uint64_t burst = 4096;
  for (uint64_t i = 0; i < burst; ++i) {
    Require(tile.SubmitShared(backing.get(), shared.get(), 0) == LUME_POOL_OK,
            "could not replace the pending texture while two were consumed");
    Require(tile.Stats().in_flight == 3, "FrameIngress exceeded its texture budget");
  }
  const auto busy = tile.Stats();
  const auto held = tile.Handles();
  Require(held.opened == burst + 2 && held.closed == burst - 1, "the pending frames left extra NT handles");
  Require(busy.superseded_total == burst - 1 && busy.pending == 1 &&
          tile.ConsumeLatest(&frames[2], &tokens[2]) == LUME_POOL_OK && frames[2].frame_seq == burst + 2,
          "the consumer did not receive the newest frame");
  Require(tile.SubmitShared(backing.get(), shared.get(), 0) == LUME_POOL_ERR_FULL,
          "a fourth held frame exceeded the limit");
  Require(static_cast<bool>(OpenFrame(consumer, frames[2])), "consumer could not open the newest handle");
  for (int i = 0; i < 3; ++i) {
    VerifyRelease(tile, frames[i], tokens[i]);
    Require(tile.Release(tokens[i]) == LUME_POOL_ERR_INVALID_TOKEN, "release token was reusable");
  }
  const auto stats = tile.Stats();
  Require(stats.in_flight == 0 && stats.submitted_total == burst + 2 &&
          stats.submitted_total == stats.released_total && stats.dropped_full_total == 1,
          "FrameIngress did not retire every accepted frame exactly once");
  const auto handles = tile.Handles();
  Require(handles.opened == stats.submitted_total && handles.closed == handles.opened,
          "FrameIngress leaked native handles");
  winrt::check_bool(CloseHandle(shared.detach()));
  std::cout << "Contract 1: submitted=" << stats.submitted_total << " released=" << stats.released_total
            << " superseded=" << busy.superseded_total << " peak_in_flight=3 nt_handles_leaked=0\n";
}

}  // namespace lume::direct_win
