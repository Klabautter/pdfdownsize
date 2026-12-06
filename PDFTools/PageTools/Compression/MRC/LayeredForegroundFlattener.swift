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
// the per-page ink spread check and/or QA and remain KEEP.
//
// Because the 1-bit mask, background image, placements, and OCR text layer are
// byte-identical, clean 2-layer pages with aligned FG/BG CTMs are QA-verified
// directly in layer space (`(1-α)·BG + α·FG` vs `(1-α)·BG + α·solid`), reusing
// the already-decoded mask and reduced foreground without opening PDFKit or
// accumulating PDFKit page caches. Pages with secondary images, `/Decode`
// arrays, unaligned CTMs, or undecodable backgrounds fall back fail-closed to
// full-page PDFKit QA with periodic `PDFDocument` resets to bound peak RSS.
//
// Fail-closed decode contract: an undecodable or uninformative 1-bit mask
// (CoreGraphics' JBIG2 decoder returns an all-0xFF buffer on error), a mask
// with zero or full ink coverage, or a foreground/background raster that
// CoreGraphics did not fully draw (alpha != 255) all reject the page (KEEP).
// Both QA paths decode the mask with the same CoreGraphics decoder, so they
// cannot catch a bad mask decode themselves.

/// A QA-verified foreground-flattening candidate for one resource.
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

    /// Maximum edge of the 8-aligned sampling & layer-space QA grid.
    /// 432 px preserves thin-stroke ink fidelity while letting OpenJPEG decode
    /// high-res book foregrounds at `reduce=3` and backgrounds at `reduce=1`.
    static let samplingMaxEdge = 432

    /// Tight CIE L*a*b* ink-colour spread bounds under the 1-bit mask.
    /// Both chromatic spread (`ΔC_ab`, hue/saturation) and total `ΔE76`
    /// (including lightness) must stay within bounds.
    static let maximumInkChromaSpreadP95 = 12.0
    static let maximumInkChromaSpreadP99 = 18.0
    static let maximumInkChromaSpreadP998 = 28.0
    static let maximumInkDeltaEMedian = 12.0
    static let maximumInkDeltaEP95 = 32.0
    static let maximumInkDeltaEP99 = 45.0

    /// Strict page QA gates before export (layer-space composite or PDFKit fallback).
    /// The 1-bit mask and background are byte-identical and untouched, so strokes
    /// cannot disappear; we gate on structure, worst tiles, peak chroma fidelity,
    /// and mean luma shift rather than the arbitrary luma<128 cliff.
    static let minimumPageGlobalSSIM = 0.99
    static let minimumPageP05TileSSIM = 0.97
    static let maximumPageMeanAbsDiff = 3.5
    static let maximumPagePeakDeltaE76 = QualityGatePolicy.peakDeltaE76Floor

    /// Minimum coverage ratio for both foreground and companion background images.
    static let minimumLayerCoverage = 0.90

    /// Pages processed per worker before reopening `CGPDFDocument` / `PDFDocument`
    /// so CoreGraphics and PDFKit evict internal page/stream caches promptly.
    static let documentResetInterval = 16

    /// Parallel workers for lightweight Phase 2 sampling + layer-space QA,
    /// bounded by both CPU cores and physical RAM (8 GB safe).
    static func workerConcurrency(
        physicalMemoryBytes: UInt64 = ProcessInfo.processInfo.physicalMemory,
        activeProcessors: Int = ProcessInfo.processInfo.activeProcessorCount
    ) -> Int {
        let cores = max(1, activeProcessors - 2)
        let ramGB = physicalMemoryBytes / (1024 * 1024 * 1024)
        let ramCap: Int
        if ramGB <= 8 {
            ramCap = 2
        } else if ramGB <= 16 {
            ramCap = 3
        } else {
            ramCap = 4
        }
        return max(1, min(cores, ramCap))
    }

    /// Stricter worker cap for the PDFKit fallback path (Phase 3), where each
    /// worker holds two `PDFDocument` instances across `documentResetInterval` pages.
    static func fallbackWorkerConcurrency(
        physicalMemoryBytes: UInt64 = ProcessInfo.processInfo.physicalMemory,
        activeProcessors: Int = ProcessInfo.processInfo.activeProcessorCount
    ) -> Int {
        let ramGB = physicalMemoryBytes / (1024 * 1024 * 1024)
        let ramCap = ramGB <= 8 ? 1 : (ramGB <= 16 ? 2 : 3)
        return max(1, min(workerConcurrency(physicalMemoryBytes: physicalMemoryBytes,
                                            activeProcessors: activeProcessors), ramCap))
    }

    /// Aspect-preserving 8-aligned grid size bounded by `maxEdge` on the longer side.
    static func samplingGridSize(width: Int, height: Int, maxEdge: Int = samplingMaxEdge) -> PixelSize {
        let maxDim = max(width, height, 1)
        let scale = min(1.0, Double(maxEdge) / Double(maxDim))
        let rawW = max(8, Int((Double(width) * scale).rounded()))
        let rawH = max(8, Int((Double(height) * scale).rounded()))
        let w = max(8, rawW - (rawW % 8))
        let h = max(8, rawH - (rawH % 8))
        return PixelSize(width: w, height: h)
    }

    // MARK: Metadata & Sampling Types

    struct EligiblePage: Sendable {
        let pageIndex: Int
        let foreground: PDFImageResource
        let background: PDFImageResource
        let resourceName: String
        let maskWidth: Int
        let maskHeight: Int
        let isExplicitMask: Bool
        /// Bit value (0 or 1) in the decoded 1-bit mask stream that represents
        /// opaque ink (after accounting for `/ImageMask` and `/Decode`).
        let inkBit: UInt8
        /// True when the page has only aligned FG + BG layers with no secondary
        /// images or `/Decode` arrays, allowing direct layer-space composite QA.
        let canUseLayerSpaceQA: Bool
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

    /// Reused decoded buffers from Phase 2 sampling so Layer-Space QA avoids
    /// re-decoding the foreground or downsampling the 1-bit mask a second time.
    private struct SampleGrid {
        let width: Int
        let height: Int
        let fgRGBA: [UInt8]
        let inkCellCount: [UInt32]
        let xCellCount: [UInt32]
        let yCellCount: [UInt32]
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
            let background: PDFImageResource
            let resourceName: String
            let canUseLayerSpaceQA: Bool
        }
        var candidates: [CandidateEntry] = []
        for analysis in pageAnalyses {
            guard analysis.classification == .rasterScan
                    || analysis.classification == .rasterScanWithOCR,
                  analysis.pageArea > 0,
                  let entries = byPage[analysis.pageIndex],
                  entries.count >= 2 else { continue }

            var fgCandidate: (resource: PDFImageResource, placement: PDFImagePlacement, coverage: Double)?
            var bgCandidate: (resource: PDFImageResource, placement: PDFImagePlacement, coverage: Double)?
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
                    bgCandidate = (res, placed, cov)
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

            let layerSpaceEligible = otherCoverage == 0
                && !res.hasDecodeArray
                && !bg.resource.hasDecodeArray
                && bg.resource.pixelColorSpace.isDirectlyRenderable
                && areLayersAligned(fg: fg.placement, bg: bg.placement)

            candidates.append(CandidateEntry(
                pageIndex: analysis.pageIndex,
                foreground: res,
                background: bg.resource,
                resourceName: trimmed,
                canUseLayerSpaceQA: layerSpaceEligible))
        }

        guard !candidates.isEmpty else { return [] }

        var eligible: [EligiblePage] = []
        eligible.reserveCapacity(candidates.count)
        // Inspect dictionaries in bounded batches so CGPDFDocument does not retain
        // hundreds of page dictionaries across large books.
        var offset = 0
        while offset < candidates.count {
            let batchEnd = min(candidates.count, offset + 64)
            autoreleasepool {
                guard let cgDoc = CGPDFDocument(inputURL as CFURL) else { return }
                for i in offset..<batchEnd {
                    let item = candidates[i]
                    guard let cgPage = cgDoc.page(at: item.pageIndex + 1),
                          let meta = inspectOneBitMask(page: cgPage, resourceName: item.resourceName) else {
                        continue
                    }
                    eligible.append(EligiblePage(
                        pageIndex: item.pageIndex,
                        foreground: item.foreground,
                        background: item.background,
                        resourceName: item.resourceName,
                        maskWidth: meta.width,
                        maskHeight: meta.height,
                        isExplicitMask: meta.isExplicitMask,
                        inkBit: meta.inkBit,
                        canUseLayerSpaceQA: item.canUseLayerSpaceQA))
                }
            }
            offset = batchEnd
        }
        return eligible
    }

    /// Verifies that FG and BG share the same affine placement (rotation, flip,
    /// scale, and origin within 5% of page scale) so direct pixel compositing
    /// matches the PDF page rendering.
    static func areLayersAligned(fg: PDFImagePlacement, bg: PDFImagePlacement) -> Bool {
        guard let ft = fg.transform, let bt = bg.transform,
              ft.count == 6, bt.count == 6 else { return false }
        let refScale = max(hypot(ft[0], ft[1]), hypot(ft[2], ft[3]),
                           hypot(bt[0], bt[1]), hypot(bt[2], bt[3]), 1.0)
        return abs(ft[0] - bt[0]) <= 0.05 * refScale
            && abs(ft[1] - bt[1]) <= 0.05 * refScale
            && abs(ft[2] - bt[2]) <= 0.05 * refScale
            && abs(ft[3] - bt[3]) <= 0.05 * refScale
            && abs(ft[4] - bt[4]) <= 0.05 * refScale
            && abs(ft[5] - bt[5]) <= 0.05 * refScale
    }

    private struct Draft: Sendable {
        let page: EligiblePage
        let sample: InkSample
        let descriptor: FlattenForegroundDescriptor
        let payload: Data
        let sampleMs: Double
    }

    // MARK: Phase 2 + 3 — Provision (Sampling + Layer-Space QA + PDFKit Fallback)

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

        // Phase 2 (parallel): each worker processes its pages in bounded batches,
        // resetting CGPDFDocument every `documentResetInterval` pages to evict
        // decoded JBIG2/page caches. Clean 2-layer pages run layer-space composite
        // QA inline reusing the decoded mask + FG; exotic or sparse borderline
        // pages queue for full-page PDFKit QA.
        let workers = min(workerConcurrency(), pages.count)
        let workerResults: [([MRCProvision], [Draft])] = ParallelWork.map(
            count: workers, limit: workers
        ) { workerIndex in
            var verified: [MRCProvision] = []
            var fallbackDrafts: [Draft] = []

            var myIndices: [Int] = []
            var cursor = workerIndex
            while cursor < pages.count {
                myIndices.append(cursor)
                cursor += workers
            }

            var batchStart = 0
            while batchStart < myIndices.count {
                if let isCancelled, isCancelled() { break }
                let batchEnd = min(myIndices.count, batchStart + documentResetInterval)
                autoreleasepool {
                    guard let cgDoc = CGPDFDocument(inputURL as CFURL) else { return }
                    for pos in batchStart..<batchEnd {
                        if let isCancelled, isCancelled() { break }
                        let page = pages[myIndices[pos]]
                        let start = ContinuousClock.now
                        autoreleasepool {
                            guard let cgPage = cgDoc.page(at: page.pageIndex + 1),
                                  let maskBits = copyDecodedOneBitMaskBytes(
                                      page: cgPage,
                                      resourceName: page.resourceName,
                                      isExplicitMask: page.isExplicitMask,
                                      expectedWidth: page.maskWidth,
                                      expectedHeight: page.maskHeight),
                                  let (sample, grid) = sampleInkColorWithGrid(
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
                                  payload.count < page.foreground.encodedByteCount else { return }

                            let descriptor = FlattenForegroundDescriptor(
                                pageIndex: page.pageIndex,
                                components: sample.components,
                                red: sample.red,
                                green: sample.green,
                                blue: sample.blue,
                                inkSpreadDeltaEP99: sample.deltaEP99,
                                inkFraction: sample.inkFraction,
                                decodeApplied: page.foreground.hasDecodeArray)
                            let draft = Draft(page: page, sample: sample, descriptor: descriptor,
                                              payload: payload, sampleMs: stageMs(since: start))

                            if page.canUseLayerSpaceQA,
                               let quality = measureLayerSpaceQA(
                                   background: page.background,
                                   grid: grid,
                                   solidRed: sample.red,
                                   solidGreen: sample.green,
                                   solidBlue: sample.blue,
                                   pixels: pixels) {
                                if passesPageQA(quality) {
                                    verified.append(makeProvision(
                                        draft: draft, quality: quality,
                                        runtimeMs: stageMs(since: start)))
                                    return
                                }
                                if !isBorderlineLayerQA(quality) {
                                    return
                                }
                            }
                            fallbackDrafts.append(draft)
                        }
                    }
                }
                batchStart = batchEnd
            }
            return (verified, fallbackDrafts)
        }
        if let isCancelled, isCancelled() { throw CancellationError() }

        var verified = workerResults.flatMap { $0.0 }
        let fallbackDrafts = workerResults.flatMap { $0.1 }.sorted { $0.page.pageIndex < $1.page.pageIndex }

        // Phase 3 (PDFKit fallback ONLY for pages ineligible for layer-space QA
        // or sparse borderline p05 cases). Uses periodic PDFDocument resets every
        // `documentResetInterval` pages so peak RSS stays bounded.
        if !fallbackDrafts.isEmpty {
            let scratchURL = SessionScratch.makeURL(prefix: "fg-flatten-qa-")
            defer { try? FileManager.default.removeItem(at: scratchURL) }
            do {
                try autoreleasepool {
                    let scratch = try PDFCoreDocument(path: inputURL.path)
                    for draft in fallbackDrafts {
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
                }
            } catch is CancellationError {
                throw CancellationError()
            } catch {
                return verified.sorted { $0.pageIndex < $1.pageIndex }
            }
            if let isCancelled, isCancelled() { throw CancellationError() }

            let qaWorkers = min(fallbackWorkerConcurrency(), fallbackDrafts.count)
            let qaStart = ContinuousClock.now
            let fallbackVerified: [[MRCProvision]] = ParallelWork.map(
                count: qaWorkers, limit: qaWorkers
            ) { workerIndex in
                var passed: [MRCProvision] = []
                var myIndices: [Int] = []
                var cursor = workerIndex
                while cursor < fallbackDrafts.count {
                    myIndices.append(cursor)
                    cursor += qaWorkers
                }
                var batchStart = 0
                while batchStart < myIndices.count {
                    if let isCancelled, isCancelled() { break }
                    let batchEnd = min(myIndices.count, batchStart + documentResetInterval)
                    autoreleasepool {
                        guard let sourceDoc = PDFDocument(url: inputURL),
                              let outputDoc = PDFDocument(url: scratchURL) else { return }
                        for pos in batchStart..<batchEnd {
                            if let isCancelled, isCancelled() { break }
                            let draft = fallbackDrafts[myIndices[pos]]
                            let quality: MRCPageQuality? = autoreleasepool {
                                guard let srcPage = sourceDoc.page(at: draft.page.pageIndex),
                                      let outPage = outputDoc.page(at: draft.page.pageIndex) else {
                                    return nil
                                }
                                return MRCPageQA.measure(sourcePage: srcPage, outputPage: outPage,
                                                         measurementEdge: 1024)
                            }
                            guard let quality, passesPageQA(quality) else { continue }
                            let runtimeMs = draft.sampleMs
                                + stageMs(since: qaStart) / Double(max(fallbackDrafts.count, 1))
                            passed.append(makeProvision(draft: draft, quality: quality, runtimeMs: runtimeMs))
                        }
                    }
                    batchStart = batchEnd
                }
                return passed
            }
            if let isCancelled, isCancelled() { throw CancellationError() }
            verified.append(contentsOf: fallbackVerified.flatMap { $0 })
        }

        verified.sort { $0.pageIndex < $1.pageIndex }
        return verified
    }

    static func passesPageQA(_ quality: MRCPageQuality) -> Bool {
        quality.globalSSIM >= minimumPageGlobalSSIM
            && quality.p05TileSSIM >= minimumPageP05TileSSIM
            && quality.meanAbsDiff <= maximumPageMeanAbsDiff
            && (quality.peakDeltaE76 ?? 0) <= maximumPagePeakDeltaE76
    }

    /// Sparse, very-low-diff pages where the 432 px layer-space tile grid hits
    /// a slightly lower p05 tile score than full-res 1024 px PDFKit QA; verify
    /// those rare cases via PDFKit fallback instead of silently rejecting them.
    static func isBorderlineLayerQA(_ quality: MRCPageQuality) -> Bool {
        quality.globalSSIM >= minimumPageGlobalSSIM
            && quality.p05TileSSIM >= 0.95
            && quality.p05TileSSIM < minimumPageP05TileSSIM
            && quality.meanAbsDiff <= 1.0
            && (quality.peakDeltaE76 ?? 0) <= maximumPagePeakDeltaE76
    }

    /// Direct layer-space composite QA when mask, background, placement, and OCR
    /// are byte-identical: compares `(1-α)·BG + α·FG` against `(1-α)·BG + α·solid`
    /// on the reused 8-aligned `(grid.width × grid.height)` grid.
    private static func measureLayerSpaceQA(
        background: PDFImageResource,
        grid: SampleGrid,
        solidRed: UInt8,
        solidGreen: UInt8,
        solidBlue: UInt8,
        pixels: ImagePixelSource
    ) -> MRCPageQuality? {
        let w = grid.width, h = grid.height
        guard w >= 8, h >= 8, w % 8 == 0, h % 8 == 0 else { return nil }
        let target = PixelSize(width: w, height: h)
        guard CompressionPlanner.canDecode(background, target: target, pixels: pixels),
              let decodedBG = pixels.decodedImage(for: background, target: target),
              let bgRGBA = renderRGBA(decodedBG, size: target) else {
            return nil
        }

        let pixelCount = w * h
        let byteCount = pixelCount * 4
        guard bgRGBA.count >= byteCount, grid.fgRGBA.count >= byteCount else { return nil }

        var origRGBA = [UInt8](repeating: 255, count: byteCount)
        var flatRGBA = [UInt8](repeating: 255, count: byteCount)
        var origLuma = [Float](repeating: 0, count: pixelCount)
        var flatLuma = [Float](repeating: 0, count: pixelCount)

        let sR = Float(solidRed)
        let sG = Float(solidGreen)
        let sB = Float(solidBlue)

        var changed = 0
        var totalAbsDiff: Double = 0
        var inkSource = 0
        var inkOutput = 0

        bgRGBA.withUnsafeBufferPointer { bgBuf in
            grid.fgRGBA.withUnsafeBufferPointer { fgBuf in
                grid.inkCellCount.withUnsafeBufferPointer { inkBuf in
                    grid.xCellCount.withUnsafeBufferPointer { xCntBuf in
                        grid.yCellCount.withUnsafeBufferPointer { yCntBuf in
                            origRGBA.withUnsafeMutableBufferPointer { oRGBABuf in
                                flatRGBA.withUnsafeMutableBufferPointer { fRGBABuf in
                                    origLuma.withUnsafeMutableBufferPointer { oLumaBuf in
                                        flatLuma.withUnsafeMutableBufferPointer { fLumaBuf in
                                            guard let bg = bgBuf.baseAddress,
                                                  let fg = fgBuf.baseAddress,
                                                  let ink = inkBuf.baseAddress,
                                                  let xCnt = xCntBuf.baseAddress,
                                                  let yCnt = yCntBuf.baseAddress,
                                                  let oRGBA = oRGBABuf.baseAddress,
                                                  let fRGBA = fRGBABuf.baseAddress,
                                                  let oLuma = oLumaBuf.baseAddress,
                                                  let fLuma = fLumaBuf.baseAddress else { return }
                                            for y in 0..<h {
                                                let yc = yCnt[y]
                                                let rowStart = y &* w
                                                for x in 0..<w {
                                                    let i = rowStart &+ x
                                                    let o = i &* 4
                                                    let ic = ink[i]
                                                    if ic == 0 {
                                                        let r = bg[o], g = bg[o &+ 1], b = bg[o &+ 2]
                                                        oRGBA[o] = r; oRGBA[o &+ 1] = g; oRGBA[o &+ 2] = b; oRGBA[o &+ 3] = 255
                                                        fRGBA[o] = r; fRGBA[o &+ 1] = g; fRGBA[o &+ 2] = b; fRGBA[o &+ 3] = 255
                                                        let lum = (299 &* Int(r) &+ 587 &* Int(g) &+ 114 &* Int(b)) / 1000
                                                        let fLum = Float(lum)
                                                        oLuma[i] = fLum
                                                        fLuma[i] = fLum
                                                        if lum < 128 { inkSource &+= 1; inkOutput &+= 1 }
                                                    } else {
                                                        let tc = xCnt[x] &* yc
                                                        let alpha = tc > 0 ? min(1.0, Float(ic) / Float(tc)) : 0.0
                                                        let invA = 1.0 - alpha
                                                        let br = Float(bg[o]), bgg = Float(bg[o &+ 1]), bb = Float(bg[o &+ 2])
                                                        let oR = UInt8(clamping: Int((invA * br + alpha * Float(fg[o]) + 0.5)))
                                                        let oG = UInt8(clamping: Int((invA * bgg + alpha * Float(fg[o &+ 1]) + 0.5)))
                                                        let oB = UInt8(clamping: Int((invA * bb + alpha * Float(fg[o &+ 2]) + 0.5)))
                                                        let fR = UInt8(clamping: Int((invA * br + alpha * sR + 0.5)))
                                                        let fG = UInt8(clamping: Int((invA * bgg + alpha * sG + 0.5)))
                                                        let fB = UInt8(clamping: Int((invA * bb + alpha * sB + 0.5)))
                                                        oRGBA[o] = oR; oRGBA[o &+ 1] = oG; oRGBA[o &+ 2] = oB; oRGBA[o &+ 3] = 255
                                                        fRGBA[o] = fR; fRGBA[o &+ 1] = fG; fRGBA[o &+ 2] = fB; fRGBA[o &+ 3] = 255
                                                        let lA = (299 &* Int(oR) &+ 587 &* Int(oG) &+ 114 &* Int(oB)) / 1000
                                                        let lB = (299 &* Int(fR) &+ 587 &* Int(fG) &+ 114 &* Int(fB)) / 1000
                                                        oLuma[i] = Float(lA)
                                                        fLuma[i] = Float(lB)
                                                        let d = abs(lA &- lB)
                                                        if d > 15 { changed &+= 1 }
                                                        totalAbsDiff += Double(d)
                                                        if lA < 128 { inkSource &+= 1 }
                                                        if lB < 128 { inkOutput &+= 1 }
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        guard let ssim = QualityGates.ssimGlobalAndP05(
            referenceLuma: origLuma, candidateLuma: flatLuma, width: w, height: h
        ) else { return nil }

        let census = ChromaCensus.measure(rgba: origRGBA, width: w, height: h)
        var peakDeltaE: Double? = nil
        if !census.isNeutral {
            peakDeltaE = fastLayerPeakDeltaE76(
                origRGBA: origRGBA,
                flatRGBA: flatRGBA,
                inkCellCount: grid.inkCellCount,
                pixelCount: pixelCount)
        }

        let total = Double(max(pixelCount, 1))
        return MRCPageQuality(
            globalSSIM: ssim.global,
            p05TileSSIM: ssim.p05,
            changedAreaRatio: Double(changed) / total,
            meanAbsDiff: totalAbsDiff / total,
            inkDelta: Double(abs(inkSource - inkOutput)) / total,
            peakDeltaE76: peakDeltaE)
    }

    /// Exact equivalent of `QualityGates.peakDeltaE76` for layer-space composites:
    /// skips Lab math on non-ink pixels (where `origRGBA == flatRGBA`, ΔE == 0)
    /// and uses the fast 4097-entry `fastSRGBToLab` LUT for ink pixels.
    private static func fastLayerPeakDeltaE76(
        origRGBA: [UInt8],
        flatRGBA: [UInt8],
        inkCellCount: [UInt32],
        pixelCount: Int
    ) -> Double {
        guard pixelCount > 0 else { return 0 }
        let minChroma = QualityGates.peakMinimumChroma
        var histogram = [Int](repeating: 0, count: 256)
        return origRGBA.withUnsafeBufferPointer { oBuf in
            flatRGBA.withUnsafeBufferPointer { fBuf in
                inkCellCount.withUnsafeBufferPointer { inkBuf in
                    guard let orig = oBuf.baseAddress,
                          let flat = fBuf.baseAddress,
                          let ink = inkBuf.baseAddress else { return 0.0 }
                    for i in 0..<pixelCount {
                        let o = i &* 4
                        let r = orig[o], g = orig[o &+ 1], b = orig[o &+ 2]
                        let ch = Int(max(r, max(g, b)) &- min(r, min(g, b)))
                        histogram[ch] &+= 1
                    }
                    let wanted = max(1, pixelCount / 100)
                    var threshold = 255
                    var covered = 0
                    while threshold > minChroma {
                        covered &+= histogram[threshold]
                        if covered >= wanted { break }
                        threshold &-= 1
                    }

                    var sum = 0.0
                    var count = 0
                    for i in 0..<pixelCount {
                        let o = i &* 4
                        let rA = orig[o], gA = orig[o &+ 1], bA = orig[o &+ 2]
                        let chA = Int(max(rA, max(gA, bA)) &- min(rA, min(gA, bA)))
                        if ink[i] == 0 {
                            // Background-only pixel: orig == flat -> ΔE == 0.
                            if chA >= threshold { count &+= 1 }
                            continue
                        }
                        let rB = flat[o], gB = flat[o &+ 1], bB = flat[o &+ 2]
                        let chB = Int(max(rB, max(gB, bB)) &- min(rB, min(gB, bB)))
                        let isPeak = chA >= threshold || (chA < minChroma && chB >= minChroma)
                        if !isPeak { continue }
                        let labA = fastSRGBToLab(rA, gA, bA)
                        let labB = fastSRGBToLab(rB, gB, bB)
                        let dL = Double(labA.L - labB.L)
                        let da = Double(labA.a - labB.a)
                        let db = Double(labA.b - labB.b)
                        sum += (dL * dL + da * da + db * db).squareRoot()
                        count &+= 1
                    }
                    return count > 0 ? sum / Double(count) : 0.0
                }
            }
        }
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
        sampleInkColorWithGrid(foreground: foreground, maskBits: maskBits,
                               maskWidth: maskWidth, maskHeight: maskHeight,
                               inkBit: inkBit, pixels: pixels)?.0
    }

    /// Single-draw RGBA bitmap extraction directly into `[UInt8]` (alpha = 255),
    /// eliminating the intermediate `ImageResampler.resize` + `rawBitmap` double draw.
    ///
    /// Fail-closed: the buffer starts fully transparent (`[0,0,0,0]`) and every
    /// source we draw is opaque, so any pixel whose alpha is not 255 afterwards
    /// means CoreGraphics silently skipped or partially drew the image (lazy
    /// decode failure, provider short read, unsupported colour space). Such a
    /// raster must never be sampled as `[0,0,0]` ink or self-validated in
    /// layer-space QA, so the whole render returns `nil` (page stays KEEP).
    static func renderRGBA(_ image: CGImage, size: PixelSize) -> [UInt8]? {
        let w = size.width, h = size.height
        guard w > 0, h > 0 else { return nil }
        var buffer = [UInt8](repeating: 0, count: w * h * 4)
        let ok: Bool = buffer.withUnsafeMutableBytes { raw in
            guard let ctx = CGContext(data: raw.baseAddress,
                                      width: w, height: h,
                                      bitsPerComponent: 8,
                                      bytesPerRow: w * 4,
                                      space: CGColorSpaceCreateDeviceRGB(),
                                      bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)
            else { return false }
            ctx.interpolationQuality = .medium
            ctx.draw(image, in: CGRect(x: 0, y: 0, width: w, height: h))
            return true
        }
        guard ok, isFullyOpaqueRGBA(buffer) else { return nil }
        return buffer
    }

    /// True when every alpha byte of a premultiplied-last RGBA buffer is 255.
    static func isFullyOpaqueRGBA(_ rgba: [UInt8]) -> Bool {
        guard !rgba.isEmpty, rgba.count % 4 == 0 else { return false }
        return rgba.withUnsafeBufferPointer { buf -> Bool in
            guard let base = buf.baseAddress else { return false }
            var minAlpha: UInt8 = 255
            var i = 3
            let n = buf.count
            while i < n {
                minAlpha = min(minAlpha, base[i])
                i &+= 4
            }
            return minAlpha == 255
        }
    }

    /// True when a packed 1-bit mask carries no information inside its
    /// `width × height` area: every sample is 0 or every sample is 1.
    ///
    /// CoreGraphics' JBIG2 decoder signals failure only on stderr
    /// (e.g. "Invalid symbol ID in JBIG2 symbol dictionary") and still returns a
    /// correctly sized, all-`0xFF` buffer from `CGPDFStreamCopyData`. Measured on
    /// Byrne's Euclid p2/92/107/185/210/213 and Darwin p39/332/368. Depending on
    /// `/Decode` that reads as "no ink" (flatten to `[0,0,0]`, self-validating QA)
    /// or "all ink". A genuinely uniform mask has nothing worth flattening
    /// either, so both cases fail closed.
    static func isUniformOneBitMask(_ bits: Data, width: Int, height: Int) -> Bool {
        let rowBytes = (width + 7) / 8
        guard width > 0, height > 0, bits.count >= rowBytes * height else { return true }
        let trailing = width & 7
        let lastMask: UInt8 = trailing == 0 ? 0xFF : (UInt8(0xFF) << UInt8(8 - trailing))
        return bits.withUnsafeBytes { raw -> Bool in
            guard let src = raw.baseAddress?.assumingMemoryBound(to: UInt8.self) else { return true }
            let first: UInt8 = (src[0] & 0x80) != 0 ? 0xFF : 0x00
            for y in 0..<height {
                let row = src + y * rowBytes
                for b in 0..<(rowBytes - 1) where row[b] != first { return false }
                if (row[rowBytes - 1] & lastMask) != (first & lastMask) { return false }
            }
            return true
        }
    }

    private static func sampleInkColorWithGrid(foreground: PDFImageResource,
                                               maskBits: Data,
                                               maskWidth: Int,
                                               maskHeight: Int,
                                               inkBit: UInt8,
                                               pixels: ImagePixelSource) -> (InkSample, SampleGrid)? {
        let sampleSize = samplingGridSize(width: foreground.width,
                                          height: foreground.height,
                                          maxEdge: samplingMaxEdge)
        let sampleW = sampleSize.width
        let sampleH = sampleSize.height

        guard CompressionPlanner.canDecode(foreground, target: sampleSize, pixels: pixels),
              let decodedFG = pixels.decodedImage(for: foreground, target: sampleSize),
              let fgRGBA = renderRGBA(decodedFG, size: sampleSize) else {
            return nil
        }

        let pixelCount = sampleW * sampleH
        guard fgRGBA.count >= pixelCount * 4 else { return nil }

        let maskRowBytes = (maskWidth + 7) / 8
        guard maskBits.count >= maskRowBytes * maskHeight else { return nil }

        // Separable 1D cell counts: `totalCellCount(sx, sy) = xCellCount[sx] * yCellCount[sy]`.
        var xMap = [Int](repeating: 0, count: maskWidth)
        var xCellCount = [UInt32](repeating: 0, count: sampleW)
        for x in 0..<maskWidth {
            let sx = x * sampleW / maskWidth
            xMap[x] = sx
            xCellCount[sx] &+= 1
        }
        var yCellCount = [UInt32](repeating: 0, count: sampleH)
        for y in 0..<maskHeight {
            let sy = y * sampleH / maskHeight
            yCellCount[sy] &+= 1
        }

        // Fast 1-bit mask downsampling: skip 64-pixel zero chunks in 1 instruction
        // and iterate only set bits via `leadingZeroBitCount`.
        var inkCellCount = [UInt32](repeating: 0, count: pixelCount)
        maskBits.withUnsafeBytes { rawBuf in
            guard let base = rawBuf.baseAddress else { return }
            let src = base.assumingMemoryBound(to: UInt8.self)
            xMap.withUnsafeBufferPointer { xMapBuf in
                inkCellCount.withUnsafeMutableBufferPointer { inkBuf in
                    guard let xMapPtr = xMapBuf.baseAddress,
                          let inkPtr = inkBuf.baseAddress else { return }
                    let xorByte: UInt8 = inkBit == 1 ? 0x00 : 0xFF
                    let xorWord: UInt64 = inkBit == 1 ? 0 : ~0
                    let trailingBits = maskWidth & 7
                    let lastByteMask: UInt8 = trailingBits == 0 ? 0xFF : (UInt8(0xFF) << UInt8(8 - trailingBits))
                    let fullWords = max(0, (maskRowBytes - 1) >> 3)
                    let tailStart = fullWords &<< 3

                    for y in 0..<maskHeight {
                        let sy = y * sampleH / maskHeight
                        let rowBase = sy &* sampleW
                        let rowOffset = y &* maskRowBytes
                        let srcRow = src + rowOffset

                        var byteIdx = 0
                        for _ in 0..<fullWords {
                            let word = base.loadUnaligned(fromByteOffset: rowOffset &+ byteIdx,
                                                          as: UInt64.self) ^ xorWord
                            if word != 0 {
                                let end = byteIdx &+ 8
                                var b = byteIdx
                                while b < end {
                                    var bits = srcRow[b] ^ xorByte
                                    if bits != 0 {
                                        let xStart = b &<< 3
                                        while bits != 0 {
                                            let bit = bits.leadingZeroBitCount
                                            inkPtr[rowBase &+ xMapPtr[xStart &+ bit]] &+= 1
                                            bits &= ~(UInt8(0x80) >> UInt8(bit))
                                        }
                                    }
                                    b &+= 1
                                }
                            }
                            byteIdx &+= 8
                        }

                        var b = tailStart
                        while b < maskRowBytes {
                            var bits = srcRow[b] ^ xorByte
                            if b == maskRowBytes &- 1 { bits &= lastByteMask }
                            if bits != 0 {
                                let xStart = b &<< 3
                                while bits != 0 {
                                    let bit = bits.leadingZeroBitCount
                                    inkPtr[rowBase &+ xMapPtr[xStart &+ bit]] &+= 1
                                    bits &= ~(UInt8(0x80) >> UInt8(bit))
                                }
                            }
                            b &+= 1
                        }
                    }
                }
            }
        }
        let comps = foreground.pixelColorSpace.componentCount == 1 ? 1 : 3

        var inkIndices: [Int] = []
        inkIndices.reserveCapacity(pixelCount / 8)
        var histR = [Int](repeating: 0, count: 256)
        var histG = [Int](repeating: 0, count: 256)
        var histB = [Int](repeating: 0, count: 256)
        var fullInkPixels: UInt64 = 0
        var totalHistWeight = 0

        fgRGBA.withUnsafeBufferPointer { rgbBuf in
            inkCellCount.withUnsafeBufferPointer { inkBuf in
                guard let rgba = rgbBuf.baseAddress,
                      let ink = inkBuf.baseAddress else { return }
                for i in 0..<pixelCount {
                    let ic = ink[i]
                    if ic > 0 {
                        fullInkPixels &+= UInt64(ic)
                        inkIndices.append(i)
                        let weight = Int(ic)
                        totalHistWeight &+= weight
                        let o = i &* 4
                        histR[Int(rgba[o])] &+= weight
                        histG[Int(rgba[o &+ 1])] &+= weight
                        histB[Int(rgba[o &+ 2])] &+= weight
                    }
                }
            }
        }

        let grid = SampleGrid(width: sampleW, height: sampleH,
                              fgRGBA: fgRGBA, inkCellCount: inkCellCount,
                              xCellCount: xCellCount, yCellCount: yCellCount)

        let inkCount = inkIndices.count
        let inkFraction = Double(fullInkPixels) / Double(max(maskWidth * maskHeight, 1))
        // Empty-/full-mask guard: zero detected ink used to yield a
        // `[0,0,0]` sample with zero spread that passed `isMonochrome`, and
        // layer-space QA then compared the page against itself (SSIM 1.0).
        // Without ink there is no colour to measure; a fully-inked mask means
        // the mask decode is not trustworthy. Both fail closed (KEEP).
        guard inkCount > 0,
              fullInkPixels > 0,
              fullInkPixels < UInt64(maskWidth) * UInt64(maskHeight) else {
            return nil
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
        let medLab = fastSRGBToLab(medR, medG, medB)

        // Pass 2: fast LUT-based CIE ΔE76 & ΔC_ab accumulated into 0.1-unit
        // fixed-point histograms (2048 bins -> O(N) percentiles, zero sort).
        let histBins = 2048
        var histDE = [Int](repeating: 0, count: histBins)
        var histDC = [Int](repeating: 0, count: histBins)
        fgRGBA.withUnsafeBufferPointer { rgbBuf in
            inkIndices.withUnsafeBufferPointer { idxBuf in
                histDE.withUnsafeMutableBufferPointer { deBuf in
                    histDC.withUnsafeMutableBufferPointer { dcBuf in
                        guard let rgba = rgbBuf.baseAddress,
                              let indices = idxBuf.baseAddress,
                              let dePtr = deBuf.baseAddress,
                              let dcPtr = dcBuf.baseAddress else { return }
                        for k in 0..<inkCount {
                            let o = indices[k] &* 4
                            let lab = fastSRGBToLab(rgba[o], rgba[o &+ 1], rgba[o &+ 2])
                            let dL = lab.L - medLab.L
                            let da = lab.a - medLab.a
                            let db = lab.b - medLab.b
                            let dc2 = da * da + db * db
                            let de = (dL * dL + dc2).squareRoot()
                            let dc = dc2.squareRoot()
                            let deBin = min(histBins &- 1, Int(de * 10.0 + 0.5))
                            let dcBin = min(histBins &- 1, Int(dc * 10.0 + 0.5))
                            dePtr[deBin] &+= 1
                            dcPtr[dcBin] &+= 1
                        }
                    }
                }
            }
        }

        func histogramPercentile(_ hist: [Int], count: Int, _ p: Double) -> Double {
            let target = min(count - 1, max(0, Int((Double(count - 1) * p).rounded())))
            var acc = 0
            for bin in 0..<hist.count {
                acc += hist[bin]
                if acc > target { return Double(bin) * 0.1 }
            }
            return Double(hist.count - 1) * 0.1
        }

        let sample = InkSample(
            components: comps,
            red: medR, green: medG, blue: medB,
            inkFraction: inkFraction,
            deltaEMedian: histogramPercentile(histDE, count: inkCount, 0.50),
            deltaEP95: histogramPercentile(histDE, count: inkCount, 0.95),
            deltaEP99: histogramPercentile(histDE, count: inkCount, 0.99),
            chromaSpreadP95: histogramPercentile(histDC, count: inkCount, 0.95),
            chromaSpreadP99: histogramPercentile(histDC, count: inkCount, 0.99),
            chromaSpreadP998: histogramPercentile(histDC, count: inkCount, 0.998))
        return (sample, grid)
    }

    // MARK: Fast sRGB → CIE L*a*b* (D65, LUT-accelerated)

    private static let srgbLinearLUT: [Float] = (0..<256).map { i in
        let c = Double(i) / 255.0
        return Float(c > 0.04045 ? pow((c + 0.055) / 1.055, 2.4) : c / 12.92)
    }

    /// 4097-entry Float LUT for CIE Lab `f(t)` over `t ∈ [0, 1.024]` with linear
    /// interpolation (max Lab error < 0.005, replaces 3 `cbrt()` calls per pixel).
    private static let labFScale: Float = 4000.0
    private static let labFLUT: [Float] = (0...4096).map { i in
        let t = Double(i) / 4000.0
        return Float(t > 0.008856 ? cbrt(t) : 7.787 * t + 16.0 / 116.0)
    }

    @inline(__always)
    private static func fastLabF(_ t: Float) -> Float {
        let scaled = max(0.0, min(4095.0, t * labFScale))
        let idx = Int(scaled)
        let frac = scaled - Float(idx)
        let a = labFLUT[idx]
        return a + (labFLUT[idx &+ 1] - a) * frac
    }

    @inline(__always)
    private static func fastSRGBToLab(_ r: UInt8, _ g: UInt8, _ b: UInt8) -> (L: Float, a: Float, b: Float) {
        let rl = srgbLinearLUT[Int(r)]
        let gl = srgbLinearLUT[Int(g)]
        let bl = srgbLinearLUT[Int(b)]
        let x = (0.4124 * rl + 0.3576 * gl + 0.1805 * bl) * (1.0 / 0.95047)
        let y = (0.2126 * rl + 0.7152 * gl + 0.0722 * bl)
        let z = (0.0193 * rl + 0.1192 * gl + 0.9505 * bl) * (1.0 / 1.08883)
        let fx = fastLabF(x), fy = fastLabF(y), fz = fastLabF(z)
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
        guard data.count == expectedBytes,
              !isUniformOneBitMask(data, width: expectedWidth, height: expectedHeight) else {
            return nil
        }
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
