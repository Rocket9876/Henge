import Foundation

/// A consistent "real Mac" identity for the guest: the serial, model identifier, product name,
/// chip and NIC address it reports instead of the virtual machine's defaults ("1234",
/// "Apple M1 (Virtual)", 02:48:56:4D:00:01 — a locally administered address no real Mac carries).
/// Generated once per Mac and kept: macOS keys its keychain and preferences to the serial, so
/// changing it later can confuse an installed system.
///
/// The model identifiers fit the firmware's 13-character model slot (host/dt_fixup.c refuses
/// longer ones; MacBook identifiers are longer and are left out, and desktops avoid laptop
/// semantics like battery and lid state). Serials draw from the 34-character alphabet Apple's
/// post-2021 randomized serials use (no I, O, S), ten characters like the newest ones.
struct GuestIdentity: Codable, Hashable {
    var serial: String
    var modelID: String
    var productName: String
    var socName: String
    var mac: String

    /// The Macs the guest can credibly claim to be: identifiers the guest's macOS recognises,
    /// desktops only (see above), and the 2021-or-later era random serials suit.
    static let profiles: [(id: String, label: String, productName: String, socName: String)] = [
        ("iMac21,1", "iMac (M1, 2021)", "iMac", "Apple M1"),
        ("Mac13,1", "Mac Studio (M1 Max, 2022)", "Mac Studio", "Apple M1 Max"),
        ("Macmini9,1", "Mac mini (M1, 2020)", "Mac mini", "Apple M1"),
    ]

    private static let serialAlphabet = Array("0123456789ABCDEFGHJKLMNPQRSTUVWXYZ")
    private static let appleOUIs = ["00:03:93", "00:1C:B3", "00:23:32", "00:25:4B", "00:61:71", "00:86:3B"]

    static func generate(profile: Int = 0) -> GuestIdentity {
        let p = profiles[max(0, min(profile, profiles.count - 1))]
        var serial = ""
        for _ in 0..<10 { serial.append(serialAlphabet.randomElement()!) }
        let suffix = (0..<3).map { _ in String(format: "%02X", UInt8.random(in: 0...255)) }.joined(separator: ":")
        return GuestIdentity(serial: serial, modelID: p.id, productName: p.productName,
                             socName: p.socName, mac: "\(appleOUIs.randomElement()!):\(suffix)")
    }
}
