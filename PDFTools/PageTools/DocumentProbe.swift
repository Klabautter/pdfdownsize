import Foundation
import pdfcore

/// Eine Vorprüfung für alle vier Werkzeuge und den Stapel (Masterplan B1).
///
/// Vorher wurden passwortgeschützte, leere und abgeschnittene PDFs wie
/// Dokumente geladen: „Wird geschätzt …“ blieb stehen, und erst nach einem
/// Klick erschien „PDFTools.PDFCoreError-Fehler 0.“. Der Kern unterschied die
/// Fälle längst (PDFCORE_ERR_OPEN, PDFCORE_ERR_PASSWORD) – gefragt hat ihn
/// vor dem Lauf niemand.
///
/// Geöffnet wird über pdfcore, dieselbe Wahrheit wie der Lauf – nicht über
/// PDFKit, das manches öffnet, woran die Verarbeitung dann scheitert.
enum DocumentProbe {

    enum Verdict: Equatable, Sendable {
        case ok(pageCount: Int)
        /// Benutzerpasswort nötig.
        case locked
        /// 0 Byte oder 0 Seiten.
        case empty
        /// Kein PDF, abgeschnitten, kaputt.
        case unreadable
        case missing

        var isOK: Bool {
            if case .ok = self { return true }
            return false
        }

        /// Ein Satz für die Dokumentfläche – was ist los?
        var title: String {
            switch self {
            case .ok: return ""
            case .locked: return String(localized: "Diese PDF ist passwortgeschützt.")
            case .empty: return String(localized: "Diese PDF ist leer.")
            case .unreadable: return String(localized: "Diese Datei ist keine lesbare PDF.")
            case .missing: return String(localized: "Die Datei ist nicht mehr da.")
            }
        }

        /// Was jetzt? Der nächste Schritt.
        var detail: String {
            switch self {
            case .ok: return ""
            case .locked:
                return String(localized: "Ohne das Passwort lässt sie sich nicht verarbeiten. Das Original bleibt unverändert.")
            case .empty:
                return String(localized: "Sie enthält keine Seiten, die sich verarbeiten lassen.")
            case .unreadable:
                return String(localized: "Sie ist beschädigt oder unvollständig, zum Beispiel nach einem abgebrochenen Download.")
            case .missing:
                return String(localized: "Sie wurde verschoben oder gelöscht.")
            }
        }

        /// Kurzform für eine Stapelzeile.
        var shortLabel: String {
            switch self {
            case .ok: return ""
            case .locked: return String(localized: "Passwortgeschützt")
            case .empty: return String(localized: "Leer")
            case .unreadable: return String(localized: "Nicht lesbar")
            case .missing: return String(localized: "Nicht gefunden")
            }
        }
    }

    // MARK: Nicht unterstützte Dateien beim Import

    /// Wie viele Dateien eine Meldung höchstens anliest. Die Meldungen
    /// entstehen synchron auf dem Main Thread (Drop, „Öffnen mit“); bei
    /// hundert gezogenen Dateien bleibt es so bei 16 kurzen Lesezugriffen.
    /// Der Rest fällt für die Wortwahl unter „keine PDF“ – nur ein Hinweis.
    nonisolated static let signatureProbeLimit = 16

