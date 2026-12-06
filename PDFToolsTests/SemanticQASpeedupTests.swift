import Testing
import Foundation
import CoreGraphics
import PDFKit
@testable import PDFTools

/// s2-speed-q (2026-12-06): Die Validierung wurde schneller, nicht milder.
///
///  1. Vorab gerenderte Referenzseiten (`RenderReferenceCache`) liefern
///     EXAKT dieselben Messwerte wie das Rendern während der Prüfung – auch
///     auf großen Seiten (zweites, geeichtes Raster).
///  2. Eine unpassende oder kaputte Cache-Datei wird ignoriert (live
///     gerendert), nie als Referenz benutzt.
///  3. Mit Cache fängt die volle Validierung weiter: Farbverlust, leere
///     Seite, fehlende Seite, verfälschten Text, geänderte Formularwerte,
///     verlorene Links und verlorene Anhänge.
@Suite(.serialized) struct SemanticQASpeedupTests {

    private static func cacheDirectory() throws -> URL {
        let dir = FileManager.default.temporaryDirectory
            .appendingPathComponent("refrender-test-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        return dir
    }

    private static func validate(output: URL, reference: URL, pages: [Int], pageCount: Int,
                                 cache: URL?) -> PDFValidator.Report {
        var policy = PDFValidator.Policy.compression
        policy.expectedPageCount = pageCount
        policy.renderSamplePages = pages
        return PDFValidator.validate(outputURL: output, referenceURL: reference,
                                     referenceRenderCache: cache.map { url in { @Sendable in url } },
                                     policy: policy)
    }

    // MARK: - 1. Bitgleiche Messung

    @Test func cachedReferenceMeasuresExactlyLikeLiveRendering() throws {
        let page = try ColorInkSurvivesCompressionE2ETests.signedLetterImage()
        let reference = try RenderSampleValidationTests.pdf(from: page)
        let gray = try RenderSampleValidationTests.pdf(from: RenderSampleValidationTests.grayscale(page))
        let cache = try Self.cacheDirectory()
        defer { for u in [reference, gray, cache] { try? FileManager.default.removeItem(at: u) } }

        let stored = try #require(PDFValidator.prerenderReference(
            referenceURL: reference, pages: [0, -1], into: cache))
        #expect(stored == [0], "Einseitig: erste = letzte Seite, einmal abgelegt")

