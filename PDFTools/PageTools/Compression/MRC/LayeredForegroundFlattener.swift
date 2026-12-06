import Foundation
import CoreGraphics
import PDFKit

// MARK: - Layered-Source Monochrome Foreground Flattening
//
// Already-layered book/document scans (Internet Archive, LuraDocument, ABBYY,
// DjVu-to-PDF) store each page as a low-resolution background image plus a
// full-resolution colour foreground image masked by a lossless 1-bit mask
// (`/SMask` with bpc=1 or explicit 1-bit `/Mask` stream).
//
// When the ink under the 1-bit mask is monochrome within tight CIE Lab bounds,
// replacing the colour foreground stream with a 1×1 FlateDecode single-colour
// image leaves the 1-bit mask and background image byte-identical while saving
// 20–50 % of document size with visually indistinguishable rendering
// (SSIM ≥ 0.99). Pages with coloured diagrams or multi-tone foregrounds fail
// the per-page ink spread check and/or full-page rendered QA and remain KEEP.

/// A full-page-QA-verified foreground-flattening candidate for one resource.
struct FlattenForegroundDescriptor: Hashable, Codable, Sendable {
    let pageIndex: Int
    let components: Int
    let red: UInt8
    let green: UInt8
    let blue: UInt8
    let inkSpreadDeltaEP99: Double
    let inkFraction: Double
    let decodeApplied: Bool
}

enum LayeredForegroundFlattener {

    // MARK: Documented thresholds

    /// Minimum encoded byte size of the foreground stream to consider flattening.
    /// Avoids touching already-tiny / already-flattened (1×1) streams.
    static let minimumForegroundBytes = 128

    /// Maximum edge of the compact sampling grid for mask + foreground decoding.
    static let samplingMaxEdge = 512

    /// Tight CIE L*a*b* ink-colour spread bounds under the 1-bit mask.
    /// Both chromatic spread (`ΔC_ab`, hue/saturation) and total `ΔE76`
    /// (including lightness) must stay within bounds.
    static let maximumInkChromaSpreadP95 = 12.0
    static let maximumInkChromaSpreadP99 = 18.0
    static let maximumInkChromaSpreadP998 = 28.0
    static let maximumInkDeltaEMedian = 12.0
    static let maximumInkDeltaEP95 = 32.0
    static let maximumInkDeltaEP99 = 45.0

    /// Strict full-page rendered QA gates before export (150 dpi, PDFKit render
    /// vs. original source page). The 1-bit mask and background are byte-identical
    /// and untouched, so strokes cannot disappear; we gate on structure, worst tiles,
    /// peak chroma fidelity, and mean luma shift rather than the arbitrary luma<128 cliff.
    static let minimumPageGlobalSSIM = 0.99
    static let minimumPageP05TileSSIM = 0.97
    static let maximumPageMeanAbsDiff = 3.5
    static let maximumPagePeakDeltaE76 = QualityGatePolicy.peakDeltaE76Floor

    /// Minimum coverage ratio for both foreground and companion background images.
    static let minimumLayerCoverage = 0.90

    /// Parallel workers for sampling and full-page QA rendering.
    static var workerConcurrency: Int {
        max(1, min(4, ProcessInfo.processInfo.activeProcessorCount - 2))
    }

    // MARK: Metadata & Sampling Types

    struct EligiblePage: Sendable {
        let pageIndex: Int
        let foreground: PDFImageResource
        let resourceName: String
        let maskWidth: Int
        let maskHeight: Int
        let isExplicitMask: Bool
        /// Bit value (0 or 1) in the decoded 1-bit mask stream that represents
        /// opaque ink (after accounting for `/ImageMask` and `/Decode`).
        let inkBit: UInt8
    }

    struct InkSample: Sendable {
        let components: Int
        let red: UInt8
        let green: UInt8
        let blue: UInt8
        let inkFraction: Double
        let deltaEMedian: Double
        let deltaEP95: Double
        let deltaEP99: Double
        let chromaSpreadP95: Double
        let chromaSpreadP99: Double
        let chromaSpreadP998: Double

