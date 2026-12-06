import Testing
import Foundation
import CoreGraphics
@testable import PDFTools

/// Smart v2 Stage 1 – Bildhebel: Smart darf CMYK per ColorSync nach sRGB
/// rechnen, Qualität NIE; 4:4:4 hält feine farbige Linien; eine deckende
/// /SMask wird nur bei beweisbarer Deckung als solche erkannt; die Chart-
/// Palette (≤ 256 Farben, Predictor 15) ist deterministisch.
@Suite struct SmartV2ImageLeverTests {

    // MARK: - Helfer

    private func resource(filter: PDFImageFilter = .flate, bits: Int = 8,
                          space: PDFColorSpaceDescriptor = .deviceCMYK,
                          decode: [Double] = [], softMask: Bool = false,
                          explicitMask: Bool = false, colorKey: Bool = false,
                          placedPoints: Double = 300, width: Int = 1200,
                          height: Int = 900) -> PDFImageResource {
        PDFImageResource(objectID: PDFObjectID(objectNumber: 1, generation: 0),
                         width: width, height: height, bitsPerComponent: bits,
                         colorSpace: space, filters: [filter], unknownFilters: [],
                         hasSoftMask: softMask, hasExplicitMask: explicitMask,
                         hasColorKeyMask: colorKey, isImageMask: false, decodeArray: decode,
                         encodedByteCount: 2_000_000,
                         placements: [PDFImagePlacement(pageIndex: 0, resourceName: "Im0",
                             placedWidthPoints: placedPoints, placedHeightPoints: placedPoints)])
    }

