import Foundation
import CoreGraphics

/// Phase 6C (Roadmap) – kontrollierter CMYK-JPEG-Re-Encode: Freischaltung,
/// Grenzwerte und Gate.
///
/// Der Pfad kodiert vierkanalige Druckdaten als YCCK-JPEG über den eigenen
/// mozjpeg-Shim (`pdfcore_jpeg_encode_cmyk`, transform 2, 4:4:4) und ist
/// damit der einzige verlustbehaftete CMYK-Eingriff der Pipeline. Zwei
/// Leitplanken machen ihn kontrolliert:
///
///  1. ER ist EIN KANDIDAT, keine Entscheidung: Der verlustfreie 6b-Repack
///     des Originals läuft zuerst (Executor) und bildet die Größenbarriere –
///     der Re-Encode gewinnt nur, wenn er STRENG kleiner ist. Scheitert er
///     am Gate, bleibt es beim Behalten, und der Repack übernimmt.
///  2. Das Gate rechnet NICHT in CMYK: Kandidat und Referenz werden nach
///     RGB gerendert/dekodiert (CoreGraphics: CMYK→RGB über den generischen
///     CMYK-Umlauf, beide Seiten identisch behandelt) und dort mit den
///     bestehenden QualityGates-Metriken verglichen – ΔE76 auf der
///     gemeinsamen Stichprobe, plus einer Kachel-Obergrenze, damit eine
///     lokale Farbkatatstrophe nicht im Mittelwert untergeht.
///
/// Die Grenzwerte stehen im Matrix-Stil der QualityGatePolicy (Preset ×
/// Pfad) hier und nicht als Zellen in `QualityGateClass`: CMYK ist ein
/// Farbraum-Pfad, keine Bildklasse der Klassifikation, und die exhaustive
/// Grenzwert-Testsuite der Matrix bliebe unangetastet.
enum CMYKReencode {

    /// Smart-only expansion. Keep the existing DCT/Quality/Custom contracts
    /// untouched. JPX /Decode is ignored by PDF readers, whereas our bitmap
    /// decoder applies it: do not admit effective JPX Decode arrays here.
    /// Soft masks are carried unchanged only at native size (including Matte).
    static func expandedSmartAllowed(resource: PDFImageResource,
                                     options: ImageCompressionOptions) -> Bool {
        guard case .adaptive = options.qualityPolicy,
              QualityGatePreset(ssimThreshold: options.ssimThreshold) == .smart,
              !options.forceGrayscale,
              resource.colorSpace == .deviceCMYK
                || resource.colorSpace == .iccBased(components: 4),
              resource.filters == [.flate] || resource.filters == [.jpx],
              resource.unknownFilters.isEmpty,
              resource.bitsPerComponent == 8 || resource.bitsPerComponent == 16,
              resource.transformCapability.isSafe,
              !resource.isImageMask, !resource.hasExplicitMask,
              !resource.hasColorKeyMask else { return false }
        if resource.hasEffectiveDecodeArray {
            // hasInvertingCMYKDecodeArray intentionally recognizes DCT only.
            // Flate's raw samples need the same numeric inversion, not the
            // DCT/ImageIO polarity rule used elsewhere in this type.
            guard resource.terminalFilter == .flate,
                  resource.bitsPerComponent == 8,
                  resource.decodeArray.count == 8,
                  resource.decodeArray.enumerated().allSatisfy({ index, value in
                      abs(value - (index.isMultiple(of: 2) ? 1 : 0)) <= 1e-6
                  }) else { return false }
        }
        return !resource.hasSoftMask
            || CompressionPlanner.plannedSize(for: resource, options: options) == nil
    }

    // MARK: - Freischaltung (Planner-Ebene)

