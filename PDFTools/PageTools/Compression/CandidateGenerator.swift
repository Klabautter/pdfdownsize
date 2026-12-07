import Foundation
import CoreGraphics

// MARK: - Masterplan §9 – Candidate Generator
//
// Erzeugt pro Bildressource EIN CandidateSet:
//
//   • KEEP ist immer Candidate 0 (§9.1) – bytes = Original, Verzerrung 0,
//     Laufzeit 0.
//   • JPEG-Kandidaten (photo, aggressive Graphics, JPX-Input) entstehen über
//     die BESTEHENDE Encode-Kette (ImageResampler/JPEGEncoder/QualityGates)
//     mit Bracketed Quality Search (§9.3) je Auflösungsstufe (§9.4).
//   • Flate-Kandidat (graphics/screenshot/lineArt/chart) = der bestehende
//     lossless-Resize+Predictor-Pfad als Kandidat (§9.5); scheitert die
//     verlustfreie Familie komplett am Never-Grow, tritt der §9.5-Fallback
//     an: JPEG nur bei klarem Größenhebel (≤ 50 %) und hinter den
//     Graphics-Gates – gescanntes Kartenmaterial bleibt sonst in voller
//     Größe stehen.
//   • Exact-Palette-Kandidat (§9.6, V2-3b): nur in der Screenshot-/LineArt-/
//     Chart-Sicht (die Legacy-Grafiksicht mappt auf screenshot); Palette und
//     Indizes werden bitgenau gegen die Zielpixel verifiziert, bevor der
//     Kandidat in den Race geht. Er konkurriert dort mit KEEP und Flate –
//     der kleinste gewinnt (Planner-Wahl).
//   • Bilevel (§9.7), CMYK (§9.8) und JPX-Input (§9.9) rufen die bestehenden
//     Race-/Pfadfunktionen auf und drücken ihr Ergebnis in Setform.
//
// Budget (§9.2): max 10 ernsthafte Kandidaten je Bild (KEEP eingerechnet).
// Verteilung: erst die Auflösungsstufen (native → feiner → Ziel → gröber),
// je Stufe ein Bracketed-Search-Fenster (max 5 Evaluierungen); nur PASS-
// Stufen werden Kandidaten. Gleichstände: KEEP gewinnt.
//
// Phase-A-Übersetzung (§5.8): Jeder Kandidat trägt die bestehende
// ImageCompressionAction, in die er übersetzt wird. Der Planner wählt den
// kleinsten Kandidaten und hängt DIESE Aktion in den Plan – der Executor
// läuft unverändert weiter.

// MARK: - §9.3 Bracketed Quality Search

/// Eine gemessene Qualitätsstufe (Encode + Dekodieren + Gate).
struct JPEGSearchRung {
    let quality: Double
    let data: Data
    let measurement: QualityGateMeasurement?
    /// Perzeptueller Score (nil ohne Messung); Quelle des
    /// Katastrophen-AND-Gates (§10.3-Familie).
    let perceptualScore: Double?
    /// Gate-Ergebnis; `true` ohne Gate (feste Qualität, Kleinbild-Ausnahme).
    let passed: Bool
    let runtimeMs: Double

    /// Expliziter Initialisierer: Der Score kommt als optionales Suffix –
    /// bestehende Aufrufe (Tests) kompilieren unverändert.
    init(quality: Double, data: Data,
         measurement: QualityGateMeasurement?,
         perceptualScore: Double? = nil,
         passed: Bool, runtimeMs: Double) {
        self.quality = quality
        self.data = data
        self.measurement = measurement
        self.perceptualScore = perceptualScore
        self.passed = passed
        self.runtimeMs = runtimeMs
    }
}

/// Bracketed Quality Search (§9.3): qHigh → Gate? → qLow → halbieren,
/// Stopp bei Δq ≤ 0.02 oder max. Evaluierungen. Quality-Metriken sind nicht
/// garantiert monoton – deshalb erfolgt die FINALE Wahl immer über die
/// tatsächlich gemessenen Stufen (`winner(in:)`), nie über die Bisektion.
enum BracketedJPEGSearch {

    static let maxEvaluations = 5
    static let minimumInterval = 0.02

    enum Policy {
        /// Feste Qualität ohne Gate (Custom) bzw. Kleinbild-Ausnahme.
        case ungated(quality: Double)
        /// Bracketed Search mit Preset-Multi-Gate.
        case bracketed(qLow: Double, qHigh: Double,
                       gate: QualityGatePolicy,
                       imageClass: QualityGateClass,
                       minimumSSIM: Double)
    }

    /// Fährt die Suche mit einem INJIZIERTEN Evaluierer – Testseam für
    /// deterministische (auch nicht-monotone) Metrikverläufe.
    static func run(policy: Policy, preferMidpoint: Bool = false,
                    evaluate: (Double) -> JPEGSearchRung?) -> [JPEGSearchRung] {
        var measured: [JPEGSearchRung] = []
        var evaluations = 0
        let evaluationLimit = maxEvaluations
        var attempted = Set<UInt64>()

        func evaluateCounted(_ q: Double) -> JPEGSearchRung? {
            if attempted.contains(q.bitPattern) {
                return measured.first { $0.quality == q }
            }
            guard evaluations < evaluationLimit else { return nil }
            guard let rung = evaluate(q) else { return nil }  // Encode-Fehler
            attempted.insert(q.bitPattern)
            evaluations += 1
            measured.append(rung)
            return rung
        }

        switch policy {
        case .ungated(let quality):
            _ = evaluateCounted(quality)
            return measured

        case .bracketed(let low, let high, _, _, _):
            let qLow = min(low, high)
            let qHigh = max(low, high)

            if preferMidpoint, qHigh - qLow > minimumInterval {
                let midpoint = (qLow + qHigh) / 2
                let seed = evaluateCounted(midpoint)
                if let seed, seed.passed,
                   (seed.perceptualScore ?? 0) <= PerceptualScore.catastrophicLimit {
                    // Anchor quality passed safely: qHigh cannot improve the
                    // normal size frontier. Search [qLow, midpoint] with the
                    // same grid points as the original search (0.675, 0.7125),
                    // checking qLow if the lower half passes.
                    var lower = qLow
                    var upper = midpoint
                    let firstLowerMid = (lower + upper) / 2
                    if (upper - lower) > minimumInterval,
                       let r1 = evaluateCounted(firstLowerMid) {
                        if r1.passed {
                            upper = firstLowerMid
                            if evaluateCounted(qLow)?.passed == true { return measured }
                            while evaluations < evaluationLimit,
                                  (upper - lower) > minimumInterval {
                                let mid = (lower + upper) / 2
                                guard let midRung = evaluateCounted(mid) else { break }
                                if midRung.passed { upper = mid } else { lower = mid }
                            }
                        } else {
                            lower = firstLowerMid
                            if (upper - lower) > minimumInterval {
                                _ = evaluateCounted((lower + upper) / 2)
                            }
                        }
                    }
                    return measured
                }

                // Seed failed or was perceptually unsafe: fall back to qHigh.
                guard let highRung = evaluateCounted(qHigh), highRung.passed else {
                    return measured
                }
                if let seed, !seed.passed {
                    // Midpoint already failed the gate; bisect [midpoint, qHigh].
                    var lower = midpoint
                    var upper = qHigh
                    while evaluations < evaluationLimit,
                          (upper - lower) > minimumInterval {
                        let mid = (lower + upper) / 2
                        guard let midRung = evaluateCounted(mid) else { break }
                        if midRung.passed { upper = mid } else { lower = mid }
                    }
                    return measured
                }
            } else {
                // 1./2. qHigh kodieren – hält es das Gate nicht, entsteht für
                // diese Auflösung kein verlustbehafteter Kandidat (§9.3).
                guard let highRung = evaluateCounted(qHigh), highRung.passed else {
                    return measured
                }
            }
            guard qHigh > qLow else { return measured }

            // 3./4. qLow – hält es, ist es der Frontier-Kandidat (2 Eval.).
            if evaluateCounted(qLow)?.passed == true { return measured }

            // 5.–7. Intervall halbieren; Stopp bei Δq ≤ 0.02 oder Budget.
            var lower = qLow        // gescheitert (oder nicht evaluiert)
            var upper = qHigh       // bestanden
            while evaluations < evaluationLimit, (upper - lower) > minimumInterval {
                let mid = (lower + upper) / 2
                guard let midRung = evaluateCounted(mid) else { break }
                if midRung.passed { upper = mid } else { lower = mid }
            }
            return measured
        }
    }

    /// Fährt die Suche gegen eine echte Referenz – über die bestehende
    /// Encode-Kette (ImageResampler.encodeJPEG → decodeJPEG → QualityGates).
    /// V2-Maps-Perf: Der qualitätsunabhängige Pixelbuffer der Referenz wird
    /// EINMAL je Stufe vorbereitet und je Quality-Rung wiederverwendet
    /// (`JPEGEncoder.preparePixels`) – Byteidentität bleibt gewahrt, denn
    /// dieselben Pixel gehen in denselben Shim.
    static func run(reference: CGImage, grayscale: Bool, backend: JPEGBackend,
                    policy: Policy,
                    sourceSample: QualityGates.Sample? = nil,
                    anchorCheck: AnchorCheck? = nil,
                    reuseTargetAnchor: Bool = false,
                    perceptualLimitIsGate: Bool = false) -> [JPEGSearchRung] {
        let evaluator = makeEvaluator(reference: reference, sourceSample: sourceSample)
        let prepared = JPEGEncoder.preparePixels(reference)
        // Zweistufige MozJPEG-Suche (v1.2): Ab 0,5 MP dominiert MozJPEG-Trellis
        // die Laufzeit. Die Bisektion fährt schnelle Basis-Scans mit identischen
        // Robidoux-Tabellen (`.fastSearch`, ~10× schneller); nur der gefundene
        // Gewinner wird mit vollem Trellis + Progressive endkodiert und echt
        // gegen Gate + Anker verifiziert. Unter 0,5 MP ist der direkte Volllauf
        // schneller und vermeidet knappe Bisektionsabweichungen an Kleingrafiken.
        let useFastSearch: Bool = {
            guard backend == .mozjpeg, prepared != nil,
                  case .bracketed(let low, let high, _, _, _) = policy else { return false }
            let span = max(low, high) - min(low, high)
            guard span > 0 else { return false }
            // Wide ladders (Smart/Small, span >= 0.15) benefit from fastSearch
            // down to 128x128; narrow ladders (Quality) keep the 0.5 MP cutoff.
            let minPixels = span >= 0.15 ? 16_384 : 500_000
            return reference.width * reference.height >= minPixels
        }()
        let evaluateWithMode: @Sendable (Double, JPEGEncoder.MozjpegMode) -> JPEGSearchRung? = { quality, mode in
            let start = ContinuousClock.now
            // Reuse only in the FULL pass. Mixing full-trellis anchor bytes
            // with fastSearch proxy bytes changes the winning quality and
            // can make a lower-resolution rung displace a sharper one.
            let cachedAnchor = mode == .full && reuseTargetAnchor
                && quality == QualityGatePolicy.smartAnchorQuality ? anchorCheck : nil
            guard let (data, decoded, comparison) = encodeAndCompare(
                reference, quality: quality, backend: backend,
                prepared: prepared, evaluator: evaluator,
                mozjpegMode: mode, cachedAnchor: cachedAnchor) else { return nil }
            let evaluated = comparison.map { evaluator.measureWithEdgeIntroduction(candidate: $0) }
            let measurement = evaluated?.measurement
            let edgeIntro = evaluated?.edgeIntroduction
            let perceptual = measurement.map {
                PerceptualScore.score(measurement: $0,
                                      edgeIntroduction: edgeIntro)
            }
            var passed: Bool
            switch policy {
            case .ungated:
                passed = true
            case .bracketed(_, _, let gate, _, _):
                if let measurement {
                    if case .pass = QualityGates.qualityVerdict(policy: gate,
                                                                measurement: measurement) {
                        passed = true
                    } else {
                        passed = false
                    }
                } else {
                    passed = false
                }
            }
            if passed, perceptualLimitIsGate,
               (perceptual ?? 0) > PerceptualScore.catastrophicLimit {
                passed = false
            }
            // The cached anchor image always admits itself (ΔSSIM = 0 >= -tolerance).
            if passed, cachedAnchor == nil, let anchorCheck {
                passed = anchorCheck.admits(decoded)
            }
            return JPEGSearchRung(quality: quality, data: data,
                                  measurement: measurement,
                                  perceptualScore: perceptual,
                                  passed: passed,
                                  runtimeMs: stageMs(since: start))
        }

        let evaluateOne: @Sendable (Double) -> JPEGSearchRung? = { quality in
            evaluateWithMode(quality, useFastSearch ? .fastSearch : .full)
        }

        // Vorausrechnen (2026-10-13): Die Suche fragt ihre Qualitätsstufen
        // nacheinander ab. Sind Kerne frei (`ParallelWork.Slots`), werden
        // die Stufen, die sie als Nächstes brauchen KANN, gleichzeitig
        // gerechnet und bereitgelegt.
        guard case .bracketed(let low, let high, _, _, _) = policy,
              max(low, high) > min(low, high) else {
            return run(policy: policy, evaluate: evaluateOne)
        }
        let qLow = min(low, high), qHigh = max(low, high)
        // Only the exact Smart target raster can reuse the anchor. Other
        // presets and resolution rungs retain their original search.
        let preferMidpoint = reuseTargetAnchor && anchorCheck != nil
            && (qLow + qHigh) / 2 == QualityGatePolicy.smartAnchorQuality
        var ready: [UInt64: JPEGSearchRung?] = [:]
        func precompute(_ qualities: [Double]) {
            let missing = qualities.filter { ready[$0.bitPattern] == nil }
            guard missing.count > 1, ParallelWork.Slots.tryReserve(missing.count - 1) else { return }
            defer { ParallelWork.Slots.release(missing.count - 1) }
            let results = ParallelWork.map(count: missing.count, limit: missing.count) {
                evaluateOne(missing[$0])
            }
            for (quality, result) in zip(missing, results) { ready[quality.bitPattern] = result }
        }
        let firstMid = (qLow + qHigh) / 2
        // Stage 4 (Z4): Auch der Smart-Anker-Pfad (`preferMidpoint`) rechnet
        // die Stufen voraus, die die Suche als Nächstes fragen KANN – je nach
        // Ausgang der aktuellen Stufe genau eine davon. Die Ausdrücke sind
        // dieselben wie in `run(policy:preferMidpoint:evaluate:)`, die Werte
        // also bitgleich; jede Stufe ist eine reine Funktion ihrer Qualität.
        // Welche Stufen die Suche abfragt und in welcher Reihenfolge, ändert
        // sich dadurch nicht – nur, wann sie gerechnet werden. Freie Kerne
        // vergibt `ParallelWork.Slots` (bei vielen Bildern: keine Spekulation).
        let firstLowerMid = (qLow + firstMid) / 2
        let searchStart = ContinuousClock.now
        let searched = run(policy: policy, preferMidpoint: preferMidpoint) { quality in
            if ready[quality.bitPattern] == nil {
                if !preferMidpoint {
                    if quality == qHigh {
                        precompute([qHigh, qLow])
                    } else if quality == firstMid, (qHigh - qLow) > minimumInterval {
                        // Erste Halbierung samt beider möglichen Folgestufen.
                        precompute([firstMid, (qLow + firstMid) / 2, (firstMid + qHigh) / 2])
                    }
                } else if (qHigh - qLow) > minimumInterval {
                    if quality == firstMid {
                        // Anker hält → untere Halbierung; scheitert er → qHigh.
                        precompute([firstMid, firstLowerMid, qHigh])
                    } else if quality == firstLowerMid, (firstMid - qLow) > minimumInterval {
                        // Hält sie → qLow; sonst die Mitte von [firstLowerMid, firstMid].
                        precompute([firstLowerMid, qLow, (firstLowerMid + firstMid) / 2])
                    } else if quality == qHigh {
                        // Anker gescheitert: qHigh, danach Mitte von [firstMid, qHigh].
                        precompute([qHigh, (firstMid + qHigh) / 2])
                    }
                }
            }
            if let known = ready[quality.bitPattern] { return known }
            return evaluateOne(quality)
        }
        SpeedTrace.mark("ladder.searchCum", since: searchStart)
        guard useFastSearch else { return searched }
        let finalizeStart = ContinuousClock.now
        defer { SpeedTrace.mark("ladder.finalizeCum", since: finalizeStart) }
        // Gewinner mit vollem Trellis + Progressive kodieren und echt am Gate
        // prüfen. Scheitert ein knapper Grenzfall unter Trellis, nähern wir uns
        // gezielt in kleinen Schritten (+0,015, Mittelpunkt, qHigh) statt direkt
        // auf qHigh zu springen – so bleibt die Dateigröße auf v1.1.0-Niveau.
        let safePassed = searched.filter {
            $0.passed && ($0.perceptualScore ?? 0) <= PerceptualScore.catastrophicLimit
        }
        guard let bestFast = winner(in: safePassed) ?? winner(in: searched) else {
            return searched
        }
        let needsSafeScore = !safePassed.isEmpty
        func isAcceptable(_ rung: JPEGSearchRung) -> Bool {
            rung.passed && (!needsSafeScore || (rung.perceptualScore ?? 0) <= PerceptualScore.catastrophicLimit)
        }
        let failedSearched = searched.filter { !$0.passed }
        var finalized: [JPEGSearchRung] = []
        // Stage 4 (Z4): Die Finalstufen (bestFast, +0,015, Mitte, qHigh) stehen
        // VOR dem ersten Encode fest – keine hängt vom Ergebnis einer anderen ab
        // (`finalizeQualities`). Sind Kerne frei, laufen sie gleichzeitig; die
        // Auswahl unten geht sie in DERSELBEN Reihenfolge durch und hört bei
        // der ersten annehmbaren auf. Ergebnis und Rückgabeliste sind damit
        // identisch mit dem seriellen Lauf; ohne freie Kerne bleibt es seriell.
        var full: [UInt64: JPEGSearchRung?] = [:]
        let finalQualities = finalizeQualities(bestFast: bestFast.quality, qHigh: qHigh)
        if finalQualities.count > 1,
           ParallelWork.Slots.tryReserve(finalQualities.count - 1) {
            defer { ParallelWork.Slots.release(finalQualities.count - 1) }
            let results = ParallelWork.map(count: finalQualities.count,
                                           limit: finalQualities.count) {
                evaluateWithMode(finalQualities[$0], .full)
            }
            for (quality, result) in zip(finalQualities, results) { full[quality.bitPattern] = result }
        }
        func evaluateFull(_ quality: Double) -> JPEGSearchRung? {
            if let known = full[quality.bitPattern] { return known }
            return evaluateWithMode(quality, .full)
        }
        if let finalWinner = evaluateFull(bestFast.quality) {
            finalized.append(finalWinner)
            if isAcceptable(finalWinner) { return failedSearched + finalized }
        }
        var probeQ = min(qHigh, bestFast.quality + 0.015)
        if probeQ > bestFast.quality + 0.001,
           let step1 = evaluateFull(probeQ) {
            finalized.append(step1)
            if isAcceptable(step1) { return failedSearched + finalized }
        }
        // Preserve the established full-pass fallback grid. Inserting the
        // cached q75 anchor here changes the rate/distortion frontier (p22
        // LSUN-Church regression), even though it passes the anchor itself.
        let midQ = (probeQ + qHigh) / 2
        if midQ > probeQ + 0.005, midQ < qHigh - 0.005,
           let step2 = evaluateFull(midQ) {
            finalized.append(step2)
            if isAcceptable(step2) { return failedSearched + finalized }
            probeQ = midQ
        }
        if qHigh > probeQ + 0.001,
           let top = evaluateFull(qHigh) {
            finalized.append(top)
        }
        return failedSearched + finalized
    }

    /// Stage 4 (Z4) – die Qualitäten, die die Finalisierung höchstens fragt,
    /// in ihrer Reihenfolge: bestFast, +0,015 (bis qHigh), die Mitte bis qHigh
    /// und qHigh selbst. Dieselben Bedingungen und Ausdrücke wie die serielle
    /// Kette in `run(reference:…)`: Ob die Mittelstufe gerechnet wurde, ändert
    /// die qHigh-Bedingung nicht (die Mitte liegt mindestens 0,005 unter qHigh).
    static func finalizeQualities(bestFast: Double, qHigh: Double) -> [Double] {
        var qualities = [bestFast]
        let probeQ = min(qHigh, bestFast + 0.015)
        if probeQ > bestFast + 0.001 { qualities.append(probeQ) }
        let midQ = (probeQ + qHigh) / 2
        var lastProbe = probeQ
        if midQ > probeQ + 0.005, midQ < qHigh - 0.005 {
            qualities.append(midQ)
            lastProbe = midQ
        }
        if qHigh > lastProbe + 0.001 { qualities.append(qHigh) }
        return qualities
    }

