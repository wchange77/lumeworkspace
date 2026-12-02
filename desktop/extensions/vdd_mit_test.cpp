// SPDX-License-Identifier: GPL-3.0-only
#include "vdd_mit_win.h"

#include <cstdlib>
#include <iostream>
#include <vector>

#ifdef _WIN32
template class lume::mit_vdd::Backend<lume::mit_vdd::WindowsDevice>;
#endif

namespace {

using namespace lume::mit_vdd;

void Require(bool condition, const char* message) {
  if (!condition) {
    std::cerr << message << '\n';
    std::exit(1);
  }
}

#ifdef _WIN32
void TestPipeReply(int log_count, bool send_pong, DWORD timeout_ms, bool expected) {
  using crossdesk::pipe_deadline_detail::Handle;
  const auto name = LR"(\\.\pipe\LumeVddTest-)" + std::to_wstring(GetCurrentProcessId());
  const Handle server{CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_REJECT_REMOTE_CLIENTS, 1, 512, 512, 0, nullptr)};
  Require(server.value != INVALID_HANDLE_VALUE, "could not create the local test pipe");
  const Handle client{CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
      OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr)};
  Require(client.value != INVALID_HANDLE_VALUE, "could not open the local test pipe");
  Require(ConnectNamedPipe(server.value, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED,
          "could not connect the local test pipe");
  Require(!detail::IsDriverHost(client.value), "the test process was accepted as the VDD driver host");
  DWORD mode = PIPE_READMODE_MESSAGE;
  Require(SetNamedPipeHandleState(client.value, &mode, nullptr, nullptr) != FALSE,
          "could not set message mode on the test pipe");
  const Handle event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
  Require(event.value != nullptr, "could not create the test pipe event");
  const auto send = [&](std::string_view reply) {
    const auto length = static_cast<DWORD>(reply.size());
    DWORD written = 0;
    Require(WriteFile(server.value, reply.data(), length, &written, nullptr) && written == length,
            "could not write the test pipe reply");
  };
  for (int i = 0; i < log_count; ++i) send("[PIPE] Noise\n");
  if (send_pong) send("PONG");
  Require(detail::ReadPong(client.value, event.value, GetTickCount64() + timeout_ms) == expected,
          "driver heartbeat did not honor the message budget or read deadline");
}
#endif

struct TestDevice {
  std::optional<Status> ReadStatus() const { return status; }
  bool SetEnabled(bool enabled) {
    set_enabled.push_back(enabled);
    if (!enabled && !disable_allowed) return false;
    status = {enabled, enabled ? preset : 0};
    return true;
  }
  bool Request(std::wstring_view path, std::wstring_view command, Clock::time_point) {
    Require(IsDriverRequest(path, command), "unsafe driver request");
    commands.emplace_back(command);
    if (!pipe_available) return false;
    if (command != kPing) {
      const int count = command.back() - L'0';
      if (count == rejected_count) return false;
      if (applies) status.attached = count;
    }
    return true;
  }

  Status status{false, 0};
  int preset = 1;
  bool disable_allowed = true;
  int rejected_count = -1;
  bool pipe_available = true;
  bool applies = true;
  std::vector<bool> set_enabled;
  std::vector<std::wstring> commands;
};

}  // namespace

