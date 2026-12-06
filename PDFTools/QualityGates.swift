import Foundation
import CoreGraphics
import Accelerate

// MARK: - Phase 7 (Roadmap) – SSIM-Multi-Gate statt globaler SSIM
//
// Q = min(global_SSIM, p05_tile_SSIM, edge_weighted_score, text_region_score)
//
// Der globale SSIM-Mittelwert versteckt lokale Katastrophen: Ein Bericht voller
// Text- und Diagrammflächen kann durch die überwiegend weißen Flächen einen
// akzeptablen Mittelwert melden, während die Text- und Kantenkacheln längst
// verwaschen sind – dokumentiert als SSIM 0,497 bei 45,9 % veränderter Fläche
// (Corpuslauf 29.08.2026, IPCC-Bericht, aggressive Custom-Einstellung). Das
// Multi-Gate prüft deshalb zusätzlich das 5-%-Perzentil der Kachel-SSIMs, die
// kantengewichtete Bewertung und das Minimum über Text-Kacheln.
//
// PSNR bleibt Debug-Metrik; Farbfehler (Mean ΔE76) wird nur für Farbdokumente
// geprüft. Alle Metriken teilen sich EINE Downsample-Stichprobe (gleiche
// Kante wie `QualityMetrics.sampleEdge`), die Referenz wird pro Bild EINMAL
// gesampelt und für alle Qualitätsstufen der Leiter wiederverwendet.

/// Bildklasse der Grenzwerttabelle. Die Namen folgen dem bestehenden Modell:
/// `ImageClass` kennt photo/graphics; bilevel und screenshot sind die im
/// Planner und in den Fixtures etablierten Bezeichnungen
/// (`BilevelDetection`, `screenshotLikePDF`).
enum QualityGateClass: String, CaseIterable, Sendable {
    case photo
    /// Kontinuierliche Farb-/Graustufen-Scans: Text und Kanten werden anders
    /// gewichtet als bei Fotos, Farbtreue bleibt aber relevant.
    case scan
    case graphics
    case bilevel
    case screenshot

    /// Ableitung aus der bestehenden Klassifikation.
    init(_ imageClass: ImageClass) {
        switch imageClass {
        case .photo: self = .photo
        case .graphics: self = .graphics
        }
    }
}

/// Preset-Achse der Grenzwerttabelle. small/smart/quality entsprechen den
/// benannten `ImageCompressionOptions` (SSIM-Zusage 0.86/0.90/0.95); das
/// Maximum-Preset fährt die Bildwerte von `quality` und teilt daher dessen
/// Zeile. `custom` ist der Nutzerpfad mit fester Qualität – dort gilt heute
/// bewusst KEIN Qualitätsgate (CompressionPresetFactory.custom); das Multi-
/// Gate bleibt auch dort nur Katakasten-Schutz, nicht Geschmacksrichter.
enum QualityGatePreset: String, CaseIterable, Sendable {
    case small
    case smart
    case quality
    case custom

    /// Preset zu einer SSIM-Schwelle der bestehenden Konfiguration.
    init(ssimThreshold: Double) {
        switch ssimThreshold {
        case ImageCompressionOptions.small.ssimThreshold: self = .small
        case ImageCompressionOptions.smart.ssimThreshold: self = .smart
        case ImageCompressionOptions.quality.ssimThreshold: self = .quality
        default: self = .custom
        }
    }
}

/// Geprüfte Metriken – für die Begründung eines Fehlentscheids.
enum QualityGateMetric: String, Equatable, Sendable {
    case globalSSIM
    case p05TileSSIM
    case edgeWeightedScore
    case textRegionScore
    case deltaE76
    case peakDeltaE76
    case worstTileSSIM
    case worstEdgeTileSSIM
}

/// Grenzwerte einer Preset/Klasse-Zelle. `nil` heißt: Diese Metrik wird in
/// der Zelle nicht geprüft (z. B. Text-Score auf Fotos, ΔE auf Bilevel).
struct QualityGatePolicy: Equatable, Sendable {
    var globalSSIM: Double?
    var p05TileSSIM: Double
    var edgeWeightedScore: Double
    var textRegionScore: Double?
    var maxDeltaE76: Double?
    /// Optionales Minimum über ALLE Kacheln (nil = nicht geprüft).
    var worstTileSSIM: Double? = nil
    /// Optionales Minimum über alle Kanten-Kacheln (Sobel-Dichte ≥ minimumEdgeDensity).
    var worstEdgeTileSSIM: Double? = nil

    /// Spitzen-ΔE der Smart-Fotozelle: der Startwert 12 aus dem Masterplan.
    /// Seiten-QA von MRC und die Render-Stichprobe leiten sich davon ab.
    static let peakDeltaE76Floor = 12.0
    /// Grenze für `peakDeltaE76` – je Stufe wie `maxDeltaE76` gestaffelt
    /// (Masterplan A1): das Doppelte der Mittelwert-Grenze derselben Zelle.
    /// Smart/Foto 12 (Startwert), Klein/Foto 16, Qualität/Foto 8.
    ///
    /// Mit 12 für alle Stufen lehnte Klein JPEG auf Kartenkacheln mit dünnen
    /// farbigen Linien ab (USGS-Karte, Smoke-30: −15 Punkte Ersparnis), ohne
    /// dass die Farbe verloren ging – Klein darf wie beim Mittelwert mehr.
    var maxPeakDeltaE76: Double? {
        maxDeltaE76.map { 2 * $0 }
    }

    /// Farberhalt im farbigsten Prozent (`QualityGates.peakChromaRetention`),
    /// unter dem eine überschrittene Farbspitze als Farbverlust zählt
    /// (Masterplan N19). Je Stufe gestaffelt: Klein 0,5 · Smart 0,6 ·
    /// Qualität 0,7 · Eigene 0,3 (die Grenze der Render-Stichprobe).
    ///
    /// Die Farbspitze allein (ΔE) misst auch Helligkeit: Dünne farbige
    /// Striche werden durch JPEG blasser und liegen über jeder ΔE-Grenze,
    /// ohne dass die Farbe verloren geht. Gemessen 19.11. an 14.912
    /// JPEG-Stufen (Smoke-30, drei Stufen): Das ΔE-Gate allein verwarf bei
    /// Smart 602 und bei Qualität 553 Stufen mit Farberhalt 0,70–0,95, bei
    /// Klein 864 (Median 0,69) – fast alles Kartenkacheln mit farbigen
    /// Linien (USGS-Karte 7 % größer als in 1.0.9) – und an einem
    /// Papier-Scan mit dünner blauer Tinte jede JPEG-Stufe (Klein lieferte
    /// verlustfrei 620 KB statt 80 KB, mehr als Smart).
    ///
    /// Umgekehrt taugt der Farberhalt allein nicht als Gate: Auf winzigen
    /// Rastern und bei schwacher Farbe fällt er auf 0, obwohl sich kaum
    /// etwas ändert (ΔE 8–12). Verlust ist erst beides zusammen.
    ///
    /// Vorgabe außerhalb der Grenzwerttabelle: unendlich – dann entscheidet
    /// die Farbspitze allein, wie vor N19. Das gilt für die CMYK-Neukodierung
    /// mit ihren eigenen, bewusst engen Farbgrenzen (`CMYKReencode.limits`).
    var minPeakChromaRetention: Double = .infinity

    static func peakChromaRetentionFloor(for preset: QualityGatePreset) -> Double {
        switch preset {
        case .small: return 0.5
        case .smart: return 0.6
        case .quality: return 0.7
        case .custom: return 0.3
        }
    }

    /// Die Grenzwerttabelle (Preset × Klasse).
    ///
    /// Ableitung (gemessen an synthetischen Fixtures, siehe
    /// QualityGatesTests): Die globale SSIM-Grenze für Fotos IST die
    /// bestehende Zusage des Presets (0.86/0.90/0.95) – der bisherige
    /// Entscheid wird damit NICHT strenger. Die übrigen Grenzen liegen
    /// darunter und greifen erst, wo einzelne Kacheln katastrophal abreißen,
    /// während der Mittelwert noch freundlich aussieht. Verankerung:
    /// Leichte JPEG-Artefakte (q0.75) messen global 0.986 / p05 0.985 /
    /// ΔE 1.4 – weit über allen Foto-Grenzen. Die konstruierte Text-
    /// Katastrophe (verwaschen/verwackelt) misst global 0.894 – über der
    /// smart-Grenze – aber p05 0.695 und Text-Score 0.576: genau der
    /// dokumentierte blinde Fleck (SSIM 0,497), den p05/Text-Score jetzt
    /// abfangen. JPEG q0.05 auf Text-Grafik (global 0.945, p05 0.779) fällt
    /// ebenfalls durch die Kachelgrenzen.
    static func policy(preset: QualityGatePreset,
                       imageClass: QualityGateClass) -> QualityGatePolicy {
        var policy = cell(preset: preset, imageClass: imageClass)
        policy.minPeakChromaRetention = peakChromaRetentionFloor(for: preset)
        return policy
    }

