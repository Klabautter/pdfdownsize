import Foundation
import Dispatch

// MARK: - Unified hardware budget (Stage 3, 2026-12-06)
//
// One process-wide profile replaces the independent per-subsystem RAM/core
// heuristics (pixel scheduler 1/16 RAM, decode cache 1/4 of that, flattener
// 2/3/4 workers, validator fixed 3, planner C3 sampling ×8). Those limits were
// never summed: on a 24 GiB Mac `audubon` peaked at 2,174 MiB because eight
// concurrent C3 samples plus retained anchors ran beside a 384 MiB cache.
//
// Anchors (physical RAM → budgets), linearly interpolated between tiers:
//
//   RAM     process target   active pixels   decode cache   image workers
//   8 GiB        896 MiB         384 MiB         64 MiB       2
//   16 GiB     1,600 MiB         768 MiB        128 MiB       4
//   24 GiB     2,400 MiB       1,280 MiB        192 MiB       min(cores-2, 8)
//   32 GiB     3,200 MiB       1,664 MiB        256 MiB       cores-2
//   64 GiB     6,400 MiB       3,584 MiB        512 MiB       cores-2
//   >64 GiB  proportional above the 64 GiB anchor (pixel ≤ 8 GiB, cache ≤ 1 GiB)
//
// Workers are always `min(cores - 2, RAM cap)` (≥ 1): one or two cores stay
// free for the UI and the reference-render helper. Determinism: the profile
// only changes HOW MANY jobs run concurrently, never what a job computes.
//
// Overrides for tests and A/B runs (environment, read once per process):
//   PDFTOOLS_HW_PROFILE_GIB    simulated physical RAM in GiB (e.g. 8)
//   PDFTOOLS_HW_PROFILE_CORES  simulated active processor count
// The existing PDFTOOLS_PIXEL_BUDGET / PDFTOOLS_DECODE_CACHE_BUDGET byte
// overrides still win over the profile for their single budget.
struct HardwareBudgetProfile: Equatable, Sendable {

    static let mebibyte: Int64 = 1024 * 1024
    static let gibibyte: UInt64 = 1024 * 1024 * 1024

    let physicalMemoryBytes: UInt64
    let activeProcessors: Int

    /// Whole-process RSS target (documentation + telemetry; not enforced by
    /// the kernel). Pixels + cache + base/QPDF + writer + QA + headroom.
    let processTargetBytes: Int64
    /// Σ estimated working bytes of concurrently active pixel jobs
    /// (`PixelWorkScheduler` budget).
    let activePixelBudgetBytes: Int64
    /// `PixelDecodeCache` byte budget (shared, LRU).
    let decodeCacheBytes: Int64
    /// Concurrent image candidate jobs (`PixelWorkScheduler.maximumActiveJobs`).
    let maxImageWorkers: Int

    // MARK: Derived worker limits

    /// Layered-FG flattener Phase 2 (sampling + layer-space QA + M1). Each
    /// worker holds one CGPDFDocument page batch plus ≤ 1024 px QA rasters
    /// (~50 MB): 8 GiB → 2, 16 GiB → 4, 24 GiB → 6, ≥ 32 GiB → 6.
    var flattenerWorkers: Int {
        max(1, min(maxImageWorkers, 6, Int(activePixelBudgetBytes / (192 * Self.mebibyte))))
    }

    /// PDFKit fallback QA in the flattener (two PDFDocument per worker).
    var flattenerFallbackWorkers: Int { max(1, min(3, maxImageWorkers / 2)) }

    /// Render-sample workers in the validator helper (~100 MB per 12 MP page).
    var validatorRenderWorkers: Int { max(1, min(3, maxImageWorkers / 2 + 1)) }

