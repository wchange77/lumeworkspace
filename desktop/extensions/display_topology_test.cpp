// SPDX-License-Identifier: GPL-3.0-only
#include "display_topology_win.h"
#include "host_doctor_win.h"
#include "window_rescue_win.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace lume::display_topology_tests {

namespace {

using namespace lume::display_topology;
using namespace lume::window_rescue;
using namespace lume::host_doctor;

void Expect(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    std::exit(1);
  }
}

struct ScopedTempDir {
  std::filesystem::path path;

  explicit ScopedTempDir(const char* prefix) {
    static uint64_t counter = 0;
    const auto base = std::filesystem::temp_directory_path();
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    path = base / (std::string(prefix) + "-" +
                   std::to_string(display_topology::detail::CurrentPid()) + "-" +
                   std::to_string(now) + "-" + std::to_string(++counter));
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    Expect(!ec, "could not create temporary test directory");
  }

  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }

  ScopedTempDir(const ScopedTempDir&) = delete;
  ScopedTempDir& operator=(const ScopedTempDir&) = delete;
};

DisplayTarget MakePhysical(uint32_t target_id, uint32_t source_id, bool primary, int32_t x,
                           uint32_t w, uint32_t h, uint16_t mfg, uint16_t prod,
                           const char* path, AdapterLuid luid = {100, 0}) {
  DisplayTarget t{};
  t.adapter_luid = luid;
  t.source_id = source_id;
  t.target_id = target_id;
  t.connector_instance = target_id;
  t.output_technology = 10;  // DisplayPort
  t.edid_mfg_id = mfg;
  t.edid_product_id = prod;
  t.friendly_name = primary ? "Primary Panel" : "Side Panel";
  t.adapter_name = "PCI\\VEN_10DE&DEV_0001";
  t.device_path = path;
  t.stable_key = MakeStableTargetKey(t.device_path, t.edid_mfg_id, t.edid_product_id,
                                     t.output_technology, t.connector_instance, t.target_id);
  t.active = true;
  t.primary = primary;
  t.target_available = true;
  t.is_virtual_vdd = false;
  t.pos_x = x;
  t.pos_y = 0;
  t.width = w;
  t.height = h;
  t.refresh_num = 60000;
  t.refresh_den = 1000;
  t.rotation = Rotation::kIdentity;
  return t;
}

DisplayTarget MakeVdd(uint32_t target_id, uint32_t source_id, bool active, int32_t x,
                      AdapterLuid luid = {200, 0}) {
  DisplayTarget t{};
  t.adapter_luid = luid;
  t.source_id = source_id;
  t.target_id = target_id;
  t.connector_instance = target_id;
  t.output_technology = kIndirectWiredTechnology;
  t.friendly_name = "MttVDD Virtual Display";
  t.adapter_name = "Root\\MttVDD";
  t.device_path = "\\\\?\\DISPLAY#MttVDD#0001";
  t.stable_key = MakeStableTargetKey(t.device_path, 0, 0, t.output_technology,
                                     t.connector_instance, t.target_id);
  t.active = active;
  t.primary = false;
  t.target_available = true;
  t.is_virtual_vdd = true;
  t.pos_x = x;
  t.pos_y = 0;
  t.width = 1920;
  t.height = 1080;
  t.refresh_num = 60000;
  t.refresh_den = 1000;
  return t;
}

void TestJournalAtomicPersistenceAndSecurity() {
  ScopedTempDir tmp("lume-topo-journal");
  const auto journal_path = tmp.path / "state" / "display-topology.journal";

  // 1. Safe no-op on missing journal.
  MockTopologyBackend mock;
  mock.state.targets.push_back(
      MakePhysical(16, 0, true, 0, 2560, 1440, 0x10AC, 0xA001, "\\\\?\\DISPLAY#MON1#001"));
  auto res = RestoreFromJournalFile(mock, journal_path);
  Expect(res.ok && !res.changed && res.action == "no_journal" && mock.apply_calls == 0,
         "missing journal must be a safe no-op");

  // 2. Roundtrip serialization, escaping, and checksum verification.
  TopologySnapshot snap{};
  snap.version = kJournalVersion;
  snap.created_epoch_sec = 1733500000;
  snap.session_pid = 4242;
  auto p1 = MakePhysical(16, 0, true, 0, 2560, 1440, 0x10AC, 0xA001, "\\\\?\\DISPLAY#MON=1|A%20#1");
  p1.friendly_name = "Desk | Main = 100% HDR";
  p1.hdr_enabled = true;
  p1.bits_per_channel = 10;
  p1.rotation = Rotation::kRotate90;
  snap.targets.push_back(p1);

  std::string err;
  Expect(SaveJournalAtomic(journal_path, snap, &err), "atomic journal save failed");
  TopologySnapshot loaded{};
  bool missing = true;
  Expect(LoadJournal(journal_path, &loaded, &err, &missing) && !missing, "journal load failed");
  Expect(loaded.version == kJournalVersion && loaded.created_epoch_sec == snap.created_epoch_sec &&
             loaded.session_pid == snap.session_pid && loaded.targets.size() == 1,
         "loaded journal metadata mismatch");
  Expect(loaded.targets[0].friendly_name == p1.friendly_name &&
             loaded.targets[0].device_path == p1.device_path &&
             loaded.targets[0].stable_key == p1.stable_key &&
             loaded.targets[0].rotation == Rotation::kRotate90 &&
             loaded.targets[0].hdr_enabled && loaded.targets[0].bits_per_channel == 10,
         "loaded journal target fields corrupted");

  // 3. Corruption & truncation rejection.
  std::string raw = SerializeSnapshot(snap);
  raw[raw.size() / 2] ^= 0x01;
  TopologySnapshot bad{};
  Expect(!ParseSnapshot(raw, &bad, &err) && err == "journal_checksum_mismatch",
         "bit-flipped journal was not rejected");

  std::string truncated = SerializeSnapshot(snap);
  truncated.resize(truncated.size() / 2);
  Expect(!ParseSnapshot(truncated, &bad, &err), "truncated journal was not rejected");

  // 4. SnapshotBeforeSession preserves existing unrecovered journal by default.
  mock.state.targets = {
      MakePhysical(16, 0, false, 0, 1920, 1080, 0x10AC, 0xA001, "\\\\?\\DISPLAY#MON1#001"),
      MakeVdd(1, 0, true, 0),
  };
  auto preserve = SnapshotBeforeSession(mock, journal_path, /*preserve_existing_journal=*/true);
  Expect(preserve.ok && !preserve.changed && preserve.action == "preserved_existing_journal",
         "SnapshotBeforeSession clobbered an unrecovered crash journal");

  // 5. Symlink rejection on POSIX (and best-effort on Windows if permitted).
#ifndef _WIN32
  const auto link_path = tmp.path / "symlink.journal";
  std::filesystem::create_symlink(journal_path, link_path);
  Expect(!LoadJournal(link_path, &loaded, &err) && err == "journal_is_symlink",
         "LoadJournal accepted a symlink");
  Expect(!SaveJournalAtomic(link_path, snap, &err) && err == "journal_target_is_symlink",
         "SaveJournalAtomic wrote through a symlink");
  Expect(!RemoveJournal(link_path, &err) && err == "journal_refuse_remove_non_file",
         "RemoveJournal deleted a symlink");
#endif

  // 6. Corrupted journal triggers physical black-screen safety net while failing closed.
  {
    std::ofstream corrupt(journal_path, std::ios::binary | std::ios::trunc);
    corrupt << "corrupted payload\n";
  }
  mock.state.targets = {
      MakePhysical(16, 0, false, 0, 2560, 1440, 0x10AC, 0xA001, "\\\\?\\DISPLAY#MON1#001"),
      MakeVdd(1, 0, true, 0),
  };
  mock.state.targets[0].active = false;
  auto corrupt_res = RestoreFromJournalFile(mock, journal_path);
  Expect(!corrupt_res.ok && corrupt_res.action == "journal_invalid",
         "corrupted journal did not fail closed");
  Expect(mock.state.targets[0].active && mock.state.targets[0].primary,
         "corrupted journal recovery did not rescue black screen");
  Expect(std::filesystem::exists(journal_path), "corrupted journal should be preserved for inspection");
}

void TestBlackScreenAndVddCloneRecovery() {
  // (a) Black screen: all physical monitors disabled while only VDD is active.
  {
    MockTopologyBackend mock;
    auto phys = MakePhysical(16, 0, false, 0, 2560, 1440, 0x10AC, 0xB002, "\\\\?\\DISPLAY#LAPTOP#1");
    phys.active = false;
    auto vdd = MakeVdd(1, 0, true, 0, phys.adapter_luid);
    vdd.primary = true;
    mock.state.targets = {phys, vdd};

    const auto res = ensure_primary_physical_active(mock);
    Expect(res.ok && res.changed && res.action == "activated_primary_physical",
           "ensure_primary_physical_active failed to recover black screen");
    Expect(mock.state.targets[0].active && mock.state.targets[0].primary &&
               mock.state.targets[0].pos_x == 0 && mock.state.targets[0].pos_y == 0,
           "restored physical monitor is not primary at origin");
    Expect(mock.state.targets[1].pos_x == 2560 && !mock.state.targets[1].primary &&
               mock.state.targets[1].source_id != mock.state.targets[0].source_id,
           "active VDD was not moved off restored physical primary");

    // Second call is an idempotent no-op.
    const auto noop = ensure_primary_physical_active(mock);
    Expect(noop.ok && !noop.changed && noop.action == "physical_already_active",
           "ensure_primary_physical_active mutated already-healthy topology");
  }

  // (a2) Black screen when backend rejects SetDisplayConfig or drops physical target.
  {
    MockTopologyBackend mock;
    auto phys = MakePhysical(16, 0, false, 0, 1920, 1080, 0x10AC, 0xB002, "\\\\?\\DISPLAY#LAPTOP#1");
    phys.active = false;
    mock.state.targets = {phys};
    mock.drop_physical_on_apply = true;
    const auto res = ensure_primary_physical_active(mock);
    Expect(!res.ok && res.error == "physical_monitor_still_inactive",
           "ensure_primary_physical_active missed silent apply failure");
  }

  // (b) VDD clone-mode collapse: shared source_id, clone_group_id, and origin overlap.
  {
    MockTopologyBackend mock;
    auto phys = MakePhysical(16, 0, true, 0, 2560, 1440, 0x10AC, 0xB002, "\\\\?\\DISPLAY#DESK#1");
    auto vdd1 = MakeVdd(1, 0, true, 0, phys.adapter_luid);  // Same adapter + source_id + origin!
    auto vdd2 = MakeVdd(2, 1, true, 0, {300, 0});           // Different adapter, cloned origin!
    vdd2.clone_group_id = 42;
    phys.clone_group_id = 42;
    mock.state.targets = {phys, vdd1, vdd2};

    const auto res = fix_vdd_clone(mock);
    Expect(res.ok && res.changed && res.action == "uncloned_vdd_extended",
           "fix_vdd_clone failed to extend cloned VDDs");
    Expect(mock.state.targets[0].pos_x == 0 && mock.state.targets[0].primary,
           "fix_vdd_clone disturbed physical primary");
    Expect(mock.state.targets[1].pos_x == 2560 &&
               mock.state.targets[1].source_id != mock.state.targets[0].source_id &&
               mock.state.targets[1].clone_group_id == 0,
           "cloned VDD #1 was not uncloned cleanly");
    Expect(mock.state.targets[2].pos_x == 4480 && mock.state.targets[2].clone_group_id == 0,
           "cloned VDD #2 was not extended cleanly");

    const auto second = fix_vdd_clone(mock);
    Expect(second.ok && !second.changed && second.action == "no_vdd_clone_detected",
           "fix_vdd_clone did not converge to no-op");
  }

  // (b2) Persistent clone failure is caught by verification.
  {
    MockTopologyBackend mock;
    auto phys = MakePhysical(16, 0, true, 0, 1920, 1080, 0x10AC, 0xB002, "\\\\?\\DISPLAY#DESK#1");
    auto vdd = MakeVdd(1, 0, true, 0, phys.adapter_luid);
    mock.state.targets = {phys, vdd};
    mock.keep_vdd_clone_on_apply = true;
    const auto res = fix_vdd_clone(mock);
    Expect(!res.ok && res.error == "vdd_clone_persisted_after_fix",
           "fix_vdd_clone missed persistent clone state");
  }
}