    private static func cell(preset: QualityGatePreset,
                             imageClass: QualityGateClass) -> QualityGatePolicy {
        switch (preset, imageClass) {
        case (.small, .photo):
            return .init(globalSSIM: 0.86, p05TileSSIM: 0.76, edgeWeightedScore: 0.74,
                         textRegionScore: nil, maxDeltaE76: 8.0)
        case (.smart, .photo):
            return .init(globalSSIM: 0.90, p05TileSSIM: 0.80, edgeWeightedScore: 0.78,
                         textRegionScore: nil, maxDeltaE76: 6.0)
        case (.quality, .photo):
            return .init(globalSSIM: 0.95, p05TileSSIM: 0.85, edgeWeightedScore: 0.83,
                         textRegionScore: nil, maxDeltaE76: 4.0)
        case (.custom, .photo):
            return .init(globalSSIM: nil, p05TileSSIM: 0.45, edgeWeightedScore: 0.45,
                         textRegionScore: nil, maxDeltaE76: 30.0)

        // Scan-Zelle: etwas mehr Flaechenkompression als die Foto-Zelle,
        // dafuer explizite Text-/Kantenschranken. Das erlaubt niedrigere
        // JPEG-Stufen nur dann, wenn Schrift und Rasterkanten stabil bleiben.
        case (.small, .scan):
            return .init(globalSSIM: 0.84, p05TileSSIM: 0.74, edgeWeightedScore: 0.78,
                         textRegionScore: 0.80, maxDeltaE76: 10.0)
        case (.smart, .scan):
            return .init(globalSSIM: 0.89, p05TileSSIM: 0.82, edgeWeightedScore: 0.84,
                         textRegionScore: 0.86, maxDeltaE76: 8.0)
        case (.quality, .scan):
            return .init(globalSSIM: 0.95, p05TileSSIM: 0.90, edgeWeightedScore: 0.90,
                         textRegionScore: 0.92, maxDeltaE76: 5.0)
        case (.custom, .scan):
            return .init(globalSSIM: nil, p05TileSSIM: 0.50, edgeWeightedScore: 0.55,
                         textRegionScore: 0.55, maxDeltaE76: 30.0)

        case (.small, .graphics):
            return .init(globalSSIM: 0.84, p05TileSSIM: 0.80, edgeWeightedScore: 0.80,
                         textRegionScore: 0.78, maxDeltaE76: 8.0)
        case (.smart, .graphics):
            return .init(globalSSIM: 0.88, p05TileSSIM: 0.86, edgeWeightedScore: 0.86,
                         textRegionScore: 0.86, maxDeltaE76: 6.0)
        case (.quality, .graphics):
            return .init(globalSSIM: 0.93, p05TileSSIM: 0.90, edgeWeightedScore: 0.90,
                         textRegionScore: 0.88, maxDeltaE76: 4.0)
        case (.custom, .graphics):
            return .init(globalSSIM: nil, p05TileSSIM: 0.50, edgeWeightedScore: 0.50,
                         textRegionScore: 0.40, maxDeltaE76: 30.0)

        case (.small, .bilevel), (.smart, .bilevel), (.quality, .bilevel):
            return .init(globalSSIM: 0.995, p05TileSSIM: 0.99, edgeWeightedScore: 0.985,
                         textRegionScore: 0.98, maxDeltaE76: nil)
        case (.custom, .bilevel):
            return .init(globalSSIM: nil, p05TileSSIM: 0.90, edgeWeightedScore: 0.90,
                         textRegionScore: 0.85, maxDeltaE76: nil)

        case (.small, .screenshot):
            return .init(globalSSIM: 0.86, p05TileSSIM: 0.82, edgeWeightedScore: 0.82,
                         textRegionScore: 0.80, maxDeltaE76: 8.0)
        case (.smart, .screenshot):
            return .init(globalSSIM: 0.90, p05TileSSIM: 0.86, edgeWeightedScore: 0.86,
                         textRegionScore: 0.84, maxDeltaE76: 6.0)
        case (.quality, .screenshot):
            return .init(globalSSIM: 0.95, p05TileSSIM: 0.91, edgeWeightedScore: 0.91,
                         textRegionScore: 0.89, maxDeltaE76: 4.0)
        case (.custom, .screenshot):
            return .init(globalSSIM: nil, p05TileSSIM: 0.50, edgeWeightedScore: 0.50,
                         textRegionScore: 0.40, maxDeltaE76: 30.0)
        }
    }

    /// Politik zu einer bestehenden SSIM-Schwelle der Engine-Konfiguration.
    /// Bekannte Zusage-Werte mappen auf ihr Preset; ein fremder Wert in
    /// (0, 1] wird als globale Grenze übernommen, ohne die Katakasten-Floors
    /// aufzugeben. 0 und > 1 (feste Qualität) bleiben ohne globale Grenze.
    /// Smart-Anker (Vertrag 2026-09-29): Smart ist bei normaler Ansicht
    /// mindestens so gut wie JPEG q75 auf dem Zielraster (Smart-Ziel-DPI).
    ///
    /// Die festen Foto-Grenzen (global 0,90) liegen weit unter dem, was q75
    /// misst (≈ 0,97–0,99). Nutzerbefund 2026-10-05: Smart nahm deshalb
    /// 127 DPI mit der niedrigsten Qualitätsstufe – Schrift auf Fotos wurde
    /// sichtbar weich (Bild-SSIM bei 144 DPI 0,93 statt 0,97 des Ankers).
    static let smartAnchorQuality = 0.75
    /// Erlaubt nicht-monotone Messungen benachbarter Qualitäts-/Auflösungsstufen
    /// (Masterplan H2); abgestimmt auf `SmartAnchorE2ETests.tolerance` (0,003).
    static let anchorTolerance = 0.003

    static func policy(matching ssimThreshold: Double,
                       imageClass: QualityGateClass) -> QualityGatePolicy {
        let preset = QualityGatePreset(ssimThreshold: ssimThreshold)
        var policy = QualityGatePolicy.policy(preset: preset, imageClass: imageClass)
        if preset == .custom, ssimThreshold > 0, ssimThreshold <= 1.0 {
            policy.globalSSIM = ssimThreshold
        }
        return policy
    }

    /// Strenges Kanten-/Text-Gate für Smarts P2-JPEG-Kandidaten neben Flate auf
    /// großen `.graphics`-Abbildungen (auf dem feinen 1024-px-Messraster).
    /// Schützt scharfe Diagramme, dünne farbige Linien und kleinen Rastertext
    /// über worst-tile und worst-high-gradient-tile SSIM.
    static var losslessImageJPEG: QualityGatePolicy {
        var policy = QualityGatePolicy(
            globalSSIM: 0.995,
            p05TileSSIM: 0.99,
            edgeWeightedScore: 0.99,
            textRegionScore: 0.99,
            maxDeltaE76: 0.8,
            worstTileSSIM: 0.99,
            worstEdgeTileSSIM: 0.99)
        policy.minPeakChromaRetention = 0.95
        return policy
    }

    // MARK: Masterplan §10.3 – Catastrophic Floor (V2-4, unverhandelbar)

    /// Der KATASTROPHEN-FLOOR – die Mindest-Matrix, die JEDER verlustbehaftete
    /// Kandidat halten muss, ÜBER allen Presets, auch hinter `custom`/fixed
    /// („User preference + Catastrophic safety floor“). Das ist keine
    /// Überstimmung einer ästhetischen Präferenz, sondern Produktsicherheit
    /// (§4: „Unknown Content konservativ“, „Jede lossy Entscheidung besitzt
    /// eine explizite Qualitätsbegründung“).
    ///
    /// Ableitung (dokumentiert): Die Preset-Floors beginnen bei p05 0.76
    /// (small/photo) bzw. global 0.84/0.88/0.90; die dokumentierte Katastrophe
    /// (SSIM 0,497 bei 45,9 % veränderter Fläche, IPCC-Bericht, Corpuslauf
    /// 29.08.2026; an der Multi-Gate-Referenz p05 0.740 / Text 0.576) liegt
    /// weit darunter. Der Floor sitzt dazwischen – deutlich unter den
    /// Preset-Grenzen, klar über der Katastrophe:
    ///
    ///   global 0.70 – Presets beginnen bei 0.84; die 0,497-Katastrophe wird
    ///                 damit niemals ausgeliefert.
    ///   p05    0.60 – unter der kleinsten Preset-Kachelgrenze (0.76), fängt
    ///                 aber den Kollaps einzelner Kacheln ab.
    ///   edge   0.50/0.55 – halb zerstörtes Kantengewebe ist Katastrophe.
    ///   text   0.50     – massiver Textabsturz (zerstörte Textkacheln messen
    ///                 0.3–0.5; leichte Artefakte liegen weit darüber).
    ///   ΔE    KEIN Floor – Farbfehler ist Preset-Sache (Ästhetik), nicht
    ///                 Struktur; §10.3 verbietet das Überstimmen von
    ///                 Farbpräferenzen explizit nicht, verlangt aber nur
    ///                 Katastrophenschutz.
    ///   Bilevel bewusst streng: Es gibt keine lossy-Bilevel-Kandidaten; die
    ///                 Zelle ist ein Sicherheitsnetz, falls je einer entsteht.
    static func catastrophicFloors(for imageClass: QualityGateClass) -> QualityGatePolicy {
        switch imageClass {
        case .photo:
            return .init(globalSSIM: 0.70, p05TileSSIM: 0.60, edgeWeightedScore: 0.50,
                         textRegionScore: nil, maxDeltaE76: nil)
        case .scan:
            return .init(globalSSIM: 0.70, p05TileSSIM: 0.60, edgeWeightedScore: 0.55,
                         textRegionScore: 0.50, maxDeltaE76: nil)
        case .graphics, .screenshot:
            return .init(globalSSIM: 0.70, p05TileSSIM: 0.60, edgeWeightedScore: 0.55,
                         textRegionScore: 0.50, maxDeltaE76: nil)
        case .bilevel:
            return .init(globalSSIM: 0.95, p05TileSSIM: 0.92, edgeWeightedScore: 0.92,
                         textRegionScore: 0.90, maxDeltaE76: nil)
        }
    }

    /// Globale Katastrophen-Grenze für Wege ohne Multi-Gate-Messung
    /// (degeneriertes Sampling): derselbe Wert wie `catastrophicFloors`.
    static let catastrophicGlobalFloor = 0.70
}

