import Testing
import Foundation
import PDFKit
@testable import PDFTools

/// Content-Stream-Minify (verlustfrei, Whitelist): Whitespace-Minimum,
/// wertexakte Zahlen-Normalisierung, leere `q Q`-Paare. Kommentare,
/// Strings und Inline-Images bleiben byteidentisch; Fehlformen und
/// Streams ohne Vorteil bleiben stehen.
@Suite struct ContentMinifyTests {

    static func tempURL(_ label: String) -> URL {
        FileManager.default.temporaryDirectory
            .appendingPathComponent("minify-\(label)-\(UUID().uuidString).pdf")
    }

    /// Seite mit aufgeblähtem Content: Trailing-Nullen, Mehrfach-Spaces,
    /// Leerzeilen, leeres `q Q`, Kommentar, Inline-Image, echter Text.
    static func bloatedPagePDF() throws -> URL {
        var b = RawPDFBuilder()
        let pages = b.reserveNumber()
        let font = b.addObject("<</Type/Font/Subtype/Type1/BaseFont/Helvetica>>")
        let tiny = b.addStream(
            dictionary: "/Type/XObject/Subtype/Image/Width 2/Height 2"
                + "/ColorSpace/DeviceGray/BitsPerComponent 8/Filter/FlateDecode",
            data: ImageProcessor.flate(Data([0, 128, 192, 255]))!)
        let resources = b.addObject(
            "<</Font<</F1 \(font) 0 R>>/XObject<</Im0 \(tiny) 0 R>>>>")
        var content = Data()
        let prefix = [
            "% Kommentar mit  Sonderzeichen (bleibt)\n",
            "q\n",
            "  612.000000   0  0  792.000000  0  0  cm\n",
            "  /Im0  Do\n",
            "Q\n",
            "q   Q\n"
        ].joined()
        content.append(Data(prefix.utf8))
        // Volumen: Viele aufgeblähte Textzeilen, damit die Stream-Ersparnis
        // den fixen Writer-Overhead (xref/trailer) dominiert wie in echten
        // Dokumenten – bei 1-KB-Fixtures misst man sonst den Writer.
        for line in 1...80 {
            let y = String(format: "%.2f", 720.0 - Double(line) * 8.0)
            content.append(Data(
                "BT  /F1  12.000  Tf  072.50  \(y)  Td  (Zeile \(line) Hallo Welt)  Tj  ET\n".utf8))
        }
        content.append(Data("BI\n/W 1 /H 1 /CS /G /BPC 1\nID ".utf8))
        content.append(Data([0x80]))
        content.append(Data(" EI\n".utf8))
        let stream = b.addStream(dictionary: "", data: content)
        let page = b.addObject("<</Type/Page/Parent \(pages) 0 R"
            + "/MediaBox[0 0 612 792]/Resources \(resources) 0 R"
            + "/Contents \(stream) 0 R>>")
        b.fill(pages, "<</Type/Pages/Kids[\(page) 0 R]/Count 1>>")
        let root = b.addObject("<</Type/Catalog/Pages \(pages) 0 R>>")
        let url = Self.tempURL("fixture")
        try b.build(rootObject: root).write(to: url)
        return url
    }

    @Test(.hangGuard) func aufgeblaehterContentWirdKleiner() throws {
        let url = try Self.bloatedPagePDF()
        defer { try? FileManager.default.removeItem(at: url) }
        let beforeBytes = Int(Compressor.fileSize(of: url))

        let doc = try PDFCoreDocument(path: url.path)
        let stats = try doc.minifyContentStreams()
        #expect(stats.streams >= 1, "Mindestens der Seiten-Content muss laufen")
        #expect(stats.savedBytes > 0, "Aufgeblähter Content muss schrumpfen")

        let out = Self.tempURL("minified")
        defer { try? FileManager.default.removeItem(at: out) }
        try doc.save(to: out)
        try PDFCoreDocument(path: out.path).check()
        #expect(Int(Compressor.fileSize(of: out)) < beforeBytes,
                "Minifizierte Datei muss kleiner sein")

        // Text bleibt extrahierbar und identisch …
        let beforeText = PDFDocument(url: url)?.string ?? ""
        let afterText = PDFDocument(url: out)?.string ?? ""
        #expect(beforeText.contains("Hallo Welt"))
        #expect(afterText == beforeText, "Kein Textzeichen darf sich ändern")