    private func rgbImage(width: Int, height: Int,
                          pixel: (Int, Int) -> (UInt8, UInt8, UInt8)) -> CGImage? {
        var bytes = [UInt8](repeating: 0, count: width * height * 4)
        for y in 0..<height {
            for x in 0..<width {
                let (r, g, b) = pixel(x, y)
                let i = (y * width + x) * 4
                bytes[i] = r; bytes[i + 1] = g; bytes[i + 2] = b; bytes[i + 3] = 255
            }
        }
        guard let provider = CGDataProvider(data: Data(bytes) as CFData),
              let space = CGColorSpace(name: CGColorSpace.sRGB) else { return nil }
        return CGImage(width: width, height: height, bitsPerComponent: 8,
                       bitsPerPixel: 32, bytesPerRow: width * 4, space: space,
                       bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.noneSkipLast.rawValue),
                       provider: provider, decode: nil, shouldInterpolate: false,
                       intent: .defaultIntent)
    }

    private func cmykImage(width: Int, height: Int,
                           pixel: (Int, Int) -> [UInt8]) -> CGImage? {
        var bytes = [UInt8](repeating: 0, count: width * height * 4)
        for y in 0..<height {
            for x in 0..<width {
                let v = pixel(x, y)
                for c in 0..<4 { bytes[(y * width + x) * 4 + c] = v[c] }
            }
        }
        guard let provider = CGDataProvider(data: Data(bytes) as CFData) else { return nil }
        return CGImage(width: width, height: height, bitsPerComponent: 8,
                       bitsPerPixel: 32, bytesPerRow: width * 4,
                       space: CGColorSpaceCreateDeviceCMYK(),
                       bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.none.rawValue),
                       provider: provider, decode: nil, shouldInterpolate: false,
                       intent: .defaultIntent)
    }

    /// Abtastfaktoren (H×V) der ersten Komponente aus dem SOF-Marker.
    private func lumaSampling(_ jpeg: Data) -> (Int, Int)? {
        let b = [UInt8](jpeg)
        var i = 2
        while i + 4 < b.count {
            guard b[i] == 0xFF else { return nil }
            let marker = b[i + 1]
            let length = Int(b[i + 2]) << 8 | Int(b[i + 3])
            if (0xC0...0xC2).contains(marker), i + 11 < b.count {
                let factors = b[i + 11]
                return (Int(factors >> 4), Int(factors & 0x0F))
            }
            i += 2 + length
        }
        return nil
    }

    /// Smoothes CMYK-Foto (Flate, DeviceCMYK) mit 300 ppi Platzierung.
    private func smoothCMYKPDF(name: String) throws -> URL {
        let width = 1500, height = 1000
        var samples = [UInt8](repeating: 0, count: width * height * 4)
        for y in 0..<height {
            for x in 0..<width {
                let i = (y * width + x) * 4
                let fx = Double(x) / Double(width), fy = Double(y) / Double(height)
                samples[i] = UInt8(40 + 120 * fx)
                samples[i + 1] = UInt8(30 + 100 * fy)
                samples[i + 2] = UInt8(60 + 80 * (0.5 + 0.5 * sin(fx * 6 + fy * 3)))
                samples[i + 3] = UInt8(10 + 30 * fy)
            }
        }
        let flate = try #require(ImageProcessor.flate(Data(samples)))
        var b = RawPDFBuilder()
        let pages = b.reserveNumber()
        let image = b.addStream(
            dictionary: "/Type/XObject/Subtype/Image/Width \(width)/Height \(height)"
                + "/ColorSpace/DeviceCMYK/BitsPerComponent 8/Filter/FlateDecode",
            data: flate)
        let content = b.addStream(dictionary: "",
                                  content: "q 360 0 0 240 50 300 cm /Im0 Do Q")
        let page = b.addObject("<</Type/Page/Parent \(pages) 0 R"
            + "/MediaBox[0 0 612 792]/Resources<</XObject<</Im0 \(image) 0 R>>>>"
            + "/Contents \(content) 0 R>>")
        b.fill(pages, "<</Type/Pages/Kids[\(page) 0 R]/Count 1>>")
        let root = b.addObject("<</Type/Catalog/Pages \(pages) 0 R>>")
        let url = PDFFixtures.fixtureURL(prefix: name)
        try b.build(rootObject: root).write(to: url)
        return url
    }

    /// Rauschiges RGB-Foto (Flate) als einziges Seitenbild, platziert in Punkten.
    private func rgbPhotoPDF(name: String, width: Int, height: Int,
                             placed: (Double, Double)) throws -> URL {
        var samples = [UInt8](repeating: 0, count: width * height * 3)
        var seed: UInt32 = 12345
        for y in 0..<height {
            for x in 0..<width {
                seed = seed &* 1103515245 &+ 12345
                let n = Int(seed >> 27) - 16
                let i = (y * width + x) * 3
                let fx = Double(x) / Double(width), fy = Double(y) / Double(max(height, 1))
                samples[i] = UInt8(clamping: Int(60 + 120 * fx) + n)
                samples[i + 1] = UInt8(clamping: Int(80 + 90 * (0.5 + 0.5 * sin(fx * 9 + fy * 4))) + n)
                samples[i + 2] = UInt8(clamping: Int(150 - 70 * fy) + n)
            }
        }
        let flate = try #require(ImageProcessor.flate(Data(samples)))
        var b = RawPDFBuilder()
        let pages = b.reserveNumber()
        let image = b.addStream(
            dictionary: "/Type/XObject/Subtype/Image/Width \(width)/Height \(height)"
                + "/ColorSpace/DeviceRGB/BitsPerComponent 8/Filter/FlateDecode",
            data: flate)
        let content = b.addStream(dictionary: "",
                                  content: "q \(placed.0) 0 0 \(placed.1) 50 300 cm /Im0 Do Q")
        let page = b.addObject("<</Type/Page/Parent \(pages) 0 R"
            + "/MediaBox[0 0 612 792]/Resources<</XObject<</Im0 \(image) 0 R>>>>"
            + "/Contents \(content) 0 R>>")
        b.fill(pages, "<</Type/Pages/Kids[\(page) 0 R]/Count 1>>")
        let root = b.addObject("<</Type/Catalog/Pages \(pages) 0 R>>")
        let url = PDFFixtures.fixtureURL(prefix: name)
        try b.build(rootObject: root).write(to: url)
        return url
    }

    // MARK: - Freischaltung

    @Test func cmykToSRGBNeverInQuality() {
        for filter in [PDFImageFilter.flate, .jpx, .dct] {
            for space in [PDFColorSpaceDescriptor.deviceCMYK, .iccBased(components: 4)] {
                let r = resource(filter: filter, space: space)
                #expect(SmartImageLever.cmykToSRGBAllowed(resource: r, options: .smart))
                #expect(!SmartImageLever.cmykToSRGBAllowed(resource: r, options: .quality),
                        "Qualität muss CMYK vierkanalig erhalten")
                // Klein darf ebenfalls (Stufenfolge Klein ≤ Smart), auf eigenem Ziel.
                #expect(SmartImageLever.cmykToSRGBAllowed(resource: r, options: .small))
            }
        }
        var fixed = ImageCompressionOptions.smart
        fixed.qualityPolicy = .fixed(quality: 0.9)
        #expect(!SmartImageLever.cmykToSRGBAllowed(resource: resource(), options: fixed))
        var gray = ImageCompressionOptions.smart
        gray.forceGrayscale = true
        #expect(!SmartImageLever.cmykToSRGBAllowed(resource: resource(), options: gray))
        var off = ImageCompressionOptions.smart
        off.smartV2Levers = false
        #expect(!SmartImageLever.cmykToSRGBAllowed(resource: resource(), options: off))
        #expect(SmartImageCalibration.cmykDPI(for: .smart) == 160)
        #expect(SmartImageCalibration.cmykDPI(for: .small) == ImageCompressionOptions.small.targetDPI)
        // Masken und /Decode schließen.
        let inversion: [Double] = [1, 0, 1, 0, 1, 0, 1, 0]
        #expect(SmartImageLever.cmykToSRGBAllowed(resource: resource(filter: .dct, decode: inversion),
                                                  options: .smart))
        #expect(!SmartImageLever.cmykToSRGBAllowed(resource: resource(filter: .jpx, decode: inversion),
                                                   options: .smart))
        #expect(!SmartImageLever.cmykToSRGBAllowed(resource: resource(explicitMask: true), options: .smart))
        #expect(!SmartImageLever.cmykToSRGBAllowed(resource: resource(colorKey: true), options: .smart))
        #expect(SmartImageLever.cmykToSRGBAllowed(resource: resource(softMask: true), options: .smart))
        #expect(!SmartImageLever.cmykToSRGBAllowed(resource: resource(space: .deviceRGB), options: .smart))
    }

    @Test func rgbLeversOnlyForLosslessSources() {
        #expect(SmartImageLever.rgbAllowed(resource: resource(space: .deviceRGB), options: .smart))
        #expect(SmartImageLever.rgbAllowed(resource: resource(space: .iccBased(components: 3)),
                                           options: .smart))
        #expect(!SmartImageLever.rgbAllowed(resource: resource(filter: .dct, space: .deviceRGB),
                                            options: .smart), "vorhandenes JPEG bleibt bei der Leiter")
        #expect(!SmartImageLever.rgbAllowed(resource: resource(space: .calRGB), options: .smart))
        #expect(!SmartImageLever.rgbAllowed(resource: resource(space: .indexed), options: .smart))
        #expect(!SmartImageLever.rgbAllowed(resource: resource(space: .deviceRGB), options: .quality))
        #expect(!SmartImageLever.rgbAllowed(resource: resource(space: .deviceRGB), options: .small))
    }

    // MARK: - ColorSync CMYK → sRGB

    @Test func colorSyncConvertsPaperAndCyan() throws {
        let image = try #require(cmykImage(width: 16, height: 8) { x, _ in
            x < 8 ? [0, 0, 0, 0] : [255, 0, 0, 0]
        })
        let profile = try #require(CGColorSpace(name: CGColorSpace.genericCMYK))
        let srgb = try #require(SmartImageLever.sRGB(fromDisplayCMYK: image, profile: profile))
        #expect(srgb.colorSpace?.model == .rgb)
        let raw = try #require(ImageResampler.rawBitmap(srgb, components: 3))
        let paper = (Int(raw[0]), Int(raw[1]), Int(raw[2]))
        let cyan = (Int(raw[12 * 3]), Int(raw[12 * 3 + 1]), Int(raw[12 * 3 + 2]))
        #expect(paper.0 > 240 && paper.1 > 240 && paper.2 > 240, "Papier \(paper)")
        #expect(cyan.0 < 80 && cyan.1 > 120 && cyan.2 > 180, "Cyan \(cyan)")
    }

    @Test(.hangGuard) func smartConvertsCMYKButQualityKeepsFourChannels() throws {
        let url = try smoothCMYKPDF(name: "smartv2-cmyk")
        defer { try? FileManager.default.removeItem(at: url) }
        let smart = try Compressor().compress(inputURL: url, mode: .smart)
        defer { try? FileManager.default.removeItem(at: smart.outputURL) }
        let smartImage = try #require(try PDFCoreDocument(path: smart.outputURL.path)
            .imageResources().first)
        #expect(smartImage.colorSpace == .deviceRGB, "Smart: \(smartImage.colorSpace)")
        #expect(smartImage.terminalFilter == .dct)
        #expect(smart.outputBytes < Compressor.fileSize(of: url))

        let quality = try Compressor().compress(inputURL: url, mode: .quality)
        defer { try? FileManager.default.removeItem(at: quality.outputURL) }
        let qualityImage = try #require(try PDFCoreDocument(path: quality.outputURL.path)
            .imageResources().first)
        #expect(qualityImage.colorSpace == .deviceCMYK,
                "Qualität muss CMYK erhalten: \(qualityImage.colorSpace)")
    }

    /// Schmale Streifen (Legenden-Swatches, < 96 px kurze Kante) bekommen
    /// keinen RGB-JPEG-Hebel (Plan ohne Smart-v2-Variante).
    @Test(.hangGuard) func smallStripsSkipRGBJPEGLevers() throws {
        func leverActions(_ url: URL) throws -> [JPEGVariant] {
            let out = PDFFixtures.fixtureURL(prefix: "smartv2-strip-out")
            defer { try? FileManager.default.removeItem(at: out) }
            let outcome = try CompressionPipeline.run(inputURL: url, outputURL: out, options: .smart)
            return outcome.plan.actions.compactMap {
                if case .jpeg(_, _, _, _, _, _, _, let variant?) = $0 { return variant }
                return nil
            }
        }
        let strip = try rgbPhotoPDF(name: "smartv2-strip", width: 600, height: 60,
                                    placed: (144, 14.4))
        defer { try? FileManager.default.removeItem(at: strip) }
        #expect(try leverActions(strip).isEmpty, "Streifen darf keinen Smart-v2-JPEG-Hebel nehmen")
        #expect(!SmartImageLever.rgbJPEGSized(resource(space: .deviceRGB, width: 600, height: 30)))
        #expect(!SmartImageLever.rgbJPEGSized(resource(space: .deviceRGB, width: 95, height: 900)))
        #expect(SmartImageLever.rgbJPEGSized(resource(space: .deviceRGB, width: 96, height: 900)))
        #expect(SmartImageLever.rgbJPEGSized(resource(space: .deviceRGB)))
    }

    // MARK: - 4:4:4

    @Test func chroma444KeepsThinRedLines() throws {
        let image = try #require(rgbImage(width: 256, height: 256) { x, _ in
            x % 16 == 7 ? (220, 20, 20) : (235, 235, 235)
        })
        let v444 = JPEGVariant(chroma444: true)
        let v420 = JPEGVariant()
        let j444 = try #require(SmartImageLever.encode(image, quality: 0.82, variant: v444))
        let j420 = try #require(SmartImageLever.encode(image, quality: 0.82, variant: v420))
        #expect(lumaSampling(j444).map { $0 == (1, 1) } == true, "4:4:4 erwartet")
        #expect(lumaSampling(j420).map { $0 == (2, 2) } == true, "4:2:0 erwartet")
        func redness(_ jpeg: Data) throws -> Double {
            let decoded = try #require(ImageResampler.decodeJPEG(jpeg))
            let raw = try #require(ImageResampler.rawBitmap(decoded, components: 3))
            var total = 0.0, n = 0.0
            for y in 0..<256 {
                for x in stride(from: 7, to: 256, by: 16) {
                    let i = (y * 256 + x) * 3
                    total += Double(raw[i]) - Double(raw[i + 1]); n += 1
                }
            }
            return total / n
        }
        let r444 = try redness(j444), r420 = try redness(j420)
        #expect(r444 > 150, "Linie verblasst: \(r444)")
        #expect(r444 > r420 + 30, "4:4:4 \(r444) nicht klar besser als 4:2:0 \(r420)")
    }

    // MARK: - Masken

    @Test func opaqueSoftMaskGuard() {
        let w = 64, h = 32
        #expect(SmartImageLever.isOpaque((Data(repeating: 0xFF, count: w * h), w, h)))
        var almost = Data(repeating: 0xFF, count: w * h)
        almost[w * h - 1] = 0xFE
        #expect(!SmartImageLever.isOpaque((almost, w, h)))
        #expect(!SmartImageLever.isOpaque((Data(repeating: 0xFF, count: w * h - 1), w, h)))
        #expect(!SmartImageLever.isOpaque((Data(), 0, 0)))
    }

    @Test func inpaintKeepsVisiblePixelsBitExact() throws {
        let w = 32, h = 8
        let image = try #require(rgbImage(width: w, height: h) { x, y in
            x < 16 ? (UInt8(10 * y), 100, 200) : (0, 0, 0)
        })
        var alpha = Data(repeating: 0, count: w * h)
        for y in 0..<(h - 2) { for x in 0..<16 { alpha[y * w + x] = 255 } }
        let filled = try #require(SmartImageLever.inpaint(image, alpha: alpha, width: w, height: h))
        let before = try #require(ImageResampler.rawBitmap(image, components: 3))
        let after = try #require(ImageResampler.rawBitmap(filled, components: 3))
        for y in 0..<h {
            for x in 0..<w {
                let i = (y * w + x) * 3
                if alpha[y * w + x] != 0 {
                    #expect(before[i..<(i + 3)] == after[i..<(i + 3)])
                } else {
                    // Rechts: Farbe des letzten sichtbaren Pixels der Zeile;
                    // leere Zeilen: aus der Zeile darüber.
                    let sourceRow = min(y, h - 3)
                    let j = (sourceRow * w + 15) * 3
                    #expect(after[i..<(i + 3)] == before[j..<(j + 3)], "(\(x),\(y))")
                }
            }
        }
        // Falsches Raster: kein Auffüllen.
        #expect(SmartImageLever.inpaint(image, alpha: alpha, width: w - 1, height: h) == nil)
    }

    // MARK: - Chart-Palette (/Indexed, Predictor 15)

    @Test func smartChartPaletteIs256ColorPredictor15AndDeterministic() throws {
        // Diagramm: Flächen + antialiasierte Diagonalen → > 256 Farben.
        let w = 400, h = 300
        let image = try #require(rgbImage(width: w, height: h) { x, y in
            let d = abs(Double(y) - 0.6 * Double(x) - 20)
            let edge = max(0, min(1, 2.5 - d))
            // Verlaufshintergrund (> 256 Farben), wie ein Heatmap-Chart.
            let base: (Double, Double, Double) = (250 - Double(x) / 8, 245,
                                                  250 - Double(y) / 6)
            let ink: (Double, Double, Double) = (30, 60, 200)
            let jitter = Double((x * 7 + y * 13) % 5)
            return (UInt8(base.0 + (ink.0 - base.0) * edge - jitter),
                    UInt8(base.1 + (ink.1 - base.1) * edge),
                    UInt8(max(0, base.2 + (ink.2 - base.2) * edge - jitter)))
        })
        #expect(PaletteOptimizer.sampleExceedsPalette(image, components: 3))
        guard case .success(let encoded) = PaletteOptimizer.encodeQuantized(
                image, dither: false, errorGate: .smartChart) else {
            Issue.record("Smart-Chart-Palette verweigert"); return
        }
        #expect(encoded.paletteEntries <= 256)
        #expect(encoded.bitsPerComponent == 8 || encoded.bitsPerComponent == 4)
        #expect(encoded.isQuantized)
        // Prädiktor 15: jede Zeile beginnt mit einem PNG-Filterbyte 0...4.
        let inflated = try #require(ZopfliCodec.inflate(encoded.indexStream, maxContentBytes: 1 << 24))
        let rowBytes = PaletteOptimizer.bytesPerRow(width: w, bitsPerComponent: encoded.bitsPerComponent) + 1
        #expect(inflated.count == rowBytes * h)
        #expect(stride(from: 0, to: inflated.count, by: rowBytes).allSatisfy { inflated[$0] <= 4 })
        // Executor: dieselben Bytes ohne erneutes Gate.
        guard case .success(let replay) = PaletteOptimizer.encodeQuantized(
                image, dither: false, errorGate: .planned) else {
            Issue.record("Executor-Rekodierung fehlgeschlagen"); return
        }
        #expect(replay.indexStream == encoded.indexStream)
        #expect(replay.palette == encoded.palette)
    }

    @Test func paletteQuantile() {
        var histogram = [Int](repeating: 0, count: 256)
        histogram[0] = 998; histogram[30] = 1; histogram[90] = 1
        #expect(PaletteOptimizer.quantile(histogram, total: 1000, fraction: 0.998) == 0)
        #expect(PaletteOptimizer.quantile(histogram, total: 1000, fraction: 0.999) == 30)
        #expect(PaletteOptimizer.quantile(histogram, total: 1000, fraction: 1.0) == 90)
    }

    // MARK: - Ansichtsraster

    @Test func viewSizeIs150ppiCapped() {
        // 1200 px auf 300 pt = 288 ppi → 150 ppi ≙ 625 px.
        let view = SmartImageLever.viewSize(for: resource(space: .deviceRGB))
        #expect(view.width == 625)
        #expect(view.height == 469)
        // Unter 150 ppi: Originalraster.
        let native = SmartImageLever.viewSize(for: resource(space: .deviceRGB, placedPoints: 700))
        #expect(native == PixelSize(width: 1200, height: 900))
    }
}