    /// Smart-Anker (Vertrag 2026-09-29): Jede Stufe muss bei normaler
    /// Ansicht mindestens so nah am Original liegen wie JPEG q75 auf dem
    /// Zielraster.
    ///
    /// Gemessen auf einem FEINEN Raster (Zielgröße bis `sampleEdge`): Das
    /// Gate-Raster (≤ 320 px) mittelt genau das weg, was man bei normaler
    /// Ansicht sieht – 127 DPI mit der niedrigsten Stufe maß dort wie der
    /// Anker (Nutzerbefund 2026-10-05). Der Vergleich ist relativ (Kandidat
    /// gegen Anker auf demselben Raster) und braucht keine eigene Kalibrierung.
    struct AnchorCheck {
        static let sampleEdge = 1024

        let reference: QualityGates.StructuralReference
        let anchor: QualityGates.StructuralScores
        /// Encodierte Größe des Ankers (Zielraster @ q75). Ein kleineres Raster,
        /// das das Gate samt Anker hält und diesen Wert unterbietet, dominiert
        /// die größeren Stufen.
        let anchorBytes: Int
        let encodedData: Data
        // Stage 3 (audubon RSS): the decoded anchor raster is NOT retained.
        // It used to stay pinned for the whole ladder of every concurrent job;
        // the one reuse (full-pass q75 at the target raster) now decodes
        // `encodedData` again – identical bytes, identical pixels.

        /// `image` ist das Bild auf Zielgröße, `sample` die feine
        /// Originalstichprobe; `nil`, wenn der Anker nicht messbar ist.
        init?(image: CGImage, backend: JPEGBackend, sample: QualityGates.Sample) {
            let reference = QualityGates.StructuralReference(sample)
            guard let data = ImageResampler.encodeJPEG(image,
                                                       quality: QualityGatePolicy.smartAnchorQuality,
                                                       backend: backend),
                  let decoded = ImageResampler.decodeJPEG(data),
                  let anchor = Self.measure(decoded, reference: reference) else { return nil }
            self.reference = reference
            self.anchor = anchor
            self.anchorBytes = data.count
            self.encodedData = data
        }

        func admits(_ decoded: CGImage) -> Bool {
            guard let m = Self.measure(decoded, reference: reference) else { return false }
            let tolerance = QualityGatePolicy.anchorTolerance
            return m.globalSSIM >= anchor.globalSSIM - tolerance
                && m.p05TileSSIM >= anchor.p05TileSSIM - tolerance
                && m.edgeWeightedScore >= anchor.edgeWeightedScore - tolerance
        }

        private static func measure(_ decoded: CGImage,
                                    reference: QualityGates.StructuralReference)
            -> QualityGates.StructuralScores? {
            let size = PixelSize(width: reference.sample.width, height: reference.sample.height)
            let onRaster = decoded.width == size.width && decoded.height == size.height
                ? decoded
                : ImageResampler.resize(decoded, to: size, components: 3)
            return onRaster
                .flatMap { QualityGates.sample($0, maxEdge: max(size.width, size.height), census: .neutral) }
                .flatMap { QualityGates.structuralScores(reference: reference, candidate: $0) }
        }
    }

    /// Ohne Originalstichprobe: Referenz mit demselben Resampler wie der
    /// Kandidat aufs Raster bringen (P0.3), nicht per CoreGraphics-Zeichnen.
    private static func makeEvaluator(reference: CGImage,
                                      sourceSample: QualityGates.Sample?) -> QualityGates.Evaluator {
        (sourceSample ?? CandidateGenerator.referenceSample(original: reference, target: nil))
            .map { QualityGates.Evaluator(reference: $0) }
            ?? QualityGates.Evaluator(reference: reference)
    }

    /// Kodiert, dekodiert und bringt das Ergebnis auf das Raster der
    /// Originalstichprobe – jede Auflösung wird auf demselben Raster verglichen.
    private static func encodeAndCompare(_ reference: CGImage, quality: Double,
                                         backend: JPEGBackend,
                                         prepared: JPEGEncoder.PreparedPixels?,
                                         evaluator: QualityGates.Evaluator,
                                         mozjpegMode: JPEGEncoder.MozjpegMode = .full,
                                         cachedAnchor: AnchorCheck? = nil)
        -> (data: Data, decoded: CGImage, comparison: CGImage?)? {
        guard let data = cachedAnchor?.encodedData ?? ImageResampler.encodeJPEG(reference, quality: quality,
                                                   backend: backend, prepared: prepared,
                                                   mozjpegMode: mozjpegMode),
              let decoded = ImageResampler.decodeJPEG(data) else { return nil }
        let comparison = ImageResampler.resize(decoded,
            to: PixelSize(width: evaluator.reference.width,
                          height: evaluator.reference.height), components: 3)
        return (data, decoded, comparison)
    }

    /// Finale Wahl (§9.3 Schritt 8/9): kleinste gemessene PASS-Datei;
    /// Gleichstand geht an die bessere Messung, dann an die höhere Qualität.
    static func winner(in rungs: [JPEGSearchRung]) -> JPEGSearchRung? {
        rungs
            .filter(\.passed)
            .min { a, b in
                if a.data.count != b.data.count { return a.data.count < b.data.count }
                let sa = a.measurement?.globalSSIM ?? 1.0
                let sb = b.measurement?.globalSSIM ?? 1.0
                if sa != sb { return sa > sb }
                return a.quality > b.quality
            }
    }
}

// MARK: - Generator

enum CandidateGenerator {

    /// Ergebnis der Kandidatenerzeugung für EINE Ressource.
    struct Generated {
        let set: CandidateSet
        /// Phase-A-Übersetzung: je Candidate die bestehende Aktion.
        let actionsByCandidate: [CandidateID: ImageCompressionAction]
        /// Payload-Ablage je Candidate (über den CandidateStore).
        let payloadByCandidate: [CandidateID: CandidatePayload]
        /// JBIG2-Globals (klein, nur beim Race-Gewinner vorhanden).
        let globalsByCandidate: [CandidateID: Data]
        /// Klassifikation für Trace und ResourceDecision (nil = strukturelles
        /// KEEP vor jeder Dekodierung).
        let classification: ResourceClassification?
        /// Masterplan H1: Smart hat das Bild als Papier-Scan erkannt
        /// (`isDocumentScanForSmart`) – MRC darf es dann auch im DPI-Budget.
        var documentScan: Bool = false
    }

    /// §9.2 – Budget ernsthafter Kandidaten je Bild (KEEP eingerechnet).
    static let maximumCandidatesPerImage = 10

    /// Obergrenze der Zielpixel für quantisierte Paletten (128 × 128, das
    /// Doppelte der größten gemessenen Gewinnerkante).
    static let maximumQuantizedPalettePixels = 128 * 128

    // MARK: Sonde (2026-10-19) – „schon kompakt“ vor der Leiter

    /// Die Sonde gilt für verlustbehaftet kodierte Quellen (DCT, JPX): Nur
    /// dort ist ein Original wahrscheinlich, das jede JPEG-Stufe der
    /// Presets unterbietet – Archive.org-Scans etwa tragen je Seite einen
    /// JPX-Hintergrund mit JBIG2-Maske, also schon MRC. Verlustfreie
    /// Quellen gewinnen die Leiter fast immer; dort wäre die Sonde nur
    /// Mehrarbeit.
    ///
    /// Masterplan C3: auch für Flate-Quellen. Eine kompakt gepackte Grafik,
    /// deren kleinste JPEG-Stufe schon größer ist, braucht keine Leiter.
    static func probeApplies(to resource: PDFImageResource) -> Bool {
        resource.terminalFilter == .dct || resource.terminalFilter == .jpx
            || resource.terminalFilter == .flate
    }

    /// Toleranz der Sonde gegen die seltene Nicht-Monotonie des Encoders
    /// (eine höhere Qualität wird um Promille kleiner): Erst 2 % ÜBER der
    /// Schranke gilt die Suche als chancenlos.
    static let probeMargin = 1.02

    // MARK: Neukodieren auf Originalgröße im DPI-Budget (2026-11-03)

    /// Ab dieser Dichte gilt ein JPEG im DPI-Budget als verschwenderisch
    /// kodiert. `nil`: Die Stufe fasst JPEGs im Budget nie an – Qualität hält
    /// damit ihre Zusage, feste Qualitäten (Custom) kennen die Regel nicht.
    ///
    /// Gemessen an 183 Bildern des Korpus (RealWorld + Synthetic, ≥ 60 000 px;
    /// IJG-Qualität aus den Quantisierungstabellen geschätzt), Anzahl der
    /// Bilder ab der jeweiligen Dichte:
    ///
    ///     bit/px    q ≤ 80 (n=78)   q 81–90 (n=22)   q > 90 (n=83)
    ///     1,5             17              11              54
    ///     2,0              6               4              46
    ///     2,5              1               0              40
    ///     4,0              0               0              27
    ///
    /// Smart: 2,5 trifft fast nur hohe Qualitäten (1 von 100 Bildern bis q 90
    /// gegen 40 von 83 darüber). Klein geht bewusst weiter: 1,5 nimmt auch
    /// detailreiche Bilder um q 75 mit; die dürfen dort sichtbarer verlieren,
    /// und die Größenschranke unten lässt nur Fälle mit echtem Hebel durch.
    /// Niedrige Dichte allein heißt nicht „q niedrig“: Die Handyfotos aus
    /// `medium.pdf` tragen q 92 bei 0,6–0,8 bit/px und bleiben im Budget
    /// unangetastet – dort gäbe es wenig zu holen, aber Verlust dazu.
    static func wastefulJPEGBitsPerPixel(_ options: ImageCompressionOptions) -> Double? {
        guard reencodesWithinBudget(options) else { return nil }
        // Masterplan H2: 2,0 bit/px trifft bei Smart auch hochqualitative
        // 170–220-DPI-Fotos (q > 90, z. B. commons_light 2,2–2,5 bit/px),
        // geschützt durch den Smart-Anker und die 30-%-Hebelschranke (0,70).
        return QualityGatePreset(ssimThreshold: options.ssimThreshold) == .small ? 1.5 : 2.0
    }

    /// Nur Klein und Smart mit Gates: Qualität bleibt im Budget verlustfrei,
    /// feste Custom-Qualitäten und Graustufen-Wandlung behalten ihre Wege.
    /// s2-speed-q: Beendet ein bestandener Smart-v2-Hebel die Suche des
    /// Bilds? Nur Smart (dort entstehen die Hebel), Test-Naht über
    /// `smartV2EarlyReturn == false`.
    static func smartLeverEndsSearch(_ options: ImageCompressionOptions) -> Bool {
        SmartImageCalibration.applies(to: options) && options.smartV2EarlyReturn != false
    }

    static func reencodesWithinBudget(_ options: ImageCompressionOptions) -> Bool {
        guard case .adaptive = options.qualityPolicy, !options.forceGrayscale else { return false }
        switch QualityGatePreset(ssimThreshold: options.ssimThreshold) {
        case .small, .smart: return true
        case .quality, .custom: return false
        }
    }

    static func isWastefullyEncodedJPEG(_ resource: PDFImageResource,
                                        options: ImageCompressionOptions) -> Bool {
        guard resource.terminalFilter == .dct, resource.colorSpace.allowsLossyReplacement,
              resource.pixelCount > 0, resource.encodedByteCount > 0,
              let threshold = wastefulJPEGBitsPerPixel(options) else { return false }
        return Double(resource.encodedByteCount) * 8 / Double(resource.pixelCount) >= threshold
    }

    /// Grafik und saubere Textseiten tragen fast alle Pixel auf wenigen
    /// Grauwerten (Flächen, Schrift samt Kantenglättung), Fotos und verrauschte
    /// Scans verteilen sie breit. Nicht messbar: wie harte Kanten, also verlustfrei.
    static func isHardEdgedGray(_ image: CGImage) -> Bool {
        guard let raw = ImageResampler.rawBitmap(image, components: 1), !raw.isEmpty else {
            return true
        }
        var histogram = [Int](repeating: 0, count: 256)
        for value in raw { histogram[Int(value)] += 1 }
        let dominant = histogram.sorted(by: >).prefix(8).reduce(0, +)
        return Double(dominant) >= Double(raw.count) * 0.90
    }

    /// Zweite Bremse gegen Generationsverlust: Ein JPEG wird auf Originalgröße
    /// nur ersetzt, wenn es dabei auf höchstens 70 % schrumpft. Das Neukodieren
    /// eines JPEG mit (fast) derselben Qualität spart kaum etwas, q 90 → q 75
    /// dagegen rund die Hälfte. Eigene Ausgaben erreichen das im Zweitlauf nicht
    /// mehr – auch bei verrauschten Bildern, die trotz q 75 über der Dichte-
    /// schwelle liegen.
    static let nativeReencodeMaximumRatio = 0.70

    /// Papier hat wenige Helligkeitsstufen: Sechs Handschrift-Seiten lagen
    /// bei 1,9–2,9 bit, zwölf Folienfotos bei 5,1–5,7 bit (2026-11-03).
    static let maximumPaperEntropy = 4.0

    /// Masterplan C3: Höchstdauer der JPEG-Leiter je Bild ohne bestandenen
    /// Kandidaten.
    static let ladderTimeBudget: Duration = .seconds(20)
    /// Masterplan N34: Eigenes, gedeckeltes Zeitbudget je Klein-Rückfall
    /// (Sicherheitsstufen, Smarts Ziel) – ersetzt unbegrenztes Laufen.
    static let fallbackTimeBudget: Duration = .seconds(15)

    /// Masterplan C3: KEEP ohne Dekodierung – für Bilder, deren Gruppe die
    /// Stichprobe schon als „lohnt nicht“ ausgewiesen hat.
    static func keepOnly(resource: PDFImageResource,
                         options: ImageCompressionOptions,
                         pixels: ImagePixelSource,
                         store: CandidateStore,
                         reason: KeepReason) -> Generated {
        var session = Session(resource: resource, options: options,
                              pixels: pixels, store: store,
                              pageContext: [:], stageTimer: nil,
                              allowsQuantizedPalette: false)
        session.finishStructural(reason)
        return session.finalize()
    }

    static func generate(resource: PDFImageResource,
                         options: ImageCompressionOptions,
                         classifierPolicy: ClassifierPolicy,
                         pixels: ImagePixelSource,
                         store: CandidateStore,
                         mrc: [PreparedMRCCandidate] = [],
                         pageContext: [Int: PageAnalysis] = [:],
                         stageTimer: StageTimer? = nil,
                         allowsQuantizedPalette: Bool = false,
                         isCancelled: (@Sendable () -> Bool)? = nil) -> Generated {
        var session = Session(resource: resource, options: options,
                              pixels: pixels, store: store,
                              pageContext: pageContext,
                              stageTimer: stageTimer,
                              allowsQuantizedPalette: allowsQuantizedPalette)
        // Masterplan C4: Abbruch je Leiterstufe statt erst nach dem Bild.
        session.isCancelled = isCancelled
        // Verified 1x1 layered-foreground flattening already passed full-page QA
        // (SSIM >= 0.99) at ~14 B; skip redundant full-res JPEG candidate search.
        let hasVerifiedFlattenedFG = mrc.contains { entry in
            guard case .mrc(let descriptor) = entry.candidate.kind,
                  descriptor.flattenedForeground != nil else { return false }
            return resource.encodedByteCount < 0
                || entry.candidate.metrics.encodedBytes < resource.encodedByteCount
        }
        if !hasVerifiedFlattenedFG {
            let runStart = ContinuousClock.now
            session.run(classifierPolicy: classifierPolicy)
            SpeedTrace.mark("gen.sessionRunCum", since: runStart)
        }
        // V2-7 (§13) – QA-geprüfte MRC-Seitenbündel der Seite: Sie
        // konkurrieren im Set des DOMINANTEN RASTERBILDES mit dessen
        // normalen Kandidaten; die Seiten-QA (§13.10) ist ihr Gate.
        session.applyMRC(mrc)
        return session.finalize()
    }

    /// MRC nur bei Bedarf (2026-10-15): Die Provision laeuft erst NACH der
    /// Kandidatensuche, wenn der beste Kandidat noch zu gross ist. Ihre
    /// QA-geprueften Buendel kommen hier in das fertige Set – mit denselben
    /// Regeln wie `Session.applyMRC` (Never-Grow, Suchbudget mit Verdraengung
    /// des groessten verlustbehafteten Nicht-MRC-Kandidaten), ohne die
    /// JPEG-Suche zu wiederholen.
    static func merging(mrc prepared: [PreparedMRCCandidate],
                        into generated: Generated,
                        store: CandidateStore) -> Generated {
        guard !prepared.isEmpty,
              let keep = generated.set.keepCandidate,
              case .keep(let objectID, _, let originalBytes)? =
                generated.actionsByCandidate[keep.id] else { return generated }
        var candidates = generated.set.candidates
        var actions = generated.actionsByCandidate
        var payloads = generated.payloadByCandidate
        for entry in prepared {
            guard case .mrc(let descriptor) = entry.candidate.kind else { continue }
            guard originalBytes < 0
                    || entry.candidate.metrics.encodedBytes < originalBytes
            else { continue }
            // Suchbudget wie in der Session: KEEP zaehlt nicht mit.
            if candidates.count >= maximumCandidatesPerImage {
                let evictable = candidates.indices.filter { index in
                    let candidate = candidates[index]
                    if candidate.kind.isKeep { return false }
                    if case .mrc = candidate.kind { return false }
                    return !candidate.isLossless
                }
                guard let largest = evictable.max(by: {
                    candidates[$0].metrics.encodedBytes
                        < candidates[$1].metrics.encodedBytes
                }), candidates[largest].metrics.encodedBytes
                        > entry.candidate.metrics.encodedBytes else { continue }
                let evicted = candidates.remove(at: largest)
                actions[evicted.id] = nil
                payloads[evicted.id] = nil
            }
            candidates.append(entry.candidate)
            actions[entry.candidate.id] = .mrc(
                objectID: objectID, descriptor: descriptor,
                originalEncodedBytes: originalBytes,
                expectedEncodedBytes: entry.candidate.metrics.encodedBytes)
            payloads[entry.candidate.id] = store.store(
                entry.bundle, resource: objectID, candidate: entry.candidate.id,
                kind: entry.candidate.kind)
        }
        return Generated(set: CandidateSet(resourceID: generated.set.resourceID,
                                           candidates: candidates),
                         actionsByCandidate: actions,
                         payloadByCandidate: payloads,
                         globalsByCandidate: generated.globalsByCandidate,
                         classification: generated.classification,
                         documentScan: generated.documentScan)
    }

    /// Sammelt die Kandidaten EINER Ressource. Bewusst eigener Typ: Das
    /// große Entscheidungsfluss-Diagramm wird so in kleine Methoden
    /// zerlegt (Typchecker-freundlich).
    private struct Session {
        let resource: PDFImageResource
        private(set) var options: ImageCompressionOptions
        let pixels: ImagePixelSource
        let store: CandidateStore
        /// §8.4 – Seitenanalysen (pageIndex → PageAnalysis) für die V2-
        /// Klassifikation. Ohne Eintrag bleiben die Seitenregeln aus
        /// (Konservativität wie vor der Verknüpfung).
        let pageContext: [Int: PageAnalysis]
        /// §7.3 – die Feature-Extraktion zahlt auf `feature_analysis_ms`
        /// ein (V2-11: die Phasenuhr des entfernten Legacy-`decide` ist
        /// durch diesen Messpunkt ersetzt).
        let stageTimer: StageTimer?
        /// Masterplan C4: vor jeder Leiterstufe geprüft. Ein abgebrochenes
        /// Set ist unvollständig – der Planner verwirft es und wirft.
        var isCancelled: (@Sendable () -> Bool)?
        /// Stage 4 (Z4): the KEEP repack barrier (`repackBarrier`, a lossless
        /// JPEG repack or Flate-best pass over the whole original stream),
        /// computed on a spare core while the ladder runs. Pure function of
        /// the resource; `finalize` reads it only where it computed it before.
        var speculativeRepackBarrier: SpeculativeValue<Int>?
        var cancelled: Bool { isCancelled?() ?? false }
        /// Masterplan C3: Beginn der Arbeit an diesem Bild (Zeitbudget).
        let startedAt = ContinuousClock.now
        let objectID: PDFObjectID
        let originalBytes: Int
        let pages: [Int]

