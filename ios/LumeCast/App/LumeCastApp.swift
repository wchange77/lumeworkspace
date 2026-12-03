// SPDX-License-Identifier: GPL-3.0-only

import SwiftUI

@main
struct LumeCastApp: App {
    @StateObject private var viewModel = LumeCastViewModel()

    var body: some Scene {
        WindowGroup {
            ContentView(viewModel: viewModel)
                .onOpenURL { url in
                    viewModel.handleIncomingURL(url)
                }
        }
    }
}
