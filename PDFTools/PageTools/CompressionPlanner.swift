import Foundation
import CoreGraphics
import ImageIO

/// Masterplan Schritt 5 / §9 – DIE Smart-Compression-Decision-Engine.
///
/// Sie ist bewusst backend-frei: Sie kennt weder PDFKit noch qpdf, sondern nur
/// `PDFImageResource` (was ist das Bild?) und eine `ImagePixelSource` (gib mir
/// die Pixel). Dadurch trifft dieselbe Logik dieselben Entscheidungen,
/// unabhängig davon, welcher PDF-Layer darunter liegt (Finding 10).
///
/// Seit V2-11 ist die Entscheidung ein Kandidatenraum: Pro Ressource
/// entsteht ein CandidateSet (§9), ein Optimizer wählt (§10), die Wahl wird
/// in die bestehenden ImageCompressionActions übersetzt. Der frühere
/// Einzelbild-Entscheidungscode (decide + planJPEG-Leiter) ist nach der
/// V2-Zertifizierung entfernt (§25).
/// Sendable (G6): Planner, MRC und Executor rufen sie aus parallelen Jobs.
protocol ImagePixelSource: Sendable {
    /// Dekodierte Pixel eines Bildobjekts. `nil` heißt: nicht dekodierbar –
    /// dann bleibt das Bild unangetastet, es wird KEIN Ersatz erfunden.
    func decodedImage(for resource: PDFImageResource) -> CGImage?

    /// Gepackte 1-bit-Pixel eines Bildobjekts in der Bilevel-Pixelfolge
    /// (Phase 2b, Bit 1 = schwarz). `nil` heißt: nicht lieferbar.
    func bilevelBuffer(for resource: PDFImageResource) -> BilevelBuffer?

    /// Phase 4b – Dekodieren mit Zielgröße. Quellen mit eigenem
    /// Reduktionsweg (JPX cp_reduce) dekodieren dann direkt auf ein
    /// gröberes Raster; der Default liefert die vollen Pixel. Planung und
    /// Ausführung rufen mit DEMSELBEN Ziel an, damit die Pixel deterministisch
    /// bleiben.
    func decodedImage(for resource: PDFImageResource, target: PixelSize) -> CGImage?

    /// Phase 6C – rohe Stream-Bytes eines Bildobjekts (bei DCTDecode also
    /// JPEG). Die CMYK-Race braucht sie, um die Größenbarriere des 6b-
    /// Repacks zu bestimmen. `nil` heißt: keine Rohbytes – die Barriere
    /// fällt dann auf die gemeldete Originalgröße zurück.
    func rawImageData(for resource: PDFImageResource) -> Data?

    /// Dekodierte Stream-Bytes (Flate/LZW aufgelöst, inkl. Predictor) – für
    /// die KEEP-Bewertung: Der finale Writer komprimiert behaltene Flate-
    /// Streams neu. `nil` = nicht lieferbar (Barriere = Originalgröße).
    func decodedStreamData(for resource: PDFImageResource) -> Data?

    /// The actual CMYK profile for the native-detail gate. Missing/invalid
    /// ICC profiles fail closed; never validate ICCBased(4) as DeviceCMYK.
    func cmykGateColorSpace(for resource: PDFImageResource) -> CGColorSpace?
    /// Unscaled 8-bit alpha; nil for absent/unsupported masks (fail closed).
    func softMask(for resource: PDFImageResource) -> (data: Data, width: Int, height: Int)?

    /// V2-Maps-Perf – kanonische Dekodier-Ebene für den Raster-Cache
    /// (PixelDecodeCache): Ebene 0 = volle Dekodierung; Quellen mit eigenem
    /// Reduktionsweg (JPX cp_reduce) nennen die Reduktionsstufe. Der Wert
    /// MUSS genau die Dekodierungsvariante bestimmen: Zwei Ziele mit derselben
    /// Ebene liefern dasselbe Raster, unterschiedliche Ebenen unterschiedliche
    /// Raster. Der Cache dedupliziert darüber und bleibt damit byteidentisch.
    ///
    /// BEWUSST Protocol-Requirement (nicht nur Extension-Default): Der
    /// Generator hält die Quelle als `ImagePixelSource` – nur ein Requirement
    /// wird dynamisch an die konkrete Quelle dispatcht; eine bloße
    /// Extension-Methode würde stillschweigend immer den Default liefern.
    func decodeLevel(for resource: PDFImageResource, target: PixelSize) -> Int

    /// Raster, das `decodedImage(for:target:)` für dieses Ziel tatsächlich
    /// liefert, ohne zu dekodieren. Daran misst der Generator die Speicher-
    /// grenze: Eine Quelle mit Reduktionsweg nennt ihr reduziertes Raster, alle
    /// anderen die volle Bildgröße. Requirement aus demselben Grund wie
    /// `decodeLevel`.
    func decodedSize(for resource: PDFImageResource, target: PixelSize) -> PixelSize
}

extension ImagePixelSource {
    func decodedImage(for resource: PDFImageResource, target: PixelSize) -> CGImage? {
        decodedImage(for: resource)
    }

    func rawImageData(for resource: PDFImageResource) -> Data? { nil }

    func decodedStreamData(for resource: PDFImageResource) -> Data? { nil }

    func cmykGateColorSpace(for resource: PDFImageResource) -> CGColorSpace? {
        resource.colorSpace == .deviceCMYK ? CGColorSpaceCreateDeviceCMYK() : nil
    }
    func softMask(for resource: PDFImageResource) -> (data: Data, width: Int, height: Int)? { nil }

    /// V2-Maps-Perf – kanonische Dekodier-Ebene für den Raster-Cache
    /// (PixelDecodeCache): Ebene 0 = volle Dekodierung; Quellen mit eigenem
    /// Reduktionsweg (JPX cp_reduce) nennen die Reduktionsstufe. Der Wert
    /// MUSS genau die Dekodierungsvariante bestimmen: Zwei Ziele mit derselben
    /// Ebene liefern dasselbe Raster, unterschiedliche Ebenen unterschiedliche
    /// Raster. Der Cache dedupliziert darüber und bleibt damit byteidentisch.
    func decodeLevel(for resource: PDFImageResource, target: PixelSize) -> Int { 0 }

    func decodedSize(for resource: PDFImageResource, target: PixelSize) -> PixelSize {
        PixelSize(width: resource.width, height: resource.height)
    }
}

enum CompressionPlanner {

    /// Kleinste Kantenlänge, ab der sich eine Transformation lohnt.
    /// Darunter dominiert der Container-Overhead den Bildinhalt.
    static let minimumTransformableEdge = 96

    /// Obergrenze gegen Speicherexplosion beim Dekodieren. Sie zählt die
    /// Pixel, die wirklich dekodiert werden: Quellen mit Reduktionsweg (DCT,
    /// JPX) dürfen größer sein, wenn ihr reduziertes Raster hineinpasst.
    static let maximumDecodablePixels = 36_000_000

    /// Absolute Obergrenze für reduziert dekodierte Quellen, gegen
    /// Dekompressionsbomben: Ein JPEG-Kopf kann mit wenigen Bytes 4 Gigapixel
    /// behaupten. Ein progressives JPEG mit 256 MP brauchte bei 1/8 rund
    /// 100 MB, bei 1/4 rund 190 MB (ImageIO, gemessen 2026-11-03). Aktuelle
    /// Kameras enden bei 200 MP.
    static let maximumReducibleSourcePixels = 256_000_000

    /// Darf die Quelle für dieses Ziel dekodiert werden?
    static func canDecode(_ resource: PDFImageResource, target: PixelSize,
                          pixels: ImagePixelSource) -> Bool {
        resource.pixelCount <= maximumReducibleSourcePixels
            && pixels.decodedSize(for: resource, target: target).pixelCount
                <= maximumDecodablePixels
    }

    /// Referenzraster der Qualitätsprüfung: bis zur Grenze die volle Quelle,
    /// darüber die feinste Reduktion, die hineinpasst. `nil`, wenn es keine
    /// gibt. Gegen die Referenz misst das Gate den Verlust aus Dekodierung
    /// und Verkleinerung; sie liegt nie unter einer dekodierbaren Stufe der
    /// Leiter.
    static func referenceSize(for resource: PDFImageResource,
                              pixels: ImagePixelSource) -> PixelSize? {
        let native = PixelSize(width: resource.width, height: resource.height)
        if canDecode(resource, target: native, pixels: pixels) { return native }
        guard resource.pixelCount <= maximumReducibleSourcePixels else { return nil }
        for level in 1...5 {
            let target = PixelSize(width: max(1, resource.width >> level),
                                   height: max(1, resource.height >> level))
            let decoded = pixels.decodedSize(for: resource, target: target)
            if decoded.pixelCount <= maximumDecodablePixels { return decoded }
        }
        return nil
    }

    struct Result {
        let plan: CompressionPlan
        let artifacts: CompressionPlanArtifacts
        /// Klassifikation je Bildressource (§8) – im Candidate-Pfad immer
        /// gefüllt; der Trace und die ResourceDecisions lesen sie daraus.
        var classifications: [PDFObjectID: ResourceClassification] = [:]
    }

    /// Erzeugt den Plan. Ein Aufruf, ein Plan – Estimator und Executor
    /// bekommen anschließend denselben.
    ///
    /// Phase V2-1 (§7.3): Mit `stageTimer` trennt die Planung grob Analyse-
    /// (Dekodieren/Klassifizieren) von Kandidatenzeit (Kodierläufe) –
    /// vorläufige Zuschreibung, siehe StageTimings.
    ///
    /// Phase V2-3a (§9, §5.8 Phase A): Erzeugt pro Bildressource ein
    /// CandidateSet, wählt daraus lokal und übersetzt die Wahl in dieselben
    /// ImageCompressionActions. Executor und Estimator laufen unverändert
    /// weiter – der Unterschied liegt allein in der HERLEITUNG der Aktionen.
    ///
    /// Kandidaten-Payloads liegen im CandidateStore (§9.12, RAM/Spill/
    /// metadata-only); die Payload des GEWÄHLTEN Kandidaten wandert in die
    /// bestehenden Planartefakte. Ist sie regenerierbar (metadata-only),
    /// kodiert der Executor deterministisch aus den Planparametern neu.
    ///
    /// Phase V2-5 (§11.5): `overrides` tragen die erzwungenen Entscheidungen
    /// eines Re-Plan-Laufs (QA-Rollback). Sie greifen auf der GEWÄHLTEN
    /// Entscheidung (Rückstufungsleiter, §5.7).
    ///
    /// Phase V2-6 (§12.6): `store` macht die Payloads WIEDERVERWENDBAR über
    /// Läufe innerhalb EINER compress()-Operation (Actual-Size-Feedback);
    /// nil heißt: eigener Store, eigener Lifecycle (Verhalten wie bisher).
    static func plan(resources: [PDFImageResource],
                     options: CompressionOptions,
                     documentID: String,
                     documentBytes: Int,
                     pixels: ImagePixelSource,
                     isCancelled: (@Sendable () -> Bool)? = nil,
                     stageTimer: StageTimer? = nil,
                     overrides: DecisionOverrides = DecisionOverrides(),
                     store: CandidateStore? = nil,
                     mrc: [MRCProvision] = [],
                     mrcOnDemand: ((Set<Int>, [Int: MRCPageCompetitor]) throws -> [MRCProvision])? = nil,
                     fonts: [FontOptimizer.Provision] = [],
                     pageAnalyses: [PageAnalysis] = [],
                     workProgress: WorkProgressLedger? = nil,
                     generationReuse: CandidateGenerationMemo.Request? = nil) throws -> Result {
        // V2-11 (§4.18/§25) – Es gibt nur den Candidate-Pfad: Der frühere
        // Legacy-Entscheidungscode (decide + planJPEG-Leiter) ist nach der
        // Zertifizierung entfernt (§25: „alte V1-Branches entfernen“).
        return try planViaCandidates(resources: resources, options: options,
                                     documentID: documentID,
                                     documentBytes: documentBytes,
                                     pixels: pixels,
                                     isCancelled: isCancelled,
                                     stageTimer: stageTimer,
                                     overrides: overrides,
                                     store: store,
                                     mrc: mrc,
                                     mrcOnDemand: mrcOnDemand,
                                     fonts: fonts,
                                     pageAnalyses: pageAnalyses,
                                     workProgress: workProgress,
                                     generationReuse: generationReuse)
    }