        private(set) var transforms: [(candidate: CompressionCandidate,
                                       action: ImageCompressionAction,
                                       payload: Data?)] = []
        private(set) var globals: [CandidateID: Data] = [:]
        private(set) var keepReason = KeepReason.withinBudget
        private(set) var classification: ResourceClassification?
        /// JPEG-Quelle im DPI-Budget, die nur wegen ihrer Bitdichte hier ist.
        private var isWastefulJPEGWithinBudget = false
        private var isDocumentScan = false
        /// Graue Grafik im Budget: Sie bleibt verlustfrei, auch in Klein.
        private var isGrayGraphicsWithinBudget = false

        /// Quantisierte Palette NUR für Small/Target-Size (§4: keine
        /// Farbreduktion in Smart/Qualität/Custom). Der Planner setzt das
        /// Flag aus Preset + Ziel (V2-6); ohne Flag bleibt der Pfad tot und
        /// das Verhalten byteidentisch.
        let allowsQuantizedPalette: Bool

        /// Budget der Kandidatensuche (§9.2, KEEP eingerechnet).

        var hasSearchBudget: Bool {
            transforms.count + 1 < CandidateGenerator.maximumCandidatesPerImage
        }

        /// Mindestens ein Kandidat, der die perzeptuelle Katastrophen-Grenze
        /// hält (verlustfrei gilt als sicher) – dieselbe Grenze wie im
        /// Optimierer (`PerceptualScore.catastrophicLimit`).
        var hasSafeCandidate: Bool {
            transforms.contains {
                $0.candidate.isLossless
                    || ($0.candidate.metrics.perceptualScore ?? 0)
                        <= PerceptualScore.catastrophicLimit
            }
        }

        /// Ein verlustbehafteter Kandidat, der die Katastrophen-Grenze hält –
        /// eine schon bestandene Stufe einer früheren Leiter (N12). Anders als
        /// `hasSafeCandidate` zählt verlustfrei NICHT: Den verlustfreien
        /// Kandidaten gibt es fast immer, das Zeitbudget (C3) galt mit ihm nie
        /// (Masterplan N27).
        var hasPassingLossyCandidate: Bool {
            transforms.contains {
                !$0.candidate.isLossless
                    && ($0.candidate.metrics.perceptualScore ?? 0)
                        <= PerceptualScore.catastrophicLimit
            }
        }

        init(resource: PDFImageResource, options: ImageCompressionOptions,
             pixels: ImagePixelSource, store: CandidateStore,
             pageContext: [Int: PageAnalysis], stageTimer: StageTimer?,
             allowsQuantizedPalette: Bool = false) {
            self.resource = resource
            self.options = options
            self.pixels = pixels
            self.store = store
            self.pageContext = pageContext
            self.stageTimer = stageTimer
            self.allowsQuantizedPalette = allowsQuantizedPalette
            self.objectID = resource.objectID
            self.originalBytes = resource.encodedByteCount
            self.pages = Array(Set(resource.placements.map(\.pageIndex))).sorted()
        }

        // MARK: Pixelquelle

        /// V2-Maps-Perf – dekoliert EINMAL je (Ressource, Ebene) über den
        /// PixelDecodeCache des Stores. Der Bracketed Search encodiert nur
        /// um – er braucht die Pixel nicht neu; dieselbe Ebene liefert
        /// dasselbe Raster, das zwei getrennte Dekodierungen geliefert
        /// hätten (byteidentische Referenzen, Determinismus unberührt).
        func decodedRaster(for target: PixelSize) -> CGImage? {
            let level = pixels.decodeLevel(for: resource, target: target)
            return store.pixelCache.image(for: objectID, level: level) {
                pixels.decodedImage(for: resource, target: target)
            }
        }

        /// Raster, gegen das die Gates messen (siehe `CompressionPlanner`).
        var referenceSize: PixelSize? {
            CompressionPlanner.referenceSize(for: resource, pixels: pixels)
        }

        // MARK: Ablage

        /// Nimmt einen Kandidaten auf, sofern Budget und Never-Grow es
        /// erlauben. `bytes` überschreibt die Byteschätzung (6b-Barriere).
        @discardableResult
        mutating func add(kind: CandidateKind, isLossless: Bool, data: Data?,
                          measurement: QualityGateMeasurement?, runtimeMs: Double,
                          workingBytes: Int64, reason: String,
                          action: ImageCompressionAction,
                          bytes: Int? = nil) -> Bool {
            let size = bytes ?? data?.count ?? action.expectedEncodedBytes
                ?? max(0, originalBytes)
            guard originalBytes < 0 || size < originalBytes else { return false }
            guard hasSearchBudget else { return false }
            let candidate = CompressionCandidate(
                id: CandidateGenerator.actionCandidateID(kind: kind,
                                                         objectID: objectID),
                objectID: objectID,
                kind: kind,
                metrics: CandidateMetrics(
                    encodedBytes: size,
                    globalSSIM: measurement?.globalSSIM,
                    p05TileSSIM: measurement?.p05TileSSIM,
                    edgeScore: measurement?.edgeWeightedScore,
                    textScore: measurement?.textRegionScore,
                    deltaE76: measurement?.meanDeltaE76,
                    psnr: measurement?.psnr,
                    expectedRuntimeMs: runtimeMs,
                    expectedPeakWorkingBytes: workingBytes,
                    compatibilityRisk: CandidateGenerator.compatibilityRisk(kind),
                    semanticRisk: CandidateGenerator.semanticRisk(
                        kind, measurement: measurement)),
                isLossless: isLossless,
                pages: pages,
                reason: reason)
            transforms.append((candidate, action, data))
            return true
        }

        /// Measure against native pixels, including the loss from resizing/color conversion.
        private func sourceMeasurement(target: PixelSize, components: Int) -> QualityGateMeasurement? {
            guard let native = referenceSize,
                  let decodedOriginal = decodedRaster(for: native),
                  let input = decodedRaster(for: target),
                  let transformed = ImageResampler.resize(input, to: target, components: components),
                  let original = options.forceGrayscale
                    ? ImageResampler.resize(decodedOriginal, to: native, components: 1)
                    : decodedOriginal,
                  let reference = CandidateGenerator.referenceSample(
                      original: original, target: target,
                      fine: CandidateGenerator.measuresFine(options)),
                  let comparison = ImageResampler.resize(transformed,
                      to: PixelSize(width: reference.width, height: reference.height),
                      components: 3) else { return nil }
            return QualityGates.Evaluator(reference: reference).measure(candidate: comparison)
        }

        /// Flate encoding is lossless; the preceding pixel transformation is not.
        mutating func record(action: ImageCompressionAction, payload: Data?,
                             kind: CandidateKind, workingBytes: Int64) {
            switch action {
            case .losslessResize(_, let target, let grayscale, _, _, let predictor):
                keepReason = .noSizeBenefit
                // Predictor-Entscheidung kommt aus dem Race im Planner –
                // die übergebene Kind-Vorlage wird damit überschrieben.
                let racedKind: CandidateKind
                if case .flate = kind {
                    racedKind = .flate(target: target, grayscale: grayscale,
                                       predictor: predictor)
                } else {
                    racedKind = kind
                }
                let components = grayscale ? 1 : (resource.pixelColorSpace.componentCount ?? 3)
                guard let measurement = sourceMeasurement(target: target, components: components)
                else { return }
                add(kind: racedKind, isLossless: false, data: payload, measurement: measurement,
                    runtimeMs: 0, workingBytes: workingBytes,
                    reason: "Flate nach Pixeltransformation, gegen Original gemessen"
                        + (predictor ? " mit Predictor" : " roh"),
                    action: action)
            case .keep(_, let reason, _):
                keepReason = reason
            default:
                keepReason = .noSizeBenefit
            }
        }

        /// Bilevel-Race-Ergebnis in Setform (§9.7).
        mutating func applyBilevelRace(action: ImageCompressionAction,
                                       payload: Data?,
                                       raceGlobals: Data?,
                                       workingBytes: Int64) {
            switch action {
            case .ccittG4:
                keepReason = .noSizeBenefit
                add(kind: .ccittG4, isLossless: true, data: payload,
                    measurement: nil, runtimeMs: 0, workingBytes: workingBytes,
                    reason: "kleinster bitidenter Bilevel-Kandidat (Race §9.7)",
                    action: action)
            case .jbig2:
                keepReason = .noSizeBenefit
                add(kind: .jbig2Lossless, isLossless: true, data: payload,
                    measurement: nil, runtimeMs: 0, workingBytes: workingBytes,
                    reason: "kleinster bitidenter Bilevel-Kandidat (Race §9.7)",
                    action: action)
                if let raceGlobals, let last = transforms.last {
                    globals[last.candidate.id] = raceGlobals
                }
            case .keep(_, let reason, _):
                keepReason = reason
            default:
                keepReason = .noSizeBenefit
            }
        }

        /// Sehr hochauflösendes Bilevel halbieren (2026-11-03): dasselbe Race
        /// auf dem verkleinerten Puffer, als verlustbehafteter Kandidat neben
        /// dem bitidentischen. Aufnahme nur, wenn die Tinte erhalten bleibt und
        /// die Preset-Grenzen der Scan-Klasse halten; der Optimierer prüft die
        /// Messung erneut und nimmt wie immer den kleinsten zulässigen.
        private mutating func addResampledBilevel(buffer: BilevelBuffer) {
            guard let ratio = BilevelResampling.ratio(for: resource, options: options),
                  let reduction = BilevelResampling.reduce(buffer, ratio: ratio),
                  reduction.preservesInk,
                  let measurement = BilevelResampling.measure(source: buffer,
                                                              candidate: reduction.buffer),
                  case .pass = QualityGates.qualityVerdict(
                      policy: .policy(preset: QualityGatePreset(ssimThreshold: options.ssimThreshold),
                                      imageClass: .scan),
                      measurement: measurement) else { return }
            let target = PixelSize(width: reduction.buffer.width, height: reduction.buffer.height)
            let (race, payload, raceGlobals) = CompressionPlanner.bilevelRace(
                buffer: reduction.buffer, resource: resource, pixels: pixels)
            let codec: MRCMaskCodec
            let expected: Int
            switch race {
            case .ccittG4(_, _, let bytes): (codec, expected) = (.ccittG4, bytes)
            case .jbig2(_, _, let bytes): (codec, expected) = (.jbig2, bytes)
            default: return
            }
            let added = add(kind: .bilevelResampled(target: target, codec: codec),
                            isLossless: false, data: payload, measurement: measurement,
                            runtimeMs: 0, workingBytes: Int64(reduction.buffer.data.count),
                            reason: "Bilevel auf \(ratio.target)/\(ratio.source) der Auflösung, Tinte und "
                                + "Preset-Grenzen gehalten",
                            action: .bilevelResampled(objectID: objectID, target: target,
                                                      codec: codec,
                                                      originalEncodedBytes: originalBytes,
                                                      expectedEncodedBytes: expected))
            if added, let raceGlobals, let last = transforms.last {
                globals[last.candidate.id] = raceGlobals
            }
        }

        /// Strukturelles KEEP vor jeder Dekodierung abschließen.
        mutating func finishStructural(_ reason: KeepReason) {
            keepReason = reason
        }

        /// V2-7 (§13) – QA-geprüfte MRC-Kandidaten aufnehmen (Never-Grow und
        /// Budget wie in `add`; die Metriken kommen aus der Seiten-QA).
        mutating func applyMRC(_ prepared: [PreparedMRCCandidate]) {
            for entry in prepared {
                guard case .mrc(let descriptor) = entry.candidate.kind else {
                    continue
                }
                guard originalBytes < 0
                        || entry.candidate.metrics.encodedBytes < originalBytes
                else { continue }
                // Volles Budget (P0.3): Das Bündel verdrängt den GRÖSSTEN
                // verlustbehafteten Nicht-MRC-Kandidaten, sofern es kleiner
                // ist – der kann neben kleineren bestandenen Kandidaten nie
                // gewinnen (§10.6 wählt den kleinsten). Früher fiel die
                // kleinere MRC-Stufe ohne Ablehnungsgrund aus dem Set
                // (Schwarzweiß-Scans 7,6 → 15,5 KB); eine pauschale
                // Reservierung verdrängte dagegen die gewinnende kleinste
                // JPEG-Stufe (Graustufen-Scan 48,8 → 64,4 KB).
                if !hasSearchBudget {
                    let evictable = transforms.indices.filter { index in
                        let candidate = transforms[index].candidate
                        if case .mrc = candidate.kind { return false }
                        return !candidate.isLossless
                    }
                    guard let largest = evictable.max(by: {
                        transforms[$0].candidate.metrics.encodedBytes
                            < transforms[$1].candidate.metrics.encodedBytes
                    }), transforms[largest].candidate.metrics.encodedBytes
                            > entry.candidate.metrics.encodedBytes else { continue }
                    transforms.remove(at: largest)
                }
                let action = ImageCompressionAction.mrc(
                    objectID: objectID, descriptor: descriptor,
                    originalEncodedBytes: originalBytes,
                    expectedEncodedBytes: entry.candidate.metrics.encodedBytes)
                transforms.append((entry.candidate, action, entry.bundle))
                keepReason = .noSizeBenefit
            }
        }

        // MARK: Entscheidungsfluss (vormals gespiegelt aus dem entfernten
        // Legacy-`decide`; seit V2-11 DER Entscheidungsfluss)

        mutating func run(classifierPolicy: ClassifierPolicy) {
            if cancelled { return }
            // 0. Bilevel-Vorprüfung (Dictionary-Ebene, vor jeder Dekodierung)
            //    – Bilevel wird nur von Klein und bei sehr hoher Auflösung auch
            //    von Smart verkleinert (`addResampledBilevel`), sonst nie.
            // Die Erkennung läuft in JEDER Politik: `.keep` heißt „Bilevel
            // bleibt unangetastet" – auch exakt zweiwertiges 8-bit. Vorher
            // übersprang `.keep` die Erkennung, und solche Scans liefen in
            // den Foto-/Grafikpfad (Befund B7, Review 2026-10-09).
            let bilevelKind = CompressionPlanner.planBilevelKind(resource: resource)
            if bilevelKind == .trueBilevel {
                if options.bilevelPolicy != .auto {
                    finishStructural(.bilevelKept)
                    return
                }
                classification = ResourceClassification(contentClass: .scanBilevel,
                                                        confidence: 0.95,
                                                        features: nil)
                guard let buffer = pixels.bilevelBuffer(for: resource) else {
                    keepReason = .decodeFailed
                    return
                }
                let (action, payload, raceGlobals) =
                    CompressionPlanner.bilevelRace(buffer: buffer,
                                                   resource: resource,
                                                   pixels: pixels)
                applyBilevelRace(action: action, payload: payload,
                                 raceGlobals: raceGlobals,
                                 workingBytes: Int64(buffer.data.count))
                addResampledBilevel(buffer: buffer)
                return
            }

            // 1. Capability – „darf man das Bild überhaupt anfassen?“
            let capability = resource.transformCapability
            guard capability.isSafe else {
                finishStructural(.capability(capability))
                return
            }

            // 2. Größenpolitik.
            guard resource.maxEdge
                    >= CompressionPlanner.minimumTransformableEdge else {
                finishStructural(.tooSmall)
                return
            }
            guard resource.pixelCount
                    <= CompressionPlanner.maximumReducibleSourcePixels else {
                finishStructural(.pixelBudgetExceeded(pixels: resource.pixelCount))
                return
            }

            // 3. Zielgröße aus Effective DPI + Kantenlimit (Never Upscale).
            // Masterplan H1/H2: Papier-Scans auch unter 172,5 DPI (z. B.
            // Handy-Scans mit 160–170 DPI) und für Klein + Smart erkennen,
            // damit H1 MRC im DPI-Budget freigibt; Smart senkt für JPEG-Scans
            // zusätzlich auf `smartDocumentScanDPI` (150 DPI).
            let paperStart = ContinuousClock.now
            let paperScan = isPaperScan()
            SpeedTrace.mark("gen.isPaperScanCum", since: paperStart)
            if paperScan {
                isDocumentScan = true
                if QualityGatePreset(ssimThreshold: options.ssimThreshold) == .smart,
                   resource.terminalFilter == .dct {
                    options.targetDPI = ImageCompressionOptions.smartDocumentScanDPI
                }
            }
            let resize = CompressionPlanner.plannedSize(for: resource,
                                                        options: options)
            let needsColorChange = options.forceGrayscale
            // Existing DCT streams get a lossless repack below the DPI limit.
            // A native-size lossy encode would silently replace their pixels.
            // Verlustfrei gespeicherte Fotos (Flate) im DPI-Budget dürfen
            // dagegen in JEDER Politik auf Originalgröße kodiert werden –
            // auch bei fester Custom-Qualität: Der Nutzer hat die Qualität
            // gewählt, vorher blieb der Regler für solche Bilder wirkungslos
            // (Befund B1, Review 2026-10-09).
            // Ausnahme (Entscheidung Linus 2026-11-03): Klein und Smart dürfen
            // ein klar verschwenderisch kodiertes JPEG auf Originalgröße neu
            // kodieren (`isWastefullyEncodedJPEG`); gut kodierte bleiben liegen.
            let allowsNativeReencode = true
            isWastefulJPEGWithinBudget = resize == nil && !needsColorChange
                && CandidateGenerator.isWastefullyEncodedJPEG(resource, options: options)
            // Custom-Qualität < 75 %: Senkt der Nutzer den Qualitätsregler unter
            // den Smart-Anker (0,75), werden vorhandene JPEGs auch innerhalb des
            // DPI-Budgets neu kodiert (Never-Grow entscheidet wie immer).
            let customLowerQualityDCT: Bool = {
                guard resize == nil, !needsColorChange,
                      resource.terminalFilter == .dct,
                      resource.pixelColorSpace.allowsLossyReplacement,
                      case .fixed(let quality) = options.qualityPolicy else { return false }
                return quality < QualityGatePolicy.smartAnchorQuality
            }()
            guard resize != nil || needsColorChange || isWastefulJPEGWithinBudget
                    || customLowerQualityDCT
                    || CMYKReencode.expandedSmartAllowed(resource: resource, options: options)
                    || (allowsNativeReencode
                        && resource.terminalFilter != .dct
                        && resource.pixelColorSpace.allowsLossyReplacement) else {
                finishStructural(.withinBudget)
                return
            }
            let plannedTarget = resize
                ?? PixelSize(width: resource.width, height: resource.height)
            guard plannedTarget.width <= resource.width,
                  plannedTarget.height <= resource.height else {
                finishStructural(.neverUpscale)
                return
            }
            // Speichergrenze: Es zählen die Pixel, die für Ziel und Referenz
            // der Gates wirklich dekodiert werden, nicht die der Quelle.
            guard CompressionPlanner.canDecode(resource, target: plannedTarget,
                                               pixels: pixels),
                  referenceSize != nil else {
                finishStructural(.pixelBudgetExceeded(pixels: resource.pixelCount))
                return
            }

            // Stage 4 (Z4): Ab hier entsteht praktisch immer ein Kandidat, und
            // `finalize` bewertet KEEP dann mit der Repack-Barriere – einem
            // vollen, single-threaded Durchlauf über den Originalstream
            // (modis: 83-MP-JPEG, ~2,4 s). Mit freiem Kern läuft sie jetzt
            // parallel zur Leiter; ohne freien Kern bleibt alles seriell.
            startSpeculativeRepackBarrier()

            // 4. Pixel besorgen (Zielraster – derselbe Aufruf wie die Legacy-
            //    Planung, damit JPX-cp_reduce deterministisch übereinstimmt).
            //    Über den Raster-Cache: die Dekodierung dient allen Stufen
            //    der Leiter (V2-Maps-Perf).
            let decodeStart = ContinuousClock.now
            guard let targetImage = decodedRaster(for: plannedTarget) else {
                finishStructural(.decodeFailed)
                return
            }
            SpeedTrace.mark("gen.targetDecodeCum", since: decodeStart)

            // 4.5 „Nahezu bilevel“ – exakte Zweiwertigkeit nach dem Dekodieren.
            if bilevelKind == .nearBilevel,
               let scan = BilevelDetection.exactBilevel(
                   targetImage, rgb: BilevelDetection.isRGB(resource)) {
                classification = ResourceClassification(contentClass: .scanBilevel,
                                                        confidence: 0.95,
                                                        features: nil)
                if options.bilevelPolicy != .auto {
                    finishStructural(.bilevelKept)
                    return
                }
                let (action, payload, raceGlobals) =
                    CompressionPlanner.bilevelRace(buffer: scan.buffer,
                                                   resource: resource,
                                                   pixels: pixels)
                applyBilevelRace(action: action, payload: payload,
                                 raceGlobals: raceGlobals,
                                 workingBytes: Int64(scan.buffer.data.count))
                return
            }

            let pathsStart = ContinuousClock.now
            runContentPaths(classifierPolicy: classifierPolicy,
                            target: plannedTarget,
                            targetImage: targetImage,
                            resize: resize)
            SpeedTrace.mark("gen.contentPathsCum", since: pathsStart)
            addSixteenBitNativeCandidate(target: plannedTarget)
        }