    /// Concurrent C3 group samples in the planner run the full candidate
    /// ladder each; their true live graph (source, target, prepared RGB,
    /// candidate decode, quality arrays, codec state) is about this factor ×
    /// the scheduler estimate, which the scheduler formula does not reserve.
    /// See `CompressionPlanner.c3SamplingConcurrency`.
    static let c3LiveGraphFactor: Int64 = 2

    // MARK: Construction

    private struct Anchor {
        let ramGiB: Double
        let processMiB: Double
        let pixelMiB: Double
        let cacheMiB: Double
        /// RAM-derived worker cap; nil = cores - 2 (memory admission decides).
        let workerCap: Double?
    }

    private static let anchors: [Anchor] = [
        Anchor(ramGiB: 8, processMiB: 896, pixelMiB: 384, cacheMiB: 64, workerCap: 2),
        Anchor(ramGiB: 16, processMiB: 1_600, pixelMiB: 768, cacheMiB: 128, workerCap: 4),
        Anchor(ramGiB: 24, processMiB: 2_400, pixelMiB: 1_280, cacheMiB: 192, workerCap: 8),
        Anchor(ramGiB: 32, processMiB: 3_200, pixelMiB: 1_664, cacheMiB: 256, workerCap: nil),
        Anchor(ramGiB: 64, processMiB: 6_400, pixelMiB: 3_584, cacheMiB: 512, workerCap: nil),
    ]

    static let maximumPixelBudgetBytes: Int64 = 8 * 1024 * mebibyte
    static let maximumDecodeCacheBytes: Int64 = 1024 * mebibyte
    static let minimumPixelBudgetBytes: Int64 = 128 * mebibyte
    static let minimumDecodeCacheBytes: Int64 = 32 * mebibyte

    /// Deterministic profile for a given machine shape.
    static func make(physicalMemoryBytes: UInt64, activeProcessors: Int) -> HardwareBudgetProfile {
        let ramGiB = max(1.0, Double(physicalMemoryBytes) / Double(gibibyte))
        let cores = max(1, activeProcessors)
        let coreCap = max(1, cores - 2)

        let process: Double, pixel: Double, cache: Double
        let ramCap: Int?
        let first = anchors[0], last = anchors[anchors.count - 1]
        if ramGiB <= first.ramGiB {
            // Below 8 GiB: scale the 8 GiB anchor down proportionally.
            let f = ramGiB / first.ramGiB
            process = first.processMiB * f
            pixel = first.pixelMiB * f
            cache = first.cacheMiB * f
            ramCap = ramGiB < 6 ? 1 : 2
        } else if ramGiB >= last.ramGiB {
            let f = ramGiB / last.ramGiB
            process = last.processMiB * f
            pixel = last.pixelMiB * f
            cache = last.cacheMiB * f
            ramCap = nil
        } else {
            var lo = first, hi = last
            for i in 0..<(anchors.count - 1)
            where ramGiB >= anchors[i].ramGiB && ramGiB <= anchors[i + 1].ramGiB {
                lo = anchors[i]; hi = anchors[i + 1]
                break
            }
            let t = (ramGiB - lo.ramGiB) / (hi.ramGiB - lo.ramGiB)
            func lerp(_ a: Double, _ b: Double) -> Double { a + (b - a) * t }
            process = lerp(lo.processMiB, hi.processMiB)
            pixel = lerp(lo.pixelMiB, hi.pixelMiB)
            cache = lerp(lo.cacheMiB, hi.cacheMiB)
            if let a = lo.workerCap, let b = hi.workerCap {
                ramCap = Int(lerp(a, b).rounded(.down))
            } else if let a = lo.workerCap {
                // Between the last capped tier and "cores - 2": the cap grows
                // with RAM but never drops below the lower anchor.
                ramCap = max(Int(a), Int((a + (Double(coreCap) - a) * t).rounded(.down)))
            } else {
                ramCap = nil
            }
        }

        let pixelBytes = min(maximumPixelBudgetBytes,
                             max(minimumPixelBudgetBytes, Int64(pixel) * mebibyte))
        let cacheBytes = min(maximumDecodeCacheBytes,
                             max(minimumDecodeCacheBytes, Int64(cache) * mebibyte))
        let workers = max(1, min(coreCap, ramCap ?? coreCap))
        return HardwareBudgetProfile(
            physicalMemoryBytes: physicalMemoryBytes,
            activeProcessors: cores,
            processTargetBytes: Int64(process) * mebibyte,
            activePixelBudgetBytes: pixelBytes,
            decodeCacheBytes: cacheBytes,
            maxImageWorkers: workers)
    }