        var isMonochrome: Bool {
            chromaSpreadP95 <= LayeredForegroundFlattener.maximumInkChromaSpreadP95
                && chromaSpreadP99 <= LayeredForegroundFlattener.maximumInkChromaSpreadP99
                && chromaSpreadP998 <= LayeredForegroundFlattener.maximumInkChromaSpreadP998
                && deltaEMedian <= LayeredForegroundFlattener.maximumInkDeltaEMedian
                && deltaEP95 <= LayeredForegroundFlattener.maximumInkDeltaEP95
                && deltaEP99 <= LayeredForegroundFlattener.maximumInkDeltaEP99
        }
    }

    // MARK: Phase 1 — Discovery

    /// Identifies layered-scan pages: full-page colour foreground image carrying
    /// a 1-bit `/SMask` (without `/Matte`) or 1-bit `/Mask` stream, paired with
    /// a full-page unmasked background image on the same page.
    static func eligiblePages(resources: [PDFImageResource],
                              pageAnalyses: [PageAnalysis],
                              inputURL: URL) -> [EligiblePage] {
        var byPage: [Int: [(resource: PDFImageResource, placement: PDFImagePlacement)]] = [:]
        for resource in resources {
            for placement in resource.pageContentPlacements {
                byPage[placement.pageIndex, default: []].append((resource, placement))
            }
        }

        struct CandidateEntry {
            let pageIndex: Int
            let foreground: PDFImageResource
            let resourceName: String
        }
        var candidates: [CandidateEntry] = []
        for analysis in pageAnalyses {
            guard analysis.classification == .rasterScan
                    || analysis.classification == .rasterScanWithOCR,
                  analysis.pageArea > 0,
                  let entries = byPage[analysis.pageIndex],
                  entries.count >= 2 else { continue }

            var fgCandidate: (resource: PDFImageResource, placement: PDFImagePlacement, coverage: Double)?
            var bgCandidate: (resource: PDFImageResource, coverage: Double)?
            var otherCoverage = 0.0
            var geometryValid = true

            for entry in entries {
                let placed = entry.placement
                guard placed.placedWidthPoints > 0, placed.placedHeightPoints > 0 else {
                    geometryValid = false
                    break
                }
                let cov = min(1.0, placed.placedWidthPoints * placed.placedHeightPoints / analysis.pageArea)
                let res = entry.resource
                let isMaskedFG = (res.hasSoftMask || (res.hasExplicitMask && !res.hasColorKeyMask))
                    && !res.isImageMask
                if isMaskedFG && cov >= minimumLayerCoverage && fgCandidate == nil {
                    fgCandidate = (res, placed, cov)
                } else if !res.hasSoftMask && !res.hasExplicitMask && !res.isImageMask
                            && cov >= minimumLayerCoverage && bgCandidate == nil {
                    bgCandidate = (res, cov)
                } else {
                    otherCoverage += cov
                }
            }

            guard geometryValid,
                  let fg = fgCandidate,
                  let bg = bgCandidate,
                  fg.resource.objectID != bg.resource.objectID,
                  otherCoverage <= MRCPageRewriter.maximumSecondaryCoverage else { continue }

            let res = fg.resource
            guard res.placements.count == 1,
                  res.transformCapability.isSafe,
                  res.bitsPerComponent == 8,
                  (res.pixelColorSpace == .deviceRGB || res.pixelColorSpace == .deviceGray),
                  let comps = res.pixelColorSpace.componentCount, comps == 3 || comps == 1,
                  res.encodedByteCount > minimumForegroundBytes,
                  res.maxEdge >= CompressionPlanner.minimumTransformableEdge,
                  res.pixelCount <= CompressionPlanner.maximumReducibleSourcePixels else { continue }

            var trimmed = fg.placement.resourceName
            if trimmed.hasPrefix("/") { trimmed.removeFirst() }
            guard !trimmed.isEmpty else { continue }

            candidates.append(CandidateEntry(
                pageIndex: analysis.pageIndex,
                foreground: res,
                resourceName: trimmed))
        }

        guard !candidates.isEmpty,
              let cgDoc = CGPDFDocument(inputURL as CFURL) else { return [] }

        var eligible: [EligiblePage] = []
        eligible.reserveCapacity(candidates.count)
        for item in candidates {
            guard let cgPage = cgDoc.page(at: item.pageIndex + 1),
                  let meta = inspectOneBitMask(page: cgPage, resourceName: item.resourceName) else {
                continue
            }
            eligible.append(EligiblePage(
                pageIndex: item.pageIndex,
                foreground: item.foreground,
                resourceName: item.resourceName,
                maskWidth: meta.width,
                maskHeight: meta.height,
                isExplicitMask: meta.isExplicitMask,
                inkBit: meta.inkBit))
        }
        return eligible
    }