        /// 16 Bit auf 8 Bit bei unveränderter Größe: Betrachter rendern in
        /// 8 Bit, sichtbar ändert sich nichts. Nötig, wo das Verkleinern nicht
        /// lohnt: Auf hartkantigem Inhalt wird Flate durch die neuen Kantentöne
        /// grösser, und ohne diesen Kandidaten gewänne ein JPEG über dem, was
        /// Qualität mit dem behaltenen Original erreicht (Stufenfolge verletzt).
        private mutating func addSixteenBitNativeCandidate(target: PixelSize) {
            let native = PixelSize(width: resource.width, height: resource.height)
            guard resource.bitsPerComponent == 16, target != native,
                  let image = decodedRaster(for: native) else { return }
            let outcome = CompressionPlanner.planLosslessResize(
                resource: resource, image: image, target: native, grayscale: false)
            record(action: outcome.0, payload: outcome.1,
                   kind: .flate(target: native, grayscale: false, predictor: true),
                   workingBytes: CandidateGenerator.workingBytes(
                       for: native, components: resource.pixelColorSpace.componentCount ?? 3))
        }

        /// §8.4/§8.3 – Verknüpfung von Seitenanalyse und Bildklassifikation
        /// (V2-2 offen, hier geschlossen): Eine Stelle in PageScanAnalyzer
        /// (Benchmark und Diagnose spiegeln dieselbe Semantik). Ohne
        /// Seitenanalyse bleibt der Kontext leer – die Seitenregeln
        /// überspringen sich dann selbst (Konservativität unverändert).
        private func classificationContext() -> ContentClassifier.ClassificationContext {
            PageScanAnalyzer.classificationContext(
                for: resource.pageContentPlacements.first.flatMap { pageContext[$0.pageIndex] },
                resource: resource)
        }

        /// Papier-Scan-Erkennung für Smart (H1/H2): Jede Platzierung liegt als
        /// Vollbild eines JPEG-Rasters auf einer Scan-Seite oberhalb der
        /// 150-DPI-Grenze, und der Inhalt hat die schmale Helligkeitsverteilung
        /// von Papier (Entropie ≤ 4,0 bit). Nur für Smart und DCT: `dpiRuleExcludesMRC`
        /// sperrt ohnehin nur DCT, und Klein hat bereits 150 DPI – JPX-Bücher
        /// (Euklid, Audubon) bleiben so vor der C3-Sonde unberührt.
        private func isPaperScan() -> Bool {
            guard QualityGatePreset(ssimThreshold: options.ssimThreshold) == .smart,
                  case .adaptive = options.qualityPolicy,
                  resource.terminalFilter == .dct,
                  resource.pixelColorSpace.allowsLossyReplacement,
                  !resource.placements.isEmpty,
                  resource.placements.allSatisfy({ placement in
                      guard placement.isOffPage != true,
                            let page = pageContext[placement.pageIndex] else { return false }
                      return page.classification == .rasterScan
                          || page.classification == .rasterScanWithOCR
                  }),
                  let probeTarget = CompressionPlanner.plannedSize(
                      for: resource, options: options,
                      dpi: ImageCompressionOptions.smartDocumentScanDPI),
                  CompressionPlanner.canDecode(resource, target: probeTarget, pixels: pixels),
                  let raster = decodedRaster(for: probeTarget),
                  let features = StageTimer.run(stageTimer, .featureAnalysisMs, {
                      ContentFeatureExtractor.extract(from: raster)
                  }) else { return false }
            return features.entropy <= CandidateGenerator.maximumPaperEntropy
        }

        /// Ab der Klassifikation – Inhalt nach Legacy-Route verteilt.
        private mutating func runContentPaths(classifierPolicy: ClassifierPolicy,
                                              target: PixelSize,
                                              targetImage: CGImage,
                                              resize: PixelSize?) {
            // 5. Klassifikation. Die ROUTE folgt exakt der Legacy-Semantik
            //    (ImageClassifier, bei `.v2` die abgeleitete V2-Klasse); die
            //    V2-Feature-Extraktion läuft zusätzlich, weil ResourceDecision
            //    die Merkmale trägt (§5.7).
            let stats = ImageClassifier.analyze(targetImage)
            var imageClass = ImageClassifier.classify(stats)
            var verdict: ContentClassifier.Verdict?
            var features: ContentFeatures?
            if let extracted = StageTimer.run(stageTimer, .featureAnalysisMs, {
                ContentFeatureExtractor.extract(from: targetImage)
            }) {
                features = extracted
                let result = ContentClassifier.classify(
                    features: extracted,
                    context: classificationContext())
                verdict = result
                if classifierPolicy == .v2 {
                    imageClass = result.contentClass.derivedImageClass ?? imageClass
                }
            }
            classification = ResourceClassification(
                contentClass: verdict?.contentClass
                    ?? ContentClass(imageClass: imageClass),
                confidence: verdict?.confidence ?? 0.5,
                features: features)
            traceClassification(imageClass: imageClass, stats: stats, verdict: verdict)

            let grayscale = options.forceGrayscale || stats.isGrayscale

            // Smart v2 Stage 1 – kalibrierte Bildhebel als zusätzliche
            // Kandidaten (nur Smart); der Optimierer wählt wie immer den
            // kleinsten zulässigen.
            let smartLeverPassed = addSmartV2Levers(imageClass: imageClass,
                                                    grayscale: grayscale,
                                                    targetImage: targetImage)

            // s2-speed-q (2026-12-06): Hat ein kalibrierter RGB-Hebel (Foto,
            // Feingrafik 4:4:4, Chart-Palette) sein volles Ansichts-Gate und
            // Never-Grow gehalten, entfällt die Legacy-Leiter – wie beim
            // CMYK-Hebel. Trace-Replay: circ1441 110 Legacy-Zeilen nach
            // bestandenem Hebel für +0,145 % Größe. Der Hebel-Kandidat trägt
            // Ziel (plannedSize inkl. hardPixelCap), Gate und Never-Grow selbst.
            if smartLeverPassed, resource.pixelColorSpace.allowsLossyReplacement,
               CandidateGenerator.smartLeverEndsSearch(options) {
                return
            }

            // Graustufen angefordert, Bild schon grau, kein Resize nötig.
            // Qualität und Custom (ab 75 %) bleiben hier stehen. Klein, Smart
            // und Custom mit explizit gesenkter Qualität (< 75 %) laufen auch
            // für graue Bilder im Budget in die normalen Kandidaten auf
            // Originalgröße: Vorher blieb etwa ein grauer Flate- oder JPEG-Scan
            // trotz gesenktem Qualitätsregler unverändert.
            let customLowerQuality: Bool = {
                guard case .fixed(let quality) = options.qualityPolicy else { return false }
                return quality < QualityGatePolicy.smartAnchorQuality
            }()
            if resize == nil && stats.isGrayscale
                && !CandidateGenerator.reencodesWithinBudget(options)
                && !customLowerQuality {
                keepReason = .alreadyGrayscale
                return
            }

            addLosslessImageJPEG(imageClass: imageClass)

            // ICC-Profil OHNE JPEG-Quelle: verlustfrei verkleinern, Profil
            // bleibt (derselbe Pfad wie Legacy, als Kandidat). Ist Graustufen
            // angefordert, wird auch hier nach Grau gewandelt – vorher
            // überging die Einstellung ICC-Bilder still (Befund B3).
            //
            // CalRGB/CalGray gehören dazu: Auch ihre Kalibrierung steht im
            // /ColorSpace und überlebt nur den Flate-Ersatz.
            if resource.pixelColorSpace.requiresLosslessToKeepCalibration,
               resource.terminalFilter != .dct,
               !CMYKReencode.expandedSmartAllowed(resource: resource, options: options) {
                let outcome = CompressionPlanner.planLosslessResize(
                    resource: resource, image: targetImage, target: target,
                    grayscale: grayscale)
                record(action: outcome.0, payload: outcome.1,
                       kind: .flate(target: target, grayscale: grayscale,
                                    predictor: true),
                       workingBytes: CandidateGenerator.workingBytes(
                           for: target, components: 3))
                // Eine Palette über einem Profil bleibt eine: Ohne diesen
                // Kandidaten träte ein Byte je Bildpunkt gegen drei an und
                // verlöre fast immer. Die Bridge behält die Basis.
                if case .indexed = resource.colorSpace,
                   imageClass == .graphics,
                   resource.pixelColorSpace.componentCount != 4 {
                    addIndexedCandidate(target: target, targetImage: targetImage,
                                        grayscale: grayscale)
                }
                return
            }

            // CMYK bleibt CMYK (§9.8): kontrollierter YCCK-Kandidat hinter
            // der 6b-Barriere, sonst verlustfreier Resize.
            // Lab, Separation und DeviceN nehmen denselben Weg: verlustfrei
            // verkleinert im eigenen Farbraum, der /ColorSpace bleibt.
            if !resource.pixelColorSpace.allowsLossyReplacement {
                // Smart v2: Hat der sRGB-Kandidat sein Gate gehalten, entfällt
                // die teure YCCK-Leiter (sie unterbietet ihn praktisch nie).
                if !smartLeverPassed {
                    runCMYKPath(target: target, targetImage: targetImage)
                }
                return
            }

            // Aggressive-Graphics-Politik (Custom): JPEG nur bei echtem
            // Größenüberhang. Dazwischen – über Ziel × Toleranz, aber unter
            // Ziel × 1,5 – gilt derselbe verlustfreie Weg wie ohne die
            // Einstellung; vorher blieb das Bild dort als KEEP liegen, und
            // Einschalten ließ die Datei größer (Befund A5, Review 2026-10-09).
            let clearlyOversized = resource.maxEdge > options.maxPixelEdge
                || (resource.effectiveDPI ?? 0) > options.targetDPI * 1.5

            // Graue Flate-Bilder im Budget: Die Merkmale taugen hier nicht als
            // Trennung. Sie stammen aus verkleinerten Stichproben, in denen
            // Rauschen verschwindet: Ein körniger Scan sieht dort aus wie Grafik,
            // und eine Vollseite gilt umgekehrt immer als Scan. Deshalb zählen
            // die Pixel selbst. Harte Kanten bleiben verlustfrei, der Rest geht
            // hinter die JPEG-Gates seiner Inhaltsklasse.
            if resize == nil, stats.isGrayscale, resource.terminalFilter != .dct,
               CandidateGenerator.reencodesWithinBudget(options) {
                isGrayGraphicsWithinBudget = CandidateGenerator.isHardEdgedGray(targetImage)
                imageClass = isGrayGraphicsWithinBudget ? .graphics : .photo
            }

            switch imageClass {
            case .graphics where !(options.aggressiveGraphics && clearlyOversized):
                // Grafiken/Screenshots: verlustfrei (§9.5) – JPEG würde
                // Kanten zerstören.
                let losslessBefore = transforms.count
                // Früher Ausstieg (2026-10-15): Auf einer SCAN-Seite mit
                // JPEG-Quelle und mehr als 256 Farben (Codec-Rauschen) läuft
                // der gated JPEG-Fallback ZUERST; das verlustfreie Flate-Race
                // (rund zwei Sekunden je 11-MP-Zielraster) folgt nur, wenn
                // kein JPEG-Kandidat die Gates hält. Nur in Smart/Qualität:
                // Dort lief der Fallback bisher gar nicht, sobald Flate das
                // Never-Grow schaffte. In Klein/Zielgröße treten beide ohnehin
                // nebeneinander an – die Reihenfolge bleibt dort die alte,
                // weil „JPEG zuerst“ die Wahl messbar verschob (Smoke-30:
                // zwei Papers und eine USGS-Karte je bis zu 3 % weniger).
                // Abbildungen gesetzter Seiten laufen überall unverändert.
                let onScanPage: Bool = {
                    guard let page = resource.pageContentPlacements.first
                            .flatMap({ pageContext[$0.pageIndex] }) else { return false }
                    return page.classification == .rasterScan
                        || page.classification == .rasterScanWithOCR
                }()
                let noisyScanJPEG = onScanPage
                    && !allowsQuantizedPalette
                    && resource.terminalFilter == .dct
                    && PaletteOptimizer.sampleExceedsPalette(
                        targetImage, components: grayscale ? 1 : 3)
                if noisyScanJPEG {
                    addGatedJPEGFallback(target: target, targetImage: targetImage,
                                         grayscale: grayscale, losslessAdded: false)
                    if transforms.count == losslessBefore {
                        let outcome = CompressionPlanner.planLosslessResize(
                            resource: resource, image: targetImage, target: target,
                            grayscale: grayscale)
                        record(action: outcome.0, payload: outcome.1,
                               kind: .flate(target: target, grayscale: grayscale,
                                            predictor: true),
                               workingBytes: CandidateGenerator.workingBytes(
                                   for: target, components: grayscale ? 1 : 3))
                    }
                    addIndexedCandidate(target: target, targetImage: targetImage,
                                        grayscale: grayscale)
                } else {
                    let outcome = CompressionPlanner.planLosslessResize(
                        resource: resource, image: targetImage, target: target,
                        grayscale: grayscale)
                    record(action: outcome.0, payload: outcome.1,
                           kind: .flate(target: target, grayscale: grayscale,
                                        predictor: true),
                           workingBytes: CandidateGenerator.workingBytes(
                               for: target, components: grayscale ? 1 : 3))
                    // V2-3b (§9.6) – Exact Palette als zusätzlicher Kandidat;
                    // der Race entscheidet, ob er gegen KEEP/Flate gewinnt.
                    addIndexedCandidate(target: target, targetImage: targetImage,
                                        grayscale: grayscale)
                    // §9.5 – Gated JPEG-Fallback: greift NUR, wenn kein
                    // verlustfreier Kandidat (Flate/Palette) das Never-Grow
                    // geschafft hat. Bei echter Vektorgrafik kommt er nicht
                    // zustande – gescanntes Kartenmaterial (verlustbehaftete
                    // Quelle, Rauschen) blieb sonst als KEEP in voller Größe
                    // liegen (gemessener Maps-Rückgang der V2-11-Zertifizierung).
                    addGatedJPEGFallback(target: target, targetImage: targetImage,
                                         grayscale: grayscale,
                                         losslessAdded: transforms.count > losslessBefore)
                }

            case .graphics:
                // Aggressive-Graphics-Politik bei echtem Größenüberhang:
                // JPEG mit angehobener – nie abgesenkter – Qualitätspolitik.
                var aggressive = options
                aggressive.qualityPolicy = options.qualityPolicy.raised(
                    to: options.jpegQuality + 0.10, cap: 0.82)
                generateJPEGCandidates(ladder: [target],
                                       target: target,
                                       targetImage: targetImage,
                                       grayscale: grayscale,
                                       jpegOptions: aggressive,
                                       gateClass: .graphics)

            case .photo:
                let gateClass = classification.map {
                    QualityGateClass(contentClass: $0.contentClass)
                } ?? .photo
                // Im Budget nur Originalgröße: Die Klein-Leiter hätte sonst
                // für Bilder im Toleranzband noch 96 DPI angeboten.
                let staysNative = resize == nil && CandidateGenerator.reencodesWithinBudget(options)
                    && (isWastefulJPEGWithinBudget || stats.isGrayscale)
                // Die Nativ-Stufe eines Bilds über der Dekodiergrenze entfällt.
                let ladder = (staysNative
                    ? [PixelSize(width: resource.width, height: resource.height)]
                    : CandidateGenerator.resolutionLadder(
                        resource: resource, target: resize, options: options))
                    .filter { CompressionPlanner.canDecode(resource, target: $0, pixels: pixels) }
                generateJPEGCandidates(
                    ladder: ladder,
                    target: target,
                    targetImage: targetImage,
                    grayscale: grayscale,
                    jpegOptions: options,
                    gateClass: gateClass,
                    // Im Budget gibt es keine sichere Stufe darunter: Ohne das
                    // hielt die Suche bei einem q 0,50, das der Optimierer dann
                    // als Katastrophe verwarf, und q 0,75 kam nie zum Zug.
                    perceptualLimitIsGate: staysNative)
                // Klein misst auf dem feinen Raster strenger als Smart mit dem
                // Anker: Auf körnigen Bildern blieb Klein darüber größer als
                // Smart. Im Budget treten deshalb Smarts Stufen mit an, sobald
                // Klein nicht von selbst unter Smarts unterste Qualität kommt.
                // Es gelten Smarts Messung und Anker; der Optimierer wählt.
                if staysNative,
                   QualityGatePreset(ssimThreshold: options.ssimThreshold) == .small,
                   !hasCandidate(atOrBelow: ImageCompressionOptions.smart.qualityLadder.min() ?? 0) {
                    var smartLike = ImageCompressionOptions.smart
                    smartLike.jpegBackend = options.jpegBackend
                    generateJPEGCandidates(ladder: ladder, target: target, targetImage: targetImage,
                                           grayscale: grayscale, jpegOptions: smartLike,
                                           gateClass: gateClass, rungIndexOffset: ladder.count,
                                           perceptualLimitIsGate: true)
                }
                // Klein-Sicherheitsstufen (2026-09-30): Verletzt JEDER Klein-
                // Kandidat die perzeptuelle Katastrophen-Grenze, fehlte bisher
                // eine sichere Stufe – das Original blieb in voller Größe,
                // während Smart eine sichere höhere Auflösung fand (USGS-
                // Kacheln: feine Linien halten erst über 150 DPI). Klein
                // bekommt dann die Smart-Sicherheitsstufen; nur als Rückfall,
                // damit Klein im Regelfall nicht langsamer wird. Der
                // Optimierer entscheidet wie immer.
                if QualityGatePreset(ssimThreshold: options.ssimThreshold) == .small,
                   !hasSafeCandidate {
                    let safety = CandidateGenerator.smallSafetyLadder(
                        resource: resource, options: options)
                    let rungs = safety.rungs.filter {
                        !ladder.contains($0)
                            && CompressionPlanner.canDecode(resource, target: $0, pixels: pixels)
                    }
                    if let smartTarget = safety.smartTarget, !rungs.isEmpty {
                        // Gemessen am Raster der Politik, aus der die Stufen
                        // stammen (Smart-Ziel, P0.1-Regel): Auf dem gröberen
                        // Klein-Raster zerfielen feine Linien derselben
                        // Kandidaten messbar stärker – Smart nahm eine
                        // Kachel an, Klein verwarf die byte-identische.
                        generateJPEGCandidates(
                            ladder: rungs,
                            target: smartTarget,
                            targetImage: targetImage,
                            grayscale: grayscale,
                            jpegOptions: options,
                            gateClass: gateClass,
                            rungIndexOffset: ladder.count,
                            timeBudget: CandidateGenerator.fallbackTimeBudget,
                            budgetStart: ContinuousClock.now)
                    }
                    // Starkes Rauschen: Auch die Sicherheitsstufen scheitern mit
                    // Kleins Qualitäten an der Grenze. Das Original blieb dann in
                    // voller Größe, während Smart auf einen Bruchteil kam. Als
                    // letzter Rückfall tritt deshalb Smarts Ziel mit Smarts
                    // Qualitäten und Messung an; der Optimierer wählt.
                    //
                    // Masterplan N12/N34: auch dann, wenn eine Sicherheitsstufe
                    // besteht – mit eigenem gedeckeltem Budget statt endlos.
                    if let smartTarget = safety.smartTarget,
                       CompressionPlanner.canDecode(resource, target: smartTarget, pixels: pixels),
                       let smartImage = decodedRaster(for: smartTarget) {
                        var smartLike = ImageCompressionOptions.smart
                        smartLike.jpegBackend = options.jpegBackend
                        let smartRungs = CandidateGenerator.resolutionLadder(
                            resource: resource, target: smartTarget, options: smartLike)
                            .filter { CompressionPlanner.canDecode(resource, target: $0, pixels: pixels) }
                        generateJPEGCandidates(
                            ladder: smartRungs,
                            target: smartTarget,
                            targetImage: smartImage,
                            grayscale: grayscale,
                            jpegOptions: smartLike,
                            gateClass: gateClass,
                            rungIndexOffset: ladder.count + rungs.count,
                            timeBudget: CandidateGenerator.fallbackTimeBudget,
                            budgetStart: ContinuousClock.now)
                    }
                }
            }
        }

