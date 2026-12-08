// SPDX-License-Identifier: GPL-3.0-only
#include "vdd_mit_win.h"

#define LUME_DISPLAY_TOPOLOGY_TEST_EMBEDDED
#define LUME_DISABLE_WIN32_LIVE_BACKENDS
#include "vdd_mit_recovery.h"
#include "display_topology_test.cpp"

#include <cstdlib>
#include <functional>
#include <iostream>
#include <limits>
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
void TestPipeDacl(const wchar_t* sddl, bool expected) {
  using crossdesk::pipe_deadline_detail::Handle;
  PSECURITY_DESCRIPTOR raw = nullptr;
  Require(ConvertStringSecurityDescriptorToSecurityDescriptorW(
              sddl, SDDL_REVISION_1, &raw, nullptr) != FALSE, "invalid pipe test SDDL");
  const std::unique_ptr<void, decltype(&LocalFree)> descriptor(raw, LocalFree);
  SECURITY_ATTRIBUTES attributes{sizeof(attributes), raw, FALSE};
  const auto name = LR"(\\.\pipe\LumeVddAclTest-)" + std::to_wstring(GetCurrentProcessId());
  const Handle server{CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_REJECT_REMOTE_CLIENTS, 1, 512, 512, 0, &attributes)};
  Require(server.value != INVALID_HANDLE_VALUE, "could not create the test pipe with explicit SDDL");
  // A standard user can inspect a pipe they created via its existing server handle.
  // Opening this pipe as a client would be denied by the allowlist under test.
  const auto security = detail::InspectPipeSecurity(server.value);
  Require(security.restricted_dacl == expected, "incorrect decision for the Win32 pipe DACL");
}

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
  std::optional<Status> ReadStatus() const {
    return readable ? std::optional<Status>(status) : std::nullopt;
  }
  bool SetEnabled(bool enabled) {
    set_enabled.push_back(enabled);
    if (!enabled && !disable_allowed) return false;
    status = {enabled, enabled ? preset : 0};
    if (!enabled && on_disable) on_disable();
    return true;
  }
  bool ConfirmPipe(Clock::time_point deadline) {
    return !require_pipe_dacl || Request(kPipe, kPing, deadline);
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
  bool readable = true;
  int rejected_count = -1;
  bool pipe_available = true;
  bool require_pipe_dacl = false;
  bool applies = true;
  std::vector<bool> set_enabled;
  std::vector<std::wstring> commands;
  std::function<void()> on_disable;
};

void TestStrictDevicePolicy() {
  TestDevice device;
  device.require_pipe_dacl = true;
  device.pipe_available = false;
  Backend backend(device, std::chrono::milliseconds(0));
  std::string error;
  int owned = 0;
  Require(!backend.SetOwnedDisplayCount(1, owned, &error) && owned == 0 &&
          !device.status.enabled && device.status.attached == 0,
          "matching preset bypassed strict pipe policy or failed to disable on rejection");
  device.pipe_available = true;
  Require(backend.SetOwnedDisplayCount(1, owned, &error) && owned == 1 &&
          device.commands.back() == kPing, "matching preset skipped pipe policy");
  device.pipe_available = false;
  Require(!backend.SetOwnedDisplayCount(1, owned, &error) && owned == 1 &&
          error == "mit_vdd_pipe_unconfirmed", "idempotent count bypassed strict pipe policy");
  Require(backend.SetOwnedDisplayCount(0, owned, &error) && !device.status.enabled,
          "a rejected pipe prevented disabling the device");
  std::cout << "Strict MIT VDD checks matching counts and preserves offline cleanup\n";
}