void TestFullRestoreVerifyAndUndockedFallback() {
  ScopedTempDir tmp("lume-topo-restore");
  const auto journal_path = tmp.path / "display-topology.journal";

  // Scenario 1: 2 physical monitors -> snapshot -> VDD activated + LUID changes + crash -> restore + verify.
  {
    MockTopologyBackend mock;
    auto p1 = MakePhysical(16, 0, true, 0, 2560, 1440, 0x10AC, 0xC001, "\\\\?\\DISPLAY#MAIN#1", {10, 0});
    auto p2 = MakePhysical(17, 1, false, 2560, 1920, 1080, 0x1E6D, 0xC002, "\\\\?\\DISPLAY#SIDE#2", {10, 0});
    mock.state.targets = {p1, p2};

    const auto snap_res = SnapshotBeforeSession(mock, journal_path);
    Expect(snap_res.ok && snap_res.changed, "pre-session snapshot failed");

    // Simulate crash after GPU reset (LUID changed), physical monitors disabled, 2 VDDs active.
    p1.adapter_luid = {99, 1};
    p1.active = false;
    p1.primary = false;
    p2.adapter_luid = {99, 1};
    p2.active = false;
    auto v1 = MakeVdd(1, 0, true, 0);
    v1.primary = true;
    auto v2 = MakeVdd(2, 1, true, 1920);
    mock.state.targets = {p1, p2, v1, v2};

    VerificationReport verify{};
    const auto restore = RestoreFromJournalFile(mock, journal_path, &verify);
    Expect(restore.ok && restore.changed && restore.action == "restored_from_snapshot",
           "crash recovery restore failed");
    Expect(verify.ok && verify.physical_active && !verify.vdd_cloned &&
               verify.active_vdd_count == 0 && verify.expected_present == 2 &&
               verify.restored_active == 2 && verify.missing_targets == 0,
           "verify_restored report mismatch");
    Expect(!std::filesystem::exists(journal_path), "verified restore did not clean up journal");
  }

  // Scenario 2: Laptop undocked — saved external monitors unplugged; falls back to built-in panel (never black screen).
  {
    MockTopologyBackend mock;
    auto ext = MakePhysical(20, 0, true, 0, 3840, 2160, 0x10AC, 0xD001, "\\\\?\\DISPLAY#EXT4K#1");
    mock.state.targets = {ext};
    Expect(SnapshotBeforeSession(mock, journal_path).ok, "docked snapshot failed");

    auto builtin = MakePhysical(1, 0, false, 0, 2560, 1600, 0x0610, 0xE001, "\\\\?\\DISPLAY#EDP#0");
    builtin.active = false;
    auto v1 = MakeVdd(1, 0, true, 0);
    mock.state.targets = {builtin, v1};

    VerificationReport verify{};
    const auto restore = RestoreFromJournalFile(mock, journal_path, &verify);
    Expect(restore.ok && restore.action == "restored_fallback_physical",
           "undocked fallback failed");
    Expect(verify.ok && verify.physical_active && verify.missing_targets == 1 &&
               verify.active_vdd_count == 0,
           "undocked verification failed");
    Expect(mock.state.targets[0].active && mock.state.targets[0].primary,
           "built-in display not activated on undocked fallback");
  }

  // Scenario 2b: Multi-monitor undocked fallback — two previously inactive physical monitors on the same
  // adapter must be activated with distinct source_ids, cleared clone_group_id, and non-overlapping layout.
  {
    MockTopologyBackend mock;
    auto docked = MakePhysical(20, 0, true, 0, 3840, 2160, 0x10AC, 0xD001, "\\\\?\\DISPLAY#EXT4K#1");
    mock.state.targets = {docked};
    Expect(SnapshotBeforeSession(mock, journal_path).ok, "docked snapshot failed");

    auto p_a = MakePhysical(1, 0, false, 0, 2560, 1600, 0x0610, 0xE001, "\\\\?\\DISPLAY#EDP#0", {50, 0});
    p_a.active = false;
    p_a.clone_group_id = 9;
    auto p_b = MakePhysical(2, 0, false, 0, 1920, 1080, 0x1E6D, 0xE002, "\\\\?\\DISPLAY#HDMI#1", {50, 0});
    p_b.active = false;
    p_b.clone_group_id = 9;
    auto v1 = MakeVdd(10, 0, true, 0, {50, 0});
    mock.state.targets = {p_a, p_b, v1};

    VerificationReport verify{};
    const auto restore = RestoreFromJournalFile(mock, journal_path, &verify);
    Expect(restore.ok && restore.action == "restored_fallback_physical" && verify.ok,
           "multi-monitor undocked fallback failed");
    const auto& out_a = mock.state.targets[0];
    const auto& out_b = mock.state.targets[1];
    const auto& out_v = mock.state.targets[2];
    Expect(out_a.active && out_a.primary && out_a.pos_x == 0 && out_a.pos_y == 0 &&
               out_a.clone_group_id == 0,
           "fallback monitor A geometry/primary invalid");
    Expect(out_b.active && !out_b.primary && out_b.pos_x == 2560 && out_b.pos_y == 0 &&
               out_b.clone_group_id == 0 && out_b.source_id != out_a.source_id,
           "fallback monitor B collided with monitor A");
    Expect(!out_v.active, "VDD remained active after multi-monitor undocked fallback");
  }

  // Scenario 3: Backend silently ignores ApplyTopology -> verify_restored catches it and keeps journal!
  {
    MockTopologyBackend mock;
    auto p1 = MakePhysical(16, 0, true, 0, 2560, 1440, 0x10AC, 0xC001, "\\\\?\\DISPLAY#MAIN#1");
    mock.state.targets = {p1};
    Expect(SnapshotBeforeSession(mock, journal_path).ok, "snapshot failed");

    mock.state.targets[0].active = true;
    mock.state.targets.push_back(MakeVdd(1, 1, true, 2560));
    mock.ignore_apply_mutations = true;

    VerificationReport verify{};
    const auto restore = RestoreFromJournalFile(mock, journal_path, &verify);
    Expect(!restore.ok && restore.action == "verification_failed" && !verify.ok,
           "silent no-op apply was not caught by verify_restored");
    Expect(std::filesystem::exists(journal_path),
           "journal was deleted even though verify_restored failed");
    std::string rm_err;
    Expect(RemoveJournal(journal_path, &rm_err), "cleanup remove failed");
  }
}

void TestRestorePreservesForeignDisplays() {
  ScopedTempDir tmp("lume-foreign-display");
  const auto journal = tmp.path / "display-topology.journal";
  const auto physical = MakePhysical(16, 0, true, 0, 2560, 1440, 0x10AC, 0xA001,
                                     "\\\\?\\DISPLAY#MON1#001");
  auto foreign = MakeVdd(4, 0, true, -1920, {301, 0});
  foreign.friendly_name = "Virtual Display";
  foreign.output_technology = 5;  // An indirect driver may advertise HDMI.
  foreign.is_virtual_vdd = false;
  const auto vdd = MakeVdd(1, 0, true, 2560);
  MockTopologyBackend mock;
  mock.state.targets = {physical};
  Expect(SnapshotBeforeSession(mock, journal).ok, "could not prepare foreign-display recovery");

  mock.state.targets = {physical, foreign, vdd};
  Expect(RestoreFromJournalFile(mock, journal).ok, "could not restore while foreign display is active");
  Expect(mock.state.targets[1].active && mock.state.targets[1].pos_x == foreign.pos_x &&
             !mock.state.targets[2].active,
         "recovery shut off or repositioned a foreign virtual display");

  mock.state.targets = {physical};
  Expect(SnapshotBeforeSession(mock, journal).ok, "could not prepare headless recovery");
  mock.state.targets = {foreign, vdd};
  const auto apply_calls = mock.apply_calls;
  Expect(!RestoreFromJournalFile(mock, journal).ok && mock.apply_calls == apply_calls &&
             std::filesystem::exists(journal),
         "a foreign virtual display was used to justify retiring the last owned path");

  mock.state.targets = {physical};
  mock.state.targets[0].width = 1920;
  mock.ignore_apply_mutations = true;
  Expect(!RestoreFromJournalFile(mock, journal).ok && std::filesystem::exists(journal),
         "unrestored resolution was reported as recovered");
}

