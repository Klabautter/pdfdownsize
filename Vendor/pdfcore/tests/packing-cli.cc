// Headless lossless encoding / linearized-writer preservation driver.
#include "pdfcore.h"
#include <cstdio>
#include <chrono>
#include <string>
int main(int argc,char** argv) {
    if(argc!=4) return 2;
    pdfcore_status status;auto* doc=pdfcore_open(argv[2],&status);if(!doc) return 3;
    auto t=std::chrono::steady_clock::now();int count=0;long long saved=0;
    std::string mode=argv[1];
    int rc=mode=="flate" ? pdfcore_optimize_flate_images_losslessly(doc,&count,&saved)
        : pdfcore_pack_content_streams_losslessly(doc,nullptr,nullptr,&count,&saved);
    std::printf("count=%d saved=%lld pass_ms=%.3f\n",count,saved,
        std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t).count());
    if(!rc) rc=pdfcore_save_with_options(doc,argv[3],1,1,9,mode=="linearpack");
    pdfcore_close(doc);return rc?1:0;
}