    // MARK: - Candidate-Pfad (§9, §5.8 Phase A) – seit V2-11 DER Pfad
    /// Erzeugt pro Bildressource ein CandidateSet, wählt daraus lokal den
    /// kleinsten Candidate (alle im Set sind gate-geprüft; KEEP gewinnt
    /// Gleichstände) und übersetzt die Wahl in die bestehenden
    /// ImageCompressionActions. Executor und Estimator laufen unverändert
    /// weiter – der Unterschied liegt allein in der HERLEITUNG der Aktionen.
    ///
    /// Kandidaten-Payloads liegen im CandidateStore (§9.12, RAM/Spill/
    /// metadata-only); die Payload des GEWÄHLTEN Kandidaten wandert in die
    /// bestehenden Planartefakte. Ist sie regenerierbar (metadata-only),
    /// kodiert der Executor deterministisch aus den Planparametern neu.
    private static func planViaCandidates(resources: [PDFImageResource],
                                          options: CompressionOptions,
                                          documentID: String,
                                          documentBytes: Int,
                                          pixels: ImagePixelSource,
                                          isCancelled: (@Sendable () -> Bool)?,
                                          stageTimer: StageTimer?,
                                          overrides: DecisionOverrides,
                                          store externalStore: CandidateStore? = nil,
                                          mrc: [MRCProvision] = [],
                                          mrcOnDemand: ((Set<Int>, [Int: MRCPageCompetitor]) throws -> [MRCProvision])? = nil,
                                          fonts: [FontOptimizer.Provision] = [],
                                          pageAnalyses: [PageAnalysis] = [],
                                          workProgress: WorkProgressLedger? = nil,
                                          generationReuse: CandidateGenerationMemo.Request? = nil) throws -> Result {
        // V2-5 (§11.6-Rung) – Pass-Abschaltungen des Rollbacks gelten für
        // Planung UND Plan (der Executor liest die Politiken aus dem Plan).
        var effectiveOptions = options
        if effectiveOptions.compatibilityPolicy == .maximum {
            effectiveOptions.image.jpegBackend = .imageIO
        }
        if let fontPolicy = overrides.fontPolicy { effectiveOptions.fontPolicy = fontPolicy }
        if let dedupPolicy = overrides.dedupPolicy { effectiveOptions.dedupPolicy = dedupPolicy }
        if let bilevelPolicy = overrides.bilevelPolicy {
            effectiveOptions.image.bilevelPolicy = bilevelPolicy
        }

        var actions: [ImageCompressionAction] = []
        var artifacts = CompressionPlanArtifacts()
        var originalImageBytes = 0
        var classifications: [PDFObjectID: ResourceClassification] = [:]
        var candidateSets: [CandidateSet] = []
        var decisions: [ResourceDecision] = []
        var overriddenDecisions = 0

        // V2-6 (§12.6) – übergebener Store = Payloads bleiben über Läufe
        // EINER compress()-Operation bevölkert (Actual-Size-Feedback); ein
        // eigener Store wird wie bisher am Ende freigegeben (RAII).
        let ownedStore = externalStore == nil
        let store = externalStore ?? CandidateStore()
        // RAII: Nach der Wahl lebt nur der gewählte Payload in den
        // Planartefakten weiter – alles andere (Spill-Dateien inklusive)
        // wird hier freigegeben (eigener Store) bzw. vom Besitzer
        // (Compressor-Lauf) verwaltet.
        defer { if ownedStore { store.cancel() } }

        // Phase 1 (Erzeugen): alle CandidateSets in Dokumentreihenfolge –
        // seit V2-6 VOR der Wahl, damit der globale Budget-Optimizer
        // (§12.4) über den GESAMTEN Kandidatenraum sucht. Mit dem V2-9-Flag
        // (§15.2/§15.4) laufen die Jobs unter dem Pixel-Budget-Scheduler
        // PARALLEL; ohne Flag bleibt es die serielle Schleife (byteidentisch).
        // V2-7 (§13) – MRC-Bundles je Ressource (QA-geprüft, vom Aufrufer
        // über die Pipeline bereitgestellt, weil nur dort Dokumentzugriff
        // besteht).
        var mrcByResource: [String: [PreparedMRCCandidate]] = [:]
        for provision in mrc {
            mrcByResource[provision.resourceID] = provision.candidates
        }
        // Quantisierte Palette NUR für Small/Target-Size (§4: keine
        // Farbreduktion in Smart/Qualität/Custom). Das Ziel koppelt an den
        // Modus (V2-6), verschärft aber nie unter dessen Floor – die
        // Preset-Floors des Optimizers bleiben die Untergrenze.
        // Feste Nutzerparameter (Custom) werden auch durch ein Ziel nicht
        // umgedeutet – vorher schaltete das Ziel die Farbreduktion in
        // „Eigene" frei (Befund B4, Review 2026-10-09).
        let allowsQuantizedPalette: Bool = {
            let preset = QualityGatePreset(ssimThreshold: effectiveOptions.image.ssimThreshold)
            if preset == .custom { return false }
            if case .targetBytes = effectiveOptions.goal { return true }
            return preset == .small
        }()
        // Zielgrößen-Wiederholung (2026-12-05): Die Nachjustierung (§12.6)
        // plant dieselbe Quelle erneut; die Kandidatenerzeugung (Kodierläufe,
        // Qualitätsmessung, MRC-Provision) kostete den Großteil des Laufs.
        // Wiederverwendet wird NUR auf ausdrückliche Anforderung des
        // Aufrufers (`generationReuse`, heute allein die validierte Ziel-
        // größen-Wiederholung im Compressor) – nie, weil sich Aufrufe nur
        // einen Store teilen, nie im QA-Rollback, nie ohne Zielgröße.
        // Der Schlüssel trägt Quell-Identität (stat vor dem Öffnen), rohe
        // UND effektive Optionen, Inventar und Seitenanalysen; mit fest
        // übergebenen MRC-Bündeln (`mrc`) gibt es keinen Memo. Jede frische
        // Erzeugung verwirft den alten Stand, bevor sie Payloads im Store
        // überschreibt; ein Treffer prüft zusätzlich, dass die Payloads im
        // Store noch genau die gemerkten sind.
        let generationKey: CandidateGenerationMemo.Key? = generationReuse.flatMap { request in
            guard mrc.isEmpty else { return nil }
            return CandidateGenerationMemo.Key(
                documentID: documentID,
                documentBytes: documentBytes,
                source: request.source,
                options: options,
                effectiveOptions: effectiveOptions,
                resources: resources,
                pageAnalyses: pageAnalyses,
                mrcOnDemand: mrcOnDemand != nil)
        }
        var memoEntries: CandidateGenerationMemo.Entries?
        if let generationKey, generationReuse?.mode == .reuse {
            memoEntries = store.generationMemo.entries(for: generationKey, in: store)
        }
        if memoEntries != nil {
            if let isCancelled, isCancelled() { throw CancellationError() }
            workProgress?.complete(resources.reduce(0) {
                $0 + WorkProgressLedger.weight(pixels: $1.pixelCount)
            })
        } else {
            store.generationMemo.removeAll()
        }
        var entries = try memoEntries ?? StageTimer.run(stageTimer, .candidateGenerationMs) {
            try Self.generateCandidateEntries(
                resources: resources,
                options: effectiveOptions,
                pixels: pixels,
                store: store,
                mrcByResource: mrcByResource,
                pageContext: Dictionary(uniqueKeysWithValues:
                    pageAnalyses.map { ($0.pageIndex, $0) }),
                isCancelled: isCancelled,
                stageTimer: stageTimer,
                allowsQuantizedPalette: allowsQuantizedPalette,
                workProgress: workProgress,
                documentBytes: documentBytes)
        }

        // Phase 1b (2026-10-15) – MRC nur bei Bedarf: Erst wenn der beste
        // bereits gefundene Kandidat des dominanten Rasters einer Scan-Seite
        // noch ueber der Budget-Schwelle liegt, laeuft die teure Provision –
        // und nur fuer diese Seiten. Ihre Buendel kommen in das fertige Set,
        // die JPEG-Suche wird nicht wiederholt. Vorher lief die Provision
        // fuer jede Scan-Seite vor der Planung (10 s je einseitigem Scan,
        // fast immer vergebens).
        if memoEntries == nil, let mrcOnDemand, effectiveOptions.featureFlags.mrc {
            let threshold = effectiveOptions.mrcProvisionBudget.provisionIfCandidateExceedsBytes
            var indexByResource: [String: Int] = [:]
            for (index, entry) in entries.enumerated() {
                indexByResource[entry.generated.set.resourceID] = index
            }
            var needed = Set<Int>()
            var competitors: [Int: MRCPageCompetitor] = [:]
            for page in MRCPageRewriter.eligiblePages(resources: resources,
                                                      pageAnalyses: pageAnalyses) {
                let resourceID = CandidateSet.resourceID(for: page.resource.objectID)
                guard let index = indexByResource[resourceID] else { continue }
                // DPI-Regel (Entscheidung Linus 2026-11-04): Ein JPEG im Budget
                // wird nur verlustfrei umgepackt, MRC würde seine Pixel ersetzen.
                if Self.dpiRuleExcludesMRC(resource: page.resource,
                                           options: effectiveOptions,
                                           isPaperScan: entries[index].generated.documentScan) { continue }
                var best = entries[index].generated.set.candidates
                    .map(\.metrics.encodedBytes).min() ?? Int.max
                // Ein Scan im DPI-Budget hat nur KEEP – dessen Bytes sind
                // hier das Original, im Dokument aber der verlustfreie
                // JPEG-Repack (`finalize` rechnet ihn nur bei Konkurrenz).
                // Der Vergleich gilt dem, was wirklich herauskäme.
                if entries[index].generated.set.candidates.count == 1,
                   page.resource.terminalFilter == .dct {
                    best = min(best, Self.repackBarrier(resource: page.resource,
                                                        pixels: pixels))
                }
                if best > threshold {
                    needed.insert(page.pageIndex)
                    let generated = entries[index].generated
                    let selected = RateDistortionOptimizer.select(
                        from: generated.set,
                        contentClass: generated.classification?.contentClass ?? .unknown,
                        preset: QualityGatePreset(ssimThreshold: effectiveOptions.image.ssimThreshold))
                    if let action = generated.actionsByCandidate[selected.candidate.id],
                       let payload = generated.payloadByCandidate[selected.candidate.id],
                       let data = store.data(for: payload) {
                        competitors[page.pageIndex] = MRCPageCompetitor(action: action, payload: data)
                    }
                }
            }
            if !needed.isEmpty {
                for provision in try mrcOnDemand(needed, competitors) {
                    guard let index = indexByResource[provision.resourceID] else { continue }
                    entries[index].generated = CandidateGenerator.merging(
                        mrc: provision.candidates,
                        into: entries[index].generated, store: store)
                }
            }
        }
        // Nur festhalten, wenn die Quelle während des Laufs unverändert
        // blieb (gleiche stat-Identität wie vor dem Öffnen).
        if memoEntries == nil, let generationKey, let generationReuse,
           CandidateGenerationMemo.SourceIdentity.of(generationReuse.inputURL)
               == generationReuse.source,
           let epoch = store.currentEpoch() {
            store.generationMemo.record(entries, for: generationKey, epoch: epoch)
        }
        for entry in entries {
            candidateSets.append(entry.generated.set)
            if entry.resource.encodedByteCount > 0 {
                originalImageBytes += entry.resource.encodedByteCount
            }
        }

        // Phase 2: Wahl. Ohne Zielgrößen-Ziel lokal (§10, V2-4) –
        // pareto → Gates → Katastrophen-Floor → Preset-Floor → kleinster;
        // mit `.targetBytes` der globale Optimizer (V2-6, §12.4) über den
        // gate-bestandenen Pool. Die Preset-Floors des gewählten Modus
        // bleiben in beiden Fällen die Untergrenze (§12.8).
        enum Choice {
            case local(RateDistortionOptimizer.Selection)
            case target(TargetSizeOptimizer.Selection)
        }
        var choices: [String: Choice] = [:]
        if case .targetBytes(let requested) = effectiveOptions.goal {
            let preset = QualityGatePreset(
                ssimThreshold: effectiveOptions.image.ssimThreshold)
            let sources = entries.map { entry in
                TargetSizeOptimizer.Source(
                    group: .single(entry.generated.set),
                    contentClass: entry.generated.classification?
                        .contentClass ?? .unknown)
            }
            // §12.3 – Fixed Bytes: Dokumentgröße − KEEP-Bytes aller
            // Candidate-Set-Ressourcen, mal dem Struktur-Faktor (V2-1-
            // Messwerte). Die Drift korrigiert das Actual-Size-Feedback.
            let optimizable = entries.reduce(0) { sum, entry in
                sum + max(0, entry.generated.set.keepCandidate?
                    .metrics.encodedBytes ?? 0)
            }
            let optimization = TargetSizeOptimizer.optimize(
                sources: sources, targetBytes: Int64(requested),
                fixedBytes: TargetSizeOptimizer.fixedBytes(
                    documentBytes: documentBytes, optimizableBytes: optimizable),
                preset: preset)
            for selection in optimization.selections {
                choices[selection.resourceID] = .target(selection)
            }
        } else {
            for entry in entries {
                let preset = QualityGatePreset(
                    ssimThreshold: effectiveOptions.image.ssimThreshold)
                let contentClass = entry.generated.classification?
                    .contentClass ?? .unknown
                let selection = RateDistortionOptimizer.select(
                    from: entry.generated.set, contentClass: contentClass,
                    preset: preset)
                choices[entry.generated.set.resourceID] = .local(selection)
            }
        }

        // Phase 3: Übersetzung in Aktionen/Artefakte – identische Logik
        // für beide Wahlwege; die Overrides (V2-5/V2-6) greifen auf der
        // GEWÄHLTEN Entscheidung.
        for entry in entries {
            let generated = entry.generated
            let resource = entry.resource
            var selected: CompressionCandidate
            var ladder: [CandidateID]
            var selectionReason: String
            var catastrophicRejection = false
            switch choices[generated.set.resourceID] {
            case .local(let selection):
                selected = selection.candidate
                ladder = selection.candidateIDsBySafety
                selectionReason = selection.reason
                catastrophicRejection = selection.catastrophicRejection
            case .target(let selection):
                selected = selection.candidate
                ladder = selection.candidateIDsBySafety
                selectionReason = selection.reason
            case nil:
                continue
            }

            // V2-5 (§11.5)/V2-6 (§12.6) – Override auflösen: die erzwungene
            // CandidateID gilt, wenn sie generierbar ist; sonst die nächste
            // Leiter-Stufe, ganz am Ende KEEP (nie ein unlieferbarer
            // Kandidat).
            if let forcedID = overrides.forcedCandidates[generated.set.resourceID],
               let forced = Self.resolveOverride(forcedID, in: generated.set,
                                                 ladder: ladder) {
                selected = forced
                overriddenDecisions += 1
                selectionReason = "\(overrides.label): "
                    + "\(forcedID.rawValue) erzwungen (\(selectionReason))"
            }

            guard var action = generated.actionsByCandidate[selected.id] else {
                // Sollte unerreicht sein (KEEP ist immer vorhanden und
                // übersetzt); zur Sicherheit: KEEP ohne Eingriff.
                actions.append(.keep(objectID: resource.objectID,
                                     reason: .decodeFailed,
                                     originalEncodedBytes: resource.encodedByteCount))
                continue
            }
            // §10.3 – Die Wahl fiel wegen des Katastrophen-Floors auf KEEP
            // zurück: Der Plan führt das als eigenen Grund (Produkt-
            // sicherheit, kein „innerhalb der Zielauflösung“).
            if selected.kind.isKeep, catastrophicRejection,
               overrides.forcedCandidates[generated.set.resourceID] == nil,
               case .keep(let keepID, _, let bytes) = action {
                action = .keep(objectID: keepID, reason: .catastrophicFloorFailed,
                               originalEncodedBytes: bytes)
            }
            actions.append(action)

            if let payload = generated.payloadByCandidate[selected.id],
               let data = store.data(for: payload) {
                artifacts.store(data, for: resource.objectID)
            }
            if let globals = generated.globalsByCandidate[selected.id] {
                artifacts.storeGlobals(globals, for: resource.objectID)
            }
            if let classification = generated.classification {
                classifications[resource.objectID] = classification
            }
            decisions.append(ResourceDecision(
                resourceID: generated.set.resourceID,
                selectedCandidateID: selected.id,
                // Rückstufungsleiter aus den ZULÄSSIGEN Kandidaten (verworfene
                // sind niemals lieferbar, auch nicht als Rollback-Stufe).
                candidateIDsBySafety: ladder,
                classification: generated.classification?.contentClass ?? .unknown,
                features: generated.classification?.features,
                pages: Array(Set(resource.placements.map(\.pageIndex))).sorted(),
                reason: selectionReason))
        }

        // Phase 4 (V2-8, §14.1) – selektive Font-Entscheidungen. Die Font-
        // Sets leben wie die Bild-Sets in candidateSets/decisions (Estimator,
        // Re-Plan und Trace sehen denselben Kandidatenraum); die
        // AUSFÜHRBAREN Subset-Wahlen wandern zusätzlich in plan.fontSubsets,
        // wo der Executor sie einzeln mit je-Font-QA (§14.4) anwendet.
        // Pass-Abschaltung: fontPolicy .off ODER fontSubsettingPolicy .off
        // (auch als Override) trägt keine Font-Subsets – der Font-Pass ist
        // komplett aus. Die Politik steuert seit V2-11 den SELEKTIVEN Pfad
        // (der frühere globale Snapshot-Pass ist entfernt, §4.18).
        var fontSubsets: [FontOptimizer.Decision] = []
        let fontProvisions = (effectiveOptions.fontPolicy == .off
                              || effectiveOptions.fontSubsettingPolicy == .off)
            ? [] : fonts
        for provision in fontProvisions {
            let set = FontOptimizer.candidateSet(for: provision)
            candidateSets.append(set)
            let keepID = FontOptimizer.keepCandidateID(of: set)
            let subsetID = FontOptimizer.subsetCandidateID(of: set)
            // Rückstufungsleiter (§5.7): subset (aggressiv) → keep.
            var ladder: [CandidateID] = []
            if let subsetID { ladder.append(subsetID) }
            if let keepID { ladder.append(keepID) }

            var selected: CompressionCandidate
            var selectionReason: String
            if let forcedID = overrides.forcedCandidates[provision.resourceID],
               let forced = set.candidates.first(where: { $0.id == forcedID }) {
                // V2-5 (§11.5)/V2-6 (§12.6) – Override: erzwungener fontKeep
                // rollt den Subset zurück, erzwungener fontSubset setzt ihn
                // durch (sofern lieferbar).
                selected = forced
                selectionReason = "\(overrides.label): "
                    + "\(forcedID.rawValue) erzwungen"
            } else if let subsetID,
                      let subset = set.candidates.first(where: {
                          $0.id == subsetID
                      }) {
                selected = subset
                selectionReason = subset.reason
            } else {
                selected = set.candidates[0]
                selectionReason = selected.reason
            }

            if case .fontSubset = selected.kind {
                fontSubsets.append(FontOptimizer.Decision(
                    objectID: provision.objectID,
                    pages: Array(Set(provision.pages)).sorted(),
                    estimatedSaving: provision.estimatedSaving))
            }

            decisions.append(ResourceDecision(
                resourceID: provision.resourceID,
                selectedCandidateID: selected.id,
                candidateIDsBySafety: ladder,
                classification: .unknown,
                features: nil,
                pages: Array(Set(provision.pages)).sorted(),
                reason: selectionReason))
        }

        return Result(
            plan: CompressionPlan(
                documentID: documentID,
                actions: actions,
                metadataPolicy: effectiveOptions.metadataPolicy,
                linearizationPolicy: effectiveOptions.linearizationPolicy,
                dedupPolicy: effectiveOptions.dedupPolicy,
                fontPolicy: effectiveOptions.fontPolicy,
                fontSubsettingPolicy: effectiveOptions.fontSubsettingPolicy,
                compatibilityPolicy: effectiveOptions.compatibilityPolicy,
                jpegBackend: effectiveOptions.image.jpegBackend,
                originalImageBytes: originalImageBytes,
                originalDocumentBytes: documentBytes,
                flatePolicy: effectiveOptions.flatePolicy,
                candidateSets: candidateSets,
                decisions: decisions,
                goal: effectiveOptions.goal
                    ?? CompressionGoal(imageOptions: effectiveOptions.image),
                traceVersion: 2,
                fontSubsets: fontSubsets,
                resourceGCPolicy: effectiveOptions.resourceGCPolicy),
            artifacts: artifacts,
            classifications: classifications)
    }

