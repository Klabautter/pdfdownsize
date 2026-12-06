import Testing
import Foundation
import CoreGraphics
@testable import PDFTools

/// Stage 3: one process-wide hardware budget (8 GiB → 64+ GiB Macs).
@Suite struct HardwareBudgetProfileTests {
    private let gib: UInt64 = 1024 * 1024 * 1024
    private let mib: Int64 = 1024 * 1024

    private func profile(_ ram: UInt64, cores: Int = 10) -> HardwareBudgetProfile {
        .make(physicalMemoryBytes: ram * gib, activeProcessors: cores)
    }

    @Test func tierAnchorsMatchTheProposedTable() {
        let p8 = profile(8), p16 = profile(16), p24 = profile(24), p32 = profile(32), p64 = profile(64)
        #expect(p8.processTargetBytes == 896 * mib)
        #expect(p8.activePixelBudgetBytes == 384 * mib)
        #expect(p8.decodeCacheBytes == 64 * mib)
        #expect(p8.maxImageWorkers == 2)
        #expect(p16.processTargetBytes == 1_600 * mib)
        #expect(p16.activePixelBudgetBytes == 768 * mib)
        #expect(p16.decodeCacheBytes == 128 * mib)
        #expect(p16.maxImageWorkers == 4)
        #expect(p24.processTargetBytes == 2_400 * mib)
        #expect(p24.activePixelBudgetBytes == 1_280 * mib)
        #expect(p24.decodeCacheBytes == 192 * mib)
        #expect(p24.maxImageWorkers == 8, "min(10 - 2, 8)")
        #expect(p32.processTargetBytes == 3_200 * mib)
        #expect(p32.activePixelBudgetBytes == 1_664 * mib)
        #expect(p32.decodeCacheBytes == 256 * mib)
        #expect(p32.maxImageWorkers == 8, "cores - 2")
        #expect(p64.processTargetBytes == 6_400 * mib)
        #expect(p64.activePixelBudgetBytes == 3_584 * mib)
        #expect(p64.decodeCacheBytes == 512 * mib)
    }

    @Test func workersFollowCoresMinusTwoOnBigMacs() {
        #expect(profile(64, cores: 24).maxImageWorkers == 22)
        #expect(profile(32, cores: 16).maxImageWorkers == 14)
        #expect(profile(24, cores: 16).maxImageWorkers == 8, "24 GiB keeps the 8-worker cap")
        #expect(profile(24, cores: 4).maxImageWorkers == 2)
        #expect(profile(8, cores: 2).maxImageWorkers == 1)
        #expect(profile(16, cores: 8).maxImageWorkers == 4)
        #expect(profile(4, cores: 8).maxImageWorkers == 1)
    }

    @Test func budgetsScaleMonotonicallyBetweenAndBeyondTiers() {
        var last = profile(4)
        for ram: UInt64 in [6, 8, 12, 16, 20, 24, 28, 32, 48, 64, 96, 128, 192] {
            let p = profile(ram)
            #expect(p.activePixelBudgetBytes >= last.activePixelBudgetBytes, "\(ram) GiB")
            #expect(p.decodeCacheBytes >= last.decodeCacheBytes, "\(ram) GiB")
            #expect(p.processTargetBytes >= last.processTargetBytes, "\(ram) GiB")
            #expect(p.maxImageWorkers >= last.maxImageWorkers, "\(ram) GiB")
            last = p
        }
        #expect(profile(12).activePixelBudgetBytes == 576 * mib, "interpolated 8↔16")
        #expect(profile(12).maxImageWorkers == 3)
        #expect(profile(128).activePixelBudgetBytes == 7_168 * mib)
        #expect(profile(512).activePixelBudgetBytes == HardwareBudgetProfile.maximumPixelBudgetBytes)
        #expect(profile(512).decodeCacheBytes == HardwareBudgetProfile.maximumDecodeCacheBytes)
    }

    @Test func derivedSubsystemWorkersStaySafeOn8GiB() {
        let p8 = profile(8), p16 = profile(16), p24 = profile(24)
        #expect(p8.flattenerWorkers == 2 && p8.flattenerFallbackWorkers == 1)
        #expect(p16.flattenerWorkers == 4 && p16.flattenerFallbackWorkers == 2)
        #expect(p24.flattenerWorkers == 6 && p24.flattenerFallbackWorkers == 3)
        #expect(p8.validatorRenderWorkers == 2)
        #expect(p16.validatorRenderWorkers == 3 && p24.validatorRenderWorkers == 3)
        // 8 GiB: budgets sum well under the 896 MiB process target.
        #expect(p8.activePixelBudgetBytes + p8.decodeCacheBytes < p8.processTargetBytes)
    }