/// Messergebnis eines Kandidaten gegen eine Referenz.
struct QualityGateMeasurement: Equatable, Sendable {
    let globalSSIM: Double
    let p05TileSSIM: Double
    let edgeWeightedScore: Double
    /// nil = keine Text-Kacheln im Referenzmuster erkannt.
    let textRegionScore: Double?
    /// nil = Graustufen-/Bilevel-Bild: ΔE wird nicht angewendet.
    let meanDeltaE76: Double?
    /// Mittleres ΔE76 über das 1 % farbigste der Referenzpixel (Masterplan
    /// A1). Der Mittelwert über das ganze Bild verdünnt einen lokalen
    /// Farbverlust – eine grau gewordene Unterschrift – auf null.
    var peakDeltaE76: Double? = nil
    /// Farberhalt im farbigsten Prozent der Referenz (0…1), siehe
    /// `QualityGates.peakChromaRetention`. nil ohne Farbe in der Referenz.
    var peakChromaRetention: Double? = nil
    /// Debug-Metrik (Luminanz, Stichprobe).
    let psnr: Double
    let tileSSIMs: [Double]
    let tileGrid: Int
    let isColor: Bool
    /// Schlechteste Einzelkachel über alle Kacheln.
    var worstTileSSIM: Double? = nil
    /// Schlechteste Einzelkachel über alle Kantenkacheln (Sobel-Dichte ≥ minimumEdgeDensity).
    var worstEdgeTileSSIM: Double? = nil

    /// Q = min über die geprüften strukturellen Metriken (ohne ΔE/PSNR).
    var qualityScore: Double {
        var values = [globalSSIM, p05TileSSIM, edgeWeightedScore]
        if let text = textRegionScore { values.append(text) }
        return values.min() ?? globalSSIM
    }
}

// MARK: - Perzeptueller Score (SSIMULACRA-ideen, ohne Fremd-Deps)
//
// Warum kein vendortes SSIMULACRA: v2 hängt an libjxl-Headern
// (`lib/jxl/image_bundle.h`), v1 an OpenCV (`cv::Mat`) – beides zieht
// Abhängigkeiten in die statische Bridge, die dort nichts zu suchen haben.
// Stattdessen bündelt `PerceptualScore` die VORHANDENEN Messungen (SSIM,
// p05-Kacheln, ΔE-Farbe) mit dem einen NEUEN Signal (Kanten-Einführung:
// Kanten, die das Original nicht hat – Ringing/Halos – sieht der
// SSIM-Mittelwert nicht, wenn sich Mittelwerte ausgleichen).
//
// Semantik: 0 = identisch, größer = schlechter (DSSIM-ähnlich,
// unbeschränkt). Fehlende Dimensionen werden ausgeschlossen und die
// Gewichte renormalisiert; ohne jede Messung gilt 0.
enum PerceptualScore {

    /// Gewichtete Poolung über die Messdimensionen. Die Gewichte folgen der
    /// Kaufkraft je Dimension: globale Struktur trägt fast die Hälfte,
    /// lokale Katastrophen (p05) und eingeführte Kanten je ein Viertel bis
    /// Fünftel, Farbe (ΔE, nur Farbbilder) den Rest.
    static func score(measurement: QualityGateMeasurement,
                      edgeIntroduction: Double?) -> Double {
        var terms: [(value: Double, weight: Double)] = [
            (1 - measurement.globalSSIM, 0.45),
            (1 - measurement.p05TileSSIM, 0.25),
        ]
        if let edgeIntroduction {
            terms.append((max(0, edgeIntroduction) * 2.0, 0.20))
        }
        if let deltaE = measurement.meanDeltaE76, measurement.isColor {
            terms.append((min(1, deltaE / 10.0), 0.10))
        }
        var sum = 0.0
        var total = 0.0
        for term in terms {
            sum += term.value * term.weight
            total += term.weight
        }
        guard total > 0 else { return 0 }
        return sum / total
    }

    /// Unverhandelbare Obergrenze (§10.3-Familie, auch hinter Custom/fixed):
    /// Darüber gilt ein Kandidat als Katastrophe, egal was die Preset-Matrix
    /// sagt. Kalibrierung (QualityGatesTests-Anker, vermessen in
    /// `PerceptualScoreTests`): identisch = 0, leichte JPEG-Artefakte
    /// (q0.75 Foto < 0.035) weit darunter, q0.05-Textgrafik (0.0897) und
    /// Text-Katastrophe klar darüber. Faktor ~2 Abstand zu beiden Seiten;
    /// Korpus-Telemetrie (`perceptualScore` im Trace) schärft nach.
    static let catastrophicLimit = 0.07
}

enum QualityGateVerdict: Equatable, Sendable {
    case pass
    /// Die verletzten Metriken, in fester Reihenfolge der Gate-Formel.
    case fail([QualityGateMetric])
}

// MARK: - Gate

enum QualityGates {

    /// Kachelraster (Kacheln pro Kante). 8×8 Kacheln auf der gemeinsamen
    /// Stichprobe; eine Kachel umfasst bei 320 px Kantenlänge 40 × 40 px.
    static let tileGrid = 8
    /// Kantendichte, ab der eine Kachel in `edge_weighted_score` eingeht.
    static let minimumEdgeDensity = 0.02
    /// Sobel-Schwelle (normalisiert auf 0–255) für „Kanten-Pixel“.
    static let edgeMagnitudeThreshold: Float = 32.0

    // MARK: Gemeinsame Stichprobe

    /// Eine Downsample-Stichprobe: EIN Zeichenvorgang, daraus stammen SSIM,
    /// Sobel-Kanten, Text-Erkennung, ΔE und PSNR.
    struct Sample {
        let width: Int
        let height: Int
        /// Luminanz (Rec. 601) als Float, Zeile für Zeile.
        let luma: [Float]
        /// RGBA-Bytes (4 pro Pixel) für das ΔE-Farbfehlermaß.
        let rgba: [UInt8]
        /// Farbzählung – dieselbe Grau/Farbe-Entscheidung wie
        /// `ImageClassifier` (Masterplan A1). Für Referenzen wird sie auf dem
        /// Original erhoben, nicht auf diesem Messraster: Auf 320 px ist eine
        /// Unterschrift auf A4 kaum noch zu sehen.
        let census: ChromaCensus

        var chromaMean: Double { census.meanChroma }
        var isColor: Bool { !census.isNeutral }
    }

    /// Pixelgröße der Stichprobe (am 8er-Fenster ausgerichtet) – geteilt,
    /// damit eine vorab auf dieselbe Größe gerechnete Referenz exakt passt.
    static func sampleSize(width: Int, height: Int,
                           maxEdge: Int = QualityMetrics.sampleEdge) -> PixelSize? {
        let window = 8
        // Kein festes 320-px-Limit mehr: Der Smart-Anker misst bewusst auf
        // einem feineren Raster; alle Gates übergeben ihr Raster ausdrücklich
        // (Standard bleibt `QualityMetrics.sampleEdge`).
        let edge = max(window, maxEdge)
        var w = min(edge, max(window, width))
        let rawH = Int((Double(w) / max(0.0001,
            Double(width) / Double(max(1, height)))).rounded())
        var h = min(edge, max(window, rawH))
        w -= w % window
        h -= h % window
        guard w >= window, h >= window else { return nil }
        return PixelSize(width: w, height: h)
    }

    /// Zeichnet das Bild EINMAL in eine RGBA-Stichprobe (gleiche Kantenlogik
    /// wie `QualityMetrics.luma`: max 320 px, am 8er-Fenster ausgerichtet).
    ///
    /// `maxEdge` begrenzt das Messraster (P0.1): Für eine Verkleinerung, die
    /// die DPI-Politik erlaubt, wird auf der Zielauflösung gemessen – feiner
    /// kann das Ergebnis per Definition nicht sein. Standard bleibt 320 px.
    static func sample(_ image: CGImage,
                       maxEdge: Int = QualityMetrics.sampleEdge,
                       census: ChromaCensus? = nil) -> Sample? {
        let window = 8
        guard let size = sampleSize(width: image.width, height: image.height,
                                    maxEdge: maxEdge) else { return nil }
        let w = size.width, h = size.height
        _ = window
        let pixelCount = w * h

        // Schnellpfad: Liegt bereits ein flaches 8-Bit-RGBA-Bitmap exakt in
        // Zielgröße (w×h) vor (z. B. aus `ImageResampler.resize`), lesen wir
        // die Pixel direkt ohne einen zweiten CGContext-Draw.
        let alphaInfo = CGImageAlphaInfo(
            rawValue: image.bitmapInfo.rawValue & CGBitmapInfo.alphaInfoMask.rawValue)
        let byteOrder = image.bitmapInfo.intersection(.byteOrderMask)
        if image.width == w, image.height == h,
           image.bitsPerComponent == 8, image.bitsPerPixel == 32,
           image.bytesPerRow >= w * 4,
           image.colorSpace == CGColorSpaceCreateDeviceRGB(),
           (alphaInfo == .noneSkipLast || alphaInfo == .premultipliedLast),
           (byteOrder == CGBitmapInfo(rawValue: 0) || byteOrder == .byteOrder32Big),
           let cfData = image.dataProvider?.data,
           let rawPtr = CFDataGetBytePtr(cfData),
           CFDataGetLength(cfData) >= image.bytesPerRow * (h - 1) + w * 4 {
            let rowStride = image.bytesPerRow
            var rgba = [UInt8](repeating: 0, count: pixelCount * 4)
            var luma = [Float](repeating: 0, count: pixelCount)
            rgba.withUnsafeMutableBufferPointer { rgbaPtr in
                luma.withUnsafeMutableBufferPointer { lumaPtr in
                    guard let dstRGBA = rgbaPtr.baseAddress,
                          let dstLuma = lumaPtr.baseAddress else { return }
                    let rowBytes = w &* 4
                    for y in 0..<h {
                        let srcRow = rawPtr + y &* rowStride
                        let dstRowOffset = y &* rowBytes
                        memcpy(dstRGBA + dstRowOffset, srcRow, rowBytes)
                        let lumaRow = y &* w
                        for x in 0..<w {
                            let o = x &* 4
                            let r = Int(srcRow[o]), g = Int(srcRow[o &+ 1]), b = Int(srcRow[o &+ 2])
                            dstLuma[lumaRow &+ x] = Float((299 &* r &+ 587 &* g &+ 114 &* b) / 1000)
                        }
                    }
                }
            }
            return Sample(width: w, height: h, luma: luma, rgba: rgba,
                          census: census ?? ChromaCensus.measure(rgba: rgba, width: w, height: h))
        }

        guard let ctx = CGContext(
            data: nil,
            width: w,
            height: h,
            bitsPerComponent: 8,
            bytesPerRow: w * 4,
            space: CGColorSpaceCreateDeviceRGB(),
            bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
        ) else { return nil }

        ctx.interpolationQuality = .medium
        ctx.draw(image, in: CGRect(x: 0, y: 0, width: w, height: h))
        guard let data = ctx.data else { return nil }

        let px = data.bindMemory(to: UInt8.self, capacity: pixelCount * 4)
        let rgba = Array(UnsafeBufferPointer(start: px, count: pixelCount * 4))

        var luma = [Float](repeating: 0, count: pixelCount)
        luma.withUnsafeMutableBufferPointer { lumaPtr in
            for i in 0..<pixelCount {
                let o = i &* 4
                let r = Int(px[o]), g = Int(px[o &+ 1]), b = Int(px[o &+ 2])
                lumaPtr[i] = Float((299 &* r &+ 587 &* g &+ 114 &* b) / 1000)
            }
        }

        return Sample(width: w, height: h, luma: luma, rgba: rgba,
                      census: census ?? ChromaCensus.measure(rgba: rgba, width: w, height: h))
    }