void TestPostRestoreVerificationTolerance() {
  ScopedTempDir tmp("lume-topo-tolerance");
  const auto journal = tmp.path / "display-topology.journal";

  // 1. Small refresh-rate rounding (60.00Hz -> 59.94Hz and 144.00Hz -> 143.856Hz) passes.
  {
    MockTopologyBackend mock;
    auto p1 = MakePhysical(16, 0, true, 0, 2560, 1440, 0x10AC, 0xA101, "\\\\?\\DISPLAY#MAIN#101");
    p1.refresh_num = 60000;
    p1.refresh_den = 1000;
    mock.state.targets = {p1};
    Expect(SnapshotBeforeSession(mock, journal).ok, "60Hz snapshot failed");

    mock.state.targets[0].active = false;
    mock.state.targets[0].primary = false;
    mock.state.targets.push_back(MakeVdd(1, 0, true, 0));
    mock.override_physical_refresh_num = 59940;
    mock.override_physical_refresh_den = 1000;

    VerificationReport verify{};
    const auto res = RestoreFromJournalFile(mock, journal, &verify);
    Expect(res.ok && verify.ok && !std::filesystem::exists(journal),
           "59.94Hz rounding against 60Hz saved refresh should pass verification");
  }

  // 2. Real refresh-rate downgrade (144Hz -> 60Hz) fails verification.
  {
    MockTopologyBackend mock;
    auto p1 = MakePhysical(16, 0, true, 0, 2560, 1440, 0x10AC, 0xA102, "\\\\?\\DISPLAY#MAIN#102");
    p1.refresh_num = 144000;
    p1.refresh_den = 1000;
    mock.state.targets = {p1};
    Expect(SnapshotBeforeSession(mock, journal).ok, "144Hz snapshot failed");

    mock.state.targets[0].active = false;
    mock.state.targets[0].primary = false;
    mock.state.targets.push_back(MakeVdd(1, 0, true, 0));
    mock.override_physical_refresh_num = 60000;
    mock.override_physical_refresh_den = 1000;

    VerificationReport verify{};
    const auto res = RestoreFromJournalFile(mock, journal, &verify);
    Expect(!res.ok && res.action == "verification_failed" && std::filesystem::exists(journal),
           "144Hz -> 60Hz downgrade must fail strict refresh-tolerance verification");
    std::string rm_err;
    Expect(RemoveJournal(journal, &rm_err), "cleanup failed");
  }

  // 3. Secondary monitor position normalization (closing gap + minor vertical snap) passes when non-overlapping.
  {
    MockTopologyBackend mock;
    auto p1 = MakePhysical(16, 0, true, 0, 2560, 1440, 0x10AC, 0xA103, "\\\\?\\DISPLAY#MAIN#103");
    auto p2 = MakePhysical(17, 1, false, 4480, 1920, 1080, 0x1E6D, 0xA104, "\\\\?\\DISPLAY#SIDE#104");
    mock.state.targets = {p1, p2};
    Expect(SnapshotBeforeSession(mock, journal).ok, "2-monitor snapshot failed");

    mock.state.targets[0].active = false;
    mock.state.targets[0].primary = false;
    mock.state.targets[1].active = false;
    mock.state.targets.push_back(MakeVdd(1, 0, true, 0));
    // Simulate Windows CCD snapping secondary from x=4480 to x=2560, y=16 (contiguous with primary).
    mock.shift_secondary_x_on_apply = -1920;
    mock.shift_secondary_y_on_apply = 16;

    VerificationReport verify{};
    const auto res = RestoreFromJournalFile(mock, journal, &verify);
    Expect(res.ok && verify.ok && !std::filesystem::exists(journal),
           "non-overlapping secondary position normalization should pass verification");
  }

  // 4. Secondary monitor accidentally overlapping primary fails verification.
  {
    MockTopologyBackend mock;
    auto p1 = MakePhysical(16, 0, true, 0, 2560, 1440, 0x10AC, 0xA105, "\\\\?\\DISPLAY#MAIN#105");
    auto p2 = MakePhysical(17, 1, false, 2560, 1920, 1080, 0x1E6D, 0xA106, "\\\\?\\DISPLAY#SIDE#106");
    mock.state.targets = {p1, p2};
    Expect(SnapshotBeforeSession(mock, journal).ok, "overlap snapshot failed");

    mock.state.targets[0].active = false;
    mock.state.targets[0].primary = false;
    mock.state.targets[1].active = false;
    mock.state.targets.push_back(MakeVdd(1, 0, true, 0));
    // Shift secondary into [100..2020], overlapping primary [0..2560].
    mock.shift_secondary_x_on_apply = -2460;

    VerificationReport verify{};
    const auto res = RestoreFromJournalFile(mock, journal, &verify);
    Expect(!res.ok && res.action == "verification_failed" && std::filesystem::exists(journal),
           "overlapping secondary collapse must fail verification");
    std::string rm_err;
    Expect(RemoveJournal(journal, &rm_err), "cleanup failed");
  }

  // 5. Independent display not in snapshot stays strictly checked (refresh drop fails).
  {
    MockTopologyBackend mock;
    auto saved_primary =
        MakePhysical(16, 0, true, 0, 2560, 1440, 0x10AC, 0xA107, "\\\\?\\DISPLAY#MAIN#107");
    mock.state.targets = {saved_primary};
    Expect(SnapshotBeforeSession(mock, journal).ok, "independent display snapshot failed");

    auto indep_side =
        MakePhysical(18, 1, false, 2560, 1920, 1080, 0x1E6D, 0xA108, "\\\\?\\DISPLAY#INDEP#108");
    indep_side.refresh_num = 144000;
    indep_side.refresh_den = 1000;
    mock.state.targets = {saved_primary, indep_side, MakeVdd(1, 2, true, 4480)};
    mock.override_physical_refresh_num = 59940;
    mock.override_physical_refresh_den = 1000;

    VerificationReport verify{};
    const auto res = RestoreFromJournalFile(mock, journal, &verify);
    Expect(!res.ok && res.action == "verification_failed" && std::filesystem::exists(journal),
           "degraded independent physical display must fail strict verification");
    std::string rm_err;
    Expect(RemoveJournal(journal, &rm_err), "cleanup failed");
  }
}

void TestRelayoutLimiter() {
  using Clock = RelayoutLimiter::Clock;
  using Ms = RelayoutLimiter::Duration;
  RelayoutLimiter::Config cfg{};
  cfg.min_interval = Ms(500);
  cfg.window = Ms(10000);
  cfg.max_events_per_window = 3;
  cfg.cooldown = Ms(15000);
  RelayoutLimiter limiter(cfg);

  const auto t0 = Clock::time_point{};
  Expect(limiter.TryAcquire(t0) == RelayoutLimiter::Decision::kAllow, "first event should pass");
  Expect(limiter.TryAcquire(t0 + Ms(100)) == RelayoutLimiter::Decision::kDebounced,
         "rapid burst within min_interval should debounce");
  Expect(limiter.RetryAfter(t0 + Ms(100)) == Ms(400), "debounce RetryAfter mismatch");

  Expect(limiter.TryAcquire(t0 + Ms(600)) == RelayoutLimiter::Decision::kAllow, "second event should pass");
  Expect(limiter.TryAcquire(t0 + Ms(1200)) == RelayoutLimiter::Decision::kAllow, "third event should pass");
  // 4th event inside 10s window trips storm cooldown!
  Expect(limiter.TryAcquire(t0 + Ms(2000)) == RelayoutLimiter::Decision::kCooldownActive,
         "4th event in window should trigger cooldown");
  Expect(limiter.InCooldown(t0 + Ms(5000)), "limiter should stay in cooldown");
  Expect(limiter.RetryAfter(t0 + Ms(5000)) == Ms(12000), "cooldown RetryAfter mismatch");
  Expect(limiter.TryAcquire(t0 + Ms(16999)) == RelayoutLimiter::Decision::kCooldownActive,
         "event before cooldown expiry should stay blocked");

  // After cooldown expires (t0 + 17000ms), accepts cleanly again.
  Expect(limiter.TryAcquire(t0 + Ms(17000)) == RelayoutLimiter::Decision::kAllow,
         "event after cooldown should pass");
  Expect(limiter.accepted_count() == 4 && limiter.suppressed_count() == 3 &&
             limiter.cooldown_trips() == 1 && !limiter.CircuitOpen(),
         "RelayoutLimiter counters mismatch");

  // Second storm reaches max_cooldown_trips (2) -> circuit opens permanently until Reset().
  Expect(limiter.TryAcquire(t0 + Ms(17600)) == RelayoutLimiter::Decision::kAllow,
         "second-wave event 2 should pass");
  Expect(limiter.TryAcquire(t0 + Ms(18200)) == RelayoutLimiter::Decision::kAllow,
         "second-wave event 3 should pass");
  Expect(limiter.TryAcquire(t0 + Ms(18800)) == RelayoutLimiter::Decision::kCircuitOpen,
         "second storm should trip kCircuitOpen");
  Expect(limiter.CircuitOpen() && limiter.cooldown_trips() == 2 &&
             !limiter.InCooldown(t0 + Ms(19000)),
         "RelayoutLimiter did not enter open-circuit state");
  Expect(limiter.TryAcquire(t0 + Ms(3600000)) == RelayoutLimiter::Decision::kCircuitOpen,
         "open circuit must stay tripped until Reset()");

  limiter.Reset();
  Expect(limiter.accepted_count() == 0 && limiter.suppressed_count() == 0 &&
             limiter.cooldown_trips() == 0 && !limiter.CircuitOpen() &&
             !limiter.InCooldown(t0 + Ms(5000)),
         "RelayoutLimiter::Reset did not clear state");
  Expect(limiter.TryAcquire(t0 + Ms(3600000)) == RelayoutLimiter::Decision::kAllow,
         "event after Reset() should pass");

  // max_cooldown_trips == 0 disables circuit-open tripping for backward compatibility.
  RelayoutLimiter::Config unlimited_cfg = cfg;
  unlimited_cfg.max_cooldown_trips = 0;
  RelayoutLimiter unlimited(unlimited_cfg);
  auto cursor = t0;
  for (int trip = 1; trip <= 3; ++trip) {
    Expect(unlimited.TryAcquire(cursor) == RelayoutLimiter::Decision::kAllow,
           "unlimited limiter event 1 failed");
    Expect(unlimited.TryAcquire(cursor + Ms(600)) == RelayoutLimiter::Decision::kAllow,
           "unlimited limiter event 2 failed");
    Expect(unlimited.TryAcquire(cursor + Ms(1200)) == RelayoutLimiter::Decision::kAllow,
           "unlimited limiter event 3 failed");
    Expect(unlimited.TryAcquire(cursor + Ms(1800)) == RelayoutLimiter::Decision::kCooldownActive,
           "unlimited limiter should stay in kCooldownActive, not kCircuitOpen");
    Expect(!unlimited.CircuitOpen(), "max_cooldown_trips=0 must never open circuit");
    cursor += Ms(1800) + unlimited_cfg.cooldown + Ms(100);
  }
  Expect(unlimited.cooldown_trips() == 3, "unlimited limiter cooldown_trips mismatch");
}

