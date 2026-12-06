import CoreGraphics
import Foundation

/// Lossless-image JPEG trial for Smart/Small. It keeps native resolution and
/// the PDF image dictionary's ICC space, neutralizes only fully transparent alpha,
/// and measures both decoded pixels and rendered ICC appearances before a
/// candidate can enter the normal optimizer.
enum LosslessImageJPEG {
    static let qualities = [0.95, 0.98, 1.0]
    static let minimumSaving = 0.15

    static func eligible(_ resource: PDFImageResource,
                         options: ImageCompressionOptions,
                         graphics: Bool) -> Bool {
        guard case .adaptive(_, let minimumSSIM) = options.qualityPolicy,
              QualityGatePreset(ssimThreshold: minimumSSIM) != .quality,
              minimumSSIM <= 0.92,
              !options.forceGrayscale, options.jpegBackend == .mozjpeg,
              options.targetDPI <= ImageCompressionOptions.smart.targetDPI,
              options.maxPixelEdge <= ImageCompressionOptions.smart.maxPixelEdge,
              resource.terminalFilter != .dct,
              resource.bitsPerComponent == 8,
              resource.unknownFilters.isEmpty, !resource.isImageMask,
              resource.filters.allSatisfy({ $0 == .flate || $0 == .lzw || $0 == .runLength }),
              !resource.hasDecodeArray,
              resource.pixelColorSpace.allowsLossyReplacement,
              // Native q95-100 JPEG rarely beats an already compact Flate
              // diagram. Reject cheaply BEFORE native decode or tile probes.
              Double(resource.encodedByteCount) >= Double(resource.pixelCount)
                * Double(resource.pixelColorSpace.componentCount ?? 4) * 0.45,
              graphics || resource.hasSoftMask || isICC3(resource),
              resource.width >= 768 || resource.height >= 768,
              resource.width <= 8192, resource.height <= 8192,
              resource.pixelCount <= CompressionPlanner.maximumDecodablePixels,
              !resource.hasExplicitMask, !resource.hasColorKeyMask else { return false }
        // One- and three-channel raw values only. CMYK and calibration spaces
        // keep their existing lossless path; graphics additionally allow ICC3.
        switch resource.pixelColorSpace {
        case .deviceGray, .deviceRGB: return true
        case .iccBased(let n): return n == 3
        default: return false
        }
    }

    private static func isICC3(_ resource: PDFImageResource) -> Bool {
        if case .iccBased(let n) = resource.pixelColorSpace { return n == 3 }
        return false
    }

    static func candidates(image: CGImage, target: PixelSize,
                           resource: PDFImageResource,
                           alpha: (data: Data, width: Int, height: Int)?,
                           byteLimit: Int? = nil,
                           isCancelled: @escaping @Sendable () -> Bool)
        -> [JPEGSearchRung] {
        guard target.width == resource.width, target.height == resource.height else { return [] }
        let started = Date.timeIntervalSinceReferenceDate
        let gray = resource.pixelColorSpace.componentCount == 1
        guard let sized = ImageResampler.resize(image, to: target, grayscale: gray) else {
            return []
        }
        let targetMask: Data? = alpha.flatMap {
            resizeMask($0.data, width: $0.width, height: $0.height, to: target,
                       gray: gray)
        }
        guard alpha == nil || targetMask != nil else { return [] }
        var composited = sized
        if let targetMask {
            guard let flattened = flattenFullyTransparent(sized, alpha: targetMask,
                                                        components: gray ? 1 : 3)
            else { return [] }
            composited = flattened
        }
        if let profile = ImageResampler.sourceProfile(of: image) {
            ImageResampler.tagSourceProfile(composited, profile)
        }
        let limit = min(byteLimit ?? resource.encodedByteCount,
                        Int(Double(resource.encodedByteCount) * (1 - minimumSaving)))
        guard trialLikelyToWin(composited, byteLimit: limit,
                              isCancelled: isCancelled) else { return [] }
        guard let sample = QualityGates.sample(composited, maxEdge: 1024),
              let prepared = JPEGEncoder.preparePixels(composited) else { return [] }
        let evaluator = QualityGates.Evaluator(reference: sample)
        let display = displayCheck(original: composited, resource: resource)
        guard !display.required || display.reference != nil else { return [] }
        for quality in qualities {
            if isCancelled() { break }
            guard let data = JPEGEncoder.encode444(prepared, quality: quality),
                  data.count < limit,
                  let decoded = ImageResampler.decodeJPEG(data, keepSourceValues: true),
                  decoded.width == sized.width, decoded.height == sized.height
            else { continue }
            let compared = targetMask.flatMap { mask in
                flattenFullyTransparent(decoded, alpha: mask,
                                        components: gray ? 1 : 3)
            } ?? decoded
            guard nativePixelGate(prepared, candidate: compared) else { continue }
            let scored = evaluator.measureWithEdgeIntroduction(candidate: compared)
            guard let measurement = scored.measurement,
                  case .pass = QualityGates.qualityVerdict(
                    policy: .losslessImageJPEG, measurement: measurement),
                  let edgeIntro = scored.edgeIntroduction else { continue }
            let perceptual = PerceptualScore.score(measurement: measurement,
                                                   edgeIntroduction: edgeIntro)
            guard perceptual <= PerceptualScore.catastrophicLimit,
                  display.passes(decoded) else { continue }
            return [JPEGSearchRung(quality: quality, data: data,
                measurement: measurement, perceptualScore: perceptual,
                passed: true, runtimeMs: (Date.timeIntervalSinceReferenceDate - started) * 1000)]
        }
        return []
    }