    /// Resolves the machine shape, honouring the env override seam.
    static func resolved(env: [String: String] = ProcessInfo.processInfo.environment,
                         physicalMemory: UInt64 = ProcessInfo.processInfo.physicalMemory,
                         activeProcessors: Int = ProcessInfo.processInfo.activeProcessorCount)
        -> HardwareBudgetProfile {
        var ram = physicalMemory
        var cores = activeProcessors
        if let raw = env["PDFTOOLS_HW_PROFILE_GIB"]?.trimmingCharacters(in: .whitespaces),
           let gib = Double(raw), gib > 0, gib <= 4096 {
            ram = UInt64(gib * Double(gibibyte))
        }
        if let raw = env["PDFTOOLS_HW_PROFILE_CORES"]?.trimmingCharacters(in: .whitespaces),
           let n = Int(raw), n > 0, n <= 1024 {
            cores = n
        }
        return make(physicalMemoryBytes: ram, activeProcessors: cores)
    }

    /// Process-wide profile (resolved once; machine shape does not change).
    static let current: HardwareBudgetProfile = resolved()
}

// MARK: - Memory pressure relay

/// Fans macOS memory-pressure notifications out to registered caches.
/// `.warning` trims caches to half their budget, `.critical` empties them.
/// Caches register weakly; a released cache simply drops out.
protocol MemoryPressureTrimmable: AnyObject {
    func trimForMemoryPressure(_ level: MemoryPressureRelay.Level)
}

final class MemoryPressureRelay: @unchecked Sendable {

    enum Level: Sendable, Equatable {
        case warning
        case critical
    }

    static let shared = MemoryPressureRelay()

    private struct WeakBox {
        weak var target: (any MemoryPressureTrimmable)?
    }

    private let lock = NSLock()
    private var targets: [ObjectIdentifier: WeakBox] = [:]
    private var source: DispatchSourceMemoryPressure?
    private(set) var deliveredEvents = 0

    init() {}

    func register(_ target: any MemoryPressureTrimmable) {
        lock.lock(); defer { lock.unlock() }
        targets[ObjectIdentifier(target)] = WeakBox(target: target)
        targets = targets.filter { $0.value.target != nil }
        startLocked()
    }

    func unregister(_ target: any MemoryPressureTrimmable) {
        lock.lock(); defer { lock.unlock() }
        targets[ObjectIdentifier(target)] = nil
    }

    var registeredCount: Int {
        lock.lock(); defer { lock.unlock() }
        return targets.values.filter { $0.target != nil }.count
    }

    /// Delivers an event to every live target (also the test seam).
    func deliver(_ level: Level) {
        lock.lock()
        let live = targets.values.compactMap(\.target)
        deliveredEvents += 1
        lock.unlock()
        for target in live { target.trimForMemoryPressure(level) }
    }

    private func startLocked() {
        guard source == nil else { return }
        let src = DispatchSource.makeMemoryPressureSource(
            eventMask: [.warning, .critical],
            queue: DispatchQueue(label: "pdftools.memory-pressure", qos: .utility))
        src.setEventHandler { [weak self, weak src] in
            guard let self, let src else { return }
            let event = src.data
            if event.contains(.critical) {
                self.deliver(.critical)
            } else if event.contains(.warning) {
                self.deliver(.warning)
            }
        }
        src.resume()
        source = src
    }
}