void TestManagedDisplayRecovery() {
  using namespace lume::display_topology;
  using namespace lume::display_topology_tests;
  ScopedTempDir dir("lume-managed-vdd");
  const auto journal = dir.path / RecoveryJournalName(L"ROOT\\DISPLAY\\0000");
  Require(RecoveryJournalBinding(journal.filename().wstring()) == L"ROOT\\DISPLAY\\0000",
          "recovery journal must belong to the same device after a reboot");
  TestDevice device;
  Backend driver(device, std::chrono::milliseconds(0));
  MockTopologyBackend topology;
  const auto panel = MakePhysical(16, 0, true, 0, 2560, 1440, 0x10AC, 0xA001, "\\\\?\\DISPLAY#MAIN#001");
  topology.state.targets = {panel};
  const auto persist = [](const auto& path, const auto& snapshot, auto* error) {
    return SaveJournalAtomic(path, snapshot, error);
  };
  int owned = 0;
  std::string error;
  const auto set = [&](int target, bool explicit_request = false) {
    return SetManagedDisplayCount(driver, topology, journal, target, owned, &error, explicit_request, persist);
  };

  const auto disk_failure = [](const auto&, const auto&, auto*) { return false; };
  Require(!SetManagedDisplayCount(driver, topology, journal, 2, owned, &error, false, disk_failure) &&
          device.set_enabled.empty(), "driver changed before the snapshot was written");
  device.status = {true, 0};
  Require(!set(2) && !std::filesystem::exists(journal) && device.set_enabled.empty(),
          "an external or starting driver acquired a recovery journal");
  device.status = {false, 0};
  Require(set(2) && owned == 2 && std::filesystem::exists(journal),
          "could not claim a disabled device with a durable snapshot");

  // The service and driver disappeared. Preserve the snapshot until the exact device returns.
  auto vdd = MakeVdd(1, 0, true, 0);
  vdd.primary = true;
  auto foreign = MakeVdd(2, 0, true, -1920, {500, 0});
  foreign.is_virtual_vdd = false;
  auto inactive = panel;
  inactive.active = false;
  inactive.primary = false;
  topology.state.targets = {inactive, foreign, vdd};
  owned = 0;  // The replacement helper must not depend on in-memory ownership.
  device.readable = false;
  Require(!set(0) && topology.state.targets.front().active && std::filesystem::exists(journal),
          "driver loss must restore the physical layout and retain the journal");
  Require(!set(1) && error == "vdd_recovery_pending",
          "another display session overwrote an unresolved recovery");
  device.readable = true;
  topology.state.targets.front().target_available = false;
  Require(!set(0) && device.status.enabled && std::filesystem::exists(journal),
          "orphan cleanup disabled the driver without any safe physical display");
  topology.state.targets.front().target_available = true;
  Require(set(0) && !device.status.enabled && !std::filesystem::exists(journal) &&
              topology.state.targets[0].primary && topology.state.targets[0].width == panel.width &&
              topology.state.targets[1].active && topology.state.targets[1].pos_x == foreign.pos_x &&
              !topology.state.targets[2].active,
          "restart did not restore the physical layout and clear only the owned orphan");
  const auto changes = device.set_enabled.size();
  device.status = {true, 1};
  Require(set(0) && device.set_enabled.size() == changes,
          "automated recovery touched an unclaimed device");
  std::cout << "Durable VDD claim, disconnect and restart recovery passed\n";
}