    private struct Draft: Sendable {
            let page: EligiblePage
            let sample: InkSample
            let descriptor: FlattenForegroundDescriptor
            let payload: Data
            let sampleMs: Double
        }

    // MARK: Phase 2 + 3 — Provision (Sampling + Batched Full-Page QA)

    static func provision(inputURL: URL,
                          resources: [PDFImageResource],
                          pixels: ImagePixelSource,
                          options: CompressionOptions,
                          pageAnalyses: [PageAnalysis],
                          isCancelled: (@Sendable () -> Bool)? = nil,
                          workProgress: WorkProgressLedger? = nil) throws -> [MRCProvision] {
        guard options.featureFlags.mrc, options.featureFlags.candidateEngine else {
            return []
        }
        // This calibrated policy is Smart-only.
        // Quality promises (near-)lossless output; Custom follows fixed user settings.
        guard case .adaptive = options.image.qualityPolicy,
              !options.image.forceGrayscale else { return [] }
        let preset = QualityGatePreset(ssimThreshold: options.image.ssimThreshold)
        guard preset == .smart else { return [] }

        let pages = eligiblePages(resources: resources,
                                  pageAnalyses: pageAnalyses,
                                  inputURL: inputURL)
        guard !pages.isEmpty else { return [] }
        if let isCancelled, isCancelled() { throw CancellationError() }

        // Phase 2 (parallel): each worker opens its own CGPDFDocument once and
        // samples its slice of pages' masks + reduced foreground images.


        let sampleWorkers = min(workerConcurrency, pages.count)
        let draftChunks: [[Draft]] = ParallelWork.map(
            count: sampleWorkers, limit: sampleWorkers
        ) { workerIndex in
            guard let cgDoc = CGPDFDocument(inputURL as CFURL) else { return [] }
            var chunk: [Draft] = []
            var idx = workerIndex
            while idx < pages.count {
                if let isCancelled, isCancelled() { break }
                let page = pages[idx]
                idx += sampleWorkers
                let start = ContinuousClock.now
                let draft: Draft? = autoreleasepool {
                    guard let cgPage = cgDoc.page(at: page.pageIndex + 1),
                          let maskBits = copyDecodedOneBitMaskBytes(
                              page: cgPage,
                              resourceName: page.resourceName,
                              isExplicitMask: page.isExplicitMask,
                              expectedWidth: page.maskWidth,
                              expectedHeight: page.maskHeight),
                          let sample = sampleInkColor(
                              foreground: page.foreground,
                              maskBits: maskBits,
                              maskWidth: page.maskWidth,
                              maskHeight: page.maskHeight,
                              inkBit: page.inkBit,
                              pixels: pixels),
                          sample.isMonochrome,
                          let payload = encodeSolidPayload(components: sample.components,
                                                           red: sample.red,
                                                           green: sample.green,
                                                           blue: sample.blue),
                          payload.count < page.foreground.encodedByteCount else { return nil }
                    let descriptor = FlattenForegroundDescriptor(
                        pageIndex: page.pageIndex,
                        components: sample.components,
                        red: sample.red,
                        green: sample.green,
                        blue: sample.blue,
                        inkSpreadDeltaEP99: sample.deltaEP99,
                        inkFraction: sample.inkFraction,
                        decodeApplied: page.foreground.hasDecodeArray)
                    return Draft(page: page, sample: sample, descriptor: descriptor,
                                 payload: payload, sampleMs: stageMs(since: start))
                }
                if let draft { chunk.append(draft) }
            }
            return chunk
        }
        if let isCancelled, isCancelled() { throw CancellationError() }

        let drafts = draftChunks.flatMap { $0 }.sorted { $0.page.pageIndex < $1.page.pageIndex }
        guard !drafts.isEmpty else { return [] }

        // Phase 3 (batched 1-scratch-write + parallel full-page QA before export).
        let scratchURL = SessionScratch.makeURL(prefix: "fg-flatten-qa-")
        defer { try? FileManager.default.removeItem(at: scratchURL) }
        do {
            let scratch = try PDFCoreDocument(path: inputURL.path)
            for draft in drafts {
                if let isCancelled, isCancelled() { throw CancellationError() }
                try scratch.replaceImageLossless(
                    objectID: draft.page.foreground.objectID,
                    flateData: draft.payload,
                    width: 1, height: 1,
                    components: draft.descriptor.components,
                    predictor: false,
                    decodeApplied: draft.page.foreground.hasDecodeArray)
            }
            try scratch.save(to: scratchURL)
        } catch is CancellationError {
            throw CancellationError()
        } catch {
            return []
        }
        if let isCancelled, isCancelled() { throw CancellationError() }

        let qaWorkers = min(workerConcurrency, drafts.count)
        let qaStart = ContinuousClock.now
        let verifiedChunks: [[MRCProvision]] = ParallelWork.map(
            count: qaWorkers, limit: qaWorkers
        ) { workerIndex in
            guard let sourceDoc = PDFDocument(url: inputURL),
                  let outputDoc = PDFDocument(url: scratchURL) else { return [] }
            var passed: [MRCProvision] = []
            var idx = workerIndex
            while idx < drafts.count {
                if let isCancelled, isCancelled() { break }
                let draft = drafts[idx]
                idx += qaWorkers
                let quality: MRCPageQuality? = autoreleasepool {
                    guard let srcPage = sourceDoc.page(at: draft.page.pageIndex),
                          let outPage = outputDoc.page(at: draft.page.pageIndex) else {
                        return nil
                    }
                    return MRCPageQA.measure(sourcePage: srcPage, outputPage: outPage,
                                             measurementEdge: 1024)
                }
                guard let quality, passesPageQA(quality) else { continue }
                let runtimeMs = draft.sampleMs + stageMs(since: qaStart) / Double(max(drafts.count, 1))
                passed.append(makeProvision(draft: draft, quality: quality, runtimeMs: runtimeMs))
            }
            return passed
        }
        if let isCancelled, isCancelled() { throw CancellationError() }

        return verifiedChunks
            .flatMap { $0 }
            .sorted { $0.pageIndex < $1.pageIndex }
    }