    @Test func environmentOverrideSimulatesSmallerMacs() {
        let sim = HardwareBudgetProfile.resolved(
            env: ["PDFTOOLS_HW_PROFILE_GIB": "8", "PDFTOOLS_HW_PROFILE_CORES": "8"],
            physicalMemory: 24 * gib, activeProcessors: 10)
        #expect(sim == profile(8, cores: 8))
        let ignored = HardwareBudgetProfile.resolved(
            env: ["PDFTOOLS_HW_PROFILE_GIB": "-3", "PDFTOOLS_HW_PROFILE_CORES": "x"],
            physicalMemory: 24 * gib, activeProcessors: 10)
        #expect(ignored == profile(24, cores: 10))
        // The scheduler and cache defaults follow the simulated profile.
        #expect(PixelWorkScheduler.resolvedBudget(env: ["PDFTOOLS_HW_PROFILE_GIB": "8"],
                                                  physicalMemory: 24 * gib) == 384 * mib)
        #expect(PixelWorkScheduler.resolvedBudget(env: ["PDFTOOLS_HW_PROFILE_GIB": "8",
                                                        "PDFTOOLS_PIXEL_BUDGET": "1048576"],
                                                  physicalMemory: 24 * gib) == mib,
                "explicit byte override still wins")
    }

    @Test func c3SamplingIsAdmittedByMemoryNotJustCores() {
        // audubon page: 2179×3694 RGBA source, target same size ≈ 130 MiB estimate.
        let estimate = PixelWorkScheduler.estimatedWorkingBytes(
            source: PixelSize(width: 2179, height: 3694),
            target: PixelSize(width: 2179, height: 3694))
        let p24 = profile(24), p8 = profile(8), p64 = profile(64, cores: 24)
        let n24 = CompressionPlanner.c3SamplingConcurrency(
            estimatedJobBytes: estimate, budgetBytes: p24.activePixelBudgetBytes, profile: p24)
        let n8 = CompressionPlanner.c3SamplingConcurrency(
            estimatedJobBytes: estimate, budgetBytes: p8.activePixelBudgetBytes, profile: p8)
        let n64 = CompressionPlanner.c3SamplingConcurrency(
            estimatedJobBytes: estimate, budgetBytes: p64.activePixelBudgetBytes, profile: p64)
        #expect(n8 == 1)
        #expect(n24 >= 2 && n24 < 8, "was 8 concurrent samples before Stage 3 (got \(n24))")
        #expect(n64 == CompressionPlanner.sampleSize, "big Macs keep full sampling parallelism")
        // Tiny images: limited by workers and sample size only.
        #expect(CompressionPlanner.c3SamplingConcurrency(
            estimatedJobBytes: 1 << 20, budgetBytes: p8.activePixelBudgetBytes, profile: p8) == 2)
    }

    @Test func largeRastersReserveTheirLiveGraph() {
        let small: Int64 = 8 * mib
        #expect(CompressionPlanner.admissionBytes(forEstimate: small) == small,
                "small images keep the plain estimate (full parallelism)")
        let big: Int64 = 130 * mib
        #expect(CompressionPlanner.admissionBytes(forEstimate: big)
                == big * HardwareBudgetProfile.c3LiveGraphFactor)
        // 24 GiB: three audubon-sized jobs fit, not eight.
        let p24 = profile(24)
        let perJob = CompressionPlanner.admissionBytes(forEstimate: big) + 92 * mib
        #expect(p24.activePixelBudgetBytes / perJob == 3)
    }

    // MARK: Memory pressure

    private func image(_ w: Int, _ h: Int) -> CGImage? {
        CGContext(data: nil, width: w, height: h, bitsPerComponent: 8, bytesPerRow: w * 4,
                  space: CGColorSpaceCreateDeviceRGB(),
                  bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)?.makeImage()
    }

    @Test func memoryPressureTrimsDecodeCache() throws {
        let one = try #require(image(64, 64))
        let bytes = PixelDecodeCache.rasterBytes(of: one)
        var config = PixelDecodeCache.Config()
        config.budgetBytes = bytes * 8
        let cache = PixelDecodeCache(config: config, observesMemoryPressure: false)
        for n in 0..<8 {
            _ = cache.image(for: PDFObjectID(objectNumber: n + 1, generation: 0), level: 0) { one }
        }
        #expect(cache.currentCachedBytes == bytes * 8)
        cache.trimForMemoryPressure(.warning)
        #expect(cache.currentCachedBytes <= bytes * 4, "warning trims to half the budget")
        #expect(cache.currentCachedBytes > 0)
        // Most recently used entries survive a warning.
        var redecoded = false
        _ = cache.image(for: PDFObjectID(objectNumber: 8, generation: 0), level: 0) {
            redecoded = true; return one
        }
        #expect(!redecoded)
        cache.trimForMemoryPressure(.critical)
        #expect(cache.currentCachedBytes == 0)
        #expect(cache.pressureTrims == 2)
    }

    @Test func pressureRelayFansOutToLiveCachesOnly() throws {
        let relay = MemoryPressureRelay()
        let one = try #require(image(32, 32))
        var config = PixelDecodeCache.Config()
        config.budgetBytes = 1 << 30
        let cache = PixelDecodeCache(config: config, observesMemoryPressure: false)
        relay.register(cache)
        do {
            let transient = PixelDecodeCache(config: config, observesMemoryPressure: false)
            relay.register(transient)
            #expect(relay.registeredCount == 2)
        }
        #expect(relay.registeredCount == 1, "released caches drop out (weak)")
        _ = cache.image(for: PDFObjectID(objectNumber: 1, generation: 0), level: 0) { one }
        relay.deliver(.critical)
        #expect(cache.currentCachedBytes == 0)
        relay.unregister(cache)
        #expect(relay.registeredCount == 0)
    }
}
