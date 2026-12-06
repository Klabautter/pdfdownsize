import Testing
import Foundation
import CoreGraphics
import PDFKit
@testable import PDFTools

/// Package 5 tests: monochrome foreground flattening on already-layered scans,
/// single-image 95%+ scan confidence, and relative MRC page QA in Smart mode.
@Suite(.timeLimit(.minutes(5))) struct LayeredForegroundFlatteningTests {

    private static func tempURL(_ label: String) -> URL {
        FileManager.default.temporaryDirectory
            .appendingPathComponent("p5-\(label)-\(UUID().uuidString).pdf")
    }

    /// Builds a synthetic layered-scan PDF: low-res warm-paper BG + full-res
    /// RGB FG masked by a 1-bit `/SMask` (or explicit 1-bit `/ImageMask` `/Mask`).
    private static func makeLayeredScanPDF(coloredDiagram: Bool,
                                           useExplicitMask: Bool = false) throws -> URL {
        let fgW = 240, fgH = 320
        let bgW = 80, bgH = 107

        // Background: uniform warm paper RGB(242, 236, 220).
        var bgRaw = Data(count: bgW * bgH * 3)
        bgRaw.withUnsafeMutableBytes { buf in
            let p = buf.bindMemory(to: UInt8.self)
            for i in 0..<(bgW * bgH) {
                p[i * 3] = 242; p[i * 3 + 1] = 236; p[i * 3 + 2] = 220
            }
        }
        let bgFlate = try #require(ImageProcessor.flateBest(bgRaw))

        // Foreground + 1-bit mask: horizontal text-like bars + optional colored blocks.
        var fgRaw = Data(count: fgW * fgH * 3)
        let rowBytes = (fgW + 7) / 8
        var maskRaw = Data(count: rowBytes * fgH)
        // Explicit ImageMask default Decode [0 1]: 0 paints ink, 1 is transparent.
        // SMask default Decode [0 1]: 1 is opaque ink, 0 is transparent.
        if useExplicitMask {
            maskRaw = Data(repeating: 0xFF, count: rowBytes * fgH)
        }
        fgRaw.withUnsafeMutableBytes { fgBuf in
            maskRaw.withUnsafeMutableBytes { mBuf in
                let fp = fgBuf.bindMemory(to: UInt8.self)
                let mp = mBuf.bindMemory(to: UInt8.self)
                for y in 0..<fgH {
                    for x in 0..<fgW {
                        let o = (y * fgW + x) * 3
                        // Slight sepia variation across ink pixels (monochrome).
                        let jitter = UInt8((x + y) % 7)
                        fp[o] = 78 + jitter
                        fp[o + 1] = 66 + jitter
                        fp[o + 2] = 48 + jitter

                        // Draw regular stroke rows.
                        let inBand = y >= 30 && y < 290 && (y % 18) < 6 && x >= 24 && x < 216
                            && ((x / 12) % 3 != 2)
                        if inBand {
                            if coloredDiagram {
                                if y < 110 {
                                    // Vivid red diagram band
                                    fp[o] = 210; fp[o + 1] = 28; fp[o + 2] = 24
                                } else if y < 190 {
                                    // Vivid blue diagram band
                                    fp[o] = 24; fp[o + 1] = 62; fp[o + 2] = 195
                                } else if y < 250 {
                                    // Vivid yellow diagram band
                                    fp[o] = 225; fp[o + 1] = 195; fp[o + 2] = 20
                                }
                            }
                            let bit = UInt8(0x80 >> (x & 7))
                            if useExplicitMask {
                                mp[y * rowBytes + (x >> 3)] &= ~bit
                            } else {
                                mp[y * rowBytes + (x >> 3)] |= bit
                            }
                        }
                    }
                }
            }
        }
        let fgFlate = try #require(ImageProcessor.flateBest(fgRaw))
        let maskFlate = try #require(ImageProcessor.flateBest(maskRaw))

        var b = RawPDFBuilder()
        let pagesObj = b.reserveNumber()
        let bgObj = b.addStream(
            dictionary: "/Type/XObject/Subtype/Image/Width \(bgW)/Height \(bgH)"
                + "/BitsPerComponent 8/ColorSpace/DeviceRGB/Filter/FlateDecode",
            data: bgFlate)
        let maskDict = useExplicitMask
            ? "/Type/XObject/Subtype/Image/ImageMask true/Width \(fgW)/Height \(fgH)"
                + "/BitsPerComponent 1/Filter/FlateDecode"
            : "/Type/XObject/Subtype/Image/Width \(fgW)/Height \(fgH)"
                + "/BitsPerComponent 1/ColorSpace/DeviceGray/Filter/FlateDecode"
        let maskObj = b.addStream(dictionary: maskDict, data: maskFlate)
        let maskRefKey = useExplicitMask ? "/Mask \(maskObj) 0 R" : "/SMask \(maskObj) 0 R"
        let fgObj = b.addStream(
            dictionary: "/Type/XObject/Subtype/Image/Width \(fgW)/Height \(fgH)"
                + "/BitsPerComponent 8/ColorSpace/DeviceRGB/Filter/FlateDecode\(maskRefKey)",
            data: fgFlate)
        let resources = b.addObject("<</XObject<</BG \(bgObj) 0 R/FG \(fgObj) 0 R>>>>")
        let content = b.addStream(dictionary: "",
                                  content: "q 300 0 0 400 0 0 cm /BG Do /FG Do Q\n")
        let page = b.addObject("<</Type/Page/Parent \(pagesObj) 0 R"
            + "/MediaBox[0 0 300 400]/Resources \(resources) 0 R"
            + "/Contents \(content) 0 R>>")
        b.fill(pagesObj, "<</Type/Pages/Kids[\(page) 0 R]/Count 1>>")
        let root = b.addObject("<</Type/Catalog/Pages \(pagesObj) 0 R>>")
        return try b.write(rootObject: root, prefix: coloredDiagram ? "layered-color" : "layered-mono")
    }

    @Test func monochromeSMaskScanIsFlattenedInSmartOnly() throws {
        let input = try Self.makeLayeredScanPDF(coloredDiagram: false, useExplicitMask: false)
        defer { try? FileManager.default.removeItem(at: input) }

        // Smart mode flattens the monochrome foreground to 1x1 FlateDecode.
        let smartOut = Self.tempURL("smart-smask")
        defer { try? FileManager.default.removeItem(at: smartOut) }
        let smartOpts = CompressionOptions.make(mode: .smart, customConfig: nil,
                                                stripMetadata: false, linearize: false)
        let outcome = try CompressionPipeline.run(inputURL: input, outputURL: smartOut,
                                                  options: smartOpts)
        let flattened = outcome.plan.actions.contains { action in
            if case .mrc(_, let desc, _, _) = action { return desc.flattenedForeground != nil }
            return false
        }
        #expect(flattened, "Monochrome layered scan should produce a flattened-FG candidate in Smart")
        let outDoc = try PDFCoreDocument(path: smartOut.path)
        let fgRes = try outDoc.imageResources().first { $0.hasSoftMask }
        #expect(fgRes?.width == 1 && fgRes?.height == 1,
                "Flattened foreground must be 1x1 while retaining its /SMask")
        let qa = try #require(MRCPageQA.measure(sourceURL: input, outputURL: smartOut, pageIndex: 0))
        #expect(qa.globalSSIM >= 0.99, "Flattened monochrome page SSIM \(qa.globalSSIM) < 0.99")

        // Quality mode must NOT flatten the layered foreground.
        let qualOut = Self.tempURL("qual-smask")
        defer { try? FileManager.default.removeItem(at: qualOut) }
        let qualOpts = CompressionOptions.make(mode: .quality, customConfig: nil,
                                               stripMetadata: false, linearize: false)
        let qualOutcome = try CompressionPipeline.run(inputURL: input, outputURL: qualOut,
                                                      options: qualOpts)
        let qualFlattened = qualOutcome.plan.actions.contains { action in
            if case .mrc(_, let desc, _, _) = action { return desc.flattenedForeground != nil }
            return false
        }
        #expect(!qualFlattened, "Quality preset must never flatten layered foregrounds")
    }

    @Test func monochromeExplicitMaskScanIsFlattened() throws {
        let input = try Self.makeLayeredScanPDF(coloredDiagram: false, useExplicitMask: true)
        defer { try? FileManager.default.removeItem(at: input) }
        let smartOut = Self.tempURL("smart-mask")
        defer { try? FileManager.default.removeItem(at: smartOut) }
        let smartOpts = CompressionOptions.make(mode: .smart, customConfig: nil,
                                                stripMetadata: false, linearize: false)
        let outcome = try CompressionPipeline.run(inputURL: input, outputURL: smartOut,
                                                  options: smartOpts)
        let flattened = outcome.plan.actions.contains { action in
            if case .mrc(_, let desc, _, _) = action { return desc.flattenedForeground != nil }
            return false
        }
        #expect(flattened, "Monochrome scan with explicit 1-bit /Mask should flatten in Smart")
        let outDoc = try PDFCoreDocument(path: smartOut.path)
        let fgRes = try outDoc.imageResources().first { $0.hasExplicitMask }
        #expect(fgRes?.width == 1 && fgRes?.height == 1,
                "Flattened foreground must be 1x1 while retaining its explicit /Mask")
    }

    @Test func coloredDiagramLayeredScanIsKept() throws {
        let input = try Self.makeLayeredScanPDF(coloredDiagram: true, useExplicitMask: false)
        defer { try? FileManager.default.removeItem(at: input) }
        let smartOut = Self.tempURL("smart-color")
        defer { try? FileManager.default.removeItem(at: smartOut) }
        let smartOpts = CompressionOptions.make(mode: .smart, customConfig: nil,
                                                stripMetadata: false, linearize: false)
        let outcome = try CompressionPipeline.run(inputURL: input, outputURL: smartOut,
                                                  options: smartOpts)
        let flattened = outcome.plan.actions.contains { action in
            if case .mrc(_, let desc, _, _) = action { return desc.flattenedForeground != nil }
            return false
        }
        #expect(!flattened, "Multi-color layered foreground (Euclid pattern) must NOT be flattened")
        let outDoc = try PDFCoreDocument(path: smartOut.path)
        let fgRes = try outDoc.imageResources().first { $0.hasSoftMask }
        #expect(fgRes?.width == 240 && fgRes?.height == 320,
                "Colored layered foreground dimensions must remain intact")
    }

    @Test func singleImageScanAt96PercentCoverageIsConfident() throws {
        // Mirrors Thorp letter (coverage 0.961, single image, no visible text).
        var b = RawPDFBuilder()
        let pagesObj = b.reserveNumber()
        let raw = Data(repeating: 220, count: 16 * 16 * 3)
        let flate = try #require(ImageProcessor.flateBest(raw))
        let img = b.addStream(
            dictionary: "/Type/XObject/Subtype/Image/Width 16/Height 16"
                + "/BitsPerComponent 8/ColorSpace/DeviceRGB/Filter/FlateDecode",
            data: flate)
        let resources = b.addObject("<</XObject<</Im0 \(img) 0 R>>>>")
        // 584x826 on 595x842 => coverage ~0.962
        let content = b.addStream(dictionary: "",
                                  content: "q 584 0 0 826 5 8 cm /Im0 Do Q\n")
        let page = b.addObject("<</Type/Page/Parent \(pagesObj) 0 R"
            + "/MediaBox[0 0 595 842]/Resources \(resources) 0 R"
            + "/Contents \(content) 0 R>>")
        b.fill(pagesObj, "<</Type/Pages/Kids[\(page) 0 R]/Count 1>>")
        let root = b.addObject("<</Type/Catalog/Pages \(pagesObj) 0 R>>")
        let url = try b.write(rootObject: root, prefix: "scan-96pct")
        defer { try? FileManager.default.removeItem(at: url) }

        let doc = try PDFCoreDocument(path: url.path)
        let analysis = try #require(try PageScanAnalyzer.analyze(document: doc).first)
        #expect(analysis.classification == .rasterScan)
        #expect(analysis.largestImageCoverageRatio >= 0.95 && analysis.largestImageCoverageRatio < 0.97)
        #expect(analysis.confidence >= MRCPageRewriter.minimumScanConfidence,
                "Single-image scan at 96% coverage must pass MRC confidence gate")
    }

    @Test func relativeMRCQualityGateAllowsParityAndEnforcesFloors() {
        let noisyRef = MRCPageQuality(globalSSIM: 0.932, p05TileSSIM: 0.900,
                                      changedAreaRatio: 0.01, meanAbsDiff: 2.0,
                                      inkDelta: 0.0005, peakDeltaE76: 4.0)
        // Parity candidate with higher CAR (black mask ink) passes relative gate.
        let goodMRC = MRCPageQuality(globalSSIM: 0.929, p05TileSSIM: 0.892,
                                     changedAreaRatio: 0.06, meanAbsDiff: 4.5,
                                     inkDelta: 0.003, peakDeltaE76: 5.5)
        #expect(!goodMRC.meetsScanLimits, "Below legacy 0.97 absolute threshold")
        #expect(goodMRC.meetsScanLimits(relativeTo: noisyRef),
                "Matches Smart competitor within tolerance and holds safety floors")
        #expect(!goodMRC.meetsScanLimits(relativeTo: nil),
                "Missing competitor falls back to strict legacy gate")

        // Extra ink loss must still be rejected.
        let badInk = MRCPageQuality(globalSSIM: 0.935, p05TileSSIM: 0.905,
                                    changedAreaRatio: 0.05, meanAbsDiff: 3.0,
                                    inkDelta: 0.008, peakDeltaE76: 4.0)
        #expect(!badInk.meetsScanLimits(relativeTo: noisyRef))

        // Below hard global floor (0.90) must be rejected even if competitor were weak.
        let weakRef = MRCPageQuality(globalSSIM: 0.88, p05TileSSIM: 0.83,
                                     changedAreaRatio: 0.02, meanAbsDiff: 3.0,
                                     inkDelta: 0.001, peakDeltaE76: 3.0)
        let belowFloor = MRCPageQuality(globalSSIM: 0.895, p05TileSSIM: 0.86,
                                        changedAreaRatio: 0.04, meanAbsDiff: 3.0,
                                        inkDelta: 0.001, peakDeltaE76: 3.0)
        #expect(!belowFloor.meetsScanLimits(relativeTo: weakRef))

        // On clean scans (ref 0.995), relative gate is never stricter than legacy 0.97/0.95.
        let cleanRef = MRCPageQuality(globalSSIM: 0.995, p05TileSSIM: 0.990,
                                      changedAreaRatio: 0.001, meanAbsDiff: 0.2,
                                      inkDelta: 0.0001, peakDeltaE76: 1.0)
        let cleanMRC = MRCPageQuality(globalSSIM: 0.975, p05TileSSIM: 0.960,
                                      changedAreaRatio: 0.04, meanAbsDiff: 2.0,
                                      inkDelta: 0.002, peakDeltaE76: 2.5)
        #expect(cleanMRC.meetsScanLimits(relativeTo: cleanRef))
    }

    @Test func workerConcurrencyIsBoundedByPhysicalRAM() {
        let gb: UInt64 = 1024 * 1024 * 1024
        #expect(LayeredForegroundFlattener.workerConcurrency(physicalMemoryBytes: 8 * gb, activeProcessors: 10) == 2)
        #expect(LayeredForegroundFlattener.workerConcurrency(physicalMemoryBytes: 16 * gb, activeProcessors: 10) == 3)
        #expect(LayeredForegroundFlattener.workerConcurrency(physicalMemoryBytes: 24 * gb, activeProcessors: 10) == 4)
        #expect(LayeredForegroundFlattener.workerConcurrency(physicalMemoryBytes: 24 * gb, activeProcessors: 2) == 1)
        #expect(LayeredForegroundFlattener.fallbackWorkerConcurrency(physicalMemoryBytes: 8 * gb, activeProcessors: 10) == 1)
        #expect(LayeredForegroundFlattener.fallbackWorkerConcurrency(physicalMemoryBytes: 16 * gb, activeProcessors: 10) == 2)
        #expect(LayeredForegroundFlattener.fallbackWorkerConcurrency(physicalMemoryBytes: 24 * gb, activeProcessors: 10) == 3)
    }

    @Test func samplingGridSizePreservesPortraitAspectAndEightAlignment() {
        let darwin = LayeredForegroundFlattener.samplingGridSize(width: 1567, height: 2705, maxEdge: 320)
        #expect(darwin.width == 184 && darwin.height == 320)
        #expect(darwin.width % 8 == 0 && darwin.height % 8 == 0)
        let landscape = LayeredForegroundFlattener.samplingGridSize(width: 3200, height: 1600, maxEdge: 320)
        #expect(landscape.width == 320 && landscape.height == 160)
    }

    @Test func borderlineLayerQADetectsSparseLowDiffPagesOnly() {
        let sparse = MRCPageQuality(globalSSIM: 0.9937, p05TileSSIM: 0.9559,
                                    changedAreaRatio: 0.005, meanAbsDiff: 0.60,
                                    inkDelta: 0.0002, peakDeltaE76: 0.0)
        #expect(!LayeredForegroundFlattener.passesPageQA(sparse))
        #expect(LayeredForegroundFlattener.isBorderlineLayerQA(sparse))

        let highDiff = MRCPageQuality(globalSSIM: 0.9913, p05TileSSIM: 0.9693,
                                      changedAreaRatio: 0.02, meanAbsDiff: 1.50,
                                      inkDelta: 0.001, peakDeltaE76: 0.0)
        #expect(!LayeredForegroundFlattener.isBorderlineLayerQA(highDiff))

        let badStruct = MRCPageQuality(globalSSIM: 0.975, p05TileSSIM: 0.79,
                                       changedAreaRatio: 0.05, meanAbsDiff: 0.90,
                                       inkDelta: 0.001, peakDeltaE76: 1.9)
        #expect(!LayeredForegroundFlattener.isBorderlineLayerQA(badStruct))
    }

    @Test func layerAlignmentDetectionMatchesExactAndRejectsShiftedCTMs() {
        let fg = PDFImagePlacement(pageIndex: 0, resourceName: "FG",
                                   placedWidthPoints: 300, placedHeightPoints: 400,
                                   transform: [300, 0, 0, 400, 0, 0])
        let bgMatch = PDFImagePlacement(pageIndex: 0, resourceName: "BG",
                                        placedWidthPoints: 300, placedHeightPoints: 400,
                                        transform: [301, 0, 0, 399, 0.5, 0.5])
        let bgShifted = PDFImagePlacement(pageIndex: 0, resourceName: "BG",
                                          placedWidthPoints: 300, placedHeightPoints: 400,
                                          transform: [300, 0, 0, 400, 50, 0])
        let bgRotatedMatch = PDFImagePlacement(pageIndex: 0, resourceName: "BG",
                                               placedWidthPoints: 300, placedHeightPoints: 400,
                                               transform: [0, 400, -300, 0, 300, 0])
        let fgRotatedMatch = PDFImagePlacement(pageIndex: 0, resourceName: "FG",
                                               placedWidthPoints: 300, placedHeightPoints: 400,
                                               transform: [0, 400, -300, 0, 300, 0])
        let bgNil = PDFImagePlacement(pageIndex: 0, resourceName: "BG",
                                      placedWidthPoints: 300, placedHeightPoints: 400,
                                      transform: nil)
        #expect(LayeredForegroundFlattener.areLayersAligned(fg: fg, bg: bgMatch))
        #expect(!LayeredForegroundFlattener.areLayersAligned(fg: fg, bg: bgShifted))
        #expect(LayeredForegroundFlattener.areLayersAligned(fg: fgRotatedMatch, bg: bgRotatedMatch))
        #expect(!LayeredForegroundFlattener.areLayersAligned(fg: fg, bg: bgNil))
    }
}