    /// V2-5 (§11.5) – Override-Auflösung: Existiert der erzwungene Kandidat
    /// im Set, gilt er. Ist er NICHT mehr generierbar (andere Kandidaten-
    /// Erzeugung im Re-Plan), die nächste Stufe der Leiter, die lieferbar
    /// ist; führt keine hinaus, KEEP. internal für RollbackPlannerTests.
    static func resolveOverride(_ forcedID: CandidateID,
                                in set: CandidateSet,
                                ladder: [CandidateID]) -> CompressionCandidate? {
        if let forced = set.candidates.first(where: { $0.id == forcedID }) {
            return forced
        }
        if let index = ladder.firstIndex(of: forcedID) {
            for step in ladder[(index + 1)...] {
                if let candidate = set.candidates.first(where: { $0.id == step }) {
                    return candidate
                }
            }
        }
        return set.keepCandidate
    }

    // MARK: - Phase V2-9 (§15.2/§15.4) – Candidate-Jobs unter dem Scheduler

    /// Erzeugt alle CandidateSets – seriell (Default, byteidentisch zum
    /// Bestand) oder parallel unter dem Pixel-Budget-Scheduler (Flag
    /// `pixelBudgetScheduler`, §15.2).
    ///
    /// §15.1-Grenzen: QPDF-Handle bleibt SERIELL mutiert – die Jobs greifen
    /// über die Pixelquelle am Dokument, dessen Bridge-Sperre die
    /// Stream-Extraktion intern serialisiert. Parallel läuft ausschließlich
    /// pure Pixelarbeit (decode/resize/encode/measure).
    ///
    /// §15.2/§15.4-Grenzen: höchstens `min(activeProcessors, 8)` aktive
    /// Jobs UND Σ estimatedWorkingBytes ≤ Budget (Leases, §15.3).
    ///
    /// Determinismus (§15.4): Jeder Job schreibt NUR seinen eigenen
    /// Ergebnis-Slot (Index in der Dokumentreihenfolge); die Sets landen
    /// NACH Abschluss in Dokumentreihenfolge in candidateSets/entries –
    /// nichts wandert während der Konkurrenz in geteilte Strukturen. Der
    /// CandidateStore ist selbst gesperrt, seine Schlüssel sind je
    /// (Ressource, Kandidat) eindeutig – Payload-Ablage und Spill bleiben
    /// ergebnisdeterministisch.
    private static func generateCandidateEntries(resources: [PDFImageResource],
                                                 options: CompressionOptions,
                                                 pixels: ImagePixelSource,
                                                 store: CandidateStore,
                                                 mrcByResource: [String: [PreparedMRCCandidate]],
                                                 pageContext: [Int: PageAnalysis],
                                                 isCancelled: (@Sendable () -> Bool)?,
                                                 stageTimer: StageTimer?,
                                                 allowsQuantizedPalette: Bool = false,
                                                 workProgress: WorkProgressLedger? = nil,
                                                 documentBytes: Int = 0)
        throws -> [(resource: PDFImageResource, generated: CandidateGenerator.Generated)] {

        struct Entry {
            let resource: PDFImageResource
            let generated: CandidateGenerator.Generated
        }

        let imageOptions = options.image
        let classifierPolicy = options.classifierPolicy

        @Sendable func generate(_ resource: PDFImageResource,
                                mrcCandidates: [PreparedMRCCandidate])
            -> CandidateGenerator.Generated {
            CandidateGenerator.generate(resource: resource,
                                        options: imageOptions,
                                        classifierPolicy: classifierPolicy,
                                        pixels: pixels, store: store,
                                        mrc: mrcCandidates,
                                        pageContext: pageContext,
                                        stageTimer: stageTimer,
                                        allowsQuantizedPalette: allowsQuantizedPalette,
                                        isCancelled: isCancelled)
        }

        // Masterplan C3 – Stichproben-Leiter: Bei mehr als
        // `sampleGroupThreshold` gleichartigen Bildern (Buchscan: Hunderte
        // gleich großer Seiten) läuft die volle Leiter zuerst auf 8
        // gleichmäßig verteilten. Bringt die hochgerechnete Gruppe weniger als
        // 3 % des Dokuments, bleiben die übrigen KEEP. Sonst läuft alles wie
        // bisher; die 8 Ergebnisse werden nicht neu gerechnet.
        var precomputed: [Int: CandidateGenerator.Generated] = [:]
        var keepOnly: [Int: KeepReason] = [:]
        // N14 (C3): Papier-Kennzeichen der Stichprobe für die übrigen
        // Gruppenmitglieder. Ohne es fiel für sie die MRC-Regel (H1) anders
        // aus als für die acht geprüften Seiten derselben Gruppe.
        var groupDocumentScan: [Int: Bool] = [:]
        // Exclude resources that already carry a verified flattened-FG candidate from
        // C3 group sampling: CandidateGenerator skips full-res JPEG search for them
        // anyway, and including their ~14 B savings in the 8-page sample would inflate
        // the projected group gain and disable C3 keepOnly on remaining non-flattened
        // group members (e.g. color illustration plates in mixed books).
        let groupableIndices = resources.indices.filter { index in
            let r = resources[index]
            let rid = CandidateSet.resourceID(for: r.objectID)
            guard let mrc = mrcByResource[rid], !mrc.isEmpty else { return true }
            let hasVerifiedFlattened = mrc.contains { entry in
                guard case .mrc(let desc) = entry.candidate.kind,
                      desc.flattenedForeground != nil else { return false }
                return r.encodedByteCount < 0 || entry.candidate.metrics.encodedBytes < r.encodedByteCount
            }
            return !hasVerifiedFlattened
        }
        let groups = Dictionary(grouping: groupableIndices) { index -> String in
            let r = resources[index]
            return "\(r.width)x\(r.height)/\(r.bitsPerComponent)/\(r.filters)/\(r.colorSpace)"
        }
        let denominator = documentBytes > 0
            ? documentBytes : resources.reduce(0) { $0 + max(0, $1.encodedByteCount) }
        let parallelScheduler: PixelWorkScheduler? = options.featureFlags.pixelBudgetScheduler
            ? PixelWorkScheduler(
                budgetBytes: PixelWorkScheduler.resolvedBudget(
                    optionsBytes: options.pixelBudgetBytes))
            : nil
        let parallelSlots = options.featureFlags.pixelBudgetScheduler
            ? DispatchSemaphore(value: PixelWorkScheduler.maximumActiveJobs)
            : nil

        for (_, members) in groups where members.count > Self.sampleGroupThreshold {
            if let isCancelled, isCancelled() { throw CancellationError() }
            let picks = (0..<Self.sampleSize).map { members[$0 * members.count / Self.sampleSize] }
            let sampled: [CandidateGenerator.Generated]
            if let scheduler = parallelScheduler, let slots = parallelSlots, picks.count > 1 {
                // Stage 3 (audubon RSS): the eight C3 samples used to run all at
                // once (8 × full ladder with anchor, prepared RGB and decoder
                // scratch, ~2.2 GiB on audubon). Admission now follows the shared
                // HardwareBudgetProfile: pixel budget ÷ (live-graph factor ×
                // largest sample estimate), capped by the image workers.
                let largestEstimate = picks.map { pick -> Int64 in
                    let resource = resources[pick]
                    return PixelWorkScheduler.estimatedWorkingBytes(
                        source: PixelSize(width: resource.width, height: resource.height),
                        target: CompressionPlanner.plannedSize(for: resource,
                                                                options: imageOptions)
                            ?? PixelSize(width: resource.width, height: resource.height))
                }.max() ?? 0
                let samplingSlots = DispatchSemaphore(
                    value: Self.c3SamplingConcurrency(estimatedJobBytes: largestEstimate,
                                                      budgetBytes: scheduler.budgetBytes))
                let group = DispatchGroup()
                let lock = NSLock()
                nonisolated(unsafe) var caught: Error?
                nonisolated(unsafe) var sampleResults = [CandidateGenerator.Generated?](
                    repeating: nil, count: picks.count)
                var cancelledWhileDispatching = false
                for (offset, pick) in picks.enumerated() {
                    if let isCancelled, isCancelled() {
                        cancelledWhileDispatching = true
                        break
                    }
                    let resource = resources[pick]
                    let mrcCandidates = mrcByResource[
                        CandidateSet.resourceID(for: resource.objectID)] ?? []
                    let estimate = PixelWorkScheduler.estimatedWorkingBytes(
                        source: PixelSize(width: resource.width, height: resource.height),
                        target: CompressionPlanner.plannedSize(for: resource,
                                                                options: imageOptions)
                            ?? PixelSize(width: resource.width, height: resource.height))
                    group.enter()
                    samplingSlots.wait()
                    slots.wait()
                    let lease = scheduler.acquireBlocking(
                        bytes: Self.admissionBytes(forEstimate: estimate, resource: resource))
                    DispatchQueue(label: "pdftools.sample.\(pick)",
                                  qos: .userInitiated).async {
                        defer {
                            slots.signal(); samplingSlots.signal()
                            group.leave(); lease.release()
                        }
                        ParallelWork.Slots.enter()
                        defer { ParallelWork.Slots.leave() }
                        do {
                            if let isCancelled, isCancelled() { throw CancellationError() }
                            let generated = autoreleasepool {
                                generate(resource, mrcCandidates: mrcCandidates)
                            }
                            lock.lock()
                            sampleResults[offset] = generated
                            lock.unlock()
                        } catch {
                            lock.lock()
                            if caught == nil { caught = error }
                            lock.unlock()
                        }
                    }
                }
                group.wait()
                if cancelledWhileDispatching || isCancelled?() == true { throw CancellationError() }
                if let caught { throw caught }
                sampled = sampleResults.compactMap { $0 }
            } else {
                sampled = try picks.map { pick in
                    if let isCancelled, isCancelled() { throw CancellationError() }
                    let resource = resources[pick]
                    let mrcCandidates = mrcByResource[
                        CandidateSet.resourceID(for: resource.objectID)] ?? []
                    return autoreleasepool { generate(resource, mrcCandidates: mrcCandidates) }
                }
            }
            var sampledOriginal = 0
            var sampledBest = 0
            for (pick, generated) in zip(picks, sampled) {
                precomputed[pick] = generated
                let keepBytes = generated.set.keepCandidate?.metrics.encodedBytes
                    ?? resources[pick].encodedByteCount
                let best = generated.set.candidates.map(\.metrics.encodedBytes).min() ?? keepBytes
                sampledOriginal += keepBytes
                sampledBest += min(best, keepBytes)
            }
            let projected = Double(sampledOriginal - sampledBest)
                * Double(members.count) / Double(picks.count)
            guard denominator > 0, projected / Double(denominator) < Self.sampleMinimumGain else { continue }
            // N27: Die Mehrheit der Stichprobe entscheidet. Mit „ein Treffer
            // genügt“ galten auch die Fotoseiten einer gemischten Gruppe als
            // Papier.
            let scanPicks = picks.filter { precomputed[$0]?.documentScan == true }.count
            let scan = scanPicks * 2 > picks.count
            for member in members where precomputed[member] == nil {
                // Never discard an already-verified MRC/flattened-FG candidate via C3 group sampling.
                let resourceID = CandidateSet.resourceID(for: resources[member].objectID)
                if let mrc = mrcByResource[resourceID], !mrc.isEmpty { continue }
                keepOnly[member] = .sampledNoGain(sampled: picks.count, groupSize: members.count)
                groupDocumentScan[member] = scan
            }
        }
        func entry(_ index: Int) -> CandidateGenerator.Generated? {
            if let done = precomputed[index] { return done }
            if let reason = keepOnly[index] {
                var kept = CandidateGenerator.keepOnly(resource: resources[index], options: imageOptions,
                                                       pixels: pixels, store: store, reason: reason)
                kept.documentScan = groupDocumentScan[index] ?? false
                return kept
            }
            return nil
        }

        // Seriell – exakt die bisherige Schleife.
        guard options.featureFlags.pixelBudgetScheduler else {
            var entries: [(resource: PDFImageResource,
                           generated: CandidateGenerator.Generated)] = []
            for (index, resource) in resources.enumerated() {
                if let isCancelled, isCancelled() { throw CancellationError() }
                let mrcCandidates = mrcByResource[
                    CandidateSet.resourceID(for: resource.objectID)] ?? []
                let generated: CandidateGenerator.Generated = entry(index) ?? autoreleasepool {
                    generate(resource, mrcCandidates: mrcCandidates)
                }
                workProgress?.complete(WorkProgressLedger.weight(pixels: resource.pixelCount))
                entries.append((resource, generated))
            }
            return entries
        }

        // Parallel unter dem Scheduler (§15.2/§15.4). Dispatch statt
        // TaskGroup: Die Jobs blockieren bewusst auf der Bridge-Sperre und
        // im Budget – Cooperative Threads wären dort fehl am Platz.
        let scheduler = parallelScheduler ?? PixelWorkScheduler(
            budgetBytes: PixelWorkScheduler.resolvedBudget(
                optionsBytes: options.pixelBudgetBytes))
        let slots = parallelSlots ?? DispatchSemaphore(value: PixelWorkScheduler.maximumActiveJobs)
        let group = DispatchGroup()
        let lock = NSLock()
        // Hinter `lock` (G6: deshalb `nonisolated(unsafe)`, wie ParallelWork).
        nonisolated(unsafe) var caught: Error?
        nonisolated(unsafe) var results = [(resource: PDFImageResource,
                        generated: CandidateGenerator.Generated)?](
            repeating: nil, count: resources.count)

        // Masterplan C4: Bei Abbruch keine neuen Jobs, aber auf die laufenden
        // WARTEN, bevor geworfen wird – vorher rechneten bis zu 8 Jobs weiter
        // und hielten Dokument und Raster, während der Aufrufer schon fertig war.
        var cancelledWhileDispatching = false
        for (index, resource) in resources.enumerated() {
            if let isCancelled, isCancelled() { cancelledWhileDispatching = true; break }
            // C3: Stichprobe oder Gruppen-KEEP – kein Job nötig.
            if let ready = entry(index) {
                lock.lock()
                results[index] = (resource, ready)
                lock.unlock()
                workProgress?.complete(WorkProgressLedger.weight(pixels: resource.pixelCount))
                continue
            }
            let mrcCandidates = mrcByResource[
                CandidateSet.resourceID(for: resource.objectID)] ?? []
            // Schätzung §15.2: Dekodierte Quelle + Zielraster + Encode-
            // Scratch + Qualitätsstichprobe (Formel im Scheduler).
            let estimate = PixelWorkScheduler.estimatedWorkingBytes(
                source: PixelSize(width: resource.width, height: resource.height),
                target: CompressionPlanner.plannedSize(for: resource,
                                                        options: imageOptions)
                    ?? PixelSize(width: resource.width, height: resource.height))
            group.enter()
            slots.wait()
            let lease = scheduler.acquireBlocking(
                bytes: Self.admissionBytes(forEstimate: estimate, resource: resource))
            // Eigene serielle Queue je Job: Serielle Queues laufen auf dem
            // Overcommit-Pool. `DispatchQueue.global()` ist non-overcommit und
            // teilt sich die Breite mit dem Swift-Concurrency-Pool – blockieren
            // dort genug Aufrufer in `group.wait()`, bekommt kein Worker mehr
            // einen Thread (Deadlock, reproduziert mit ≥ 10 parallelen
            // Planner-Tests: alle Pool-Threads in group.wait, kein Worker).
            DispatchQueue(label: "pdftools.candidates.\(index)",
                          qos: .userInitiated).async {
                defer { slots.signal(); group.leave(); lease.release() }
                ParallelWork.Slots.enter()
                defer { ParallelWork.Slots.leave() }
                do {
                    if let isCancelled, isCancelled() { throw CancellationError() }
                    let generated: CandidateGenerator.Generated = autoreleasepool {
                        generate(resource, mrcCandidates: mrcCandidates)
                    }
                    lock.lock()
                    results[index] = (resource, generated)
                    lock.unlock()
                    workProgress?.complete(
                        WorkProgressLedger.weight(pixels: resource.pixelCount))
                } catch {
                    lock.lock()
                    if caught == nil { caught = error }
                    lock.unlock()
                }
            }
        }
        group.wait()
        if cancelledWhileDispatching || isCancelled?() == true { throw CancellationError() }
        if let caught { throw caught }
        return results.compactMap { $0 }
    }

