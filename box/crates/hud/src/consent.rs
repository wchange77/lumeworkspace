// SPDX-License-Identifier: GPL-3.0-only
//! Bounded zero-install consent queue (`MAX_PENDING_CONSENT = 16`) with cryptographic
//! `AuthStrength` enforcement aligned with `hub/`.

use std::collections::{BTreeMap, BTreeSet, VecDeque};

use lume_scene::{
    BoxAction, ConsentAction, SourceDecision, SourceRequest, TILE_CONTROL_BUS_VERSION,
};

use crate::state::{
    auth_strength_allows_remember, ConsentCardView, ConsentRequestItem, RememberedPeer,
};

pub const MAX_PENDING_CONSENT: usize = 16;
pub const MAX_REMEMBERED_PEERS: usize = 64;
const MAX_RESOLVED_CACHE: usize = 64;
const MAX_CONSENT_FIELD_BYTES: usize = 128;

const ANONYMOUS_PEER_IDS: &[&str] = &[
    "airplay-client",
    "unknown",
    "unknown-airplay",
    "anonymous",
];

const CONSENT_BUTTONS: [ConsentAction; 3] = [
    ConsentAction::Allow,
    ConsentAction::AllowRemember,
    ConsentAction::Deny,
];

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum ConsentEnqueueResult {
    AutoAllowed(ConsentRequestItem),
    Queued {
        request: ConsentRequestItem,
        became_active: bool,
    },
    Ignored,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ConsentResolution {
    pub request: ConsentRequestItem,
    pub decision: SourceDecision,
    pub remembered_changed: bool,
}

/// Bounded zero-install Accept / Remember / Deny consent card queue.
///
/// Security invariants:
/// - Capacity bounded to [`MAX_PENDING_CONSENT`] (16) pending requests and
///   [`MAX_REMEMBERED_PEERS`] (64) remembered peers (strict FIFO eviction).
/// - Contract 3 <= 128 byte peer/label limits with control-character stripping.
/// - Whenever `auth_strength != AuthStrength::Cryptographic`:
///   - `AllowRemember` is disabled and skipped during D-pad navigation;
///   - even forcing `decide(ConsentAction::AllowRemember)` downgrades to `Allow` and
///     NEVER emits `allow_remember` or writes to the remembered list;
///   - non-cryptographic requests are NEVER auto-allowed by the remembered list.
#[derive(Clone, Debug, Default)]
pub struct ConsentQueue {
    pending: VecDeque<ConsentRequestItem>,
    remembered: BTreeMap<(String, String), RememberedPeer>,
    remembered_order: VecDeque<(String, String)>,
    recently_resolved: VecDeque<String>,
    recently_resolved_set: BTreeSet<String>,
    selected_index: usize,
}

impl ConsentQueue {
    pub fn new(initial_remembered: Vec<RememberedPeer>) -> Self {
        let mut queue = Self::default();
        queue.replace_remembered_from_hub(&initial_remembered);
        queue
    }

    pub fn replace_remembered_from_hub(&mut self, peers: &[RememberedPeer]) {
        self.remembered.clear();
        self.remembered_order.clear();
        for peer in peers {
            if self.remembered.len() >= MAX_REMEMBERED_PEERS {
                break;
            }
            let Some(clean_peer_id) = sanitize_contract3_field(&peer.peer_id) else {
                continue;
            };
            if !is_rememberable_peer_id(&clean_peer_id) {
                continue;
            }
            let clean_label =
                sanitize_contract3_field(&peer.label).unwrap_or_else(|| clean_peer_id.clone());
            let key = (peer.protocol.as_str().to_string(), clean_peer_id.clone());
            if !self.remembered.contains_key(&key) {
                self.remembered_order.push_back(key.clone());
            }
            self.remembered.insert(
                key,
                RememberedPeer {
                    peer_id: clean_peer_id,
                    protocol: peer.protocol,
                    label: clean_label,
                },
            );
        }
    }

    pub fn active_request(&self) -> Option<&ConsentRequestItem> {
        self.pending.front()
    }

    /// True ONLY when the active request has [`AuthStrength::Cryptographic`] AND a rememberable peer ID.
    pub fn allow_remember_enabled(&self) -> bool {
        self.pending
            .front()
            .is_some_and(Self::item_can_remember)
    }

    pub fn pending_count(&self) -> usize {
        self.pending.len()
    }

    pub fn has_pending(&self) -> bool {
        !self.pending.is_empty()
    }

    pub fn selected_action(&self) -> ConsentAction {
        let candidate = CONSENT_BUTTONS[self.selected_index];
        if candidate == ConsentAction::AllowRemember && !self.allow_remember_enabled() {
            ConsentAction::Allow
        } else {
            candidate
        }
    }

    pub fn remembered_peers(&self) -> Vec<RememberedPeer> {
        self.remembered_order
            .iter()
            .filter_map(|key| self.remembered.get(key).cloned())
            .collect()
    }

    fn item_can_remember(item: &ConsentRequestItem) -> bool {
        auth_strength_allows_remember(item.auth_strength)
            && item.rememberable
            && is_rememberable_peer_id(&item.peer_id)
    }

    pub fn enqueue(&mut self, request: ConsentRequestItem) -> ConsentEnqueueResult {
        if !is_valid_req_id(&request.req_id) {
            return ConsentEnqueueResult::Ignored;
        }
        let Some(clean_peer_id) = sanitize_contract3_field(&request.peer_id) else {
            return ConsentEnqueueResult::Ignored;
        };
        let Some(clean_label) = sanitize_contract3_field(&request.label) else {
            return ConsentEnqueueResult::Ignored;
        };
        let can_remember = auth_strength_allows_remember(request.auth_strength)
            && request.rememberable
            && is_rememberable_peer_id(&clean_peer_id);
        let sanitized = ConsentRequestItem {
            req_id: request.req_id,
            protocol: request.protocol,
            peer_id: clean_peer_id,
            label: clean_label,
            auth_strength: request.auth_strength,
            rememberable: can_remember,
        };
        if self.recently_resolved_set.contains(&sanitized.req_id)
            || self.pending.iter().any(|r| r.req_id == sanitized.req_id)
        {
            return ConsentEnqueueResult::Ignored;
        }
        let key = (
            sanitized.protocol.as_str().to_string(),
            sanitized.peer_id.clone(),
        );
        if can_remember && self.remembered.contains_key(&key) {
            self.record_resolved_id(&sanitized.req_id);
            return ConsentEnqueueResult::AutoAllowed(sanitized);
        }
        if self.pending.len() >= MAX_PENDING_CONSENT {
            return ConsentEnqueueResult::Ignored;
        }
        let became_active = self.pending.is_empty();
        self.pending.push_back(sanitized.clone());
        if became_active {
            self.selected_index = 0;
        }
        ConsentEnqueueResult::Queued {
            request: sanitized,
            became_active,
        }
    }

    /// Convenience adapter for Contract 3 v0.3 `SourceRequest` messages preserving `request.auth_strength`.
    pub fn enqueue_source_request(
        &mut self,
        request: SourceRequest,
        rememberable: bool,
    ) -> ConsentEnqueueResult {
        self.enqueue(ConsentRequestItem {
            req_id: request.req_id,
            protocol: request.protocol,
            peer_id: request.peer_id,
            label: request.label,
            auth_strength: request.auth_strength,
            rememberable,
        })
    }

    /// Reconciles pending requests from an authoritative Hub snapshot.
    /// Retains live requests BEFORE enqueueing new ones so full-batch replacements never drop entries.
    /// Returns any newly arrived cryptographically authenticated requests that auto-allowed,
    /// and a boolean indicating whether a pending consent card newly became active.
    pub fn reconcile_from_hub(
        &mut self,
        requests: &[ConsentRequestItem],
    ) -> (Vec<ConsentRequestItem>, bool) {
        let was_empty = self.pending.is_empty();
        let prev_active_id = self.pending.front().map(|r| r.req_id.clone());
        let mut live_ids = BTreeSet::new();
        for req in requests {
            if is_valid_req_id(&req.req_id) {
                live_ids.insert(req.req_id.clone());
            }
        }
        self.pending.retain(|item| live_ids.contains(&item.req_id));
        let mut auto_allowed = Vec::new();
        for req in requests {
            if let ConsentEnqueueResult::AutoAllowed(item) = self.enqueue(req.clone()) {
                auto_allowed.push(item);
            }
        }
        if self.pending.front().map(|r| r.req_id.as_str()) != prev_active_id.as_deref() {
            self.selected_index = 0;
        }
        let became_active = was_empty && !self.pending.is_empty();
        (auto_allowed, became_active)
    }

    pub fn handle_action(&mut self, action: BoxAction) -> Option<ConsentResolution> {
        match action {
            BoxAction::NavLeft | BoxAction::NavUp => {
                self.move_selection(-1);
                None
            }
            BoxAction::NavRight | BoxAction::NavDown => {
                self.move_selection(1);
                None
            }
            BoxAction::Confirm => self.decide(self.selected_action()),
            BoxAction::Back => self.decide(ConsentAction::Deny),
            _ => None,
        }
    }

    pub fn move_selection(&mut self, delta: i32) -> ConsentAction {
        if delta != 0 {
            let mut next = (self.selected_index as i64)
                .saturating_add(i64::from(delta))
                .clamp(0, 2) as usize;
            if !self.allow_remember_enabled()
                && CONSENT_BUTTONS[next] == ConsentAction::AllowRemember
            {
                next = if delta > 0 { 2 } else { 0 };
            }
            self.selected_index = next;
        }
        self.selected_action()
    }

    pub fn decide(&mut self, action: ConsentAction) -> Option<ConsentResolution> {
        let request = self.pending.pop_front()?;
        self.selected_index = 0;
        self.record_resolved_id(&request.req_id);

        // Hard security invariant: non-cryptographic or non-rememberable peers NEVER emit AllowRemember.
        let effective = if action == ConsentAction::AllowRemember && !Self::item_can_remember(&request)
        {
            ConsentAction::Allow
        } else {
            action
        };

        let mut remembered_changed = false;
        if effective == ConsentAction::AllowRemember {
            let key = (request.protocol.as_str().to_string(), request.peer_id.clone());
            if !self.remembered.contains_key(&key) {
                while self.remembered.len() >= MAX_REMEMBERED_PEERS {
                    if let Some(oldest) = self.remembered_order.pop_front() {
                        self.remembered.remove(&oldest);
                    } else {
                        break;
                    }
                }
                self.remembered_order.push_back(key.clone());
            }
            let entry = RememberedPeer {
                peer_id: request.peer_id.clone(),
                protocol: request.protocol,
                label: request.label.clone(),
            };
            remembered_changed = self.remembered.insert(key, entry.clone()).as_ref() != Some(&entry);
        }

        let decision = SourceDecision {
            v: TILE_CONTROL_BUS_VERSION,
            req_id: request.req_id.clone(),
            action: effective,
            base_rev: 0,
        };
        Some(ConsentResolution {
            request,
            decision,
            remembered_changed,
        })
    }

    pub fn clear_remembered(&mut self) -> bool {
        if self.remembered.is_empty() {
            return false;
        }
        self.remembered.clear();
        self.remembered_order.clear();
        true
    }

    pub fn to_view(&self) -> ConsentCardView {
        ConsentCardView {
            active: self.pending.front().cloned(),
            pending_count: self.pending.len(),
            selected_action: self.selected_action(),
            allow_remember_enabled: self.allow_remember_enabled(),
            remembered_count: self.remembered.len(),
        }
    }

    fn record_resolved_id(&mut self, req_id: &str) {
        if self.recently_resolved_set.insert(req_id.to_string()) {
            self.recently_resolved.push_back(req_id.to_string());
            while self.recently_resolved.len() > MAX_RESOLVED_CACHE {
                if let Some(old) = self.recently_resolved.pop_front() {
                    self.recently_resolved_set.remove(&old);
                }
            }
        }
    }
}

pub fn is_valid_req_id(raw: &str) -> bool {
    !raw.is_empty() && raw.len() <= 64 && raw.bytes().all(|b| b.is_ascii_graphic())
}

/// Strips control characters and enforces Contract 3's 1..=128 byte limit on `peer_id`/`label`.
pub fn sanitize_contract3_field(raw: &str) -> Option<String> {
    let mut out = String::with_capacity(raw.len().min(MAX_CONSENT_FIELD_BYTES));
    for ch in raw.trim().chars() {
        if ch.is_control() {
            continue;
        }
        if out.len() + ch.len_utf8() > MAX_CONSENT_FIELD_BYTES {
            break;
        }
        out.push(ch);
    }
    let trimmed = out.trim();
    if trimmed.is_empty() {
        None
    } else {
        Some(trimmed.to_string())
    }
}

pub fn is_rememberable_peer_id(peer_id: &str) -> bool {
    let Some(cleaned) = sanitize_contract3_field(peer_id) else {
        return false;
    };
    let lower = cleaned.to_ascii_lowercase();
    !ANONYMOUS_PEER_IDS.contains(&lower.as_str())
}