    static func passesPageQA(_ quality: MRCPageQuality) -> Bool {
        quality.globalSSIM >= minimumPageGlobalSSIM
            && quality.p05TileSSIM >= minimumPageP05TileSSIM
            && quality.meanAbsDiff <= maximumPageMeanAbsDiff
            && (quality.peakDeltaE76 ?? 0) <= maximumPagePeakDeltaE76
    }

    private static func makeProvision(
        draft: Draft,
        quality: MRCPageQuality,
        runtimeMs: Double
    ) -> MRCProvision {
        let fg = draft.page.foreground
        let objectID = fg.objectID
        let resourceID = CandidateSet.resourceID(for: objectID)
        let id = CandidateID("flatten-fg-\(objectID.objectNumber)-\(objectID.generation)")
        var descriptor = MRCCandidateDescriptor(
            pageIndex: draft.page.pageIndex, maskDPI: 0, backgroundDPI: 0,
            backgroundQuality: 1, photoDPI: 0, photoQuality: 1)
        descriptor.imageObjectNumber = objectID.objectNumber
        descriptor.imageObjectGeneration = objectID.generation
        descriptor.flattenedForeground = draft.descriptor
        let candidate = CompressionCandidate(
            id: id,
            objectID: objectID,
            kind: .mrc(descriptor),
            metrics: CandidateMetrics(
                encodedBytes: draft.payload.count,
                globalSSIM: quality.globalSSIM,
                p05TileSSIM: quality.p05TileSSIM,
                edgeScore: max(0, 1 - quality.changedAreaRatio),
                textScore: nil,
                deltaE76: nil,
                psnr: nil,
                expectedRuntimeMs: runtimeMs,
                expectedPeakWorkingBytes: Int64(samplingMaxEdge * samplingMaxEdge * 4),
                compatibilityRisk: 0.0,
                semanticRisk: 0.05),
            isLossless: false,
            pages: [draft.page.pageIndex],
            reason: String(
                format: "Layered-FG Flattening (RGB %d,%d,%d; ink ΔE p99 %.1f, "
                    + "QA SSIM %.4f, p05 %.4f, inkDelta %.5f)",
                draft.descriptor.red, draft.descriptor.green, draft.descriptor.blue,
                draft.descriptor.inkSpreadDeltaEP99,
                quality.globalSSIM, quality.p05TileSSIM, quality.inkDelta))
        return MRCProvision(resourceID: resourceID, pageIndex: draft.page.pageIndex,
                            candidates: [PreparedMRCCandidate(candidate: candidate, bundle: draft.payload)])
    }