    // MARK: SSIM-Kern

    /// Per-Fenster-SSIM über nicht überlappende 8×8-Fenster – dieselbe
    /// Mathematik und dieselben Konstanten wie `QualityMetrics.ssim`,
    /// vektorisiert über `SIMD8<Float>` (8 Pixel pro Zeile in einem Register).
    static func windowSSIMs(_ a: [Float], _ b: [Float],
                            width: Int, height: Int) -> [Float] {
        let c1: Float = 6.5025    // (0.01 * 255)^2
        let c2: Float = 58.5225   // (0.03 * 255)^2
        let window = 8
        let blocksX = width / window
        let blocksY = height / window
        guard blocksX > 0, blocksY > 0,
              a.count >= width * height, b.count >= width * height else { return [] }
        var scores = [Float](repeating: 0, count: blocksX * blocksY)
        let n: Float = 64.0
        let invN: Float = 1.0 / 64.0
        let invNm1: Float = 1.0 / 63.0

        a.withUnsafeBufferPointer { ap in
            b.withUnsafeBufferPointer { bp in
                scores.withUnsafeMutableBufferPointer { sp in
                    guard let aBase = ap.baseAddress,
                          let bBase = bp.baseAddress,
                          let sBase = sp.baseAddress else { return }
                    var outIdx = 0
                    for byIdx in 0..<blocksY {
                        let by = byIdx &* window
                        for bxIdx in 0..<blocksX {
                            let bx = bxIdx &* window
                            var vSumA = SIMD8<Float>.zero
                            var vSumB = SIMD8<Float>.zero
                            for dy in 0..<8 {
                                let off = (by &+ dy) &* width &+ bx
                                let va = SIMD8<Float>(
                                    aBase[off], aBase[off &+ 1], aBase[off &+ 2], aBase[off &+ 3],
                                    aBase[off &+ 4], aBase[off &+ 5], aBase[off &+ 6], aBase[off &+ 7])
                                let vb = SIMD8<Float>(
                                    bBase[off], bBase[off &+ 1], bBase[off &+ 2], bBase[off &+ 3],
                                    bBase[off &+ 4], bBase[off &+ 5], bBase[off &+ 6], bBase[off &+ 7])
                                vSumA += va
                                vSumB += vb
                            }
                            let muA = vSumA.sum() * invN
                            let muB = vSumB.sum() * invN
                            let vMuA = SIMD8<Float>(repeating: muA)
                            let vMuB = SIMD8<Float>(repeating: muB)

                            var vVarA = SIMD8<Float>.zero
                            var vVarB = SIMD8<Float>.zero
                            var vCov = SIMD8<Float>.zero
                            for dy in 0..<8 {
                                let off = (by &+ dy) &* width &+ bx
                                let va = SIMD8<Float>(
                                    aBase[off], aBase[off &+ 1], aBase[off &+ 2], aBase[off &+ 3],
                                    aBase[off &+ 4], aBase[off &+ 5], aBase[off &+ 6], aBase[off &+ 7]) - vMuA
                                let vb = SIMD8<Float>(
                                    bBase[off], bBase[off &+ 1], bBase[off &+ 2], bBase[off &+ 3],
                                    bBase[off &+ 4], bBase[off &+ 5], bBase[off &+ 6], bBase[off &+ 7]) - vMuB
                                vVarA += va * va
                                vVarB += vb * vb
                                vCov += va * vb
                            }
                            let varA = vVarA.sum() * invNm1
                            let varB = vVarB.sum() * invNm1
                            let cov = vCov.sum() * invNm1

                            let num = (2 * muA * muB + c1) * (2 * cov + c2)
                            let den = (muA * muA + muB * muB + c1) * (varA + varB + c2)
                            sBase[outIdx] = num / den
                            outIdx &+= 1
                        }
                    }
                }
            }
        }
        _ = n
        return scores
    }

    // MARK: Referenz-Cache

    /// Vorberechnete Farbdaten der Referenz (einmal je Bild statt je Kandidat).
    fileprivate struct ColorReferenceCache {
        struct PeakPixel {
            let x: Int
            let y: Int
            let index: Int
            let l: Double
            let a: Double
            let b: Double
            let energy: Double
            let strength: Double
        }

        let peakThreshold: Int
        /// CIELAB für alle 2×2-abgetasteten Referenzpixel (`meanDeltaE76`).
        let meanLabs: [(Double, Double, Double)]
        /// CIELAB + Energie für alle Referenzpixel mit `chroma >= peakThreshold`.
        let peakPixels: [PeakPixel]
        /// Chroma je Referenzpixel (spart erneutes min/max bei `addedColor`).
        let sourceChroma: [UInt8]
    }

    /// Hält die Referenz-Stichprobe für alle Qualitätsstufen einer Leiter.
    /// Bisher wurde die Referenz PRO Stufe neu gezeichnet; mit dem Multi-Gate
    /// kostet ein weiterer Kandidat nur noch seine eigene Stichprobe.
    struct Evaluator {
        let reference: Sample
        /// Vorberechnete Referenz-Daten (einmal je Bild statt je JPEG-Stufe).
        private let refMagnitudes: [Float]
        private let refEdgeDensities: [Double]
        private let refTextTileFlags: [Bool]
        private let refColorCache: ColorReferenceCache?

        init(reference: CGImage) {
            let sample = QualityGates.sample(reference, census: ChromaCensus.of(reference))
                ?? Sample(width: 0, height: 0, luma: [], rgba: [], census: .neutral)
            self.init(reference: sample)
        }

        init(reference sample: Sample) {
            self.reference = sample
            if sample.width >= 8, sample.height >= 8 {
                let mags = QualityGates.sobelMagnitudes(sample.luma, width: sample.width, height: sample.height)
                let dummy = [Float](repeating: 0, count: (sample.width / 8) * (sample.height / 8))
                let layout = QualityGates.tileScores(windows: dummy, width: sample.width, height: sample.height)
                self.refMagnitudes = mags
                self.refEdgeDensities = QualityGates.edgeDensities(magnitudes: mags, width: sample.width, tiles: layout)
                self.refTextTileFlags = QualityGates.textTileFlags(reference: sample, tiles: layout)
                self.refColorCache = sample.isColor
                    ? QualityGates.buildColorReferenceCache(for: sample)
                    : nil
            } else {
                self.refMagnitudes = []
                self.refEdgeDensities = []
                self.refTextTileFlags = []
                self.refColorCache = nil
            }
        }

        var isUsable: Bool { reference.width >= 8 && reference.height >= 8 }

        /// Kandidaten auf dem Raster der Referenz abtasten – auch wenn die
        /// Referenz feiner als 320 px ist (Klein, 2026-10-22). Für Raster
        /// ≤ 320 px dieselbe Stichprobe wie zuvor.
        private var edge: Int {
            max(QualityMetrics.sampleEdge, reference.width, reference.height)
        }

        func measure(candidate: CGImage) -> QualityGateMeasurement? {
            // Kandidaten-Census wird nie gelesen (`reference.isColor` entscheidet) –
            // `.neutral` spart die komplette 4×4-ChromaCensus-Messung je Kandidat.
            guard isUsable, let candidateSample = QualityGates.sample(candidate, maxEdge: edge, census: .neutral) else {
                return nil
            }
            return measure(candidate: candidateSample)
        }

        func measure(candidate sample: Sample) -> QualityGateMeasurement? {
            QualityGates.measure(reference: reference, candidate: sample,
                                 edgeDensities: refEdgeDensities,
                                 textTileFlags: refTextTileFlags,
                                 colorCache: refColorCache)
        }