        // MARK: Smart v2 Stage 1 – Bildhebel

        /// Fügt die kalibrierten Smart-v2-Kandidaten hinzu. Rückgabe: true,
        /// wenn ein Hebel sein Gate gehalten hat und im Set steht.
        private mutating func addSmartV2Levers(imageClass: ImageClass,
                                               grayscale: Bool,
                                               targetImage: CGImage) -> Bool {
            guard !cancelled else { return false }
            let contentClass = classification?.contentClass ?? .unknown
            if SmartImageLever.cmykToSRGBAllowed(resource: resource, options: options) {
                return addSmartJPEGLever(kind: .cmykToSRGB, contentClass: contentClass)
            }
            guard SmartImageCalibration.applies(to: options), !grayscale,
                  SmartImageLever.rgbAllowed(resource: resource, options: options)
            else { return false }
            // Kleine Streifen (Legenden-Swatches, Icons) sparen als JPEG kaum
            // Bytes, verlieren aber bei 1× Schärfe: dort keine RGB-JPEG-Hebel.
            let jpegSized = SmartImageLever.rgbJPEGSized(resource)
            if imageClass == .photo {
                return jpegSized && addSmartJPEGLever(kind: .photo, contentClass: contentClass)
            }
            // Grafik: zuerst die Chart-Palette (≤ 256 Farben, schärfer als
            // JPEG); nur kontinuierliche Feingrafik (Drahtgitter, Renderings)
            // darf danach JPEG 4:4:4 versuchen.
            guard PaletteOptimizer.sampleExceedsPalette(targetImage, components: 3) else {
                return false   // ≤ 256 Farben: der exakte Palettenpfad übernimmt
            }
            if addSmartChartPalette(contentClass: contentClass) { return true }
            guard jpegSized, contentClass == .lineArt || contentClass == .unknown
                    || contentClass == .mixedRaster else { return false }
            return addSmartJPEGLever(kind: .fineGraphic, contentClass: contentClass)
        }

        /// Maskenpolitik der JPEG-Hebel: deckende Maske → ohne Auffüllen;
        /// lesbare Maske im Bildraster → Auffüllen; unlesbare Maske nur beim
        /// CMYK-Hebel auf Originalgröße (die Maske bleibt dort unverändert,
        /// Prototyp-geprüft), sonst kein Kandidat (fail closed).
        private func smartMaskPolicy(kind: SmartImageLever.Kind, target: PixelSize)
            -> (allowed: Bool, inpaint: Bool, mask: (data: Data, width: Int, height: Int)?, note: String) {
            guard resource.hasSoftMask else { return (true, false, nil, "none") }
            let native = PixelSize(width: resource.width, height: resource.height)
            guard let mask = pixels.softMask(for: resource) else {
                let ok = kind == .cmykToSRGB && target == native
                return (ok, false, nil, "unreadable")
            }
            if SmartImageLever.isOpaque(mask) { return (true, false, nil, "opaque") }
            guard mask.width == native.width, mask.height == native.height,
                  CompressionPlanner.canDecode(resource, target: native, pixels: pixels) else {
                return (false, false, nil, "mask-geometry")
            }
            return (true, true, mask, "inpaint")
        }

        private mutating func addSmartJPEGLever(kind: SmartImageLever.Kind,
                                                contentClass: ContentClass) -> Bool {
            let start = ContinuousClock.now
            let native = PixelSize(width: resource.width, height: resource.height)
            let leverDPI = kind == .cmykToSRGB
                ? SmartImageCalibration.cmykDPI(for: options) : kind.dpi
            let target = CompressionPlanner.plannedSize(for: resource, options: options,
                                                        dpi: leverDPI) ?? native
            guard target.width <= native.width, target.height <= native.height,
                  CompressionPlanner.canDecode(resource, target: target, pixels: pixels)
            else { return false }
            let policy = smartMaskPolicy(kind: kind, target: target)
            guard policy.allowed else {
                traceSmartLever(kind: kind.rawValue, target: target, bytes: nil,
                                outcome: nil, note: "mask \(policy.note)")
                return false
            }
            let variant = kind.variant(inpaint: policy.inpaint)
            let profile = kind == .cmykToSRGB ? pixels.cmykGateColorSpace(for: resource) : nil
            if kind == .cmykToSRGB, profile == nil { return false }
            let view = SmartImageLever.viewSize(for: resource)
            let workingStart = ContinuousClock.now
            defer { SpeedTrace.mark("gen.smartLeverTotalCum", since: start) }
            guard CompressionPlanner.canDecode(resource, target: view, pixels: pixels),
                  let working = SmartImageLever.workingImage(
                    resource: resource, target: target, variant: variant,
                    decode: { decodedRaster(for: $0) }, softMask: policy.mask,
                    cmykProfile: profile),
                  let referenceView = SmartImageLever.workingImage(
                    resource: resource, target: view, variant: variant,
                    decode: { decodedRaster(for: $0) }, softMask: policy.mask,
                    cmykProfile: profile) else {
                traceSmartLever(kind: kind.rawValue, target: target, bytes: nil,
                                outcome: nil, note: "decode-failed")
                return false
            }
            // s2-speed-q: zuerst eine Stufe UNTER der kalibrierten Qualität
            // (nur mit Reserve über allen Gates), dann die kalibrierte, bei
            // verfehltem Gate eine Stufe höher (`SmartImageLever.qualitySteps`).
            SpeedTrace.mark("gen.smartLeverWorkingCum", since: workingStart)
            let qualities = SmartImageLever.qualitySteps(for: kind, options: options)
            var accepted: (quality: Double, data: Data, outcome: SmartImageLever.GateOutcome)?
            // Stage 4 (Z4): Encode + gate of every step is a pure function of
            // its quality. With spare cores all steps run at once; the loop
            // below still walks them in order with the same breaks, traces and
            // first-accepted rule, so the chosen step and its bytes are those
            // of the serial run.
            let keepSourceValues = LibQPDFPixelSource.keepsSourceValues(resource)
            let gateClass = QualityGateClass(contentClass: contentClass)
            let originalLimit = originalBytes
            let evaluateStep: @Sendable (Double) -> (data: Data?, outcome: SmartImageLever.GateOutcome?) = {
                quality in
                guard let data = SmartImageLever.encode(working, quality: quality,
                                                        variant: variant) else { return (nil, nil) }
                guard originalLimit < 0 || data.count < originalLimit else { return (data, nil) }
                return (data, SmartImageLever.gate(
                    referenceView: referenceView, candidateJPEG: data,
                    keepSourceValues: keepSourceValues, gateClass: gateClass, kind: kind))
            }
            var precomputedSteps: [UInt64: (data: Data?, outcome: SmartImageLever.GateOutcome?)] = [:]
            if qualities.count > 1, ParallelWork.Slots.tryReserve(qualities.count - 1) {
                defer { ParallelWork.Slots.release(qualities.count - 1) }
                let results = ParallelWork.map(count: qualities.count, limit: qualities.count) {
                    evaluateStep(qualities[$0])
                }
                for (quality, result) in zip(qualities, results) {
                    precomputedSteps[quality.bitPattern] = result
                }
            }
            for quality in qualities where accepted == nil {
                let isProbe = quality < kind.quality
                let step = precomputedSteps[quality.bitPattern] ?? evaluateStep(quality)
                guard let data = step.data else { break }
                guard originalBytes < 0 || data.count < originalBytes else {
                    traceSmartLever(kind: kind.rawValue, target: target, bytes: data.count,
                                    outcome: nil, note: String(format: "never-grow q%.2f", quality))
                    break
                }
                guard let outcome = step.outcome else { break }
                let probeHeld = !isProbe || SmartImageLever.probeHasMargin(outcome, kind: kind)
                traceSmartLever(kind: kind.rawValue, target: target, bytes: data.count,
                                outcome: outcome,
                                note: String(format: "q%.2f", quality) + " mask \(policy.note)"
                                    + (isProbe ? (probeHeld ? " probe" : " probe-no-margin") : ""))
                if outcome.passed && probeHeld { accepted = (quality, data, outcome) }
            }
            guard let accepted else { return false }
            let data = accepted.data
            let outcome = accepted.outcome
            let quality = accepted.quality
            let m = outcome.measurement
            let candidateKind = CandidateKind.jpeg(target: target, quality: quality,
                                                   backend: .mozjpeg, grayscale: false)
            let action = ImageCompressionAction.jpeg(
                objectID: objectID, target: target, selectedQuality: quality,
                grayscale: false, expectedSSIM: m.globalSSIM,
                originalEncodedBytes: originalBytes, expectedEncodedBytes: data.count,
                variant: variant)
            appendSmartLever(
                id: CandidateID("smartv2-\(kind.rawValue)-\(objectID.objectNumber)-"
                    + "\(objectID.generation)"),
                kind: candidateKind, bytes: data.count, measurement: m,
                runtimeMs: stageMs(since: start),
                workingBytes: CandidateGenerator.workingBytes(for: target, components: 4),
                reason: "Smart v2 \(kind.rawValue): \(target.width)×\(target.height), "
                    + String(format: "q%.2f", quality)
                    + (variant.chroma444 ? " 4:4:4" : " 4:2:0")
                    + (variant.cmykToSRGB ? ", ColorSync CMYK→sRGB" : "")
                    + (variant.inpaintTransparent ? ", Maske aufgefüllt" : ""),
                action: action, payload: data)
            return true
        }

        /// Chart-Palette: ≤ 256 Farben (Median-Cut, ohne Dithering) bei
        /// 250 ppi, /Indexed + PNG-Prädiktor 15. Fehler-Gate p99,9 ≤ 40,
        /// Mittel ≤ 3, dazu Katastrophen-Floor und Smart-Zelle der Klasse.
        private mutating func addSmartChartPalette(contentClass: ContentClass) -> Bool {
            let start = ContinuousClock.now
            let native = PixelSize(width: resource.width, height: resource.height)
            let target = CompressionPlanner.plannedSize(
                for: resource, options: options,
                dpi: SmartImageCalibration.chartPaletteDPI) ?? native
            guard target.pixelCount <= PaletteOptimizer.fullVerificationPixelCap,
                  CompressionPlanner.canDecode(resource, target: target, pixels: pixels),
                  let input = decodedRaster(for: target),
                  let resized = ImageResampler.resize(input, to: target, components: 3)
            else { return false }
            guard case .success(let encoded) = PaletteOptimizer.encodeQuantized(
                    resized, dither: false, errorGate: .smartChart),
                  let measurement = encoded.quality else {
                traceSmartLever(kind: "chart-palette", target: target, bytes: nil,
                                outcome: nil, note: "palette-gate")
                return false
            }
            let gateClass = QualityGateClass(contentClass: contentClass)
            var failure: String?
            if case .fail(let v) = QualityGates.qualityVerdict(
                policy: .catastrophicFloors(for: gateClass), measurement: measurement) {
                failure = "catastrophic \(v)"
            } else if case .fail(let v) = QualityGates.qualityVerdict(
                policy: .policy(preset: .smart, imageClass: gateClass),
                measurement: measurement) {
                failure = "smart-floor \(v)"
            } else if originalBytes >= 0, encoded.indexStream.count >= originalBytes {
                failure = "never-grow"
            }
            traceSmartLever(kind: "chart-palette", target: target,
                            bytes: encoded.indexStream.count,
                            outcome: SmartImageLever.GateOutcome(
                                measurement: measurement, maxTileDeltaE76: nil,
                                passed: failure == nil, failure: failure),
                            note: "entries \(encoded.paletteEntries)")
            guard failure == nil else { return false }
            let kind = CandidateKind.indexedFlate(target: target,
                                                  paletteEntries: encoded.paletteEntries,
                                                  bitsPerComponent: encoded.bitsPerComponent)
            let action = ImageCompressionAction.indexed(
                objectID: objectID, target: target,
                bitsPerComponent: encoded.bitsPerComponent,
                paletteComponents: encoded.components, palette: encoded.palette,
                originalEncodedBytes: originalBytes,
                expectedEncodedBytes: encoded.indexStream.count,
                quantized: true, dithered: false)
            appendSmartLever(
                id: CandidateID("smartv2-palette-\(objectID.objectNumber)-\(objectID.generation)"),
                kind: kind, bytes: encoded.indexStream.count, measurement: measurement,
                runtimeMs: stageMs(since: start),
                workingBytes: PaletteOptimizer.workingBytes(pixelCount: target.pixelCount,
                                                            components: 3),
                reason: "Smart v2 Chart-Palette (\(encoded.paletteEntries) Farben, "
                    + "\(encoded.bitsPerComponent) bpc, Predictor 15, "
                    + "\(target.width)×\(target.height))",
                action: action, payload: encoded.indexStream)
            return true
        }

        /// Nimmt einen Hebel-Kandidaten mit eigener ID auf (keine Kollision
        /// mit Leiter-IDs). Volles Budget: verdrängt den größten
        /// verlustbehafteten Kandidaten, sofern der größer ist.
        private mutating func appendSmartLever(id: CandidateID, kind: CandidateKind,
                                               bytes: Int,
                                               measurement: QualityGateMeasurement,
                                               runtimeMs: Double, workingBytes: Int64,
                                               reason: String,
                                               action: ImageCompressionAction,
                                               payload: Data) {
            if !hasSearchBudget {
                let evictable = transforms.indices.filter { !transforms[$0].candidate.isLossless }
                guard let largest = evictable.max(by: {
                    transforms[$0].candidate.metrics.encodedBytes
                        < transforms[$1].candidate.metrics.encodedBytes
                }), transforms[largest].candidate.metrics.encodedBytes > bytes else { return }
                transforms.remove(at: largest)
            }
            let candidate = CompressionCandidate(
                id: id, objectID: objectID, kind: kind,
                metrics: CandidateMetrics(
                    encodedBytes: bytes,
                    globalSSIM: measurement.globalSSIM,
                    p05TileSSIM: measurement.p05TileSSIM,
                    edgeScore: measurement.edgeWeightedScore,
                    textScore: measurement.textRegionScore,
                    deltaE76: measurement.meanDeltaE76,
                    psnr: measurement.psnr,
                    expectedRuntimeMs: runtimeMs,
                    expectedPeakWorkingBytes: workingBytes,
                    compatibilityRisk: CandidateGenerator.compatibilityRisk(kind),
                    semanticRisk: CandidateGenerator.semanticRisk(kind, measurement: measurement)),
                isLossless: false, pages: pages, reason: reason)
            transforms.append((candidate, action, payload))
            keepReason = .noSizeBenefit
        }

        /// Opt-in JSONL (PDFTOOLS_JPEG_SEARCH_TRACE): Hebel-Entscheidungen.
        private func traceSmartLever(kind: String, target: PixelSize, bytes: Int?,
                                     outcome: SmartImageLever.GateOutcome?, note: String) {
            let env = ProcessInfo.processInfo.environment
            guard let path = env["PDFTOOLS_JPEG_SEARCH_TRACE"]
                    ?? env["TEST_RUNNER_PDFTOOLS_JPEG_SEARCH_TRACE"], !path.isEmpty else { return }
            let directory = URL(fileURLWithPath: path, isDirectory: true)
            var row: [String: Any] = [
                "object": "\(objectID.objectNumber) \(objectID.generation)",
                "lever": kind, "pages": pages, "width": target.width, "height": target.height,
                "source_width": resource.width, "source_height": resource.height,
                "source_bytes": originalBytes, "note": note]
            if let dpi = resource.effectiveDPI { row["source_dpi"] = dpi }
            if let bytes { row["bytes"] = bytes }
            if let outcome {
                let m = outcome.measurement
                row["passed"] = outcome.passed
                if let failure = outcome.failure { row["failure"] = failure }
                row["ssim"] = m.globalSSIM; row["tile_p05"] = m.p05TileSSIM
                row["edge"] = m.edgeWeightedScore
                if let t = m.textRegionScore { row["text"] = t }
                if let d = m.meanDeltaE76 { row["delta_e"] = d }
                if let w = m.worstTileSSIM { row["worst_tile"] = w }
                if let r = m.peakChromaRetention, r.isFinite { row["chroma_retention"] = r }
                if let t = outcome.maxTileDeltaE76 { row["tile_delta_e"] = t }
            }
            do {
                try FileManager.default.createDirectory(at: directory,
                                                        withIntermediateDirectories: true)
                var data = try JSONSerialization.data(withJSONObject: row, options: [.sortedKeys])
                data.append(10)
                let file = directory.appendingPathComponent(
                    "lever-\(objectID.objectNumber)-\(objectID.generation).jsonl")
                if !FileManager.default.fileExists(atPath: file.path) {
                    try data.write(to: file)
                } else {
                    let handle = try FileHandle(forWritingTo: file)
                    defer { try? handle.close() }
                    try handle.seekToEnd(); try handle.write(contentsOf: data)
                }
            } catch { NSLog("Smart lever trace failed: %@", String(describing: error)) }
        }

        /// CMYK-Pfad (§9.8): YCCK-Kandidat + 6b-Repack-Barriere oder
        /// verlustfreier Resize – beides aus den bestehenden Funktionen.
        private mutating func runCMYKPath(target: PixelSize,
                                          targetImage: CGImage) {
            if CMYKReencode.lossyAllowed(resource: resource, options: options) {
                let barrier = CompressionPlanner.repackBarrier(
                    resource: resource, pixels: pixels)
                // Verlustfreier 6b-Repack als Kandidat – er wird executor-
                // seitig für jedes behaltene DCT-Bild gefahren und ist der
                // Race-Gegner des YCCK-Kandidaten. (KEEP selbst wird dann mit
                // den Originalbytes bewertet – der Repack zählt nur einmal.)
                if resource.filters == [.dct], barrier != Int.max {
                    add(kind: .jpegRepack(progressive: true), isLossless: true,
                        data: nil, measurement: nil, runtimeMs: 0, workingBytes: 0,
                        reason: "verlustfreier 6b-Repack des Originals",
                        action: .keep(objectID: objectID, reason: .noSizeBenefit,
                                      originalEncodedBytes: originalBytes),
                        bytes: barrier)
                }
                let outcome = CompressionPlanner.planCMYKReencode(
                    resource: resource, image: targetImage, target: target,
                    pixels: pixels, options: options)
                if case .cmykJpegReencode(_, let cmykTarget, let quality, _, _) =
                    outcome.0 {
                    keepReason = .noSizeBenefit
                    add(kind: .cmykJPEG(target: cmykTarget, quality: quality),
                        isLossless: false, data: outcome.1, measurement: nil,
                        runtimeMs: 0,
                        workingBytes: CandidateGenerator.workingBytes(
                            for: cmykTarget, components: 4),
                        reason: "YCCK-Kandidat hielt ΔE-Gate und Größen-Race (§9.8)",
                        action: outcome.0)
                    return
                } else if case .keep(_, let reason, _) = outcome.0 {
                    keepReason = reason
                }
                // Native-size non-DCT inputs used to be KEEP. A failed gate
                // must not introduce a new Flate/16-bit conversion fallback.
                if CMYKReencode.expandedSmartAllowed(resource: resource, options: options),
                   target == PixelSize(width: resource.width, height: resource.height) {
                    return
                }
                guard CMYKReencode.fallsBackToLosslessResize(options: options) else {
                    return
                }
            }
            guard let display = CMYKReencode.displaySamples(targetImage,
                                                            resource: resource) else {
                keepReason = .decodeFailed
                return
            }
            let outcome = CompressionPlanner.planLosslessResize(
                resource: resource, image: display, target: target,
                grayscale: false)
            record(action: outcome.0, payload: outcome.1,
                   kind: .flate(target: target, grayscale: false, predictor: true),
                   workingBytes: CandidateGenerator.workingBytes(for: target,
                                                                 components: 4))
        }