    /// Bounded native-resolution probes, never a quality admission gate. Three
    /// 128px tiles cost at most 49k pixels instead of three full JPEG encodes.
    /// A sampled rejection can forgo savings; it cannot admit damaged pixels:
    /// every surviving full-image candidate still passes ALL original gates.
    /// Keep a 10% margin against the smallest existing lossless contender, not
    /// just the often much larger source stream. No document-name heuristics.
    static func trialLikelyToWin(_ image: CGImage, byteLimit: Int,
                                 isCancelled: () -> Bool = { false }) -> Bool {
        guard byteLimit > 0 else { return false }
        let edge = min(128, min(image.width, image.height))
        guard edge >= 16 else { return false }
        let coordinates = [(0, 0), ((image.width - edge) / 2, (image.height - edge) / 2),
                           (image.width - edge, image.height - edge)]
        let tiles = coordinates.compactMap { x, y -> JPEGEncoder.PreparedPixels? in
            guard let crop = image.cropping(to: CGRect(x: x, y: y,
                width: edge, height: edge)) else { return nil }
            return JPEGEncoder.preparePixels(crop)
        }
        guard tiles.count == coordinates.count else { return false }
        for quality in qualities {
            var bytes = 0
            var passes = true
            for tile in tiles {
                if isCancelled() { return false }
                guard let data = JPEGEncoder.encode444(tile, quality: quality),
                      let decoded = ImageResampler.decodeJPEG(data, keepSourceValues: true),
                      nativePixelGate(tile, candidate: decoded) else {
                    passes = false; break
                }
                bytes += data.count
            }
            if passes {
                let estimate = Double(bytes) / Double(tiles.count * edge * edge)
                    * Double(image.width) * Double(image.height)
                if estimate < Double(byteLimit) * 0.90 { return true }
            }
        }
        return false
    }

    /// Luma SSIM alone can miss colored one-pixel lines. Bound EVERY native
    /// channel error as well, including low-chroma/flat regions; no sampling.
    static func nativePixelGate(_ reference: JPEGEncoder.PreparedPixels,
                                        candidate: CGImage) -> Bool {
        guard let decoded = ImageResampler.rawBitmap(candidate,
            components: reference.components), decoded.count == reference.pixels.count,
            !decoded.isEmpty else { return false }
        return reference.pixels.withUnsafeBytes { a in
            decoded.withUnsafeBytes { b in
                guard let src = a.baseAddress?.assumingMemoryBound(to: UInt8.self),
                      let dst = b.baseAddress?.assumingMemoryBound(to: UInt8.self)
                else { return false }
                var sum: UInt64 = 0
                for i in 0..<a.count {
                    let error = abs(Int(src[i]) - Int(dst[i]))
                    if error > 4 { return false }
                    sum += UInt64(error)
                }
                return Double(sum) / Double(a.count) <= 0.6
            }
        }
    }