    /// Masterplan C3 – Stichproben-Leiter.
    static let sampleGroupThreshold = 40
    static let sampleSize = 8

    /// Stage 3: scheduler reservation for one candidate job. Large rasters
    /// (≥ `liveGraphThresholdBytes` estimated) reserve their real live graph
    /// (`HardwareBudgetProfile.c3LiveGraphFactor ×` the formula: anchor,
    /// prepared RGB, candidate decode and quality arrays are not in the
    /// formula), so e.g. eight 8-MP book pages no longer run at once on a
    /// 24 GiB Mac. Small images keep the plain estimate and full parallelism.
    static let liveGraphThresholdBytes: Int64 = 64 * 1024 * 1024

    static func admissionBytes(forEstimate estimate: Int64,
                               resource: PDFImageResource? = nil) -> Int64 {
        guard estimate >= liveGraphThresholdBytes else { return estimate }
        // OpenJPEG decodes into int32 planes per component at full size
        // (audubon page: 2179×3694×3×4 ≈ 92 MiB) before the RGBA raster exists.
        var decoderScratch: Int64 = 0
        if let resource, resource.terminalFilter == .jpx {
            let comps = Int64(max(1, resource.pixelColorSpace.componentCount ?? 3))
            decoderScratch = Int64(max(0, resource.pixelCount)) * comps * 4
        }
        return estimate * HardwareBudgetProfile.c3LiveGraphFactor + decoderScratch
    }