void TestMultiDeviceRecoveryMatrix() {
  ScopedTempDir tmp("lume-topo-matrix");
  const auto journal_path = tmp.path / "matrix.journal";

  // Table-driven device matrix: portrait primary, non-60Hz high refresh, 4K, negative-coord left secondary.
  struct MatrixCase {
    const char* name;
    std::vector<DisplayTarget> saved_targets;
  };
  auto make_portrait = [&]() {
    auto p = MakePhysical(10, 0, true, 0, 1080, 1920, 0x10AC, 0x1001, "\\\\?\\DISPLAY#PORTRAIT#0");
    p.rotation = Rotation::kRotate90;
    return p;
  };
  auto make_high_hz = [&]() {
    auto p = MakePhysical(11, 0, true, 0, 2560, 1600, 0x0610, 0x2002, "\\\\?\\DISPLAY#HIGHHZ#0");
    p.refresh_num = 240000;
    p.refresh_den = 1000;
    return p;
  };
  auto make_4k = [&]() {
    auto p = MakePhysical(12, 0, true, 0, 3840, 2160, 0x1E6D, 0x3003, "\\\\?\\DISPLAY#UHD4K#0");
    p.refresh_num = 144000;
    p.refresh_den = 1000;
    return p;
  };
  auto make_neg_left_primary = [&]() {
    return MakePhysical(13, 0, true, 0, 2560, 1440, 0x10AC, 0x4001, "\\\\?\\DISPLAY#RIGHTMAIN#0");
  };
  auto make_neg_left_side = [&]() {
    auto p = MakePhysical(14, 1, false, -1920, 1920, 1080, 0x1E6D, 0x4002, "\\\\?\\DISPLAY#LEFTSIDE#1");
    p.pos_y = 120;
    return p;
  };

  const std::vector<MatrixCase> cases = {
      {"portrait_primary", {make_portrait()}},
      {"non60_high_refresh", {make_high_hz()}},
      {"uhd_4k_primary", {make_4k()}},
      {"negative_left_secondary", {make_neg_left_primary(), make_neg_left_side()}},
  };

  for (const auto& tc : cases) {
    MockTopologyBackend mock;
    mock.state.targets = tc.saved_targets;
    Expect(SnapshotBeforeSession(mock, journal_path).ok, tc.name);

    // Scramble live state: disable all physical displays, reset coords/rotation, attach active VDD.
    for (auto& t : mock.state.targets) {
      t.active = false;
      t.primary = false;
      t.pos_x = 0;
      t.pos_y = 0;
      t.rotation = Rotation::kIdentity;
    }
    auto vdd = MakeVdd(1, 0, true, 0);
    vdd.primary = true;
    mock.state.targets.push_back(vdd);

    VerificationReport verify{};
    const auto res = RestoreFromJournalFile(mock, journal_path, &verify);
    Expect(res.ok && res.changed && verify.ok && verify.active_vdd_count == 0, tc.name);
    Expect(!std::filesystem::exists(journal_path), tc.name);
    for (size_t i = 0; i < tc.saved_targets.size(); ++i) {
      Expect(SameLayout(tc.saved_targets[i], mock.state.targets[i], RefreshMatchMode::kExact), tc.name);
    }
  }

  // Identical dual physical monitors (same EDID): exact connector/path match preserved.
  {
    MockTopologyBackend mock;
    auto left = MakePhysical(21, 1, false, -2560, 2560, 1440, 0x10AC, 0x9999, "\\\\?\\DISPLAY#SAME#PORT1");
    left.connector_instance = 1;
    left.stable_key = MakeStableTargetKey(left.device_path, left.edid_mfg_id, left.edid_product_id,
                                          left.output_technology, left.connector_instance, left.target_id);
    auto right = MakePhysical(22, 0, true, 0, 2560, 1440, 0x10AC, 0x9999, "\\\\?\\DISPLAY#SAME#PORT2");
    right.connector_instance = 2;
    right.stable_key = MakeStableTargetKey(right.device_path, right.edid_mfg_id, right.edid_product_id,
                                           right.output_technology, right.connector_instance, right.target_id);
    mock.state.targets = {left, right};
    Expect(SnapshotBeforeSession(mock, journal_path).ok, "dual identical snapshot failed");

    // Disable both physical displays and attach VDD; keep distinct paths/connectors.
    mock.state.targets[0].active = false;
    mock.state.targets[0].pos_x = 0;
    mock.state.targets[1].active = false;
    mock.state.targets[1].primary = false;
    mock.state.targets.push_back(MakeVdd(1, 0, true, 0));

    VerificationReport verify{};
    const auto res = RestoreFromJournalFile(mock, journal_path, &verify);
    Expect(res.ok && verify.ok && verify.restored_active == 2,
           "identical dual monitors exact match failed");
    Expect(mock.state.targets[0].pos_x == -2560 && !mock.state.targets[0].primary &&
               mock.state.targets[1].pos_x == 0 && mock.state.targets[1].primary,
           "identical dual monitors swapped positions or primary");
  }

  // Identical dual physical monitors: ambiguous match skipped cleanly without mis-assignment.
  {
    MockTopologyBackend mock;
    auto saved_a = MakePhysical(31, 0, true, 0, 2560, 1440, 0x10AC, 0x8888, "\\\\?\\DISPLAY#SAME#OLD_A");
    saved_a.connector_instance = 0;
    saved_a.stable_key = MakeStableTargetKey(saved_a.device_path, saved_a.edid_mfg_id, saved_a.edid_product_id,
                                             saved_a.output_technology, saved_a.connector_instance, saved_a.target_id);
    mock.state.targets = {saved_a};
    Expect(SnapshotBeforeSession(mock, journal_path).ok, "ambiguous snapshot failed");

    // Live system has two identical monitors with new paths and the same EDID/tech/connector -> pass 1 ambiguous.
    auto live_1 = MakePhysical(41, 0, false, 0, 2560, 1440, 0x10AC, 0x8888, "\\\\?\\DISPLAY#SAME#NEW_1");
    live_1.connector_instance = 0;
    live_1.active = false;
    live_1.stable_key = MakeStableTargetKey(live_1.device_path, live_1.edid_mfg_id, live_1.edid_product_id,
                                            live_1.output_technology, live_1.connector_instance, live_1.target_id);
    auto live_2 = MakePhysical(42, 1, false, 2560, 2560, 1440, 0x10AC, 0x8888, "\\\\?\\DISPLAY#SAME#NEW_2");
    live_2.connector_instance = 0;
    live_2.active = false;
    live_2.stable_key = MakeStableTargetKey(live_2.device_path, live_2.edid_mfg_id, live_2.edid_product_id,
                                            live_2.output_technology, live_2.connector_instance, live_2.target_id);
    std::vector<bool> claimed(2, false);
    const auto ambiguous = display_topology::detail::FindMatchingTargetIndex(
        saved_a, {live_1, live_2}, claimed, true);
    Expect(!ambiguous.has_value(), "ambiguous identical monitor pair must be skipped");

    mock.state.targets = {live_1, live_2, MakeVdd(1, 0, true, 0)};
    VerificationReport verify{};
    const auto res = RestoreFromJournalFile(mock, journal_path, &verify);
    Expect(res.ok && res.action == "restored_fallback_physical" && verify.ok &&
               verify.missing_targets == 1 && verify.active_vdd_count == 0,
           "ambiguous identical monitors did not fall back safely");
  }

  // Original refresh rate vanished: reject_refresh_match downgrades Hz and verify_restored still passes.
  {
    MockTopologyBackend mock;
    auto panel = MakePhysical(50, 0, true, 0, 2560, 1440, 0x10AC, 0x5050, "\\\\?\\DISPLAY#VRR#0");
    panel.refresh_num = 165000;
    panel.refresh_den = 1000;
    mock.state.targets = {panel};
    Expect(SnapshotBeforeSession(mock, journal_path).ok, "refresh downgrade snapshot failed");

    mock.state.targets[0].active = false;
    mock.state.targets[0].primary = false;
    mock.state.targets[0].refresh_num = 120000;  // 165Hz mode disappeared; panel now exposes 120Hz.
    mock.state.targets[0].refresh_den = 1000;
    mock.state.targets.push_back(MakeVdd(1, 0, true, 0));
    mock.reject_refresh_match = true;

    VerificationReport verify{};
    const auto res = RestoreFromJournalFile(mock, journal_path, &verify);
    Expect(res.ok && res.changed && verify.ok && mock.refresh_fallback_calls == 1,
           "vanished refresh rate downgrade recovery failed");
    Expect(!std::filesystem::exists(journal_path),
           "journal should be removed after verified refresh-downgrade recovery");
    Expect(mock.state.targets[0].refresh_num == 120000 &&
               SameLayout(panel, mock.state.targets[0], RefreshMatchMode::kAnyValid) &&
               !SameLayout(panel, mock.state.targets[0], RefreshMatchMode::kTolerant) &&
               !SameLayout(panel, mock.state.targets[0], RefreshMatchMode::kExact),
           "SameLayout RefreshMatchMode semantics mismatch");
  }

  // First fail_apply=true preserves journal -> second retry succeeds and cleans journal.
  {
    MockTopologyBackend mock;
    auto panel = MakePhysical(60, 0, true, 0, 1920, 1080, 0x10AC, 0x6060, "\\\\?\\DISPLAY#RETRY#0");
    mock.state.targets = {panel};
    Expect(SnapshotBeforeSession(mock, journal_path).ok, "retry snapshot failed");

    mock.state.targets[0].active = false;
    mock.state.targets[0].primary = false;
    mock.state.targets.push_back(MakeVdd(1, 0, true, 0));
    mock.fail_apply = true;

    const auto first = RestoreFromJournalFile(mock, journal_path);
    Expect(!first.ok && first.action == "apply_failed" && std::filesystem::exists(journal_path),
           "failed apply must retain journal for retry");

    mock.fail_apply = false;
    VerificationReport verify{};
    const auto second = RestoreFromJournalFile(mock, journal_path, &verify);
    Expect(second.ok && second.changed && verify.ok && !std::filesystem::exists(journal_path) &&
               mock.state.targets[0].active && mock.state.targets[0].primary &&
               !mock.state.targets[1].active,
           "second retry after transient apply failure did not succeed");
  }

  // Privileged recovery journal discovery prefers ProgramFiles recovery journal & rejects symlinks.
  {
    ScopedTempDir priv("lume-priv-journal");
    const auto fallback = tmp.path / "local-fallback.journal";
    Expect(FindPreferredRecoveryJournalInDir(priv.path, fallback) == fallback,
           "empty privileged dir should fall back to local journal");

    const auto std_journal = priv.path / "vdd-recovery-ROOT~DISPLAY~0001.journal";
    {
      std::ofstream out(std_journal);
      out << "stub\n";
    }
    Expect(FindPreferredRecoveryJournalInDir(priv.path, fallback) == std_journal,
           "FindPreferredRecoveryJournalInDir missed vdd-recovery-*.journal");
    Expect(mit_vdd::RecoveryJournalBinding(std_journal.filename().wstring()) == L"ROOT\\DISPLAY\\0001",
           "RecoveryJournalBinding failed on vdd-recovery prefix");

    const auto alt_journal = priv.path / "vdd-mit-recovery-ROOT~DISPLAY~0000.journal";
    {
      std::ofstream out(alt_journal);
      out << "stub\n";
    }
    Expect(FindPreferredRecoveryJournalInDir(priv.path, fallback) == alt_journal,
           "FindPreferredRecoveryJournalInDir missed vdd-mit-recovery-*.journal");
    Expect(mit_vdd::RecoveryJournalBinding(alt_journal.filename().wstring()) == L"ROOT\\DISPLAY\\0000",
           "RecoveryJournalBinding failed on vdd-mit-recovery prefix");

#ifndef _WIN32
    ScopedTempDir sym_dir("lume-priv-sym");
    const auto sym_journal = sym_dir.path / "vdd-mit-recovery-ROOT~DISPLAY~9999.journal";
    std::filesystem::create_symlink(alt_journal, sym_journal);
    Expect(FindPreferredRecoveryJournalInDir(sym_dir.path, fallback) == fallback,
           "FindPreferredRecoveryJournalInDir must ignore symlinked journals");
#endif
  }
}

enum TestScanLineOrdering : uint32_t {
  kUnspecified = 0,
  kProgressive = 1,
  kInterlaced = 2,
};

struct TestRational {
  uint32_t Numerator = 0;
  uint32_t Denominator = 0;
};

struct TestTargetInfo {
  uint32_t id = 0;
  TestRational refreshRate{};
  TestScanLineOrdering scanLineOrdering = TestScanLineOrdering::kUnspecified;
};

struct TestPathInfo {
  TestTargetInfo targetInfo{};
};

struct RecordedCall {
  uint32_t flags = 0;
  std::vector<TestPathInfo> paths;
};