    /// Deterministically builds the 1×1 FlateDecode stream for Executor / regeneration.
    static func encodeSolidPayload(components: Int, red: UInt8, green: UInt8, blue: UInt8) -> Data? {
        let raw = components == 1 ? Data([red]) : Data([red, green, blue])
        return ImageProcessor.flateBest(raw)
    }

    // MARK: Ink-Colour Sampling Under 1-Bit Mask

    static func sampleInkColor(foreground: PDFImageResource,
                               maskBits: Data,
                               maskWidth: Int,
                               maskHeight: Int,
                               inkBit: UInt8,
                               pixels: ImagePixelSource) -> InkSample? {
        let maxDim = max(foreground.width, foreground.height, 1)
        let scale = min(1.0, Double(samplingMaxEdge) / Double(maxDim))
        let sampleW = max(1, Int((Double(foreground.width) * scale).rounded()))
        let sampleH = max(1, Int((Double(foreground.height) * scale).rounded()))
        let sampleSize = PixelSize(width: sampleW, height: sampleH)

        guard CompressionPlanner.canDecode(foreground, target: sampleSize, pixels: pixels),
              let decodedFG = pixels.decodedImage(for: foreground, target: sampleSize),
              let fgResized = ImageResampler.resize(decodedFG, to: sampleSize, components: 3),
              let fgRGB = ImageResampler.rawBitmap(fgResized, components: 3) else {
            return nil
        }

        let pixelCount = sampleW * sampleH
        guard fgRGB.count >= pixelCount * 3 else { return nil }

        // Downsample 1-bit mask onto (sampleW, sampleH) by counting ink bits per box cell.
        let maskRowBytes = (maskWidth + 7) / 8
        guard maskBits.count >= maskRowBytes * maskHeight else { return nil }

        var inkCellCount = [UInt32](repeating: 0, count: pixelCount)
        var totalCellCount = [UInt32](repeating: 0, count: pixelCount)
        let xMap = (0..<maskWidth).map { $0 * sampleW / maskWidth }

        maskBits.withUnsafeBytes { rawBuf in
            guard let src = rawBuf.baseAddress?.assumingMemoryBound(to: UInt8.self) else { return }
            inkCellCount.withUnsafeMutableBufferPointer { inkBuf in
                totalCellCount.withUnsafeMutableBufferPointer { totBuf in
                    guard let inkPtr = inkBuf.baseAddress, let totPtr = totBuf.baseAddress else { return }
                    let xorByte: UInt8 = inkBit == 1 ? 0x00 : 0xFF
                    let trailingBits = maskWidth & 7
                    let lastByteMask: UInt8 = trailingBits == 0 ? 0xFF : (UInt8(0xFF) << UInt8(8 - trailingBits))
                    for y in 0..<maskHeight {
                        let sy = y * sampleH / maskHeight
                        let rowBase = sy &* sampleW
                        let srcRow = src + y * maskRowBytes
                        for byteIdx in 0..<maskRowBytes {
                            var bits = srcRow[byteIdx] ^ xorByte
                            if byteIdx == maskRowBytes - 1 { bits &= lastByteMask }
                            let xStart = byteIdx &<< 3
                            let xEnd = min(maskWidth, xStart + 8)
                            // Increment total cell counts for this byte's pixels.
                            for x in xStart..<xEnd {
                                totPtr[rowBase &+ xMap[x]] &+= 1
                            }
                            if bits != 0 {
                                for bit in 0..<(xEnd - xStart) where (bits & (0x80 >> UInt8(bit))) != 0 {
                                    inkPtr[rowBase &+ xMap[xStart &+ bit]] &+= 1
                                }
                            }
                        }
                    }
                }
            }
        }

        let comps = foreground.pixelColorSpace.componentCount == 1 ? 1 : 3

        // Include every ink-containing cell, not just thick text strokes:
        // otherwise sparse colored diagram lines can disappear from the census.
        var inkIndices: [Int] = []
        inkIndices.reserveCapacity(pixelCount / 8)
        var histR = [Int](repeating: 0, count: 256)
        var histG = [Int](repeating: 0, count: 256)
        var histB = [Int](repeating: 0, count: 256)
        var fullInkPixels: UInt64 = 0
        var totalHistWeight = 0

        fgRGB.withUnsafeBytes { rawBuf in
            guard let rgb = rawBuf.baseAddress?.assumingMemoryBound(to: UInt8.self) else { return }
            for i in 0..<pixelCount {
                let ic = inkCellCount[i]
                fullInkPixels &+= UInt64(ic)
                let tc = totalCellCount[i]
                if tc > 0 && ic > 0 {
                    inkIndices.append(i)
                    let weight = Int(ic)
                    totalHistWeight &+= weight
                    let o = i &* 3
                    histR[Int(rgb[o])] &+= weight
                    histG[Int(rgb[o &+ 1])] &+= weight
                    histB[Int(rgb[o &+ 2])] &+= weight
                }
            }
        }

        let inkCount = inkIndices.count
        let inkFraction = Double(fullInkPixels) / Double(max(maskWidth * maskHeight, 1))
        if inkCount == 0 {
            return InkSample(components: comps, red: 0, green: 0, blue: 0,
                             inkFraction: 0, deltaEMedian: 0,
                             deltaEP95: 0, deltaEP99: 0,
                             chromaSpreadP95: 0, chromaSpreadP99: 0, chromaSpreadP998: 0)
        }

        func histogramMedian(_ hist: [Int], total: Int) -> UInt8 {
            let half = total / 2
            var acc = 0
            for v in 0..<256 {
                acc += hist[v]
                if acc > half { return UInt8(v) }
            }
            return 0
        }

        let medR = histogramMedian(histR, total: totalHistWeight)
        let medG = histogramMedian(histG, total: totalHistWeight)
        let medB = histogramMedian(histB, total: totalHistWeight)
        let medLab = sRGBToLab(medR, medG, medB)

        // Pass 2: CIE ΔE76 and chromatic spread ΔC_ab from median ink colour.
        var deltaEs = [Double](repeating: 0, count: inkCount)
        var deltaCs = [Double](repeating: 0, count: inkCount)
        fgRGB.withUnsafeBytes { rawBuf in
            guard let rgb = rawBuf.baseAddress?.assumingMemoryBound(to: UInt8.self) else { return }
            for k in 0..<inkCount {
                let o = inkIndices[k] &* 3
                let lab = sRGBToLab(rgb[o], rgb[o &+ 1], rgb[o &+ 2])
                let dL = lab.L - medLab.L
                let da = lab.a - medLab.a
                let db = lab.b - medLab.b
                deltaEs[k] = (dL * dL + da * da + db * db).squareRoot()
                deltaCs[k] = (da * da + db * db).squareRoot()
            }
        }
        deltaEs.sort()
        deltaCs.sort()

        func percentile(_ sorted: [Double], _ p: Double) -> Double {
            guard !sorted.isEmpty else { return 0 }
            let idx = min(sorted.count - 1, max(0, Int((Double(sorted.count - 1) * p).rounded())))
            return sorted[idx]
        }

        return InkSample(
            components: comps,
            red: medR, green: medG, blue: medB,
            inkFraction: inkFraction,
            deltaEMedian: percentile(deltaEs, 0.50),
            deltaEP95: percentile(deltaEs, 0.95),
            deltaEP99: percentile(deltaEs, 0.99),
            chromaSpreadP95: percentile(deltaCs, 0.95),
            chromaSpreadP99: percentile(deltaCs, 0.99),
            chromaSpreadP998: percentile(deltaCs, 0.998))
    }

