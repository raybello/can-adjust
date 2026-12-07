// Placeholder app. Its only job: let Xcode's automatic signing create a
// development provisioning profile for io.github.raybello.canadjust that
// covers the connected iPhone. Exact's `ios --device` build then reuses it.
import SwiftUI

@main
struct ProfileHelperApp: App {
    var body: some Scene {
        WindowGroup { Text("can-adjust profile helper — you can delete this app.").padding() }
    }
}