        /// Misst Quality-Gate + Kanten-Einführung auf EINER gemeinsamen
        /// Kandidaten-Stichprobe (spart einen kompletten CGContext-Draw +
        /// ChromaCensus je JPEG-Stufe).
        func measureWithEdgeIntroduction(candidate: CGImage)
            -> (measurement: QualityGateMeasurement?, edgeIntroduction: Double?) {
            guard isUsable, let candidateSample = QualityGates.sample(candidate, maxEdge: edge, census: .neutral) else {
                return (nil, nil)
            }
            let m = measure(candidate: candidateSample)
            let edgeIntro = QualityGates.edgeIntroduction(
                refMagnitudes: refMagnitudes,
                width: reference.width,
                height: reference.height,
                candidate: candidateSample)
            return (m, edgeIntro)
        }

        /// Kanten-Einführung gegen einen Kandidaten (für `PerceptualScore`).
        /// Teilt sich die Referenz-Stichprobe und ihre Sobel-Magnituden.
        func edgeIntroduction(candidate: CGImage) -> Double? {
            guard isUsable, let candidateSample = QualityGates.sample(candidate, maxEdge: edge, census: .neutral) else {
                return nil
            }
            return QualityGates.edgeIntroduction(refMagnitudes: refMagnitudes,
                                                 width: reference.width,
                                                 height: reference.height,
                                                 candidate: candidateSample)
        }
    }

    static func measure(reference: CGImage, candidate: CGImage) -> QualityGateMeasurement? {
        guard let ref = sample(reference) else { return nil }
        return Evaluator(reference: ref).measure(candidate: candidate)
    }

    fileprivate static func measure(reference: Sample, candidate: Sample,
                                    edgeDensities precomputedDensities: [Double]? = nil,
                                    textTileFlags precomputedTextFlags: [Bool]? = nil,
                                    colorCache: ColorReferenceCache? = nil) -> QualityGateMeasurement? {
        guard reference.width == candidate.width,
              reference.height == candidate.height,
              reference.width >= 8, reference.height >= 8 else { return nil }

        let windows = windowSSIMs(reference.luma, candidate.luma,
                                  width: reference.width, height: reference.height)
        guard !windows.isEmpty else { return nil }
        var globalSum: Float = 0
        vDSP_sve(windows, 1, &globalSum, vDSP_Length(windows.count))
        let global = globalSum / Float(windows.count)

        let tiles = tileScores(windows: windows, width: reference.width,
                               height: reference.height)
        let tileScoresAsDouble = tiles.map { Double($0.score) }
        let p05 = Self.percentile05(of: tileScoresAsDouble)

        let densities = precomputedDensities ?? edgeDensities(reference: reference, tiles: tiles)
        let edge = edgeWeightedScore(tiles: tiles, densities: densities, global: Double(global))
        let worstTile = tileScoresAsDouble.min()
        let worstEdgeTile: Double? = {
            var minimum: Double?
            for (tile, density) in zip(tiles, densities) where density >= minimumEdgeDensity {
                let score = Double(tile.score)
                if minimum == nil || score < minimum! { minimum = score }
            }
            return minimum
        }()
        let text: Double? = {
            if let flags = precomputedTextFlags, flags.count == tiles.count {
                var minimum: Double?
                for (tile, isText) in zip(tiles, flags) where isText {
                    let score = Double(tile.score)
                    if minimum == nil || score < minimum! { minimum = score }
                }
                return minimum
            }
            return textRegionScore(reference: reference, tiles: tiles)
        }()

        let deltaE: Double?
        let peakDeltaE: Double?
        let retention: Double?
        if reference.isColor {
            if let cache = colorCache {
                deltaE = meanDeltaE76(reference: reference, candidate: candidate, cache: cache)
                peakDeltaE = peakDeltaE76(reference: reference, candidate: candidate, cache: cache)
                retention = peakChromaRetention(reference: reference, candidate: candidate, cache: cache)
            } else {
                deltaE = meanDeltaE76(reference: reference, candidate: candidate)
                peakDeltaE = peakDeltaE76(reference: reference, candidate: candidate)
                retention = peakChromaRetention(reference: reference, candidate: candidate)
            }
        } else {
            deltaE = nil
            peakDeltaE = nil
            retention = nil
        }

        return QualityGateMeasurement(
            globalSSIM: Double(global),
            p05TileSSIM: p05,
            edgeWeightedScore: edge,
            textRegionScore: text,
            meanDeltaE76: deltaE,
            peakDeltaE76: peakDeltaE,
            peakChromaRetention: retention,
            psnr: psnr(reference: reference.luma, candidate: candidate.luma),
            tileSSIMs: tileScoresAsDouble,
            tileGrid: tileGrid,
            isColor: reference.isColor,
            worstTileSSIM: worstTile,
            worstEdgeTileSSIM: worstEdgeTile)
    }

    static func measure(reference: Sample, candidate: Sample) -> QualityGateMeasurement? {
        measure(reference: reference, candidate: candidate,
                edgeDensities: nil, textTileFlags: nil, colorCache: nil)
    }

    /// Lightweight global + p05-tile SSIM directly on matching 8-aligned luma buffers,
    /// reusing the exact same SIMD8 window SSIM and 8×8 tile aggregation as `measure`.
    static func ssimGlobalAndP05(referenceLuma: [Float],
                                 candidateLuma: [Float],
                                 width: Int, height: Int) -> (global: Double, p05: Double)? {
        guard width >= 8, height >= 8 else { return nil }
        let windows = windowSSIMs(referenceLuma, candidateLuma, width: width, height: height)
        guard !windows.isEmpty else { return nil }
        var globalSum: Float = 0
        vDSP_sve(windows, 1, &globalSum, vDSP_Length(windows.count))
        let global = Double(globalSum) / Double(windows.count)
        let tiles = tileScores(windows: windows, width: width, height: height)
        let p05 = Self.percentile05(of: tiles.map { Double($0.score) })
        return (global, p05)
    }

    // MARK: Kacheln

    /// 5.-Perzentil (nearest rank) der Kachel-SSIMs.
    static func percentile05(of values: [Double]) -> Double {
        guard !values.isEmpty else { return 1.0 }
        let sorted = values.sorted()
        let index = max(0, Int((0.05 * Double(sorted.count)).rounded(.up)) - 1)
        return sorted[index]
    }

    // MARK: Kanten

    /// Sobel-Gradientmagnitude der Referenz (normalisiert auf 0…255).
    /// Vektorisiert über `SIMD4<Float>` ohne Bounds-Checks.
    static func sobelMagnitudes(_ luma: [Float], width: Int, height: Int)
        -> [Float] {
        var magnitudes = [Float](repeating: 0, count: width * height)
        guard width >= 3, height >= 3, luma.count >= width * height else { return magnitudes }
        let two = SIMD4<Float>(repeating: 2)
        let quarter = SIMD4<Float>(repeating: 0.25)
        luma.withUnsafeBufferPointer { lp in
            magnitudes.withUnsafeMutableBufferPointer { mp in
                guard let src = lp.baseAddress, let dst = mp.baseAddress else { return }
                let simdEnd = width - 4
                for y in 1..<(height - 1) {
                    let row = y &* width
                    let prev = row &- width
                    let next = row &+ width
                    var x = 1
                    while x < simdEnd {
                        let tl = SIMD4<Float>(src[prev &+ x &- 1], src[prev &+ x], src[prev &+ x &+ 1], src[prev &+ x &+ 2])
                        let t  = SIMD4<Float>(src[prev &+ x], src[prev &+ x &+ 1], src[prev &+ x &+ 2], src[prev &+ x &+ 3])
                        let tr = SIMD4<Float>(src[prev &+ x &+ 1], src[prev &+ x &+ 2], src[prev &+ x &+ 3], src[prev &+ x &+ 4])
                        let l  = SIMD4<Float>(src[row &+ x &- 1], src[row &+ x], src[row &+ x &+ 1], src[row &+ x &+ 2])
                        let r  = SIMD4<Float>(src[row &+ x &+ 1], src[row &+ x &+ 2], src[row &+ x &+ 3], src[row &+ x &+ 4])
                        let bl = SIMD4<Float>(src[next &+ x &- 1], src[next &+ x], src[next &+ x &+ 1], src[next &+ x &+ 2])
                        let b  = SIMD4<Float>(src[next &+ x], src[next &+ x &+ 1], src[next &+ x &+ 2], src[next &+ x &+ 3])
                        let br = SIMD4<Float>(src[next &+ x &+ 1], src[next &+ x &+ 2], src[next &+ x &+ 3], src[next &+ x &+ 4])
                        let gx = (tr + two * r + br) - (tl + two * l + bl)
                        let gy = (bl + two * b + br) - (tl + two * t + tr)
                        let mag = (gx * gx + gy * gy).squareRoot() * quarter
                        dst[row &+ x] = mag[0]
                        dst[row &+ x &+ 1] = mag[1]
                        dst[row &+ x &+ 2] = mag[2]
                        dst[row &+ x &+ 3] = mag[3]
                        x &+= 4
                    }
                    while x < width - 1 {
                        let tl = src[prev &+ x &- 1]
                        let t  = src[prev &+ x]
                        let tr = src[prev &+ x &+ 1]
                        let l  = src[row &+ x &- 1]
                        let r  = src[row &+ x &+ 1]
                        let bl = src[next &+ x &- 1]
                        let b  = src[next &+ x]
                        let br = src[next &+ x &+ 1]
                        let gx = (tr + 2 * r + br) - (tl + 2 * l + bl)
                        let gy = (bl + 2 * b + br) - (tl + 2 * t + tr)
                        dst[row &+ x] = (gx * gx + gy * gy).squareRoot() * 0.25
                        x &+= 1
                    }
                }
            }
        }
        return magnitudes
    }