    /// Stage 3: concurrent C3 group samples admitted by the shared
    /// `HardwareBudgetProfile` (image workers, and the scheduler budget divided
    /// by the inflated live graph of one full candidate ladder).
    static func c3SamplingConcurrency(estimatedJobBytes: Int64,
                                      budgetBytes: Int64,
                                      profile: HardwareBudgetProfile = .current) -> Int {
        let perJob = max(1, estimatedJobBytes) * HardwareBudgetProfile.c3LiveGraphFactor
        let admitted = Int(max(1, budgetBytes / perJob))
        return max(1, min(sampleSize, profile.maxImageWorkers, admitted))
    }
    static let sampleMinimumGain = 0.03

    // MARK: - Bilevel-Race (Phase 2b)

    /// Bilevel-Klasse nach Dictionary-Ebene (ohne Dekodierung); `nil`, wenn
    /// der Bilevel-Pfad nicht zuschlagen darf. Alles Unsichere führt zurück
    /// in den regulären Weg – kein Thresholding auf Verdacht. Bilevel wird
    /// nie resampelt, die Größenpolitik (DPI/Kantenlimit) zählt hier bewusst
    /// nicht. (internal für die Candidate-Engine, V2-3a.)
    static func planBilevelKind(resource: PDFImageResource)
        -> BilevelDetection.Kind? {
        guard resource.unknownFilters.isEmpty,
              !resource.hasColorKeyMask,
              !resource.isImageMask,
              !resource.hasEffectiveDecodeArray,
              resource.pixelCount <= maximumDecodablePixels else {
            return nil
        }
        switch resource.terminalFilter {
        case .dct, .flate, .lzw, .runLength, nil:
            break
        case .jpx:
            // Phase 4b: JPX-Eingaben sind regulär dekodierbar, bleiben aber
            // bewusst außerhalb der Bilevel-Analyse – sie laufen über den
            // normalen photo/graphics-Pfad, statt exakt zweiwertig geprüft
            // zu werden (Minimaleingriff; ein JPEG-2000-Scan ist selten
            // zweiwertig genug, als dass sich der Zusatzpfad lohnte).
            return nil
        case .ccitt:
            // V2-3c (§9.10): CCITT-EINGÄNGE sind dekodierbar (eigener
            // Fax-Shim, DecodeParms-Katalog in der Pixelquelle geprüft).
            // Sie nehmen damit am Bilevel-Race teil – genau der §9.10-
            // Kandidatenraum KEEP / G4 / JBIG2 lossless. Die Capability-
            // Sperre für CCITTFaxDecode bleibt trotzdem bestehen: Sie
            // schützt nur die regulären (resamplenden) Pfade; ein
            // trueBilevel-Bild kehrt in Schritt 0 VOR der Capability
            // zurück. Scheitert der Katalog (exotische DecodeParms),
            // liefert die Pixelquelle nil → deterministisch decodeFailed.
            break
        case .jbig2, .ascii85, .asciiHex, .crypt:
            // Eingangsfilter, die wir nicht anfassen (JBIG2-Input bleibt
            // ohne Dekodierer – oversized bleibt unberührt, siehe
            // TODO in PDFImageDomain).
            return nil
        }
        let kind = BilevelDetection.classify(resource: resource)
        return kind == .none ? nil : kind
    }

    /// KEEP vs. CCITT G4 vs. lossless JBIG2 – kleinster bitidenter Kandidat
    /// gewinnt, Gleichstand geht an den früher geprüften (G4 vor JBIG2,
    /// Interop-Vorzug). Jeder Kandidat wird DEKODIERT und bitidentisch gegen
    /// den Ausgangspuffer geprüft; wer auch nur ein Bit verliert, fliegt
    /// raus (Roadmap: „choose smallest candidate satisfying policy",
    /// Never-Grow auf Stream-Ebene). (internal für die Candidate-Engine, V2-3a.)
    ///
    /// Zweitlauf-Schutz (V2-3c, §9.10): Seit CCITT-Eingängen dekodierbar
    /// sind, würde ein eigener G4-Output im Zweitlauf wieder dekodiert und
    /// neu raced. Der deterministische Kodierer macht ihn erkennbar:
    /// Re-kodiert der dekodierte Strom byteidentisch zum Original, war es
    /// unser eigener Output – G4(G4(x)) wäre
    /// byteidentisch ohne Vorteil, und ein JBIG2-Nachschub würde den
    /// Zweitlauf iterativ machen. Solche Ströme bleiben daher GANZ KEEP.
    /// Ein externer G4-Strom (andere Encoder-Entscheidungen) unterscheidet
    /// sich fast immer und bleibt normal im Race.
    static func bilevelRace(buffer: BilevelBuffer,
                            resource: PDFImageResource,
                            pixels: ImagePixelSource)
        -> (ImageCompressionAction, Data?, Data?) {
        let objectID = resource.objectID
        let original = resource.encodedByteCount
        var best: (action: ImageCompressionAction, payload: Data,
                   globals: Data?, size: Int)?
        var gateRejected = false

        // Kandidat 1: CCITT G4. Verlustfrei-Nachweis über den Rückweg durch
        // denselben Codec (libtiff liest den nackten T6-Strom zurück).
        if let g4 = BilevelCodec.encodeG4(buffer) {
            if let originalStream = pixels.rawImageData(for: resource),
               originalStream == g4 {
                // Zweitlauf-Schutz: byteidentischer Re-Encode = eigener
                // Output. KEEP ohne Kandidaten (dokumentiert oben).
                return (.keep(objectID: objectID, reason: .noSizeBenefit,
                              originalEncodedBytes: original),
                        nil, nil)
            }
            if original < 0 || g4.count < original {
                if let back = BilevelCodec.decodeG4(g4,
                                                    width: buffer.width,
                                                    height: buffer.height),
                   back.bitIdentical(to: buffer) {
                    best = (.ccittG4(objectID: objectID,
                                     originalEncodedBytes: original,
                                     expectedEncodedBytes: g4.count),
                            g4, nil, g4.count)
                } else {
                    gateRejected = true
                }
            }
        }

        // Generic JBIG2 comes first. The generic region is exact for every
        // bitmap and won almost every bilevel image in the 16-document trace.
        // Symbol JBIG2 still races as a fallback when neither G4 nor generic
        // JBIG2 beats the original.
        if let generic = BilevelCodec.encodeJBIG2Generic(buffer) {
            if tryJBIG2(page: generic, globals: Data(), size: generic.count,
                        buffer: buffer, objectID: objectID, original: original,
                        best: &best) {
                gateRejected = true
            }
        }

        // Kandidat 2: lossless JBIG2 symbol pass, behind the render gate
        // (fallback only when generic/G4 did not already beat the original).
        if best == nil, let jbig2 = BilevelCodec.encodeJBIG2(buffer) {
            let size = jbig2.page.count + jbig2.globals.count
            if tryJBIG2(page: jbig2.page, globals: jbig2.globals, size: size,
                        buffer: buffer, objectID: objectID, original: original,
                        best: &best) {
                gateRejected = true
            }
        }
        guard let winner = best else {
            // Den Grund behält der Plan: kein bitidenter Kandidat war
            // kleiner als das Original (Never-Grow), oder das Gate hat
            // einen kleineren verworfen.
            let reason: KeepReason = gateRejected ? .bilevelGateFailed : .noSizeBenefit
            return (.keep(objectID: objectID, reason: reason,
                          originalEncodedBytes: original), nil, nil)
        }
        return (winner.action, winner.payload, winner.globals)
    }

    /// Nimmt einen JBIG2-Kandidaten in den Race auf, wenn er kleiner ist als
    /// das Original und der bisher beste Kandidat (Gleichstand gewinnt der
    /// frühere – G4 bzw. der zuerst geprüfte JBIG2-Pfad). Liefert `true`,
    /// wenn ein größerer Kandidat am Gate gescheitert ist (für KeepReason).
    private static func tryJBIG2(page: Data, globals: Data, size: Int,
                                 buffer: BilevelBuffer, objectID: PDFObjectID,
                                 original: Int,
                                 best: inout (action: ImageCompressionAction,
                                              payload: Data, globals: Data?,
                                              size: Int)?) -> Bool {
        let originalLimit = original < 0 ? Int.max : original
        let limit = best.map { min($0.size, originalLimit) } ?? originalLimit
        guard size < limit else { return false }
        guard let rendered = BilevelRenderGate.decodedBuffer(
                page: page,
                globals: globals.isEmpty ? nil : globals,
                width: buffer.width, height: buffer.height),
              rendered.bitIdentical(to: buffer) else {
            return true
        }
        best = (.jbig2(objectID: objectID,
                       originalEncodedBytes: original,
                       expectedEncodedBytes: size),
                page, globals.isEmpty ? nil : globals, size)
        return false
    }

    // MARK: - Zielgröße

    /// Niedrigste Qualitätsstufe, die ein Plan mit diesen Optionen für eine
    /// verlustbehaftete Neukodierung wählen darf (feste Qualität: genau
    /// diese). Die Schnellschätzung liest sie für ihre Byte-Kurven – wie
    /// `plannedSize` für die Pixelzahl. Sie entscheidet damit nichts; welche
    /// Stufe ein Bild bekommt, bestimmen weiter allein die Gates im Lauf.
    static func qualityFloor(for options: ImageCompressionOptions) -> Double {
        options.qualityLadder.min() ?? options.jpegQuality
    }

    /// Effective DPI + Toleranz + Kantenlimit. Gibt `nil` zurück, wenn nicht
    /// verkleinert werden soll. `dpi` überschreibt die Zielauflösung der
    /// Optionen – die Auflösungsleiter der Candidate-Engine (§9.4) nutzt das,
    /// um die Stufen 240/144/110/96 DPI aus derselben Politik herzuleiten.
    static func plannedSize(for resource: PDFImageResource,
                            options: ImageCompressionOptions,
                            dpi overrideDPI: Double? = nil) -> PixelSize? {
        let targetDPI = overrideDPI ?? options.targetDPI
        let width = resource.width, height = resource.height
        let maxEdge = max(width, height)
        guard maxEdge > 0 else { return nil }

        var targetW = width
        var targetH = height
        var shrink = false

        let capFactor = Double(options.maxPixelEdge) / Double(maxEdge)

        if let dpi = resource.effectiveDPI, dpi > 0 {
            if dpi > targetDPI * options.tolerance {
                let factor = targetDPI / dpi
                targetW = Int((Double(width) * factor).rounded(.up))
                targetH = Int((Double(height) * factor).rounded(.up))
                shrink = true
            }
            if options.hardPixelCap && capFactor < 1 {
                targetW = min(targetW, Int((Double(width) * capFactor).rounded()))
                targetH = min(targetH, Int((Double(height) * capFactor).rounded()))
                shrink = true
            }
        } else if capFactor < 1 {
            // Ohne bekannte Platzierung bleibt nur das Kantenlimit. Erst
            // deutlich über der Grenze wird eingegriffen, damit ein Bild
            // knapp über `maxPixelEdge` nicht ohne Nutzen neu kodiert wird.
            targetW = min(targetW, Int((Double(width) * capFactor).rounded()))
            targetH = min(targetH, Int((Double(height) * capFactor).rounded()))
            if capFactor < 1 / options.tolerance { shrink = true }
        }

        targetW = max(1, min(width, targetW))
        targetH = max(1, min(height, targetH))

        guard shrink, targetW < width || targetH < height else { return nil }
        return PixelSize(width: targetW, height: targetH)
    }

    // MARK: - Kodierpfade