    /// Beginnt die Datei wie eine PDF? Gelesen werden höchstens 1 KB – PDF
    /// erlaubt Vorspann vor `%PDF-` (Abschnitt 7.5.2, qpdf toleriert das).
    ///
    /// Läuft synchron auf dem Main Thread, darf also nie warten:
    /// - nur `file:`-URLs – nichts anderes wird geöffnet;
    /// - geöffnet mit `O_NONBLOCK`, geprüft wird der Deskriptor selbst
    ///   (`fstat`): eine FIFO, ein Gerät oder ein Socket blockiert so weder
    ///   beim Öffnen noch beim Lesen, auch wenn die Datei zwischen Wahl und
    ///   Prüfung ausgetauscht wurde. Symlinks auf reguläre Dateien gelten;
    /// - iCloud-Platzhalter (`SF_DATALESS`) werden nicht gelesen – Lesen
    ///   löste einen Download aus. Sie zählen als „keine PDF“.
    /// Netzlaufwerke können trotzdem langsam antworten; dagegen hilft nur
    /// `signatureProbeLimit`.
    nonisolated static func hasPDFSignature(_ url: URL) -> Bool {
        guard url.isFileURL else { return false }
        let fd = url.withUnsafeFileSystemRepresentation { path -> Int32 in
            guard let path else { return -1 }
            return open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY)
        }
        guard fd >= 0 else { return false }
        defer { close(fd) }
        var info = stat()
        guard fstat(fd, &info) == 0,
              (info.st_mode & S_IFMT) == S_IFREG,
              info.st_size > 0,
              (info.st_flags & UInt32(SF_DATALESS)) == 0 else { return false }
        var head = [UInt8](repeating: 0, count: 1024)
        let count = head.withUnsafeMutableBytes { read(fd, $0.baseAddress, $0.count) }
        guard count > 0 else { return false }
        return Data(head[0..<count]).range(of: Data("%PDF-".utf8)) != nil
    }

    /// Ist unter den ersten `signatureProbeLimit` Dateien eine PDF ohne
    /// Endung `.pdf`? Bilder werden nicht angelesen.
    nonisolated private static func containsMisnamedPDF(_ urls: [URL]) -> Bool {
        urls.lazy
            .filter { !ImageImporter.isSupported($0) }
            .prefix(signatureProbeLimit)
            .contains(where: hasPDFSignature)
    }

    /// Satz für Dateien, die kein Werkzeug annimmt (weder `.pdf` noch ein
    /// unterstütztes Bild). Vorher verwarfen Komprimieren und Organisieren
    /// solche Dateien aus „Öffnen mit“, Dock oder `--open` kommentarlos.
    ///
    /// Eine PDF mit falscher oder fehlender Endung (z. B. „Rechnung“ oder
    /// „scan.pdf.download“) wird benannt: Die Verarbeitung erkennt PDFs an
    /// der Endung, umbenennen ist der nächste Schritt.
    nonisolated static func unsupportedFilesMessage(for urls: [URL]) -> String {
        if urls.count == 1, let url = urls.first {
            let name = url.lastPathComponent
            if hasPDFSignature(url) {
                return String(localized: "„\(name)“ ist eine PDF, hat aber nicht die Endung .pdf. Benenne sie im Finder in „….pdf“ um und öffne sie erneut.")
            }
            return String(localized: "„\(name)“ ist keine PDF. PDFdownsize öffnet PDF-Dateien und Bilder.")
        }
        if containsMisnamedPDF(urls) {
            return String(localized: "Keine der Dateien hat die Endung .pdf. PDFs mit anderer Endung bitte im Finder in „….pdf“ umbenennen.")
        }
        return String(localized: "Keine der Dateien ist eine PDF. PDFdownsize öffnet PDF-Dateien und Bilder.")
    }

    /// Hinweis, wenn aus einer gemischten Auswahl nur die PDFs übernommen
    /// wurden: Die gültigen Dateien sind offen, die übrigen nennt der Satz
    /// (höchstens drei Namen), damit niemand eine fehlende Datei sucht.
    /// `nil`, wenn nichts übersprungen wurde.
    nonisolated static func skippedFilesMessage(for skipped: [URL]) -> String? {
        var seen = Set<URL>()
        let unique = skipped.filter { seen.insert($0.standardizedFileURL).inserted }
        guard !unique.isEmpty else { return nil }
        if unique.count == 1, let url = unique.first {
            let name = url.lastPathComponent
            if hasPDFSignature(url) {
                return String(localized: "„\(name)“ wurde nicht übernommen: Sie ist eine PDF, hat aber nicht die Endung .pdf. Benenne sie im Finder in „….pdf“ um und füge sie erneut hinzu.")
            }
            return String(localized: "„\(name)“ wurde nicht übernommen, weil sie keine PDF ist.")
        }
        let shownCount = 3
        var names = unique.prefix(shownCount).map { "„\($0.lastPathComponent)“" }
        if unique.count > shownCount {
            let more = unique.count - shownCount
            names.append(String(localized: "\(more) weitere"))
        }
        let list = names.formatted(.list(type: .and))
        if containsMisnamedPDF(unique) {
            return String(localized: "\(unique.count) Dateien wurden nicht übernommen: \(list). Darunter sind PDFs ohne die Endung .pdf – bitte im Finder in „….pdf“ umbenennen und erneut hinzufügen.")
        }
        return String(localized: "\(unique.count) Dateien wurden nicht übernommen, weil sie keine PDFs sind: \(list).")
    }

    /// Abseits des Main Threads aufrufen. Kosten: ein Öffnen über qpdf (liest
    /// Trailer und Querverweise, keine Streams).
    nonisolated static func inspect(_ url: URL) -> Verdict {
        inspect(url, password: nil)
    }

    /// Mit Passwort (Masterplan B2): `.locked` heißt dann „falsches Passwort“.
    nonisolated static func inspect(_ url: URL, password: String?) -> Verdict {
        let path = url.path
        guard let attributes = try? FileManager.default.attributesOfItem(atPath: path) else {
            return .missing
        }
        if (attributes[.size] as? NSNumber)?.int64Value ?? 0 == 0 { return .empty }
        do {
            let document = try PDFCoreDocument(path: path, password: password)
            let pages = document.pageCount
            if pages < 0 { return .unreadable }
            return pages == 0 ? .empty : .ok(pageCount: pages)
        } catch PDFCoreError.openFailed(let code) where code == PDFCORE_ERR_PASSWORD.rawValue {
            return .locked
        } catch {
            return .unreadable
        }
    }
}

extension PDFCoreError: LocalizedError {
    var errorDescription: String? {
        switch self {
        case .openFailed(let code) where code == PDFCORE_ERR_PASSWORD.rawValue:
            return String(localized: "Diese PDF ist passwortgeschützt und lässt sich so nicht verarbeiten.")
        case .openFailed:
            return String(localized: "Die Datei ist keine lesbare PDF (beschädigt oder unvollständig).")
        case .checkFailed:
            return String(localized: "Die PDF hat Strukturfehler, die eine sichere Verarbeitung verhindern.")
        case .internalError:
            return String(localized: "Unerwarteter Fehler in der PDF-Verarbeitung. Das Original ist unverändert.")
        }
    }
}
