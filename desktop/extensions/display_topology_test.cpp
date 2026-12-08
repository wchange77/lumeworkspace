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
             limiter.cooldown_trips() == 1,
         "RelayoutLimiter counters mismatch");

  limiter.Reset();
  Expect(limiter.accepted_count() == 0 && limiter.suppressed_count() == 0 &&
             !limiter.InCooldown(t0 + Ms(5000)),
         "RelayoutLimiter::Reset did not clear state");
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

  // Simulate WM_DPICHANGED drift on window 102 after first SetWindowPos!
  backend.drift_once_handle = 102;
  backend.drift_dx = 500;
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
}

void TestHostDoctorEvaluationAndJson() {
  // Healthy hardened host.
  {
    HostProbeData probe{};
    probe.platform = "windows";
    probe.remote_session = false;
    probe.session_name = "Console";
    probe.display_drivers = {
        {"NVIDIA GeForce RTX", "PCI\\VEN_10DE&DEV_0001", "PCI\\VEN_10DE\\0001"},
        {"MttVDD Virtual Display", "Root\\MttVDD", "ROOT\\DISPLAY\\0000"},
    };
    probe.gpu_adapters = {
        {"NVIDIA GeForce RTX", 0x10DE, false, true, true},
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
               report.pass_count == 6,
           "healthy host did not pass all 6 doctor checks");
    const std::string json = FormatDoctorJson(report);
    Expect(json.find("\"ok\": true") != std::string::npos &&
               json.find("\"mit_vdd_hardening\"") != std::string::npos,
           "doctor JSON output malformed");
    const std::string text = FormatDoctorText(report);
    Expect(text.find("LumeWorkspace Host Doctor (windows): OK") != std::string::npos,
           "doctor text output malformed");
  }

  // Host with conflicts, RDP, hybrid GPU mismatch, HDR 10-bit, stale journal, and weak pipe DACL.
  {
    HostProbeData probe{};
    probe.platform = "windows";
    probe.remote_session = true;
    probe.session_name = "RDP-Tcp#1";
    probe.display_drivers = {
        {"Parsec Virtual Display Adapter", "ROOT\\PARSEC_VDD", "ROOT\\DISPLAY\\0001"},
        {"MttVDD Virtual Display", "Root\\MttVDD", "ROOT\\DISPLAY\\0000"},
        {"MttVDD Virtual Display", "Root\\MttVDD", "ROOT\\DISPLAY\\0002"},
    };
    probe.gpu_adapters = {
        {"Discrete \"RTX\" \\ GPU", 0x10DE, false, false, true},
        {"Integrated Graphics", 0x8086, false, true, false},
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
    Expect(!report.overall_ok && report.fail_count == 1 && report.warn_count == 5,
           "faulted host doctor severity counts mismatch");
    const std::string json = FormatDoctorJson(report);
    Expect(json.find("\\\"RTX\\\"") != std::string::npos &&
               json.find("\\\\") != std::string::npos &&
               json.find("\"ok\": false") != std::string::npos,
           "doctor JSON escaping failed");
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
