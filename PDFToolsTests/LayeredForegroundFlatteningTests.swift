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
    /// Degenerate SMask variants reproducing the Package 5b `[0,0,0]` regression.
    enum MaskOverride {
        case none
        /// Every SMask sample 0 (no ink) – what CoreGraphics' failed JBIG2
        /// decode (all-0xFF) looks like under `/Decode [1 0]`.
        case empty
        /// Every SMask sample 1 (all ink).
        case full
        /// Undecodable JBIG2Decode SMask with `/Decode [1 0]` (Euclid/Darwin shape).
        case brokenJBIG2
    }

    private static func makeLayeredScanPDF(coloredDiagram: Bool,
                                           useExplicitMask: Bool = false,
                                           maskOverride: MaskOverride = .none) throws -> URL {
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
        switch maskOverride {
        case .empty: maskRaw = Data(count: rowBytes * fgH)
        case .full: maskRaw = Data(repeating: 0xFF, count: rowBytes * fgH)
        case .none, .brokenJBIG2: break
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
        let maskObj: Int
        if maskOverride == .brokenJBIG2 {
            // Embedded-stream JBIG2 page whose generic region references a
            // symbol dictionary that does not exist – CoreGraphics logs an
            // error and does not decode the real strokes.
            var junk = Data([0x00, 0x00, 0x00, 0x00, 0x30, 0x00, 0x01, 0x00, 0x00, 0x00, 0x13])
            junk.append(contentsOf: (0..<512).map { UInt8(truncatingIfNeeded: $0 &* 37 &+ 11) })
            maskObj = b.addStream(
                dictionary: "/Type/XObject/Subtype/Image/Width \(fgW)/Height \(fgH)"
                    + "/BitsPerComponent 1/ColorSpace/DeviceGray/Decode[1 0]/Filter/JBIG2Decode",
                data: junk)
        } else {
            maskObj = b.addStream(dictionary: maskDict, data: maskFlate)
        }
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

    // MARK: Package 5b `[0,0,0]` regression guards

    private static func smartFlattens(_ input: URL, label: String) throws -> (Bool, URL) {
        let out = tempURL(label)
        let opts = CompressionOptions.make(mode: .smart, customConfig: nil,
                                           stripMetadata: false, linearize: false)
        let outcome = try CompressionPipeline.run(inputURL: input, outputURL: out, options: opts)
        let flattened = outcome.plan.actions.contains { action in
            if case .mrc(_, let desc, _, _) = action { return desc.flattenedForeground != nil }
            return false
        }
        return (flattened, out)
    }

    @Test func emptyMaskIsNeverFlattenedToBlack() throws {
        // Before the fix: zero ink -> InkSample [0,0,0] with zero spread ->
        // isMonochrome -> layer-space QA compared the page with itself (SSIM 1.0).
        for coloured in [false, true] {
            let input = try Self.makeLayeredScanPDF(coloredDiagram: coloured, maskOverride: .empty)
            defer { try? FileManager.default.removeItem(at: input) }
            let (flattened, out) = try Self.smartFlattens(input, label: "empty-mask")
            defer { try? FileManager.default.removeItem(at: out) }
            #expect(!flattened, "Zero-ink mask must fail closed (KEEP), coloured=\(coloured)")
            let fgRes = try PDFCoreDocument(path: out.path).imageResources().first { $0.hasSoftMask }
            #expect(fgRes?.width == 240 && fgRes?.height == 320)
        }
    }

    @Test func fullInkMaskIsNeverFlattened() throws {
        let input = try Self.makeLayeredScanPDF(coloredDiagram: false, maskOverride: .full)
        defer { try? FileManager.default.removeItem(at: input) }
        let (flattened, out) = try Self.smartFlattens(input, label: "full-mask")
        defer { try? FileManager.default.removeItem(at: out) }
        #expect(!flattened, "All-ink mask is an untrustworthy decode and must stay KEEP")
    }

    @Test func undecodableJBIG2MaskFailsClosed() throws {
        // Euclid p185 / Darwin p39 shape: JBIG2 SMask with /Decode [1 0] that
        // CoreGraphics cannot decode; it hands back an all-0xFF buffer.
        for coloured in [false, true] {
            let input = try Self.makeLayeredScanPDF(coloredDiagram: coloured, maskOverride: .brokenJBIG2)
            defer { try? FileManager.default.removeItem(at: input) }
            let (flattened, out) = try Self.smartFlattens(input, label: "broken-jbig2")
            defer { try? FileManager.default.removeItem(at: out) }
            #expect(!flattened, "Undecodable JBIG2 mask must never flatten, coloured=\(coloured)")
            let fgRes = try PDFCoreDocument(path: out.path).imageResources().first { $0.hasSoftMask }
            #expect(fgRes?.width == 240 && fgRes?.height == 320,
                    "Foreground must survive byte-for-byte dimensions when the mask is undecodable")
        }
    }

    @Test func uniformOneBitMaskDetection() {
        // 13 px wide -> 2 bytes per row, 3 padding bits in the last byte.
        let w = 13, h = 4, rb = 2
        #expect(LayeredForegroundFlattener.isUniformOneBitMask(Data(repeating: 0xFF, count: rb * h), width: w, height: h))
        #expect(LayeredForegroundFlattener.isUniformOneBitMask(Data(count: rb * h), width: w, height: h))
        // All valid samples 1, padding bits 0 -> still uniform.
        var padded = Data(count: rb * h)
        for y in 0..<h { padded[y * rb] = 0xFF; padded[y * rb + 1] = 0xF8 }
        #expect(LayeredForegroundFlattener.isUniformOneBitMask(padded, width: w, height: h))
        // Padding garbage only -> still uniform.
        var junkPad = Data(count: rb * h)
        junkPad[rb * h - 1] = 0x07
        #expect(LayeredForegroundFlattener.isUniformOneBitMask(junkPad, width: w, height: h))
        // A single ink sample -> informative.
        var oneInk = Data(count: rb * h)
        oneInk[rb * 2 + 1] = 0x10
        #expect(!LayeredForegroundFlattener.isUniformOneBitMask(oneInk, width: w, height: h))
        var oneHole = Data(repeating: 0xFF, count: rb * h)
        oneHole[0] = 0x7F
        #expect(!LayeredForegroundFlattener.isUniformOneBitMask(oneHole, width: w, height: h))
        // Short buffer fails closed.
        #expect(LayeredForegroundFlattener.isUniformOneBitMask(Data(count: 3), width: w, height: h))
    }

    private static func rgbaImage(width: Int, height: Int, pixel: (UInt8, UInt8, UInt8, UInt8),
                                  alphaInfo: CGImageAlphaInfo) -> CGImage? {
        var raw = Data(count: width * height * 4)
        for i in 0..<(width * height) {
            raw[i * 4] = pixel.0; raw[i * 4 + 1] = pixel.1; raw[i * 4 + 2] = pixel.2; raw[i * 4 + 3] = pixel.3
        }
        guard let provider = CGDataProvider(data: raw as CFData) else { return nil }
        return CGImage(width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32,
                       bytesPerRow: width * 4, space: CGColorSpaceCreateDeviceRGB(),
                       bitmapInfo: CGBitmapInfo(rawValue: alphaInfo.rawValue),
                       provider: provider, decode: nil, shouldInterpolate: false,
                       intent: .defaultIntent)
    }

    @Test func renderRGBAFailsClosedOnSilentZeroAlphaDraw() throws {
        let size = PixelSize(width: 16, height: 8)

        // Opaque red source renders with alpha 255 and keeps its colour.
        let opaque = try #require(Self.rgbaImage(width: 32, height: 16, pixel: (200, 30, 20, 255),
                                                 alphaInfo: .noneSkipLast))
        let ok = try #require(LayeredForegroundFlattener.renderRGBA(opaque, size: size))
        #expect(ok.count == 16 * 8 * 4)
        #expect(ok[0] == 200 && ok[1] == 30 && ok[2] == 20 && ok[3] == 255)

        // Nothing drawn (fully transparent) -> nil, never [0,0,0] ink.
        let transparent = try #require(Self.rgbaImage(width: 32, height: 16, pixel: (0, 0, 0, 0),
                                                      alphaInfo: .premultipliedLast))
        #expect(LayeredForegroundFlattener.renderRGBA(transparent, size: size) == nil)

        // Partially drawn (alpha < 255) -> nil.
        let partial = try #require(Self.rgbaImage(width: 32, height: 16, pixel: (100, 10, 10, 128),
                                                  alphaInfo: .premultipliedLast))
        #expect(LayeredForegroundFlattener.renderRGBA(partial, size: size) == nil)

        // Lazy provider that silently delivers no bytes (simulated decode failure).
        var callbacks = CGDataProviderSequentialCallbacks(
            version: 0,
            getBytes: { _, _, _ in 0 },
            skipForward: { _, count in count },
            rewind: { _ in },
            releaseInfo: nil)
        let lazyProvider = try #require(CGDataProvider(sequentialInfo: nil, callbacks: &callbacks))
        if let lazy = CGImage(width: 32, height: 16, bitsPerComponent: 8, bitsPerPixel: 24,
                              bytesPerRow: 32 * 3, space: CGColorSpaceCreateDeviceRGB(),
                              bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.none.rawValue),
                              provider: lazyProvider, decode: nil, shouldInterpolate: false,
                              intent: .defaultIntent),
           let rendered = LayeredForegroundFlattener.renderRGBA(lazy, size: size) {
            // If CoreGraphics did paint something, it must at least be fully opaque;
            // a zero-alpha silent failure can never come back as a raster.
            #expect(LayeredForegroundFlattener.isFullyOpaqueRGBA(rendered))
        }

        #expect(!LayeredForegroundFlattener.isFullyOpaqueRGBA([]))
        #expect(!LayeredForegroundFlattener.isFullyOpaqueRGBA([0, 0, 0, 255, 0, 0, 0, 254]))
        #expect(LayeredForegroundFlattener.isFullyOpaqueRGBA([0, 0, 0, 255, 9, 9, 9, 255]))
    }
}