    /// Verlustfreies Verkleinern + PNG-Prädiktor – der bestehende Pfad, von
    /// der Candidate-Engine (V2-3a) als Flate-Kandidat wiederverwendet.
    static func planLosslessResize(resource: PDFImageResource,
                                   image: CGImage,
                                   target: PixelSize,
                                   grayscale: Bool)
        -> (ImageCompressionAction, Data?) {
        func keep(_ reason: KeepReason) -> (ImageCompressionAction, Data?) {
            (.keep(objectID: resource.objectID, reason: reason,
                   originalEncodedBytes: resource.encodedByteCount), nil)
        }
        // Die Komponentenzahl folgt dem Farbraum der QUELLE – so bleibt ein
        // CMYK-Bild vierkanalig.
        let components = grayscale ? 1 : (resource.pixelColorSpace.componentCount ?? 3)
        guard let resized = ImageResampler.resize(image, to: target,
                                                  components: components),
              let best = ImageResampler.encodeLosslessBest(resized,
                                                           components: components) else {
            return keep(.decodeFailed)
        }
        let data = best.data
        guard resource.encodedByteCount < 0 || data.count < resource.encodedByteCount else {
            return keep(.noSizeBenefit)
        }
        return (.losslessResize(objectID: resource.objectID,
                                target: target,
                                grayscale: grayscale,
                                originalEncodedBytes: resource.encodedByteCount,
                                expectedEncodedBytes: data.count,
                                predictor: best.predictor), data)
    }

    // MARK: - Phase 6C – CMYK-Race

    /// Kontrollierter CMYK-JPEG-Re-Encode: Leiter über die Preset-Qualitäten,
    /// jeder Kandidat hinter zwei Sperren:
    ///
    ///  1. Größen-Race gegen den 6b-Repack des ORIGINALS (nicht gegen das
    ///     Original selbst): Der Repack läuft im Executor für jedes behaltene
    ///     DCT-Bild und ist damit der am Ende stehende Gegner. Ist der Repack
    ///     nicht kleiner (oder bereits progressiv), gilt die Originalgröße.
    ///  2. ΔE-Gate auf der RGB-Renderstichprobe (CMYKReencode.passesGate):
    ///     Marker-Erhalt, ΔE-Mittel, Kachel-Obergrenze, SSIM-Zellen.
    ///
    /// Scheitert alles, bleibt das Bild stehen – der Executor-Repack übernimmt
    /// das Feld (Fallback auf 6b). Aufsteigende Leiter: die erste Stufe, die
    /// beide Sperren hält, ist der kleinste akzeptierte Kandidat.
    /// (internal für die Candidate-Engine, V2-3a.)
    static func planCMYKReencode(resource: PDFImageResource,
                                 image: CGImage,
                                 target: PixelSize,
                                 pixels: ImagePixelSource,
                                 options: ImageCompressionOptions)
        -> (ImageCompressionAction, Data?, Data?) {

        func keep(_ reason: KeepReason) -> (ImageCompressionAction, Data?, Data?) {
            (.keep(objectID: resource.objectID, reason: reason,
                   originalEncodedBytes: resource.encodedByteCount), nil, nil)
        }

        // Größenbarriere: was der 6b-Repack aus den Originalbytes macht.
        // encodedByteCount < 0 (unbekannt) zählt als offen, die Barriere
        // entscheidet dann der Kandidat allein gegen den Repack.
        let barrier = repackBarrier(resource: resource, pixels: pixels)

        guard let resized = ImageResampler.resize(image, to: target,
                                                  components: 4),
              let display = CMYKReencode.displaySamples(resized, resource: resource),
              let encoderInput = CMYKReencode.encoderSamples(resized, resource: resource)
        else {
            return keep(.decodeFailed)
        }

        let preset = QualityGatePreset(ssimThreshold: options.ssimThreshold)
        let limits = CMYKReencode.limits(preset: preset)

        let expanded = CMYKReencode.expandedSmartAllowed(resource: resource, options: options)
        var detail: CMYKReencode.DetailReference?
        if expanded {
            guard let space = pixels.cmykGateColorSpace(for: resource),
                  let reference = CMYKReencode.DetailReference(image: display, colorSpace: space)
            else { return keep(.cmykGateFailed) }
            detail = reference
        }

        // The extra high-quality rungs are only for previously untouched
        // Flate/JPX CMYK. Do not change the existing DCT ladder or presets.
        let ladder = expanded ? [0.85, 0.90, 0.95, 0.98] : options.qualityLadder.sorted()
        for quality in ladder {
            guard let candidate = JPEGEncoder.encodeCMYK(encoderInput, quality: quality),
                  candidate.count < barrier else { continue }
            if let detail {
                guard Double(candidate.count) <= Double(barrier) * 0.85,
                      CMYKReencode.passesDetailGate(reference: detail, candidateJPEG: candidate)
                else { continue }
            }
            guard CMYKReencode.passesDisplayGate(displayReference: display,
                                                 candidateJPEG: candidate,
                                                 limits: limits) else { continue }
            return (.cmykJpegReencode(objectID: resource.objectID,
                                      target: target,
                                      selectedQuality: quality,
                                      originalEncodedBytes: resource.encodedByteCount,
                                      expectedEncodedBytes: candidate.count),
                    candidate, nil)
        }

        // Kein Kandidat hielt Race oder Gate – das Bild bleibt, der 6b-Repack
        // des Originals übernimmt im Executor.
        return keep(.cmykGateFailed)
    }

    /// Die Stufe, wenn der Lauf adaptiv entscheidet; nil bei fester Qualität
    /// oder Graustufen-Wandlung. Für die Schnellschätzung.
    /// Masterplan B5: Modelloptionen. Feste Qualität bekommt die Leiter der
    /// höchsten Stufe, deren Untergrenze sie erreicht (0,9 → Qualität,
    /// 0,75 → Smart, darunter Klein) – Zielauflösung, Kantenlimit, Graustufen
    /// und Bilevel-Politik bleiben die eigenen. Gemessen am Smoke-Satz liefert
    /// Eigene 0,9 dieselbe Ersparnis wie Qualität (±1 Punkt).
    static func estimateModelOptions(_ options: ImageCompressionOptions) -> ImageCompressionOptions {
        guard case .fixed(let quality) = options.qualityPolicy else { return options }
        let presets: [ImageCompressionOptions] = [.quality, .smart, .small]
        let preset = presets.first { ($0.qualityLadder.min() ?? 1) <= quality + 1e-9 } ?? .small
        var modeled = options
        modeled.qualityPolicy = preset.qualityPolicy
        return modeled
    }

    static func adaptivePreset(for options: ImageCompressionOptions) -> QualityGatePreset? {
        guard case .adaptive = options.qualityPolicy, !options.forceGrayscale else { return nil }
        return QualityGatePreset(ssimThreshold: options.ssimThreshold)
    }

    /// Zielgröße eines Papier-Scans: Smart geht auf das Scan-Ziel, wie
    /// `isDocumentScanForSmart` im Generator.
    static func paperScanSize(for resource: PDFImageResource,
                              options: ImageCompressionOptions) -> PixelSize? {
        let dpi = adaptivePreset(for: options) == .smart
            ? ImageCompressionOptions.smartDocumentScanDPI : options.targetDPI
        return plannedSize(for: resource, options: options, dpi: dpi)
    }

    /// Darf MRC dieses Raster nicht ersetzen, weil es ein JPEG im DPI-Budget
    /// ist? Dieselbe Bedingung wie `finishStructural(.withinBudget)` im
    /// Generator. Ein Zielgrößen-Ziel nimmt die Regel aus: Dort hat der Nutzer
    /// die Größe ausdrücklich verlangt, MRC ist der einzige Weg dorthin.
    ///
    /// Masterplan H1: Papier-Scans sind ebenfalls ausgenommen. MRC hält die
    /// Textmaske in voller Auflösung, nur der Papiergrund wird gröber – der
    /// Grund der Sperre (Text wird weich) trifft dort nicht zu. Farbige Tinte
    /// schließt MRC weiterhin selbst aus (A2).
    static func dpiRuleExcludesMRC(resource: PDFImageResource,
                                   options: CompressionOptions,
                                   isPaperScan: Bool = false) -> Bool {
        if case .targetBytes = options.goal { return false }
        if isPaperScan { return false }
        return resource.terminalFilter == .dct
            && !options.image.forceGrayscale
            && plannedSize(for: resource, options: options.image) == nil
    }

    /// Was ein BEHALTENES Bild im fertigen Dokument kostet (min(Original,
    /// verlustfreie Neuverpackung); Int.max, wenn beides unbekannt ist):
    ///   • reiner DCT-Stream → verlustfreier Repack (jpegtran-Semantik), den
    ///     der Executor auf jedes behaltene DCT-Bild anwendet (6b);
    ///   • reiner Flate-Stream → Neukompression der dekodierten Bytes, wie
    ///     der finale Writer sie fährt (`--recompress-flate`). Schwach
    ///     komprimierte Vorlagen schrumpfen dabei stark (`scan-like.pdf`:
    ///     34 → 7,7 KB); mit den Rohbytes bewertet schlug ein schlechterer
    ///     Kandidat das Original (2026-10-01).
    /// EINE Herleitung für die CMYK-Race und die KEEP-Bewertung.
    static func repackBarrier(resource: PDFImageResource,
                              pixels: ImagePixelSource) -> Int {
        let originalLimit = resource.encodedByteCount < 0
            ? Int.max : resource.encodedByteCount
        guard resource.unknownFilters.isEmpty else { return originalLimit }
        if resource.filters == [.dct], let raw = pixels.rawImageData(for: resource) {
            switch JPEGEncoder.repack(raw) {
            case .repacked(let repacked): return min(originalLimit, repacked.count)
            case .skipped, .keepOriginal: return originalLimit
            }
        }
        if resource.filters == [.flate],
           let decoded = pixels.decodedStreamData(for: resource),
           let recompressed = ImageProcessor.flateBest(decoded) {
            return min(originalLimit, recompressed.count)
        }
        return originalLimit
    }

}
// MARK: - Pixelwerkzeuge

/// Resampling und Kodierung. Bewusst über ImageIO/CoreGraphics – das ist
/// Bildverarbeitung, nicht PDF-Struktur, und gehört deshalb nicht in die
/// C++-Bridge (Masterplan Schritt 2: „Bridge soll klein bleiben").
enum ImageResampler {

    static func resize(_ image: CGImage, to size: PixelSize,
                       grayscale: Bool) -> CGImage? {
        resize(image, to: size, components: grayscale ? 1 : 3)
    }

    /// Verkleinert im Farbraum der Komponentenzahl: 1 grau, 3 RGB, 4 CMYK.
    ///
    /// CMYK bleibt dabei CMYK. Es nach RGB zu rechnen wäre bei Druckdaten
    /// eine Farbveränderung – und genau deshalb blieben 42,4 MB im Korpus
    /// bisher unangetastet.
    static func resize(_ image: CGImage, to size: PixelSize,
                       components: Int) -> CGImage? {
        guard size.width > 0, size.height > 0 else { return nil }
        // Verkleinerung über einen Flächenfilter (P0.3): CoreGraphics filtert
        // bei großen Faktoren nicht ausreichend vor – 2000 → 163 px erzeugte
        // Aliasing, das bei normaler Ansicht sichtbar war. Vorher wirkte
        // ImageIOs reduziert dekodierte Fassung zufällig als Vorfilter.
        // Lanczos (vImage) wurde gemessen und verworfen: Überschwinger hoben
        // die Kanten-Einführung eines Sonarfotos über die Katastrophen-
        // Grenze, machten verlustfrei gespeicherte Bilder bis 19 % größer und
        // sprengten exakte Paletten von Flächengrafiken (> 256 Farben).
        // Für JEDE Verkleinerung derselbe Filter – eine Schwelle teilte
        // Referenz und Kandidat sonst auf zwei Filter auf.
        let shrinks = size.width < image.width || size.height < image.height
        if shrinks,
           let flattened = flatBitmap(image, components: components),
           let scaled = areaDownscale(flattened, to: size, components: components) {
            return scaled
        }
        return drawResize(image, to: size, components: components)
    }

    // MARK: Flache Bitmaps (Herkunftsmarke)

    /// Marke an Bildern, die `drawResize` selbst erzeugt hat: ein
    /// eigenständiges 8-Bit-Bitmap im Arbeitsfarbraum der Komponentenzahl.
    ///
    /// Vor dem Flächenfilter wird die Quelle in voller Größe „flach"
    /// gezeichnet (weg von ImageIO, hinein in den Arbeitsfarbraum). Kam die
    /// Quelle bereits aus `drawResize` – jedes über `decodeJPEG`/
    /// `materialized` dekodierte Bild –, war dieser Schritt eine zweite
    /// Vollkopie derselben Pixel: bei einem 12-Megapixel-Foto ein kompletter
    /// Zeichen- und Kopierdurchgang ohne Wirkung (Profil 2026-10-13: Verkleinern,
    /// Umwandeln und Kopieren zusammen 58 % der Kandidatensuche).
    ///
    /// Die Marke hängt am Bildobjekt und lebt genau so lange wie dieses. Ein
    /// von ImageIO stammendes Bild trägt sie nie – dort bleibt das Flachzeichnen
    /// Pflicht (P0.3: reduziert dekodierte Fassung beim Zeichnen).
    private final class FlatBitmapTag {
        let components: Int
        init(components: Int) { self.components = components }
    }