    /// Darf dieses Bild den kontrollierten CMYK-Re-Encode bestreiten?
    ///
    /// - Preset: Quality (SSIM-Zusage 0,95); das interne Maximum-Preset fährt
    ///   dessen Bildwerte und teilt die Zeile. Klein und Smart ebenfalls, aber
    ///   nur, wenn das Bild tatsächlich verkleinert wird: Ein Bild im DPI-
    ///   Budget wird nicht auf Originalgröße neu kodiert – deshalb frisst ein
    ///   zweiter Lauf es nicht weiter an. Vorher liefen beide als Flate, und
    ///   Smart wurde größer als Qualität.
    ///   Custom folgt der bestehenden Aggressive-Ausnahme: Nur mit
    ///   `aggressiveGraphics` UND nur bei echtem Größenüberhang – derselbe
    ///   „clearlyOversized“-Schutz wie im RGB-Grafikpfad.
    /// - Farbraum: DeviceCMYK oder ICCBased-4 (genau die, die
    ///   `allowsLossyReplacement` ausschließen).
    /// - Struktur: JPEG-Input ohne Vorfilter – der Race-Gegner ist der
    ///   6b-Repack, der nur an reinen DCT-Streams existiert.
    /// - Keine Maske: Die bestehende Verweigerungspolitik wird für den
    ///   verlustbehafteten CMYK-Pfad bewusst STRENGER gezogen als die
    ///   Capability (ein verschobener Tonwert trifft bei Druckdaten härter
    ///   als im Seitenbild).
    /// - /Decode nur als Vorgabe oder als Adobe-Umkehrung; beides ist exakt
    ///   übersetzbar (siehe Polarität).
    static func lossyAllowed(resource: PDFImageResource,
                             options: ImageCompressionOptions) -> Bool {
        if expandedSmartAllowed(resource: resource, options: options) { return true }
        guard resource.terminalFilter == .dct,
              resource.filters == [.dct],
              resource.unknownFilters.isEmpty,
              !resource.hasSoftMask,
              !resource.hasExplicitMask,
              !resource.hasColorKeyMask,
              !resource.isImageMask,
              !resource.hasEffectiveDecodeArray
                || resource.hasInvertingCMYKDecodeArray,
              resource.colorSpace.allowsLossyReplacement == false
        else { return false }

        let preset = QualityGatePreset(ssimThreshold: options.ssimThreshold)
        switch preset {
        case .quality:
            return true
        case .custom:
            guard options.aggressiveGraphics else { return false }
            let clearlyOversized = resource.maxEdge > options.maxPixelEdge
                || (resource.effectiveDPI ?? 0) > options.targetDPI * 1.5
            return clearlyOversized
        case .small, .smart:
            return CompressionPlanner.plannedSize(for: resource,
                                                  options: options) != nil
        }
    }

    /// Bleibt nach einem Scheitern der YCCK-Leiter noch der verlustfreie
    /// Resize? Klein und Smart verkleinern dann wie zuvor als Flate; Quality
    /// und Custom behalten das Bild (der 6b-Repack übernimmt).
    static func fallsBackToLosslessResize(options: ImageCompressionOptions) -> Bool {
        switch QualityGatePreset(ssimThreshold: options.ssimThreshold) {
        case .small, .smart: return true
        case .quality, .custom: return false
        }
    }

    // MARK: - Polarität

    // Drei gemessene Tatsachen (CoreGraphics, Ghostscript und Poppler stimmen
    // überein; R = Abtastwert im JPEG, wie ein PDF-Leser ihn sieht):
    //
    //   Anzeige einer Quelle:   ohne /Decode R, mit [1 0 1 0 1 0 1 0] 255 − R
    //   ImageIO liefert:        255 − R (das CGImage trägt selbst ein
    //                           Umkehr-Decode, auch ohne Adobe-Marker)
    //   Eingabe P in den Shim:  Die Datei trägt 255 − P, also Anzeige 255 − P
    //
    // Flate-Bytes werden dagegen wörtlich angezeigt. Die dekodierten Pixel
    // eines CMYK-JPEGs direkt als Flate zu schreiben hieß deshalb: Ein Bild
    // ohne /Decode kam als Negativ heraus.

    /// Ist der Anzeigewert das Gegenteil der von ImageIO dekodierten Pixel?
    /// Nur für CMYK-JPEGs ohne Umkehr-/Decode – alle anderen Bilder tragen
    /// ihre Anzeigewerte bereits.
    static func decodedPixelsAreInverted(resource: PDFImageResource) -> Bool {
        resource.terminalFilter == .dct
            && resource.colorSpace.componentCount == 4
            && !resource.hasInvertingCMYKDecodeArray
    }

    /// Was ein Leser anzeigt, als Bild ohne /Decode – die Bytes für den
    /// verlustfreien Resize und die Sicht des Gates. `nil`: Bild nicht lesbar.
    static func displaySamples(_ image: CGImage,
                               resource: PDFImageResource) -> CGImage? {
        decodedPixelsAreInverted(resource: resource)
            ? ImageResampler.invertedCMYK(image) : image
    }

    /// Eingabe für den YCCK-Kodierer: das Gegenteil der Anzeigewerte, weil
    /// das Ergebnis ohne /Decode im Dokument steht.
    static func encoderSamples(_ image: CGImage,
                               resource: PDFImageResource) -> CGImage? {
        decodedPixelsAreInverted(resource: resource)
            ? image : ImageResampler.invertedCMYK(image)
    }

    // MARK: - Grenzwerte (Matrix-Stil)

    struct Limits {
        /// SSIM-Zellen im Stil der QualityGatePolicy; die ΔE-Zelle trägt die
        /// Mittler-Grenze und wird von `QualityGates.qualityVerdict`
        /// ausgewertet (ΔE76 auf der RGB-Stichprobe).
        let policy: QualityGatePolicy
        /// Kachel-Obergrenze: keine 8×8-Kachel der Stichprobe darf ΔE76
        /// darüber verlieren – der lokale Schutz, den ein Mittelwert nicht
        /// bieten kann.
        let maxTileDeltaE76: Double
    }

