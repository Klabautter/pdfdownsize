import CryptoKit
import Foundation

/// Prüfsummen für Bytes, die beim Planen geprüft wurden.
enum FileDigest {
    static func sha256(_ data: Data) -> String {
        SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
    }
}
