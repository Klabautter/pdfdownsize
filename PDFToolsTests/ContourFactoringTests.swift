import Testing
import Foundation
@testable import PDFTools

@Suite struct ContourFactoringTests {
    @Test(.hangGuard) func exactTranslationIsProfitableAndIdempotent() throws {
        var b = RawPDFBuilder()
        let pages = b.reserveNumber()
        var content = "/Span <</MCID 7>> BDC\n"
        for i in 0..<90 {
            let x = i * 13 + 10
            content += "\(x).123456789 0 m \(x).123456789 9 \(x+8).123456789 9 \(x+8).123456789 0 c "
                + "\(x+8).123456789 -9 \(x).123456789 -9 \(x).123456789 0 c h "
                + "\(x+2).123456789 0 m \(x+2).123456789 -5 \(x+6).123456789 -5 \(x+6).123456789 0 c "
                + "\(x+6).123456789 5 \(x+2).123456789 5 \(x+2).123456789 0 c h f*\n"
        }
        content += "EMC\n"
        let stream = b.addStream(dictionary: "", data: Data(content.utf8))
        let page = b.addObject("<</Type/Page/Parent \(pages) 0 R/MediaBox[0 -20 1200 100]/Resources<<>>/Contents \(stream) 0 R>>")
        b.fill(pages, "<</Type/Pages/Kids[\(page) 0 R]/Count 1>>")
        let root = b.addObject("<</Type/Catalog/Pages \(pages) 0 R>>")
        let input = FileManager.default.temporaryDirectory.appendingPathComponent("contour-\(UUID().uuidString).pdf")
        defer { try? FileManager.default.removeItem(at: input) }
        try b.build(rootObject: root).write(to: input)
        let doc = try PDFCoreDocument(path: input.path)
        #expect(try doc.factorRepeatedVectorContours() == 90)
        #expect(try doc.factorRepeatedVectorContours() == 0)
        try doc.check()
    }
}