    // MARK: Fast sRGB → CIE L*a*b* (D65)

    private static let srgbLinearLUT: [Double] = (0..<256).map { i in
        let c = Double(i) / 255.0
        return c > 0.04045 ? pow((c + 0.055) / 1.055, 2.4) : c / 12.92
    }

    private static func labF(_ t: Double) -> Double {
        t > 0.008856 ? cbrt(t) : 7.787 * t + 16.0 / 116.0
    }

    private static func sRGBToLab(_ r: UInt8, _ g: UInt8, _ b: UInt8) -> (L: Double, a: Double, b: Double) {
        let rl = srgbLinearLUT[Int(r)]
        let gl = srgbLinearLUT[Int(g)]
        let bl = srgbLinearLUT[Int(b)]
        let x = (0.4124 * rl + 0.3576 * gl + 0.1805 * bl) / 0.95047
        let y = (0.2126 * rl + 0.7152 * gl + 0.0722 * bl)
        let z = (0.0193 * rl + 0.1192 * gl + 0.9505 * bl) / 1.08883
        let fx = labF(x), fy = labF(y), fz = labF(z)
        return (116.0 * fy - 16.0, 500.0 * (fx - fy), 200.0 * (fy - fz))
    }

    // MARK: CGPDF 1-Bit Mask Inspection & Native Decoding