    /// Grenzwerte je Preset. Ableitung wie in der bestehenden Matrix: Die
    /// SSIM-Zeile ist die Foto-Zeile des Presets (Druckmaterial ist
    /// Typfoto-Material), die ΔE-Grenze ist BEWUSST strenger als dort –
    /// gemessen liegen reine JPEG-Kandidaten (q0,85) auf CMYK-Fixtures bei
    /// ΔE ≈ 1, also bleibt 2,0 eine echte Sperre mit Abstand. Custom behält
    /// die Katakasten-Floors des Nutzerpfads (keine globale SSIM-Grenze,
    /// ΔE 30 wie in der Custom-Zeile). Klein und Smart nehmen ihre eigene
    /// Foto-Zeile für SSIM, die Farbgrenzen gelten unverändert.
    static func limits(preset: QualityGatePreset) -> Limits {
        switch preset {
        case .quality:
            return Limits(
                policy: QualityGatePolicy(globalSSIM: 0.95, p05TileSSIM: 0.85,
                                          edgeWeightedScore: 0.83,
                                          textRegionScore: nil,
                                          maxDeltaE76: 2.0),
                maxTileDeltaE76: 6.0)
        case .smart:
            return Limits(
                policy: QualityGatePolicy(globalSSIM: 0.90, p05TileSSIM: 0.80,
                                          edgeWeightedScore: 0.78,
                                          textRegionScore: nil,
                                          maxDeltaE76: 2.0),
                maxTileDeltaE76: 6.0)
        case .small:
            return Limits(
                policy: QualityGatePolicy(globalSSIM: 0.86, p05TileSSIM: 0.76,
                                          edgeWeightedScore: 0.74,
                                          textRegionScore: nil,
                                          maxDeltaE76: 2.0),
                maxTileDeltaE76: 6.0)
        case .custom:
            return Limits(
                policy: QualityGatePolicy(globalSSIM: nil, p05TileSSIM: 0.45,
                                          edgeWeightedScore: 0.45,
                                          textRegionScore: nil,
                                          maxDeltaE76: 30.0),
                maxTileDeltaE76: 60.0)
        }
    }

    // MARK: - Adobe-APP14

    /// Transform-Byte des Adobe-APP14-Markers (0 = CMYK, 2 = YCCK); nil ohne
    /// Marker. Ohne ihn deuten Leser die vier Platten falsch – ein Kandidat
    /// ohne Marker ist kein Kandidat. APP14 steht vor dem ersten Scan
    /// (Start of Scan), danach folgt Entropiedaten: dort endet der Scan.
    static func adobeTransformByte(_ jpeg: Data) -> Int? {
        let bytes = [UInt8](jpeg)
        guard bytes.count >= 2, bytes[0] == 0xFF, bytes[1] == 0xD8 else { return nil }
        var i = 2
        while i + 4 < bytes.count {
            guard bytes[i] == 0xFF else { return nil }
            let marker = Int(bytes[i + 1])
            if marker == 0xFF || marker == 0x01 || (0xD0...0xD7).contains(marker) {
                i += 2
                continue
            }
            let length = Int(bytes[i + 2]) << 8 | Int(bytes[i + 3])
            guard length >= 2, length <= bytes.count - i - 2 else { return nil }
            if marker == 0xEE, length >= 14,
               jpeg.subdata(in: (i + 4)..<(i + 9)) == Data("Adobe".utf8) {
                return Int(bytes[i + 4 + 11])
            }
            if marker == 0xDA { return nil }   // SOS: danach Entropiedaten
            i += 2 + length
        }
        return nil
    }

    // MARK: - Gate

    /// Every native-resolution tile, not a downscaled thumbnail: small map
    /// labels, decimal points and thin contours must not disappear in a
    /// 320px overview. Prepare reference samples once for the quality ladder.
    struct DetailReference {
        let colorSpace: CGColorSpace
        let width: Int
        let height: Int
        let tiles: [(rect: CGRect, sample: QualityGates.Sample)]

        init?(image: CGImage, colorSpace: CGColorSpace) {
            guard colorSpace.model == .cmyk,
                  let interpreted = image.copy(colorSpace: colorSpace) else { return nil }
            self.colorSpace = colorSpace
            width = image.width
            height = image.height
            var samples: [(CGRect, QualityGates.Sample)] = []
            for y in stride(from: 0, to: height, by: 256) {
                for x in stride(from: 0, to: width, by: 256) {
                    // Shift narrow edge tiles inward: never upscale a sliver.
                    let rect = CGRect(x: min(x, max(0, width - 256)),
                                      y: min(y, max(0, height - 256)),
                                      width: min(256, width), height: min(256, height))
                    guard let crop = interpreted.cropping(to: rect),
                          let sample = QualityGates.sample(crop, maxEdge: 256) else { return nil }
                    samples.append((rect, sample))
                }
            }
            guard !samples.isEmpty else { return nil }
            tiles = samples
        }
    }