void TestRecoveryBackoffAndPhysicalActiveFallback() {
  using namespace lume::display_topology;
  using namespace lume::display_topology_tests;

  // 1. Bounded retry count + exponential backoff (30s -> 60s -> 120s -> 240s -> stop at 5).
  {
    RecoveryRetryState retry;
    Require(retry.CanAttempt(0) && !retry.Exhausted(), "initial retry state should allow attempt");
    Require(retry.RecordFailure(1000) == 30000 && retry.consecutive_failures == 1,
            "first failure must back off 30s");
    Require(!retry.CanAttempt(30999) && retry.CanAttempt(31000),
            "first backoff window mismatch");
    Require(retry.RecordFailure(31000) == 60000 && retry.consecutive_failures == 2,
            "second failure must back off 60s");
    Require(!retry.CanAttempt(90999) && retry.CanAttempt(91000),
            "second backoff window mismatch");
    Require(retry.RecordFailure(91000) == 120000 && retry.consecutive_failures == 3,
            "third failure must back off 120s");
    Require(retry.RecordFailure(211000) == 240000 && retry.consecutive_failures == 4,
            "fourth failure must back off 240s");
    Require(!retry.CanAttempt(450999) && retry.CanAttempt(451000) && !retry.Exhausted(),
            "fourth backoff window mismatch");
    Require(retry.RecordFailure(451000) == 0 && retry.Exhausted() &&
                retry.consecutive_failures == RecoveryRetryState::kDefaultMaxAttempts,
            "fifth failure must exhaust automatic retries");
    Require(!retry.CanAttempt(std::numeric_limits<uint64_t>::max()),
            "exhausted retry state must never schedule another attempt");
    retry.Reset();
    Require(retry.CanAttempt(0) && !retry.Exhausted() && retry.consecutive_failures == 0,
            "Reset must clear failure count and backoff");

    // Overflow guard near UINT64_MAX.
    RecoveryRetryState sat;
    Require(sat.RecordFailure(std::numeric_limits<uint64_t>::max() - 10) == 30000 &&
                sat.next_retry_ms == std::numeric_limits<uint64_t>::max(),
            "backoff timestamp calculation overflowed");
  }

  // 2. Physical display active while VDD stays active until PnP disable -> proceeds to disable VDD and finishes cleanly.
  {
    ScopedTempDir dir("lume-vdd-stage1-fallback");
    const auto journal = dir.path / RecoveryJournalName(L"ROOT\\DISPLAY\\0001");
    TestDevice device;
    Backend driver(device, std::chrono::milliseconds(0));
    MockTopologyBackend topology;
    auto panel = MakePhysical(16, 0, true, 0, 2560, 1440, 0x10AC, 0xA201, "\\\\?\\DISPLAY#MAIN#201");
    panel.refresh_num = 60000;
    panel.refresh_den = 1000;
    topology.state.targets = {panel};
    const auto persist = [](const auto& path, const auto& snapshot, auto* err) {
      return SaveJournalAtomic(path, snapshot, err);
    };
    int owned = 0;
    std::string error;
    Require(SetManagedDisplayCount(driver, topology, journal, 1, owned, &error, false, persist) &&
                owned == 1 && device.status.enabled,
            "failed to claim VDD for fallback test");

    auto inactive = panel;
    inactive.active = false;
    inactive.primary = false;
    auto vdd = MakeVdd(1, 0, true, 0);
    vdd.primary = true;
    topology.state.targets = {inactive, vdd};
    // Stage 1: Windows keeps MttVDD path active until PnP disable AND rounds 60Hz -> 59.94Hz.
    topology.keep_vdd_active_on_apply = true;
    topology.override_physical_refresh_num = 59940;
    topology.override_physical_refresh_den = 1000;
    device.on_disable = [&]() {
      topology.keep_vdd_active_on_apply = false;
      for (auto& t : topology.state.targets) {
        if (t.is_virtual_vdd) t.active = false;
      }
    };

    owned = 0;
    Require(SetManagedDisplayCount(driver, topology, journal, 0, owned, &error, false, persist) &&
                !device.status.enabled && !std::filesystem::exists(journal) &&
                topology.state.targets[0].active && topology.state.targets[0].primary &&
                !topology.state.targets[1].active,
            "safe physical-primary fallback must disable VDD and complete recovery");
  }

  // 3. Safety invariant: never disable VDD if NO physical display is active after Stage 1 / rescue.
  {
    ScopedTempDir dir("lume-vdd-no-phys-guard");
    const auto journal = dir.path / RecoveryJournalName(L"ROOT\\DISPLAY\\0002");
    TestDevice device;
    Backend driver(device, std::chrono::milliseconds(0));
    MockTopologyBackend topology;
    auto panel = MakePhysical(16, 0, true, 0, 2560, 1440, 0x10AC, 0xA202, "\\\\?\\DISPLAY#MAIN#202");
    topology.state.targets = {panel};
    const auto persist = [](const auto& path, const auto& snapshot, auto* err) {
      return SaveJournalAtomic(path, snapshot, err);
    };
    int owned = 0;
    std::string error;
    Require(SetManagedDisplayCount(driver, topology, journal, 1, owned, &error, false, persist),
            "failed to claim VDD for no-physical guard test");

    auto inactive = panel;
    inactive.active = false;
    inactive.primary = false;
    auto vdd = MakeVdd(1, 0, true, 0);
    vdd.primary = true;
    topology.state.targets = {inactive, vdd};
    topology.drop_physical_on_apply = true;

    owned = 0;
    Require(!SetManagedDisplayCount(driver, topology, journal, 0, owned, &error, false, persist) &&
                device.status.enabled && std::filesystem::exists(journal),
            "VDD must NEVER be disabled when no physical display is active");
  }

  std::cout << "Recovery retry backoff and physical-active VDD fallback tests passed\n";
}

