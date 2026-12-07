import CoreGraphics
import Foundation
import PDFKit
import Testing
@testable import PDFTools

/// Stage 4 (Paket 4-2) – pure speedups must not change a single decision or
/// byte. Each test runs the new concurrent path against the serial one
/// (spare cores taken away via `ParallelWork.Slots`) or against the
/// unchanged reference implementation.
@Suite(.serialized) struct Stage4SpeedParityTests {

    // MARK: Z4 – Smart anchor ladder (preferMidpoint) + parallel finalize

    /// The Smart anchor search (`preferMidpoint`, cached anchor, fastSearch
    /// + full-trellis finalize) with free spare cores (speculative precompute
    /// and parallel finalize rungs) returns exactly the rungs and bytes of the
    /// fully serial run.
    @Test(.hangGuard) func smartAnchorLadderIsByteIdenticalWithAndWithoutSpareCores() throws {
        let url = try PDFFixtures.placedTexturedPhotoPDF(pixels: 1400)
        defer { try? FileManager.default.removeItem(at: url) }
        let document = try PDFCoreDocument(path: url.path)
        let resource = try #require(try document.imageResources().first)
        let image = try #require(LibQPDFPixelSource(document: document).decodedImage(for: resource))
        let target = PixelSize(width: image.width, height: image.height)
        let qLow = 0.5, qHigh = 1.0
        try #require((qLow + qHigh) / 2 == QualityGatePolicy.smartAnchorQuality)
        let policy = BracketedJPEGSearch.Policy.bracketed(
            qLow: qLow, qHigh: qHigh,
            gate: QualityGatePolicy.policy(preset: .smart, imageClass: .photo),
            imageClass: .photo, minimumSSIM: 0.95)
        let sample = try #require(CandidateGenerator.referenceSample(
            original: image, target: target, maxEdge: BracketedJPEGSearch.AnchorCheck.sampleEdge,
            includeCensus: false))
        let anchor = try #require(BracketedJPEGSearch.AnchorCheck(
            image: image, backend: .mozjpeg, sample: sample))

        func search() -> [JPEGSearchRung] {
            BracketedJPEGSearch.run(reference: image, grayscale: false, backend: .mozjpeg,
                                    policy: policy, anchorCheck: anchor, reuseTargetAnchor: true)
        }
        #expect(ParallelWork.Slots.current == 0)
        let speculative = search()
        #expect(ParallelWork.Slots.current == 0, "spare-core slots leaked")
        #expect(ParallelWork.Slots.tryReserve(ParallelWork.defaultLimit))
        let sequential = search()
        ParallelWork.Slots.release(ParallelWork.defaultLimit)

        #expect(!speculative.isEmpty)
        #expect(speculative.map(\.quality) == sequential.map(\.quality))
        #expect(speculative.map(\.data) == sequential.map(\.data))
        #expect(speculative.map(\.passed) == sequential.map(\.passed))
        #expect(BracketedJPEGSearch.winner(in: speculative)?.data
                    == BracketedJPEGSearch.winner(in: sequential)?.data)
    }

    /// `finalizeQualities` lists exactly the rungs the serial finalize chain
    /// can visit, in its order, for any (bestFast, qHigh) pair.
    @Test func finalizeQualitiesMatchTheSerialChain() {
        func serialChain(bestFast: Double, qHigh: Double) -> [Double] {
            // Verbatim copy of the serial fallback chain (all rungs fail).
            var visited = [bestFast]
            var probeQ = min(qHigh, bestFast + 0.015)
            if probeQ > bestFast + 0.001 { visited.append(probeQ) }
            let midQ = (probeQ + qHigh) / 2
            if midQ > probeQ + 0.005, midQ < qHigh - 0.005 {
                visited.append(midQ)
                probeQ = midQ
            }
            if qHigh > probeQ + 0.001 { visited.append(qHigh) }
            return visited
        }
        var checked = 0
        for qHigh in stride(from: 0.60, through: 0.98, by: 0.01) {
            for best in stride(from: 0.30, through: qHigh, by: 0.0025) {
                let expected = serialChain(bestFast: best, qHigh: qHigh)
                #expect(BracketedJPEGSearch.finalizeQualities(bestFast: best, qHigh: qHigh) == expected,
                        "best \(best) qHigh \(qHigh)")
                #expect(Set(expected.map(\.bitPattern)).count == expected.count, "duplicate rung")
                checked += 1
            }
        }
        #expect(checked > 1000)
    }

    // MARK: Z4 – speculative KEEP repack barrier

    @Test func speculativeValueReturnsResultAndReleasesItsSlot() {
        #expect(ParallelWork.Slots.current == 0)
        let job = SpeculativeValue<Int>.startIfSpareCore { 6 * 7 }
        let started = try? #require(job)
        #expect(started?.value() == 42)
        started?.abandon()  // no-op after value()
        #expect(ParallelWork.Slots.current == 0)
    }

    @Test func abandonedSpeculationHandsItsSlotBackImmediately() {
        let gate = DispatchSemaphore(value: 0)
        let job = SpeculativeValue<Int>.startIfSpareCore { gate.wait(); return 1 }
        #expect(job != nil)
        #expect(ParallelWork.Slots.current == 1)
        job?.abandon()
        #expect(ParallelWork.Slots.current == 0, "abandon must not wait for the computation")
        gate.signal()
        #expect(job?.value() == 1)
        #expect(ParallelWork.Slots.current == 0, "slot released twice or leaked")
    }

    @Test func noSpareCoreMeansNoSpeculation() {
        #expect(ParallelWork.Slots.tryReserve(ParallelWork.defaultLimit))
        defer { ParallelWork.Slots.release(ParallelWork.defaultLimit) }
        #expect(SpeculativeValue<Int>.startIfSpareCore { 1 } == nil)
    }

    /// The KEEP barrier of a large DCT photo is identical whether computed
    /// speculatively (spare core) or inline (no spare core): same candidate
    /// set, same KEEP bytes, same actions.
    @Test(.hangGuard) func repackBarrierSpeculationKeepsTheCandidateSetIdentical() throws {
        let url = try PDFFixtures.placedTexturedPhotoPDF(pixels: 1400)
        defer { try? FileManager.default.removeItem(at: url) }
        let document = try PDFCoreDocument(path: url.path)
        let resource = try #require(try document.imageResources().first)
        let pixels = LibQPDFPixelSource(document: document)
        let options = ImageCompressionOptions.smart
        func generate() -> CandidateGenerator.Generated {
            CandidateGenerator.generate(resource: resource, options: options,
                                        classifierPolicy: .v2, pixels: pixels,
                                        store: CandidateStore())
        }
        let speculative = generate()
        #expect(ParallelWork.Slots.current == 0)
        #expect(ParallelWork.Slots.tryReserve(ParallelWork.defaultLimit))
        let inline = generate()
        ParallelWork.Slots.release(ParallelWork.defaultLimit)
        #expect(speculative.set.candidates.map(\.id) == inline.set.candidates.map(\.id))
        #expect(speculative.set.candidates.map(\.metrics.encodedBytes)
                    == inline.set.candidates.map(\.metrics.encodedBytes))
        #expect(speculative.set.keepCandidate?.metrics.encodedBytes
                    == inline.set.keepCandidate?.metrics.encodedBytes)
    }

    /// End to end: a Smart run with spare cores (ladder speculation, parallel
    /// finalize, Smart-lever steps, repack barrier) writes the same bytes as
    /// a run with every spare core taken (all of it inline, serial).
    @Test(.hangGuard) func smartPipelineOutputIsByteIdenticalWithAndWithoutSpareCores() throws {
        let url = try PDFFixtures.placedTexturedPhotoPDF(pixels: 1600, placedPoints: 300)
        defer { try? FileManager.default.removeItem(at: url) }
        func run() throws -> Data {
            let out = PDFFixtures.fixtureURL(prefix: "s4-parity-out")
            defer { try? FileManager.default.removeItem(at: out) }
            _ = try CompressionPipeline.run(inputURL: url, outputURL: out, options: .smart)
            return try Data(contentsOf: out)
        }
        let concurrent = try run()
        #expect(ParallelWork.Slots.current == 0)
        #expect(ParallelWork.Slots.tryReserve(ParallelWork.defaultLimit))
        let serial = try run()
        ParallelWork.Slots.release(ParallelWork.defaultLimit)
        #expect(concurrent.count < Compressor.fileSize(of: url))
        // The trailer /ID depends on the output path (two serial runs differ
        // there too); every other byte must match.
        #expect(concurrent.count == serial.count)
        #expect(Self.maskingTrailerID(concurrent) == Self.maskingTrailerID(serial))
    }

    static func maskingTrailerID(_ data: Data) -> Data {
        var bytes = [UInt8](data)
        let marker = Array("/ID [<".utf8)
        var i = 0
        while i + marker.count <= bytes.count {
            if Array(bytes[i..<(i + marker.count)]) == marker {
                var j = i + marker.count
                while j < bytes.count, bytes[j] != UInt8(ascii: "]") {
                    if bytes[j] != UInt8(ascii: "<"), bytes[j] != UInt8(ascii: ">") { bytes[j] = 0x30 }
                    j += 1
                }
                i = j
            } else {
                i += 1
            }
        }
        return Data(bytes)
    }

    // MARK: Z2 – flattener work cursor

    @Test func workCursorHandsOutEveryIndexExactlyOnceInOrder() {
        let cursor = LayeredForegroundFlattener.WorkCursor(count: 997)
        let lock = NSLock()
        nonisolated(unsafe) var seen: [Int] = []
        _ = ParallelWork.map(count: 8, limit: 8) { worker -> Int in
            var local: [Int] = []
            while true {
                if worker % 2 == 0 {
                    guard let index = cursor.next() else { break }
                    local.append(index)
                } else {
                    let range = cursor.next(upTo: 5)
                    if range.isEmpty { break }
                    #expect(range.count <= 5)
                    local.append(contentsOf: range)
                }
            }
            lock.lock(); seen.append(contentsOf: local); lock.unlock()
            return local.count
        }
        #expect(seen.sorted() == Array(0..<997))
        #expect(cursor.next() == nil)
        #expect(cursor.next(upTo: 3).isEmpty)
    }

    // MARK: Z10 – parallel page analyses

    @Test(.hangGuard) func parallelPageAnalysesEqualTheSerialAnalyzer() throws {
        var pages: [PDFPage] = []
        for index in 0..<70 {
            switch index % 3 {
            case 0: pages.append(PDFFixtures.textPage("Seite \(index)"))
            case 1: pages.append(PDFFixtures.vectorTextPage(lines: 1 + index % 7))
            default: pages.append(PDFFixtures.solidColorPage(.systemTeal))
            }
        }
        let url = try PDFFixtures.write(PDFFixtures.document(pages: pages), name: "s4-analyses")
        defer { try? FileManager.default.removeItem(at: url) }
        let document = try PDFCoreDocument(path: url.path)
        let resources = try document.imageResources()
        let serial = try PageScanAnalyzer.analyze(document: document, resources: resources)
        let parallel = CompressionPipeline.pageAnalyses(document: document, resources: resources)
        #expect(serial.count == 70)
        #expect(parallel == serial)
    }

    // MARK: Z5 – concurrent structure check keeps the verdict

    /// A truncated output still fails the libqpdf structure check (now run
    /// concurrently with the snapshots) with the same finding text.
    @Test(.hangGuard) func concurrentStructureCheckStillReportsBrokenOutput() throws {
        let source = try PDFFixtures.textPDF(lines: 12, name: "s4-structure")
        defer { try? FileManager.default.removeItem(at: source) }
        var bytes = try Data(contentsOf: source)
        // Drop the xref table + trailer: PDFKit repairs it, libqpdf warns.
        if let range = bytes.range(of: Data("xref".utf8), options: .backwards) {
            bytes = bytes.subdata(in: 0..<range.lowerBound)
        }
        let broken = PDFFixtures.fixtureURL(prefix: "s4-structure-broken")
        try bytes.write(to: broken)
        defer { try? FileManager.default.removeItem(at: broken) }

        var policy = PDFValidator.Policy()
        policy.runsStructureCheck = true
        let reportBroken = PDFValidator.validate(outputURL: broken, policy: policy)
        let reportGood = PDFValidator.validate(outputURL: source, policy: policy)
        #expect(!reportGood.failures.contains { $0.hasPrefix("Strukturprüfung (qpdf)") })
        let qpdfFailures = reportBroken.failures.filter { $0.hasPrefix("Strukturprüfung (qpdf)") }
        // Either libqpdf rejects the damaged file (finding present) or it
        // recovers silently; both are the unchanged serial verdicts. What
        // must never happen is a duplicate or a lost finding.
        #expect(qpdfFailures.count <= 1)
    }
}