void TestSetDisplayConfigFallbackParametersAndIndependentProtection() {
  // 1. Direct verification of SetDisplayConfig parameters during refresh fallback:
  //    - restored path sets BOTH refreshRate == 0/0 AND scanLineOrdering == UNSPECIFIED
  //    - preserved independent physical path retains exact refreshRate AND scanLineOrdering.
  {
    constexpr uint32_t kValidate = 0x1;
    constexpr uint32_t kApply = 0x2;

    std::vector<TestPathInfo> paths(2);
    paths[0].targetInfo = {50, {165000, 1000}, kProgressive};  // restored target (vanished 165Hz)
    paths[1].targetInfo = {51, {144000, 1000}, kProgressive};  // unaffected independent physical display
    const std::vector<bool> preserve_paths = {false, true};

    std::vector<RecordedCall> calls;
    auto fake_set_config = [&](uint32_t flags) -> long {
      calls.push_back({flags, paths});
      // Enforce real Win32 SetDisplayConfig rule: 0/0 refreshRate MUST pair with UNSPECIFIED scanline ordering.
      for (const auto& p : paths) {
        if (p.targetInfo.refreshRate.Numerator == 0 && p.targetInfo.refreshRate.Denominator == 0 &&
            p.targetInfo.scanLineOrdering != kUnspecified) {
          return 87;  // ERROR_INVALID_PARAMETER
        }
      }
      // Reject vanished 165Hz on restored path 0.
      if (paths[0].targetInfo.refreshRate.Numerator == 165000 &&
          paths[0].targetInfo.refreshRate.Denominator == 1000) {
        return 31;  // ERROR_GEN_FAILURE
      }
      return 0;  // ERROR_SUCCESS
    };

    bool used_fallback = false;
    bool failed_in_validate = false;
    const long rc = display_topology::detail::ValidateAndApplyDisplayConfig(
        paths, preserve_paths, kUnspecified, kValidate, kApply, /*validate_only=*/false,
        fake_set_config, &used_fallback, &failed_in_validate);
    Expect(rc == 0 && used_fallback && !failed_in_validate && calls.size() == 3,
           "ValidateAndApplyDisplayConfig did not perform validate -> fallback validate -> apply");

    // Call 0: initial validate with original 165Hz / 144Hz progressive.
    Expect(calls[0].flags == kValidate &&
               calls[0].paths[0].targetInfo.refreshRate.Numerator == 165000 &&
               calls[0].paths[0].targetInfo.scanLineOrdering == kProgressive &&
               calls[0].paths[1].targetInfo.refreshRate.Numerator == 144000 &&
               calls[0].paths[1].targetInfo.scanLineOrdering == kProgressive,
           "initial validate call arguments mismatch");

    // Call 1 (fallback validate) and Call 2 (apply):
    // Restored path 0 MUST have 0/0 refresh AND UNSPECIFIED scanLineOrdering;
    // Preserved independent path 1 MUST retain exact 144000/1000 AND kProgressive!
    for (size_t c : {size_t{1}, size_t{2}}) {
      Expect(calls[c].flags == (c == 1 ? kValidate : kApply), "unexpected SetDisplayConfig flags");
      Expect(calls[c].paths[0].targetInfo.refreshRate.Numerator == 0 &&
                 calls[c].paths[0].targetInfo.refreshRate.Denominator == 0 &&
                 calls[c].paths[0].targetInfo.scanLineOrdering == kUnspecified,
             "fallback path must clear BOTH refreshRate (0/0) AND scanLineOrdering (UNSPECIFIED)");
      Expect(calls[c].paths[1].targetInfo.refreshRate.Numerator == 144000 &&
                 calls[c].paths[1].targetInfo.refreshRate.Denominator == 1000 &&
                 calls[c].paths[1].targetInfo.scanLineOrdering == kProgressive,
             "preserved independent display lost its refreshRate or scanLineOrdering during fallback");
    }

    // Also verify all-preserved paths are never mutated by ClearRefreshForFallback.
    std::vector<TestPathInfo> all_preserved(1);
    all_preserved[0].targetInfo = {52, {144000, 1000}, kInterlaced};
    Expect(!display_topology::detail::ClearRefreshForFallback(
               all_preserved, std::vector<bool>{true}, kUnspecified) &&
               all_preserved[0].targetInfo.refreshRate.Numerator == 144000 &&
               all_preserved[0].targetInfo.scanLineOrdering == kInterlaced,
           "ClearRefreshForFallback mutated a preserved display path");

    // Apply-time rejection after initial validate passes also triggers fallback with re-validate.
    std::vector<TestPathInfo> apply_retry_paths(2);
    apply_retry_paths[0].targetInfo = {60, {165000, 1000}, kProgressive};
    apply_retry_paths[1].targetInfo = {61, {144000, 1000}, kProgressive};
    std::vector<RecordedCall> apply_retry_calls;
    auto fail_apply_165 = [&](uint32_t flags) -> long {
      apply_retry_calls.push_back({flags, apply_retry_paths});
      for (const auto& p : apply_retry_paths) {
        if (p.targetInfo.refreshRate.Numerator == 0 && p.targetInfo.refreshRate.Denominator == 0 &&
            p.targetInfo.scanLineOrdering != kUnspecified) {
          return 87;
        }
      }
      if (flags == kApply && apply_retry_paths[0].targetInfo.refreshRate.Numerator == 165000) {
        return 31;
      }
      return 0;
    };
    used_fallback = false;
    failed_in_validate = false;
    const long rc2 = display_topology::detail::ValidateAndApplyDisplayConfig(
        apply_retry_paths, preserve_paths, kUnspecified, kValidate, kApply, /*validate_only=*/false,
        fail_apply_165, &used_fallback, &failed_in_validate);
    Expect(rc2 == 0 && used_fallback && !failed_in_validate && apply_retry_calls.size() == 4 &&
               apply_retry_calls.back().paths[0].targetInfo.refreshRate.Numerator == 0 &&
               apply_retry_calls.back().paths[0].targetInfo.refreshRate.Denominator == 0 &&
               apply_retry_calls.back().paths[0].targetInfo.scanLineOrdering == kUnspecified &&
               apply_retry_calls.back().paths[1].targetInfo.refreshRate.Numerator == 144000 &&
               apply_retry_calls.back().paths[1].targetInfo.scanLineOrdering == kProgressive,
           "apply-time fallback did not re-validate with 0/0 + UNSPECIFIED while preserving independent path");
  }

  // 2. End-to-end RestoreFromJournalFile: restored monitor uses refresh fallback (165Hz -> 120Hz)
  //    while an unaffected independent physical display (not in snapshot) retains 144Hz untouched.
  {
    ScopedTempDir tmp("lume-topo-indep-fallback");
    const auto journal_path = tmp.path / "indep-fallback.journal";
    MockTopologyBackend mock;
    auto main_panel =
        MakePhysical(70, 0, true, 0, 2560, 1440, 0x10AC, 0x7001, "\\\\?\\DISPLAY#MAIN#70");
    main_panel.refresh_num = 165000;
    main_panel.refresh_den = 1000;
    mock.state.targets = {main_panel};
    Expect(SnapshotBeforeSession(mock, journal_path).ok, "independent fallback snapshot failed");

    auto indep_panel =
        MakePhysical(71, 1, false, 2560, 1920, 1080, 0x1E6D, 0x7002, "\\\\?\\DISPLAY#INDEP#71");
    indep_panel.refresh_num = 144000;
    indep_panel.refresh_den = 1000;

    auto live_main = main_panel;
    live_main.active = false;
    live_main.primary = false;
    live_main.refresh_num = 120000;  // 165Hz mode vanished on restored monitor.
    live_main.refresh_den = 1000;
    mock.state.targets = {live_main, indep_panel, MakeVdd(1, 2, true, 4480)};
    mock.reject_refresh_match = true;

    VerificationReport verify{};
    const auto res = RestoreFromJournalFile(mock, journal_path, &verify);
    Expect(res.ok && verify.ok && !std::filesystem::exists(journal_path),
           "restored monitor fallback should succeed when independent physical display stays intact");
    Expect(mock.last_request.restored_targets.size() == 3 &&
               mock.last_request.restored_targets[0] && !mock.last_request.restored_targets[1] &&
               !mock.last_request.restored_targets[2],
           "ApplyRequest::restored_targets mask did not isolate restored vs independent targets");
    Expect(mock.state.targets[0].refresh_num == 120000 &&
               mock.state.targets[1].refresh_num == 144000 &&
               mock.state.targets[1].refresh_den == 1000,
           "unaffected independent physical display refresh rate was altered during fallback");

    // 3. Negative control: if the unaffected independent physical display IS downgraded (144Hz -> 60Hz)
    //    during fallback, post-restore verification MUST FAIL and retain the journal.
    mock.state.targets = {main_panel};
    Expect(SnapshotBeforeSession(mock, journal_path).ok, "negative independent snapshot failed");
    mock.state.targets = {live_main, indep_panel, MakeVdd(1, 2, true, 4480)};
    mock.reject_refresh_match = true;
    mock.degrade_independent_refresh_on_apply = true;

    VerificationReport bad_verify{};
    const auto bad_res = RestoreFromJournalFile(mock, journal_path, &bad_verify);
    Expect(!bad_res.ok && bad_res.action == "verification_failed" && !bad_verify.ok &&
               std::filesystem::exists(journal_path),
           "degraded unaffected independent physical display must fail verification even during fallback");
    const bool flagged_indep = std::any_of(
        bad_verify.issues.begin(), bad_verify.issues.end(), [&](const std::string& issue) {
          return issue == ("display_layout_not_restored:" + indep_panel.stable_key);
        });
    Expect(flagged_indep, "verification issues must identify the degraded independent display");
  }

  // 4. Two-monitor snapshot where Monitor A needs fallback (mode vanished) while Monitor B is
  //    ALREADY active at exact 144Hz in the live state:
  //    (a) Monitor B stays preserve=true so ClearRefreshForFallback never clears its refresh/scanline;
  //    (b) Monitor B retains exact 144Hz on success;
  //    (c) negative control: downgrading Monitor B to 60Hz during fallback FAILS verification and keeps journal.
  {
    ScopedTempDir tmp("lume-topo-snapshot-unchanged-fallback");
    const auto journal_path = tmp.path / "snapshot-unchanged-fallback.journal";
    MockTopologyBackend mock;
    auto monitor_a =
        MakePhysical(80, 0, true, 0, 2560, 1440, 0x10AC, 0x8001, "\\\\?\\DISPLAY#SNAP_A#80");
    monitor_a.refresh_num = 165000;
    monitor_a.refresh_den = 1000;
    auto monitor_b =
        MakePhysical(81, 1, false, 2560, 1920, 1080, 0x1E6D, 0x8002, "\\\\?\\DISPLAY#SNAP_B#81");
    monitor_b.refresh_num = 144000;
    monitor_b.refresh_den = 1000;
    mock.state.targets = {monitor_a, monitor_b};
    Expect(SnapshotBeforeSession(mock, journal_path).ok, "two-monitor unchanged snapshot failed");

    auto live_a = monitor_a;
    live_a.active = false;
    live_a.primary = false;
    live_a.refresh_num = 120000;  // 165Hz mode vanished on Monitor A.
    live_a.refresh_den = 1000;
    // Monitor B is ALREADY active at exact saved layout & 144Hz (even on a reassigned live source_id=0!).
    auto live_b = monitor_b;
    live_b.source_id = 0;
    mock.state.targets = {live_a, live_b, MakeVdd(1, 2, true, 4480)};
    mock.reject_refresh_match = true;

    VerificationReport verify{};
    const auto res = RestoreFromJournalFile(mock, journal_path, &verify);
    Expect(res.ok && res.changed && verify.ok && !std::filesystem::exists(journal_path),
           "two-monitor snapshot fallback should succeed while preserving unchanged Monitor B");
    Expect(mock.last_request.restored_targets.size() == 3 &&
               mock.last_request.restored_targets[0] &&
               !mock.last_request.restored_targets[1] &&
               !mock.last_request.restored_targets[2],
           "unchanged snapshot Monitor B must not be marked restored in ApplyRequest::restored_targets");
    Expect(!display_topology::detail::ShouldPreserveTargetOnApply(mock.last_request, 0) &&
               display_topology::detail::ShouldPreserveTargetOnApply(mock.last_request, 1),
           "ShouldPreserveTargetOnApply must preserve unchanged snapshot Monitor B only");

    // (a) Feed the exact preserve_paths derived from mock.last_request into ClearRefreshForFallback:
    //     Monitor A (restored) gets cleared to 0/0 + kUnspecified; Monitor B stays 144000/1000 + kProgressive.
    std::vector<TestPathInfo> fallback_paths;
    std::vector<bool> fallback_preserve;
    for (size_t idx = 0; idx < mock.last_request.desired_targets.size(); ++idx) {
      const auto& t = mock.last_request.desired_targets[idx];
      if (!t.active) continue;
      TestPathInfo path{};
      path.targetInfo = {t.target_id, {t.refresh_num, t.refresh_den}, kProgressive};
      fallback_paths.push_back(path);
      fallback_preserve.push_back(
          display_topology::detail::ShouldPreserveTargetOnApply(mock.last_request, idx));
    }
    Expect(fallback_paths.size() == 2 && !fallback_preserve[0] && fallback_preserve[1],
           "active apply paths preserve mask mismatch for two-monitor snapshot");
    Expect(display_topology::detail::ClearRefreshForFallback(
               fallback_paths, fallback_preserve, kUnspecified),
           "ClearRefreshForFallback should clear Monitor A refresh");
    Expect(fallback_paths[0].targetInfo.refreshRate.Numerator == 0 &&
               fallback_paths[0].targetInfo.refreshRate.Denominator == 0 &&
               fallback_paths[0].targetInfo.scanLineOrdering == kUnspecified,
           "ClearRefreshForFallback did not clear Monitor A refresh/scanLineOrdering");
    Expect(fallback_paths[1].targetInfo.refreshRate.Numerator == 144000 &&
               fallback_paths[1].targetInfo.refreshRate.Denominator == 1000 &&
               fallback_paths[1].targetInfo.scanLineOrdering == kProgressive,
           "ClearRefreshForFallback cleared unchanged snapshot Monitor B refresh or scanLineOrdering");

    // (b) Monitor A fell back to 120Hz (with non-colliding source_id) while Monitor B retained exact 144Hz.
    Expect(mock.state.targets[0].active && mock.state.targets[0].refresh_num == 120000 &&
               mock.state.targets[0].source_id != mock.state.targets[1].source_id &&
               mock.state.targets[1].active && mock.state.targets[1].refresh_num == 144000 &&
               mock.state.targets[1].refresh_den == 1000 &&
               mock.state.targets[1].source_id == live_b.source_id,
           "unchanged snapshot Monitor B did not retain exact 144Hz and live source_id on success");

    // (c) Negative control: if Monitor B is downgraded to 60Hz during fallback, verification MUST FAIL
    //     under RefreshMatchMode::kExact and keep the journal.
    mock.state.targets = {monitor_a, monitor_b};
    Expect(SnapshotBeforeSession(mock, journal_path).ok,
           "two-monitor negative control snapshot failed");
    mock.state.targets = {live_a, live_b, MakeVdd(1, 2, true, 4480)};
    mock.reject_refresh_match = true;
    mock.degrade_independent_refresh_on_apply = true;

    VerificationReport bad_verify{};
    const auto bad_res = RestoreFromJournalFile(mock, journal_path, &bad_verify);
    Expect(!bad_res.ok && bad_res.action == "verification_failed" && !bad_verify.ok &&
               std::filesystem::exists(journal_path),
           "downgraded unchanged snapshot Monitor B must fail verification and keep journal");
    const bool flagged_b = std::any_of(
        bad_verify.issues.begin(), bad_verify.issues.end(), [&](const std::string& issue) {
          return issue == ("display_layout_not_restored:" + monitor_b.stable_key);
        });
    Expect(flagged_b, "verification issues must identify downgraded unchanged snapshot Monitor B");
    std::string rm_err;
    Expect(RemoveJournal(journal_path, &rm_err), "cleanup failed");

    // (d) Primary promotion edge case: if Monitor A is unplugged so Monitor B gets promoted to
    //     primary at (0,0), Monitor B changed layout and MUST be marked restored (not preserved).
    mock.degrade_independent_refresh_on_apply = false;
    mock.reject_refresh_match = false;
    mock.state.targets = {monitor_a, monitor_b};
    Expect(SnapshotBeforeSession(mock, journal_path).ok, "primary-promotion snapshot failed");
    mock.state.targets = {monitor_b, MakeVdd(1, 2, true, 0)};
    mock.state.targets[1].primary = true;
    VerificationReport promo_verify{};
    const auto promo_res = RestoreFromJournalFile(mock, journal_path, &promo_verify);
    Expect(promo_res.ok && promo_verify.ok && !std::filesystem::exists(journal_path) &&
               mock.last_request.restored_targets.size() == 2 &&
               mock.last_request.restored_targets[0] &&
               mock.state.targets[0].primary && mock.state.targets[0].pos_x == 0 &&
               mock.state.targets[0].pos_y == 0,
           "promoted snapshot Monitor B must be treated as restored rather than preserved");
  }
}