    /// Kantengewichtete Bewertung: Gewichtungssumme der Kachel-SSIMs über
    /// Kacheln mit Kantendichte über `minimumEdgeDensity`. Ohne solche
    /// Kacheln (Fläche ohne Struktur) gilt der globale Mittelwert.
    private static func edgeWeightedScore(reference: Sample,
                                          tiles: [Tile],
                                          global: Double) -> Double {
        edgeWeightedScore(tiles: tiles,
                          densities: edgeDensities(reference: reference, tiles: tiles),
                          global: global)
    }

    /// Kantendichte je Kachel – hängt nur von der Referenz ab.
    private static func edgeDensities(reference: Sample, tiles: [Tile]) -> [Double] {
        let magnitudes = sobelMagnitudes(reference.luma,
                                         width: reference.width,
                                         height: reference.height)
        return edgeDensities(magnitudes: magnitudes, width: reference.width, tiles: tiles)
    }

    private static func edgeDensities(magnitudes: [Float], width: Int, tiles: [Tile]) -> [Double] {
        tiles.map { tile in
            var edgePixels = 0
            var totalPixels = 0
            for y in tile.y..<(tile.y + tile.height) {
                let row = y * width
                for x in tile.x..<(tile.x + tile.width) {
                    totalPixels += 1
                    if magnitudes[row + x] >= edgeMagnitudeThreshold {
                        edgePixels += 1
                    }
                }
            }
            return Double(edgePixels) / Double(max(1, totalPixels))
        }
    }

    private static func edgeWeightedScore(tiles: [Tile], densities: [Double],
                                          global: Double) -> Double {
        var weightedSum = 0.0
        var weightTotal = 0.0
        for (tile, density) in zip(tiles, densities) where density >= minimumEdgeDensity {
            weightedSum += density * Double(tile.score)
            weightTotal += density
        }
        guard weightTotal > 0 else { return global }
        return weightedSum / weightTotal
    }

    // MARK: Strukturelle Maße (Smart-Anker)

    /// Referenz für wiederholte Strukturmessungen auf einem feinen Raster.
    /// Die Kantendichte je Kachel hängt nur von der Referenz ab und wird
    /// EINMAL bestimmt; ΔE, Text-Score und PSNR braucht der Anker nicht.
    struct StructuralReference {
        let sample: Sample
        fileprivate let densities: [Double]

        init(_ sample: Sample) {
            self.sample = sample
            // Die Kachelaufteilung hängt nur von der Rastergröße ab.
            let windows = [Float](repeating: 0, count: (sample.width / 8) * (sample.height / 8))
            let layout = QualityGates.tileScores(windows: windows, width: sample.width,
                                                 height: sample.height)
            densities = QualityGates.edgeDensities(reference: sample, tiles: layout)
        }
    }

    struct StructuralScores: Equatable, Sendable {
        let globalSSIM: Double
        let p05TileSSIM: Double
        let edgeWeightedScore: Double
    }

    /// Dieselben Definitionen wie `measure` – global, p05, kantengewichtet.
    static func structuralScores(reference: StructuralReference,
                                 candidate: Sample) -> StructuralScores? {
        let ref = reference.sample
        guard ref.width == candidate.width, ref.height == candidate.height,
              ref.width >= 8, ref.height >= 8 else { return nil }
        let windows = windowSSIMs(ref.luma, candidate.luma, width: ref.width, height: ref.height)
        guard !windows.isEmpty else { return nil }
        let global = Double(windows.reduce(Float(0), +) / Float(windows.count))
        let tiles = tileScores(windows: windows, width: ref.width, height: ref.height)
        return StructuralScores(
            globalSSIM: global,
            p05TileSSIM: percentile05(of: tiles.map { Double($0.score) }),
            edgeWeightedScore: edgeWeightedScore(tiles: tiles, densities: reference.densities,
                                                 global: global))
    }

    // MARK: Kanten-Einführung (Ringing/Halos)

    /// Mittlere POSITIVE Kantendifferenz Kandidat − Referenz, normiert auf
    /// 0…1: Kanten, die das Original nicht hat (Ringing, Halos, Mosquito
    /// Noise, Blockiness). Der SSIM-Mittelwert sieht sie nicht, wenn sich
    /// Mittelwerte ausgleichen – genau der dokumentierte blinde Fleck neben
    /// p05/Text-Score. Quelle für `PerceptualScore`.
    static func edgeIntroduction(reference: Sample, candidate: Sample) -> Double? {
        guard reference.width == candidate.width,
              reference.height == candidate.height,
              reference.width >= 3, reference.height >= 3 else { return nil }
        let refMag = sobelMagnitudes(reference.luma,
                                     width: reference.width,
                                     height: reference.height)
        return edgeIntroduction(refMagnitudes: refMag, width: reference.width,
                                height: reference.height, candidate: candidate)
    }

    static func edgeIntroduction(refMagnitudes: [Float], width: Int, height: Int,
                                 candidate: Sample) -> Double? {
        guard width == candidate.width, height == candidate.height,
              width >= 3, height >= 3, !refMagnitudes.isEmpty else { return nil }
        let candMag = sobelMagnitudes(candidate.luma, width: width, height: height)
        let n = refMagnitudes.count
        guard n == candMag.count else { return nil }
        var sum = 0.0
        refMagnitudes.withUnsafeBufferPointer { rp in
            candMag.withUnsafeBufferPointer { cp in
                guard let r = rp.baseAddress, let c = cp.baseAddress else { return }
                for i in 0..<n {
                    let introduced = Double(c[i]) - Double(r[i])
                    if introduced > 0 { sum += introduced }
                }
            }
        }
        return sum / Double(n) / 255.0
    }

    // MARK: Text-Kacheln

    /// Welche Kacheln der Referenz Text tragen – hängt nur von der Referenz ab.
    private static func textTileFlags(reference: Sample, tiles: [Tile]) -> [Bool] {
        let inkThreshold: Float = 128
        let w = reference.width
        return tiles.map { tile in
            var dark = 0
            var transitions = 0
            var minV: Float = 255, maxV: Float = 0
            for y in tile.y..<(tile.y + tile.height) {
                let row = y * w
                for x in tile.x..<(tile.x + tile.width) {
                    let v = reference.luma[row + x]
                    if v < inkThreshold { dark += 1 }
                    if v < minV { minV = v }
                    if v > maxV { maxV = v }
                    if x + 1 < tile.x + tile.width {
                        let right = reference.luma[row + x + 1]
                        if (v < inkThreshold) != (right < inkThreshold) {
                            transitions += 1
                        }
                    }
                    if y + 1 < tile.y + tile.height {
                        let below = reference.luma[row + w + x]
                        if (v < inkThreshold) != (below < inkThreshold) {
                            transitions += 1
                        }
                    }
                }
            }
            let n = tile.width * tile.height
            let darkFraction = Double(dark) / Double(n)
            let transitionDensity = Double(transitions) / Double(2 * n)
            let contrast = maxV - minV
            return darkFraction >= 0.01 && darkFraction <= 0.92
                && transitionDensity >= 0.02 && contrast >= 64
        }
    }

    /// Kacheln mit hohem Schwarz-Weiß-Wechsel und Bimodalität sind Text-
    /// Kacheln. `text_region_score` ist das Minimum ihrer Kachel-SSIMs –
    /// dort darf eine Komprimierung am wenigsten verlieren.
    private static func textRegionScore(reference: Sample,
                                        tiles: [Tile]) -> Double? {
        let flags = textTileFlags(reference: reference, tiles: tiles)
        var minimum: Double?
        for (tile, isText) in zip(tiles, flags) where isText {
            let score = Double(tile.score)
            if minimum == nil || score < minimum! { minimum = score }
        }
        return minimum
    }

    // MARK: ΔE76 und PSNR

    /// Mittlerer ΔE76-Farbfehler auf der Stichprobe (jeder zweite Pixel in
    /// jeder zweiten Zeile – die Stichprobe IST bereits die Verkleinerung).
    /// sRGB → Lab (D65), CIE76-Distanz.
    static func meanDeltaE76(reference: Sample, candidate: Sample) -> Double {
        let rgbaA = reference.rgba
        let rgbaB = candidate.rgba
        let w = reference.width
        let h = reference.height
        var sum = 0.0
        var count = 0
        var y = 0
        while y < h {
            var x = 0
            while x < w {
                let o = (y * w + x) * 4
                let labA = lab(r: rgbaA[o], g: rgbaA[o + 1], b: rgbaA[o + 2])
                let labB = lab(r: rgbaB[o], g: rgbaB[o + 1], b: rgbaB[o + 2])
                let dl = labA.0 - labB.0
                let da = labA.1 - labB.1
                let db = labA.2 - labB.2
                sum += sqrt(dl * dl + da * da + db * db)
                count += 1
                x += 2
            }
            y += 2
        }
        guard count > 0 else { return 0 }
        return sum / Double(count)
    }

    /// Mittleres ΔE76 über das 1 % der Referenzpixel mit der höchsten Chroma
    /// (Masterplan A1). Ein Histogramm über die Chroma (0…255) liefert die
    /// Schwelle in einem Durchgang; gemessen wird jedes Pixel, nicht jedes
    /// zweite wie beim Mittelwert – eine Unterschrift ist schmal.
    ///
    /// Gezählt werden dabei nur farbige Pixel (Chroma ≥ `peakMinimumChroma`):
    /// Ist weniger als 1 % der Fläche farbig – eine Unterschrift auf einer
    /// gerenderten A4-Seite –, füllten sonst fast graue Pixel das Prozent auf
    /// und verdünnten den Farbverlust unter die Grenze (A3-Test).
    ///
    /// Masterplan N26: Dazu kommen Pixel, die in der Referenz grau sind
    /// (Chroma unter `peakMinimumChroma`) und im Kandidaten mindestens die
    /// Schwelle erreichen – neu entstandene Farbe sah die Spitze sonst nie.
    static let peakMinimumChroma = ChromaCensus.strongChroma / 2