int main() {
#ifdef _WIN32
  TestPipeReply(1, true, 1000, true);
  TestPipeReply(17, true, 1000, false);
  TestPipeReply(0, false, 50, false);
  TestPipeReply(0, true, 0, false);
#endif
  Require(lume::ParseDisplayCount("4") == 4 && lume::ParseDisplayCount("0") == 0 &&
          lume::ParseDisplayCount("00") == -1 && lume::ParseDisplayCount("-1") == -1 &&
          lume::ParseDisplayCount("5") == -1, "display CLI range changed");
  Require(IsDriverRequest(kPipe, L"PING") && IsDriverRequest(kPipe, L"SETDISPLAYCOUNT 4"),
          "valid VDD requests rejected");
  Require(!IsDriverRequest(LR"(\\server\pipe\MTTVirtualDisplayPipe)", L"PING") &&
          !IsDriverRequest(LR"(\\.\pipe\MTTVirtualDisplayPipeExtra)", L"PING") &&
          !IsDriverRequest(kPipe, L"SETDISPLAYCOUNT 0") &&
          !IsDriverRequest(kPipe, L"SETDISPLAYCOUNT 5") &&
          !IsDriverRequest(kPipe, L"SETDISPLAYCOUNT 1 ") &&
          !IsDriverRequest(kPipe, std::wstring_view(L"PING\0", 5)) &&
          !IsDriverRequest(kPipe, L"RELOAD_DRIVER"), "unexpected pipe request accepted");
  Require(ParseDeviceInstanceId("ROOT\\DISPLAY\\0000\r\n") == L"ROOT\\DISPLAY\\0000" &&
          ParseDeviceInstanceId("ROOT\\DISPLAY\\0000\nother").empty() &&
          ParseDeviceInstanceId("ROOT\\DISPLAY\\").empty() &&
          ParseDeviceInstanceId("ROOT\\\\0000").empty() &&
          ParseDeviceInstanceId("ROOT\\DISPLAY\\0000\\more").empty() &&
          ParseDeviceInstanceId("ROOT\\DISPLAY\\" + std::string(200, '1')).empty(),
          "unsafe MIT device binding was accepted");

  TestDevice device;
  Backend backend(device, std::chrono::milliseconds(0));
  std::string error;
  int owned = 0;
  Require(backend.SetOwnedDisplayCount(0, owned, &error) && device.set_enabled.empty(),
          "disabled device was changed on repeat zero");
  Require(backend.SetOwnedDisplayCount(1, owned, &error) && owned == 1 &&
          device.commands.empty(), "one display should reuse the configured count");
  for (int count = 2; count <= 4; ++count) {
    Require(backend.SetOwnedDisplayCount(count, owned, &error) && owned == count,
            "absolute display count was not applied");
  }
  const auto calls = device.commands.size();
  Require(backend.SetOwnedDisplayCount(4, owned, &error) && device.commands.size() == calls,
          "idempotent request reloaded the driver");
  Require(!backend.SetOwnedDisplayCount(5, owned, &error) && device.commands.size() == calls,
          "invalid count reached the driver");

  owned = 0;  // Session helper restarted while the driver kept its displays.
  Require(!backend.SetOwnedDisplayCount(2, owned, &error) &&
          !backend.SetOwnedDisplayCount(0, owned, &error), "unexpected topology was taken over");
  Require(backend.SetOwnedDisplayCount(0, owned, &error, true) && owned == 0 &&
          !device.status.enabled && device.status.attached == 0 && device.commands.size() == calls,
          "explicit zero failed to remove orphaned displays");

  device.pipe_available = false;
  Require(!backend.SetOwnedDisplayCount(2, owned, &error) && !device.status.enabled && owned == 0,
          "a failed pipe probe did not roll back the newly enabled device");
  device.pipe_available = true;
  device.applies = false;
  Require(!backend.SetOwnedDisplayCount(2, owned, &error) && !device.status.enabled && owned == 0 &&
          error == "mit_vdd_count_unconfirmed", "a pipe write was mistaken for an observed display count");
  device.status = {true, 2};
  owned = 2;
  Require(!backend.SetOwnedDisplayCount(4, owned, &error) && owned == 2 &&
          device.commands.back() == L"SETDISPLAYCOUNT 2",
          "failed change did not restore the previous requested count");
  device.rejected_count = 2;
  Require(!backend.SetOwnedDisplayCount(4, owned, &error) &&
          error == "mit_vdd_rollback_count_failed" && owned == 2,
          "failed count rollback was not reported");
  device.disable_allowed = false;
  Require(!backend.SetOwnedDisplayCount(0, owned, &error, true) &&
          error == "mit_vdd_disable_unconfirmed" && device.status.attached == 2,
          "disable failure was reported as zero displays");
  device.status = {false, 0};
  device.pipe_available = false;
  owned = 0;
  Require(!backend.SetOwnedDisplayCount(2, owned, &error) &&
          error == "mit_vdd_rollback_disable_failed" && owned == 0,
          "failed disable rollback was not reported");
  std::cout << "MIT VDD provider tests passed (pipe deadlines, message limits, and rollback)\n";
}
