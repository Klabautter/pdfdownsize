import AppKit

/// Messlauf ohne Oberfläche (2026-10-13), für Laufzeitvergleiche im
/// RELEASE-Build – Debug verzerrt die Zeiten, und Tests lassen sich im
/// Release nicht gegen das Modul bauen.
///
///     PDFdownsize.app/Contents/MacOS/PDFdownsize \
///         --bench <eingabe.pdf> --mode klein|smart|qualitaet \
///         --report <bericht.json> [--out <ausgabe.pdf>] [--target <bytes>]
///
/// Fährt genau den Produktionspfad (`Compressor.compress`), schreibt
/// Wandzeit, Prozessorzeit, Stufenzeiten und die Ausgabegröße als JSON und
/// beendet den Prozess, bevor ein Fenster entsteht. Kein Netz, kein Zustand.
enum BenchmarkMode {
    static func runIfRequested(arguments: [String] = CommandLine.arguments) {
        guard let index = arguments.firstIndex(of: "--bench") else { return }
        guard index + 1 < arguments.count else { exit(2) }
        MainActor.assumeIsolated { _ = NSApplication.shared.setActivationPolicy(.prohibited) }
        func value(_ flag: String) -> String? {
            guard let i = arguments.firstIndex(of: flag), i + 1 < arguments.count else { return nil }
            return arguments[i + 1]
        }
        let input = URL(fileURLWithPath: arguments[index + 1])
        let mode: CompressionMode = switch value("--mode") {
        case "klein": .small
        case "qualitaet": .quality
        default: .smart
        }
        var report: [String: Any] = ["input": input.lastPathComponent,
                                     "mode": value("--mode") ?? "smart",
                                     "input_bytes": Compressor.fileSize(of: input)]
        // Zielgrößen-Lauf (2026-12-05): `--target <bytes>` fährt den
        // Mehrfachversuch-Pfad (§12.6) wie die App mit Zielgröße. Die
        // Phasentexte des Fortschritts markieren die Versuche; ihre Zeit-
        // stempel landen als `phases` im Bericht (Versuchszeiten).
        let target = value("--target").flatMap { Int64($0) }
        if let target { report["target_bytes"] = target }
        let timer = StageTimer()
        let cpuBefore = processorSeconds()
        let start = ContinuousClock.now
        let phaseLock = NSLock()
        var phases: [[String: Any]] = []
        var lastPhase = ""
        let progress: (Double, String) -> Void = { _, text in
            phaseLock.lock(); defer { phaseLock.unlock() }
            guard text != lastPhase else { return }
            lastPhase = text
            phases.append(["t_ms": stageMs(since: start), "phase": text])
        }
        do {
            let result = try Compressor().compress(
                inputURL: input, mode: mode,
                goal: target.map { CompressionGoal.targetBytes($0) },
                progress: target == nil ? nil : progress, stageTimer: timer)
            report["wall_ms"] = stageMs(since: start)
            report["cpu_ms"] = (processorSeconds() - cpuBefore) * 1000
            report["output_bytes"] = result.outputBytes
            report["returned_original"] = result.returnedOriginal
            if target != nil {
                report["target_met"] = result.targetMet ?? NSNull()
                report["qa_replans"] = result.qaReplanCount
                report["selected_candidates"] = result.selectedCandidateCount
                report["warnings"] = result.warningSummary
                phaseLock.lock(); report["phases"] = phases; phaseLock.unlock()
                var usage = rusage(); getrusage(RUSAGE_SELF, &usage)
                report["max_rss_bytes"] = usage.ru_maxrss
            }
            for field in StageTimings.Field.allCases {
                report[StageTimings.jsonKey(field)] = timer.timings.value(field)
            }
            if let out = value("--out") {
                let target = URL(fileURLWithPath: out)
                try? FileManager.default.removeItem(at: target)
                try FileManager.default.copyItem(at: result.outputURL, to: target)
            }
            try? FileManager.default.removeItem(at: result.outputURL)
        } catch {
            report["error"] = String(describing: error)
        }
        if let path = value("--report"),
           let data = try? JSONSerialization.data(withJSONObject: report,
                                                  options: [.prettyPrinted, .sortedKeys]) {
            try? data.write(to: URL(fileURLWithPath: path))
        }
        exit(report["error"] == nil ? 0 : 1)
    }

    /// Nutzer- plus Systemzeit des Prozesses.
    private static func processorSeconds() -> Double {
        var usage = rusage()
        getrusage(RUSAGE_SELF, &usage)
        func seconds(_ t: timeval) -> Double { Double(t.tv_sec) + Double(t.tv_usec) / 1e6 }
        return seconds(usage.ru_utime) + seconds(usage.ru_stime)
    }
}