    /// Chroma-Schwelle (max − min der RGB-Bytes), ab der ein Referenzpixel
    /// zum farbigsten Prozent zählt; nie unter `peakMinimumChroma`.
    private static func peakChromaThreshold(rgba: [UInt8], pixels: Int) -> Int {
        var histogram = [Int](repeating: 0, count: 256)
        for i in 0..<pixels {
            let o = i * 4
            let r = rgba[o], g = rgba[o + 1], b = rgba[o + 2]
            histogram[Int(max(r, g, b) - min(r, g, b))] += 1
        }
        let wanted = max(1, pixels / 100)
        var threshold = 255
        var covered = 0
        while threshold > peakMinimumChroma {
            covered += histogram[threshold]
            if covered >= wanted { break }
            threshold -= 1
        }
        return threshold
    }

    /// Anteil der Farbe (0…1), der im farbigsten Prozent der Referenz
    /// erhalten bleibt (Masterplan N17) – das Maß der Render-Stichprobe für
    /// „Farbe geht verloren".
    ///
    /// Je Referenzpixel der Auswahl (wie `peakDeltaE76`) zählt, wie weit die
    /// Farbe des Kandidaten in der Farbebene (a/b in CIELAB) von der Referenz
    /// abweicht, bezogen auf deren Farbstärke: 1 − |Δab| / |ab|. Blasser
    /// (gleicher Farbton, halbe Sättigung) ergibt 0,5; grau 0; ein anderer
    /// Farbton zählt ebenfalls als Verlust. Gewertet wird der beste Treffer
    /// in der 3×3-Umgebung, damit ein um einen Pixel versetzter oder weicher
    /// gewordener Strich nicht als Verlust zählt. Gemittelt wird nach
    /// Farbstärke gewichtet: Satte Tinte zählt, schwaches Farbrauschen
    /// daneben kaum.
    ///
    /// Warum nicht ΔE: ΔE misst auch Helligkeit und ist absolut. Gemessen
    /// 19.11. auf dem 110-DPI-Raster: dünne satte Tinte, verkleinert und als
    /// JPEG – sichtbar blau, nur blasser – kam auf ΔE 36 (Erhalt 0,51); ein
    /// echter farbiger Handschrift-Scan, komplett grau gemacht, nur auf
    /// ΔE 20 (Erhalt 0,00). Keine ΔE-Grenze trennt das.
    ///
    /// nil, wenn es nichts Farbiges zu messen gibt oder die Raster nicht
    /// zusammenpassen.
    static func peakChromaRetention(reference: Sample, candidate: Sample) -> Double? {
        let w = reference.width, h = reference.height
        let pixels = w * h
        guard pixels > 0, candidate.width == w, candidate.height == h,
              reference.rgba.count >= pixels * 4, candidate.rgba.count >= pixels * 4 else { return nil }
        let rgbaA = reference.rgba
        let rgbaB = candidate.rgba
        let threshold = peakChromaThreshold(rgba: rgbaA, pixels: pixels)
        var kept = 0.0
        var total = 0.0
        for y in 0..<h {
            for x in 0..<w {
                let o = (y * w + x) * 4
                let r = rgbaA[o], g = rgbaA[o + 1], b = rgbaA[o + 2]
                guard Int(max(r, g, b) - min(r, g, b)) >= threshold else { continue }
                let labA = lab(r: r, g: g, b: b)
                let energy = labA.1 * labA.1 + labA.2 * labA.2
                guard energy > 0 else { continue }
                let strength = energy.squareRoot()
                var best = 0.0
                for ny in max(0, y - 1)...min(h - 1, y + 1) {
                    for nx in max(0, x - 1)...min(w - 1, x + 1) {
                        let n = (ny * w + nx) * 4
                        let labB = lab(r: rgbaB[n], g: rgbaB[n + 1], b: rgbaB[n + 2])
                        let da = labA.1 - labB.1, db = labA.2 - labB.2
                        best = max(best, 1 - (da * da + db * db).squareRoot() / strength)
                    }
                }
                kept += best * energy
                total += energy
            }
        }
        return total > 0 ? kept / total : nil
    }

    static func peakDeltaE76(reference: Sample, candidate: Sample) -> Double {
        let rgbaA = reference.rgba
        let rgbaB = candidate.rgba
        let pixels = reference.width * reference.height
        guard pixels > 0, rgbaA.count >= pixels * 4, rgbaB.count >= pixels * 4 else { return 0 }
        let threshold = peakChromaThreshold(rgba: rgbaA, pixels: pixels)
        var sum = 0.0
        var count = 0
        for i in 0..<pixels {
            let o = i * 4
            let r = rgbaA[o], g = rgbaA[o + 1], b = rgbaA[o + 2]
            let rb = rgbaB[o], gb = rgbaB[o + 1], bb = rgbaB[o + 2]
            let sourceChroma = Int(max(r, g, b) - min(r, g, b))
            let candidateChroma = Int(max(rb, gb, bb) - min(rb, gb, bb))
            // N26/N32: Auch Farbe, die erst im Kandidaten entsteht – Schwarz oder
            // Grau, das eine Farbmaske umgefärbt hat –, zählt zur Spitze.
            // Mindest-Sprung `peakMinimumChroma`, damit leichtes JPEG-Rauschen
            // auf cremefarbenem Papier (Chroma 19 → 20) die Spitze nicht verdünnt.
            let addedColor = sourceChroma < peakMinimumChroma
                && candidateChroma >= threshold
                && candidateChroma - sourceChroma >= peakMinimumChroma
            guard sourceChroma >= threshold || addedColor else { continue }
            let labA = lab(r: r, g: g, b: b)
            let labB = lab(r: rb, g: gb, b: bb)
            let dl = labA.0 - labB.0, da = labA.1 - labB.1, db = labA.2 - labB.2
            sum += sqrt(dl * dl + da * da + db * db)
            count += 1
        }
        return count > 0 ? sum / Double(count) : 0
    }

    /// Baut den Referenz-Farbcache EINMAL pro Bild für alle JPEG-Kandidaten.
    private static func buildColorReferenceCache(for reference: Sample) -> ColorReferenceCache {
        let w = reference.width, h = reference.height
        let pixels = w * h
        let rgbaA = reference.rgba
        var histogram = [Int](repeating: 0, count: 256)
        var sourceChroma = [UInt8](repeating: 0, count: pixels)
        rgbaA.withUnsafeBufferPointer { rp in
            sourceChroma.withUnsafeMutableBufferPointer { cp in
                guard let base = rp.baseAddress, let cBase = cp.baseAddress else { return }
                for i in 0..<pixels {
                    let o = i &* 4
                    let r = base[o], g = base[o &+ 1], b = base[o &+ 2]
                    let c = max(r, max(g, b)) &- min(r, min(g, b))
                    cBase[i] = c
                    histogram[Int(c)] &+= 1
                }
            }
        }
        let wanted = max(1, pixels / 100)
        var threshold = 255
        var covered = 0
        while threshold > peakMinimumChroma {
            covered += histogram[threshold]
            if covered >= wanted { break }
            threshold -= 1
        }
        var meanLabs: [(Double, Double, Double)] = []
        meanLabs.reserveCapacity(((w + 1) / 2) * ((h + 1) / 2))
        var peakPixels: [ColorReferenceCache.PeakPixel] = []
        peakPixels.reserveCapacity(max(64, covered))
        rgbaA.withUnsafeBufferPointer { rp in
            sourceChroma.withUnsafeBufferPointer { cp in
                guard let base = rp.baseAddress, let cBase = cp.baseAddress else { return }
                var y = 0
                while y < h {
                    var x = 0
                    while x < w {
                        let o = (y &* w &+ x) &* 4
                        meanLabs.append(lab(r: base[o], g: base[o &+ 1], b: base[o &+ 2]))
                        x &+= 2
                    }
                    y &+= 2
                }
                for y in 0..<h {
                    let row = y &* w
                    for x in 0..<w {
                        let i = row &+ x
                        guard Int(cBase[i]) >= threshold else { continue }
                        let o = i &* 4
                        let l = lab(r: base[o], g: base[o &+ 1], b: base[o &+ 2])
                        let energy = l.1 * l.1 + l.2 * l.2
                        peakPixels.append(.init(
                            x: x, y: y, index: i,
                            l: l.0, a: l.1, b: l.2,
                            energy: energy, strength: energy.squareRoot()))
                    }
                }
            }
        }
        return ColorReferenceCache(peakThreshold: threshold,
                                   meanLabs: meanLabs,
                                   peakPixels: peakPixels,
                                   sourceChroma: sourceChroma)
    }

    private static func meanDeltaE76(reference: Sample, candidate: Sample,
                                     cache: ColorReferenceCache) -> Double {
        let w = reference.width, h = reference.height
        let labs = cache.meanLabs
        var sum = 0.0
        var idx = 0
        candidate.rgba.withUnsafeBufferPointer { bp in
            guard let base = bp.baseAddress else { return }
            var y = 0
            while y < h {
                var x = 0
                while x < w {
                    let o = (y &* w &+ x) &* 4
                    let labA = labs[idx]
                    let labB = lab(r: base[o], g: base[o &+ 1], b: base[o &+ 2])
                    let dl = labA.0 - labB.0
                    let da = labA.1 - labB.1
                    let db = labA.2 - labB.2
                    sum += (dl * dl + da * da + db * db).squareRoot()
                    idx &+= 1
                    x &+= 2
                }
                y &+= 2
            }
        }
        guard idx > 0 else { return 0 }
        return sum / Double(idx)
    }