void TestWindowRescuePlannerAndExecutor() {
  MonitorInfo primary{1, {0, 0, 1920, 1080}, {0, 0, 1920, 1040}, 96, true, false, true};
  MonitorInfo vdd{2, {1920, 0, 5760, 2160}, {1920, 0, 5760, 2120}, 192, false, true, true};
  MonitorInfo detached{3, {5760, 0, 7680, 1080}, {5760, 0, 7680, 1040}, 96, false, false, false};

  MockWindowBackend backend;
  backend.monitors = {primary, vdd, detached};
  backend.windows = {
      // 1. Healthy window on primary physical -> untouched.
      {101, {100, 100, 900, 700}, 1, 96, true, false, false, false, false, true, true},
      // 2. HiDPI oversized window on active virtual VDD -> scaled 200%->100% & clamped to primary work area.
      {102, {2000, 80, 5600, 2080}, 2, 192, true, false, false, false, false, true, true},
      // 3. Window on detached monitor (monitor_id == 0) + maximized -> rescued & restored from maximized.
      {103, {6000, 50, 7600, 950}, 0, 96, true, false, true, false, false, true, true},
      // 4. Window marked on primary monitor but dragged completely off-screen -> rescued.
      {104, {-2500, -400, -1700, 200}, 1, 96, true, false, false, false, false, true, true},
      // 5. Ineligible windows (minimized, tool window, cloaked, hidden, untitled) -> skipped.
      {201, {2100, 100, 2900, 700}, 2, 96, true, true, false, false, false, true, true},
      {202, {2100, 100, 2900, 700}, 2, 96, true, false, false, true, false, true, true},
      {203, {2100, 100, 2900, 700}, 2, 96, true, false, false, false, true, true, true},
      {204, {2100, 100, 2900, 700}, 2, 96, false, false, false, false, false, true, true},
      {205, {2100, 100, 2900, 700}, 2, 96, true, false, false, false, false, true, false},
  };

  // Simulate WM_DPICHANGED drift bouncing window 102 back onto the VDD after first SetWindowPos!
  backend.drift_once_handle = 102;
  backend.drift_dx = 1900;
  backend.drift_dy = 300;

  const auto report = RescueStrandedWindows(backend);
  Expect(report.ok && report.planned == 3 && report.moved == 3 && report.failed == 0 &&
             report.already_safe == 1 && report.skipped_non_eligible == 5 &&
             report.settled_reapplied == 1,
         "RescueStrandedWindows report counts mismatch");

  // Verify every rescued window now lies strictly inside primary work area [0,0,1920,1040].
  for (uint64_t handle : {uint64_t{102}, uint64_t{103}, uint64_t{104}}) {
    Rect bounds{};
    Expect(backend.GetWindowBounds(handle, &bounds), "missing rescued window bounds");
    Expect(ContainsRect(primary.work_area, bounds), "rescued window not contained in primary work area");
  }
  // Verify window 101 was untouched and 103 restored from maximized.
  Expect(backend.windows[0].rect == Rect({100, 100, 900, 700}), "healthy window was moved");
  Expect(!backend.windows[2].maximized, "maximized rescued window was not restored");

  // Verify graceful failure when zero physical monitors exist.
  MockWindowBackend vdd_only;
  vdd_only.monitors = {vdd};
  vdd_only.windows = {backend.windows[1]};
  const auto no_phys = RescueStrandedWindows(vdd_only);
  Expect(!no_phys.ok && no_phys.error == "no_primary_physical_work_area",
         "RescueStrandedWindows did not reject missing physical target");

  // Verify batched settle slept once, and reverse Z-order moved bottom window (104) before top (102).
  Expect(backend.sleep_calls == 1 && backend.total_sleep_ms == 250,
         "RescueStrandedWindows did not perform single batched settle sleep");
  Expect(backend.executed_moves.size() == 4 &&
             backend.executed_moves[0].handle == 104 &&
             backend.executed_moves[1].handle == 103 &&
             backend.executed_moves[2].handle == 102 &&
             backend.executed_moves[3].handle == 102,
         "PlanWindowRescue reverse Z-order or settle sequence mismatch");

  // Mixed-DPI scaling, owner/own-process/tiny-window filtering, and delayed async resize settle.
  {
    MonitorInfo phys_100{1, {0, 0, 1920, 1080}, {0, 0, 1920, 1040}, 96, true, false, true};
    MonitorInfo vdd_150{2, {1920, 0, 4800, 1620}, {1920, 0, 4800, 1580}, 144, false, true, true};

    MockWindowBackend mixed;
    mixed.monitors = {phys_100, vdd_150};
    mixed.windows = {
        // Eligible top window on 150% VDD: 1200x900 at rel (150, 90) -> scales to 800x600 at (100, 60).
        {301, {2070, 90, 3270, 990}, 2, 144, true, false, false, false, false, true, true, false, false},
        // Eligible bottom window (exact 40x40 minimum threshold): should be rescued first (reverse Z-order).
        {302, {2000, 100, 2040, 140}, 2, 96, true, false, false, false, false, true, true, false, false},
        // Filtered: owned dialog (has_owner=true).
        {303, {2100, 100, 2700, 500}, 2, 144, true, false, false, false, false, true, true, true, false},
        // Filtered: own process window (own_process=true).
        {304, {2100, 100, 2700, 500}, 2, 144, true, false, false, false, false, true, true, false, true},
        // Filtered: tiny helper windows (< 40x40 on either axis).
        {305, {2100, 100, 2139, 300}, 2, 144, true, false, false, false, false, true, true, false, false},
        {306, {2100, 100, 2400, 139}, 2, 144, true, false, false, false, false, true, true, false, false},
        {307, {2100, 100, 2120, 120}, 2, 144, true, false, false, false, false, true, true, false, false},
    };
    // Simulate async app DPI blowup during SleepMs that pushes the title bar off-screen above primary!
    mixed.async_resize_handle = 301;
    mixed.async_resize_rect = {100, -80, 2100, 1150};

    RescueOptions opts{};
    opts.settle_delay_ms = 250;
    const auto r = RescueStrandedWindows(mixed, opts);
    Expect(r.ok && r.planned == 2 && r.moved == 2 && r.skipped_non_eligible == 5 &&
               r.settled_reapplied == 1 && mixed.sleep_calls == 1 && mixed.total_sleep_ms == 250,
           "mixed-DPI / filter / async settle report mismatch");
    // Reverse Z-order: 302 moved before 301, then settle reapplied 301 to exact scaled to_rect!
    Expect(mixed.executed_moves.size() == 3 &&
               mixed.executed_moves[0].handle == 302 &&
               mixed.executed_moves[1].handle == 301 &&
               mixed.executed_moves[2].handle == 301,
           "mixed-DPI reverse Z-order or settle execution mismatch");
    Rect final_301{};
    Expect(mixed.GetWindowBounds(301, &final_301) && final_301 == Rect({100, 60, 900, 660}),
           "async out-of-bounds DPI resize was not pulled back to scaled to_rect");
  }

  // User drag to safe visible work area during 250ms settle must NOT be undone (primary or secondary physical).
  {
    MonitorInfo phys_main{1, {0, 0, 1920, 1080}, {0, 0, 1920, 1040}, 96, true, false, true};
    MonitorInfo phys_side{2, {1920, 0, 3840, 1080}, {1920, 0, 3840, 1040}, 96, false, false, true};
    MonitorInfo virt_vdd{3, {3840, 0, 5760, 1080}, {3840, 0, 5760, 1040}, 96, false, true, true};

    // Case A: User drags rescued window to a safe visible position on primary monitor.
    MockWindowBackend drag_primary;
    drag_primary.monitors = {phys_main, phys_side, virt_vdd};
    drag_primary.windows = {
        {401, {3940, 100, 4740, 700}, 3, 96, true, false, false, false, false, true, true, false, false,
         {1111, 2222, "Notepad"}},
    };
    const Rect user_primary_drag{320, 140, 1120, 740};
    drag_primary.async_resize_handle = 401;
    drag_primary.async_resize_rect = user_primary_drag;
    const auto rep_a = RescueStrandedWindows(drag_primary);
    Rect obs_a{};
    Expect(rep_a.ok && rep_a.moved == 1 && rep_a.settled_reapplied == 0 &&
               drag_primary.executed_moves.size() == 1 &&
               drag_primary.GetWindowBounds(401, &obs_a) && obs_a == user_primary_drag,
           "settle pass undid a user drag inside primary safe work area");

    // Case B: User drags rescued window to a safe visible position on an active secondary physical monitor.
    MockWindowBackend drag_side;
    drag_side.monitors = {phys_main, phys_side, virt_vdd};
    drag_side.windows = {
        {402, {3940, 100, 4740, 700}, 3, 96, true, false, false, false, false, true, true, false, false,
         {1111, 2223, "Notepad"}},
    };
    const Rect user_side_drag{2000, 100, 2800, 700};
    drag_side.async_resize_handle = 402;
    drag_side.async_resize_rect = user_side_drag;
    const auto rep_b = RescueStrandedWindows(drag_side);
    Rect obs_b{};
    Expect(rep_b.ok && rep_b.moved == 1 && rep_b.settled_reapplied == 0 &&
               drag_side.executed_moves.size() == 1 &&
               drag_side.GetWindowBounds(402, &obs_b) && obs_b == user_side_drag,
           "settle pass undid a user drag onto secondary physical monitor safe work area");

    // Case C: User drags rescued window so it spans TWO active physical monitors with an accessible
    // title bar (not contained in either single work area) -> settle must NOT undo it after 250ms.
    MockWindowBackend drag_span;
    drag_span.monitors = {phys_main, phys_side, virt_vdd};
    drag_span.windows = {
        {403, {3940, 100, 4740, 700}, 3, 96, true, false, false, false, false, true, true, false, false,
         {1111, 2224, "Notepad"}},
    };
    const Rect user_span_drag{1520, 140, 2320, 740};
    drag_span.async_resize_handle = 403;
    drag_span.async_resize_rect = user_span_drag;
    const auto rep_c = RescueStrandedWindows(drag_span);
    Rect obs_c{};
    Expect(rep_c.ok && rep_c.moved == 1 && rep_c.settled_reapplied == 0 &&
               drag_span.executed_moves.size() == 1 &&
               drag_span.GetWindowBounds(403, &obs_c) && obs_c == user_span_drag,
           "settle pass undid a reachable user drag spanning two physical monitors");

    // Case D: Off-screen bounds after 250ms settle MUST still be pulled back.
    MockWindowBackend bounce_offscreen;
    bounce_offscreen.monitors = {phys_main, phys_side, virt_vdd};
    bounce_offscreen.windows = {
        {404, {3940, 100, 4740, 700}, 3, 96, true, false, false, false, false, true, true, false, false,
         {1111, 2225, "Notepad"}},
    };
    bounce_offscreen.async_resize_handle = 404;
    bounce_offscreen.async_resize_rect = {-2400, -400, -1600, 200};
    const auto rep_d = RescueStrandedWindows(bounce_offscreen);
    Rect obs_d{};
    Expect(rep_d.ok && rep_d.moved == 1 && rep_d.settled_reapplied == 1 &&
               bounce_offscreen.executed_moves.size() == 2 &&
               bounce_offscreen.GetWindowBounds(404, &obs_d) &&
               obs_d == bounce_offscreen.executed_moves[0].to_rect,
           "settle pass failed to pull back an off-screen window");

    // Case E: Window bouncing back onto the virtual VDD (even slightly overlapping a physical edge)
    // MUST still be pulled back after 250ms.
    MockWindowBackend bounce_vdd;
    bounce_vdd.monitors = {phys_main, phys_side, virt_vdd};
    bounce_vdd.windows = {
        {405, {3940, 100, 4740, 700}, 3, 96, true, false, false, false, false, true, true, false, false,
         {1111, 2226, "Notepad"}},
    };
    bounce_vdd.async_resize_handle = 405;
    bounce_vdd.async_resize_rect = {3740, 100, 4540, 700};  // 100px on phys_side, 700px on virt_vdd.
    const auto rep_e = RescueStrandedWindows(bounce_vdd);
    Rect obs_e{};
    Expect(rep_e.ok && rep_e.moved == 1 && rep_e.settled_reapplied == 1 &&
               bounce_vdd.executed_moves.size() == 2 &&
               bounce_vdd.GetWindowBounds(405, &obs_e) &&
               obs_e == bounce_vdd.executed_moves[0].to_rect,
           "settle pass failed to pull back a VDD-stranded window");

    // Case F: Async-blown-up window with title bar pushed above the monitor top edge (inaccessible)
    // MUST still be pulled back after 250ms.
    MockWindowBackend bounce_inaccessible;
    bounce_inaccessible.monitors = {phys_main, phys_side, virt_vdd};
    bounce_inaccessible.windows = {
        {406, {3940, 100, 4740, 700}, 3, 96, true, false, false, false, false, true, true, false, false,
         {1111, 2227, "Notepad"}},
    };
    bounce_inaccessible.async_resize_handle = 406;
    bounce_inaccessible.async_resize_rect = {100, -90, 2200, 1150};
    const auto rep_f = RescueStrandedWindows(bounce_inaccessible);
    Rect obs_f{};
    Expect(rep_f.ok && rep_f.moved == 1 && rep_f.settled_reapplied == 1 &&
               bounce_inaccessible.executed_moves.size() == 2 &&
               bounce_inaccessible.GetWindowBounds(406, &obs_f) &&
               obs_f == bounce_inaccessible.executed_moves[0].to_rect,
           "settle pass failed to pull back an async-blown-up inaccessible window");
  }

  // Recycled HWND (PID/TID/class changed) or closed HWND during 250ms sleep must skip second move.
  {
    MonitorInfo phys_main{1, {0, 0, 1920, 1080}, {0, 0, 1920, 1040}, 96, true, false, true};
    MonitorInfo virt_vdd{2, {1920, 0, 3840, 1080}, {1920, 0, 3840, 1040}, 96, false, true, true};

    // Case A: HWND destroyed and recycled to another process/thread/class (even with off-screen rect!).
    MockWindowBackend recycled;
    recycled.monitors = {phys_main, virt_vdd};
    recycled.windows = {
        {501, {2000, 100, 2800, 700}, 2, 96, true, false, false, false, false, true, true, false, false,
         {4242, 7001, "OldAppClass"}},
    };
    const Rect new_owner_rect{-2400, -400, -1600, 200};
    recycled.recycle_during_sleep_handle = 501;
    recycled.recycled_identity = {9999, 8002, "NewAppClass"};
    recycled.recycled_rect = new_owner_rect;
    const auto rep_rec = RescueStrandedWindows(recycled);
    Rect obs_rec{};
    Expect(rep_rec.ok && rep_rec.moved == 1 && rep_rec.settled_reapplied == 0 &&
               recycled.executed_moves.size() == 1 &&
               recycled.GetWindowBounds(501, &obs_rec) && obs_rec == new_owner_rect,
           "settle pass moved a recycled HWND belonging to a different window identity");

    // Case B: HWND closed/invalidated during settle sleep.
    MockWindowBackend closed;
    closed.monitors = {phys_main, virt_vdd};
    closed.windows = {
        {502, {2000, 100, 2800, 700}, 2, 96, true, false, false, false, false, true, true, false, false,
         {4242, 7002, "ClosingAppClass"}},
    };
    closed.close_during_sleep_handle = 502;
    const auto rep_closed = RescueStrandedWindows(closed);
    Expect(rep_closed.ok && rep_closed.moved == 1 && rep_closed.settled_reapplied == 0 &&
               closed.executed_moves.size() == 1,
           "settle pass attempted second move on a closed/invalid HWND");
  }
}

