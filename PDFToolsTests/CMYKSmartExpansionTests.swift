import Testing
import Foundation
import CoreGraphics
@testable import PDFTools

/// Smart's new Flate/JPX path must never silently broaden the other presets
/// or validate ICC print data in an unrelated device profile.
@Suite struct CMYKSmartExpansionTests {
    private func resource(filter: PDFImageFilter = .flate, bits: Int = 8,
                          space: PDFColorSpaceDescriptor = .deviceCMYK,
                          decode: [Double] = [], softMask: Bool = false,
                          explicitMask: Bool = false, colorKey: Bool = false,
                          placedPoints: Double = 300) -> PDFImageResource {
        PDFImageResource(objectID: PDFObjectID(objectNumber: 1, generation: 0),
                         width: 640, height: 640, bitsPerComponent: bits,
                         colorSpace: space, filters: [filter], unknownFilters: [],
                         hasSoftMask: softMask, hasExplicitMask: explicitMask,
                         hasColorKeyMask: colorKey, isImageMask: false, decodeArray: decode,
                         encodedByteCount: 1_000_000,
                         placements: [PDFImagePlacement(pageIndex: 0, resourceName: "Im0",
                             placedWidthPoints: placedPoints, placedHeightPoints: placedPoints)])
    }

    @Test func admissionIsSmartOnly() {
        for filter in [PDFImageFilter.flate, .jpx] {
            for bits in [8, 16] {
                for space in [PDFColorSpaceDescriptor.deviceCMYK, .iccBased(components: 4)] {
                    let r = resource(filter: filter, bits: bits, space: space)
                    #expect(CMYKReencode.expandedSmartAllowed(resource: r, options: .smart))
                    #expect(!CMYKReencode.expandedSmartAllowed(resource: r, options: .quality))
                    #expect(!CMYKReencode.expandedSmartAllowed(resource: r, options: .small))
                }
            }
        }
        #expect(!CMYKReencode.expandedSmartAllowed(resource: resource(filter: .dct), options: .smart))
        #expect(!CMYKReencode.expandedSmartAllowed(resource: resource(space: .deviceRGB), options: .smart))
        var custom = ImageCompressionOptions.smart
        custom.qualityPolicy = .fixed(quality: 0.90)
        #expect(!CMYKReencode.expandedSmartAllowed(resource: resource(), options: custom))
        var grayscale = ImageCompressionOptions.smart
        grayscale.forceGrayscale = true
        #expect(!CMYKReencode.expandedSmartAllowed(resource: resource(), options: grayscale))
    }

    @Test func masksAndDecodeFailClosed() {
        let inversion: [Double] = [1, 0, 1, 0, 1, 0, 1, 0]
        #expect(CMYKReencode.expandedSmartAllowed(resource: resource(decode: inversion), options: .smart))
        #expect(!CMYKReencode.expandedSmartAllowed(resource: resource(filter: .jpx, decode: inversion), options: .smart))
        #expect(!CMYKReencode.expandedSmartAllowed(resource: resource(bits: 16, decode: inversion), options: .smart))
        #expect(!CMYKReencode.expandedSmartAllowed(resource: resource(decode: [0.2, 0.8, 0, 1, 0, 1, 0, 1]), options: .smart))
        #expect(!CMYKReencode.expandedSmartAllowed(resource: resource(explicitMask: true), options: .smart))
        #expect(!CMYKReencode.expandedSmartAllowed(resource: resource(colorKey: true), options: .smart))
        #expect(CMYKReencode.expandedSmartAllowed(resource: resource(softMask: true), options: .smart))
        #expect(!CMYKReencode.expandedSmartAllowed(resource: resource(softMask: true, placedPoints: 50), options: .smart))
    }

    @Test func malformedAPP14DoesNotTrap() {
        for bytes: [UInt8] in [[], [0xff], [0xff, 0xd8, 0xff, 0xee, 0, 14],
                               [0xff, 0xd8, 0xff, 0xee, 0xff, 0xff],
                               [0xff, 0xd8, 0xff, 0xee, 0, 0]] {
            #expect(CMYKReencode.adobeTransformByte(Data(bytes)) == nil)
        }
    }

    @Test(.hangGuard) func detailGateRejectsLostThinMarks() throws {
        let edge = 512
        var samples = Data(repeating: 0, count: edge * edge * 4)
        // Black one-pixel contours and tiny minus/decimal-like marks on paper.
        for y in 0..<edge {
            samples[(y * edge + 257) * 4 + 3] = 255
        }
        for x in 270..<277 { samples[(259 * edge + x) * 4 + 3] = 255 }
        samples[(263 * edge + 280) * 4 + 3] = 255
        let provider = try #require(CGDataProvider(data: samples as CFData))
        let space = CGColorSpaceCreateDeviceCMYK()
        let image = try #require(CGImage(width: edge, height: edge, bitsPerComponent: 8,
            bitsPerPixel: 32, bytesPerRow: edge * 4, space: space,
            bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.none.rawValue),
            provider: provider, decode: nil, shouldInterpolate: false, intent: .defaultIntent))
        let reference = try #require(CMYKReencode.DetailReference(image: image, colorSpace: space))
        let blank = try #require(CGImage(width: edge, height: edge, bitsPerComponent: 8,
            bitsPerPixel: 32, bytesPerRow: edge * 4, space: space,
            bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.none.rawValue),
            provider: CGDataProvider(data: Data(repeating: 0, count: samples.count) as CFData)!,
            decode: nil, shouldInterpolate: false, intent: .defaultIntent))
        let inverted = try #require(ImageResampler.invertedCMYK(blank))
        let jpeg = try #require(JPEGEncoder.encodeCMYK(inverted, quality: 0.98))
        #expect(!CMYKReencode.passesDetailGate(reference: reference, candidateJPEG: jpeg))
    }
}