void TestDisplayCycles() {
  constexpr int cycles = 128;
  int owned = 0;
  TestDevice device;
  std::string error;
  for (int i = 0; i < cycles; ++i) {
    Backend backend(device, std::chrono::milliseconds(0));
    for (int target : {0, 4, 2, 0}) {
      Require(backend.SetOwnedDisplayCount(target, owned, &error) && owned == target &&
              device.status.attached == target && device.status.enabled == (target != 0),
              "fast display count switch failed");
    }
    Require(backend.SetOwnedDisplayCount(4, owned, &error), "could not prepare orphaned displays");
    // The helper restarted. The device stayed enabled and ownership in memory was lost.
    owned = 0;
    Backend restarted(device, std::chrono::milliseconds(0));
    Require(!restarted.SetOwnedDisplayCount(2, owned, &error) &&
            device.status.attached == 4, "restart took over orphaned displays without clear");
    Require(restarted.SetOwnedDisplayCount(0, owned, &error, true) &&
            !device.status.enabled && device.status.attached == 0, "restart did not clear orphaned displays");
    device.commands.clear();
    device.set_enabled.clear();
  }
  std::cout << cycles << " virtual display switch and orphan cleanup cycles passed\n";
}

}  // namespace

int main() {
#ifdef _WIN32
  TestPipeDacl(L"D:P(A;;GA;;;SY)(A;;GA;;;LS)(A;;GA;;;BA)", true);
  TestPipeDacl(L"D:P(A;;GA;;;SY)(A;;GA;;;LS)(A;;GA;;;BA)(D;;GA;;;WD)", true);
  TestPipeDacl(L"D:P(A;;GA;;;SY)(A;;GA;;;LS)(A;;GA;;;BA)(A;;GR;;;WD)", false);
  TestPipeDacl(L"D:P(A;;GA;;;SY)(A;;GA;;;LS)(A;;GA;;;BA)(A;;GW;;;AU)", false);
  TestPipeDacl(L"D:NO_ACCESS_CONTROL", false);
  std::cout << "Win32 pipe DACL allowlist passed on real pipe objects\n";
  TestPipeReply(1, true, 1000, true);
  TestPipeReply(17, true, 1000, false);
  TestPipeReply(0, false, 50, false);
  TestPipeReply(0, true, 0, false);
#endif
  {
    TestDevice starting;
    starting.status = {true, 0};
    Backend backend(starting, std::chrono::milliseconds(0));
    int owned = 0;
    Require(!backend.SetOwnedDisplayCount(1, owned, nullptr) && owned == 0 &&
            starting.commands.empty() && starting.set_enabled.empty(),
            "a starting or externally enabled VDD must not be taken over");
  }
  Require(IsMttVddHardwareId(std::wstring_view(L"rOoT\\MtTvDd")) &&
          IsMttVddHardwareId(std::string_view("MTTVDD")) &&
          !IsMttVddHardwareId(std::string_view("ROOT\\MTTVDD_EMULATOR")) &&
          !IsMttVddHardwareId(std::string_view("Virtual Display")),
          "MIT hardware ID matching used display labels or partial matches");
  TestManagedDisplayRecovery();
  TestRecoveryBackoffAndPhysicalActiveFallback();
  TestDisplayCycles();
  TestStrictDevicePolicy();
  const auto strict = ParseDeviceBinding("ROOT\\DISPLAY\\0000\r\nrequire-pipe-dacl\r\n");
  const auto legacy = ParseDeviceBinding("ROOT\\DISPLAY\\0000\n");
  Require(strict && strict->require_pipe_dacl && strict->instance_id == L"ROOT\\DISPLAY\\0000" &&
          legacy && !legacy->require_pipe_dacl &&
          !ParseDeviceBinding("ROOT\\DISPLAY\\0000\nunknown\n") &&
          !ParseDeviceBinding("ROOT\\DISPLAY\\0000\nrequire-pipe-dacl\nextra"),
          "pipe DACL selection did not require an explicit valid binding");
  Require(lume::IsMitVddSoleProvider() && lume::kMaxVirtualDisplays == 4 &&
          kPipe == LR"(\\.\pipe\MTTVirtualDisplayPipe)",
          "MIT VDD sole provider invariants changed");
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
  Require(!backend.SetOwnedDisplayCount(5, owned, nullptr) &&
          backend.SetOwnedDisplayCount(4, owned, nullptr),
          "nullptr error pointer caused failure or crash");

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
  lume::display_topology_tests::RunAll();
}
