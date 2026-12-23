import Foundation

// MARK: - Masterplan §9.12 – Candidate Store
//
// 100 Bilder × mehrere Kandidaten übersteigen jeden RAM-Cache. Der Store
// verwaltet Payloads nach Größe:
//
//     klein    → RAM (bis zur Payload-Grenze und innerhalb des Budgets)
//     groß     → Temp-Datei im Workspace-Temp
//     sehr groß→ regenerierbar: nur Metadaten (Rezept), der Executor kodiert
//                den Kandidaten deterministisch aus den Planparametern neu
//
// Dateinamen sind deterministisch (Ressource + CandidateID), das Instanz-
// verzeichnis isoliert parallele Läufe. Aufräumen ist RAII: deinit und
// cancel() entfernen alles. CompressionPlanArtifacts verweist je Bild auf die
// Payload des GEWÄHLTEN Kandidaten. Was nicht im RAM liegt, trägt die
// Prüfsumme der beim Planen geprüften Bytes.

/// Ablageort einer Kandidaten-Payload.
enum CandidatePayload: Equatable, Sendable {
    case memory(Data)
    case file(URL, bytes: Int, sha256: String)
    case regenerable(CandidateRecipe)

    var byteCount: Int? {
        switch self {
        case .memory(let data): return data.count
        case .file(_, let bytes, _): return bytes
        case .regenerable: return nil
        }
    }

    /// Ob `data` genau die Bytes sind, die beim Planen geprüft wurden.
    func matches(_ data: Data) -> Bool {
        switch self {
        case .memory(let planned): return planned == data
        case .file(_, _, let sha256): return sha256 == FileDigest.sha256(data)
        case .regenerable(let recipe): return recipe.sha256 == FileDigest.sha256(data)
        }
    }
}