    // Nur Identität (Schlüssel für objc_setAssociatedObject), nie gelesen
    // oder beschrieben – deshalb `nonisolated(unsafe)` (G6).
    nonisolated(unsafe) private static let flatBitmapKey = UnsafeRawPointer(
        UnsafeMutablePointer<UInt8>.allocate(capacity: 1))

    /// Ist `image` ein von `drawResize` erzeugtes Bitmap dieser Komponentenzahl?
    static func isFlatBitmap(_ image: CGImage, components: Int) -> Bool {
        (objc_getAssociatedObject(image, flatBitmapKey) as? FlatBitmapTag)?.components == components
    }

    /// Die Quelle als flaches Bitmap in voller Größe – sie selbst, wenn sie
    /// es schon ist, sonst frisch gezeichnet.
    private static func flatBitmap(_ image: CGImage, components: Int) -> CGImage? {
        if isFlatBitmap(image, components: components) { return image }
        return drawResize(image, to: PixelSize(width: image.width, height: image.height),
                          components: components)
    }

    /// Flächenfilter: halbiert schrittweise, bis der letzte Schritt unter
    /// Faktor 2 bleibt.
    private static func areaDownscale(_ image: CGImage, to size: PixelSize,
                                      components: Int) -> CGImage? {
        var current = image
        while current.width >= size.width * 2, current.height >= size.height * 2 {
            let half = PixelSize(width: (current.width + 1) / 2,
                                 height: (current.height + 1) / 2)
            guard let next = drawResize(current, to: half, components: components) else { return nil }
            current = next
        }
        return drawResize(current, to: size, components: components)
    }

    // MARK: Quellprofil (Masterplan N20)

    /// Profil, in dem die RGB-Rohwerte eines Bildes gemeint sind (N5: ein
    /// `/ICCBased`-Bild behält seine Werte, sie stehen als Gerätewerte im
    /// Raster). RGB-Wege rechnen weiter mit den Rohwerten; erst der Weg nach
    /// Grau deutet sie über dieses Profil. Ohne das wurden sie wie sRGB nach
    /// Grau gerechnet – ROMM-/„Generic RGB“-Scans bekamen ΔE bis 8.
    private final class SourceProfileTag {
        let profile: CGColorSpace
        init(_ profile: CGColorSpace) { self.profile = profile }
    }

    nonisolated(unsafe) private static let sourceProfileKey = UnsafeRawPointer(
        UnsafeMutablePointer<UInt8>.allocate(capacity: 1))

    /// Markiert `image` mit dem Profil seiner Rohwerte (nur dreikanalig).
    static func tagSourceProfile(_ image: CGImage, _ profile: CGColorSpace) {
        guard profile.model == .rgb, image.colorSpace?.model == .rgb else { return }
        objc_setAssociatedObject(image, sourceProfileKey, SourceProfileTag(profile),
                                 .OBJC_ASSOCIATION_RETAIN)
    }

    static func sourceProfile(of image: CGImage) -> CGColorSpace? {
        (objc_getAssociatedObject(image, sourceProfileKey) as? SourceProfileTag)?.profile
    }

    /// Für den Weg nach Grau: die Rohwerte in ihrem Profil gedeutet.
    private static func grayReady(_ image: CGImage) -> CGImage {
        guard let profile = sourceProfile(of: image),
              let interpreted = image.copy(colorSpace: profile) else { return image }
        return interpreted
    }

    /// Zeichnet per CoreGraphics in einen frischen Kontext (weißer Grund).
    private static func drawResize(_ image: CGImage, to size: PixelSize,
                                   components: Int,
                                   interpolation: CGInterpolationQuality = .high) -> CGImage? {
        // N20: nach Grau über das Quellprofil; RGB-Ergebnisse tragen es weiter.
        let profile = sourceProfile(of: image)
        let image = components == 1 ? grayReady(image) : image
        let colorSpace: CGColorSpace
        let bitmapInfo: UInt32
        switch components {
        case 1:
            colorSpace = CGColorSpaceCreateDeviceGray()
            bitmapInfo = CGImageAlphaInfo.none.rawValue
        case 4:
            colorSpace = CGColorSpaceCreateDeviceCMYK()
            bitmapInfo = CGImageAlphaInfo.none.rawValue
        default:
            colorSpace = CGColorSpace(name: CGColorSpace.sRGB)
                ?? CGColorSpaceCreateDeviceRGB()
            bitmapInfo = CGImageAlphaInfo.noneSkipLast.rawValue
        }

        guard let ctx = CGContext(data: nil,
                                  width: size.width, height: size.height,
                                  bitsPerComponent: 8, bytesPerRow: 0,
                                  space: colorSpace,
                                  bitmapInfo: bitmapInfo) else { return nil }
        ctx.interpolationQuality = interpolation
        // Weißer Grund: Bilder ohne Alpha bleiben unverändert, Bilder mit
        // Alpha bekommen einen definierten Hintergrund statt Schwarz.
        // Bei CMYK ist Weiss (0,0,0,0) – der Kontext ist bereits genullt,
        // ein Grau-Füllbefehl würde dort den falschen Farbraum ansprechen.
        if components != 4 { ctx.setFillColor(gray: 1, alpha: 1) }
        ctx.fill(CGRect(x: 0, y: 0, width: size.width, height: size.height))
        ctx.draw(image, in: CGRect(x: 0, y: 0, width: size.width, height: size.height))
        guard let result = ctx.makeImage() else { return nil }
        objc_setAssociatedObject(result, flatBitmapKey, FlatBitmapTag(components: components),
                                 .OBJC_ASSOCIATION_RETAIN)
        if components == 3, let profile { tagSourceProfile(result, profile) }
        return result
    }

    /// Kodiert über das JPEG-Backend (Roadmap Phase 1: mozjpeg, Fallback
    /// ImageIO). DEKODIEREN bleibt unten bei ImageIO – bewusst.
    static func encodeJPEG(_ image: CGImage, quality: Double) -> Data? {
        JPEGEncoder.encode(image, quality: quality, backend: .mozjpeg)
    }

    /// Explizites Backend – für Presets und Tests, die ImageIO erzwingen.
    static func encodeJPEG(_ image: CGImage, quality: Double,
                           backend: JPEGBackend,
                           mozjpegMode: JPEGEncoder.MozjpegMode = .full) -> Data? {
        JPEGEncoder.encode(image, quality: quality, backend: backend, mozjpegMode: mozjpegMode)
    }

    /// Variante mit vorbereitetem Pixelbuffer (V2-Maps-Perf): Die Bracketed
    /// Search encodiert dieselbe Referenz mit mehreren Qualitäten – der
    /// Pixelbuffer wird je Stufe EINMAL bestimmt (`JPEGEncoder.preparePixels`)
    /// und je Rung wiederverwendet. Deterministisch identisch zum Pfad ohne
    /// Vorbereitung (gleiche Pixel in denselben Shim).
    static func encodeJPEG(_ image: CGImage, quality: Double,
                           backend: JPEGBackend,
                           prepared: JPEGEncoder.PreparedPixels?,
                           mozjpegMode: JPEGEncoder.MozjpegMode = .full) -> Data? {
        JPEGEncoder.encode(image, quality: quality, backend: backend,
                           prepared: prepared, mozjpegMode: mozjpegMode)
    }

    /// Dekodiert und löst das Ergebnis von ImageIO (P0.3): Ein direkt von
    /// ImageIO stammendes CGImage verkleinert CoreGraphics beim Zeichnen über
    /// eine eigene, reduziert dekodierte Fassung der Quelle – nicht über die
    /// vollen Pixel. Referenz (Original-JPEG) und Kandidat (neues JPEG) liefen
    /// dadurch durch verschiedene Fehlerbilder: pixelgleiche Bilder maßen
    /// SSIM 0,93, ein q-0,9-Kandidat 0,74, und die Qualitätsprüfung verwarf
    /// gute Kandidaten. Das Bitmap-Abbild hat dieselben Pixel ohne diese
    /// Abkürzung.
    /// Reduziert dekodieren (1/2^`level`, ImageIO rundet die Kanten ab) mit
    /// harter Grenze: Die Maße stammen aus dem JPEG-Kopf, bevor ein Pixel
    /// dekodiert ist. So zählt nicht, was das Bilddictionary behauptet.
    /// Ebene 0 liefert dieselben Pixel wie `decodeJPEG(_:)`.
    /// `keepSourceValues` (Masterplan N5): Das PDF nennt ein eigenes Profil
    /// (/ICCBased). Es gilt vor einem im JPEG eingebetteten; die Werte werden
    /// unverändert übernommen, nicht umgerechnet.
    static func decodeJPEG(_ data: Data, level: Int, maximumPixels: Int,
                           keepSourceValues: Bool = false) -> CGImage? {
        let scaling: [CFString: Any] = level > 0
            ? [kCGImageSourceSubsampleFactor: 1 << level] : [:]
        guard let src = CGImageSourceCreateWithData(data as CFData, nil),
              CGImageSourceGetCount(src) > 0,
              let header = CGImageSourceCreateImageAtIndex(src, 0, scaling as CFDictionary),
              header.width * header.height <= maximumPixels else { return nil }
        let options = scaling.merging([kCGImageSourceShouldCacheImmediately: true]) { $1 }
        guard let decoded = CGImageSourceCreateImageAtIndex(src, 0, options as CFDictionary)
        else { return nil }
        return sourceValues(decoded, keep: keepSourceValues)
    }

    static func decodeJPEG(_ data: Data, keepSourceValues: Bool = false) -> CGImage? {
        guard let src = CGImageSourceCreateWithData(data as CFData, nil),
              CGImageSourceGetCount(src) > 0 else { return nil }
        guard let decoded = CGImageSourceCreateImageAtIndex(src, 0, [
            kCGImageSourceShouldCacheImmediately: true
        ] as CFDictionary) else { return nil }
        return sourceValues(decoded, keep: keepSourceValues)
    }

    /// Masterplan N5: Mit `keep` werden RGB-Werte als Gerätewerte gelesen –
    /// ein im JPEG eingebettetes Profil rechnet sie dann nicht um. Ohne wie
    /// bisher `materialized`.
    static func sourceValues(_ image: CGImage, keep: Bool) -> CGImage {
        if keep, image.colorSpace?.model == .rgb,
           let raw = image.copy(colorSpace: CGColorSpaceCreateDeviceRGB()) {
            return materialized(raw)
        }
        return materialized(image)
    }

