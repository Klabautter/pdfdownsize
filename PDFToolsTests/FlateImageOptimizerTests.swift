import Testing
import Foundation
@testable import PDFTools

@Suite struct FlateImageOptimizerTests {
    // RFC-1950 + stored DEFLATE, intentionally not compressed: deterministic
    // fixtures test never-grow without depending on competing zlib versions.
    private static func stored(_ bytes: Data) -> Data {
        var out = Data([0x78, 0x01])
        var offset = 0
        while offset < bytes.count {
            let n = min(65535, bytes.count - offset)
            out.append(offset + n == bytes.count ? 1 : 0)
            let length = UInt16(n)
            for v in [length, ~length] {
                out.append(UInt8(v & 255)); out.append(UInt8(v >> 8))
            }
            out.append(bytes[offset..<(offset + n)])
            offset += n
        }
        var a: UInt32 = 1, b: UInt32 = 0
        for byte in bytes { a = (a + UInt32(byte)) % 65521; b = (b + a) % 65521 }
        let adler = (b << 16) | a
        for shift in [24, 16, 8, 0] { out.append(UInt8((adler >> shift) & 255)) }
        return out
    }

    private static func fixture(colorSpace: String = "/DeviceRGB", decode: String = "") throws -> URL {
        let channels = colorSpace == "/DeviceCMYK" ? 4 : 3
        var pixels = Data()
        for y in 0..<128 {
            for x in 0..<256 {
                let value = UInt8(((x / 7) ^ (y / 3)) % 4 * 85)
                for c in 0..<channels { pixels.append(c == 1 ? 255 - value : value) }
            }
        }
        var b = RawPDFBuilder()
        let pages = b.reserveNumber()
        let image = b.addStream(dictionary: "/Type/XObject/Subtype/Image/Width 256/Height 128"
            + "/ColorSpace\(colorSpace)/BitsPerComponent 8/Filter/FlateDecode\(decode)", data: stored(pixels))
        let content = b.addStream(dictionary: "", data: Data("q 256 0 0 128 0 0 cm /I Do Q\n".utf8))
        let page = b.addObject("<</Type/Page/Parent \(pages) 0 R/MediaBox[0 0 256 128]"
            + "/Resources<</XObject<</I \(image) 0 R>>>>/Contents \(content) 0 R>>")
        b.fill(pages, "<</Type/Pages/Kids[\(page) 0 R]/Count 1>>")
        let catalog = b.addObject("<</Type/Catalog/Pages \(pages) 0 R>>")
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("flate-exact-\(UUID().uuidString).pdf")
        try b.build(rootObject: catalog).write(to: url)
        return url
    }

    @Test(.hangGuard) func exactPaletteIsSmallerPixelIdenticalAndIdempotent() throws {
        let source = try Self.fixture()
        let output = source.deletingPathExtension().appendingPathExtension("out.pdf")
        defer { try? FileManager.default.removeItem(at: source); try? FileManager.default.removeItem(at: output) }
        let doc = try PDFCoreDocument(path: source.path)
        let stats = try doc.optimizeFlateImagesLosslessly()
        #expect(stats.images == 1 && stats.savedBytes > 0)
        try doc.save(to: output)
        try PDFCoreDocument(path: output.path).check()
        let comparison = try RenderDifferential.compare(sourceURL: source, outputURL: output)
        #expect(!comparison.isEmpty && comparison.allSatisfy { $0.changedAreaRatio == 0 })
        #expect(try doc.optimizeFlateImagesLosslessly().images == 0)
    }

    @Test(.hangGuard) func cmykAndDecodeArraysRemainByteIdentical() throws {
        for (cs, decode) in [("/DeviceCMYK", ""), ("/DeviceRGB", "/Decode[1 0 1 0 1 0]")] {
            let source = try Self.fixture(colorSpace: cs, decode: decode)
            defer { try? FileManager.default.removeItem(at: source) }
            let doc = try PDFCoreDocument(path: source.path)
            let info = try #require(doc.inspectImages().first)
            let before = doc.imageStreamData(objectID: info.objectID, decoded: false)
            #expect(try doc.optimizeFlateImagesLosslessly().images == 0)
            #expect(doc.imageStreamData(objectID: info.objectID, decoded: false) == before)
        }
    }
}