        /// Exact-Palette-Kandidat (§9.6, V2-3b).
        ///
        /// Klassen-Gate: nur die Screenshot-/LineArt-/Chart-Sicht. Die
        /// Legacy-Grafiksicht mappt auf `.screenshot`, damit der Kandidat
        /// auch ohne `.v2`-Klassifikator entsteht; `.unknown` heißt: der
        /// V2-Klassifikator hat nicht entschieden – dann zählt die Route
        /// (dieser Zweig wird ausschließlich für Graphics-Bilder erreicht).
        /// Foto-/Scan-Klassen bekommen keinen Palette-Pfad (keine
        /// Farbreduktion im Smart-Pfad).
        ///
        /// Die Kandidaten Bytes sind der Flate-Strom der GEPACKTEN Indizes;
        /// die Palette selbst liegt in der Action (klein, Plan bleibt
        /// selbstbeschreibend). `add` erzwingt Never-Grow gegenüber dem
        /// Original; gegen KEEP und Flate entscheidet die Planner-Wahl.
        private mutating func addIndexedCandidate(target: PixelSize,
                                                  targetImage: CGImage,
                                                  grayscale: Bool) {
            // Graue Grafik im Budget nur als Flate: Die exakte Palette ist zwar
            // bitgleich, aber PDFKit glättet indizierte Bilder beim Verkleinern
            // nicht. Gemessen: 2 bit statt 8 bit, 252 DPI, Ansicht 150 DPI →
            // 5,9 % geänderte Fläche, Tinte um 3 % verschoben.
            guard !isGrayGraphicsWithinBudget else { return }
            guard let contentClass = classification?.contentClass,
                  contentClass == .screenshot || contentClass == .lineArt
                      || contentClass == .chart || contentClass == .unknown
              else { return }

            let components = grayscale ? 1 : 3
            // Dieselbe Pixelherleitung wie der Flate-Konkurrent: derselbe
            // Resize-Aufruf, dieselben Zielraster – sonst wäre der Race
            // unfair und die Executor-Rekodierung nicht deterministisch.
            guard let resized = ImageResampler.resize(targetImage, to: target,
                                                      components: components)
            else { return }

            let start = ContinuousClock.now
            switch PaletteOptimizer.encodeExact(resized, components: components) {
            case .success(let encoded):
                guard let measurement = sourceMeasurement(target: target, components: components)
                else { return }
                let action = ImageCompressionAction.indexed(
                    objectID: objectID, target: target,
                    bitsPerComponent: encoded.bitsPerComponent,
                    paletteComponents: encoded.components,
                    palette: encoded.palette,
                    originalEncodedBytes: originalBytes,
                    expectedEncodedBytes: encoded.indexStream.count,
                    quantized: false,
                    dithered: false)
                _ = add(kind: .indexedFlate(target: target,
                                            paletteEntries: encoded.paletteEntries,
                                            bitsPerComponent: encoded.bitsPerComponent),
                        isLossless: false, data: encoded.indexStream,
                        measurement: measurement, runtimeMs: stageMs(since: start),
                        workingBytes: PaletteOptimizer.workingBytes(
                            pixelCount: target.pixelCount, components: components),
                        reason: "exakte Palette (\(encoded.paletteEntries) Farben, "
                            + "\(encoded.bitsPerComponent) bpc), bitgenau "
                            + "verifiziert (§9.6)",
                        action: action)
            case .verificationFailed:
                // Gate-Verweigerung sichtbar machen – der KEEP-Grund erklärt,
                // WARUM es keinen Palette-Kandidaten gibt.
                keepReason = .paletteGateFailed
            case .tooManyColors, .encodeFailed:
                break
            }

            // Quantisiert (lossy, NUR Small/Target-Size): Median-Cut plus
            // Dithering-Variante als zwei Kandidaten. Die Messung läuft im
            // Optimizer (volle Preset-Floors + Pareto + Perceptual wie JPEG);
            // Grau braucht den Pfad nie (8-bit-Grau hat ≤ 256 Stufen und
            // läuft immer exakt).
            // Nur kleine Bilder (2026-10-01): Über Screenshots, Vektor,
            // Mischinhalt und eine Karte gewann die quantisierte Palette 6 von
            // 486 Bildern (5,7 KB von 8 MB) – alle ≤ 66 × 66 px am Ziel. Auf
            // großen Kartenkacheln kostete sie ~40 % der Klein-Kandidatensuche
            // und verlor gegen JPEG; vier Karten liefen dadurch ins Zeitlimit.
            //
            // Eine Palettenquelle ist davon ausgenommen: Sie hatte schon nur
            // wenige Farben, verkleinert entstehen bloss Kantentöne, und ein
            // Byte je Bildpunkt ist ihr natürliches Format. Sie ist zudem selten
            // genug, dass die Laufzeit nicht zählt.
            if allowsQuantizedPalette, !grayscale,
               target.pixelCount <= CandidateGenerator.maximumQuantizedPalettePixels
                || resource.colorSpace == .indexed {
                addQuantizedCandidates(target: target, resized: resized)
            }
        }

        /// Median-Cut-Kandidaten (plain + gedithert) mit voller Messung.
        /// Klassen-Gate wie exakt (Aufrufer prüft); Preset-Schranke
        /// (`allowsQuantizedPalette`) prüft der Aufrufer ebenfalls.
        private mutating func addQuantizedCandidates(target: PixelSize,
                                                     resized: CGImage) {
            for dither in [false, true] {
                if !hasSearchBudget { break }
                let start = ContinuousClock.now
                guard case .success(let encoded) =
                        PaletteOptimizer.encodeQuantized(resized,
                                                         dither: dither),
                      let measurement = encoded.quality else {
                    continue
                }
                // Never-Grow wie überall (der Optimizer prüft es erneut nach).
                guard originalBytes < 0
                        || encoded.indexStream.count < originalBytes else {
                    continue
                }
                let perceptual = encoded.edgeIntroduction.map {
                    PerceptualScore.score(measurement: measurement,
                                          edgeIntroduction: $0)
                }
                let base = "\(objectID.objectNumber)-\(objectID.generation)"
                let id = CandidateID("indexed-q-\(base)"
                    + "-e\(encoded.paletteEntries)-b\(encoded.bitsPerComponent)"
                    + (dither ? "-d" : ""))
                let kind = CandidateKind.indexedFlate(
                    target: target, paletteEntries: encoded.paletteEntries,
                    bitsPerComponent: encoded.bitsPerComponent)
                let candidate = CompressionCandidate(
                    id: id,
                    objectID: objectID,
                    kind: kind,
                    metrics: CandidateMetrics(
                        encodedBytes: encoded.indexStream.count,
                        globalSSIM: measurement.globalSSIM,
                        p05TileSSIM: measurement.p05TileSSIM,
                        edgeScore: measurement.edgeWeightedScore,
                        textScore: measurement.textRegionScore,
                        deltaE76: measurement.meanDeltaE76,
                        psnr: measurement.psnr,
                        expectedRuntimeMs: stageMs(since: start),
                        expectedPeakWorkingBytes:
                            PaletteOptimizer.workingBytes(
                                pixelCount: target.pixelCount, components: 3),
                        compatibilityRisk: CandidateGenerator.compatibilityRisk(kind),
                        semanticRisk: CandidateGenerator.semanticRisk(
                            kind, measurement: measurement),
                        perceptualScore: perceptual),
                    isLossless: false,
                    pages: pages,
                    reason: "quantisierte Palette (Median-Cut, "
                        + "\(encoded.paletteEntries) Farben, "
                        + "\(encoded.bitsPerComponent) bpc"
                        + (dither ? ", gedithert" : "")
                        + ", verlustbehaftet, nur Small/Target)")
                let action = ImageCompressionAction.indexed(
                    objectID: objectID, target: target,
                    bitsPerComponent: encoded.bitsPerComponent,
                    paletteComponents: encoded.components,
                    palette: encoded.palette,
                    originalEncodedBytes: originalBytes,
                    expectedEncodedBytes: encoded.indexStream.count,
                    quantized: true,
                    dithered: dither)
                transforms.append((candidate, action, encoded.indexStream))
            }
        }

        // MARK: JPEG-Kandidaten (§9.2–9.4)

        /// Erzeugt die JPEG-Kandidaten über die Auflösungsleiter: je Stufe
        /// ein Bracketed-Search-Fenster (§9.3) gegen die stufeneigene
        /// Referenz; nur PASS-Stufen werden Kandidaten (Never-Grow und
        /// Budget inklusive).
        private mutating func generateJPEGCandidates(
            ladder: [PixelSize],
            target: PixelSize,
            targetImage: CGImage,
            grayscale: Bool,
            jpegOptions: ImageCompressionOptions,
            gateClass: QualityGateClass,
            rungIndexOffset: Int = 0,
            perceptualLimitIsGate: Bool = false,
            timeBudget: Duration = CandidateGenerator.ladderTimeBudget,
            budgetStart: ContinuousClock.Instant? = nil) {

            var sawPassingRung = false
            var bestFailedSSIM: Double?
            var measuredAnything = false

            // Sonde zuerst (2026-10-19), VOR Originalstichprobe und Smart-
            // Anker (die kosten eine Kodierung samt Messung): Die KLEINSTE
            // Stufe wird einmal mit der NIEDRIGSTEN Qualität kodiert – ohne
            // Dekodieren des Ergebnisses, ohne Gate. Jede andere Stufe hat
            // mehr Pixel oder mehr Qualität und wird damit größer; die Sonde
            // ist die Untergrenze dessen, was die Suche liefern kann. Ist
            // schon sie nicht kleiner als das Original, entfällt die Suche
            // und KEEP bleibt. Ist sie kleiner, läuft die Leiter unverändert
            // – die Sonde entscheidet nie gegen einen Kandidaten, nur gegen
            // vergebliche Versuche. Euklid-Scan (306 Seiten JPX + JBIG2,
            // Smart): zehn Kodierungen je Bild, die kleinste doppelt so groß
            // wie das Original, 106 s für 1 %.
            let smallestRung = ladder.min { $0.width * $0.height < $1.width * $1.height }
            if let smallestRung {
                var verdict: String?
                for probeRung in probeRungs(smallest: smallestRung) {
                    guard let probe = probe(rung: probeRung, target: target,
                                            targetImage: targetImage, grayscale: grayscale,
                                            jpegOptions: jpegOptions,
                                            bound: originalBytes) else { break }
                    if Self.probeExceeds(probe, bound: originalBytes) {
                        traceJPEG(target: probeRung, result: probe,
                                  disposition: "probe-no-size-benefit")
                        verdict = "skip"
                        break
                    }
                    traceJPEG(target: probeRung, result: probe, disposition: "probe-continue")
                }
                if verdict == "skip" {
                    for skipped in ladder {
                        traceJPEG(target: skipped, result: nil, disposition: "probe-skipped")
                    }
                    store.pixelCache.releaseLevels(of: objectID, keeping: [])
                    keepReason = .noSizeBenefit
                    return
                }
            }

            let source = referenceSize.flatMap { native in
                decodedRaster(for: native).flatMap { decoded in
                    options.forceGrayscale
                        ? ImageResampler.resize(decoded, to: native, components: 1)
                        : decoded
                }
            }
            let sourceSample = source.flatMap {
                CandidateGenerator.referenceSample(original: $0, target: target,
                                                   fine: CandidateGenerator.measuresFine(jpegOptions))
            }
            if case .adaptive = jpegOptions.qualityPolicy, sourceSample == nil {
                keepReason = .decodeFailed
                return
            }

            let anchorCheck = source.flatMap {
                smartAnchorCheck(source: $0, target: target, targetImage: targetImage,
                                 grayscale: grayscale, jpegOptions: jpegOptions)
            }

            // V2-Maps-Perf – Ebenen je Stufe (JPX: cp_reduce-Stufe, sonst 0):
            // Nach jeder Stufe werden Ebenen freigegeben, die keine künftige
            // Stufe mehr braucht (Blatt-Freigabe; Budget-Politik des Caches).
            let levels = ladder.map { pixels.decodeLevel(for: resource, target: $0) }

            // Laufzeit (Sichtabnahme 2026-10-12): Die Leiter wird von der
            // KLEINSTEN Stufe aufwärts gesucht. Der Optimierer nimmt den
            // kleinsten zulässigen Kandidaten (§10.6); hat eine Stufe einen
            // Kandidaten geliefert, kann eine Stufe mit mindestens doppelt so
            // vielen Pixeln nie kleiner werden – sie wird nicht mehr kodiert.
            // Vorher kostete ein 12-MP-Foto drei Kodierungen in voller
            // Auflösung, die nie gewannen. Kandidaten-IDs behalten ihren
            // Leiterindex, die Ausgabe bleibt byteidentisch (Smoke-Vergleich
            // per SHA-256).
            let order = ladder.indices.sorted {
                ladder[$0].width * ladder[$0].height < ladder[$1].width * ladder[$1].height
            }
            var pending = Set(order)
            var smallestPassingPixels: Int?
            var smallestSafePassingBytes: Int?
            for rungIndex in order {
                if cancelled { break }
                let rung = ladder[rungIndex]
                pending.remove(rungIndex)
                if !hasSearchBudget {
                    for skipped in pending.sorted() {
                        traceJPEG(target: ladder[skipped], result: nil, disposition: "budget-skipped")
                    }
                    break
                }
                // Masterplan C3/N27/N34: Zeitbudget je Bild bzw. eigenes
                // gedeckeltes Budget für die Klein-Rückfälle (`budgetStart`).
                let effectiveStart = budgetStart ?? startedAt
                if !sawPassingRung, (budgetStart != nil || !hasPassingLossyCandidate),
                   ContinuousClock.now - effectiveStart > timeBudget {
                    for skipped in [rungIndex] + pending.sorted() {
                        traceJPEG(target: ladder[skipped], result: nil, disposition: "time-budget-skipped")
                    }
                    break
                }
                let rungPixels = rung.width * rung.height
                if let best = smallestPassingPixels, rungPixels >= 2 * best {
                    traceJPEG(target: rung, result: nil, disposition: "dominated-skipped")
                    continue
                }
                if let anchorCheck, let safeBytes = smallestSafePassingBytes,
                   safeBytes < anchorCheck.anchorBytes,
                   let best = smallestPassingPixels, rungPixels > best {
                    traceJPEG(target: rung, result: nil, disposition: "anchor-dominated-skipped")
                    continue
                }
                let candidatesBefore = transforms.count

                // Referenz der Stufe: das bereits dekodierte Zielraster für
                // den Legacy-Zielrung, sonst das Cached-Raster der Ebene
                // (JPX reduziert direkt auf 1/2^N – derselbe Aufruf wie der
                // Executor beim deterministischen Neukodieren).
                let decoded: CGImage?
                if rung == target {
                    decoded = targetImage
                } else {
                    decoded = decodedRaster(for: rung)
                }
                guard let decodedImage = decoded,
                      let reference = ImageResampler.resize(decodedImage, to: rung,
                                                            grayscale: grayscale)
                else {
                    traceJPEG(target: rung, result: nil, disposition: "decode-failed")
                    continue
                }

                let policy = jpegPolicy(jpegOptions: jpegOptions,
                                        reference: reference,
                                        gateClass: gateClass)
                let rungs = autoreleasepool {
                    BracketedJPEGSearch.run(reference: reference,
                                            grayscale: grayscale,
                                            backend: jpegOptions.jpegBackend,
                                            policy: policy,
                                            sourceSample: sourceSample,
                                            anchorCheck: anchorCheck,
                                            reuseTargetAnchor: rung == target,
                                            perceptualLimitIsGate: perceptualLimitIsGate)
                }
                for rungResult in rungs {
                    measuredAnything = true
                    if !rungResult.passed {
                        traceJPEG(target: rung, result: rungResult, disposition: "quality-rejected")
                        if let ssim = rungResult.measurement?.globalSSIM {
                            bestFailedSSIM = max(bestFailedSSIM ?? 0, ssim)
                        }
                        continue
                    }
                    sawPassingRung = true
                    guard originalBytes < 0
                            || rungResult.data.count < originalBytes else {
                        traceJPEG(target: rung, result: rungResult, disposition: "no-size-benefit")
                        // PASS, aber kein Größenvorteil → KEEP mit
                        // noSizeBenefit (Legacy-Semantik).
                        continue
                    }
                    // Avoid another lossy generation for marginal native-size savings.
                    if case .adaptive = jpegOptions.qualityPolicy,
                       rung.width == resource.width, rung.height == resource.height,
                       !grayscale, originalBytes > 0,
                       Double(rungResult.data.count) > Double(originalBytes) * 0.90 {
                        traceJPEG(target: rung, result: rungResult, disposition: "marginal-native-saving")
                        continue
                    }
                    if isWastefulJPEGWithinBudget, originalBytes > 0,
                       Double(rungResult.data.count) > Double(originalBytes)
                            * CandidateGenerator.nativeReencodeMaximumRatio {
                        traceJPEG(target: rung, result: rungResult, disposition: "native-reencode-no-leverage")
                        continue
                    }
                    traceJPEG(target: rung, result: rungResult, disposition: "candidate")
                    appendJPEGCandidate(rungResult: rungResult, rung: rung,
                                        rungIndex: rungIndexOffset + rungIndex,
                                        grayscale: grayscale,
                                        jpegOptions: jpegOptions)
                    if (rungResult.perceptualScore ?? 0) <= PerceptualScore.catastrophicLimit {
                        smallestSafePassingBytes = min(smallestSafePassingBytes ?? .max,
                                                       rungResult.data.count)
                    }
                }
                if transforms.count > candidatesBefore {
                    smallestPassingPixels = min(smallestPassingPixels ?? .max, rungPixels)
                }

                // Blatt-Freigabe: Ebenen noch ausstehender Stufen bleiben,
                // alles Übrige der Ressource fliegt (Zielraster selbst lebt
                // im Session-Handle `targetImage` weiter).
                store.pixelCache.releaseLevels(
                    of: objectID, keeping: Set(pending.map { levels[$0] }))
            }

            // KEEP-Grund aus dem Suchverlauf (Legacy-Semantik, soweit
            // abgeleitet): PASS vorhanden, aber kein Größenvorteil →
            // noSizeBenefit; nichts PASSendes, aber Messungen →
            // qualityRejected; sonst decodeFailed.
            if sawPassingRung {
                keepReason = .noSizeBenefit
            } else if let best = bestFailedSSIM {
                keepReason = .qualityRejected(bestSSIM: best)
            } else if measuredAnything {
                keepReason = .decodeFailed
            }
        }

        private func hasCandidate(atOrBelow quality: Double) -> Bool {
            transforms.contains {
                if case .jpeg(_, let selected, _, _) = $0.candidate.kind { return selected <= quality }
                return false
            }
        }

        /// Sonde (2026-10-19): EINE Kodierung von `rung` mit der niedrigsten
        /// Qualität der Politik – ohne Dekodieren des Ergebnisses, ohne Gate.
        /// `nil`: Die Sonde gilt nicht (verlustfreie Quelle, feste Qualität
        /// – dort ist die Suche selbst nur eine Kodierung –, unbekannte
        /// Originalgröße) oder war nicht kodierbar; dann läuft die Leiter
        /// wie bisher. Das dekodierte Raster der Stufe bleibt im Cache und
        /// dient der Leiter, falls sie folgt.
        private func probe(rung: PixelSize, target: PixelSize, targetImage: CGImage,
                           grayscale: Bool, jpegOptions: ImageCompressionOptions,
                           bound: Int)
            -> JPEGSearchRung? {
            // C3: auch bei fester Qualität (Eigene) – dann ist sie die einzige
            // Stufe und damit selbst die Untergrenze.
            let quality: Double
            switch jpegOptions.qualityPolicy {
            case .adaptive(let ladderQ, _):
                guard let lowest = ladderQ.min() else { return nil }
                quality = lowest
            case .fixed(let fixed):
                quality = fixed
            }
            guard originalBytes > 0, CandidateGenerator.probeApplies(to: resource) else { return nil }
            let start = ContinuousClock.now
            let decoded = rung == target ? targetImage : decodedRaster(for: rung)
            guard let decoded else { return nil }
            // Trifft das Dekodierraster die Stufe schon (JPX-Reduktions-
            // stufe), wird es direkt kodiert – die Verkleinerung über
            // CoreGraphics kostete mehr als die Dekodierung selbst.
            let reference: CGImage?
            if !grayscale, decoded.width == rung.width, decoded.height == rung.height {
                reference = decoded
            } else {
                reference = ImageResampler.resize(decoded, to: rung, grayscale: grayscale)
            }
            guard let reference else { return nil }
            // Fast MozJPEG probe first (~10x faster): if fastSearch is already
            // below the skip bound, full trellis will be even smaller. Confirm
            // with full MozJPEG only when fastSearch exceeds the bound.
            if jpegOptions.jpegBackend == .mozjpeg,
               let fastData = ImageResampler.encodeJPEG(reference, quality: quality,
                                                        backend: .mozjpeg,
                                                        mozjpegMode: .fastSearch) {
                let fastProbe = JPEGSearchRung(quality: quality, data: fastData,
                                               measurement: nil, passed: false,
                                               runtimeMs: stageMs(since: start))
                if !Self.probeExceeds(fastProbe, bound: bound) {
                    return fastProbe
                }
            }
            guard let data = ImageResampler.encodeJPEG(reference, quality: quality,
                                                       backend: jpegOptions.jpegBackend)
            else { return nil }
            return JPEGSearchRung(quality: quality, data: data, measurement: nil,
                                  passed: false, runtimeMs: stageMs(since: start))
        }

