// SPDX-License-Identifier: GPL-3.0-only

use lume_scene::{QosPolicy, TileDescriptor, TileKind, TileVisibility};

fn main() {
    let policy = QosPolicy::arm64_box();
    for (id, kind, visibility) in [
        (1, TileKind::Desktop, TileVisibility::Focus),
        (2, TileKind::Android, TileVisibility::Peripheral),
        (2, TileKind::Android, TileVisibility::Hidden),
        (2, TileKind::Android, TileVisibility::Focus),
        (3, TileKind::Ios, TileVisibility::Focus),
        (4, TileKind::Miracast, TileVisibility::Focus),
    ] {
        let mut tile = TileDescriptor::desktop(id, kind.as_str(), 1920, 1080);
        tile.kind = kind;
        println!("{}", policy.directive_for(&tile, visibility).to_ndjson_line());
    }
}