        for output in [reference, gray] {
            let live = try #require(PDFValidator.measureRenderSample(
                referenceURL: reference, outputURL: output, pages: [0]))
            let cached = try #require(PDFValidator.measureRenderSample(
                referenceURL: reference, outputURL: output, pages: [0], referenceCache: cache))
            #expect(live == cached, "Cache verändert die Messung: \(live) vs \(cached)")
        }
    }

    @Test func cachedReferenceOnLargePageKeepsBothRasters() throws {
        // Große Seite (> renderSampleCalibratedEdge): Struktur auf beiden
        // Rastern, Farbe auf dem geeichten – beides muss gleich bleiben.
        let page = try ColorInkSurvivesCompressionE2ETests.signedLetterImage()
        let size = CGSize(width: 1684, height: 2384)   // A1
        let reference = try RenderSampleValidationTests.pdf(from: page, pageSize: size)
        let gray = try RenderSampleValidationTests.pdf(
            from: RenderSampleValidationTests.grayscale(page), pageSize: size)
        let cache = try Self.cacheDirectory()
        defer { for u in [reference, gray, cache] { try? FileManager.default.removeItem(at: u) } }

        _ = try #require(PDFValidator.prerenderReference(referenceURL: reference, pages: [0],
                                                         into: cache))
        let live = try #require(PDFValidator.measureRenderSample(
            referenceURL: reference, outputURL: gray, pages: [0]))
        let cached = try #require(PDFValidator.measureRenderSample(
            referenceURL: reference, outputURL: gray, pages: [0], referenceCache: cache))
        #expect(live == cached)
        #expect((cached.first?.chromaRetention ?? 1) < PDFValidator.renderSampleMinimumChromaRetention)
    }

    @Test func parallelMultiPageSampleKeepsOrderAndValues() throws {
        let url = try PDFFixtures.vectorTextPDF(lines: 30)
        let doc = try #require(PDFDocument(url: url))
        // Vier Seiten aus derselben Seite, damit mehrere Worker laufen.
        for i in 1..<4 { doc.insert(try #require(doc.page(at: 0)?.copy() as? PDFPage), at: i) }
        let multi = try PDFFixtures.write(doc, name: "qa-speed-multi")
        defer { try? FileManager.default.removeItem(at: multi) }
        let measured = try #require(PDFValidator.measureRenderSample(
            referenceURL: multi, outputURL: multi, pages: [0, 1, 2, 3, 7]))
        #expect(measured.map(\.page) == [0, 1, 2, 3], "Reihenfolge/Filter wie die serielle Schleife")
        #expect(measured.allSatisfy { $0.comparable && ($0.structureSSIM ?? 0) > 0.999 })
    }

    // MARK: - 2. Unpassender Cache

    @Test func mismatchedOrCorruptCacheIsIgnored() throws {
        let page = try ColorInkSurvivesCompressionE2ETests.signedLetterImage()
        let reference = try RenderSampleValidationTests.pdf(from: page)
        let gray = try RenderSampleValidationTests.pdf(from: RenderSampleValidationTests.grayscale(page))
        let cache = try Self.cacheDirectory()
        defer { for u in [reference, gray, cache] { try? FileManager.default.removeItem(at: u) } }
        let live = try #require(PDFValidator.measureRenderSample(
            referenceURL: reference, outputURL: gray, pages: [0]))

        // a) Falsche Geometrie: ein weißes 100×100-Raster unter Seite 0.
        let ctx = try #require(CGContext(data: nil, width: 100, height: 100, bitsPerComponent: 8,
                                         bytesPerRow: 0, space: CGColorSpaceCreateDeviceRGB(),
                                         bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue))
        ctx.setFillColor(.white); ctx.fill(CGRect(x: 0, y: 0, width: 100, height: 100))
        #expect(PDFValidator.RenderReferenceCache.store(try #require(ctx.makeImage()),
                                                        directory: cache, page: 0))
        let wrongSize = try #require(PDFValidator.measureRenderSample(
            referenceURL: reference, outputURL: gray, pages: [0], referenceCache: cache))
        #expect(wrongSize == live)

        // b) Abgeschnittene Datei mit gültigem Kopf.
        _ = try #require(PDFValidator.prerenderReference(referenceURL: reference, pages: [0], into: cache))
        let file = PDFValidator.RenderReferenceCache.fileURL(directory: cache, page: 0)
        let full = try Data(contentsOf: file)
        try full.prefix(full.count / 2).write(to: file)
        let truncated = try #require(PDFValidator.measureRenderSample(
            referenceURL: reference, outputURL: gray, pages: [0], referenceCache: cache))
        #expect(truncated == live)

        // c) Fehlender Ordner.
        let missing = cache.appendingPathComponent("gibt-es-nicht", isDirectory: true)
        #expect(try #require(PDFValidator.measureRenderSample(
            referenceURL: reference, outputURL: gray, pages: [0], referenceCache: missing)) == live)
    }

    // MARK: - 3. Volle Validierung mit Cache fängt weiter alles

    @Test func validationWithCacheStillRejectsColorLossAndBlankPage() throws {
        let page = try ColorInkSurvivesCompressionE2ETests.signedLetterImage()
        let reference = try RenderSampleValidationTests.pdf(from: page)
        let gray = try RenderSampleValidationTests.pdf(from: RenderSampleValidationTests.grayscale(page))
        let blank = try RenderSampleValidationTests.pdf(from: RenderSampleValidationTests.blank(like: page))
        let cache = try Self.cacheDirectory()
        defer { for u in [reference, gray, blank, cache] { try? FileManager.default.removeItem(at: u) } }
        _ = try #require(PDFValidator.prerenderReference(referenceURL: reference, pages: [0, -1], into: cache))

        let grayReport = Self.validate(output: gray, reference: reference, pages: [0],
                                       pageCount: 1, cache: cache)
        #expect(grayReport.findings.contains { $0.kind == .color && $0.pages == [1] },
                "Farbverlust mit Cache übersehen: \(grayReport.failures)")
        let blankReport = Self.validate(output: blank, reference: reference, pages: [0],
                                        pageCount: 1, cache: cache)
        #expect(blankReport.findings.contains { $0.kind == .render && $0.pages == [1] },
                "Leere Seite mit Cache übersehen: \(blankReport.failures)")
        let same = Self.validate(output: reference, reference: reference, pages: [0],
                                 pageCount: 1, cache: cache)
        #expect(same.isValid, "Identische Ausgabe muss bestehen: \(same.failures)")
    }

    @Test func validationWithCacheStillRejectsDroppedPageAndCorruptText() throws {
        let reference = try PDFFixtures.vectorTextPDF(lines: 12)
        let doc = try #require(PDFDocument(url: reference))
        doc.insert(try #require(doc.page(at: 0)?.copy() as? PDFPage), at: 1)
        let twoPages = try PDFFixtures.write(doc, name: "qa-speed-two")
        let onePage = try PDFFixtures.write(try #require(PDFDocument(url: twoPages)).withPageRemoved(1),
                                            name: "qa-speed-one")
        let otherText = try PDFFixtures.vectorTextPDF(lines: 11)
        let cache = try Self.cacheDirectory()
        defer { for u in [reference, twoPages, onePage, otherText, cache] { try? FileManager.default.removeItem(at: u) } }
        _ = try #require(PDFValidator.prerenderReference(referenceURL: twoPages, pages: [0, -1], into: cache))

        let dropped = Self.validate(output: onePage, reference: twoPages, pages: [0, 1],
                                    pageCount: 2, cache: cache)
        #expect(!dropped.isValid, "Fehlende Seite mit Cache übersehen")

        let textCache = try Self.cacheDirectory()
        defer { try? FileManager.default.removeItem(at: textCache) }
        _ = try #require(PDFValidator.prerenderReference(referenceURL: reference, pages: [0, -1], into: textCache))
        let text = Self.validate(output: otherText, reference: reference, pages: [0],
                                 pageCount: 1, cache: textCache)
        #expect(text.findings.contains { $0.kind == .text },
                "Verfälschter Text mit Cache übersehen: \(text.failures)")
    }

    @Test func validationWithCacheStillRejectsFormLinkAndAttachmentLoss() throws {
        // Formularwert geändert.
        let form = try PDFFixtures.formHierarchyPDF()
        let formDoc = try #require(PDFDocument(url: form))
        let widget = try #require(formDoc.page(at: 0)?.annotations.first {
            $0.fieldName == "adresse.strasse" || $0.fieldName == "strasse" })
        widget.widgetStringValue = "Etwas anderes"
        let formChanged = try PDFFixtures.write(formDoc, name: "qa-speed-form")

        // Links entfernt.
        let links = try PDFFixtures.multiAnnotationPDF()
        let linkDoc = try #require(PDFDocument(url: links))
        let linkPage = try #require(linkDoc.page(at: 0))
        for annotation in linkPage.annotations where PDFSemanticSnapshot.subtype(annotation) == "Link" {
            linkPage.removeAnnotation(annotation)
        }
        let linksLost = try PDFFixtures.write(linkDoc, name: "qa-speed-links")

        // Anhang entfernt: dieselbe Seite ohne /EmbeddedFiles.
        let attachment = try PDFFixtures.attachmentPDF()
        var b = RawPDFBuilder()
        let pages = b.reserveNumber()
        let page = b.addObject("<</Type/Page/Parent \(pages) 0 R/MediaBox[0 0 612 792]/Resources<<>>>>")
        b.fill(pages, "<</Type/Pages/Kids[\(page) 0 R]/Count 1>>")
        let root = b.addObject("<</Type/Catalog/Pages \(pages) 0 R>>")
        let attachmentLost = PDFFixtures.fixtureURL(prefix: "qa-speed-attach")
        try b.build(rootObject: root).write(to: attachmentLost)

        let cache = try Self.cacheDirectory()
        defer {
            for u in [form, formChanged, links, linksLost, attachment, attachmentLost, cache] {
                try? FileManager.default.removeItem(at: u)
            }
        }
        for (reference, output, label) in [(form, formChanged, "Formular"),
                                           (links, linksLost, "Links"),
                                           (attachment, attachmentLost, "Anhang")] {
            try? FileManager.default.removeItem(at: cache)
            try FileManager.default.createDirectory(at: cache, withIntermediateDirectories: true)
            _ = PDFValidator.prerenderReference(referenceURL: reference, pages: [0, -1], into: cache)
            let report = Self.validate(output: output, reference: reference, pages: [0],
                                       pageCount: 1, cache: cache)
            #expect(!report.isValid, "\(label): Verlust mit Cache übersehen")
        }
    }

    // MARK: - Hilfsprozess-Weg (wie in der App)

    @Test(.hangGuard) func compressorStillPassesRealCompressionWithEarlyRender() throws {
        let input = try ColorInkSurvivesCompressionE2ETests.signedLetterPDF()
        defer { try? FileManager.default.removeItem(at: input) }
        let result = try Compressor().compress(inputURL: input, mode: .smart)
        defer { if result.outputURL != input { try? FileManager.default.removeItem(at: result.outputURL) } }
        #expect(result.qaReplanCount == 0)
    }
}

private extension PDFDocument {
    func withPageRemoved(_ index: Int) -> PDFDocument {
        removePage(at: index)
        return self
    }
}