        /// Sondenstufen, billig zuerst: Für JPX die nächstkleinere
        /// Dekodierstufe (cp_reduce, kommt ohne Verkleinerung direkt vom
        /// Decoder), sofern sie mindestens ein Viertel der Pixel der
        /// kleinsten Leiterstufe hat; danach die Stufe selbst. Weniger Pixel
        /// bedeuten weniger Bytes, die reduzierte Sonde ist also ein
        /// SCHWÄCHERER Test: Sagt sie „kleiner“, entscheidet die Stufe selbst.
        private func probeRungs(smallest: PixelSize) -> [PixelSize] {
            var rungs: [PixelSize] = []
            if resource.terminalFilter == .jpx {
                var reduce = 1
                while reduce <= 5 {
                    let size = PixelSize(
                        width: (resource.width + (1 << reduce) - 1) >> reduce,
                        height: (resource.height + (1 << reduce) - 1) >> reduce)
                    if size.width * size.height < smallest.width * smallest.height {
                        if Double(size.width * size.height)
                            >= 0.25 * Double(smallest.width * smallest.height) {
                            rungs.append(size)
                        }
                        break
                    }
                    reduce += 1
                }
            }
            rungs.append(smallest)
            return rungs
        }

        /// `bound` ist die kleinste Bytezahl, die KEIN Kandidat mehr sein
        /// könnte (Original bzw. Original × Größenhebel). Erreicht die Sonde
        /// sie samt Toleranz, kann keine Stufe der Suche darunter liegen.
        private static func probeExceeds(_ probe: JPEGSearchRung, bound: Int) -> Bool {
            Double(probe.data.count) >= Double(bound) * CandidateGenerator.probeMargin
        }

        /// Opt-in JSONL diagnostics, including rejected and unvisited search levels.
        /// One file per resource avoids interleaved writes from concurrent images.
        private func traceJPEG(target: PixelSize, result: JPEGSearchRung?, disposition: String) {
            let env = ProcessInfo.processInfo.environment
            guard let path = env["PDFTOOLS_JPEG_SEARCH_TRACE"]
                    ?? env["TEST_RUNNER_PDFTOOLS_JPEG_SEARCH_TRACE"], !path.isEmpty else { return }
            let directory = URL(fileURLWithPath: path, isDirectory: true)
            do {
                try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
                var row: [String: Any] = [
                    "object": "\(objectID.objectNumber) \(objectID.generation)",
                    "pages": pages, "width": target.width, "height": target.height,
                    "source_width": resource.width, "source_height": resource.height,
                    "source_bytes": originalBytes, "disposition": disposition,
                    "retained_candidates": transforms.count]
                if let dpi = resource.effectiveDPI { row["source_dpi"] = dpi }
                if let result {
                    row["quality"] = result.quality
                    row["bytes"] = result.data.count
                    row["passed"] = result.passed
                    row["runtime_ms"] = result.runtimeMs
                    row["perceptual_score"] = result.perceptualScore
                    if let m = result.measurement {
                        row["ssim"] = m.globalSSIM; row["tile_p05"] = m.p05TileSSIM
                        row["edge"] = m.edgeWeightedScore; row["text"] = m.textRegionScore
                        row["delta_e"] = m.meanDeltaE76
                        row["peak_delta_e"] = m.peakDeltaE76
                        row["peak_chroma_retention"] = m.peakChromaRetention
                        row["worst_tile"] = m.worstTileSSIM
                        row["worst_edge_tile"] = m.worstEdgeTileSSIM
                        if m.psnr.isFinite { row["psnr"] = m.psnr }
                    }
                }
                var data = try JSONSerialization.data(withJSONObject: row, options: [.sortedKeys])
                data.append(10)
                let file = directory.appendingPathComponent("jpeg-\(objectID.objectNumber)-\(objectID.generation).jsonl")
                if !FileManager.default.fileExists(atPath: file.path) {
                    try data.write(to: file)
                } else {
                    let handle = try FileHandle(forWritingTo: file)
                    defer { try? handle.close() }
                    try handle.seekToEnd(); try handle.write(contentsOf: data)
                }
            } catch { NSLog("JPEG search trace failed: %@", String(describing: error)) }
        }

        /// Opt-in routing evidence for resources that never enter JPEG search.
        private func traceClassification(imageClass: ImageClass, stats: PixelStats,
                                         verdict: ContentClassifier.Verdict?) {
            let env = ProcessInfo.processInfo.environment
            guard let path = env["PDFTOOLS_JPEG_SEARCH_TRACE"]
                    ?? env["TEST_RUNNER_PDFTOOLS_JPEG_SEARCH_TRACE"], !path.isEmpty else { return }
            let directory = URL(fileURLWithPath: path, isDirectory: true)
            do {
                try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
                var row: [String: Any] = [
                    "object": "\(objectID.objectNumber) \(objectID.generation)",
                    "source_width": resource.width, "source_height": resource.height,
                    "source_bytes": originalBytes,
                    "route": imageClass == .photo ? "photo" : "graphics",
                    "unique_color_ratio": stats.uniqueColorRatio,
                    "dominant_color_share": stats.dominantColorShare,
                    "chroma_mean": stats.chromaMean]
                if let verdict {
                    row["content_class"] = String(describing: verdict.contentClass)
                    row["rule"] = verdict.rule
                    row["confidence"] = verdict.confidence
                }
                var data = try JSONSerialization.data(withJSONObject: row, options: [.sortedKeys])
                data.append(10)
                let file = directory.appendingPathComponent(
                    "classification-\(objectID.objectNumber)-\(objectID.generation).jsonl")
                try data.write(to: file, options: .atomic)
            } catch { NSLog("Classification trace failed: %@", String(describing: error)) }
        }

        /// Smart-Anker (Masterplan H2): q75 auf dem Zielraster, gemessen im
        /// Ansichts-Raster (~200 px/Zoll der platzierten Seite, gedeckelt bei
        /// `AnchorCheck.sampleEdge`). Jede Stufe der Leiter (inkl. 180/150 DPI)
        /// muss in normaler Ansicht mindestens so nah am Original liegen wie
        /// 220 DPI bei q75. Nur für Smart.
        private func smartAnchorCheck(source: CGImage, target: PixelSize,
                                      targetImage: CGImage, grayscale: Bool,
                                      jpegOptions: ImageCompressionOptions)
            -> BracketedJPEGSearch.AnchorCheck? {
            guard case .adaptive = jpegOptions.qualityPolicy,
                  QualityGatePreset(ssimThreshold: jpegOptions.ssimThreshold) == .smart else { return nil }
            let targetEdge = max(target.width, target.height)
            let viewingEdge = resource.placements.compactMap { p -> Int? in
                guard p.placedWidthPoints > 1, p.placedHeightPoints > 1 else { return nil }
                let scale = p.pageSizeDPIScale ?? 1
                let longPt = max(p.placedWidthPoints, p.placedHeightPoints) / scale
                return Int((longPt * 200.0 / 72.0).rounded())
            }.max().map { max(256, $0) }
            let maxEdge = min(BracketedJPEGSearch.AnchorCheck.sampleEdge,
                              targetEdge,
                              viewingEdge ?? targetEdge)
            // StructuralReference nutzt nur Luminanz – ChromaCensus entfällt hier.
            guard let fineSample = CandidateGenerator.referenceSample(
                      original: source, target: target, maxEdge: maxEdge,
                      includeCensus: false),
                  let reference = ImageResampler.resize(targetImage, to: target,
                                                        grayscale: grayscale)
            else { return nil }
            return BracketedJPEGSearch.AnchorCheck(image: reference,
                                                   backend: jpegOptions.jpegBackend,
                                                   sample: fineSample)
        }

        private func jpegPolicy(jpegOptions: ImageCompressionOptions,
                                reference: CGImage,
                                gateClass: QualityGateClass) -> BracketedJPEGSearch.Policy {
            switch jpegOptions.qualityPolicy {
            case .fixed(let quality):
                return .ungated(quality: quality)
            case .adaptive(let ladderQ, let minimumSSIM):
                // Masterplan §10.4 (V2-4) – die Kleinbild-Ausnahme (Kante
                // < 200 → beste Stufe ohne Gate) ist ENTFERNT: Ein kleines
                // Diagramm wird GEPRÜFT. `QualityGates.sample` vergleicht
                // kleine Bilder vollständig (Kanten ≤ 320 = vollständiger
                // Pixelvergleich auf Originalauflösung, Edge-/Text-Gate ohne
                // Downsampling-Artefakte).
                return .bracketed(
                    qLow: ladderQ.min() ?? jpegOptions.jpegQuality,
                    qHigh: ladderQ.max() ?? jpegOptions.jpegQuality,
                    gate: QualityGatePolicy.policy(matching: minimumSSIM,
                                                   imageClass: gateClass),
                    imageClass: gateClass,
                    minimumSSIM: minimumSSIM)
            }
        }

        /// Separate opt-in route: never changes quality/custom, resolution or the
        /// existing lossless contenders. The optimizer still chooses the smallest.
        private mutating func addLosslessImageJPEG(imageClass: ImageClass) {
            guard hasSearchBudget, !cancelled,
                  LosslessImageJPEG.eligible(resource, options: options,
                                             graphics: imageClass == .graphics) else { return }
            // KEEP may beat a lossless resize on fine diagrams. Comparing only
            // to a target-DPI raster hid wire-grid damage: this route must keep
            // native resolution and compare directly against native samples.
            let native = PixelSize(width: resource.width, height: resource.height)
            guard CompressionPlanner.canDecode(resource, target: native, pixels: pixels),
                  let nativeImage = decodedRaster(for: native),
                  nativeImage.width == native.width, nativeImage.height == native.height
            else { return }
            let alpha = resource.hasSoftMask ? pixels.softMask(for: resource) : nil
            guard !resource.hasSoftMask || alpha != nil else { return }
            let results = LosslessImageJPEG.candidates(
                image: nativeImage, target: native, resource: resource, alpha: alpha,
                byteLimit: transforms.map { $0.candidate.metrics.encodedBytes }.min(),
                isCancelled: isCancelled ?? { false })
            for rung in results where rung.passed {
                traceJPEG(target: native, result: rung,
                          disposition: "lossless-image-jpeg-pass")
                appendJPEGCandidate(rungResult: rung, rung: native, rungIndex: 99,
                    grayscale: resource.pixelColorSpace.componentCount == 1,
                    jpegOptions: options,
                    reason: "native 4:4:4 JPEG, bounded RGB error and strict local/ICC gates")
            }
        }

        /// §9.5 – Gated JPEG-Fallback der Screenshot-/LineArt-/Chart-Familie.
        ///
        /// Der Masterplan lässt für diese Klassen JPEG ausdrücklich zu:
        /// „JPEG nur: Small/Target Size · wenn klarer Größenhebel · hinter
        /// graphics/text/edge gates“. Beide Bedingungen werden hart geprüft:
        ///
        ///   1. KLARER GRÖSSENHEBEL – der Kandidat muss auf ≤ die Hälfte der
        ///      Originalbytes kommen (`sizeLeverageThreshold`). Grenzfälle
        ///      bleiben KEEP; das Fallback ist kein zweiter Foto-Pfad.
        ///   2. GATES – die GRAFIK-Politik (strenge Kanten-/Text-Floors,
        ///      §10.6), nicht die Foto-Leiter; Katastrophen-Floor inklusive.
        ///
        /// Nur wenn vorher GAR KEIN verlustfreier Kandidat entstanden ist
        /// (Flate scheiterte am Never-Grow, Palette an Farbe/Gate), wird
        /// überhaupt encodiert – bei echter Vektorgrafik bleibt der Zusatz-
        /// aufwand null und der Kandidatenraum unverändert. Der explizite
        /// Smart-Fotoversuch darf zusätzlich bei 600 DPI konkurrieren;
        /// dieselben Grafik-Gates und der Größenhebel gelten weiterhin.
        private mutating func addGatedJPEGFallback(target: PixelSize,
                                                   targetImage: CGImage,
                                                   grayscale: Bool,
                                                   losslessAdded: Bool) {
            // Hart begrenzte Grafik im Budget bleibt verlustfrei. Auch als Rückfall
            // kein JPEG: Sonst blieb der Erstlauf bei Flate, und der Zweitlauf
            // kodierte verlustbehaftet, weil Flate nichts mehr einsparte.
            guard !isGrayGraphicsWithinBudget else { return }
            let intermediate = CandidateGenerator.smartPhotoIntermediate(
                resource: resource, target: target, options: options)
            // Klein/Zielgröße (§9.5: „JPEG nur: Small/Target Size · wenn klarer
            // Größenhebel · hinter graphics/text/edge gates“): Der Fallback
            // konkurriert AUCH neben einem verlustfreien Kandidaten. Früher
            // entschied allein Never-Grow – bei der kleineren Klein-Auflösung
            // schaffte Flate es knapp, JPEG wurde nie versucht: Klein lag auf
            // Farbscans bei 203 KB, Smart bei 60 KB (Core-235, 2026-09-30).
            // Gates und Größenhebel bleiben; der Optimierer wählt.
            // Dieselbe Bedingung wie die quantisierte Palette (Planner: Preset
            // Klein oder Zielgröße) – eine Stelle entscheidet die Politik.
            let alongsideLossless = allowsQuantizedPalette
            guard intermediate != nil || alongsideLossless
                    || (!losslessAdded && transforms.isEmpty) else { return }
            let policyTarget = target
            let target = intermediate ?? target
            if case .fixed(let quality) = options.qualityPolicy {
                // Eigene Einstellungen: Scheitert bei einer bereits verlustbehaftet
                // gespeicherten Grafik/Scan-Quelle (JPEG/JPX) der verlustfreie
                // Flate-Resize am Never-Grow, greift die gewählte Custom-Qualität
                // als JPEG-Fallback – sonst meldete „Eigene“ trotz 72 DPI „Bereits optimal“.
                guard !losslessAdded, transforms.isEmpty,
                      resource.terminalFilter == .dct || resource.terminalFilter == .jpx,
                      let reference = ImageResampler.resize(targetImage, to: target,
                                                            grayscale: grayscale),
                      let originalSize = referenceSize,
                      let original = decodedRaster(for: originalSize),
                      let sourceSample = CandidateGenerator.referenceSample(
                          original: original, target: policyTarget, fine: false)
                else { return }
                let rungs = autoreleasepool {
                    BracketedJPEGSearch.run(reference: reference,
                                            grayscale: grayscale,
                                            backend: options.jpegBackend,
                                            policy: .ungated(quality: quality),
                                            sourceSample: sourceSample)
                }
                for rung in rungs where rung.passed && (originalBytes < 0 || rung.data.count < originalBytes) && hasSearchBudget {
                    appendJPEGCandidate(rungResult: rung, rung: target, rungIndex: 0,
                                        grayscale: grayscale, jpegOptions: options,
                                        reason: "Custom-JPEG-Fallback für verlustbehaftete Grafikquelle")
                }
                return
            }
            guard case .adaptive(let ladderQ, let minimumSSIM) = options.qualityPolicy
            else { return }
            guard let raster = intermediate != nil ? decodedRaster(for: target) : targetImage,
                  let reference = ImageResampler.resize(raster, to: target,
                                                        grayscale: grayscale)
            else { return }
            let qLow = ladderQ.min() ?? options.jpegQuality
            // Sonde zuerst (2026-10-19): Der Fallback nimmt nur Stufen mit
            // klarem Größenhebel (≤ Original × `sizeLeverageThreshold`). Liegt
            // schon die niedrigste Qualität darüber, wird keine Stufe
            // zulässig – Suche, Originaldekodierung und Stichprobe entfallen.
            // Dieselbe Regel wie im Foto-Pfad, nur mit der strengeren
            // Schranke dieses Pfads (JPX-Vorschaubild des Euklid-Scans: fünf
            // Kodierungen je Seite, die kleinste doppelt so groß).
            if originalBytes > 0, CandidateGenerator.probeApplies(to: resource) {
                let bound = Int(Double(originalBytes) * Self.sizeLeverageThreshold) + 1
                var needsFullProbe = true
                if options.jpegBackend == .mozjpeg,
                   let fastData = ImageResampler.encodeJPEG(reference, quality: qLow,
                                                            backend: .mozjpeg,
                                                            mozjpegMode: .fastSearch) {
                    let fastProbe = JPEGSearchRung(quality: qLow, data: fastData,
                                                   measurement: nil, passed: false, runtimeMs: 0)
                    if !Self.probeExceeds(fastProbe, bound: bound) {
                        needsFullProbe = false
                    }
                }
                if needsFullProbe,
                   let probeData = ImageResampler.encodeJPEG(reference, quality: qLow,
                                                             backend: options.jpegBackend) {
                    let probe = JPEGSearchRung(quality: qLow, data: probeData,
                                               measurement: nil, passed: false, runtimeMs: 0)
                    if Self.probeExceeds(probe, bound: bound) {
                        traceJPEG(target: target, result: probe,
                                  disposition: "graphics-probe-no-leverage")
                        return
                    }
                }
            }
            guard let originalSize = referenceSize,
                  let original = decodedRaster(for: originalSize),
                  let sourceSample = CandidateGenerator.referenceSample(
                      original: original, target: policyTarget,
                      fine: CandidateGenerator.measuresFine(options))
            else { return }

            let policy = BracketedJPEGSearch.Policy.bracketed(
                qLow: qLow,
                qHigh: ladderQ.max() ?? options.jpegQuality,
                gate: QualityGatePolicy.policy(matching: minimumSSIM,
                                               imageClass: .graphics),
                imageClass: .graphics,
                minimumSSIM: minimumSSIM)
            let anchorCheck = smartAnchorCheck(source: original, target: policyTarget,
                                               targetImage: targetImage,
                                               grayscale: grayscale, jpegOptions: options)
            let rungs = autoreleasepool {
                BracketedJPEGSearch.run(reference: reference,
                                        grayscale: grayscale,
                                        backend: options.jpegBackend,
                                        policy: policy,
                                        sourceSample: sourceSample,
                                        anchorCheck: anchorCheck)
            }
            for rung in rungs {
                traceJPEG(target: target, result: rung,
                          disposition: rung.passed ? "graphics-gate-pass" : "graphics-quality-rejected")
            }
            // ALLE bestandenen Stufen mit klarem Größenhebel werden Kandidaten
            // – wie im Foto-Pfad. Früher nur die kleinste: Verletzte die im
            // Optimierer die Katastrophen-Grenze, blieb die Ressource im
            // Original, obwohl eine sichere Stufe (höhere Qualität) existierte
            // (USGS-Karte: 51 Kacheln). Die Wahl bleibt beim Optimierer.
            let admissible = rungs.filter { rung in
                rung.passed && (originalBytes < 0
                    || rung.data.count
                        <= Int(Double(originalBytes) * Self.sizeLeverageThreshold))
            }
            guard !admissible.isEmpty else {
                // Kein passender Kandidat: der KEEP-Grund (noSizeBenefit /
                // paletteGateFailed) bleibt die wahrhafte Erklärung.
                return
            }
            for rung in admissible where hasSearchBudget {
                appendJPEGCandidate(rungResult: rung, rung: target, rungIndex: 0,
                                    grayscale: grayscale, jpegOptions: options,
                                    reason: "gated JPEG-Fallback der Grafikfamilie: "
                                        + "klarer Größenhebel hinter den "
                                        + "Graphics-Gates (§9.5)")
            }
        }