    static func passesDetailGate(reference: DetailReference, candidateJPEG: Data) -> Bool {
        guard adobeTransformByte(candidateJPEG) == 2,
              let decoded = ImageResampler.decodeJPEG(candidateJPEG),
              let display = ImageResampler.invertedCMYK(decoded),
              display.width == reference.width, display.height == reference.height,
              let interpreted = display.copy(colorSpace: reference.colorSpace) else { return false }
        let policy = QualityGatePolicy(globalSSIM: 0.985, p05TileSSIM: 0.97,
                                       edgeWeightedScore: 0.98, textRegionScore: 0.98,
                                       maxDeltaE76: 1.0)
        for tile in reference.tiles {
            guard let crop = interpreted.cropping(to: tile.rect),
                  let sample = QualityGates.sample(crop, maxEdge: 256),
                  let measured = QualityGates.measure(reference: tile.sample, candidate: sample),
                  let worst = measured.tileSSIMs.min(), worst >= 0.95,
                  let delta = maxTileDeltaE76(reference: tile.sample, candidate: sample),
                  delta <= 3.0 else { return false }
            if case .fail = QualityGates.qualityVerdict(policy: policy, measurement: measured) {
                return false
            }
        }
        return true
    }

    /// Prüft einen CMYK-JPEG-Kandidaten gegen die CMYK-Referenz (beide
    /// Seiten gehen durch dieselbe RGB-Render-Stichprobe). `false` heißt:
    /// Kandidat verwerfen, der 6b-Repack des Originals bleibt.
    static func passesGate(reference: CGImage,
                           candidateJPEG: Data,
                           limits: Limits) -> Bool {
        // Marker-Erhalt: transform 2 ist das geschriebene YCCK-Format.
        guard adobeTransformByte(candidateJPEG) == 2,
              let candidate = ImageResampler.decodeJPEG(candidateJPEG)
        else { return false }
        return passesGate(reference: reference, candidate: candidate,
                          limits: limits)
    }

    /// Dasselbe Gate in der Anzeigesicht: Das Auge sieht nicht die von ImageIO
    /// dekodierten Pixel, sondern deren Gegenteil. In der falschen Sicht läge
    /// die weiße Papierfläche als tiefes Schwarz vor, wo ΔE und SSIM Fehler
    /// kaum noch sehen. `displayReference` trägt die Anzeigewerte.
    static func passesDisplayGate(displayReference: CGImage,
                                  candidateJPEG: Data,
                                  limits: Limits) -> Bool {
        guard adobeTransformByte(candidateJPEG) == 2,
              let decoded = ImageResampler.decodeJPEG(candidateJPEG),
              let candidate = ImageResampler.invertedCMYK(decoded)
        else { return false }
        return passesGate(reference: displayReference, candidate: candidate,
                          limits: limits)
    }

    private static func passesGate(reference: CGImage,
                                   candidate: CGImage,
                                   limits: Limits) -> Bool {
        guard let referenceSample = QualityGates.sample(reference),
              let candidateSample = QualityGates.sample(candidate)
        else { return false }
        guard let measurement = QualityGates.measure(reference: referenceSample,
                                                     candidate: candidateSample)
        else { return false }
        if case .fail = QualityGates.qualityVerdict(policy: limits.policy,
                                                    measurement: measurement) {
            return false
        }
        // Lokale Kachel-Katastrophen abfangen, die der Mittelwert versteckt.
        guard let maxTile = maxTileDeltaE76(reference: referenceSample,
                                            candidate: candidateSample) else {
            return false
        }
        return maxTile <= limits.maxTileDeltaE76
    }

