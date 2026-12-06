// Headless contour-factoring regression/measurement driver.
#include "pdfcore.h"
#include <cstdio>
#include <chrono>
#include <string>
int main(int argc, char** argv) {
    if (argc != 4) return 2;
    pdfcore_status status;
    auto* doc = pdfcore_open(argv[2], &status);
    if (!doc) return 3;
    auto t = std::chrono::steady_clock::now();
    int calls = 0;
    std::string mode = argv[1];
    int rc = 0;
    if (mode.find("minify-") == 0) {
        int streams; long long saved;
        rc = pdfcore_minify_content_streams_ex(doc,1,&streams,&saved);
    }
    if (!rc && (mode == "factor" || mode == "minify-factor"))
        rc = pdfcore_factor_repeated_vector_contours(doc,&calls);
    double ms = std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t).count();
    std::printf("rc=%d calls=%d pass_ms=%.3f\n",rc,calls,ms);
    if (!rc) rc = pdfcore_save_with_options(doc,argv[3],1,1,9,0);
    pdfcore_close(doc);
    return rc ? 1 : 0;
}