    private static func peakDeltaE76(reference: Sample, candidate: Sample,
                                     cache: ColorReferenceCache) -> Double {
        let pixels = reference.width * reference.height
        guard pixels > 0, reference.rgba.count >= pixels * 4,
              candidate.rgba.count >= pixels * 4 else { return 0 }
        let threshold = cache.peakThreshold
        var sum = 0.0
        var count = 0
        reference.rgba.withUnsafeBufferPointer { ap in
            candidate.rgba.withUnsafeBufferPointer { bp in
                cache.sourceChroma.withUnsafeBufferPointer { cp in
                    guard let aBase = ap.baseAddress,
                          let bBase = bp.baseAddress,
                          let cBase = cp.baseAddress else { return }
                    for p in cache.peakPixels {
                        let o = p.index &* 4
                        let labB = lab(r: bBase[o], g: bBase[o &+ 1], b: bBase[o &+ 2])
                        let dl = p.l - labB.0, da = p.a - labB.1, db = p.b - labB.2
                        sum += (dl * dl + da * da + db * db).squareRoot()
                        count &+= 1
                    }
                    // N26/N32: Neu entstandene Farbe im Kandidaten ebenfalls prüfen.
                    for i in 0..<pixels {
                        let sc = Int(cBase[i])
                        guard sc < peakMinimumChroma else { continue }
                        let o = i &* 4
                        let rb = bBase[o], gb = bBase[o &+ 1], bb = bBase[o &+ 2]
                        let cc = Int(max(rb, max(gb, bb)) &- min(rb, min(gb, bb)))
                        guard cc >= threshold, cc - sc >= peakMinimumChroma else { continue }
                        let labA = lab(r: aBase[o], g: aBase[o &+ 1], b: aBase[o &+ 2])
                        let labB = lab(r: rb, g: gb, b: bb)
                        let dl = labA.0 - labB.0, da = labA.1 - labB.1, db = labA.2 - labB.2
                        sum += (dl * dl + da * da + db * db).squareRoot()
                        count &+= 1
                    }
                }
            }
        }
        return count > 0 ? sum / Double(count) : 0
    }

    private static func peakChromaRetention(reference: Sample, candidate: Sample,
                                            cache: ColorReferenceCache) -> Double? {
        let w = reference.width, h = reference.height
        let pixels = w * h
        guard pixels > 0, candidate.width == w, candidate.height == h,
              candidate.rgba.count >= pixels * 4 else { return nil }
        var kept = 0.0
        var total = 0.0
        candidate.rgba.withUnsafeBufferPointer { bp in
            guard let bBase = bp.baseAddress else { return }
            for p in cache.peakPixels {
                guard p.energy > 0 else { continue }
                var best = 0.0
                let y0 = max(0, p.y - 1), y1 = min(h - 1, p.y + 1)
                let x0 = max(0, p.x - 1), x1 = min(w - 1, p.x + 1)
                for ny in y0...y1 {
                    let row = ny &* w
                    for nx in x0...x1 {
                        let n = (row &+ nx) &* 4
                        let labB = lab(r: bBase[n], g: bBase[n &+ 1], b: bBase[n &+ 2])
                        let da = p.a - labB.1, db = p.b - labB.2
                        let score = 1 - (da * da + db * db).squareRoot() / p.strength
                        if score > best { best = score }
                    }
                }
                kept += best * p.energy
                total += p.energy
            }
        }
        return total > 0 ? kept / total : nil
    }

    /// 256-Werte-LUT für sRGB → Linear (spart 3× `pow(..., 2.4)` pro Pixel).
    private static let sRGBToLinear: [Double] = (0..<256).map { v in
        let c = Double(v) / 255.0
        return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4)
    }

    /// sRGB-Byte-Tripel → CIELAB (D65, 2°).
    private static func lab(r: UInt8, g: UInt8, b: UInt8) -> (Double, Double, Double) {
        let rl = sRGBToLinear[Int(r)]
        let gl = sRGBToLinear[Int(g)]
        let bl = sRGBToLinear[Int(b)]
        var x = (0.4124564 * rl + 0.3575761 * gl + 0.1804375 * bl) / 0.95047
        var y = 0.2126729 * rl + 0.7151522 * gl + 0.0721750 * bl
        var z = (0.0193339 * rl + 0.1191920 * gl + 0.9503041 * bl) / 1.08883

        x = labF(x); y = labF(y); z = labF(z)
        return (116 * y - 16, 500 * (x - y), 200 * (y - z))
    }

    private static func labF(_ t: Double) -> Double {
        // Epsilon/Kappa der CIE-Definition (`cbrt` ist ~6× schneller als `pow(_, 1/3)`).
        t > 0.008856 ? cbrt(t) : (7.787 * t) + (16.0 / 116.0)
    }

    /// PSNR auf der Luminanz-Stichprobe (Debug-Metrik). Identische Bilder
    /// werden bei 96 dB gekappt.
    static func psnr(reference a: [Float], candidate b: [Float]) -> Double {
        guard a.count == b.count, !a.isEmpty else { return 0 }
        var sumSq: Float = 0
        vDSP_distancesq(a, 1, b, 1, &sumSq, vDSP_Length(a.count))
        let mse = Double(sumSq) / Double(a.count)
        guard mse > 0 else { return 96.0 }
        return min(96.0, 10 * log10(255 * 255 / mse))
    }

    // MARK: Urteil

    /// Wendet die Grenzwerte an. Jede Metrik wird gegen ihre eigene Grenze
    /// geprüft (äquivalent zu Q = min(...) gegen die Zellgrenzen, aber mit
    /// Begründung, WELCHE Metrik gerissen ist). ΔE wird außer bei gesetzter
    /// Grenze zusätzlich nur auf Farbbildern angewendet.
    static func qualityVerdict(policy: QualityGatePolicy,
                               measurement: QualityGateMeasurement) -> QualityGateVerdict {
        var violated: [QualityGateMetric] = []
        if let limit = policy.globalSSIM, measurement.globalSSIM < limit {
            violated.append(.globalSSIM)
        }
        if measurement.p05TileSSIM < policy.p05TileSSIM {
            violated.append(.p05TileSSIM)
        }
        if measurement.edgeWeightedScore < policy.edgeWeightedScore {
            violated.append(.edgeWeightedScore)
        }
        if let limit = policy.textRegionScore,
           let text = measurement.textRegionScore, text < limit {
            violated.append(.textRegionScore)
        }
        if let limit = policy.maxDeltaE76,
           measurement.isColor, let deltaE = measurement.meanDeltaE76,
           deltaE > limit {
            violated.append(.deltaE76)
        }
        // N19: Eine überschrittene Farbspitze zählt nur als Verlust, wenn
        // die Farbe auch wirklich fehlt. Ohne messbaren Farberhalt gilt die
        // Spitze allein – wie vor N19.
        if let limit = policy.maxPeakDeltaE76,
           measurement.isColor, let peak = measurement.peakDeltaE76,
           peak > limit,
           (measurement.peakChromaRetention ?? 0) < policy.minPeakChromaRetention {
            violated.append(.peakDeltaE76)
        }
        if let limit = policy.worstTileSSIM,
           measurement.worstTileSSIM == nil
            || (measurement.worstTileSSIM ?? -.infinity) < limit {
            violated.append(.worstTileSSIM)
        }
        if let limit = policy.worstEdgeTileSSIM,
           let worstEdge = measurement.worstEdgeTileSSIM, worstEdge < limit {
            violated.append(.worstEdgeTileSSIM)
        }
        return violated.isEmpty ? .pass : .fail(violated)
    }

    static func qualityVerdict(preset: QualityGatePreset,
                               imageClass: QualityGateClass,
                               measurement: QualityGateMeasurement) -> QualityGateVerdict {
        qualityVerdict(policy: .policy(preset: preset, imageClass: imageClass),
                       measurement: measurement)
    }
}

// MARK: - Kachel-Layout

extension QualityGates {

    /// Eine Kachel der Stichprobe: Ausschnitt plus aggregierter SSIM-Score.
    struct Tile {
        let x: Int
        let y: Int
        let width: Int
        let height: Int
        let score: Float
    }

    /// Kacheln mit Position – die kantengewichtete und die Text-Bewertung
    /// brauchen den Ausschnitt, nicht nur den Score.
    private static func tileScores(windows: [Float], width: Int, height: Int)
        -> [Tile] {
        let window = 8
        let windowsX = width / window
        let tileW = max(window, width / tileGrid)
        let tileH = max(window, height / tileGrid)
        var tiles: [Tile] = []

        var tileY = 0
        while tileY < height {
            let clipH = min(tileH, height - tileY)
            var tileX = 0
            while tileX < width {
                let clipW = min(tileW, width - tileX)
                var sum: Float = 0
                var count = 0
                var wy = tileY
                while wy + window <= tileY + clipH {
                    var wx = tileX
                    while wx + window <= tileX + clipW {
                        let index = (wy / window) * windowsX + (wx / window)
                        if index >= 0, index < windows.count {
                            sum += windows[index]
                            count += 1
                        }
                        wx += window
                    }
                    wy += window
                }
                if count > 0 {
                    tiles.append(Tile(x: tileX, y: tileY, width: clipW,
                                      height: clipH, score: sum / Float(count)))
                }
                tileX += clipW
            }
            tileY += clipH
        }
        return tiles
    }
}