    /// Die CMYK-Abtastwerte als ihr Gegenteil (255 − Wert). Die Polarität
    /// erklärt `CMYKReencode`.
    static func invertedCMYK(_ image: CGImage) -> CGImage? {
        guard var samples = rawBitmap(image, components: 4) else { return nil }
        samples.withUnsafeMutableBytes { raw in
            for i in raw.indices { raw[i] = 255 &- raw[i] }
        }
        guard let provider = CGDataProvider(data: samples as CFData) else { return nil }
        return CGImage(width: image.width, height: image.height,
                       bitsPerComponent: 8, bitsPerPixel: 32,
                       bytesPerRow: image.width * 4,
                       space: CGColorSpaceCreateDeviceCMYK(),
                       bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.none.rawValue),
                       provider: provider, decode: nil,
                       shouldInterpolate: false, intent: .defaultIntent)
    }

    /// Dieselben Pixel als eigenständiges Bitmap (Grau oder RGB). CMYK
    /// bleibt unangetastet: Das Zeichnen in einen DeviceCMYK-Kontext rechnet
    /// die Druckfarben um (CMYK-Rundlauf-Abweichung > 8, CMYKJPEGRoundTrip-
    /// Tests) – CMYK hat ohnehin ein eigenes ΔE-Gate.
    static func materialized(_ image: CGImage) -> CGImage {
        let components: Int
        switch image.colorSpace?.model {
        case .monochrome: components = 1
        case .rgb: components = 3
        default: return image
        }
        // Schon ein eigenes Bitmap dieser Art: dieselben Pixel, keine Kopie.
        if isFlatBitmap(image, components: components) { return image }
        return resize(image, to: PixelSize(width: image.width, height: image.height),
                      components: components) ?? image
    }

    /// Verlustfreie Kodierung für Grafiken: PNG-Zeilenprädiktor plus Flate.
    ///
    /// Der Prädiktor ist Teil des PDF-Standards (`/Predictor 15`) und ändert
    /// keinen Pixel. Er bildet nur die Differenz zum linken/oberen Pixel;
    /// dadurch sieht Deflate lange, gut komprimierbare Folgen statt absoluter
    /// Farbwerte. Gerade Screenshots, Diagramme und gescannte Textflächen
    /// werden damit deutlich kleiner, ohne auf JPEG auszuweichen.
    static func encodeLossless(_ image: CGImage, grayscale: Bool) -> Data? {
        encodeLossless(image, components: grayscale ? 1 : 3)
    }

    static func encodeLossless(_ image: CGImage, components: Int) -> Data? {
        guard let raw = rawBitmap(image, components: components),
              let predicted = pngPredictor(raw, width: image.width,
                                           height: image.height,
                                           components: components) else {
            return nil
        }
        return ImageProcessor.flateBest(predicted)
    }

    /// Echte verlustfreie Optimierung ohne Qualitätsänderung: Race zwischen
    /// rohem Flate und adaptivem PNG-Prädiktor + Flate. Beide dekodieren zum
    /// bitidentischen Zielraster (der Predictor-Flag steuert nur die
    /// /DecodeParms der Bridge); der kleinere gewinnt. Bisher lief immer nur
    /// der Predictor-Pfad – bei Rauschen/Verläufen bläht der Filter-Byte-Overhead
    /// plus schlechtere Entropie die Datei auf. Never-larger als bisher.
    static func encodeLosslessBest(_ image: CGImage, components: Int)
        -> (data: Data, predictor: Bool)? {
        guard let raw = rawBitmap(image, components: components) else {
            return nil
        }
        let rawFlate = ImageProcessor.flateBest(raw)
        guard let predicted = pngPredictor(raw, width: image.width,
                                           height: image.height,
                                           components: components),
              let predictedFlate = ImageProcessor.flateBest(predicted) else {
            guard let rawFlate else { return nil }
            return (rawFlate, false)
        }
        guard let rawFlate else { return (predictedFlate, true) }
        // Gleichstand → Predictor (bessere Dekompressions-Lokalität, Status quo).
        if predictedFlate.count <= rawFlate.count {
            return (predictedFlate, true)
        }
        return (rawFlate, false)
    }

    /// Adaptiver PNG-Prädiktor: pro Zeile wird die kleinste der fünf
    /// standardisierten Filterdarstellungen gewählt. Das erste Byte jeder
    /// Zeile signalisiert den Filter (0...4); die PDF-Bridge schreibt dazu
    /// `/DecodeParms << /Predictor 15 ... >>`.
    static func pngPredictor(_ raw: Data, width: Int, height: Int,
                             components: Int) -> Data? {
        guard width > 0, height > 0, (1...4).contains(components) else {
            return nil
        }
        let rowBytes = width * components
        guard raw.count == rowBytes * height else { return nil }

        let outRowBytes = rowBytes + 1
        var output = Data(count: outRowBytes * height)
        var candidates = [UInt8](repeating: 0, count: rowBytes * 5)

        raw.withUnsafeBytes { rawBuf in
            output.withUnsafeMutableBytes { outBuf in
                candidates.withUnsafeMutableBufferPointer { candBuf in
                    guard let src = rawBuf.baseAddress?.assumingMemoryBound(to: UInt8.self),
                          let dst = outBuf.baseAddress?.assumingMemoryBound(to: UInt8.self),
                          let cand = candBuf.baseAddress else { return }
                    let c0 = cand
                    let c1 = cand + rowBytes
                    let c2 = cand + rowBytes * 2
                    let c3 = cand + rowBytes * 3
                    let c4 = cand + rowBytes * 4

                    for row in 0..<height {
                        let start = row &* rowBytes
                        let prevStart = start &- rowBytes
                        let hasPrev = row > 0
                        var s0 = 0, s1 = 0, s2 = 0, s3 = 0, s4 = 0

                        for index in 0..<rowBytes {
                            let cur = src[start &+ index]
                            let left: UInt8 = index >= components ? src[start &+ index &- components] : 0
                            let up: UInt8 = hasPrev ? src[prevStart &+ index] : 0
                            let ul: UInt8 = (hasPrev && index >= components) ? src[prevStart &+ index &- components] : 0

                            let v0 = cur
                            let v1 = cur &- left
                            let v2 = cur &- up
                            let v3 = cur &- UInt8((Int(left) &+ Int(up)) >> 1)
                            let v4 = cur &- paeth(left: left, up: up, upperLeft: ul)

                            c0[index] = v0
                            c1[index] = v1
                            c2[index] = v2
                            c3[index] = v3
                            c4[index] = v4

                            s0 &+= predictorScore(v0)
                            s1 &+= predictorScore(v1)
                            s2 &+= predictorScore(v2)
                            s3 &+= predictorScore(v3)
                            s4 &+= predictorScore(v4)
                        }

                        var bestType = 0
                        var bestScore = s0
                        if s1 < bestScore { bestScore = s1; bestType = 1 }
                        if s2 < bestScore { bestScore = s2; bestType = 2 }
                        if s3 < bestScore { bestScore = s3; bestType = 3 }
                        if s4 < bestScore { bestType = 4 }

                        let outStart = row &* outRowBytes
                        dst[outStart] = UInt8(bestType)
                        memcpy(dst + outStart + 1, cand + bestType &* rowBytes, rowBytes)
                    }
                }
            }
        }
        return output
    }

    @inline(__always)
    private static func predictorScore(_ byte: UInt8) -> Int {
        let v = Int(byte)
        return v <= 128 ? v : 256 &- v
    }

    @inline(__always)
    private static func paeth(left: UInt8, up: UInt8,
                              upperLeft: UInt8) -> UInt8 {
        let a = Int(left), b = Int(up), c = Int(upperLeft)
        let p = a &+ b &- c
        let da = abs(p &- a)
        let db = abs(p &- b)
        let dc = abs(p &- c)
        if da <= db && da <= dc { return left }
        if db <= dc { return up }
        return upperLeft
    }

    /// Rohe Pixelbytes ohne Zeilenpadding – exakt das Layout, das ein
    /// PDF-Bildstream erwartet.
    static func rawBitmap(_ image: CGImage, grayscale: Bool) -> Data? {
        rawBitmap(image, components: grayscale ? 1 : 3)
    }

    static func rawBitmap(_ image: CGImage, components: Int) -> Data? {
        let image = components == 1 ? grayReady(image) : image   // N20
        let width = image.width, height = image.height
        let bytesPerRow = width * components
        var buffer = [UInt8](repeating: 0, count: bytesPerRow * height)

        let colorSpace: CGColorSpace = components == 1
            ? CGColorSpaceCreateDeviceGray()
            : (components == 4 ? CGColorSpaceCreateDeviceCMYK()
                               : CGColorSpaceCreateDeviceRGB())
        // Grau und CMYK schreibt CoreGraphics direkt in der gewünschten
        // Bytebreite; nur 3-Byte-RGB kann es nicht, deshalb dort der Umweg
        // über RGBX mit anschliessendem Entfernen der Alphaspalte.
        if components != 3 {
            let ok = buffer.withUnsafeMutableBytes { raw -> Bool in
                guard let ctx = CGContext(data: raw.baseAddress,
                                          width: width, height: height,
                                          bitsPerComponent: 8,
                                          bytesPerRow: bytesPerRow,
                                          space: colorSpace,
                                          bitmapInfo: CGImageAlphaInfo.none.rawValue)
                else { return false }
                ctx.draw(image, in: CGRect(x: 0, y: 0, width: width, height: height))
                return true
            }
            return ok ? Data(buffer) : nil
        }

        var padded = [UInt8](repeating: 0, count: width * 4 * height)
        let ok = padded.withUnsafeMutableBytes { raw -> Bool in
            guard let ctx = CGContext(data: raw.baseAddress,
                                      width: width, height: height,
                                      bitsPerComponent: 8,
                                      bytesPerRow: width * 4,
                                      space: colorSpace,
                                      bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue)
            else { return false }
            ctx.draw(image, in: CGRect(x: 0, y: 0, width: width, height: height))
            return true
        }
        guard ok else { return nil }

        for row in 0..<height {
            for column in 0..<width {
                let source = row * width * 4 + column * 4
                let destination = row * bytesPerRow + column * 3
                buffer[destination] = padded[source]
                buffer[destination + 1] = padded[source + 1]
                buffer[destination + 2] = padded[source + 2]
            }
        }
        return Data(buffer)
    }
}

// MARK: - Zielgrößen-Wiederholung (2026-12-05) – Erzeugungs-Memo je Operation

/// Ergebnis der Kandidatenerzeugung (inkl. MRC-Bündel) EINER compress()-
/// Operation, damit die validierte Zielgrößen-Wiederholung derselben
/// unveränderten Quelle nicht erneut kodiert und misst. Gehört dem
/// `CandidateStore` der Operation (gleiche Lebenszeit, gleiches Aufräumen);
/// die Payloads, auf die die Sets zeigen, liegen in genau diesem Store.
/// Gefüllt wird er nur auf Anforderung (`Request`) – Läufe ohne Zielgröße
/// hinterlassen nichts.
final class CandidateGenerationMemo: @unchecked Sendable {
    enum Mode: Sendable, Equatable {
        /// Frisch erzeugen und für eine spätere Wiederholung festhalten.
        case record
        /// Bei passendem Schlüssel wiederverwenden, sonst wie `record`.
        case reuse
    }

    /// Identität der Quelldatei (stat). ctime ändert sich bei JEDEM
    /// Schreiben und lässt sich nicht zurücksetzen; atomares Ersetzen
    /// ändert die Inode.
    struct SourceIdentity: Equatable, Sendable {
        let device: Int64
        let inode: UInt64
        let size: Int64
        let mtimeSec: Int
        let mtimeNsec: Int
        let ctimeSec: Int
        let ctimeNsec: Int

        static func of(_ url: URL) -> SourceIdentity? {
            var info = stat()
            guard stat(url.path, &info) == 0 else { return nil }
            return SourceIdentity(device: Int64(info.st_dev),
                                  inode: UInt64(info.st_ino),
                                  size: Int64(info.st_size),
                                  mtimeSec: info.st_mtimespec.tv_sec,
                                  mtimeNsec: info.st_mtimespec.tv_nsec,
                                  ctimeSec: info.st_ctimespec.tv_sec,
                                  ctimeNsec: info.st_ctimespec.tv_nsec)
        }
    }

    /// Anforderung des Aufrufers; `source` wurde VOR dem Öffnen erfasst.
    struct Request: Sendable {
        let mode: Mode
        let inputURL: URL
        let source: SourceIdentity

        init?(mode: Mode?, inputURL: URL) {
            guard let mode, let source = SourceIdentity.of(inputURL) else { return nil }
            self.mode = mode
            self.inputURL = inputURL
            self.source = source
        }
    }

    struct Key: Equatable {
        let documentID: String
        let documentBytes: Int
        let source: SourceIdentity
        let options: CompressionOptions
        let effectiveOptions: CompressionOptions
        let resources: [PDFImageResource]
        let pageAnalyses: [PageAnalysis]
        let mrcOnDemand: Bool
    }
    typealias Entries = [(resource: PDFImageResource, generated: CandidateGenerator.Generated)]

    private let lock = NSLock()
    private var stored: (key: Key, entries: Entries, epoch: UInt64)?

    /// Treffer nur bei gleichem Schlüssel UND seit dem Festhalten unver-
    /// ändertem Store (Mutations-Epoche, Spill-Dateien vorhanden). Der
    /// Memo-Lock wird VOR jedem Store-Zugriff freigegeben – `cancel` nimmt
    /// die Locks in der Gegenreihenfolge, verschachtelt wäre das ein Deadlock.
    func entries(for key: Key, in store: CandidateStore) -> Entries? {
        lock.lock()
        let snapshot = stored
        lock.unlock()
        guard let snapshot, snapshot.key == key else { return nil }
        var expected: [(candidate: CandidateID, resource: PDFObjectID,
                        payload: CandidatePayload)] = []
        for entry in snapshot.entries {
            for (id, payload) in entry.generated.payloadByCandidate {
                expected.append((id, entry.resource.objectID, payload))
            }
        }
        guard store.isUnchanged(since: snapshot.epoch, payloads: expected) else { return nil }
        return snapshot.entries
    }

    /// Hält nur den LETZTEN Stand (ein Eintrag), der Speicher wächst nicht
    /// mit den Läufen. `epoch` ist die Store-Epoche NACH den Schreibzugriffen
    /// der Erzeugung (`CandidateStore.currentEpoch()`).
    func record(_ entries: Entries, for key: Key, epoch: UInt64) {
        lock.lock(); defer { lock.unlock() }
        stored = (key, entries, epoch)
    }

    func removeAll() {
        lock.lock(); defer { lock.unlock() }
        stored = nil
    }
}