/// Rezept eines nur metadatierten Kandidaten. Der Executor erzeugt die
/// Bytes deterministisch aus den Planparametern neu (Finding 11); das
/// Rezept dokumentiert für Trace/Benchmark, WAS neu zu erzeugen wäre.
struct CandidateRecipe: Equatable, Codable, Sendable {
    let resourceID: String
    let candidateID: String
    let kindSummary: String
    let pixelCount: Int
    let estimatedBytes: Int
    /// Prüfsumme der geplanten Bytes: Nur wer sie trifft, wird eingesetzt.
    let sha256: String
}

 final class CandidateStore: @unchecked Sendable {

    struct Config: Sendable {
        /// Gesamtes RAM-Budget für Kandidaten-Payloads (§9.12: 96–128 MB).
        var ramBudgetBytes: Int = 96 * 1024 * 1024
        /// Payloads oberhalb dieser Grenze gehen direkt auf die Platte.
        var ramPayloadLimitBytes: Int = 8 * 1024 * 1024
        /// Payloads oberhalb dieser Grenze bleiben metadata-only.
        var filePayloadLimitBytes: Int = 64 * 1024 * 1024
    }

    private let config: Config
    /// Instanz-isoliertes Temp-Verzeichnis (parallele Läufe stören sich nicht).
    private let directory: URL
    private let lock = NSLock()
    private var payloads: [String: CandidatePayload] = [:]
    private var cancelled = false
    /// Mutations-Epoche: steigt bei JEDER Änderung der Payload-Tabelle
    /// (`store`, `cancel`). Das Erzeugungs-Memo merkt sich die Epoche beim
    /// Festhalten; jede spätere Änderung – auch ein gleich großes Über-
    /// schreiben desselben Schlüssels – verwirft den Treffer in O(1).
    private var epoch: UInt64 = 0

    /// V2-Maps-Perf – Session-Scope-Cache dekodierter Quellraster: Dekodiere
    /// EINMAL je (Ressource, Ebene), verwende das Pixelraster für alle
    /// Quality-Rungs der Bracketed Search wieder. Lebenszeit = Lebenszeit des
    /// Stores (eine compress()-Operation inkl. Re-Plans); Budget mit
    /// LRU-Verdrängung, RAII über cancel()/deinit (siehe PixelDecodeCache).
    let pixelCache: PixelDecodeCache

    /// Zielgrößen-Wiederholung (2026-12-05): Gedächtnis der Kandidaten-
    /// erzeugung des Planners für DIESE Operation. Lebenszeit, Scope und
    /// Aufräumen wie `pixelCache` – nie über Dateien oder Operationen hinweg.
    let generationMemo = CandidateGenerationMemo()

    private(set) var ramBytes = 0
    private(set) var fileBytes = 0
    /// Wie viele Payloads wegen Budget/Grenzen auf die Platte gewandert sind.
    private(set) var spilledToDisk = 0
    /// Wie viele Payloads metadata-only verwaltet werden.
    private(set) var regenerableCount = 0

    init(config: Config = Config(), directory: URL? = nil,
         pixelCache: PixelDecodeCache = PixelDecodeCache()) {
        self.config = config
        self.pixelCache = pixelCache
        // N36: Im Sitzungsordner, damit Payloads entsperrter Quellen beim
        // Beenden oder nach Absturz zuverlässig abgeräumt werden.
        let base = directory ?? SessionScratch.directory
            .appendingPathComponent("CandidateStore-\(UUID().uuidString)",
                                    isDirectory: true)
        self.directory = base
        try? FileManager.default.createDirectory(at: base,
                                                  withIntermediateDirectories: true)
    }

    deinit { cleanupLockedState() }

    // MARK: Ablegen

    /// Legt eine Payload ab und entscheidet die Ablageart nach Größe und
    /// Budget. Deterministischer Schlüssel: Ressource + CandidateID.
    @discardableResult
    func store(_ data: Data,
               resource: PDFObjectID,
               candidate: CandidateID,
               kind: CandidateKind) -> CandidatePayload {
        lock.lock(); defer { lock.unlock() }
        epoch &+= 1
        let key = Self.key(candidate: candidate, resource: resource)
        if let existing = payloads[key] {
            releaseBytes(existing)
            removeFile(of: existing)
        }
        guard !cancelled, !data.isEmpty else {
            return regenerablePayload(key: key, resource: resource,
                                      candidate: candidate, kind: kind,
                                      planned: data)
        }

        // 1. Klein → RAM (Payload-Grenze UND Gesamtbudget).
        if data.count <= config.ramPayloadLimitBytes,
           ramBytes + data.count <= config.ramBudgetBytes {
            ramBytes += data.count
            let payload = CandidatePayload.memory(data)
            payloads[key] = payload
            return payload
        }

        // 2. Groß → Temp-Datei mit deterministischem Namen.
        if data.count <= config.filePayloadLimitBytes {
            let url = directory.appendingPathComponent(Self.fileName(for: key) + ".bin")
            do {
                try data.write(to: url, options: .atomic)
                fileBytes += data.count
                spilledToDisk += 1
                let payload = CandidatePayload.file(url, bytes: data.count,
                                                    sha256: FileDigest.sha256(data))
                payloads[key] = payload
                return payload
            } catch {
                // Schreibfehler: lieber metadata-only alsabortieren.
                return regenerablePayload(key: key, resource: resource,
                                          candidate: candidate, kind: kind,
                                          planned: data)
            }
        }

        // 3. Sehr groß → metadata-only.
        return regenerablePayload(key: key, resource: resource,
                                  candidate: candidate, kind: kind,
                                  planned: data)
    }

    private func regenerablePayload(key: String, resource: PDFObjectID,
                                    candidate: CandidateID, kind: CandidateKind,
                                    planned: Data) -> CandidatePayload {
        regenerableCount += 1
        let recipe = CandidateRecipe(
            resourceID: CandidateSet.resourceID(for: resource),
            candidateID: candidate.rawValue,
            kindSummary: Self.kindSummary(kind),
            pixelCount: 0,
            estimatedBytes: planned.count,
            sha256: FileDigest.sha256(planned))
        let payload = CandidatePayload.regenerable(recipe)
        payloads[key] = payload
        return payload
    }

    // MARK: Lesen

    func payload(for candidate: CandidateID, resource: PDFObjectID) -> CandidatePayload? {
        lock.lock(); defer { lock.unlock() }
        return payloads[Self.key(candidate: candidate, resource: resource)]
    }

    /// Aktuelle Mutations-Epoche; `nil` nach `cancel` (dann wird nichts
    /// mehr festgehalten).
    func currentEpoch() -> UInt64? {
        lock.lock(); defer { lock.unlock() }
        return cancelled ? nil : epoch
    }

    /// Ob die Payloads seit `recordedEpoch` unverändert sind: kein `cancel`,
    /// keine Mutation (gleiche Epoche), jeder Schlüssel noch mit derselben
    /// Ablage belegt und jede Spill-Datei noch vorhanden in erwarteter Größe
    /// (externes Löschen/Kürzen erkennt die Epoche nicht). Nimmt AUSSCHLIESS-
    /// LICH den Store-Lock – nie verschachtelt mit dem Memo-Lock.
    func isUnchanged(since recordedEpoch: UInt64,
                     payloads expected: [(candidate: CandidateID, resource: PDFObjectID,
                                          payload: CandidatePayload)]) -> Bool {
        lock.lock(); defer { lock.unlock() }
        guard !cancelled, epoch == recordedEpoch else { return false }
        for item in expected {
            guard let current = payloads[Self.key(candidate: item.candidate,
                                                  resource: item.resource)] else { return false }
            switch (current, item.payload) {
            case (.memory(let x), .memory(let y)):
                guard x.count == y.count else { return false }
            case (.file(let x, let xBytes, let xHash), .file(let y, let yBytes, let yHash)):
                guard x == y, xBytes == yBytes, xHash == yHash,
                      let size = (try? FileManager.default.attributesOfItem(atPath: x.path))?[.size]
                        as? NSNumber, size.intValue == xBytes else { return false }
            case (.regenerable(let x), .regenerable(let y)):
                guard x == y else { return false }
            default:
                return false
            }
        }
        return true
    }

    /// Lädt die Bytes einer Payload; `nil` für regenerierbare Kandidaten und
    /// für Dateien, die nicht mehr die geplanten Bytes enthalten.
    func data(for payload: CandidatePayload) -> Data? {
        switch payload {
        case .memory(let data): return data
        case .file(let url, _, _):
            lock.lock(); defer { lock.unlock() }
            return (try? Data(contentsOf: url)).flatMap { payload.matches($0) ? $0 : nil }
        case .regenerable: return nil
        }
    }

    // MARK: Aufräumen

    /// Entfernt ALLE Payloads (Dateien sofort, RAM-Verweise geleert). Nach
    /// `cancel` liefert `store` nur noch regenerierbare Rezepte.
    func cancel() {
        lock.lock()
        cancelled = true
        epoch &+= 1
        for payload in payloads.values { removeFile(of: payload) }
        payloads.removeAll()
        ramBytes = 0
        fileBytes = 0
        try? FileManager.default.removeItem(at: directory)
        lock.unlock()
        // Bewusst NACH dem Freigeben des Store-Locks: Memo und Pixel-Cache
        // haben eigene Locks, verschachtelte Locks in entgegengesetzter
        // Reihenfolge wären ein Deadlock-Risiko. Die Epoche ist bereits
        // erhöht, ein bis hierher noch gehaltener Memo-Stand trifft nicht mehr.
        pixelCache.removeAll()
        generationMemo.removeAll()
    }

    private func cleanupLockedState() {
        lock.lock()
        for payload in payloads.values { removeFile(of: payload) }
        payloads.removeAll()
        try? FileManager.default.removeItem(at: directory)
        lock.unlock()
        pixelCache.removeAll()
    }

    private func releaseBytes(_ payload: CandidatePayload) {
        switch payload {
        case .memory(let data): ramBytes -= data.count
        case .file(_, let bytes, _): fileBytes -= bytes
        case .regenerable: break
        }
    }

    private func removeFile(of payload: CandidatePayload) {
        if case .file(let url, _, _) = payload {
            try? FileManager.default.removeItem(at: url)
        }
    }

    // MARK: Schlüssel

    private static func key(candidate: CandidateID, resource: PDFObjectID) -> String {
        "\(resource.objectNumber)-\(resource.generation)-\(candidate.rawValue)"
    }

    /// Dateinamen-safe, deterministisch aus dem Schlüssel abgeleitet.
    private static func fileName(for key: String) -> String {
        String(key.map { $0.isLetter || $0.isNumber || $0 == "-" ? $0 : "_" })
    }

    static func kindSummary(_ kind: CandidateKind) -> String {
        switch kind {
        case .keep: return "keep"
        case .jpeg: return "jpeg"
        case .flate: return "flate"
        case .indexedFlate: return "indexedFlate"
        case .ccittG4: return "ccittG4"
        case .jbig2Lossless: return "jbig2Lossless"
        case .bilevelResampled: return "bilevelResampled"
        case .cmykJPEG: return "cmykJPEG"
        case .jpegRepack: return "jpegRepack"
        case .fontKeep: return "fontKeep"
        case .fontSubset: return "fontSubset"
        case .resourceDedup: return "resourceDedup"
        case .mrc: return "mrc"
        }
    }
}