        // … und das Rendering ist pixelgleich.
        let render = try RenderDifferential.compare(sourceURL: url,
                                                    outputURL: out)
        #expect(render.allSatisfy { $0.changedAreaRatio == 0 },
                "Minify darf kein Pixel ändern")
    }

    /// The single-write path may pack /ObjStm and /XRef with libdeflate, but
    /// catalog, page, outline and text facts must survive. Full structure-tree
    /// equality is additionally checked on tagged corpus documents via QDF.
    @Test(.hangGuard) func writerPackingErhaeltDieDokumentSemantik() throws {
        let url = try PDFFixtures.nestedOutlinePDF()
        defer { try? FileManager.default.removeItem(at: url) }
        let before = try PDFSemanticSnapshot.capture(url)

        let doc = try PDFCoreDocument(path: url.path)
        let out = Self.tempURL("writer-packing")
        defer { try? FileManager.default.removeItem(at: out) }
        try doc.save(to: out, options: PDFCoreSaveOptions(
            objectStreamsGenerate: true,
            recompressFlate: true,
            compressionLevel: 9,
            linearize: false))

        let after = try PDFSemanticSnapshot.capture(out)
        #expect(after.document.pageCount == before.document.pageCount)
        #expect(after.navigation.outline == before.navigation.outline,
                "Der Writer darf keine Outline-Einträge verlieren")
        #expect(after.pages.map(\.textFingerprint) == before.pages.map(\.textFingerprint),
                "Text und Seitenreihenfolge müssen byte-semantisch gleich bleiben")
        #expect(PDFSemanticSnapshot.differences(before, after).isEmpty,
                "Der gepackte Writer darf keine Semantik ändern")
    }

    @Test(.hangGuard) func zweiterLaufIstFixpunkt() throws {
        // Minify(Minify(x)) == Minify(x) – kein iteratives Schrumpfen.
        let url = try Self.bloatedPagePDF()
        defer { try? FileManager.default.removeItem(at: url) }
        let doc = try PDFCoreDocument(path: url.path)
        let first = try doc.minifyContentStreams()
        #expect(first.streams >= 1)
        let second = try doc.minifyContentStreams()
        #expect(second.streams == 0 && second.savedBytes == 0,
                "Zweitlauf muss Fixpunkt sein: \(second)")
    }

    @Test(.hangGuard) func kommentarUndInlineImageBleibenVerbatim() throws {
        let url = try Self.bloatedPagePDF()
        defer { try? FileManager.default.removeItem(at: url) }
        let doc = try PDFCoreDocument(path: url.path)
        _ = try doc.minifyContentStreams()
        let out = Self.tempURL("verbatim")
        defer { try? FileManager.default.removeItem(at: out) }
        try doc.save(to: out)

        let core = try PDFCoreDocument(path: out.path)
        let content = String(decoding: try core.pageContentBytes(pageIndex: 0),
                             as: UTF8.self)
        #expect(content.contains("% Kommentar mit  Sonderzeichen (bleibt)"),
                "Kommentar inkl. Doppelspace muss bleiben")
        #expect(content.contains("Hallo Welt"), "String-Literal muss bleiben")
        #expect(content.contains("BI") && content.contains("EI"),
                "Inline-Image-Klammer muss bleiben")
    }

    // MARK: Fehlgeformte Tokens (echte Google-Slides-Datei)
    //
    // Der Fehler war: „1 0 0 1 1.05 0.00-62992127 cm“ wurde als ZWEI Zahlen
    // gelesen; der Block rutschte aus der Seite, das Text-Gate schlug in allen
    // Stufen an, und die Rückstufungsleiter kennt keinen Minify-Schritt. Der
    // Nutzer bekam einen Fehler statt einer Datei. So kann es scheitern:
    //   1. Der Tokenizer zerlegt das Token (Operanden ändern sich).
    //   2. Die Regel ist zu streng und wohlgeformter Content schrumpft nicht mehr.
    //   3. Die Kompression scheitert trotz stehendem Stream an anderer Stelle.

    /// Eine Seite mit Text hinter `transform`, aufgebläht, damit Minify ohne
    /// Fehlform einen Vorteil sähe (sonst bewiese „bleibt stehen“ nichts).
    static func pagePDF(transform: String) throws -> URL {
        var b = RawPDFBuilder()
        let pages = b.reserveNumber()
        let font = b.addObject("<</Type/Font/Subtype/Type1/BaseFont/Helvetica>>")
        let resources = b.addObject("<</Font<</F1 \(font) 0 R>>>>")
        var content = "BT  /F1  12.000  Tf  072.50  760.00  Td  (Kopfzeile bleibt)  Tj  ET\n"
        content += "q\n\(transform)\n"
        for line in 1...40 {
            let y = String(format: "%.2f", 720.0 - Double(line) * 12.0)
            content += "BT  /F1  12.000  Tf  072.50  \(y)  Td  (Zeile \(line) Inhalt)  Tj  ET\n"
        }
        content += "Q\n"
        let stream = b.addStream(dictionary: "", data: Data(content.utf8))
        let page = b.addObject("<</Type/Page/Parent \(pages) 0 R"
            + "/MediaBox[0 0 612 792]/Resources \(resources) 0 R"
            + "/Contents \(stream) 0 R>>")
        b.fill(pages, "<</Type/Pages/Kids[\(page) 0 R]/Count 1>>")
        let root = b.addObject("<</Type/Catalog/Pages \(pages) 0 R>>")
        let url = Self.tempURL("fehlform")
        try b.build(rootObject: root).write(to: url)
        return url
    }

    @Test(.hangGuard, arguments: [
        "1 0 0 1 1.0578477 0.00-62992127 cm",   // die echte Fehlform
        "1 0 0 1 0 1.2.3 cm",                   // zweiter Punkt
        "1 0 0 1 0 0+5 cm",                     // Plus mitten im Token
        "1 0 0 1 0 0cm",                        // Zahl klebt am Operator
        "1 0 0 1 0 0 cm-1 0 m",                 // Operator klebt an der Zahl
    ])
    func fehlgeformtesTokenLaesstDenStreamStehen(transform: String) throws {
        let url = try Self.pagePDF(transform: transform)
        defer { try? FileManager.default.removeItem(at: url) }
        let before = try PDFCoreDocument(path: url.path).pageContentBytes(pageIndex: 0)

        let doc = try PDFCoreDocument(path: url.path)
        let stats = try doc.minifyContentStreams()
        #expect(stats.streams == 0 && stats.savedBytes == 0,
                "Fehlform darf nicht minifiziert werden: \(transform)")
        let out = Self.tempURL("fehlform-out")
        defer { try? FileManager.default.removeItem(at: out) }
        try doc.save(to: out)
        let after = try PDFCoreDocument(path: out.path).pageContentBytes(pageIndex: 0)
        #expect(after == before, "Stream muss byteidentisch bleiben: \(transform)")
    }

    @Test(.hangGuard) func wohlgeformteNachbarnSchrumpfenWeiter() throws {
        // Delimiter trennen selbst: Zahl an „(“ und „]“, Operator an „/“ und „[“.
        let url = try Self.pagePDF(
            transform: "1 0 0 1 0 0 cm BT/F1 12.00 Tf[(a)-20.0(b)]TJ ET")
        defer { try? FileManager.default.removeItem(at: url) }
        let stats = try PDFCoreDocument(path: url.path).minifyContentStreams()
        #expect(stats.streams == 1 && stats.savedBytes > 0)
    }

    /// Ende-zu-Ende: In keiner Stufe darf die Fehlform die Kompression kippen.
    /// Der Text bleibt derselbe, und zwar seitenweise nach dem Maß des Gates.
    @Test(.hangGuard, arguments: [CompressionMode.small, .smart, .quality])
    func fehlformKomprimiertInJederStufe(mode: CompressionMode) throws {
        let url = try Self.pagePDF(transform: "1 0 0 1 1.0578477 0.00-62992127 cm")
        defer { try? FileManager.default.removeItem(at: url) }
        let result = try Compressor().compress(inputURL: url, mode: mode)
        defer { try? FileManager.default.removeItem(at: result.outputURL) }

        let source = try #require(PDFDocument(url: url)?.page(at: 0)?.string)
        let output = try #require(PDFDocument(url: result.outputURL)?.page(at: 0)?.string)
        #expect(source.contains("Zeile 40 Inhalt"), "Fixture: Text muss lesbar sein")
        #expect(PDFSemanticSnapshot.fingerprint(output)
                == PDFSemanticSnapshot.fingerprint(source))
    }

    @Test(.hangGuard) func rejectedMinificationStillPacksOriginalInSingleWrite() throws {
        let content = String(repeating: "1.2.3 m % rejected syntax, keep original bytes exactly\n", count: 2000)
        // Unfiltered input exercises the single-write packing path without
        // relying on one compressor beating another on this tiny fixture.
        let url = try Self.vectorFixturePDF(content: content, flate: false)
        defer { try? FileManager.default.removeItem(at: url) }
        let doc = try PDFCoreDocument(path: url.path)
        let before = try doc.pageContentBytes(pageIndex: 0)
        let first = try doc.minifyContentStreams(writerTakesEncoded: true)
        #expect(first.streams == 1 && first.savedBytes > 0)
        #expect(try doc.pageContentBytes(pageIndex: 0) == before)
        let second = try doc.minifyContentStreams(writerTakesEncoded: true)
        #expect(second.streams == 0 && second.savedBytes == 0)
    }

    @Test(.hangGuard) func postMinifyPackNeverChangesDecodedBytes() throws {
        // Larger than the ordinary non-quantizing minifier's 8 MiB cap.
        // This path must pack, not parse/minify/quantize the original bytes.
        let content = String(repeating: "0.000 0.000 m 1.000 1.000 l S\n", count: 310000)
        let url = try Self.vectorFixturePDF(content: content, flate: false)
        defer { try? FileManager.default.removeItem(at: url) }
        let document = try PDFCoreDocument(path: url.path)
        let before = try document.pageContentBytes(pageIndex: 0)
        let packed = try document.minifyContentStreams(writerTakesEncoded: true, packOnly: true)
        #expect(packed.streams == 1 && packed.savedBytes > 0)
        #expect(try document.pageContentBytes(pageIndex: 0) == before)
        let again = try document.minifyContentStreams(writerTakesEncoded: true, packOnly: true)
        #expect(again.streams == 0 && again.savedBytes == 0)
    }

    // MARK: - Stage-2 Impl A: CTM-Scale-Aware Vector Coordinate Quantizer

    /// Hilfsfixture für eine einzelne Seite mit beliebigen Content-Bytes,
    /// optional Flate-komprimiert, optionalem /UserUnit und optionalen Form-XObjects.
    static func vectorFixturePDF(content: String,
                                 flate: Bool = true,
                                 userUnit: Double? = nil,
                                 forms: [(name: String, content: String, matrix: String?)] = [],
                                 annotAppearanceFormName: String? = nil) throws -> URL {
        var b = RawPDFBuilder()
        let pages = b.reserveNumber()
        let font = b.addObject("<</Type/Font/Subtype/Type1/BaseFont/Helvetica>>")
        var xobjEntries: [String] = []
        var annotAppearanceObj: Int?
        for form in forms {
            let fdata = Data(form.content.utf8)
            let matrixEntry = form.matrix.map { "/Matrix[\($0)]" } ?? ""
            let fdict = "/Type/XObject/Subtype/Form/BBox[0 0 100 100]\(matrixEntry)"
            let fobj: Int
            if flate, let compressed = ImageProcessor.flate(fdata) {
                fobj = b.addStream(dictionary: fdict + "/Filter/FlateDecode", data: compressed)
            } else {
                fobj = b.addStream(dictionary: fdict, data: fdata)
            }
            if form.name == annotAppearanceFormName {
                annotAppearanceObj = fobj
            }
            xobjEntries.append("/\(form.name) \(fobj) 0 R")
        }
        let xobjDict = xobjEntries.isEmpty ? "" : "/XObject<<\(xobjEntries.joined(separator: " "))>>"
        let resources = b.addObject("<</Font<</F1 \(font) 0 R>>\(xobjDict)>>")

        let cdata = Data(content.utf8)
        let stream: Int
        if flate, let compressed = ImageProcessor.flate(cdata) {
            stream = b.addStream(dictionary: "/Filter/FlateDecode", data: compressed)
        } else {
            stream = b.addStream(dictionary: "", data: cdata)
        }

        var extraPage = ""
        if let userUnit {
            extraPage += "/UserUnit \(userUnit)"
        }
        if let apObj = annotAppearanceObj {
            let annot = b.addObject("<</Type/Annot/Subtype/Stamp/Rect[0 0 50 50]/AP<</N \(apObj) 0 R>>>>")
            extraPage += "/Annots[\(annot) 0 R]"
        }
        let page = b.addObject("<</Type/Page/Parent \(pages) 0 R"
            + "/MediaBox[0 0 612 792]/Resources \(resources) 0 R"
            + "\(extraPage)/Contents \(stream) 0 R>>")
        b.fill(pages, "<</Type/Pages/Kids[\(page) 0 R]/Count 1>>")
        let root = b.addObject("<</Type/Catalog/Pages \(pages) 0 R>>")
        let url = Self.tempURL("vector")
        try b.build(rootObject: root).write(to: url)
        return url
    }

    @Test(.hangGuard) func polylineVsCubicUndRectBounds() throws {
        // Auf Skala 1:
        // - reiner m/l-Pfad → 0.10 pt Grenze (Gitter 0.1 → 1 Nachkommastelle)
        // - kubischer Pfad (c) → 0.05 pt Grenze (Gitter 0.01 → 2 Nachkommastellen)
        //   inkl. m/l im selben kubischen Pfad (kein Kink an Glyphen-Stämmen)
        // - Rechteck (re) → 0.05 pt Grenze (Gitter 0.01) + Hairline-Schutz
        var content = ""
        // Genügend Wiederholung/Volumen, damit Never-Grow auf Flate klar greift.
        for i in 0..<25 {
            let base = Double(i) * 10.0
            content += String(format: "%.3f %.3f m %.3f %.3f l %.3f %.3f l h f\n",
                              base + 1.169, 20.364, base + 5.268, 20.364, base + 5.268, 30.842)
        }
        content += "49.789 626.814 m 49.789 626.664 49.786 626.534 49.779 626.434 c f\n"
        content += "10.1234 20.5678 0.004 50.9876 re f\n"

        let url = try Self.vectorFixturePDF(content: content, flate: true)
        defer { try? FileManager.default.removeItem(at: url) }

        let doc = try PDFCoreDocument(path: url.path)
        let stats = try doc.minifyContentStreams(writerTakesEncoded: true, quantizeVectors: true)
        #expect(stats.streams == 1 && stats.savedBytes > 0)

        let out = Self.tempURL("vector-bounds-out")
        defer { try? FileManager.default.removeItem(at: out) }
        try doc.save(to: out)
        try PDFCoreDocument(path: out.path).check()

        let after = String(decoding: try PDFCoreDocument(path: out.path).pageContentBytes(pageIndex: 0),
                           as: UTF8.self)
        // m/l Polyline auf 0.1 gerundet:
        #expect(after.contains("1.2 20.4 m"), "m/l muss auf 0.1-Gitter runden: \(after.prefix(200))")
        #expect(!after.contains("1.169"), "3-stellige Polyline-Koordinate muss quantisiert sein")
        // Kubischer Pfad auf 0.01 gerundet (sowohl m als auch c!):
        #expect(after.contains("49.79 626.81 m"), "m im kubischen Pfad bleibt auf 0.01-Gitter")
        #expect(after.contains("49.79 626.66 49.79 626.53 49.78 626.43 c"),
                "c muss auf 0.01-Gitter runden")
        // Rechteck auf 0.01 gerundet, aber Hairline-Breite 0.004 darf nicht 0 werden:
        #expect(after.contains("10.12 20.57 0.004 50.99 re")
                || after.contains("10.12 20.57 .004 50.99 re"),
                "re rundet auf 0.01 und schützt Hairline-Breite != 0")

        // Fixpunkt-Prüfung: zweiter Lauf ändert nichts mehr.
        let doc2 = try PDFCoreDocument(path: out.path)
        let second = try doc2.minifyContentStreams(writerTakesEncoded: true, quantizeVectors: true)
        #expect(second.streams == 0 && second.savedBytes == 0,
                "Quantisierung muss Fixpunkt sein: \(second)")
    }

    @Test(.hangGuard) func ctmSkalierungUndUserUnitSteuernGitter() throws {
        var content = ""
        // 10x Zoom: 0.10 pt / 10 → 0.01-Gitter für m/l (darf NICHT auf 0.1 runden!)
        content += "q 10 0 0 10 0 0 cm\n"
        for i in 0..<20 {
            let x = 1.169 + Double(i) * 0.5
            content += String(format: "%.4f %.4f m %.4f %.4f l S\n", x, 2.3456, x + 0.1234, 3.7891)
        }
        content += "Q\n"
        // 0.1x Skala: 0.10 pt / 0.1 → 1.0-Gitter (Ganzzahlen!)
        content += "q 0.1 0 0 0.1 0 0 cm\n"
        for i in 0..<20 {
            let x = 100.4 + Double(i) * 15.0
            content += String(format: "%.3f %.3f m %.3f %.3f l S\n", x, 200.625, x + 10.425, 300.812)
        }
        content += "Q\n"

        let url = try Self.vectorFixturePDF(content: content, flate: true)
        defer { try? FileManager.default.removeItem(at: url) }
        let doc = try PDFCoreDocument(path: url.path)
        let stats = try doc.minifyContentStreams(writerTakesEncoded: true, quantizeVectors: true)
        #expect(stats.streams == 1 && stats.savedBytes > 0)

        let out = Self.tempURL("vector-ctm-out")
        defer { try? FileManager.default.removeItem(at: out) }
        try doc.save(to: out)
        let after = String(decoding: try PDFCoreDocument(path: out.path).pageContentBytes(pageIndex: 0),
                           as: UTF8.self)

        // cm-Matrizen bleiben exakt erhalten!
        #expect(after.contains("10 0 0 10 0 0 cm"))
        #expect(after.contains("0.1 0 0 0.1 0 0 cm") || after.contains(".1 0 0 .1 0 0 cm"))
        // Unter 10x Zoom: 1.1690 → 1.17 (2 Dezimalen, NICHT 1.2)
        #expect(after.contains("1.17 2.35 m"), "10x CTM muss feineres 0.01-Gitter erzwingen")
        // Unter 0.1x Skala: 100.400 → 100, 200.625 → 201 (Ganzzahlen)
        #expect(after.contains("100 201 m"), "0.1x CTM erlaubt 1-pt-Gitter")

        // /UserUnit 10 skaliert ebenfalls die gesamte Seite 10x → 0.01-Gitter bei Identitäts-CTM.
        var uuContent = ""
        for i in 0..<20 {
            let x = 1.169 + Double(i) * 2.0
            uuContent += String(format: "%.4f %.4f m %.4f %.4f l S\n", x, 2.3456, x + 0.4567, 3.7891)
        }
        let uuURL = try Self.vectorFixturePDF(content: uuContent, flate: true, userUnit: 10.0)
        defer { try? FileManager.default.removeItem(at: uuURL) }
        let uuDoc = try PDFCoreDocument(path: uuURL.path)
        _ = try uuDoc.minifyContentStreams(writerTakesEncoded: true, quantizeVectors: true)
        let uuOut = Self.tempURL("vector-uu-out")
        defer { try? FileManager.default.removeItem(at: uuOut) }
        try uuDoc.save(to: uuOut)
        let uuAfter = String(decoding: try PDFCoreDocument(path: uuOut.path).pageContentBytes(pageIndex: 0),
                             as: UTF8.self)
        #expect(uuAfter.contains("1.17 2.35 m"), "/UserUnit 10 muss Gitter 10x verfeinern")
    }

    @Test(.hangGuard) func textTagsClipUndMixedStateBleibenUnangetastet() throws {
        var content = ""
        // Geschützt: BT..ET mit 4-stelligen Textkoordinaten
        content += "BT /F1 11.2345 Tf 1 0 0 1 72.1234 710.5678 Tm (Hallo 12.345) Tj ET\n"
        // Geschützt: Marked Content (/MCID) + Farbe
        content += "/Span <</MCID 42>> BDC 0.12345 0.54321 0.98765 rg 0.3456 w\n"
        // Geschützt: Clip-Pfad (W n und W* n)
        content += "10.1234 20.5678 m 100.4321 20.5678 l 100.4321 120.8765 l W n\n"
        content += "11.1111 22.2222 33.3333 44.4444 re W* n\n"
        // Geschützt: Mixed-State-Pfad (Farbe mitten im Pfad!)
        content += "55.1234 66.5678 m 0.25 g 77.4321 88.8765 l f\n"
        content += "EMC\n"
        // Erlaubt: normaler gefüllter Polyline-Pfad + kollinearer Innenpunkt
        content += "10.1234 20.1234 m 15.1234 20.1234 l 20.1234 20.1234 l 20.1234 30.1234 l h f\n"
        for i in 0..<20 {
            let y = 40.0 + Double(i) * 5.0
            content += String(format: "10.1234 %.4f m 50.5678 %.4f l 50.5678 %.4f l h f\n",
                              y + 0.1234, y + 0.1234, y + 2.5678)
        }

        let url = try Self.vectorFixturePDF(content: content, flate: true)
        defer { try? FileManager.default.removeItem(at: url) }
        let doc = try PDFCoreDocument(path: url.path)
        let stats = try doc.minifyContentStreams(writerTakesEncoded: true, quantizeVectors: true)
        #expect(stats.streams == 1 && stats.savedBytes > 0)

        let out = Self.tempURL("vector-protect-out")
        defer { try? FileManager.default.removeItem(at: out) }
        try doc.save(to: out)
        try PDFCoreDocument(path: out.path).check()
        let after = String(decoding: try PDFCoreDocument(path: out.path).pageContentBytes(pageIndex: 0),
                           as: UTF8.self)

        // BT..ET exakt erhalten:
        #expect(after.contains("11.2345 Tf"), "Fontgröße in BT..ET unantastbar")
        #expect(after.contains("72.1234 710.5678 Tm"), "Textmatrix in BT..ET unantastbar")
        // Marked Content & Farben exakt erhalten:
        #expect(after.contains("/MCID 42"), "/MCID Tag unantastbar")
        #expect(after.contains("0.12345 0.54321 0.98765 rg"), "Farbwerte unantastbar")
        #expect(after.contains("0.3456 w"), "Linienbreite unantastbar")
        // Clip-Pfade exakt erhalten:
        #expect(after.contains("10.1234 20.5678 m 100.4321 20.5678 l 100.4321 120.8765 l W n"),
                "W-Clip-Pfad darf nie quantisiert werden")
        #expect(after.contains("11.1111 22.2222 33.3333 44.4444 re W* n"),
                "W*-Clip-Pfad darf nie quantisiert werden")
        // Mixed-State-Pfad exakt erhalten:
        #expect(after.contains("55.1234 66.5678 m 0.25 g 77.4321 88.8765 l f"),
                "Mixed-State-Pfad darf nie quantisiert werden")
        // Normaler Füllpfad quantisiert + kollinearer Innenpunkt (15.1 20.1 l) kollabiert:
        #expect(after.contains("10.1 20.1 m 20.1 20.1 l 20.1 30.1 l h f"),
                "Füllpfad muss quantisieren und achsenkollinearen Innenpunkt kollabieren")
    }

    @Test(.hangGuard) func formXObjectSkalenSchrankeUndApSchutz() throws {
        // Form FmSafe wird einmal mit Skala 1 und einmal mit Skala 10 aufgerufen →
        // konservative Max-Schranke = 10 → 0.01-Gitter (NICHT 0.1)!
        var safeBody = ""
        for i in 0..<25 {
            let x = 1.169 + Double(i) * 1.5
            safeBody += String(format: "%.4f %.4f m %.4f %.4f l S\n", x, 2.3456, x + 0.4321, 3.7891)
        }
        // Form FmAP hängt an /Annot /AP → MUSS unquantisiert bleiben!
        let apBody = "1.1234 2.5678 m 9.8765 8.4321 l S\n"
        let pageContent = "q 1 0 0 1 0 0 cm /FmSafe Do Q q 10 0 0 10 0 0 cm /FmSafe Do Q\n"

        let url = try Self.vectorFixturePDF(
            content: pageContent,
            flate: true,
            forms: [
                (name: "FmSafe", content: safeBody, matrix: nil),
                (name: "FmAP", content: apBody, matrix: nil)
            ],
            annotAppearanceFormName: "FmAP")
        defer { try? FileManager.default.removeItem(at: url) }

        let doc = try PDFCoreDocument(path: url.path)
        let stats = try doc.minifyContentStreams(writerTakesEncoded: true, quantizeVectors: true)
        #expect(stats.streams >= 1 && stats.savedBytes > 0)

        let out = Self.tempURL("vector-form-out")
        defer { try? FileManager.default.removeItem(at: out) }
        try doc.save(to: out)
        try PDFCoreDocument(path: out.path).check()

        // Prüfe Form-Streams über qpdf-Objekt-Inhalt (beide indirekte Streams)
        let outData = try Data(contentsOf: out)
        let outDoc = try PDFCoreDocument(path: out.path)
        _ = outData
        // Alle indirekten Streams im kleinen Testdokument prüfen (Objekte 1..15):
        var sawSafeQuantized = false
        var sawAPExact = false
        for objNum in 1...15 {
            let id = PDFObjectID(objectNumber: objNum, generation: 0)
            guard let bytes = outDoc.objectStreamBytes(objectID: id, decoded: true) else { continue }
            let text = String(decoding: bytes, as: UTF8.self)
            if text.contains("1.17 2.35 m") && !text.contains("1.1690") {
                sawSafeQuantized = true
            }
            if text.contains("1.1234 2.5678 m 9.8765 8.4321 l S") {
                sawAPExact = true
            }
        }
        #expect(sawSafeQuantized, "Form mit Max-Skala 10 muss auf 0.01 quantisieren")
        #expect(sawAPExact, "/AP-Form muss exakt unquantisiert bleiben")
    }

    @Test(.hangGuard) func neverGrowUndQualitaetBleibtUnberuehrt() throws {
        // Synthetisches Vektor-Dokument mit vielen hochpräzisen Polyline-Koordinaten:
        // - Qualität (.quality): Vektorkoordinaten 100 % unverändert (verlustfrei!)
        // - Smart (.smart) und Klein (.small): Vektorkoordinaten quantisiert & deutlich kleiner!
        var content = "BT  /F1  12.000  Tf  72.00  740.00  Td  (Vektor-Referenztext)  Tj  ET\n"
        for i in 0..<250 {
            let x0 = 20.123456 + Double(i % 25) * 18.765432
            let y0 = 50.654321 + Double(i / 25) * 45.345678
            content += String(format: "  %.6f   %.6f   m   %.6f   %.6f   l   %.6f   %.6f   l   %.6f   %.6f   l   h   f\n",
                              x0, y0, x0 + 12.345678, y0 + 1.234567,
                              x0 + 14.876543, y0 + 11.765432, x0 + 1.543219, y0 + 9.876543)
        }
        let url = try Self.vectorFixturePDF(content: content, flate: true)
        defer { try? FileManager.default.removeItem(at: url) }

        let compressor = Compressor()
        let qualRes = try compressor.compress(inputURL: url, mode: .quality)
        defer { try? FileManager.default.removeItem(at: qualRes.outputURL) }
        let smartRes = try compressor.compress(inputURL: url, mode: .smart)
        defer { try? FileManager.default.removeItem(at: smartRes.outputURL) }
        let smallRes = try compressor.compress(inputURL: url, mode: .small)
        defer { try? FileManager.default.removeItem(at: smallRes.outputURL) }

        let qualContent = String(
            decoding: try PDFCoreDocument(path: qualRes.outputURL.path).pageContentBytes(pageIndex: 0),
            as: UTF8.self)
        let smartContent = String(
            decoding: try PDFCoreDocument(path: smartRes.outputURL.path).pageContentBytes(pageIndex: 0),
            as: UTF8.self)
        let smallContent = String(
            decoding: try PDFCoreDocument(path: smallRes.outputURL.path).pageContentBytes(pageIndex: 0),
            as: UTF8.self)

        #expect(qualContent.contains("20.123456 50.654321 m"),
                "Qualität darf Vektorkoordinaten NIEMALS quantisieren")
        #expect(!smartContent.contains("20.123456") && smartContent.contains("20.1 50.7 m"),
                "Smart muss Polyline-Koordinaten auf 0.10-pt-Gitter quantisieren")
        #expect(!smallContent.contains("20.123456") && smallContent.contains("20.1 50.7 m"),
                "Klein muss Polyline-Koordinaten auf 0.10-pt-Gitter quantisieren")
        #expect(Compressor.fileSize(of: smartRes.outputURL) < Compressor.fileSize(of: qualRes.outputURL),
                "Smart muss durch Vektor-Quantisierung kleiner als Qualität sein")

        // Never-Grow auf winzigem, bereits minimalem Stream:
        let tinyURL = try Self.vectorFixturePDF(content: "1 2 m 3 4 l S", flate: true)
        defer { try? FileManager.default.removeItem(at: tinyURL) }
        let tinyDoc = try PDFCoreDocument(path: tinyURL.path)
        let tinyStats = try tinyDoc.minifyContentStreams(writerTakesEncoded: true, quantizeVectors: true)
        #expect(tinyStats.savedBytes == 0, "Bereits minimaler Stream darf nicht wachsen")
    }
}