    /// Höchster ΔE76 über die Kacheln der gemeinsamen Stichprobe – dieselbe
    /// Kachelgeometrie wie `QualityGates.tileScores`, aber pro Kachel ein
    /// eigener ΔE-Vergleich auf den RGBA-Bytes.
    static func maxTileDeltaE76(reference: QualityGates.Sample,
                                candidate: QualityGates.Sample) -> Double? {
        guard reference.width == candidate.width,
              reference.height == candidate.height else { return nil }
        let w = reference.width, h = reference.height
        let tileW = max(8, w / QualityGates.tileGrid)
        let tileH = max(8, h / QualityGates.tileGrid)
        var maximum: Double?

        var tileY = 0
        while tileY < h {
            let height = min(tileH, h - tileY)
            var tileX = 0
            while tileX < w {
                let width = min(tileW, w - tileX)
                var referenceRGBA = [UInt8]()
                var candidateRGBA = [UInt8]()
                referenceRGBA.reserveCapacity(width * height * 4)
                candidateRGBA.reserveCapacity(width * height * 4)
                for y in tileY..<(tileY + height) {
                    let start = (y * w + tileX) * 4
                    let end = start + width * 4
                    referenceRGBA.append(contentsOf:
                        reference.rgba[start..<end])
                    candidateRGBA.append(contentsOf:
                        candidate.rgba[start..<end])
                }
                let referenceTile = QualityGates.Sample(
                    width: width, height: height, luma: [],
                    rgba: referenceRGBA, census: .neutral)
                let candidateTile = QualityGates.Sample(
                    width: width, height: height, luma: [],
                    rgba: candidateRGBA, census: .neutral)
                let delta = QualityGates.meanDeltaE76(reference: referenceTile,
                                                      candidate: candidateTile)
                if delta > (maximum ?? -1) { maximum = delta }
                tileX += width
            }
            tileY += height
        }
        return maximum
    }
}

// MARK: - Smart v2 Stage 1 – Bildhebel (CMYK→sRGB, Foto-/Feingrafik-JPEG)

/// Gemeinsame, deterministische Pipeline der Smart-v2-Bildhebel: Generator
/// und Executor erzeugen über `workingImage` + `encode` dieselben Bytes.
///
/// 1. CMYK → sRGB (nur Smart): Die Anzeigewerte (`CMYKReencode.displaySamples`)
///    werden im echten Quellprofil gedeutet (DeviceCMYK = ColorSync Generic
///    CMYK, ICCBased(4) = eingebettetes Profil) und per ColorSync
///    (relativ farbmetrisch) nach sRGB gerechnet – dieselbe Umrechnung, die
///    ein ColorSync-Betrachter beim Anzeigen vornimmt. Danach JPEG 4:2:0
///    progressiv; die Bridge schreibt /DeviceRGB, eine /SMask bleibt.
/// 2. Fotos aus verlustfreien Quellen: 165 ppi, JPEG 4:2:0.
/// 3. Feine farbige Grafik: 200-ppi-Boden, JPEG 4:4:4.
///
/// Jeder Kandidat besteht ein Ansichts-Gate (150 ppi der Seite) gegen das
/// Original in derselben Farbsicht; Qualität/Klein erreichen nichts davon.
enum SmartImageLever {
    /// Foto-/Feingrafik-JPEG nur ab `minimumRGBJPEGLeverEdge` kürzester Kante:
    /// schmale Legenden-Streifen sparen als JPEG kaum, verlieren aber 1×-Schärfe.
    static func rgbJPEGSized(_ resource: PDFImageResource) -> Bool {
        min(resource.width, resource.height) >= SmartImageCalibration.minimumRGBJPEGLeverEdge
    }


    enum Kind: String, Sendable {
        case cmykToSRGB = "cmyk-srgb"
        case photo
        case fineGraphic = "fine-graphic"

        var dpi: Double {
            switch self {
            case .cmykToSRGB: return SmartImageCalibration.cmykDPI
            case .photo: return SmartImageCalibration.photoDPI
            case .fineGraphic: return SmartImageCalibration.fineGraphicDPI
            }
        }

        var quality: Double {
            switch self {
            case .cmykToSRGB: return SmartImageCalibration.cmykQuality
            case .photo: return SmartImageCalibration.photoQuality
            case .fineGraphic: return SmartImageCalibration.fineGraphicQuality
            }
        }

        var worstTileFloor: Double {
            self == .fineGraphic ? SmartImageCalibration.fineGraphicWorstTileSSIM
                                 : SmartImageCalibration.photoWorstTileSSIM
        }

        func variant(inpaint: Bool) -> JPEGVariant {
            JPEGVariant(chroma444: self == .fineGraphic,
                        cmykToSRGB: self == .cmykToSRGB,
                        inpaintTransparent: inpaint)
        }
    }

    // MARK: Freischaltung (rein strukturell)

    /// CMYK → sRGB für Smart (und Klein, siehe `appliesCMYKToSRGB`).
    /// Qualität bleibt IMMER vierkanalig.
    /// Masken: /SMask wird mitgeführt (Bridge), /Mask, Farbschlüssel und
    /// Schablonen sperren. /Decode nur als Vorgabe oder als Adobe-Umkehrung
    /// eines DCT-Stroms (beides exakt in `displaySamples` übersetzt); JPX-
    /// /Decode ignorieren Leser, unser Dekoder nicht – gesperrt.
    static func cmykToSRGBAllowed(resource: PDFImageResource,
                                  options: ImageCompressionOptions) -> Bool {
        guard SmartImageCalibration.appliesCMYKToSRGB(to: options),
              resource.colorSpace == .deviceCMYK
                || resource.colorSpace == .iccBased(components: 4),
              resource.pixelColorSpace.componentCount == 4,
              resource.filters == [.flate] || resource.filters == [.jpx]
                || resource.filters == [.dct],
              resource.unknownFilters.isEmpty,
              resource.bitsPerComponent == 8 || resource.bitsPerComponent == 16,
              resource.transformCapability.isSafe,
              !resource.isImageMask, !resource.hasExplicitMask,
              !resource.hasColorKeyMask else { return false }
        if resource.hasEffectiveDecodeArray {
            return resource.hasInvertingCMYKDecodeArray
        }
        return true
    }