    private struct MaskMeta {
        let width: Int
        let height: Int
        let isExplicitMask: Bool
        let inkBit: UInt8
    }

    /// Inspects the foreground XObject dictionary on `page` via CoreGraphics
    /// without decoding any stream bytes.
    private static func inspectOneBitMask(page: CGPDFPage,
                                          resourceName: String) -> MaskMeta? {
        guard let fgDict = foregroundImageDict(page: page, resourceName: resourceName) else {
            return nil
        }
        var maskStream: CGPDFStreamRef?
        var isExplicitMask = false
        if CGPDFDictionaryGetStream(fgDict, "SMask", &maskStream), maskStream != nil {
            isExplicitMask = false
        } else if CGPDFDictionaryGetStream(fgDict, "Mask", &maskStream), maskStream != nil {
            isExplicitMask = true
        } else {
            return nil
        }
        guard let maskStream, let md = CGPDFStreamGetDictionary(maskStream) else { return nil }

        // Reject /SMask with /Matte (premultiplied colour requires identical dimensions).
        var matteObj: CGPDFObjectRef?
        if CGPDFDictionaryGetObject(md, "Matte", &matteObj) { return nil }

        var width: CGPDFInteger = 0
        var height: CGPDFInteger = 0
        guard CGPDFDictionaryGetInteger(md, "Width", &width),
              CGPDFDictionaryGetInteger(md, "Height", &height),
              width > 0, height > 0,
              width <= CompressionPlanner.maximumDecodablePixels,
              height <= CompressionPlanner.maximumDecodablePixels,
              width * height <= CompressionPlanner.maximumDecodablePixels else { return nil }

        var isImageMaskBool: CGPDFBoolean = 0
        let hasImageMask = CGPDFDictionaryGetBoolean(md, "ImageMask", &isImageMaskBool)
            && isImageMaskBool != 0

        var bpc: CGPDFInteger = 0
        let hasBPC = CGPDFDictionaryGetInteger(md, "BitsPerComponent", &bpc)
        if isExplicitMask {
            guard hasImageMask, !hasBPC || bpc == 1 else { return nil }
        } else {
            guard hasBPC && bpc == 1 else { return nil }
        }

        // Determine ink bit polarity from PDF spec (/ImageMask vs /SMask + /Decode).
        var d0 = 0.0
        var d1 = 1.0
        var decArr: CGPDFArrayRef?
        if CGPDFDictionaryGetArray(md, "Decode", &decArr), let decArr,
           CGPDFArrayGetCount(decArr) == 2 {
            var v0: CGPDFReal = 0
            var v1: CGPDFReal = 0
            if CGPDFArrayGetNumber(decArr, 0, &v0), CGPDFArrayGetNumber(decArr, 1, &v1) {
                d0 = Double(v0)
                d1 = Double(v1)
            }
        }
        guard (d0 == 0 && d1 == 1) || (d0 == 1 && d1 == 0) else { return nil }
        let inkBit: UInt8
        if isExplicitMask && hasImageMask {
            // PDF ImageMask: default [0 1] paints sample 0 as ink; [1 0] paints sample 1.
            inkBit = d0 <= d1 ? 0 : 1
        } else {
            // PDF SMask: default [0 1] maps sample 1 to opaque ink; [1 0] maps sample 0.
            inkBit = d1 >= d0 ? 1 : 0
        }

        return MaskMeta(width: Int(width), height: Int(height),
                        isExplicitMask: isExplicitMask, inkBit: inkBit)
    }

