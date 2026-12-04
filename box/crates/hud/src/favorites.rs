// SPDX-License-Identifier: GPL-3.0-only
//! Bounded stream favorites store (`MAX_FAVORITES = 32`) with strict protocol whitelist
//! (`rtsp`, `rtmp`, `srt`, `http`, `https`) matching `StreamFavorites.kt`.

use std::collections::BTreeSet;

use serde::{Deserialize, Serialize};

use crate::osk::MAX_OSK_INPUT_LENGTH;

pub const MAX_FAVORITES: usize = 32;
const MAX_TITLE_CHARS: usize = 64;
const MAX_ID_CHARS: usize = 32;
pub const ALLOWED_STREAM_SCHEMES: &[&str] = &["rtsp", "rtmp", "srt", "http", "https"];

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct FavoriteStream {
    pub id: String,
    pub title: String,
    pub url: String,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum FavoriteAddResult {
    Added(FavoriteStream),
    Updated(FavoriteStream),
    InvalidUrl,
    LimitReached,
}

/// Strictly validates a stream URL against the allowed protocol whitelist (`rtsp`, `rtmp`,
/// `srt`, `http`, `https`), rejects control chars/whitespace/empty authority, and normalizes
/// the scheme to lowercase.
pub fn validate_stream_url(raw_url: &str) -> Option<String> {
    let trimmed = raw_url.trim();
    if trimmed.is_empty() || trimmed.chars().count() > MAX_OSK_INPUT_LENGTH {
        return None;
    }
    if trimmed.chars().any(|ch| {
        let code = ch as u32;
        code <= 0x20 || code == 0x7F
    }) {
        return None;
    }
    let sep_idx = trimmed.find("://")?;
    if sep_idx == 0 {
        return None;
    }
    let scheme = trimmed[..sep_idx].to_ascii_lowercase();
    if !ALLOWED_STREAM_SCHEMES.contains(&scheme.as_str()) {
        return None;
    }
    let remainder = &trimmed[sep_idx + 3..];
    if remainder.is_empty() {
        return None;
    }
    let authority = remainder
        .split(['/', '?', '#'])
        .next()
        .unwrap_or_default();
    let host_port = authority.rsplit('@').next().unwrap_or_default();
    if host_port.is_empty() {
        return None;
    }
    let host = if let Some(rest) = host_port.strip_prefix('[') {
        let close_idx = rest.find(']')?;
        if close_idx == 0 {
            return None;
        }
        &rest[..close_idx]
    } else {
        host_port.split(':').next().unwrap_or_default()
    };
    if host.is_empty() {
        return None;
    }
    Some(format!("{scheme}://{remainder}"))
}

/// Derives a compact human-readable title from a validated stream URL.
pub fn derive_stream_title(url: &str) -> String {
    let Some(normalized) = validate_stream_url(url) else {
        return truncate_chars(url.trim(), 48);
    };
    let Some(sep_idx) = normalized.find("://") else {
        return truncate_chars(&normalized, 48);
    };
    let scheme = normalized[..sep_idx].to_ascii_uppercase();
    let remainder = &normalized[sep_idx + 3..];
    let authority = remainder
        .split(['/', '?', '#'])
        .next()
        .unwrap_or_default();
    let host_port = authority.rsplit('@').next().unwrap_or_default();
    let path = remainder
        .split_once('/')
        .map(|(_, p)| p.split(['?', '#']).next().unwrap_or_default().trim_matches('/'))
        .unwrap_or_default();
    let last_segment = path.rsplit('/').next().unwrap_or_default().trim();
    let raw = if !last_segment.is_empty() {
        format!("{host_port}/{last_segment}")
    } else {
        format!("{scheme} - {host_port}")
    };
    truncate_chars(&raw, 48)
}

fn truncate_chars(raw: &str, max_chars: usize) -> String {
    raw.chars().take(max_chars).collect()
}

fn sanitize_title(raw: Option<&str>) -> Option<String> {
    let text = raw?.trim();
    if text.is_empty() {
        return None;
    }
    let mut out = String::new();
    let mut count = 0usize;
    for ch in text.chars() {
        let code = ch as u32;
        if code >= 0x20 && code != 0x7F {
            out.push(ch);
            count += 1;
            if count >= MAX_TITLE_CHARS {
                break;
            }
        }
    }
    let trimmed = out.trim();
    if trimmed.is_empty() {
        None
    } else {
        Some(trimmed.to_string())
    }
}

fn sanitize_id(raw: &str) -> Option<String> {
    let trimmed = raw.trim();
    if trimmed.is_empty() || trimmed.len() > MAX_ID_CHARS {
        return None;
    }
    if trimmed.bytes().all(|b| (0x21..=0x7E).contains(&b)) {
        Some(trimmed.to_string())
    } else {
        None
    }
}

/// Pure-Rust bounded stream favorites store with JSON persistence and D-pad selection.
#[derive(Clone, Debug)]
pub struct FavoritesStore {
    items: Vec<FavoriteStream>,
    next_seq: u64,
    selected_index: usize,
}

impl Default for FavoritesStore {
    fn default() -> Self {
        Self {
            items: Vec::new(),
            next_seq: 1,
            selected_index: 0,
        }
    }
}

impl FavoritesStore {
    pub fn new(initial: Vec<FavoriteStream>) -> Self {
        let mut store = Self::default();
        store.load_entries(initial);
        store
    }

    pub fn list(&self) -> &[FavoriteStream] {
        &self.items
    }

    pub fn len(&self) -> usize {
        self.items.len()
    }

    pub fn is_empty(&self) -> bool {
        self.items.is_empty()
    }

    pub fn is_full(&self) -> bool {
        self.items.len() >= MAX_FAVORITES
    }

    pub fn selected_index(&self) -> usize {
        self.selected_index
    }

    pub fn selected(&self) -> Option<&FavoriteStream> {
        self.items.get(self.selected_index)
    }

    pub fn select_step(&mut self, delta: i32) -> Option<&FavoriteStream> {
        if self.items.is_empty() {
            self.selected_index = 0;
            return None;
        }
        let len = self.items.len() as i64;
        self.selected_index =
            (self.selected_index as i64 + i64::from(delta)).rem_euclid(len) as usize;
        self.selected()
    }

    pub fn find_by_id(&self, id: &str) -> Option<&FavoriteStream> {
        self.items.iter().find(|f| f.id == id)
    }

    pub fn add(&mut self, raw_url: &str, title: Option<&str>) -> FavoriteAddResult {
        let Some(valid_url) = validate_stream_url(raw_url) else {
            return FavoriteAddResult::InvalidUrl;
        };
        let resolved_title = sanitize_title(title).unwrap_or_else(|| derive_stream_title(&valid_url));
        if let Some(existing) = self.items.iter_mut().find(|f| f.url == valid_url) {
            existing.title = resolved_title;
            return FavoriteAddResult::Updated(existing.clone());
        }
        if self.items.len() >= MAX_FAVORITES {
            return FavoriteAddResult::LimitReached;
        }
        let id = self.allocate_id();
        let created = FavoriteStream {
            id,
            title: resolved_title,
            url: valid_url,
        };
        self.items.push(created.clone());
        FavoriteAddResult::Added(created)
    }

    pub fn remove(&mut self, id: &str) -> bool {
        let before = self.items.len();
        self.items.retain(|f| f.id != id);
        if self.items.is_empty() {
            self.selected_index = 0;
        } else if self.selected_index >= self.items.len() {
            self.selected_index = self.items.len() - 1;
        }
        self.items.len() != before
    }

    pub fn clear(&mut self) {
        self.items.clear();
        self.selected_index = 0;
    }

    pub fn to_json(&self) -> Result<String, serde_json::Error> {
        serde_json::to_string(&self.items)
    }

    pub fn load_json(&mut self, raw: &str) -> Result<(), serde_json::Error> {
        let parsed: Vec<FavoriteStream> = serde_json::from_str(raw)?;
        self.items.clear();
        self.next_seq = 1;
        self.selected_index = 0;
        self.load_entries(parsed);
        Ok(())
    }

    fn load_entries(&mut self, entries: Vec<FavoriteStream>) {
        let mut seen_ids = BTreeSet::new();
        for fav in entries {
            if self.items.len() >= MAX_FAVORITES {
                break;
            }
            let Some(valid_url) = validate_stream_url(&fav.url) else {
                continue;
            };
            if self.items.iter().any(|existing| existing.url == valid_url) {
                continue;
            }
            let clean_title = sanitize_title(Some(&fav.title))
                .unwrap_or_else(|| derive_stream_title(&valid_url));
            let unique_id = match sanitize_id(&fav.id) {
                Some(cand) if seen_ids.insert(cand.clone()) => cand,
                _ => self.allocate_unique_id(&mut seen_ids),
            };
            self.items.push(FavoriteStream {
                id: unique_id,
                title: clean_title,
                url: valid_url,
            });
        }
    }

    fn allocate_unique_id(&mut self, seen_ids: &mut BTreeSet<String>) -> String {
        loop {
            let candidate = format!("fav-{}", self.next_seq);
            self.next_seq = self.next_seq.saturating_add(1);
            if !self.items.iter().any(|f| f.id == candidate) && seen_ids.insert(candidate.clone()) {
                return candidate;
            }
        }
    }

    fn allocate_id(&mut self) -> String {
        loop {
            let candidate = format!("fav-{}", self.next_seq);
            self.next_seq = self.next_seq.saturating_add(1);
            if !self.items.iter().any(|f| f.id == candidate) {
                return candidate;
            }
        }
    }
}