    /// Verlustbehaftete RGB-Hebel (Foto/Feingrafik) nur für VERLUSTFREI
    /// gespeicherte Quellen: Ein vorhandenes JPEG bleibt bei der bewährten
    /// Leiter (keine Generationsverluste, 2006.11239 unverändert).
    /// ICCBased(3) behält Werte und Profil (N5); CalRGB/Lab/Palette nicht.
    static func rgbAllowed(resource: PDFImageResource,
                           options: ImageCompressionOptions) -> Bool {
        guard SmartImageCalibration.applies(to: options) else { return false }
        switch resource.colorSpace {
        case .deviceRGB, .iccBased(components: 3): break
        default: return false
        }
        guard resource.pixelColorSpace.componentCount == 3,
              resource.terminalFilter != .dct, resource.terminalFilter != .jpx
                || resource.filters == [.jpx],
              resource.unknownFilters.isEmpty,
              resource.bitsPerComponent == 8 || resource.bitsPerComponent == 16,
              resource.transformCapability.isSafe,
              !resource.isImageMask, !resource.hasExplicitMask,
              !resource.hasColorKeyMask,
              !resource.hasEffectiveDecodeArray else { return false }
        return true
    }

    // MARK: Masken

    /// Beweisbar deckende /SMask: lesbar (8 bit, DeviceGray, ohne /Matte und
    /// ohne abweichendes /Decode – die Bridge verweigert alles andere) und
    /// überall 0xFF. Eine solche Maske ändert in keinem Leser ein Pixel; der
    /// Hebel darf dann ohne Auffüllen kodieren.
    static func isOpaque(_ mask: (data: Data, width: Int, height: Int)) -> Bool {
        guard mask.width > 0, mask.height > 0,
              mask.data.count >= mask.width * mask.height else { return false }
        return mask.data.withUnsafeBytes { raw -> Bool in
            let bytes = raw.bindMemory(to: UInt8.self)
            for index in 0..<(mask.width * mask.height) where bytes[index] != 0xFF {
                return false
            }
            return true
        }
    }

    // MARK: Farbwandlung

