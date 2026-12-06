// Headless regression driver; link with Vendor/pdfcore/lib/libpdfcore.a.
#include "pdfcore.h"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
int main(int argc, char** argv)
{
    if (argc < 4) return 2;
    pdfcore_status status{};
    auto* doc = pdfcore_open(argv[2], &status);
    if (!doc) return 3;
    std::string op = argv[1];
    int rc = PDFCORE_OK;
    if (op == "dedup" || op == "lossless") {
        pdfcore_dedup_stats_t s{};
        rc = pdfcore_deduplicate_document(doc, &s);
        std::printf("dedup rc=%d streams=%d objects=%d saved=%lld\n", rc,
                    s.merged_streams, s.merged_objects, s.estimated_bytes_saved);
    }
    if (rc == PDFCORE_OK && (op == "font" || op == "lossless")) {
        pdfcore_font_subset_stats_t s{};
        rc = pdfcore_font_subset(doc, 0, &s);
        std::printf("font rc=%d subset=%d kept=%d saved=%lld\n", rc,
                    s.subsetted_fonts, s.kept_fonts, s.estimated_bytes_saved);
    }
    if (rc == PDFCORE_OK && op == "selected") {
        std::vector<int> ids, gens;
        for (int i = 4; i < argc; ++i) { ids.push_back(std::atoi(argv[i])); gens.push_back(0); }
        pdfcore_font_subset_stats_t s{};
        rc = pdfcore_font_subset_selected(doc, ids.data(), gens.data(), (int)ids.size(), &s);
        std::printf("selected rc=%d subset=%d kept=%d saved=%lld\n", rc,
                    s.subsetted_fonts, s.kept_fonts, s.estimated_bytes_saved);
    }
    if (rc == PDFCORE_OK && (op == "mask" || op == "lossless")) {
        int n = 0;
        rc = pdfcore_fit_soft_masks(doc, &n);
        std::printf("mask rc=%d fitted=%d\n", rc, n);
    }
    if (op != "dedup" && op != "font" && op != "mask" && op != "selected" && op != "lossless") rc = -1;
    if (rc == PDFCORE_OK) rc = pdfcore_check(doc);
    if (rc == PDFCORE_OK) rc = pdfcore_save(doc, argv[3]);
    pdfcore_close(doc);
    return rc == PDFCORE_OK ? 0 : 1;
}