        /// §9.5 – „klarer Größenhebel“: höchstens die Hälfte der
        /// Originalbytes, sonst kein verlustbehafteter Fallback.
        static let sizeLeverageThreshold = 0.5

        private mutating func appendJPEGCandidate(rungResult: JPEGSearchRung,
                                                  rung: PixelSize,
                                                  rungIndex: Int,
                                                  grayscale: Bool,
                                                  jpegOptions: ImageCompressionOptions,
                                                  reason: String? = nil) {
            // Budget zentral (§9.2): Eine Stufe liefert bis zu zwei
            // Qualitäten – die Prüfung am Stufenbeginn reicht nicht.
            guard hasSearchBudget else {
                traceJPEG(target: rung, result: rungResult, disposition: "budget-skipped")
                return
            }
            let id = CandidateID(
                "jpeg-\(objectID.objectNumber)-\(objectID.generation)"
                + "-r\(rungIndex)-q\(String(format: "%.4f", rungResult.quality))")
            let kind = CandidateKind.jpeg(target: rung,
                                          quality: rungResult.quality,
                                          backend: jpegOptions.jpegBackend,
                                          grayscale: grayscale)
            let candidate = CompressionCandidate(
                id: id,
                objectID: objectID,
                kind: kind,
                metrics: CandidateMetrics(
                    encodedBytes: rungResult.data.count,
                    globalSSIM: rungResult.measurement?.globalSSIM,
                    p05TileSSIM: rungResult.measurement?.p05TileSSIM,
                    edgeScore: rungResult.measurement?.edgeWeightedScore,
                    textScore: rungResult.measurement?.textRegionScore,
                    deltaE76: rungResult.measurement?.meanDeltaE76,
                    psnr: rungResult.measurement?.psnr,
                    expectedRuntimeMs: rungResult.runtimeMs,
                    expectedPeakWorkingBytes: CandidateGenerator.workingBytes(
                        for: rung, components: grayscale ? 1 : 3),
                    compatibilityRisk: CandidateGenerator.compatibilityRisk(kind),
                    semanticRisk: CandidateGenerator.semanticRisk(
                        kind, measurement: rungResult.measurement),
                    perceptualScore: rungResult.perceptualScore),
                isLossless: false,
                pages: pages,
                reason: reason
                    ?? "kleinste gemessene JPEG-Stufe, die das Preset-Gate hält "
                        + "(Bracketed Search §9.3)")
            let action = ImageCompressionAction.jpeg(
                objectID: objectID, target: rung,
                selectedQuality: rungResult.quality, grayscale: grayscale,
                expectedSSIM: rungResult.measurement?.globalSSIM,
                originalEncodedBytes: originalBytes,
                expectedEncodedBytes: rungResult.data.count)
            transforms.append((candidate, action, rungResult.data))
        }

        // MARK: Abschluss

        /// Starts `repackBarrier` on a spare core when it is expensive enough to
        /// matter (DCT or Flate originals of at least `speculativeRepackMinimumBytes`).
        mutating func startSpeculativeRepackBarrier() {
            guard speculativeRepackBarrier == nil,
                  originalBytes >= CandidateGenerator.speculativeRepackMinimumBytes,
                  resource.unknownFilters.isEmpty,
                  resource.filters == [.dct] || resource.filters == [.flate] else { return }
            let resource = resource
            let pixels = pixels
            speculativeRepackBarrier = SpeculativeValue.startIfSpareCore {
                CompressionPlanner.repackBarrier(resource: resource, pixels: pixels)
            }
        }

        func finalize() -> Generated {
            // V2-Maps-Perf – Abschluss der Ressource: alle Raster-Cache-
            // Einträge dieser Ressource freigeben (RAII; die entnommenen
            // CGImage-Referenzen leben bei ihren Haltern weiter). Ohne
            // Leiter-Pfad landete hier nur der Zielraster-Eintrag.
            store.pixelCache.release(resource: objectID)
            let keepID = CandidateID(
                "keep-\(objectID.objectNumber)-\(objectID.generation)")
            // KEEP kostet, was im fertigen Dokument daraus wird (verlustfreie
            // Neuverpackung, `repackBarrier`). Mit den Rohbytes bewertet,
            // schlug ein schlechterer Kandidat das Original – Klein wählte
            // Flate (12,6 KB) statt des neu komprimierten Originals (7,7 KB),
            // `scan-like.pdf` wurde doppelt so groß wie in Smart
            // (2026-10-01). Nur bei Konkurrenz berechnet.
            let keepBytes: Int = {
                guard originalBytes > 0, !transforms.isEmpty,
                      // Der Repack zählt nur einmal: Steht er als eigener
                      // Kandidat im Set (CMYK-Race), bleibt KEEP beim Original.
                      !transforms.contains(where: {
                          if case .jpegRepack = $0.candidate.kind { return true }
                          return false
                      }) else { return max(0, originalBytes) }
                if let speculative = speculativeRepackBarrier { return speculative.value() }
                return CompressionPlanner.repackBarrier(resource: resource, pixels: pixels)
            }()
            // Not needed (no competing candidate): do not wait for it. Its
            // spare-core slot is handed back now; the pure computation ends on
            // its own and its result is dropped.
            speculativeRepackBarrier?.abandon()
            let keepCandidate = CompressionCandidate(
                id: keepID,
                objectID: objectID,
                kind: .keep,
                metrics: CandidateMetrics(
                    encodedBytes: keepBytes,
                    globalSSIM: nil, p05TileSSIM: nil, edgeScore: nil,
                    textScore: nil, deltaE76: nil, psnr: nil,
                    expectedRuntimeMs: 0, expectedPeakWorkingBytes: 0,
                    compatibilityRisk: 0, semanticRisk: 0),
                isLossless: true,
                pages: pages,
                reason: keepReason.explanation)
            let set = CandidateSet(
                resourceID: CandidateSet.resourceID(for: objectID),
                candidates: [keepCandidate] + transforms.map(\.candidate))

            var actions: [CandidateID: ImageCompressionAction] = [
                keepID: .keep(objectID: objectID, reason: keepReason,
                              originalEncodedBytes: originalBytes)]
            var payloadBy: [CandidateID: CandidatePayload] = [:]
            for entry in transforms {
                actions[entry.candidate.id] = entry.action
                if let data = entry.payload {
                    payloadBy[entry.candidate.id] = store.store(
                        data, resource: objectID, candidate: entry.candidate.id,
                        kind: entry.candidate.kind)
                }
            }
            return Generated(set: set, actionsByCandidate: actions,
                             payloadByCandidate: payloadBy,
                             globalsByCandidate: globals,
                             classification: classification,
                             documentScan: isDocumentScan)
        }
    }

    /// Stage 4 (Z4): below this original size the repack barrier is cheap and
    /// runs inline as before.
    static let speculativeRepackMinimumBytes = 1 << 20

    // MARK: Auflösungsleiter (§9.4)

    /// Leiter je Preset. Smart: native / bei großem Abstand 8×, 4×, 2× Ziel /
    /// Ziel×1.25 / Ziel / Ziel×0.85. Die Zwischenstufen vermeiden einen
    /// Sprung von extrem hochauflösenden Bildern direkt auf Bildschirm-DPI.
    /// (Zusatzstufen nur, wenn die Quelle ausreichend oversized ist – §9.2
    /// „nicht blind alle Kombinationen erzeugen“). Qualität: native / 300 /
    /// 240 DPI. Klein: 144 / 110 / 96 DPI ohne Native-Stufe. Custom: genau
    /// das Legacy-Ziel.
    static func resolutionLadder(resource: PDFImageResource,
                                 target: PixelSize?,
                                 options: ImageCompressionOptions) -> [PixelSize] {
        let native = PixelSize(width: resource.width, height: resource.height)
        guard case .adaptive = options.qualityPolicy else {
            return [target ?? native]
        }
        let preset = QualityGatePreset(ssimThreshold: options.ssimThreshold)

        func size(atDPI dpi: Double) -> PixelSize? {
            CompressionPlanner.plannedSize(for: resource, options: options, dpi: dpi)
        }

        var rungs: [PixelSize]
        switch preset {
        case .smart, .quality:
            guard let target else { return [native] }
            rungs = [target]
            if let intermediate = smartPhotoIntermediate(resource: resource,
                                                         target: target, options: options) {
                rungs.insert(intermediate, at: 0)
            }
            // „Ausreichend oversized“: mindestens 1,5× die Zielkante.
            let targetEdge = max(target.width, target.height)
            if Double(resource.maxEdge) >= Double(targetEdge) * 1.5 {
                rungs.insert(native, at: 0)
                rungs.insert(PixelSize(
                    width: min(native.width,
                               Int((Double(target.width) * 1.25).rounded())),
                    height: min(native.height,
                                Int((Double(target.height) * 1.25).rounded()))), at: 1)
            }
            if preset == .quality {
                if let dpi240 = size(atDPI: 240) { rungs.append(dpi240) }
            } else if options.targetDPI > ImageCompressionOptions.smartDocumentScanDPI {
                // Masterplan H2: Smart darf bis 150 DPI hinunter suchen
                // (180, dann 150 DPI); ob eine Stufe gilt, entscheidet der
                // Ansichts-Anker (220 DPI @ q75) samt Multi-Gate.
                if let dpi180 = size(atDPI: 180) { rungs.append(dpi180) }
                if let dpi150 = size(atDPI: 150) { rungs.append(dpi150) }
            } else {
                rungs.append(PixelSize(
                    width: max(1, Int((Double(target.width) * 0.85).rounded())),
                    height: max(1, Int((Double(target.height) * 0.85).rounded()))))
            }
        case .small:
            rungs = [144, 110, 96].compactMap { size(atDPI: Double($0)) }
            if rungs.isEmpty { rungs = [target ?? native] }
        case .custom:
            rungs = [target ?? native]
        }
        // Never-Upscale + explicit hard cap + Dedup in Reihenfolge.
        // Preset soft caps must not remove quality-preserving native rungs.
        var seen = Set<PixelSize>()
        return rungs.filter {
            $0.width <= native.width && $0.height <= native.height
                && (!options.hardPixelCap || max($0.width, $0.height) <= options.maxPixelEdge)
                && seen.insert($0).inserted
        }
    }

    /// Klein-Rückfallstufen = die Sicherheitsstufen der Smart-Leiter:
    /// 1,25 × Smart-Ziel und – bei ausreichend oversized Quelle (≥ 1,5 ×) –
    /// die native Auflösung. Nie hochskalieren.
    static func smallSafetyLadder(resource: PDFImageResource,
                                  options: ImageCompressionOptions)
        -> (smartTarget: PixelSize?, rungs: [PixelSize]) {
        let native = PixelSize(width: resource.width, height: resource.height)
        guard let smartTarget = CompressionPlanner.plannedSize(
            for: resource, options: options, dpi: ImageCompressionOptions.smart.targetDPI)
        else { return (nil, []) }
        var rungs: [PixelSize] = []
        if Double(resource.maxEdge) >= Double(max(smartTarget.width, smartTarget.height)) * 1.5 {
            rungs.append(native)
        }
        rungs.append(PixelSize(
            width: min(native.width, Int((Double(smartTarget.width) * 1.25).rounded())),
            height: min(native.height, Int((Double(smartTarget.height) * 1.25).rounded()))))
        var seen = Set<PixelSize>()
        return (smartTarget, rungs.filter {
            $0.width <= native.width && $0.height <= native.height
                && (!options.hardPixelCap || max($0.width, $0.height) <= options.maxPixelEdge)
                && $0 != smartTarget && seen.insert($0).inserted
        })
    }

    /// A placement-derived rung; never upscale and never affect other presets.
    static func smartPhotoIntermediate(resource: PDFImageResource,
                                       target: PixelSize,
                                       options: ImageCompressionOptions) -> PixelSize? {
        guard options.experimentalSmartPhotoCandidates == true,
              case .adaptive = options.qualityPolicy,
              QualityGatePreset(ssimThreshold: options.ssimThreshold) == .smart,
              let placementDPI = resource.effectiveDPI, placementDPI > 0,
              let size = CompressionPlanner.plannedSize(for: resource, options: options, dpi: 600),
              size.width <= resource.width, size.height <= resource.height,
              max(size.width, size.height) > max(target.width, target.height),
              max(size.width, size.height) < resource.maxEdge else { return nil }
        return size
    }

    // MARK: Heuristiken der Metadaten

    /// Kompatibilitätsrisiko (heuristisch, verfeinert V2-4): Progressive
    /// Scans/ältere Leser für JPEG, YCCK/APP14 für CMYK, Dekodierer-
    /// Verfügbarkeit für JBIG2. Verlustfreies gilt als risikofrei.
    static func compatibilityRisk(_ kind: CandidateKind) -> Double {
        switch kind {
        case .jpeg: return 0.1
        case .cmykJPEG: return 0.2
        case .jbig2Lossless: return 0.2
        case .ccittG4: return 0.05
        case .bilevelResampled(_, let codec): return codec == .jbig2 ? 0.2 : 0.05
        default: return 0
        }
    }

    /// Semantisches Risiko (heuristisch, verfeinert V2-4): Verlustbehaftete
    /// Kandidaten tragen ein Restrisiko, das mit dem gemessenen Text-Score
    /// skaliert; unter 0.9 gilt Text als spürbar gefährdet.
    static func semanticRisk(_ kind: CandidateKind,
                             measurement: QualityGateMeasurement?) -> Double {
        switch kind {
        case .jpeg, .cmykJPEG:
            if let text = measurement?.textRegionScore, text < 0.9 { return 0.3 }
            return 0.05
        default:
            return 0
        }
    }

    static func workingBytes(for size: PixelSize, components: Int) -> Int64 {
        Int64(size.pixelCount * components)
    }

    static func actionCandidateID(kind: CandidateKind,
                                  objectID: PDFObjectID) -> CandidateID {
        let base = "\(objectID.objectNumber)-\(objectID.generation)"
        switch kind {
        case .keep: return CandidateID("keep-\(base)")
        case .flate: return CandidateID("flate-\(base)")
        case .indexedFlate(_, let entries, let bpc):
            return CandidateID("indexed-\(base)-e\(entries)-b\(bpc)")
        case .ccittG4: return CandidateID("g4-\(base)")
        case .jbig2Lossless: return CandidateID("jbig2-\(base)")
        case .bilevelResampled: return CandidateID("bilevel-resampled-\(base)")
        case .jpegRepack: return CandidateID("repack-\(base)")
        case .cmykJPEG(_, let quality):
            return CandidateID("cmyk-\(base)-q\(String(format: "%.4f", quality))")
        default:
            return CandidateID("candidate-\(base)")
        }
    }
}

// MARK: - Messraster (P0.1)

extension CandidateGenerator {
    /// Kante des Qualitäts-Messrasters für eine Ressource mit Ziel-Pixelgröße.
    ///
    /// Gemessen wird immer gegen das ORIGINAL (Review 2026-09-26, P1), aber
    /// höchstens in der Auflösung, die die DPI-Politik als Ziel erlaubt.
    /// Vorher lag das Raster fest bei 320 px: Ein auf 150 DPI verkleinertes
    /// Foto (163 px) wurde dafür hochskaliert und fiel allein wegen der
    /// erlaubten Verkleinerung durch (Foto-Regression, 54 % statt 95 %).
    /// Stufen UNTER dem Ziel und Farbwandlungen bleiben auf diesem Raster
    /// voll messbar. Ohne Ziel (keine Platzierung/kein Resize) gilt 320 px.
    ///
    /// `fine` (Klein, 2026-10-22): Raster bis `fineMeasurementEdge`. Auf
    /// 320 px maß Klein bei großen Fotos 0,98–0,999 für JEDE Stufe – selbst
    /// Weichzeichnen (Radius 2, voll gemessen p05 0,40) bestand. Das Gate
    /// entschied nichts; 96 DPI + q0,50 kamen allein über die Leiterenden.
    static func measurementEdge(target: PixelSize?, fine: Bool = false) -> Int {
        guard let target else { return QualityMetrics.sampleEdge }
        let cap = fine ? fineMeasurementEdge : QualityMetrics.sampleEdge
        return max(16, min(cap, max(target.width, target.height)))
    }

    /// Feines Messraster – dasselbe wie der Smart-Anker.
    static let fineMeasurementEdge = BracketedJPEGSearch.AnchorCheck.sampleEdge

    /// Klein misst auf dem feinen Raster (mit seinen eigenen Grenzen, ohne
    /// Anker). Smart hat dafür den Anker, Qualität strengere Grenzen.
    static func measuresFine(_ options: ImageCompressionOptions) -> Bool {
        QualityGatePreset(ssimThreshold: options.ssimThreshold) == .small
    }

    /// Referenzstichprobe des Originals auf dem Messraster – IMMER mit
    /// demselben Resampler verkleinert, der auch Kandidaten auf das Raster
    /// bringt. Zwei verschiedene Filter (CoreGraphics-Zeichnen für die
    /// Referenz, Produktions-Resampler für den Kandidaten) kosteten SSIM ohne
    /// echten Verlust: unter 320 px 0,94 statt ≈ 1 (P0.1), auf dem vollen
    /// 320-px-Raster bei körnigen Scans/Fotos 0,87–0,93 selbst für ein
    /// UNVERÄNDERTES Bild (P0.3 – dadurch fielen JPEG-Kandidaten durch,
    /// größere MRC-Zerlegungen gewannen, Fotos blieben unverkleinert).
    ///
    /// Die Referenz nimmt denselben Weg wie ein Kandidat auf Zielgröße:
    /// Original → Zielgröße → Messraster. Das Raster ist auf Vielfache von 8
    /// gerundet (203 → 200 px); ging die Referenz direkt Original → 200, der
    /// Kandidat aber Original → 203 → 200, bestrafte die doppelte Umrechnung
    /// feine Linien und Beschriftungen ohne echten Verlust (USGS-Karte: 19–51
    /// Kacheln blieben im Original). So unterscheidet beide nur die Kodierung.
    static func referenceSample(original: CGImage, target: PixelSize?,
                                maxEdge: Int? = nil,
                                fine: Bool = false,
                                includeCensus: Bool = true) -> QualityGates.Sample? {
        let edge = maxEdge ?? measurementEdge(target: target, fine: fine)
        var base = original
        if let target, target.width < original.width || target.height < original.height,
           let atTarget = ImageResampler.resize(original, to: target, components: 3) {
            base = atTarget
        }
        guard let size = QualityGates.sampleSize(width: base.width,
                                                 height: base.height, maxEdge: edge),
              let reduced = ImageResampler.resize(base, to: size, components: 3)
        else { return nil }
        // Grau/Farbe zählt auf dem Original (bis 1024 px), nicht auf dem
        // Messraster – dort verschwindet eine Unterschrift (Masterplan A1).
        let census = includeCensus ? ChromaCensus.of(original) : ChromaCensus.neutral
        return QualityGates.sample(reduced, maxEdge: edge, census: census)
    }
}




/// Stage 4 (Z4) – a pure computation started on a spare core
/// (`ParallelWork.Slots`) whose result may or may not be needed. `value()`
/// waits for it. `abandon()` drops it without waiting and hands the reserved
/// slot back immediately (cancellation accounting: `Slots.current` returns
/// to 0 as soon as the owning job ends, as before); after `value()` it is a
/// no-op.
final class SpeculativeValue<T: Sendable>: @unchecked Sendable {
    private let done = DispatchSemaphore(value: 0)
    private let lock = NSLock()
    private var result: T?
    private var holdsSlot = true

    private init() {}

    /// nil when no spare core is free; the caller then computes inline.
    static func startIfSpareCore(_ body: @escaping @Sendable () -> T) -> SpeculativeValue<T>? {
        guard ParallelWork.Slots.tryReserve(1) else { return nil }
        let job = SpeculativeValue<T>()
        DispatchQueue(label: "pdftools.speculative", qos: .userInitiated).async {
            let value = autoreleasepool { body() }
            job.lock.lock()
            job.result = value
            job.releaseSlotLocked()
            job.lock.unlock()
            job.done.signal()
        }
        return job
    }

    private func releaseSlotLocked() {
        if holdsSlot {
            holdsSlot = false
            ParallelWork.Slots.release(1)
        }
    }

    func value() -> T {
        done.wait(); done.signal()
        lock.lock(); defer { lock.unlock() }
        return result!
    }

    func abandon() {
        lock.lock(); releaseSlotLocked(); lock.unlock()
    }
}