    /// Uses CoreGraphics' native `CGPDFStreamCopyData` to decode the 1-bit mask
    /// (JBIG2, CCITT, Flate, LZW, RunLength) directly to packed 1-bit pixels.
    private static func copyDecodedOneBitMaskBytes(page: CGPDFPage,
                                                   resourceName: String,
                                                   isExplicitMask: Bool,
                                                   expectedWidth: Int,
                                                   expectedHeight: Int) -> Data? {
        guard let fgDict = foregroundImageDict(page: page, resourceName: resourceName) else {
            return nil
        }
        var maskStream: CGPDFStreamRef?
        let key = isExplicitMask ? "Mask" : "SMask"
        guard CGPDFDictionaryGetStream(fgDict, key, &maskStream),
              let maskStream else { return nil }
        var format: CGPDFDataFormat = .raw
        guard let cfData = CGPDFStreamCopyData(maskStream, &format),
              format == .raw else { return nil }
        let data = cfData as Data
        let expectedBytes = ((expectedWidth + 7) / 8) * expectedHeight
        guard data.count == expectedBytes else { return nil }
        return data
    }

    private static func foregroundImageDict(page: CGPDFPage,
                                            resourceName: String) -> CGPDFDictionaryRef? {
        guard let pageDict = page.dictionary,
              let resources = resolveInheritedDictionary(pageDict, key: "Resources") else {
            return nil
        }
        var xobjects: CGPDFDictionaryRef?
        guard CGPDFDictionaryGetDictionary(resources, "XObject", &xobjects),
              let xobjects else { return nil }
        var fgStream: CGPDFStreamRef?
        guard CGPDFDictionaryGetStream(xobjects, resourceName, &fgStream),
              let fgStream else { return nil }
        return CGPDFStreamGetDictionary(fgStream)
    }

    private static func resolveInheritedDictionary(_ dict: CGPDFDictionaryRef,
                                                   key: String) -> CGPDFDictionaryRef? {
        var current: CGPDFDictionaryRef? = dict
        var depth = 0
        while let d = current, depth < 32 {
            var found: CGPDFDictionaryRef?
            if CGPDFDictionaryGetDictionary(d, key, &found), let found {
                return found
            }
            var parent: CGPDFDictionaryRef?
            guard CGPDFDictionaryGetDictionary(d, "Parent", &parent) else { break }
            current = parent
            depth += 1
        }
        return nil
    }
}
