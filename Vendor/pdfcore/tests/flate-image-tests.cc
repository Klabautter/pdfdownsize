// Deterministic white-box coverage for bounded, exact sample reconstruction.
#include "../src/pdfcore.cc"
#include <cassert>
#include <chrono>
#include <fstream>
static void require(bool b,char const* message) {
    if(!b) {std::fprintf(stderr,"FAIL %s\n",message);std::exit(1);}
}
static std::string stored(std::string const& raw) {
    std::string out(compressBound(raw.size()),'\0');uLongf n=out.size();
    require(compress2(reinterpret_cast<Bytef*>(&out[0]),&n,reinterpret_cast<Bytef const*>(raw.data()),raw.size(),0)==Z_OK,"store");out.resize(n);return out;
}
static void testSamples(int bits,int channels,int predictor) {
    int w=129,h=41;size_t rb=(size_t(w)*channels*bits+7)/8;
    std::string raw(rb*h,'\0');
    for(int y=0;y<h;++y) for(int x=0;x<w*channels;++x) fiSet(raw,y*rb,x,bits,(x/3+y/5)&((1<<bits)-1));
    auto encoded=raw;
    if(predictor>=10) encoded=fiPNG(raw,w,h,bits,channels);
    if(predictor==2) {
        encoded.assign(rb*h,'\0');
        for(int y=0;y<h;++y) for(int x=0;x<w*channels;++x) {
            unsigned a=fiGet(raw,y*rb,x,bits),b=x>=channels?fiGet(raw,y*rb,x-channels,bits):0;
            fiSet(encoded,y*rb,x,bits,(a-b)&((1<<bits)-1));
        }
    }
    std::string back;require(fiUnfilter(encoded,w,h,bits,channels,predictor,back)&&back==raw,"predictor exact incl subbyte TIFF");
    FlateImageJob j;j.w=w;j.h=h;j.bpc=bits;j.channels=channels;j.predictor=predictor;j.paletteAllowed=true;j.raw=stored(encoded);
    ContentFlatePacker packer(10);fiProcess(j,packer);
    require(!j.packed.empty() && j.packed.size()<j.raw.size(),"strict payload gain");
    std::string inflated,unfiltered;
    size_t nr=(size_t(w)*j.outputChannels*j.outputBpc+7)/8;
    require(fiInflate(j.packed,(nr+1)*h,inflated)&&fiUnfilter(inflated,w,h,j.outputBpc,j.outputChannels,j.outputPredictor,unfiltered),"candidate decode");
    require(fiSamples(unfiltered,w,h,j.outputBpc,channels,j.outputIndexed,j.outputPalette,int(j.outputPalette.size()/channels))==fiSamples(raw,w,h,bits,channels,false,{},0),"candidate samples");
}
static QPDFObjectHandle image(pdfcore_document& d,std::string const& pixels,std::string const& cs,int w=256,int h=128) {
    auto s=QPDFObjectHandle::newStream(&d.qpdf,stored(pixels));auto dict=s.getDict();
    dict.replaceKey("/Type",QPDFObjectHandle::newName("/XObject"));dict.replaceKey("/Subtype",QPDFObjectHandle::newName("/Image"));
    dict.replaceKey("/Width",QPDFObjectHandle::newInteger(w));dict.replaceKey("/Height",QPDFObjectHandle::newInteger(h));
    dict.replaceKey("/BitsPerComponent",QPDFObjectHandle::newInteger(8));dict.replaceKey("/ColorSpace",QPDFObjectHandle::newName(cs));
    dict.replaceKey("/Filter",QPDFObjectHandle::newName("/FlateDecode"));return s;
}
int main(int argc,char** argv) {
    if(argc==3 && (std::string(argv[1])=="--probe" || std::string(argv[1])=="--profile")) {
        std::ifstream input(argv[2],std::ios::binary);
        uint32_t fields[12]{}; input.read(reinterpret_cast<char*>(fields),sizeof(fields));
        FlateImageJob j; j.w=fields[0];j.h=fields[1];j.bpc=fields[2];j.channels=fields[3];
        j.predictor=fields[4];j.indexed=fields[5];j.smask=fields[6];j.colors=fields[7];j.paletteAllowed=fields[8];
        require(fields[9]<=(64u<<20) && fields[10]<=768 && j.w>0 && j.h>0 && size_t(j.w)*j.h<=(16u<<20),"probe bounds");
        j.raw.resize(fields[9]);j.palette.resize(fields[10]);
        input.read(&j.raw[0],j.raw.size());if(!j.palette.empty()) input.read(&j.palette[0],j.palette.size());require(bool(input),"probe input");
        if(std::string(argv[1])=="--profile") {
            auto last=std::chrono::steady_clock::now();
            auto tick=[&](char const* step) {auto now=std::chrono::steady_clock::now();std::fprintf(stderr,"%s=%.3f ms\n",step,std::chrono::duration<double,std::milli>(now-last).count());last=now;};
            size_t rb=(size_t(j.w)*(j.indexed?1:j.channels)*j.bpc+7)/8;
            std::string inflated,raw,packed;ContentFlatePacker encoder(10);
            fiInflate(j.raw,2*(rb+1)*j.h+(1u<<20),inflated);tick("inflate");
            fiUnfilter(inflated,j.w,j.h,j.bpc,j.indexed?1:j.channels,j.predictor,raw);tick("unfilter");
            auto samples=fiSamples(raw,j.w,j.h,j.bpc,j.channels,j.indexed,j.palette,j.colors);tick("samples");
            encoder.pack(raw,packed,false);tick("raw-compress");
            auto png=fiPNG(raw,j.w,j.h,j.bpc,j.indexed?1:j.channels);tick("png");
            encoder.pack(png,packed,false);tick("png-compress");
        }
        ContentFlatePacker packer(10);auto t=std::chrono::steady_clock::now();fiProcess(j,packer);
        double ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t).count();
        std::printf("%.4f %zu %zu\n",ms,j.raw.size(),j.packed.size());return 0;
    }
    for(int b:{1,2,4,8}) for(int c:{1,3}) for(int p:{1,2,10,11,12,13,14,15}) testSamples(b,c,p);
    std::string invalid;require(!fiUnfilter(std::string(10,'\xff'),3,3,8,1,15,invalid),"bad PNG rejects");
    pdfcore_document d;d.qpdf.emptyPDF();std::string pixels(256*128,'\0');
    for(size_t i=0;i<pixels.size();++i) pixels[i]=char(((i/7)^(i/256))%4*85);
    auto gray=image(d,pixels,"/DeviceGray");auto cmyk=image(d,std::string(256*128*4,'\x80'),"/DeviceCMYK");
    auto decode=image(d,pixels,"/DeviceGray");decode.getDict().replaceKey("/Decode",QPDFObjectHandle::parse("[1 0]"));
    auto small=image(d,std::string(20,'\0'),"/DeviceGray",20,1);
    auto mask=image(d,pixels,"/DeviceGray");gray.getDict().replaceKey("/SMask",mask);
    auto icc=QPDFObjectHandle::newStream(&d.qpdf,"test-ICC4");icc.getDict().replaceKey("/N",QPDFObjectHandle::newInteger(4));
    auto icc4=image(d,std::string(256*128*4,'\x80'),"/DeviceCMYK");
    auto iccCS=QPDFObjectHandle::newArray();iccCS.appendItem(QPDFObjectHandle::newName("/ICCBased"));iccCS.appendItem(icc);icc4.getDict().replaceKey("/ColorSpace",iccCS);
    auto rawCMYK=cmyk.getRawStreamData();auto rawDecode=decode.getRawStreamData();
    auto page=QPDFObjectHandle::newDictionary();page.replaceKey("/Type",QPDFObjectHandle::newName("/Page"));page.replaceKey("/MediaBox",QPDFObjectHandle::parse("[0 0 300 160]"));
    auto res=QPDFObjectHandle::newDictionary(),xo=QPDFObjectHandle::newDictionary();
    xo.replaceKey("/I",gray);xo.replaceKey("/M",mask);xo.replaceKey("/C",cmyk);xo.replaceKey("/D",decode);xo.replaceKey("/S",small);xo.replaceKey("/ICC4",icc4);
    res.replaceKey("/XObject",xo);page.replaceKey("/Resources",res);page.replaceKey("/Contents",QPDFObjectHandle::newStream(&d.qpdf,"q 256 0 0 128 10 10 cm /I Do Q\n"));
    QPDFPageDocumentHelper(d.qpdf).addPage(QPDFPageObjectHelper(d.qpdf.makeIndirectObject(page)),false);
    if(argc>1) {QPDFWriter w(d.qpdf,(std::string(argv[1])+"/flate-source.pdf").c_str());w.setCompressStreams(false);w.write();}
    int count=0;long long saved=0;require(pdfcore_optimize_flate_images_losslessly(&d,&count,&saved)==0 && count==2 && saved>0,"API optimizes gray and soft mask only");
    require(mask.getDict().getKey("/ColorSpace").isNameAndEquals("/DeviceGray"),"SMask stays gray");
    require(cmyk.getRawStreamData()->getSize()==rawCMYK->getSize()
        && !std::memcmp(cmyk.getRawStreamData()->getBuffer(),rawCMYK->getBuffer(),rawCMYK->getSize())
        && decode.getRawStreamData()->getSize()==rawDecode->getSize()
        && !std::memcmp(decode.getRawStreamData()->getBuffer(),rawDecode->getBuffer(),rawDecode->getSize()),"CMYK and Decode unchanged");
    require(pdfcore_check(&d)==0,"counting-pipe check");
    if(argc>1) {QPDFWriter w(d.qpdf,(std::string(argv[1])+"/flate-output.pdf").c_str());w.write();}
    if(argc>1) {
        std::string linearPath=std::string(argv[1])+"/flate-linearized.pdf";
        QPDFWriter w(d.qpdf,linearPath.c_str());w.setLinearization(true);w.setRecompressFlate(true);w.write();
        QPDF read;read.processFile(linearPath.c_str());
        auto xo=QPDFPageDocumentHelper(read).getAllPages().front().getObjectHandle().getKey("/Resources").getKey("/XObject");
        auto before=gray.getRawStreamData(),after=xo.getKey("/I").getRawStreamData();
        require(before->getSize()==after->getSize() && !std::memcmp(before->getBuffer(),after->getBuffer(),before->getSize()),"linearized writer preserves pre-encoded image bytes");
    }
    int again=0;require(pdfcore_optimize_flate_images_losslessly(&d,&again,&saved)==0 && again==0,"idempotent");
    for(int mode=0;mode<3;++mode) {
        ContentEncodeJob job;job.input=std::string(12000,'?');job.packUnchanged=mode!=2;job.packOnly=mode==0;job.before=mode==1?1:12000;
        ContentFlatePacker packer(10);processContentEncodeJob(job,packer);require(job.changed==(mode==0),"content exact fallback never-grow gates");
    }
    std::puts("PASS: 64 predictor/sample cases; malformed input; API; CMYK/ICC4/Decode/small skips; SMask; idempotence; check; content fallback");
}