void TestHostDoctorEvaluationAndJson() {
  constexpr uint64_t kGiB = 1024ull * 1024ull * 1024ull;

  // Discrete GPU classification matrix.
  {
    Expect(IsDiscreteGpu("NVIDIA GeForce RTX 4070", 0x10DE, 12 * kGiB), "NVIDIA dGPU should match");
    Expect(!IsDiscreteGpu("NVIDIA GeForce GT 710", 0x10DE, 1 * kGiB), "NVIDIA <2GiB must be rejected");
    Expect(IsDiscreteGpu("Intel(R) Arc(TM) A770 Graphics", 0x8086, 16 * kGiB), "Intel Arc A should match");
    Expect(IsDiscreteGpu("Intel(R) Arc(TM) B580 Graphics", 0x8086, 12 * kGiB), "Intel Arc B should match");
    Expect(IsDiscreteGpu("Intel(R) Arc(TM) Pro A60", 0x8086, 12 * kGiB), "Intel Arc Pro A should match");
    Expect(!IsDiscreteGpu("Intel(R) Arc(TM) Graphics", 0x8086, 4 * kGiB), "Intel Arc iGPU must be rejected");
    Expect(!IsDiscreteGpu("Intel(R) Arc(TM) 140V GPU", 0x8086, 4 * kGiB), "Intel Arc 140V iGPU must be rejected");
    Expect(!IsDiscreteGpu("Intel(R) Iris(R) Xe Graphics", 0x8086, 4 * kGiB), "Intel Iris Xe must be rejected");
    Expect(!IsDiscreteGpu("Intel(R) UHD Graphics 770", 0x8086, 4 * kGiB), "Intel UHD must be rejected");
    Expect(IsDiscreteGpu("AMD Radeon RX 7800 XT", 0x1002, 16 * kGiB), "AMD RX desktop dGPU should match");
    Expect(IsDiscreteGpu("AMD Radeon RX 7900M", 0x1002, 16 * kGiB), "AMD 4-digit mobile dGPU should match");
    Expect(!IsDiscreteGpu("AMD Radeon(TM) Graphics", 0x1002, 4 * kGiB), "AMD Radeon(TM) Graphics iGPU must be rejected");
    Expect(!IsDiscreteGpu("AMD Radeon(TM) Vega 8 Graphics", 0x1002, 2 * kGiB), "AMD Vega iGPU must be rejected");
    Expect(!IsDiscreteGpu("AMD Radeon(TM) 780M", 0x1002, 4 * kGiB), "AMD 780M iGPU must be rejected");
    Expect(!IsDiscreteGpu("AMD Radeon 890M Graphics", 0x1002, 4 * kGiB), "AMD 890M iGPU must be rejected");
    Expect(!IsDiscreteGpu("AMD Radeon RX 6400", 0x1002, 1 * kGiB), "AMD <2GiB must be rejected");
    Expect(!IsDiscreteGpu("Microsoft Basic Render Driver", 0x1414, 4 * kGiB), "software adapter must be rejected");
  }

  // Generalized ROOT\DISPLAY\* conflict detection without brand words.
  {
    const DisplayDriverEntry third_party_idd{"Generic Display Adapter", "ROOT\\CUSTOM_IDD", "root\\display\\0003"};
    const DisplayDriverEntry owned_mttvdd{"MttVDD", "Root\\MttVDD", "ROOT\\DISPLAY\\0000"};
    const DisplayDriverEntry basic_display{"Microsoft Basic Display Adapter", "ROOT\\BASICDISPLAY", "ROOT\\BASICDISPLAY\\0000"};
    Expect(host_doctor::detail::IsConflictingVirtualDisplayDriver(third_party_idd),
           "non-MttVDD ROOT\\DISPLAY\\* must be flagged as conflicting");
    Expect(!host_doctor::detail::IsConflictingVirtualDisplayDriver(owned_mttvdd),
           "owned Root\\MttVDD must not be flagged as conflicting");
    Expect(!host_doctor::detail::IsConflictingVirtualDisplayDriver(basic_display),
           "ROOT\\BASICDISPLAY must not be flagged as conflicting");
  }

  // Healthy hardened host.
  {
    HostProbeData probe{};
    probe.platform = "windows";
    probe.remote_session = false;
    probe.session_name = "Console";
    probe.os_build = 22631;
    probe.smart_app_control = 0;
    probe.powershell_policy = "RemoteSigned";
    probe.wgc_supported = true;
    probe.display_drivers = {
        {"NVIDIA GeForce RTX", "PCI\\VEN_10DE&DEV_0001", "PCI\\VEN_10DE\\0001"},
        {"MttVDD Virtual Display", "Root\\MttVDD", "ROOT\\DISPLAY\\0000"},
    };
    probe.gpu_adapters = {
        {"NVIDIA GeForce RTX 4070", 0x10DE, false, true, true, 12 * kGiB},
    };
    probe.active_displays = {
        {"\\\\.\\DISPLAY1", false, 8},
    };
    probe.journal_exists = false;
    probe.vdd.binding_checked = true;
    probe.vdd.binding_exists = true;
    probe.vdd.binding_protected_acl = true;
    probe.vdd.binding_valid = true;
    probe.vdd.require_pipe_dacl = true;
    probe.vdd.bound_instance_id = "ROOT\\DISPLAY\\0000";
    probe.vdd.mttvdd_instance_count = 1;
    probe.vdd.binding_matches_present_instance = true;
    probe.vdd.pipe_checked = true;
    probe.vdd.pipe_reachable = true;
    probe.vdd.pipe_dacl_restricted = true;
    probe.vdd.pipe_owner_trusted = true;
    probe.vdd.pipe_driver_host_verified = true;

    const auto report = EvaluateHostDoctor(probe);
    Expect(report.overall_ok && report.fail_count == 0 && report.warn_count == 0 &&
               report.pass_count == 10,
           "healthy host did not pass all 10 doctor checks");
    Expect(report.facts.os_build == 22631 && report.facts.smart_app_control == 0 &&
               report.facts.powershell_policy == "RemoteSigned" &&
               report.facts.wgc_supported == std::optional<bool>(true) &&
               report.facts.has_discrete_gpu &&
               report.facts.discrete_gpu_name == "NVIDIA GeForce RTX 4070" &&
               report.facts.discrete_gpu_vram_bytes == 12 * kGiB,
           "healthy host doctor facts mismatch");
    const std::string json = FormatDoctorJson(report);
    Expect(json.find("\"ok\": true") != std::string::npos &&
               json.find("\"facts\": {") != std::string::npos &&
               json.find("\"os_build\": 22631") != std::string::npos &&
               json.find("\"has_discrete_gpu\": true") != std::string::npos &&
               json.find("\"wgc_supported\": true") != std::string::npos &&
               json.find("\"mit_vdd_hardening\"") != std::string::npos,
           "doctor JSON output malformed");
    const std::string text = FormatDoctorText(report);
    Expect(text.find("LumeWorkspace Host Doctor (windows): OK") != std::string::npos,
           "doctor text output malformed");
  }

  // Host with conflicts, RDP, hybrid GPU mismatch, HDR 10-bit, stale journal, weak VDD, old OS build,
  // enforced Smart App Control, Restricted PowerShell policy, and WGC unsupported.
  {
    HostProbeData probe{};
    probe.platform = "windows";
    probe.remote_session = true;
    probe.session_name = "RDP-Tcp#1";
    probe.os_build = 18363;
    probe.smart_app_control = 1;
    probe.powershell_policy = "Restricted";
    probe.wgc_supported = false;
    probe.display_drivers = {
        {"Generic Indirect Adapter", "ROOT\\OTHER_IDD", "ROOT\\DISPLAY\\0001"},
        {"MttVDD Virtual Display", "Root\\MttVDD", "ROOT\\DISPLAY\\0000"},
        {"MttVDD Virtual Display", "Root\\MttVDD", "ROOT\\DISPLAY\\0002"},
    };
    probe.gpu_adapters = {
        {"Discrete \"RTX\" \\ GPU", 0x10DE, false, false, true, 8 * kGiB},
        {"AMD Radeon(TM) 780M", 0x1002, false, true, false, 4 * kGiB},
    };
    probe.active_displays = {
        {"\\\\.\\DISPLAY1", true, 10},
    };
    probe.journal_exists = true;
    probe.journal_valid = true;
    probe.journal_path = "C:\\ProgramData\\LumeWorkspace\\display-topology.journal";
    probe.journal_age_sec = 420;
    probe.journal_pid = 9001;
    probe.journal_target_count = 2;
    probe.vdd.binding_checked = true;
    probe.vdd.binding_exists = true;
    probe.vdd.binding_protected_acl = true;
    probe.vdd.binding_valid = true;
    probe.vdd.require_pipe_dacl = true;
    probe.vdd.bound_instance_id = "ROOT\\DISPLAY\\0000";
    probe.vdd.mttvdd_instance_count = 2;
    probe.vdd.binding_matches_present_instance = true;

    const auto report = EvaluateHostDoctor(probe);
    Expect(!report.overall_ok && report.fail_count == 3 && report.warn_count == 7,
           "faulted host doctor severity counts mismatch");
    Expect(report.facts.conflicting_idd && report.facts.hybrid_gpu &&
               report.facts.has_discrete_gpu && report.facts.hdr_active &&
               report.facts.stale_journal && report.facts.wgc_supported == std::optional<bool>(false),
           "faulted host doctor facts mismatch");
    const std::string json = FormatDoctorJson(report);
    Expect(json.find("\\\"RTX\\\"") != std::string::npos &&
               json.find("\\\\") != std::string::npos &&
               json.find("\"ok\": false") != std::string::npos &&
               json.find("\"smart_app_control\": 1") != std::string::npos,
           "doctor JSON escaping failed");
  }

  // Smart App Control evaluation (2 -> warn), absent (-1 -> pass), AllSigned -> warn.
  {
    HostProbeData eval_probe{};
    eval_probe.platform = "windows";
    eval_probe.os_build = 19041;
    eval_probe.smart_app_control = 2;
    eval_probe.powershell_policy = "AllSigned";
    eval_probe.wgc_supported = true;
    const auto rep = EvaluateHostDoctor(eval_probe);
    auto find_sev = [&](std::string_view id) {
      for (const auto& c : rep.checks) {
        if (c.id == id) return c.severity;
      }
      Expect(false, "missing expected check id");
      return Severity::kFail;
    };
    Expect(find_sev("os_build") == Severity::kPass, "os_build 19041 should pass");
    Expect(find_sev("smart_app_control") == Severity::kWarn, "SAC=2 should warn");
    Expect(find_sev("powershell_policy") == Severity::kWarn, "AllSigned should warn");
    Expect(find_sev("wgc_supported") == Severity::kPass, "wgc_supported=true should pass");

    eval_probe.smart_app_control = -1;
    const auto rep_absent = EvaluateHostDoctor(eval_probe);
    bool sac_passed = false;
    for (const auto& c : rep_absent.checks) {
      if (c.id == "smart_app_control") sac_passed = (c.severity == Severity::kPass);
    }
    Expect(sac_passed, "absent Smart App Control on Windows should pass");
  }

  // Binding parser parity with vdd_mit_win.h.
  {
    const auto strict = host_doctor::detail::ParseBindingText("ROOT\\DISPLAY\\0000\r\nrequire-pipe-dacl\r\n");
    const auto legacy = host_doctor::detail::ParseBindingText("ROOT\\DISPLAY\\0000\n");
    Expect(strict && strict->require_pipe_dacl && strict->instance_id == "ROOT\\DISPLAY\\0000",
           "strict binding parse failed");
    Expect(legacy && !legacy->require_pipe_dacl &&
               !host_doctor::detail::ParseBindingText("ROOT\\DISPLAY\\0000\nextra\n"),
           "legacy/invalid binding parse mismatch");
  }
}

}  // namespace

inline void RunAll() {
  TestJournalAtomicPersistenceAndSecurity();
  TestBlackScreenAndVddCloneRecovery();
  TestFullRestoreVerifyAndUndockedFallback();
  TestRestorePreservesForeignDisplays();
  TestPostRestoreVerificationTolerance();
  TestRelayoutLimiter();
  TestMultiDeviceRecoveryMatrix();
  TestSetDisplayConfigFallbackParametersAndIndependentProtection();
  TestWindowRescuePlannerAndExecutor();
  TestHostDoctorEvaluationAndJson();
  std::cout << "Display topology recovery, window rescue, and host doctor tests passed\n";
}

}  // namespace lume::display_topology_tests

#ifndef LUME_DISPLAY_TOPOLOGY_TEST_EMBEDDED
int main() {
#if defined(_WIN32) && !defined(LUME_DISABLE_WIN32_LIVE_BACKENDS)
  // Compile-check live Win32 backend types without mutating host displays.
  (void)sizeof(lume::display_topology::Win32TopologyBackend);
  (void)sizeof(lume::window_rescue::Win32WindowBackend);
#endif
  lume::display_topology_tests::RunAll();
  return 0;
}
#endif
