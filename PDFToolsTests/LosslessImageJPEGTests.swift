import CoreGraphics
import Foundation
import Testing
@testable import PDFTools

@Suite struct LosslessImageJPEGTests {
    @Test func policyIsStricterThanEveryOrdinaryGraphicsGate() {
        let p = QualityGatePolicy.losslessImageJPEG
        #expect(p.globalSSIM == 0.995)
        #expect(p.p05TileSSIM == 0.99)
        #expect(p.edgeWeightedScore == 0.99)
        #expect(p.textRegionScore == 0.99)
        #expect(p.maxDeltaE76 == 0.8)
        #expect(p.worstTileSSIM == 0.99)
        #expect(p.worstEdgeTileSSIM == 0.99)
    }

    @Test func fullyTransparentPixelsAreNeutralButPartialAlphaIsUntouched() throws {
        let w = 16, h = 8
        let pixels = [UInt8](repeating: 0, count: w * h * 4)
        let provider = try #require(CGDataProvider(data: Data(pixels) as CFData))
        let image = try #require(CGImage(width: w, height: h, bitsPerComponent: 8,
            bitsPerPixel: 32, bytesPerRow: w * 4, space: CGColorSpaceCreateDeviceRGB(),
            bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.noneSkipLast.rawValue),
            provider: provider, decode: nil, shouldInterpolate: false, intent: .defaultIntent))
        var alpha = [UInt8](repeating: 64, count: w * h); alpha[0] = 0
        let flattened = LosslessImageJPEG.flattenFullyTransparentForTesting(image, alpha: Data(alpha))
        let result = try #require(flattened)
        let transparent = try #require(LosslessImageJPEG.pixelForTesting(result, x: 0, y: 0))
        let partial = try #require(LosslessImageJPEG.pixelForTesting(result, x: 1, y: 0))
        #expect(transparent == (127, 127, 127))
        #expect(partial == (0, 0, 0))
    }
    private func resource(space: PDFColorSpaceDescriptor = .deviceRGB,
                          filter: PDFImageFilter = .flate,
                          mask: Bool = false) -> PDFImageResource {
        PDFImageResource(objectID: PDFObjectID(objectNumber: 1, generation: 0),
            width: 1024, height: 768, bitsPerComponent: 8, colorSpace: space,
            filters: [filter], unknownFilters: [], hasSoftMask: mask,
            hasExplicitMask: false, isImageMask: false,
            encodedByteCount: 2_000_000, placements: [])
    }

    @Test func eligibilityIsPresetAndColorSpaceScoped() {
        let rgb = resource()
        #expect(LosslessImageJPEG.eligible(rgb, options: .smart, graphics: true))
        #expect(LosslessImageJPEG.eligible(rgb, options: .small, graphics: true))
        #expect(!LosslessImageJPEG.eligible(rgb, options: .quality, graphics: true))
        #expect(!LosslessImageJPEG.eligible(rgb, options: .smart, graphics: false))
        #expect(LosslessImageJPEG.eligible(resource(space: .iccBased(components: 3)),
            options: .smart, graphics: false))
        #expect(!LosslessImageJPEG.eligible(resource(space: .iccBased(components: 4)),
            options: .smart, graphics: true))
        #expect(!LosslessImageJPEG.eligible(resource(filter: .dct),
            options: .smart, graphics: true))
        var decoded = rgb
        decoded.decodeArray = [1, 0, 1, 0, 1, 0]
        #expect(!LosslessImageJPEG.eligible(decoded, options: .smart, graphics: true))
    }

    @Test func compactFlateIsRejectedBeforeDecode() {
        let compact = PDFImageResource(objectID: PDFObjectID(objectNumber: 1, generation: 0),
            width: 1024, height: 768, bitsPerComponent: 8, colorSpace: .deviceRGB,
            filters: [.flate], unknownFilters: [], hasSoftMask: false,
            hasExplicitMask: false, isImageMask: false,
            encodedByteCount: 100_000, placements: [])
        #expect(!LosslessImageJPEG.eligible(compact, options: .smart, graphics: true))
    }

    @Test func missingICCProfileRejectsTrial() throws {
        let image = try #require(QualityGatesTests.photoImage(width: 1024, height: 768))
        let result = LosslessImageJPEG.candidates(image: image,
            target: PixelSize(width: 1024, height: 768),
            resource: resource(space: .iccBased(components: 3)), alpha: nil,
            isCancelled: { false })
        #expect(result.isEmpty)
    }

    @Test func nativeRGBGateCatchesSingleColoredPixelDamage() throws {
        let w = 16, h = 8
        func image(damaged: Bool) throws -> CGImage {
            var pixels = [UInt8](repeating: 128, count: w * h * 4)
            if damaged { pixels[(w * h - 1) * 4] = 136 }
            let provider = try #require(CGDataProvider(data: Data(pixels) as CFData))
            return try #require(CGImage(width: w, height: h, bitsPerComponent: 8,
                bitsPerPixel: 32, bytesPerRow: w * 4, space: CGColorSpaceCreateDeviceRGB(),
                bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.noneSkipLast.rawValue),
                provider: provider, decode: nil, shouldInterpolate: false, intent: .defaultIntent))
        }
        let reference = try image(damaged: false)
        let prepared = try #require(JPEGEncoder.preparePixels(reference))
        #expect(LosslessImageJPEG.nativePixelGate(prepared, candidate: reference))
        #expect(!LosslessImageJPEG.nativePixelGate(prepared, candidate: try image(damaged: true)))
        #expect(LosslessImageJPEG.candidates(image: reference,
            target: PixelSize(width: 512, height: 384), resource: resource(),
            alpha: nil, isCancelled: { false }).isEmpty)
    }

    @Test func nativeTilePrecheckRequiresPlausibleSavings() throws {
        let image = try #require(QualityGatesTests.photoImage(width: 1024, height: 768))
        #expect(!LosslessImageJPEG.trialLikelyToWin(image, byteLimit: 1))
        #expect(!LosslessImageJPEG.trialLikelyToWin(image, byteLimit: 1_000_000,
                                                  isCancelled: { true }))
        let gray = try #require(CGContext(data: nil, width: 1024, height: 768,
            bitsPerComponent: 8, bytesPerRow: 1024,
            space: CGColorSpaceCreateDeviceGray(),
            bitmapInfo: CGImageAlphaInfo.none.rawValue))
        gray.setFillColor(gray: 0.5, alpha: 1)
        gray.fill(CGRect(x: 0, y: 0, width: 1024, height: 768))
        #expect(LosslessImageJPEG.trialLikelyToWin(try #require(gray.makeImage()),
                                                 byteLimit: 1_000_000))
    }

}
