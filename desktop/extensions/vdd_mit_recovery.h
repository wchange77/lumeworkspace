// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "display_topology_win.h"
#include "vdd_mit_win.h"

namespace lume::mit_vdd {

inline bool HasPhysicalDisplay(display_topology::ITopologyBackend& topology, bool primary_only = false) {
  display_topology::TopologySnapshot live;
  return topology.QueryTopology(&live, nullptr) &&
         std::any_of(live.targets.begin(), live.targets.end(), [primary_only](const auto& t) {
           return display_topology::IsActivePhysicalDisplay(t) && (!primary_only || t.primary);
         });
}

template <class Device, class SaveJournal>
bool SetManagedDisplayCount(Backend<Device>& driver, display_topology::ITopologyBackend& topology,
                            const std::filesystem::path& journal, int target, int& owned,
                            std::string* error, bool explicit_cleanup, SaveJournal save_journal) {
  using namespace display_topology;
  std::string local_error;
  if (!error) error = &local_error;
  const auto fail = [error](std::string message) {
    *error = std::move(message);
    return false;
  };
  if (target < 0 || target > kMaxVirtualDisplays) return fail("invalid_virtual_display_count");
  TopologySnapshot saved;
  std::string detail_error;
  bool missing = false;
  if (!LoadJournal(journal, &saved, &detail_error, &missing) && !missing)
    return fail(detail_error);

  if (target == 0) {
    if (missing) {
      if (!explicit_cleanup) return owned == 0 ? true : fail("vdd_recovery_journal_missing");
      if (!HasPhysicalDisplay(topology)) return fail("no_active_physical_display");
      return driver.SetOwnedDisplayCount(0, owned, error, /*clear_orphans=*/true);
    }
    // First restore some verified physical desktop while the driver is still present.
    const auto restore = RestoreTopology(topology, saved);
    if (!restore.ok) return fail(restore.error);
    if (!driver.SetOwnedDisplayCount(0, owned, error, /*clear_orphans=*/true)) return false;

    // PnP removal can itself change the layout; do not discard the journal until it is verified.
    const auto final = RestoreTopology(topology, saved);
    if (!final.ok) return fail(final.error);
    return RemoveJournal(journal, error);
  }

  if (owned > 0) {
    if (missing) return fail("vdd_recovery_journal_missing");
    if (!HasPhysicalDisplay(topology)) return fail("no_active_physical_display");
    return driver.SetOwnedDisplayCount(target, owned, error);
  }
  if (!missing) return fail("vdd_recovery_pending");
  const auto before = driver.GetStatus();
  if (!before || before->enabled || before->attached != 0)
    return fail("mit_vdd_already_active_or_unavailable");

  TopologySnapshot live;
  if (!topology.QueryTopology(&live, error)) return false;
  if (std::none_of(live.targets.begin(), live.targets.end(), [](const DisplayTarget& t) {
        return t.primary && IsActivePhysicalDisplay(t);
      }) || std::any_of(live.targets.begin(), live.targets.end(), [](const DisplayTarget& t) {
        return t.active && t.is_virtual_vdd;
      })) return fail("unsafe_display_topology");
  live.session_pid = display_topology::detail::CurrentPid();
  live.created_epoch_sec = display_topology::detail::NowEpochSeconds();
  if (!save_journal(journal, live, error)) return false;
  if (driver.SetOwnedDisplayCount(target, owned, error)) return true;
  // No claim was made if an independently enabled device appeared during journal creation.
  if (*error == "virtual_display_topology_changed") RemoveJournal(journal, nullptr);
  return false;
}

}  // namespace lume::mit_vdd