    private static func resizeMask(_ alpha: Data, width: Int, height: Int,
                                   to target: PixelSize, gray: Bool) -> Data? {
        if width == target.width && height == target.height { return alpha }
        guard width > 0, height > 0, alpha.count == width * height,
              let provider = CGDataProvider(data: alpha as CFData),
              let image = CGImage(width: width, height: height,
                  bitsPerComponent: 8, bitsPerPixel: 8, bytesPerRow: width,
                  space: CGColorSpaceCreateDeviceGray(),
                  bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.none.rawValue),
                  provider: provider, decode: nil, shouldInterpolate: true,
                  intent: .defaultIntent),
              let resized = ImageResampler.resize(image, to: target, grayscale: true),
              let pixels = ImageResampler.rawBitmap(resized, grayscale: true),
              pixels.count == target.width * target.height else { return nil }
        return pixels
    }

    static func flattenFullyTransparentForTesting(_ image: CGImage, alpha: Data) -> CGImage? {
        flattenFullyTransparent(image, alpha: alpha,
            components: image.colorSpace?.model == .monochrome ? 1 : 3)
    }

    static func pixelForTesting(_ image: CGImage, x: Int, y: Int) -> (UInt8, UInt8, UInt8)? {
        guard let sample = QualityGates.sample(image, maxEdge: max(image.width, image.height), census: .neutral),
              x >= 0, y >= 0, x < sample.width, y < sample.height else { return nil }
        let i = (y * sample.width + x) * 4
        return (sample.rgba[i], sample.rgba[i + 1], sample.rgba[i + 2])
    }

    private static func flattenFullyTransparent(_ image: CGImage, alpha: Data,
                                                components: Int) -> CGImage? {
        let rowBytes = image.width * (components == 1 ? 1 : 4)
        guard alpha.count == image.width * image.height,
              components == 1 || components == 3,
              let ctx = CGContext(data: nil, width: image.width, height: image.height,
                  bitsPerComponent: 8, bytesPerRow: rowBytes,
                  space: components == 1 ? CGColorSpaceCreateDeviceGray()
                                         : CGColorSpaceCreateDeviceRGB(),
                  bitmapInfo: (components == 1 ? CGImageAlphaInfo.none : CGImageAlphaInfo.noneSkipLast).rawValue) else { return nil }
        // Draw first, then replace only pixels whose alpha byte is exactly zero.
        ctx.interpolationQuality = .none
        ctx.setFillColor(gray: 1, alpha: 1)
        ctx.fill(CGRect(x: 0, y: 0, width: image.width, height: image.height))
        ctx.draw(image, in: CGRect(x: 0, y: 0, width: image.width, height: image.height))
        guard let data = ctx.data else { return nil }
        let channels = components == 1 ? 1 : 4
        let px = data.bindMemory(to: UInt8.self, capacity: image.width * image.height * channels)
        alpha.withUnsafeBytes { raw in
            guard let mask = raw.baseAddress?.assumingMemoryBound(to: UInt8.self) else { return }
            for y in 0..<image.height {
                for x in 0..<image.width {
                    let i = y * image.width + x
                    guard mask[i] == 0 else { continue }
                    let o = i * channels
                    // A fully transparent texel is unobservable. Neutralize its
                    // decoded colour so JPEG does not ring into visible neighbours.
                    px[o] = 127
                    if components == 3 { px[o &+ 1] = 127; px[o &+ 2] = 127; px[o &+ 3] = 255 }
                }
            }
        }
        return ctx.makeImage()
    }

    /// Compare PDF ICC rendering, not only raw JPEG bytes. This catches an ICC
    /// profile whose transfer curve amplifies small code-value changes.
    private struct DisplayCheck {
        let required: Bool
        let reference: [UInt8]?
        let profile: CGColorSpace?

        func passes(_ candidate: CGImage) -> Bool {
            guard required else { return true }
            guard let reference, let profile,
                  let rendered = LosslessImageJPEG.render(candidate, profile: profile),
                  rendered.count == reference.count else { return false }
            var sum = 0.0; var peak = 0
            for (a, b) in zip(reference, rendered) {
                let d = abs(Int(a) - Int(b)); sum += Double(d); peak = max(peak, d)
            }
            return sum / Double(reference.count) <= 1.5 && peak <= 12
        }
    }

    private static func displayCheck(original: CGImage, resource: PDFImageResource) -> DisplayCheck {
        guard case .iccBased(let n) = resource.pixelColorSpace, n == 3 else {
            return DisplayCheck(required: false, reference: nil, profile: nil)
        }
        // The profile bytes are attached by LibQPDFPixelSource. Missing profile
        // means fail closed: raw-value gates cannot prove display equivalence.
        guard let profile = ImageResampler.sourceProfile(of: original),
              let ref = render(original, profile: profile) else {
            return DisplayCheck(required: true, reference: nil, profile: nil)
        }
        return DisplayCheck(required: true, reference: ref, profile: profile)
    }

    private static func render(_ image: CGImage, profile: CGColorSpace) -> [UInt8]? {
        guard let interpreted = image.copy(colorSpace: profile) else { return nil }
        guard let ctx = CGContext(data: nil, width: image.width, height: image.height,
            bitsPerComponent: 8, bytesPerRow: image.width * 4,
            space: CGColorSpace(name: CGColorSpace.sRGB) ?? CGColorSpaceCreateDeviceRGB(),
            bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue) else { return nil }
        ctx.interpolationQuality = .none
        ctx.draw(interpreted, in: CGRect(x: 0, y: 0, width: image.width, height: image.height))
        guard let data = ctx.data else { return nil }
        return Array(UnsafeBufferPointer(start: data.bindMemory(to: UInt8.self,
            capacity: image.width * image.height * 4), count: image.width * image.height * 4))
    }
}
