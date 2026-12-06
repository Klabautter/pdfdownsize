//
//  PDFToolsApp.swift
//  PDFTools
//

import SwiftUI

/// „Öffnen mit"/Dock mit mehreren Dateien: `onOpenURL` meldet davon nur die
/// erste. Der App-Delegate bekommt die ganze Liste und reicht sie an das
/// Fenster weiter (Sichtabnahme 2026-10-13).
final class OpenFilesDelegate: NSObject, NSApplicationDelegate {
    static let didReceiveFiles = Notification.Name("PDFdownsize.didReceiveFiles")

    /// Die Instanz, die `NSApplicationDelegateAdaptor` anlegt. `NSApp.delegate`
    /// ist unter SwiftUI ein interner Wrapper und lässt sich nicht casten.
    nonisolated(unsafe) static weak var current: OpenFilesDelegate?

    override init() {
        super.init()
        Self.current = self
    }

    /// Dateien, die vor dem ersten `RootView.onAppear` über „Öffnen mit“
    /// oder das Dock ankamen – ohne Puffer ging die Notification beim Kaltstart
    /// ins Leere.
    @MainActor private var bufferedOpenURLs: [URL] = []
    @MainActor private var receiverReady = false

    @MainActor
    func application(_ application: NSApplication, open urls: [URL]) {
        guard !urls.isEmpty else { return }
        if receiverReady {
            NotificationCenter.default.post(name: Self.didReceiveFiles, object: urls)
        } else {
            bufferedOpenURLs.append(contentsOf: urls)
        }
    }

    @MainActor
    func drainBufferedOpenURLs() -> [URL] {
        receiverReady = true
        let pending = bufferedOpenURLs
        bufferedOpenURLs = []
        return pending
    }

    // MARK: Beenden (Masterplan B3)
    //
    // Vorher gab es kein `applicationShouldTerminate`: ⌘Q verwarf ein
    // ungesichertes Ergebnis und einen laufenden Lauf ohne Rückfrage, und
    // `willTerminate` löschte den Sitzungsordner gleich mit.

    /// Von RootView gesetzt: sammelt ungesicherte Ergebnisse und Läufe der
    /// vier Werkzeuge.
    var pendingWork: (@MainActor () -> PendingWork)?
    /// Von RootView gesetzt: zeigt den Verwerfen-Dialog und meldet die Antwort.
    var confirmQuit: (@MainActor (PendingWork, @escaping (Bool) -> Void) -> Void)?

    @MainActor
    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        guard let work = pendingWork?(), work.needsConfirmation,
              let confirmQuit else { return .terminateNow }
        confirmQuit(work) { sender.reply(toApplicationShouldTerminate: $0) }
        return .terminateLater
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }
}

/// Was beim Beenden oder Fensterschließen verloren ginge.
struct PendingWork: Equatable {
    var unsavedResult = false
    var running = false
    var needsConfirmation: Bool { unsavedResult || running }
}

/// Einstieg des Programms. Der Hilfsprozess (`--probe`, Masterplan N16)
/// zweigt hier ab, BEVOR SwiftUI eine App aufbaut: kein Fenster, kein
/// Dock-Symbol, keine Aktualisierungsprüfung.
@main
enum PDFdownsizeMain {
    static func main() {
        ProbeMode.runIfRequested()
        BenchmarkMode.runIfRequested()
        #if DEBUG
        // Hosted unit tests need an AppKit run loop for XCTest injection, not
        // SwiftUI scenes, update checks, a Dock icon, or a visible window.
        if NSClassFromString("XCTestCase") != nil
            || ProcessInfo.processInfo.environment["XCTestConfigurationFilePath"] != nil
            || ProcessInfo.processInfo.environment["XCTestBundlePath"] != nil {
            let app = NSApplication.shared
            app.setActivationPolicy(.prohibited)
            app.run()
            return
        }
        #endif
        PDFToolsApp.main()
    }
}

struct PDFToolsApp: App {
    @NSApplicationDelegateAdaptor(OpenFilesDelegate.self) private var openFilesDelegate
    // intern (nicht private): Commands.swift-Erweiterung greift darauf zu.
    @FocusedValue(\.appTool) var activeTool: AppTool?
    @FocusedValue(\.selectTool) var selectTool: ToolSelector?
    @FocusedObject var organizeVM: MergeViewModel?
    @FocusedObject var compressionVM: CompressionViewModel?
    @FocusedObject var conversionVM: ConversionViewModel?
    @FocusedObject var ocrVM: OCRViewModel?
    @FocusedObject var discardGuard: DiscardGuard?
    // intern: Commands.swift (App-Menü) greift darauf zu.
    @StateObject var updateChecker = UpdateChecker()

    init() {
        // Temp-Bild-PDFs früherer Sessions wegwerfen (Review P0.4);
        // Dateien der laufenden Session entstehen erst nach diesem Punkt.
        ImageImporter.cleanupStaleImports()
        // Nicht gesicherte Ergebnisse: Reste beendeter Sitzungen weg, die
        // eigenen verschwinden beim Beenden.
        SessionScratch.cleanupAbandoned()
        SessionScratch.removeOnTermination()
    }

    var body: some Scene {
        // Single-Window-Tool-App: Dokument-Events (Open With/Finder) routen in das
        // bestehende Fenster, statt ein zweites zu öffnen (WindowGroup würde duplizieren).
        Window("PDFdownsize", id: "main") {
            RootView()
        }
        .defaultSize(width: 1100, height: 720)
        .handlesExternalEvents(matching: ["*"])
        .commands {
            appCommands
        }

        Window("Lizenzen", id: "licenses") {
            LicensesView()
        }
        .defaultSize(width: 820, height: 560)
    }
}