    /// CMYK-Anzeigewerte (DeviceCMYK-Bitmap) im Quellprofil gedeutet und per
    /// ColorSync nach sRGB gerechnet.
    static func sRGB(fromDisplayCMYK display: CGImage,
                     profile: CGColorSpace) -> CGImage? {
        guard profile.model == .cmyk,
              let samples = ImageResampler.rawBitmap(display, components: 4),
              let provider = CGDataProvider(data: samples as CFData),
              let interpreted = CGImage(
                width: display.width, height: display.height,
                bitsPerComponent: 8, bitsPerPixel: 32,
                bytesPerRow: display.width * 4, space: profile,
                bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.none.rawValue),
                provider: provider, decode: nil, shouldInterpolate: false,
                intent: .relativeColorimetric),
              let srgb = CGColorSpace(name: CGColorSpace.sRGB),
              let ctx = CGContext(data: nil, width: display.width,
                                  height: display.height, bitsPerComponent: 8,
                                  bytesPerRow: 0, space: srgb,
                                  bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue)
        else { return nil }
        ctx.setRenderingIntent(.relativeColorimetric)
        ctx.interpolationQuality = .none
        ctx.draw(interpreted, in: CGRect(x: 0, y: 0, width: display.width,
                                         height: display.height))
        return ctx.makeImage()
    }

    // MARK: Auffüllen unsichtbarer Pixel

    /// Unsichtbare Pixel (Alpha 0) bekommen die Farbe des nächsten sichtbaren
    /// Nachbarn in der Zeile, leere Zeilen die der nächsten gefüllten Zeile.
    /// Sichtbare Pixel bleiben bitgleich; gerechnet wird im EIGENEN Farbraum
    /// des Bildes (keine Umrechnung). `nil`: Maske passt nicht zum Raster.
    static func inpaint(_ image: CGImage, alpha: Data, width: Int,
                        height: Int) -> CGImage? {
        guard image.width == width, image.height == height,
              alpha.count >= width * height,
              let space = image.colorSpace, space.model == .rgb,
              let ctx = CGContext(data: nil, width: width, height: height,
                                  bitsPerComponent: 8, bytesPerRow: width * 4,
                                  space: space,
                                  bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue),
              let base = ctx.data else { return nil }
        ctx.interpolationQuality = .none
        ctx.draw(image, in: CGRect(x: 0, y: 0, width: width, height: height))
        let px = base.bindMemory(to: UInt32.self, capacity: width * height)
        var rowFilled = [Bool](repeating: false, count: height)
        alpha.withUnsafeBytes { raw in
            let a = raw.bindMemory(to: UInt8.self)
            for y in 0..<height {
                let row = y * width
                var last: UInt32?
                var pendingStart = -1
                for x in 0..<width {
                    if a[row + x] != 0 {
                        let value = px[row + x]
                        if pendingStart >= 0 {
                            for f in pendingStart..<x { px[row + f] = value }
                            pendingStart = -1
                        }
                        last = value
                    } else if let last {
                        px[row + x] = last
                    } else if pendingStart < 0 {
                        pendingStart = x
                    }
                }
                rowFilled[y] = last != nil
            }
        }
        // Völlig unsichtbare Zeilen: aus der nächsten gefüllten Zeile darüber,
        // führende aus der ersten gefüllten Zeile.
        if let first = rowFilled.firstIndex(of: true), rowFilled.contains(false) {
            var source = first
            for y in 0..<height {
                if rowFilled[y] { source = y; continue }
                (px + y * width).update(from: px + source * width, count: width)
            }
        }
        guard let result = ctx.makeImage() else { return nil }
        if let profile = ImageResampler.sourceProfile(of: image) {
            ImageResampler.tagSourceProfile(result, profile)
        }
        return result
    }

    // MARK: Pipeline

    /// Das dreikanalige Arbeitsraster in `target`: dekodieren, (auffüllen),
    /// verkleinern, (CMYK → sRGB). `decode` ist der Raster-Cache des
    /// Generators bzw. die Pixelquelle des Executors – dieselben Pixel.
    static func workingImage(resource: PDFImageResource, target: PixelSize,
                             variant: JPEGVariant,
                             decode: (PixelSize) -> CGImage?,
                             softMask: (data: Data, width: Int, height: Int)?,
                             cmykProfile: CGColorSpace?) -> CGImage? {
        func toRGB(_ image: CGImage, at size: PixelSize) -> CGImage? {
            guard variant.cmykToSRGB else {
                return ImageResampler.resize(image, to: size, components: 3)
            }
            guard let profile = cmykProfile,
                  let resized = ImageResampler.resize(image, to: size, components: 4),
                  let display = CMYKReencode.displaySamples(resized, resource: resource)
            else { return nil }
            return sRGB(fromDisplayCMYK: display, profile: profile)
        }
        if variant.inpaintTransparent {
            let native = PixelSize(width: resource.width, height: resource.height)
            guard let mask = softMask, mask.width == native.width,
                  mask.height == native.height,
                  let source = decode(native),
                  let full = toRGB(source, at: native),
                  let filled = inpaint(full, alpha: mask.data,
                                       width: mask.width, height: mask.height)
            else { return nil }
            return target == native ? filled
                : ImageResampler.resize(filled, to: target, components: 3)
        }
        guard let source = decode(target) else { return nil }
        return toRGB(source, at: target)
    }

    /// Progressives mozjpeg (Trellis), 4:2:0 oder 4:4:4 laut Variante.
    static func encode(_ image: CGImage, quality: Double,
                       variant: JPEGVariant) -> Data? {
        if variant.chroma444 {
            guard let prepared = JPEGEncoder.preparePixels(image),
                  prepared.components == 3 else { return nil }
            return JPEGEncoder.encode444(prepared, quality: quality)
        }
        return JPEGEncoder.encode(image, quality: quality, backend: .mozjpeg)
    }

    /// Executor: dieselben Bytes wie beim Planen.
    static func payload(resource: PDFImageResource, target: PixelSize,
                        quality: Double, variant: JPEGVariant,
                        pixels: ImagePixelSource) -> Data? {
        let mask = variant.inpaintTransparent ? pixels.softMask(for: resource) : nil
        guard let working = workingImage(
                resource: resource, target: target, variant: variant,
                decode: { pixels.decodedImage(for: resource, target: $0) },
                softMask: mask,
                cmykProfile: variant.cmykToSRGB
                    ? pixels.cmykGateColorSpace(for: resource) : nil) else { return nil }
        return encode(working, quality: quality, variant: variant)
    }

    // MARK: Ansichts-Gate

    /// Messraster der normalen Leseansicht (150 ppi der größten Platzierung),
    /// nie größer als das Original und höchstens `maximumViewEdge`.
    static func viewSize(for resource: PDFImageResource) -> PixelSize {
        var width = resource.width, height = resource.height
        if let dpi = resource.effectiveDPI, dpi > SmartImageCalibration.viewDPI {
            let factor = SmartImageCalibration.viewDPI / dpi
            width = max(8, Int((Double(width) * factor).rounded()))
            height = max(8, Int((Double(height) * factor).rounded()))
        }
        let edge = max(width, height)
        if edge > SmartImageCalibration.maximumViewEdge {
            let factor = Double(SmartImageCalibration.maximumViewEdge) / Double(edge)
            width = max(8, Int((Double(width) * factor).rounded()))
            height = max(8, Int((Double(height) * factor).rounded()))
        }
        return PixelSize(width: min(width, resource.width),
                         height: min(height, resource.height))
    }

    struct GateOutcome {
        let measurement: QualityGateMeasurement
        let maxTileDeltaE76: Double?
        let passed: Bool
        let failure: String?
    }

    // MARK: Qualität je Bild (s2-speed-q)

    /// Kodierreihenfolge eines JPEG-Hebels: Probe (kalibriert − 0,06), die
    /// kalibrierte Qualität, eine Stufe höher. Die erste, die besteht, gilt;
    /// die Probe zusätzlich nur mit Reserve (`probeHasMargin`).
    static func qualitySteps(for kind: Kind, options: ImageCompressionOptions) -> [Double] {
        let retry = min(SmartImageCalibration.maximumRetryQuality,
                        kind.quality + SmartImageCalibration.retryQualityStep)
        guard options.smartV2QualityProbe != false else { return [kind.quality, retry] }
        let probe = ((kind.quality - SmartImageCalibration.probeQualityStep) * 100).rounded() / 100
        return [probe, kind.quality, retry]
    }

    /// Hält die Probe alle Gates mit Reserve? Kachel-SSIM mindestens
    /// `probeWorstTileMargin` über dem Boden, mittleres und Kachel-ΔE
    /// mindestens `probeDeltaEMargin` unter den Grenzen. Ohne Messwert keine
    /// Reserve (fail closed).
    static func probeHasMargin(_ outcome: GateOutcome, kind: Kind) -> Bool {
        guard outcome.passed,
              let worst = outcome.measurement.worstTileSSIM,
              worst >= kind.worstTileFloor + SmartImageCalibration.probeWorstTileMargin
        else { return false }
        let margin = SmartImageCalibration.probeDeltaEMargin
        if let mean = outcome.measurement.meanDeltaE76,
           mean > SmartImageCalibration.maximumMeanDeltaE76 - margin { return false }
        if let tile = outcome.maxTileDeltaE76,
           tile > SmartImageCalibration.maximumTileDeltaE76 - margin { return false }
        return true
    }

    /// Kandidat (dekodiertes JPEG) gegen die Referenz in derselben Farbsicht,
    /// beide auf dem Ansichtsraster: Katastrophen-Floor + Smart-Zelle der
    /// Klasse (inkl. Farberhalt) + Kachel-SSIM-Boden + ΔE-Grenzen.
    static func gate(referenceView: CGImage, candidateJPEG: Data,
                     keepSourceValues: Bool, gateClass: QualityGateClass,
                     kind: Kind) -> GateOutcome? {
        let view = PixelSize(width: referenceView.width, height: referenceView.height)
        let edge = max(view.width, view.height)
        guard let decoded = ImageResampler.decodeJPEG(candidateJPEG,
                                                      keepSourceValues: keepSourceValues),
              let candidateView = ImageResampler.resize(decoded, to: view, components: 3),
              let reference = QualityGates.sample(referenceView, maxEdge: edge),
              let candidate = QualityGates.sample(candidateView, maxEdge: edge),
              let measurement = QualityGates.measure(reference: reference,
                                                     candidate: candidate) else { return nil }
        let tileDelta = reference.isColor
            ? CMYKReencode.maxTileDeltaE76(reference: reference, candidate: candidate) : nil
        var failure: String?
        if case .fail(let violated) = QualityGates.qualityVerdict(
            policy: .catastrophicFloors(for: gateClass), measurement: measurement) {
            failure = "catastrophic \(violated)"
        } else if case .fail(let violated) = QualityGates.qualityVerdict(
            policy: .policy(preset: .smart, imageClass: gateClass), measurement: measurement) {
            failure = "smart-floor \(violated)"
        } else if (measurement.worstTileSSIM ?? 0) < kind.worstTileFloor {
            failure = String(format: "worst-tile %.4f", measurement.worstTileSSIM ?? 0)
        } else if let mean = measurement.meanDeltaE76,
                  mean > SmartImageCalibration.maximumMeanDeltaE76 {
            failure = String(format: "mean dE %.2f", mean)
        } else if let tile = tileDelta, tile > SmartImageCalibration.maximumTileDeltaE76 {
            failure = String(format: "tile dE %.2f", tile)
        }
        return GateOutcome(measurement: measurement, maxTileDeltaE76: tileDelta,
                           passed: failure == nil, failure: failure)
    }
}
