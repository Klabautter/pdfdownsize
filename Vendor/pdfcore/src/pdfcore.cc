// PDFCore – C++-Implementierung über die qpdf-API (Phase 5).
// Keine Exception verlässt diese Übersetzungseinheit.
#include "pdfcore.h"

#include <qpdf/QPDF.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFPageObjectHelper.hh>
#include <qpdf/QPDFOutlineDocumentHelper.hh>
#include <qpdf/QPDFAcroFormDocumentHelper.hh>
#include <qpdf/QPDFPageLabelDocumentHelper.hh>
#include <qpdf/QPDFNameTreeObjectHelper.hh>   /* Masterplan N1 */
#include <qpdf/QPDFNumberTreeObjectHelper.hh> /* Masterplan N1 */
#include <qpdf/Pl_Buffer.hh>
#include <qpdf/Pl_Discard.hh>
#include <qpdf/Pl_Count.hh>
#include <unordered_map>
#include <numeric>
#include <qpdf/Pl_Flate.hh>   /* Phase V2-9 – compression level des Writers */
#include <shared_mutex>
#include <zlib.h>      /* Z_DEFAULT_COMPRESSION für den Flate-Level-Schutz (C7) */
#include <libdeflate.h>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <sys/sysctl.h>

/* Masterplan D4: Keine C++-Ausnahme verlässt die C-Grenze. Jede exportierte
 * Funktion ist eingehüllt; ein Hygiene-Test zählt Exporte im Header gegen
 * die Vorkommen von PDFCORE_GUARD_BEGIN. Vorher hatten u. a. jpx_decode,
 * zlib_inflate, g4_encode und jbig2_encode kein try – ein bad_alloc dort
 * beendete die App. */
#define PDFCORE_GUARD_BEGIN try {
#define PDFCORE_GUARD_END(fail) } catch (...) { return (fail); }
#define PDFCORE_GUARD_END_VOID } catch (...) { }

namespace {
/// Masterplan C7: `Pl_Flate::setCompressionLevel` ist prozessweit. Ein
/// Schreiben mit eigenem Level hält die Sperre exklusiv, jedes andere
/// Schreiben geteilt – so liest kein paralleler Writer den fremden Level.
std::shared_mutex& flate_level_mutex()
{
    static std::shared_mutex m;
    return m;
}

/// Setzt den Level für die Dauer eines Writes und stellt ihn auch bei einer
/// Ausnahme zurück (vorher blieb Level 9 nach einem Fehlschlag stehen).
class FlateLevelScope {
    std::unique_lock<std::shared_mutex> lock_;
public:
    explicit FlateLevelScope(int level) : lock_(flate_level_mutex()) {
        Pl_Flate::setCompressionLevel(level);
    }
    ~FlateLevelScope() { Pl_Flate::setCompressionLevel(Z_DEFAULT_COMPRESSION); }
    FlateLevelScope(FlateLevelScope const&) = delete;
    FlateLevelScope& operator=(FlateLevelScope const&) = delete;
};

/// Masterplan D4: Pipeline, die nach `limit` Bytes abbricht. Vorher sammelte
/// ein Pl_Buffer dekodierter Daten ohne Grenze – ein kleiner Flate-Strom,
/// der sich zu Gigabytes entpackt (Dekompressionsbombe), füllte den Speicher.
class Pl_Limit : public Pipeline {
    size_t seen_ = 0;
    size_t limit_;
public:
    Pl_Limit(char const* id, Pipeline* next, size_t limit)
        : Pipeline(id, next), limit_(limit) {}
    void write(unsigned char const* data, size_t len) override {
        seen_ += len;
        if (seen_ > limit_) { throw std::length_error("pdfcore decode limit"); }
        getNext()->write(data, len);
    }
    void finish() override { getNext()->finish(); }
};

/// Obergrenze der dekodierten Bytes eines Streams: Bilder nach ihren Maßen
/// (plus 1 MB Spielraum für Predictor-Zeilen), alles andere 512 MB.
size_t pdfcore_decode_limit(QPDFObjectHandle stream)
{
    size_t const generic = size_t(512) << 20;
    if (!stream.isStream()) { return generic; }
    QPDFObjectHandle d = stream.getDict();
    QPDFObjectHandle st = d.getKey("/Subtype");
    if (!(st.isName() && st.getName() == "/Image")) { return generic; }
    QPDFObjectHandle w = d.getKey("/Width"), h = d.getKey("/Height");
    if (!w.isInteger() || !h.isInteger() || w.getIntValue() <= 0 || h.getIntValue() <= 0) {
        return generic;
    }
    long long bpc = d.getKey("/BitsPerComponent").isInteger()
        ? d.getKey("/BitsPerComponent").getIntValue() : 8;
    if (bpc <= 0 || bpc > 16) { bpc = 16; }
    long long comps = 4;   // unbekannter Farbraum: großzügig (CMYK)
    QPDFObjectHandle cs = d.getKey("/ColorSpace");
    if (d.getKey("/ImageMask").isBool() && d.getKey("/ImageMask").getBoolValue()) {
        comps = 1; bpc = 1;
    } else if (cs.isName()) {
        std::string n = cs.getName();
        if (n == "/DeviceGray" || n == "/CalGray") { comps = 1; }
        else if (n == "/DeviceRGB" || n == "/CalRGB" || n == "/Lab") { comps = 3; }
    }
    long double bytes = (long double)w.getIntValue() * (long double)h.getIntValue()
        * (long double)comps * (long double)((bpc + 7) / 8) + (1 << 20);
    if (bytes > (long double)generic * 8) { return generic * 8; }
    return static_cast<size_t>(bytes);
}

} // namespace
#include <qpdf/Pl_StdioFile.hh> /* Befund B11 – abbrechbarer Writer-Output */
#include <qpdf/Pipeline.hh>
#include <qpdf/QUtil.hh>
#include <qpdf/Buffer.hh>
#include <qpdf/Constants.h>
#include <cstdio>
#include <cstring>
#include <csetjmp>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <string>
#include <vector>
#include <map>
#include <memory>
#include <functional>
#include <set>
#include <utility>
#include <algorithm>
#include <cmath>

#include <jpeglib.h>   /* Phase 1b – mozjpeg (ABI 62, turbo-Superset) */
#include <tiffio.h>    /* Phase 2b – CCITT G4 (Fax-Codec) */
#include <jbig2enc.h>  /* Phase 2b – lossless JBIG2 */
#include <leptonica/allheaders.h>
#include <openjpeg.h>  /* Phase 4b – JPX/JPEG2000 DEKODIERUNG (nur Input) */
#include <hb.h>        /* Phase 5b – Font-Subsetting (hb-subset, Sets-API) */
#include <hb-subset.h>
#include <zlib.h>      /* Phase 3-Followup – Inflate vor dem Zopfli-Repack */
#include <zopfli/zopfli.h>  /* Phase 3-Followup – Max-Flate je Stream */

#include <CommonCrypto/CommonDigest.h>  /* Phase 3b – SHA-256 (libSystem) */

/// Sucht einen Namen im Name Tree (/Names → key) oder im Legacy-Dict (catalog/key).
/// Löst ein benanntes Ziel auf: Namensbaum /Names /Dests, dann das alte
/// /Dests-Wörterbuch. Liefert das Ziel-ARRAY oder ein echtes Null-Objekt.
///
/// Masterplan N11: Vorher lieferte „nicht gefunden“ ein leeres Handle, das in
/// qpdf 12 nicht `isNull()` ist – die Suche brach nach dem ersten Kind ab,
/// fragte /Dests nie, und Ziele der Form << /D [...] >> galten als tot. Der
/// Nachlauf entfernte daraufhin vermeintlich tote Links (pdfLaTeX-Datei:
/// 117 → 18 Links beim Drehen einer Seite). Außerdem rekursierte die Suche
/// ohne Zyklusschutz; ein Kind, das auf sich selbst zeigt, brachte den
/// Prozess zum Absturz.
namespace {

/// Ein Wert im Namensbaum oder in /Dests ist das Array selbst oder ein
/// Wörterbuch mit /D (ISO 32000-1, 12.3.2.3).
QPDFObjectHandle unwrap_named_dest_value(QPDFObjectHandle v)
{
    if (v.isDictionary()) { v = v.getKey("/D"); }
    return v.isArray() ? v : QPDFObjectHandle::newNull();
}

/// Läuft den Namensbaum /Names /Dests in Dokumentreihenfolge ab und meldet
/// jedes Paar (Name ohne führenden Slash, aufgelöstes Ziel-Array). `visit`
/// gibt `false` zurück, um abzubrechen. Iterativ, mit Besucht-Set gegen
/// Zyklen; /Limits werden bewusst nicht genutzt – sie sind in der Praxis oft
/// falsch, und ein übersehenes Ziel kostet einen Link.
template <typename Visit>
void walk_named_dest_tree(QPDF& qpdf, Visit&& visit)
{
    QPDFObjectHandle namesDict = qpdf.getRoot().getKey("/Names");
    if (!namesDict.isDictionary()) { return; }
    QPDFObjectHandle tree = namesDict.getKey("/Dests");
    std::vector<QPDFObjectHandle> stack;
    std::set<QPDFObjGen> visited;
    if (tree.isDictionary()) { stack.push_back(tree); }
    while (!stack.empty()) {
        QPDFObjectHandle node = stack.back();
        stack.pop_back();
        if (!node.isDictionary()) { continue; }
        if (node.isIndirect() && !visited.insert(node.getObjGen()).second) { continue; }
        QPDFObjectHandle arr = node.getKey("/Names");
        if (arr.isArray()) {
            int n = arr.getArrayNItems();
            for (int i = 0; i + 1 < n; i += 2) {
                QPDFObjectHandle key = arr.getArrayItem(i);
                if (!key.isString()) { continue; }
                std::string candidate = key.getStringValue();
                if (!candidate.empty() && candidate.front() == '/') { candidate.erase(candidate.begin()); }
                QPDFObjectHandle v = unwrap_named_dest_value(arr.getArrayItem(i + 1));
                if (v.isNull()) { continue; }
                if (!visit(candidate, v)) { return; }
            }
        }
        QPDFObjectHandle kids = node.getKey("/Kids");
        if (kids.isArray()) {
            // Rückwärts auflegen, damit die Kinder in Reihenfolge besucht werden.
            for (int i = kids.getArrayNItems() - 1; i >= 0; --i) {
                stack.push_back(kids.getArrayItem(i));
            }
        }
    }
}

/// Masterplan N25: Index der benannten Ziele für einen Durchlauf.
///
/// Ohne Index läuft jede Auflösung den ganzen Baum ab – je Link einmal; bei
/// 10⁴ Links und 10⁴ Zielen sind das 10⁸ Vergleiche je Pass. Ein Durchlauf,
/// der viele Ziele auflöst und den Baum dabei NICHT ändert, legt einen
/// `NamedDestScope` an; `lookup_named_dest` baut den Index dann beim ersten
/// Aufruf einmal und antwortet danach aus der Tabelle. Der erste Treffer in
/// Baumreihenfolge gewinnt – wie bei der Suche ohne Index. Der Bereich ist
/// je Thread und je Dokument; ändert ein Durchlauf den Baum, endet der
/// Bereich vorher.
struct NamedDestScope {
    explicit NamedDestScope(QPDF& q) : qpdf(&q), outer(current) { current = this; }
    ~NamedDestScope() { current = outer; }
    NamedDestScope(NamedDestScope const&) = delete;
    NamedDestScope& operator=(NamedDestScope const&) = delete;

    static NamedDestScope* forDocument(QPDF& q)
    {
        for (NamedDestScope* s = current; s; s = s->outer) {
            if (s->qpdf == &q) { return s; }
        }
        return nullptr;
    }

    /// Ziel aus dem Namensbaum oder ein Null-Objekt.
    QPDFObjectHandle find(std::string const& name)
    {
        if (!built) {
            walk_named_dest_tree(*qpdf, [&](std::string const& key, QPDFObjectHandle v) {
                index.emplace(key, v);   // erster Treffer bleibt
                return true;
            });
            built = true;
        }
        auto it = index.find(name);
        return it == index.end() ? QPDFObjectHandle::newNull() : it->second;
    }

    QPDF* qpdf;
    NamedDestScope* outer;
    bool built = false;
    std::map<std::string, QPDFObjectHandle> index;
    static thread_local NamedDestScope* current;
};

thread_local NamedDestScope* NamedDestScope::current = nullptr;

} // namespace

QPDFObjectHandle lookup_named_dest(QPDF& qpdf, std::string const& name)
{
    if (NamedDestScope* scope = NamedDestScope::forDocument(qpdf)) {
        QPDFObjectHandle v = scope->find(name);
        if (!v.isNull()) { return v; }
    } else {
        QPDFObjectHandle found = QPDFObjectHandle::newNull();
        walk_named_dest_tree(qpdf, [&](std::string const& key, QPDFObjectHandle v) {
            if (key != name) { return true; }
            found = v;
            return false;
        });
        if (!found.isNull()) { return found; }
    }
    QPDFObjectHandle catalog = qpdf.getRoot();
    auto unwrap = unwrap_named_dest_value;
    // Alt: /Dests-Wörterbuch; Schlüssel können mit oder ohne Slash vorliegen.
    QPDFObjectHandle dests = catalog.getKey("/Dests");
    if (dests.isDictionary()) {
        for (std::string const& key : {"/" + name, name}) {
            if (dests.hasKey(key)) {
                QPDFObjectHandle v = unwrap(dests.getKey(key));
                if (!v.isNull()) { return v; }
            }
        }
    }
    return QPDFObjectHandle::newNull();
}

struct pdfcore_document {
    QPDF qpdf;
    std::map<int, std::vector<std::string>> stringLists;
    // Bilder mit weicher Maske, die in diesem Lauf verkleinert wurden: Objekt
    // → neue Masse. pdfcore_fit_soft_masks richtet die Masken danach aus.
    std::map<QPDFObjGen, std::pair<int, int>> shrunkenMaskedImages;
    // Masterplan E5: die glyphenlose OCR-Schrift, einmal je Dokument.
    QPDFObjectHandle ocrFont = QPDFObjectHandle::newNull();
};

static pdfcore_status map_exception(const std::exception& e)
{
    std::string what(e.what());
    if (what.find("password") != std::string::npos ||
        what.find("encrypted") != std::string::npos) {
        return PDFCORE_ERR_PASSWORD;
    }
    return PDFCORE_ERR_OPEN;
}

namespace {
/// Gemeinsamer Öffnungsweg; `password` darf nullptr sein (Masterplan B2).
pdfcore_document_t *open_impl(const char *path, const char *password,
                              pdfcore_status *status)
{
    if (status) { *status = PDFCORE_OK; }
    if (!path) {
        if (status) { *status = PDFCORE_ERR_OPEN; }
        return nullptr;
    }
    pdfcore_document *doc = nullptr;
    try {
        doc = new pdfcore_document();
        doc->qpdf.processFile(path, password);
    } catch (const QPDFExc& e) {
        delete doc;
        if (status) {
            // qpdf meldet ein fehlendes oder falsches Passwort mit eigenem
            // Fehlercode; der Text bleibt als Rückfall für ältere Meldungen.
            std::string w(e.what());
            bool pw = e.getErrorCode() == qpdf_e_password
                || w.find("password") != std::string::npos
                || w.find("encrypt") != std::string::npos;
            *status = pw ? PDFCORE_ERR_PASSWORD : PDFCORE_ERR_OPEN;
        }
        return nullptr;
    } catch (const std::exception& e) {
        delete doc;
        if (status) { *status = map_exception(e); }
        return nullptr;
    } catch (...) {
        delete doc;
        if (status) { *status = PDFCORE_ERR_INTERNAL; }
        return nullptr;
    }
    return doc;
}
} // namespace

pdfcore_document_t *pdfcore_open(const char *path, pdfcore_status *status)
{
    PDFCORE_GUARD_BEGIN
    return open_impl(path, nullptr, status);
    PDFCORE_GUARD_END(nullptr)
}

pdfcore_document_t *pdfcore_open_with_password(const char *path, const char *password,
                                               pdfcore_status *status)
{
    PDFCORE_GUARD_BEGIN
    return open_impl(path, password, status);
    PDFCORE_GUARD_END(nullptr)
}

int pdfcore_page_count(pdfcore_document_t *doc)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return -1; }
    try {
        QPDFPageDocumentHelper helper(doc->qpdf);
        return static_cast<int>(helper.getAllPages().size());
    } catch (...) {
        return -1;
    }
    PDFCORE_GUARD_END(-1)
}

/// Bildfilter, deren Ausgabegröße sich nicht aus den Bytes ableiten lässt.
///
/// qpdf dekodiert Flate, LZW, RunLength und die ASCII-Filter; JPEG & Co.
/// bleiben komprimiert. Für die wäre ein Vergleich „Bytes gegen Pixel"
/// sinnlos.
static bool has_opaque_image_filter(QPDFObjectHandle dict)
{
    QPDFObjectHandle filter = dict.getKey("/Filter");
    auto opaque = [](std::string const& n) {
        return n == "/DCTDecode" || n == "/JPXDecode"
            || n == "/JBIG2Decode" || n == "/CCITTFaxDecode";
    };
    if (filter.isName()) { return opaque(filter.getName()); }
    if (filter.isArray()) {
        int n = filter.getArrayNItems();
        for (int i = 0; i < n; ++i) {
            QPDFObjectHandle f = filter.getArrayItem(i);
            if (f.isName() && opaque(f.getName())) { return true; }
        }
    }
    return false;
}

/// Komponenten je Bildpunkt. 0 = unbekannt, dann wird nicht geprüft.
static long long color_space_components(QPDFObjectHandle cs)
{
    if (cs.isName()) {
        std::string n = cs.getName();
        if (n == "/DeviceGray" || n == "/CalGray" || n == "/G") { return 1; }
        if (n == "/DeviceRGB" || n == "/CalRGB" || n == "/RGB") { return 3; }
        if (n == "/DeviceCMYK" || n == "/CMYK") { return 4; }
        return 0;
    }
    if (cs.isArray() && cs.getArrayNItems() > 0) {
        QPDFObjectHandle family = cs.getArrayItem(0);
        if (family.isName()) {
            std::string n = family.getName();
            // Indiziert: ein Byte je Bildpunkt.
            if (n == "/Indexed" || n == "/I") { return 1; }
            if (n == "/ICCBased" && cs.getArrayNItems() > 1) {
                QPDFObjectHandle stream = cs.getArrayItem(1);
                if (stream.isStream()) {
                    QPDFObjectHandle nKey = stream.getDict().getKey("/N");
                    if (nKey.isInteger()) { return nKey.getIntValue(); }
                }
            }
            if (n == "/CalGray") { return 1; }
            if (n == "/CalRGB" || n == "/Lab") { return 3; }
        }
    }
    return 0;
}

/// Wie `color_space_components`, zählt aber auch Separation und DeviceN.
///
/// Getrennt gehalten: `pdfcore_check` soll ihre Streamlängen weiterhin nicht
/// prüfen – sonst würde ein bislang geduldetes Dokument als beschädigt gelten.
/// Masterplan N5: [/ICCBased <Profil>] – Werte im Quellprofil.
static bool is_icc_based(QPDFObjectHandle cs)
{
    return cs.isArray() && cs.getArrayNItems() > 1 && cs.getArrayItem(0).isName()
        && cs.getArrayItem(0).getName() == "/ICCBased" && cs.getArrayItem(1).isStream();
}

static long long replacement_components(QPDFObjectHandle cs)
{
    if (cs.isArray() && cs.getArrayNItems() > 1 && cs.getArrayItem(0).isName()) {
        std::string n = cs.getArrayItem(0).getName();
        if (n == "/Separation") { return 1; }
        if (n == "/DeviceN" && cs.getArrayItem(1).isArray()) {
            return cs.getArrayItem(1).getArrayNItems();
        }
    }
    return color_space_components(cs);
}

/// Name plus Komponentenzahl für die Bilderliste, etwa „ICCBased:3".
static std::string describe_color_space(QPDFObjectHandle cs)
{
    if (cs.isName()) {
        std::string n = cs.getName();
        return n.empty() ? n : n.substr(1);
    }
    if (!cs.isArray() || cs.getArrayNItems() == 0 || !cs.getArrayItem(0).isName()) {
        return "";
    }
    std::string family = cs.getArrayItem(0).getName().substr(1);
    long long n = replacement_components(cs);
    return n > 0 ? family + ":" + std::to_string(n) : family;
}

int pdfcore_check(pdfcore_document_t *doc)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return PDFCORE_ERR_OPEN; }
    try {
        size_t warningsBefore = doc->qpdf.getWarnings().size();
        QPDFPageDocumentHelper helper(doc->qpdf);
        std::vector<QPDFPageObjectHelper> pages = helper.getAllPages();
        if (pages.empty()) { return PDFCORE_ERR_CHECK_FAILED; }

        // Kein Test auf den Knotentyp des Seitenbaums.
        //
        // Naheliegend wäre: Steht dort /Type/XXXXX statt /Type/Pages, ist das
        // Korruption. Gemessen ist es wirkungslos – qpdf repariert den Baum
        // beim Lesen und meldet danach /Type/Pages, unabhängig davon, was in
        // der Datei steht. Eine Prüfung darauf wäre toter Code, der
        // Gründlichkeit vortäuscht.
        //
        // Wer solche Schäden sehen will, müsste die Bytes vor qpdfs Reparatur
        // lesen. Dasselbe gilt für einen /Contents-Verweis ins Leere: Auch
        // den entfernt qpdf stillschweigend.

        // Den Seitenbaum aufzulösen genügt NICHT. Ein Dokument kann einen
        // makellosen Baum haben und trotzdem unlesbar sein: falsche
        // /Length-Angabe, abgeschnittener Bildstream, Verweis auf ein Objekt,
        // das es nicht gibt. Solche Schäden zeigen sich erst, wenn man die
        // Daten tatsächlich liest – deshalb wird hier jeder Stream einmal
        // vollständig durchgezogen, so wie `qpdf --check` es tut.
        //
        // Das Ziel ist ein Null-Pipeline: Es geht um das Lesen, nicht um die
        // Daten. Ein Stream, den qpdf nicht dekodieren kann, meldet sich
        // entweder über den Rückgabewert oder über eine neue Warnung.
        std::set<QPDFObjGen> seen;
        bool streamsOK = true;

        // Masterplan D1: Arbeitsliste statt Rekursion. Ein Besucht-Set
        // verhinderte Zyklen, nicht Tiefe – eine Verweiskette über 100.000
        // Annotationen (/Next) sprengte den 512-KB-Stack eines Arbeits-Threads.
        auto readStreams = [&](QPDFObjectHandle root) {
            std::vector<QPDFObjectHandle> work{root};
            while (!work.empty()) {
                QPDFObjectHandle obj = work.back();
                work.pop_back();
                if (obj.isNull()) { continue; }
                if (obj.isIndirect()) {
                    QPDFObjGen og = obj.getObjGen();
                    if (seen.count(og)) { continue; }
                    seen.insert(og);
                }
                if (obj.isStream()) {
                    Pl_Discard discard;
                    bool attempted = false;
                    if (!obj.pipeStreamData(&discard, &attempted, 0, qpdf_dl_all,
                                            /*suppress_warnings=*/true,
                                            /*will_retry=*/false)) {
                        streamsOK = false;
                    }
                    // Der /Length-Eintrag muss zu dem passen, was wirklich da
                    // ist – sonst liest jeder andere Betrachter über das Ende
                    // hinaus.
                    //
                    // Nicht bei verschlüsselten Dokumenten: Dort nennt /Length
                    // die Länge der VERSCHLÜSSELTEN Bytes, während hier die
                    // entschlüsselten ankommen. Bei AES unterscheiden die sich
                    // immer (Initialisierungsvektor plus Auffüllung).
                    QPDFObjectHandle dict = obj.getDict();
                    QPDFObjectHandle length = dict.getKey("/Length");
                    if (length.isInteger() && !doc->qpdf.isEncrypted()) {
                        Pl_Discard rawSink;
                        Pl_Count raw("raw", &rawSink);
                        bool rawAttempted = false;
                        if (obj.pipeStreamData(&raw, &rawAttempted, 0, qpdf_dl_none,
                                               true, false)) {
                            if (static_cast<long long>(raw.getCount())
                                    != length.getIntValue()) {
                                streamsOK = false;
                            }
                        }
                    }
                    work.push_back(dict);
                } else if (obj.isDictionary()) {
                    for (auto const& key : obj.getKeys()) {
                        work.push_back(obj.getKey(key));
                    }
                } else if (obj.isArray()) {
                    int n = obj.getArrayNItems();
                    for (int i = 0; i < n; ++i) {
                        work.push_back(obj.getArrayItem(i));
                    }
                }
            }
        };

        for (auto& page : pages) {
            QPDFObjectHandle po = page.getObjectHandle();
            readStreams(po);

            // Ein Verweis auf ein Objekt, das es nicht gibt, ist nach der
            // Norm ein Null-Objekt – formal zulässig, praktisch eine leere
            // Seite. Steht ein /Contents-Eintrag da, muss er auch zu etwas
            // führen. (Ganz ohne /Contents ist eine Seite legitim leer.)
            if (po.hasKey("/Contents")) {
                QPDFObjectHandle contents = po.getKey("/Contents");
                bool usable = contents.isStream();
                if (!usable && contents.isArray()) {
                    int n = contents.getArrayNItems();
                    usable = n > 0;
                    for (int i = 0; i < n && usable; ++i) {
                        if (!contents.getArrayItem(i).isStream()) {
                            usable = false;
                        }
                    }
                }
                if (!usable) { streamsOK = false; }
            }

            // Ein Bild, dessen Daten für die angegebenen Maße nicht
            // ausreichen, wird beim Anzeigen abgeschnitten oder mit Müll
            // gefüllt. Geprüft wird nur, was sich hier vollständig
            // dekodieren lässt – JPEG und Konsorten bleiben komprimiert,
            // ihre Bytezahl sagt über die Pixelzahl nichts aus.
            QPDFObjectHandle res = po.getKey("/Resources");
            QPDFObjectHandle xobjs = res.isDictionary()
                ? res.getKey("/XObject") : QPDFObjectHandle::newNull();
            if (xobjs.isDictionary()) {
                for (auto const& key : xobjs.getKeys()) {
                    QPDFObjectHandle x = xobjs.getKey(key);
                    if (!x.isStream()) { continue; }
                    QPDFObjectHandle d = x.getDict();
                    if (d.getKey("/Subtype").isName()
                        && d.getKey("/Subtype").getName() != "/Image") {
                        continue;
                    }
                    QPDFObjectHandle w = d.getKey("/Width");
                    QPDFObjectHandle h = d.getKey("/Height");
                    QPDFObjectHandle bpc = d.getKey("/BitsPerComponent");
                    if (!w.isInteger() || !h.isInteger() || !bpc.isInteger()) {
                        continue;
                    }
                    if (has_opaque_image_filter(d)) { continue; }

                    long long comps = color_space_components(d.getKey("/ColorSpace"));
                    if (comps <= 0) { continue; }
                    long long rowBits = w.getIntValue() * comps * bpc.getIntValue();
                    long long expected = ((rowBits + 7) / 8) * h.getIntValue();
                    if (expected <= 0) { continue; }

                    Pl_Buffer samples("samples");
                    Pl_Limit samples_limit("decode-limit", &samples, pdfcore_decode_limit(x));
                    bool attempted = false;
                    if (!x.pipeStreamData(&samples_limit, &attempted, 0, qpdf_dl_all,
                                          true, false)) {
                        streamsOK = false;
                        continue;
                    }
                    std::unique_ptr<Buffer> b(samples.getBuffer());
                    if (b && static_cast<long long>(b->getSize()) < expected) {
                        streamsOK = false;
                    }
                }
            }
        }

        if (!streamsOK) { return PDFCORE_ERR_CHECK_FAILED; }

        // Warnungen sind KEIN Fehlschlag.
        //
        // Das war der Preis der vertieften Prüfung: Wer jeden Stream liest,
        // löst auch jede Warnung aus, die beim blossen Öffnen ausblieb. Drei
        // einwandfreie Dokumente des Korpus fielen daraufhin durch – ein
        // IRS-Formular mit unstimmiger Hint-Tabelle, eine Publikation mit
        // einem Stream ohne sauberes Ende. qpdf selbst sagt dazu „operation
        // succeeded with warnings" und beendet sich mit Code 3, den dieses
        // Projekt an anderer Stelle ausdrücklich als in Ordnung behandelt.
        //
        // Diese Dateien liessen sich damit gar nicht mehr bearbeiten. Eine
        // Prüfung, die den Nutzer von seinen eigenen Dokumenten aussperrt,
        // ist nicht streng, sondern falsch.
        //
        // Was bleibt, sind die eindeutigen Fälle: ein Stream, der sich nicht
        // lesen lässt; ein /Contents, das ins Leere zeigt; Bilddaten, die für
        // ihre Masse nicht reichen; ein Seitenbaum ohne Seiten. Die stehen
        // oben und melden sich über `streamsOK`.
        (void)warningsBefore;
        return PDFCORE_OK;
    } catch (const QPDFExc&) {
        return PDFCORE_ERR_CHECK_FAILED;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

#ifndef PDFCORE_SOURCE_HASH
#error "PDFCORE_SOURCE_HASH fehlt – die Bridge nur über Scripts/build-pdfcore.sh bauen."
#endif
const char *pdfcore_source_hash(void)
{
    PDFCORE_GUARD_BEGIN
    return PDFCORE_SOURCE_HASH;
    PDFCORE_GUARD_END(nullptr)
}

int pdfcore_version(char *buffer, size_t buffer_size)
{
    PDFCORE_GUARD_BEGIN
    try {
        std::string v(QPDF::QPDFVersion());
        if (buffer && buffer_size > 0) {
            size_t n = v.size() < buffer_size - 1 ? v.size() : buffer_size - 1;
            std::memcpy(buffer, v.c_str(), n);
            buffer[n] = '\0';
        }
        return static_cast<int>(v.size());
    } catch (...) {
        return -1;
    }
    PDFCORE_GUARD_END(-1)
}

void pdfcore_close(pdfcore_document_t *doc)
{
    PDFCORE_GUARD_BEGIN
    delete doc;
    PDFCORE_GUARD_END_VOID
}

/* Masterplan B2: entschlüsselte Arbeitskopie schreiben. */
int pdfcore_decrypt_to(const char *path, const char *password, const char *out_path)
{
    PDFCORE_GUARD_BEGIN
    if (!path || !out_path) { return PDFCORE_ERR_OPEN; }
    pdfcore_status status = PDFCORE_OK;
    std::unique_ptr<pdfcore_document_t, void (*)(pdfcore_document_t*)> doc(
        open_impl(path, password, &status), pdfcore_close);
    if (!doc) { return status; }
    std::string tmp = std::string(out_path) + ".pdfcore-tmp";
    try {
        QPDFWriter writer(doc->qpdf);
        writer.setOutputFilename(tmp.c_str());
        writer.setPreserveEncryption(false);
        std::shared_lock<std::shared_mutex> level(flate_level_mutex());
        writer.write();
    } catch (...) {
        // N14 (B2): Schreiben gescheitert (etwa volle Platte) – keinen
        // halben Klartext liegen lassen.
        std::remove(tmp.c_str());
        return PDFCORE_ERR_INTERNAL;
    }
    std::remove(out_path);
    if (std::rename(tmp.c_str(), out_path) != 0) {
        std::remove(tmp.c_str());
        return PDFCORE_ERR_INTERNAL;
    }
    return PDFCORE_OK;
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

/* Masterplan B2: `plain_path` mit den Verschlüsselungsparametern des
 * Originals (gleiche Passwörter, gleiches Verfahren) nach `out_path`. */
int pdfcore_reencrypt_like(const char *plain_path, const char *original_path,
                           const char *password, const char *out_path)
{
    PDFCORE_GUARD_BEGIN
    if (!plain_path || !original_path || !out_path) { return PDFCORE_ERR_OPEN; }
    pdfcore_status status = PDFCORE_OK;
    std::unique_ptr<pdfcore_document_t, void (*)(pdfcore_document_t*)> original(
        open_impl(original_path, password, &status), pdfcore_close);
    if (!original) { return status; }
    std::unique_ptr<pdfcore_document_t, void (*)(pdfcore_document_t*)> plain(
        open_impl(plain_path, nullptr, &status), pdfcore_close);
    if (!plain) { return status; }
    std::string tmp = std::string(out_path) + ".pdfcore-tmp";
    {
        QPDFWriter writer(plain->qpdf);
        writer.setOutputFilename(tmp.c_str());
        writer.copyEncryptionParameters(original->qpdf);
        std::shared_lock<std::shared_mutex> level(flate_level_mutex());
        writer.write();
    }
    std::remove(out_path);
    if (std::rename(tmp.c_str(), out_path) != 0) {
        std::remove(tmp.c_str());
        return PDFCORE_ERR_INTERNAL;
    }
    return PDFCORE_OK;
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}



// ============================================================================
// Epic Phase 7 – read-only semantische Inspection
// ============================================================================

namespace {

QPDFObjectHandle resolve_inheritable(QPDFObjectHandle page, std::string const& key)
{
    QPDFObjectHandle current = page;
    int depth = 0;
    while (!current.isNull() && depth < 64) {
        if (current.hasKey(key)) {
            return current.getKey(key);
        }
        current = current.getKey("/Parent");
        ++depth;
    }
    return QPDFObjectHandle();
}

namespace {
QPDFObjectHandle dict_of(QPDFObjectHandle obj)
{
    if (obj.isStream()) { return obj.getDict(); }
    return obj;
}

} // namespace

bool box_to_doubles(QPDFObjectHandle box, double out[4])
{
    if (box.isNull() || !box.isArray()) { return false; }
    try {
        auto v = box.getArrayAsVector();
        if (v.size() != 4) { return false; }
        for (int i = 0; i < 4; ++i) {
            out[i] = v[static_cast<size_t>(i)].getNumericValue();
        }
        return true;
    } catch (...) {
        return false;
    }
}

void collect_outline_labels(std::vector<QPDFOutlineObjectHelper> kids,
                            std::vector<std::string>& out, int depth)
{
    if (depth > 32) { return; }
    for (auto& k : kids) {
        out.push_back(k.getTitle());
        collect_outline_labels(k.getKids(), out, depth + 1);
    }
}

/// Masterplan Finding 6 – Sammelt alle Einträge eines Names-Trees als
/// (Name, Wert)-Paare in Baumreihenfolge. Ergänzt das reine Zählen, weil der
/// vollständige Snapshot die NAMEN braucht, nicht nur ihre Anzahl.
///
/// Masterplan N25: Ein Knoten wird nur einmal besucht. Ohne Besucht-Set
/// verdoppelt `/Kids [selbst selbst]` die Aufrufe je Ebene – bis Tiefe 32
/// rund 2³³ Aufrufe.
void collect_name_tree_entries(
    QPDFObjectHandle node, int depth,
    std::vector<std::pair<std::string, QPDFObjectHandle>>& out,
    std::set<QPDFObjGen>& visited)
{
    if (node.isNull() || !node.isDictionary() || depth > 32) { return; }
    if (node.isIndirect() && !visited.insert(node.getObjGen()).second) { return; }
    QPDFObjectHandle names = node.getKey("/Names");
    if (names.isArray()) {
        auto v = names.getArrayAsVector();
        for (size_t i = 0; i + 1 < v.size(); i += 2) {
            if (!v[i].isString()) { continue; }
            // Text-Strings können UTF-16BE sein und NUL-Bytes enthalten;
            // die NUL-terminierte Listen-API würde sie abschneiden.
            out.emplace_back(v[i].getUTF8Value(), v[i + 1]);
        }
    }
    QPDFObjectHandle kids = node.getKey("/Kids");
    if (kids.isArray()) {
        for (auto const& kid : kids.getArrayAsVector()) {
            collect_name_tree_entries(kid, depth + 1, out, visited);
        }
    }
}

void collect_name_tree_entries(
    QPDFObjectHandle node, int depth,
    std::vector<std::pair<std::string, QPDFObjectHandle>>& out)
{
    std::set<QPDFObjGen> visited;
    collect_name_tree_entries(node, depth, out, visited);
}

/// Löst ein Destination-Objekt (Array, oder Dict mit /D) auf die 0-basierte
/// Zielseite auf. -1 = unauflösbar.
int destination_page_index(QPDF& qpdf, QPDFObjectHandle dest)
{
    if (dest.isNull()) { return -1; }
    if (dest.isDictionary() && dest.hasKey("/D")) { dest = dest.getKey("/D"); }
    QPDFObjectHandle pageRef = QPDFObjectHandle::newNull();
    if (dest.isArray()) {
        auto v = dest.getArrayAsVector();
        if (!v.empty()) { pageRef = v[0]; }
    } else if (dest.isString() || dest.isName()) {
        std::string name = dest.isName() ? dest.getName() : dest.getStringValue();
        if (!name.empty() && name.front() == '/') { name.erase(name.begin()); }
        QPDFObjectHandle resolved = lookup_named_dest(qpdf, name);
        if (resolved.isDictionary() && resolved.hasKey("/D")) {
            resolved = resolved.getKey("/D");
        }
        if (resolved.isArray()) {
            auto v = resolved.getArrayAsVector();
            if (!v.empty()) { pageRef = v[0]; }
        }
    }
    if (pageRef.isNull()) { return -1; }
    // Direkte Integer-Seitennummer (selten, aber gültig).
    if (pageRef.isInteger()) { return static_cast<int>(pageRef.getNumericValue()); }
    if (!pageRef.isIndirect()) { return -1; }
    QPDFObjGen og = pageRef.getObjGen();
    auto pages = qpdf.getAllPages();
    for (size_t i = 0; i < pages.size(); ++i) {
        if (pages[i].getObjGen() == og) { return static_cast<int>(i); }
    }
    return -1;
}

/// Voll qualifizierter Feldname über die /Parent-Kette (PDF 32000-1, 12.7.3.2).
std::string qualified_field_name(QPDFObjectHandle field)
{
    std::vector<std::string> parts;
    QPDFObjectHandle node = field;
    int guard = 0;
    while (!node.isNull() && node.isDictionary() && guard++ < 32) {
        QPDFObjectHandle t = node.getKey("/T");
        if (t.isString()) { parts.push_back(t.getUTF8Value()); }
        node = node.getKey("/Parent");
    }
    std::string name;
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
        if (!name.empty()) { name += "."; }
        name += *it;
    }
    return name;
}

/// Erbt /FT und /Ff über die /Parent-Kette (Widget-Kinder tragen sie oft nicht).
QPDFObjectHandle inherited_field_key(QPDFObjectHandle field, char const* key)
{
    QPDFObjectHandle node = field;
    int guard = 0;
    while (!node.isNull() && node.isDictionary() && guard++ < 32) {
        QPDFObjectHandle v = node.getKey(key);
        if (!v.isNull()) { return v; }
        node = node.getKey("/Parent");
    }
    return QPDFObjectHandle::newNull();
}

/// Ersetzt Zeichen, die das Zeilenformat der Listen-API zerstören würden.
/// Ohne das könnte ein Feldwert mit „|" oder Zeilenumbruch eine Zeile in
/// zwei zerlegen und der Swift-Parser läse Müll.
std::string sanitize_list_field(std::string s)
{
    for (auto& ch : s) {
        if (ch == '|' || ch == '\n' || ch == '\r') { ch = ' '; }
    }
    return s;
}

/// Serialisiert einen Feldwert deterministisch (String/Name/Zahl/Bool/Array).
/// Masterplan D1: Tiefengrenze – ein Array, das sich selbst enthält, lief
/// vorher bis zum Stapelüberlauf. Echte Feldwerte sind höchstens zwei tief.
///
/// N14 (D1): Zusätzlich ein Pfad-Set gegen Zyklen und eine Längengrenze –
/// ein Array, das dasselbe Unterarray mehrfach enthält, wuchs mit der
/// Tiefengrenze allein auf 2^16 Teilstücke.
static constexpr size_t kFieldValueMaxLength = 64 * 1024;

static void field_value_append(QPDFObjectHandle v, int depth, std::set<QPDFObjGen>& path,
                               std::string& out)
{
    if (v.isNull() || depth > 16 || out.size() > kFieldValueMaxLength) { return; }
    if (v.isString()) { out += v.getUTF8Value(); return; }
    if (v.isName()) {
        std::string n = v.getName();
        if (!n.empty() && n.front() == '/') { n.erase(n.begin()); }
        out += n;
        return;
    }
    if (v.isBool()) { out += v.getBoolValue() ? "true" : "false"; return; }
    if (v.isInteger() || v.isReal()) { out += v.unparse(); return; }
    if (v.isArray()) {
        QPDFObjGen og = v.getObjGen();
        bool indirect = v.isIndirect();
        if (indirect && !path.insert(og).second) { return; }
        int n = v.getArrayNItems();
        for (int i = 0; i < n && out.size() <= kFieldValueMaxLength; ++i) {
            if (i > 0) { out += ","; }
            field_value_append(v.getArrayItem(i), depth + 1, path, out);
        }
        if (indirect) { path.erase(og); }
    }
}

std::string field_value_string(QPDFObjectHandle v)
{
    std::string out;
    std::set<QPDFObjGen> path;
    field_value_append(v, 0, path, out);
    if (out.size() > kFieldValueMaxLength) { out.resize(kFieldValueMaxLength); }
    return out;
}

/// Zählt Einträge eines PDF-Names-Trees (/Names-Arrays: [name, val, name, val…]).
/// Jeder Knoten zählt einmal (Masterplan N25, siehe collect_name_tree_entries).
int count_name_tree_entries(QPDFObjectHandle node, int depth, std::set<QPDFObjGen>& visited)
{
    if (node.isNull() || !node.isDictionary() || depth > 32) { return 0; }
    if (node.isIndirect() && !visited.insert(node.getObjGen()).second) { return 0; }
    int total = 0;
    QPDFObjectHandle names = node.getKey("/Names");
    if (names.isArray()) {
        auto v = names.getArrayAsVector();
        total += static_cast<int>(v.size()) / 2;
    }
    QPDFObjectHandle kids = node.getKey("/Kids");
    if (kids.isArray()) {
        for (auto const& kid : kids.getArrayAsVector()) {
            total += count_name_tree_entries(kid, depth + 1, visited);
        }
    }
    return total;
}

int count_name_tree_entries(QPDFObjectHandle node, int depth)
{
    std::set<QPDFObjGen> visited;
    return count_name_tree_entries(node, depth, visited);
}

} // namespace

int pdfcore_page_info(pdfcore_document_t *doc, int page_index,
                      pdfcore_page_info_t *out)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !out || page_index < 0) { return -1; }
    try {
        QPDFPageDocumentHelper helper(doc->qpdf);
        auto pages = helper.getAllPages();
        if (page_index >= static_cast<int>(pages.size())) { return -1; }
        QPDFPageObjectHelper ph = pages[static_cast<size_t>(page_index)];

        struct pdfcore_page_info info{};
        info.index = page_index;
        if (!box_to_doubles(ph.getMediaBox(), info.media_box)) { return -1; }
        QPDFObjectHandle crop = ph.getCropBox();
        if (!box_to_doubles(crop, info.crop_box)) {
            std::memcpy(info.crop_box, info.media_box, sizeof(info.crop_box));
        }

        // /Rotate inkl. Vererbung über die /Parent-Kette.
        info.rotation = 0;
        QPDFObjectHandle rot = resolve_inheritable(ph, "/Rotate");
        if (!rot.isNull() && rot.isInteger()) {
            int r = static_cast<int>(rot.getNumericValue());
            r %= 360;
            if (r < 0) { r += 360; }
            info.rotation = r;
        }
        *out = info;
        return 0;
    } catch (...) {
        return -1;
    }
    PDFCORE_GUARD_END(-1)
}

int pdfcore_annotation_counts(pdfcore_document_t *doc,
                              int *total, int *links, int *widgets)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return -1; }
    try {
        int t = 0, l = 0, w = 0;
        for (auto const& ph : doc->qpdf.getAllPages()) {
            QPDFObjectHandle annots = ph.getKey("/Annots");
            if (!annots.isArray()) { continue; }
            for (auto const& a : annots.getArrayAsVector()) {
                if (a.isNull() || !a.isDictionary()) { continue; }
                ++t;
                QPDFObjectHandle st = a.getKey("/Subtype");
                if (st.isName()) {
                    std::string n = st.getName();
                    if (n == "/Link") { ++l; }
                    else if (n == "/Widget") { ++w; }
                }
            }
        }
        if (total) { *total = t; }
        if (links) { *links = l; }
        if (widgets) { *widgets = w; }
        return 0;
    } catch (...) {
        return -1;
    }
    PDFCORE_GUARD_END(-1)
}

int pdfcore_page_annotation_counts(pdfcore_document_t *doc, int page_index,
                                   int *total, int *links, int *widgets)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || page_index < 0) { return -1; }
    try {
        auto pages = doc->qpdf.getAllPages();
        if (page_index >= static_cast<int>(pages.size())) { return -1; }
        int t = 0, l = 0, w = 0;
        QPDFObjectHandle annots =
            pages[static_cast<size_t>(page_index)].getKey("/Annots");
        if (annots.isArray()) {
            for (auto const& a : annots.getArrayAsVector()) {
                if (a.isNull() || !a.isDictionary()) { continue; }
                ++t;
                QPDFObjectHandle st = a.getKey("/Subtype");
                if (!st.isName()) { continue; }
                if (st.getName() == "/Link") { ++l; }
                else if (st.getName() == "/Widget") { ++w; }
            }
        }
        if (total) { *total = t; }
        if (links) { *links = l; }
        if (widgets) { *widgets = w; }
        return 0;
    } catch (...) {
        return -1;
    }
    PDFCORE_GUARD_END(-1)
}

// ============================================================================
// Epic Phase 21 – Bild-XObject-Inspektion (Helpers)
// ============================================================================

namespace {

struct ImagePlacement {
    int pageIndex;
    std::string name;
    double w = 0, h = 0;
    int bpc = 0;
    std::string cs;
    std::string filters;
    bool smask = false;
    int mask = 0;   // 0 keine, 1 Schablone, 2 Farbschlüssel
    bool imageMask = false;
    std::string decodeArray;
    long long rawLength = -1;
    QPDFObjGen objGen{};
    double placedW = 0;   // Platzierung in pt (aus cm/Do-Scan, Phase 23b)
    double placedH = 0;
    bool offPage = false; // erreicht über Muster, Annotation oder Maskengruppe
};

std::string strip_slash(std::string s)
{
    if (!s.empty() && s.front() == '/') { s.erase(s.begin()); }
    return s;
}

/// Masterplan D1: `ancestors` hält die Formen auf dem aktuellen Pfad. Eine
/// Form, die sich (über Umwege) selbst enthält, wird nicht erneut betreten –
/// vorher verzweigte so ein Zyklus bis zur Tiefe 16 exponentiell. Dieselbe
/// Form an zwei Stellen bleibt zweimal gezählt wie bisher.
/// N14 (D1): Eine Form, die an mehreren Stellen steht (A enthält B zweimal,
/// B enthält C zweimal …), wurde je Pfad neu durchlaufen – bis Tiefe 16 also
/// 2^16-mal. `memo` hält die Platzierungen einer schon durchlaufenen Form;
/// wiederholte Vorkommen übernehmen sie, die Zählung bleibt wie bisher.
/// `kMaxPlacements` begrenzt die Ausgabe einer präparierten Datei.
static constexpr size_t kMaxPlacements = 100000;

void walk_resources(QPDFObjectHandle res, int pageIdx, int depth,
                    std::vector<ImagePlacement>& out,
                    std::set<QPDFObjGen>& ancestors,
                    std::map<QPDFObjGen, std::vector<ImagePlacement>>& memo)
{
    if (res.isNull() || !res.isDictionary() || depth > 16) { return; }
    if (out.size() >= kMaxPlacements) { return; }
    QPDFObjectHandle resDict = dict_of(res);
    QPDFObjectHandle xobjs = resDict.getKey("/XObject");
    if (xobjs.isNull() || !xobjs.isDictionary()) { return; }
    for (auto const& key : xobjs.getKeys()) {
        QPDFObjectHandle xo = xobjs.getKey(key);
        if (xo.isNull()) { continue; }
        QPDFObjectHandle st = dict_of(xo).getKey("/Subtype");
        if (!st.isName()) { continue; }
        std::string subtype = st.getName();
        if (subtype == "/Image") {
            ImagePlacement p;
            p.pageIndex = pageIdx;
            p.name = key;
            p.w = dict_of(xo).getKey("/Width").getNumericValue();
            p.h = dict_of(xo).getKey("/Height").getNumericValue();
            p.bpc = static_cast<int>(
                dict_of(xo).getKey("/BitsPerComponent").getNumericValue());
            QPDFObjectHandle cso = dict_of(xo).getKey("/ColorSpace");
            if (cso.isName()) {
                p.cs = strip_slash(cso.getName());
            } else if (cso.isArray()) {
                auto av = cso.getArrayAsVector();
                if (!av.empty() && av[0].isName()) {
                    // Bei ICCBased die Komponentenzahl anhängen: Sie steht im
                    // Profil (/N) und entscheidet, ob sich das Bild überhaupt
                    // aufbauen lässt. Ohne sie war ICCBased pauschal
                    // ausgeschlossen – 11,5 MB im Korpus.
                    p.cs = describe_color_space(cso);
                    // Indexed trägt zusätzlich seinen Basisfarbraum: Er sagt,
                    // was beim Auflösen der Palette herauskommt. Eine /Matte
                    // der Maske nennt Werte im Farbraum des Basisbildes und
                    // passte danach nicht mehr – dann fehlt die Basis, und das
                    // Bild bleibt unangetastet.
                    QPDFObjectHandle maskOfImage = dict_of(xo).getKey("/SMask");
                    bool matted = maskOfImage.isStream()
                        && maskOfImage.getDict().hasKey("/Matte");
                    if (av[0].getName() == "/Indexed" && av.size() >= 4) {
                        p.cs = matted ? "Indexed"
                                      : "Indexed>" + describe_color_space(av[1]);
                    }
                }
            }
            QPDFObjectHandle f = dict_of(xo).getKey("/Filter");
            if (f.isName()) {
                p.filters = strip_slash(f.getName());
            } else if (f.isArray()) {
                auto fv = f.getArrayAsVector();
                for (size_t fi = 0; fi < fv.size(); ++fi) {
                    if (fi) { p.filters += "+"; }
                    p.filters += strip_slash(fv[fi].getName());
                }
            }
            QPDFObjectHandle xd = dict_of(xo);
            p.smask = xd.hasKey("/SMask");
            // 0 = keine, 1 = Schablone (Stream), 2 = Farbschlüssel (Array).
            //
            // Die Unterscheidung zählt: Eine Schablone wird auf das Bild
            // skaliert und ist unproblematisch. Ein Farbschlüssel benennt
            // Farbwerte im Original und überlebt keine verlustbehaftete
            // Neukodierung.
            {
                QPDFObjectHandle mk = xd.getKey("/Mask");
                p.mask = mk.isNull() ? 0 : (mk.isArray() ? 2 : 1);
            }
            QPDFObjectHandle im = xd.getKey("/ImageMask");
            p.imageMask = im.isBool() && im.getBoolValue();
            // Die WERTE, nicht nur ihr Vorhandensein: Wer das Bild neu
            // kodieren will, muss die Abbildung anwenden können.
            {
                QPDFObjectHandle dec = xd.getKey("/Decode");
                p.decodeArray.clear();
                if (dec.isArray()) {
                    int n = dec.getArrayNItems();
                    for (int i = 0; i < n; ++i) {
                        QPDFObjectHandle v = dec.getArrayItem(i);
                        if (!(v.isInteger() || v.isReal())) { p.decodeArray.clear(); break; }
                        char buf[32];
                        std::snprintf(buf, sizeof(buf), "%.4f", v.getNumericValue());
                        if (!p.decodeArray.empty()) { p.decodeArray += ","; }
                        p.decodeArray += buf;
                    }
                }
            }
            QPDFObjectHandle len = xd.getKey("/Length");
            if (len.isInteger()) {
                p.rawLength = static_cast<long long>(len.getNumericValue());
            }
            p.objGen = xo.getObjGen();
            out.push_back(p);
        } else if (subtype == "/Form") {
            // dict_of: Form-XObjects sind STREAMS – getKey direkt auf dem
            // Stream liefert in qpdf 12 null (Warnung „operation for
            // dictionary attempted on object of type stream"). Ohne dict_of
            // wurden Bilder in (verschachtelten) Formen nie gefunden.
            QPDFObjGen form = xo.getObjGen();
            if (!xo.isIndirect()) {
                walk_resources(dict_of(xo).getKey("/Resources"), pageIdx, depth + 1, out,
                               ancestors, memo);
                continue;
            }
            auto cached = memo.find(form);
            if (cached != memo.end()) {
                for (auto const& placement : cached->second) {
                    if (out.size() >= kMaxPlacements) { break; }
                    out.push_back(placement);
                }
                continue;
            }
            if (!ancestors.insert(form).second) { continue; }
            std::vector<ImagePlacement> inner;
            walk_resources(dict_of(xo).getKey("/Resources"), pageIdx, depth + 1, inner,
                           ancestors, memo);
            ancestors.erase(form);
            for (auto const& placement : inner) {
                if (out.size() >= kMaxPlacements) { break; }
                out.push_back(placement);
            }
            memo.emplace(form, std::move(inner));
        }
        if (out.size() >= kMaxPlacements) { return; }
    }
}

void walk_resources(QPDFObjectHandle res, int pageIdx, int depth,
                    std::vector<ImagePlacement>& out)
{
    std::set<QPDFObjGen> ancestors;
    std::map<QPDFObjGen, std::vector<ImagePlacement>> memo;
    walk_resources(res, pageIdx, depth, out, ancestors, memo);
}

// ============================================================================
// Phase 23c – Form-XObject-Ressourcen (Platzierungsgeometrie in Formen)
// ============================================================================

/// Eine Ressourcen-Beziehung innerhalb einer Form: die Form selbst (mit
/// Eltern und /Matrix-Skalierung) oder ein /Image-Eintrag in ihrer Map.
struct FormResourceEntry {
    int pageIndex;
    QPDFObjGen form;     // Form, deren /Resources den Eintrag trägt
    QPDFObjGen parent;   // Eltern-Form (-1|-1 = direkt in den Seiten-Resources)
    double matrixSX = 1, matrixSY = 1;   // Spaltennormen der /Matrix
    std::string name;
    QPDFObjGen target;
    bool isImage;
};

/// Sammelt je Seite alle errebbaren Form-XObjects samt ihrer direkten
/// /Image-Einträge. Struktur wie walk_resources (dict_of für Stream-Dicts,
/// Tiefe begrenzt); zusätzlich: Zykeln/Doppelbesuche über ein ObjGen-Set
/// (Erster Fund gewinnt) und ein Budget von 64 Formen je Seite.
void collect_form_resources(QPDFObjectHandle res, int pageIdx,
                            QPDFObjGen parentForm,
                            std::set<QPDFObjGen>& visited,
                            std::vector<FormResourceEntry>& out)
{
    if (res.isNull() || !res.isDictionary()) { return; }
    QPDFObjectHandle resDict = dict_of(res);
    QPDFObjectHandle xobjs = resDict.getKey("/XObject");
    if (xobjs.isNull() || !xobjs.isDictionary()) { return; }
    for (auto const& key : xobjs.getKeys()) {
        QPDFObjectHandle xo = xobjs.getKey(key);
        if (xo.isNull()) { continue; }
        QPDFObjectHandle st = dict_of(xo).getKey("/Subtype");
        if (!st.isName() || st.getName() != "/Form") { continue; }
        QPDFObjGen og = xo.getObjGen();
        if (visited.count(og)) { continue; }
        if (visited.size() >= 64) { return; }
        visited.insert(og);

        // /Matrix der Form: Sie bildet das Einheitsquadrat in den Raum des
        // Eltern-Contents ab. Für die Platzierungskette genügen die
        // Spaltennormen – exakt bei achsenparallelen Matrizen (der Regelfall).
        double sx = 1, sy = 1;
        QPDFObjectHandle m = dict_of(xo).getKey("/Matrix");
        if (m.isArray() && m.getArrayNItems() == 6) {
            double v[6] = {1, 0, 0, 1, 0, 0};
            bool ok = true;
            for (int i = 0; i < 6; ++i) {
                QPDFObjectHandle item = m.getArrayItem(i);
                if (item.isInteger() || item.isReal()) {
                    v[i] = item.getNumericValue();
                } else { ok = false; break; }
            }
            if (ok) {
                sx = std::sqrt(v[0] * v[0] + v[1] * v[1]);
                sy = std::sqrt(v[2] * v[2] + v[3] * v[3]);
            }
        }

        // Die Form selbst: Name gilt es im ELTERN-Content zu finden, wenn
        // deren Scan läuft – die Kettenskala kommt von dort.
        FormResourceEntry self;
        self.pageIndex = pageIdx;
        self.form = og;
        self.parent = parentForm;
        self.matrixSX = sx;
        self.matrixSY = sy;
        self.name = key;
        self.target = og;
        self.isImage = false;
        out.push_back(self);

        // Direkte Bilder der Form; verschachtelte Formen per Rekursion.
        QPDFObjectHandle own = dict_of(xo).getKey("/Resources");
        if (own.isNull() || !own.isDictionary()) { continue; }
        QPDFObjectHandle kidXobjs = dict_of(own).getKey("/XObject");
        if (!kidXobjs.isNull() && kidXobjs.isDictionary()) {
            for (auto const& kidKey : kidXobjs.getKeys()) {
                QPDFObjectHandle kid = kidXobjs.getKey(kidKey);
                if (kid.isNull()) { continue; }
                QPDFObjectHandle kidSt = dict_of(kid).getKey("/Subtype");
                if (!kidSt.isName() || kidSt.getName() != "/Image") { continue; }
                FormResourceEntry e;
                e.pageIndex = pageIdx;
                e.form = og;
                e.parent = parentForm;
                e.matrixSX = sx;
                e.matrixSY = sy;
                e.name = kidKey;
                e.target = kid.getObjGen();
                e.isImage = true;
                out.push_back(e);
            }
        }
        collect_form_resources(own, pageIdx, og, visited, out);
    }
}

// ============================================================================
// Bilder außerhalb des XObject-Baums der Seite
// ============================================================================

/// Eine Kante im Zeichengraphen einer Seite: Wer (parent) zeichnet was
/// (target), und mit welcher eigenen Matrix. Die Bilder hinter tiling Patterns,
/// Annotations-Appearances und Soft-Mask-Gruppen sieht walk_resources nicht.
/// Die Geometrie entsteht wie bei den Formen im Swift-Scan der Content-Bytes
/// (siehe `offPagePlacements`); hier steht nur die Struktur.
struct PaintEdge {
    QPDFObjGen parent;   // -1|-1 = die Seite selbst
    char const* kind;    // image, form, pattern, softmask, annot
    std::string name;    // Name in der Map des Eltern-Contents (annot: leer)
    QPDFObjGen target;
    bool hasMatrix = false;   // false = Geometrie nicht verlässlich bestimmbar
    double m[6] = {1, 0, 0, 1, 0, 0};
};

bool read_numbers(QPDFObjectHandle const& arr, int n, double* out)
{
    if (!arr.isArray() || arr.getArrayNItems() != n) { return false; }
    for (int i = 0; i < n; ++i) {
        QPDFObjectHandle item = arr.getArrayItem(i);
        if (!(item.isInteger() || item.isReal())) { return false; }
        out[i] = item.getNumericValue();
        if (!std::isfinite(out[i])) { return false; }
    }
    return true;
}

/// /Matrix eines Streams: fehlt sie, gilt die Einheitsmatrix. Eine kaputte oder
/// singuläre Matrix heißt „unbekannt“ – raten würde das Bild verschwimmen lassen.
bool stream_matrix(QPDFObjectHandle const& dict, double* m)
{
    QPDFObjectHandle matrix = dict.getKey("/Matrix");
    if (matrix.isNull()) {
        m[0] = 1; m[1] = 0; m[2] = 0; m[3] = 1; m[4] = 0; m[5] = 0;
        return true;
    }
    if (!read_numbers(matrix, 6, m)) { return false; }
    return std::fabs(m[0] * m[3] - m[1] * m[2]) > 1e-12;
}

/// Musterzelle: /XStep und /YStep ändern die Größe des Motivs nicht, sie
/// wiederholen es nur. Fehlen sie oder sind 0, ist das Muster aber nicht
/// wohldefiniert, und die Matrix allein sagt nichts mehr aus.
bool pattern_matrix(QPDFObjectHandle const& dict, double* m)
{
    double bbox[4];
    if (!read_numbers(dict.getKey("/BBox"), 4, bbox)
        || bbox[0] == bbox[2] || bbox[1] == bbox[3]) { return false; }
    QPDFObjectHandle xs = dict.getKey("/XStep");
    QPDFObjectHandle ys = dict.getKey("/YStep");
    if (!(xs.isInteger() || xs.isReal()) || !(ys.isInteger() || ys.isReal())
        || xs.getNumericValue() == 0 || ys.getNumericValue() == 0) { return false; }
    return stream_matrix(dict, m);
}

/// PDF 32000-1, 12.5.5, Algorithmus 8.1: AA = /Matrix × A, wobei A die mit
/// /Matrix transformierte /BBox auf /Rect abbildet. NoZoom (Bit 4) entkoppelt
/// die Größe von der Seite: dort gibt es keine verlässliche Platzierung.
bool annotation_matrix(QPDFObjectHandle const& annot, QPDFObjectHandle const& dict,
                       double* out)
{
    QPDFObjectHandle flags = annot.getKey("/F");
    if (flags.isInteger() && (flags.getIntValue() & 8)) { return false; }
    double rect[4], bbox[4], m[6];
    if (!read_numbers(annot.getKey("/Rect"), 4, rect)
        || !read_numbers(dict.getKey("/BBox"), 4, bbox)
        || !stream_matrix(dict, m)) { return false; }
    double const cornersX[4] = {bbox[0], bbox[2], bbox[2], bbox[0]};
    double const cornersY[4] = {bbox[1], bbox[1], bbox[3], bbox[3]};
    double minX = 0, maxX = 0, minY = 0, maxY = 0;
    for (int i = 0; i < 4; ++i) {
        double x = cornersX[i] * m[0] + cornersY[i] * m[2] + m[4];
        double y = cornersX[i] * m[1] + cornersY[i] * m[3] + m[5];
        minX = i ? std::min(minX, x) : x;
        maxX = i ? std::max(maxX, x) : x;
        minY = i ? std::min(minY, y) : y;
        maxY = i ? std::max(maxY, y) : y;
    }
    double const rx0 = std::min(rect[0], rect[2]), rx1 = std::max(rect[0], rect[2]);
    double const ry0 = std::min(rect[1], rect[3]), ry1 = std::max(rect[1], rect[3]);
    if (maxX - minX <= 0 || maxY - minY <= 0 || rx1 - rx0 <= 0 || ry1 - ry0 <= 0) {
        return false;
    }
    double const sx = (rx1 - rx0) / (maxX - minX);
    double const sy = (ry1 - ry0) / (maxY - minY);
    double const tx = rx0 - minX * sx;
    double const ty = ry0 - minY * sy;
    out[0] = m[0] * sx; out[1] = m[1] * sy;
    out[2] = m[2] * sx; out[3] = m[3] * sy;
    out[4] = m[4] * sx + tx; out[5] = m[5] * sy + ty;
    return true;
}

/// Zeichengraph einer Seite, je Container höchstens einmal abgestiegen
/// (Zykeln), mit demselben Budget wie collect_form_resources.
struct PaintGraph {
    std::vector<PaintEdge> edges;
    /// /Resources der Container, ab denen Bilder nicht mehr im XObject-Baum
    /// der Seite liegen. walk_resources holt von dort die Bild-Zeilen.
    std::vector<QPDFObjectHandle> offPageRoots;
    std::set<QPDFObjGen> visited;
};

void collect_paint_edges(QPDFObjectHandle res, QPDFObjGen parent, PaintGraph& g);

void descend_paint_edges(QPDFObjectHandle const& stream, bool offPage, PaintGraph& g)
{
    QPDFObjGen og = stream.getObjGen();
    if (g.visited.count(og) || g.visited.size() >= 64) { return; }
    g.visited.insert(og);
    QPDFObjectHandle own = dict_of(stream).getKey("/Resources");
    if (offPage && own.isDictionary()) { g.offPageRoots.push_back(own); }
    collect_paint_edges(own, og, g);
}

void collect_paint_edges(QPDFObjectHandle res, QPDFObjGen parent, PaintGraph& g)
{
    if (res.isNull() || !res.isDictionary()) { return; }
    QPDFObjectHandle xobjs = res.getKey("/XObject");
    if (xobjs.isDictionary()) {
        for (auto const& key : xobjs.getKeys()) {
            QPDFObjectHandle xo = xobjs.getKey(key);
            if (!xo.isStream()) { continue; }
            QPDFObjectHandle dict = dict_of(xo);
            QPDFObjectHandle st = dict.getKey("/Subtype");
            if (!st.isName()) { continue; }
            PaintEdge e;
            e.parent = parent;
            e.name = key;
            e.target = xo.getObjGen();
            if (st.getName() == "/Image") {
                e.kind = "image";
                e.hasMatrix = true;
                g.edges.push_back(e);
            } else if (st.getName() == "/Form") {
                e.kind = "form";
                e.hasMatrix = stream_matrix(dict, e.m);
                g.edges.push_back(e);
                descend_paint_edges(xo, false, g);
            }
        }
    }
    QPDFObjectHandle patterns = res.getKey("/Pattern");
    if (patterns.isDictionary()) {
        for (auto const& key : patterns.getKeys()) {
            QPDFObjectHandle pat = patterns.getKey(key);
            if (!pat.isStream()) { continue; }   // Shading-Muster: Dictionary
            QPDFObjectHandle dict = dict_of(pat);
            QPDFObjectHandle type = dict.getKey("/PatternType");
            if (!type.isInteger() || type.getIntValue() != 1) { continue; }
            PaintEdge e;
            e.parent = parent;
            e.kind = "pattern";
            e.name = key;
            e.target = pat.getObjGen();
            e.hasMatrix = pattern_matrix(dict, e.m);
            g.edges.push_back(e);
            descend_paint_edges(pat, true, g);
        }
    }
    QPDFObjectHandle states = res.getKey("/ExtGState");
    if (states.isDictionary()) {
        for (auto const& key : states.getKeys()) {
            QPDFObjectHandle state = states.getKey(key);
            if (!state.isDictionary()) { continue; }
            QPDFObjectHandle smask = state.getKey("/SMask");
            if (!smask.isDictionary()) { continue; }
            QPDFObjectHandle group = smask.getKey("/G");
            if (!group.isStream()) { continue; }
            PaintEdge e;
            e.parent = parent;
            e.kind = "softmask";
            e.name = key;
            e.target = group.getObjGen();
            e.hasMatrix = stream_matrix(dict_of(group), e.m);
            g.edges.push_back(e);
            descend_paint_edges(group, true, g);
        }
    }
}

/// Annotations-Appearances, und zwar NUR, was beim Rendern gezeichnet wird:
/// /AP /N (bei Zustands-Dictionaries der aktive Zustand /AS), keine versteckte
/// Annotation. Alles andere sieht kein Rendervergleich – es bleibt unverändert.
void collect_annotation_edges(QPDFObjectHandle const& page, PaintGraph& g)
{
    QPDFObjectHandle annots = page.getKey("/Annots");
    if (!annots.isArray()) { return; }
    for (auto const& annot : annots.getArrayAsVector()) {
        if (!annot.isDictionary()) { continue; }
        QPDFObjectHandle flags = annot.getKey("/F");
        if (flags.isInteger() && (flags.getIntValue() & (2 | 32))) { continue; }
        QPDFObjectHandle ap = annot.getKey("/AP");
        if (!ap.isDictionary()) { continue; }
        QPDFObjectHandle appearance = ap.getKey("/N");
        if (appearance.isDictionary()) {
            QPDFObjectHandle state = annot.getKey("/AS");
            if (!state.isName()) { continue; }
            appearance = appearance.getKey(state.getName());
        }
        if (!appearance.isStream()) { continue; }
        PaintEdge e;
        e.parent = QPDFObjGen(-1, -1);
        e.kind = "annot";
        e.target = appearance.getObjGen();
        e.hasMatrix = annotation_matrix(annot, dict_of(appearance), e.m);
        g.edges.push_back(e);
        descend_paint_edges(appearance, true, g);
    }
}

PaintGraph paint_graph_of_page(QPDFObjectHandle const& page)
{
    PaintGraph g;
    collect_paint_edges(resolve_inheritable(page, "/Resources"),
                        QPDFObjGen(-1, -1), g);
    collect_annotation_edges(page, g);
    return g;
}

/// Bild-Zeilen hinter den Containern des Graphen, je Objekt eine.
void append_off_page_images(PaintGraph const& g, int pageIdx,
                            std::vector<ImagePlacement>& out)
{
    std::set<QPDFObjGen> seen;
    for (auto const& root : g.offPageRoots) {
        std::vector<ImagePlacement> found;
        walk_resources(root, pageIdx, 0, found);
        for (auto& p : found) {
            if (!seen.insert(p.objGen).second) { continue; }
            p.offPage = true;
            out.push_back(p);
        }
    }
}

} // namespace

// ============================================================================
// Epic Phase 23b – cm/Do-Scan über dekodierte Content-Bytes
// ============================================================================

static std::vector<std::string> const& ensure_list(pdfcore_document_t& doc, int list_id)
{
    auto it = doc.stringLists.find(list_id);
    if (it != doc.stringLists.end()) { return it->second; }

    // Listen lesen nur; viele Links lösen dieselben Ziele auf (N25).
    NamedDestScope destScope(doc.qpdf);
    std::vector<std::string> list;
    if (list_id == PDFCORE_LIST_LINKS) {
        for (auto const& ph : doc.qpdf.getAllPages()) {
            QPDFObjectHandle annots = ph.getKey("/Annots");
            if (!annots.isArray()) { continue; }
            for (auto const& a : annots.getArrayAsVector()) {
                if (a.isNull() || !a.isDictionary()) { continue; }
                QPDFObjectHandle action = a.getKey("/A");
                if (!action.isNull() && action.isDictionary()
                    && action.getKey("/S").isName()
                    && action.getKey("/S").getName() == "/URI"
                    && action.getKey("/URI").isString()) {
                    list.push_back(action.getKey("/URI").getUTF8Value());
                }
            }
        }
    } else if (list_id == PDFCORE_LIST_PAGE_LABELS) {
        QPDFObjectHandle pl = doc.qpdf.getRoot().getKey("/PageLabels");
        if (!pl.isNull() && pl.isDictionary()) {
            QPDFObjectHandle nums = pl.getKey("/Nums");
            if (nums.isArray()) {
                auto v = nums.getArrayAsVector();
                for (size_t i = 0; i + 1 < v.size(); i += 2) {
                    int start = static_cast<int>(v[i].getNumericValue());
                    QPDFObjectHandle def = v[i + 1];
                    std::string style, prefix, first;
                    if (def.isDictionary()) {
                        QPDFObjectHandle sObj = def.getKey("/S");
                        if (sObj.isName()) {
                            style = sObj.getName();
                            if (!style.empty() && style.front() == '/') {
                                style.erase(style.begin());
                            }
                        }
                        QPDFObjectHandle pObj = def.getKey("/P");
                        if (pObj.isString()) { prefix = pObj.getUTF8Value(); }
                        QPDFObjectHandle stObj = def.getKey("/St");
                        if (stObj.isInteger()) {
                            first = std::to_string(
                                static_cast<int>(stObj.getNumericValue()));
                        }
                    }
                    list.push_back(std::to_string(start) + "|" + style + "|" +
                                   prefix + "|" + first);
                }
            }
        }
    } else if (list_id == PDFCORE_LIST_IMAGES) {
        auto pages = doc.qpdf.getAllPages();
        std::vector<ImagePlacement> placements;
        int pi = 0;
        for (auto const& pg : pages) {
            walk_resources(
                resolve_inheritable(pg, "/Resources"), pi, 0, placements);
            append_off_page_images(paint_graph_of_page(pg), pi, placements);
            ++pi;
        }
        std::map<QPDFObjGen, std::set<int>> byObj;
        for (auto const& pl : placements) {
            byObj[pl.objGen].insert(pl.pageIndex);
        }
        for (auto const& pl : placements) {
            bool shared = byObj[pl.objGen].size() > 1;
            std::string cs = pl.cs.empty() ? "None" : pl.cs;
            list.push_back(std::to_string(pl.pageIndex) + "|" + pl.name + "|" +
                std::to_string(static_cast<int>(pl.w)) + "|" +
                std::to_string(static_cast<int>(pl.h)) + "|" +
                std::to_string(pl.bpc) + "|" + cs + "|" + pl.filters + "|" +
                (pl.smask ? "1" : "0") + "|" + (shared ? "1" : "0") + "|" +
                std::to_string(static_cast<int>(pl.placedW)) + "|" +
                std::to_string(static_cast<int>(pl.placedH)) + "|" +
                std::to_string(pl.objGen.getObj()) + "|" +
                std::to_string(pl.objGen.getGen()) + "|" +
                std::to_string(pl.mask) + "|" +
                (pl.imageMask ? "1" : "0") + "|" +
                (pl.decodeArray.empty() ? "-" : pl.decodeArray) + "|" +
                std::to_string(pl.rawLength) + "|" +
                (pl.offPage ? "1" : "0"));
        }
    } else if (list_id == PDFCORE_LIST_PAINT_EDGES) {
        auto pages = doc.qpdf.getAllPages();
        int pi = 0;
        for (auto const& pg : pages) {
            PaintGraph g = paint_graph_of_page(pg);
            std::vector<ImagePlacement> offPage;
            append_off_page_images(g, pi, offPage);
            // Nur Seiten mit solchen Bildern: Der Swift-Scan kostet je Seite.
            if (!offPage.empty()) {
                for (auto const& e : g.edges) {
                    std::string matrix = "-";
                    if (e.hasMatrix) {
                        char buf[192];
                        std::snprintf(buf, sizeof(buf), "%.9g,%.9g,%.9g,%.9g,%.9g,%.9g",
                                      e.m[0], e.m[1], e.m[2], e.m[3], e.m[4], e.m[5]);
                        matrix = buf;
                    }
                    list.push_back(std::to_string(pi) + "|" +
                        std::to_string(e.parent.getObj()) + "|" +
                        std::to_string(e.parent.getGen()) + "|" +
                        e.kind + "|" +
                        sanitize_list_field(strip_slash(e.name)) + "|" +
                        std::to_string(e.target.getObj()) + "|" +
                        std::to_string(e.target.getGen()) + "|" +
                        matrix);
                }
            }
            ++pi;
        }
    } else if (list_id == PDFCORE_LIST_FORM_RESOURCES) {
        auto pages = doc.qpdf.getAllPages();
        int pi = 0;
        for (auto const& pg : pages) {
            std::vector<FormResourceEntry> entries;
            std::set<QPDFObjGen> visitedForms;
            collect_form_resources(resolve_inheritable(pg, "/Resources"),
                                   pi, QPDFObjGen(-1, -1),
                                   visitedForms, entries);

            // Formen ohne Bild im Teilbaum tragen nichts zur
            // Platzierungsgeometrie bei und fallen weg. Direkte Bilder
            // markieren, die Markierung läuft die Elternkette hinauf. Die
            // Elternzeiger bilden je Seite einen Wald (jede Form wird nur
            // EINMAL besucht), die rekursive Auswertung ist memoisiert.
            std::map<QPDFObjGen, bool> hasDirectImage;
            std::map<QPDFObjGen, std::vector<QPDFObjGen>> childrenOf;
            for (auto const& e : entries) {
                if (e.isImage) { hasDirectImage[e.form] = true; }
                else { childrenOf[e.parent].push_back(e.form); }
            }
            std::map<QPDFObjGen, bool> marked;
            std::function<bool(QPDFObjGen)> hasImageInSubtree =
                [&](QPDFObjGen f) -> bool {
                auto it = marked.find(f);
                if (it != marked.end()) { return it->second; }
                bool r = hasDirectImage[f];
                for (auto const& c : childrenOf[f]) {
                    if (hasImageInSubtree(c)) { r = true; }
                }
                marked[f] = r;
                return r;
            };

            for (auto const& e : entries) {
                if (!hasImageInSubtree(e.form)) { continue; }
                char scale[2][32];
                std::snprintf(scale[0], sizeof(scale[0]), "%.4f", e.matrixSX);
                std::snprintf(scale[1], sizeof(scale[1]), "%.4f", e.matrixSY);
                list.push_back(std::to_string(e.pageIndex) + "|" +
                    std::to_string(e.form.getObj()) + "|" +
                    std::to_string(e.form.getGen()) + "|" +
                    std::to_string(e.parent.getObj()) + "|" +
                    std::to_string(e.parent.getGen()) + "|" +
                    scale[0] + "|" + scale[1] + "|" +
                    sanitize_list_field(strip_slash(e.name)) + "|" +
                    std::to_string(e.target.getObj()) + "|" +
                    std::to_string(e.target.getGen()) + "|" +
                    (e.isImage ? "1" : "0"));
            }
            ++pi;
        }
    } else if (list_id == PDFCORE_LIST_NAMED_DESTS) {
        // /Names→/Dests (Name Tree) + Legacy /Dests-Dict im Katalog.
        QPDFObjectHandle catalog = doc.qpdf.getRoot();
        std::vector<std::pair<std::string, QPDFObjectHandle>> entries;
        QPDFObjectHandle namesDict = catalog.getKey("/Names");
        if (!namesDict.isNull() && namesDict.isDictionary()) {
            collect_name_tree_entries(namesDict.getKey("/Dests"), 0, entries);
        }
        QPDFObjectHandle oldDests = catalog.getKey("/Dests");
        if (!oldDests.isNull() && oldDests.isDictionary()) {
            for (auto const& key : oldDests.getKeys()) {
                std::string n = key;
                if (!n.empty() && n.front() == '/') { n.erase(n.begin()); }
                entries.emplace_back(n, oldDests.getKey(key));
            }
        }
        // Deterministisch: nach Namen sortieren (Name-Tree-Reihenfolge ist
        // writer-abhängig, der Snapshot darf das nicht sein).
        std::sort(entries.begin(), entries.end(),
                  [](auto const& a, auto const& b) { return a.first < b.first; });
        for (auto const& e : entries) {
            list.push_back(sanitize_list_field(e.first) + "|" +
                std::to_string(destination_page_index(doc.qpdf, e.second)));
        }
    } else if (list_id == PDFCORE_LIST_ATTACHMENTS) {
        QPDFObjectHandle catalog = doc.qpdf.getRoot();
        QPDFObjectHandle namesDict = catalog.getKey("/Names");
        std::vector<std::pair<std::string, QPDFObjectHandle>> entries;
        if (!namesDict.isNull() && namesDict.isDictionary()) {
            collect_name_tree_entries(namesDict.getKey("/EmbeddedFiles"), 0, entries);
        }
        std::sort(entries.begin(), entries.end(),
                  [](auto const& a, auto const& b) { return a.first < b.first; });
        for (auto const& e : entries) {
            long long size = -1;
            std::string checksum = "-";
            QPDFObjectHandle spec = e.second;
            if (!spec.isNull() && spec.isDictionary()) {
                QPDFObjectHandle ef = spec.getKey("/EF");
                if (!ef.isNull() && ef.isDictionary()) {
                    QPDFObjectHandle f = ef.getKey("/F");
                    if (f.isNull()) { f = ef.getKey("/UF"); }
                    if (!f.isNull()) {
                        // Der INHALT zählt, nicht seine Speicherform.
                        //
                        // Zuvor stand hier `/Params /Size`, ersatzweise
                        // `/Length` – also die Länge des KOMPRIMIERTEN
                        // Streams. Die ändert sich, sobald qpdf den Stream
                        // nachpackt, ohne dass ein Byte des Anhangs anders
                        // wäre. Über den Korpus erzeugte das 120 Fehlschläge
                        // auf 24 einwandfreien Dokumenten: „3968 Bytes →
                        // 3773 Bytes" bei bitgleichem Inhalt.
                        //
                        // Gelesen wird deshalb der dekodierte Strom. Dazu
                        // eine Prüfsumme: Gleiche Länge bei anderem Inhalt
                        // wäre sonst unsichtbar.
                        if (f.isStream()) {
                            Pl_Buffer buf("attachment");
                            Pl_Limit buf_limit("decode-limit", &buf, pdfcore_decode_limit(f));
                            bool attempted = false;
                            if (f.pipeStreamData(&buf_limit, &attempted, 0, qpdf_dl_all,
                                                 true, false)) {
                                std::unique_ptr<Buffer> b(buf.getBuffer());
                                if (b) {
                                    size = static_cast<long long>(b->getSize());
                                    // FNV-1a, 64 Bit – klein, ohne Abhängigkeit,
                                    // und für „hat sich etwas geändert" genug.
                                    unsigned long long h = 1469598103934665603ULL;
                                    unsigned char const* d = b->getBuffer();
                                    for (size_t i = 0; i < b->getSize(); ++i) {
                                        h ^= d[i];
                                        h *= 1099511628211ULL;
                                    }
                                    checksum = std::to_string(h);
                                }
                            }
                        }
                        if (size < 0) {
                            QPDFObjectHandle params = dict_of(f).getKey("/Params");
                            if (!params.isNull() && params.isDictionary()
                                && params.getKey("/Size").isInteger()) {
                                size = static_cast<long long>(
                                    params.getKey("/Size").getNumericValue());
                            }
                        }
                    }
                }
            }
            list.push_back(sanitize_list_field(e.first) + "|"
                           + std::to_string(size) + "|" + checksum);
        }
    } else if (list_id == PDFCORE_LIST_FORM_FIELDS
               || list_id == PDFCORE_LIST_SIGNATURES) {
        // Feldbaum über /AcroForm→/Fields; fällt auf Widget-Annots zurück,
        // wenn ein Writer das Dokument-Level-/AcroForm weglässt (PDFKit).
        std::vector<std::string> rows;
        std::set<QPDFObjGen> seen;

        auto emit = [&](QPDFObjectHandle field) {
            if (field.isNull() || !field.isDictionary()) { return; }
            QPDFObjectHandle ftObj = inherited_field_key(field, "/FT");
            if (ftObj.isNull() || !ftObj.isName()) { return; }
            std::string ft = ftObj.getName();
            if (!ft.empty() && ft.front() == '/') { ft.erase(ft.begin()); }
            std::string name = qualified_field_name(field);
            if (list_id == PDFCORE_LIST_SIGNATURES) {
                if (ft != "Sig") { return; }
                std::string sub;
                QPDFObjectHandle v = field.getKey("/V");
                if (!v.isNull() && v.isDictionary()) {
                    QPDFObjectHandle sf = v.getKey("/SubFilter");
                    if (sf.isName()) {
                        sub = sf.getName();
                        if (!sub.empty() && sub.front() == '/') { sub.erase(sub.begin()); }
                    }
                }
                rows.push_back(sanitize_list_field(name) + "|"
                               + sanitize_list_field(sub));
                return;
            }
            // Signaturwerte sind Dictionaries – nicht als Wert serialisieren.
            std::string value = (ft == "Sig")
                ? std::string("") : field_value_string(inherited_field_key(field, "/V"));
            QPDFObjectHandle ffObj = inherited_field_key(field, "/Ff");
            long long flags = ffObj.isInteger()
                ? static_cast<long long>(ffObj.getNumericValue()) : 0;
            rows.push_back(sanitize_list_field(name) + "|" + ft + "|"
                           + sanitize_list_field(value) + "|"
                           + std::to_string(flags));
        };

        std::function<void(QPDFObjectHandle, int)> walkField =
            [&](QPDFObjectHandle field, int depth) {
            if (field.isNull() || !field.isDictionary() || depth > 32) { return; }
            if (field.isIndirect()) {
                if (!seen.insert(field.getObjGen()).second) { return; }
            }
            QPDFObjectHandle kids = field.getKey("/Kids");
            bool hasFieldKids = false;
            if (kids.isArray()) {
                for (auto const& kid : kids.getArrayAsVector()) {
                    if (kid.isNull() || !kid.isDictionary()) { continue; }
                    // Kid ist ein echtes Feld, wenn es /T trägt; sonst ist es
                    // nur eine Widget-Repräsentation desselben Feldes.
                    if (kid.hasKey("/T")) {
                        hasFieldKids = true;
                        walkField(kid, depth + 1);
                    }
                }
            }
            if (!hasFieldKids) { emit(field); }
        };

        QPDFObjectHandle acro = doc.qpdf.getRoot().getKey("/AcroForm");
        bool walked = false;
        if (!acro.isNull() && acro.isDictionary()) {
            QPDFObjectHandle fields = acro.getKey("/Fields");
            if (fields.isArray()) {
                for (auto const& f : fields.getArrayAsVector()) {
                    walkField(f, 0);
                }
                walked = true;
            }
        }
        if (!walked || rows.empty()) {
            for (auto const& ph : doc.qpdf.getAllPages()) {
                QPDFObjectHandle annots = ph.getKey("/Annots");
                if (!annots.isArray()) { continue; }
                for (auto const& a : annots.getArrayAsVector()) {
                    if (a.isNull() || !a.isDictionary()) { continue; }
                    QPDFObjectHandle st = a.getKey("/Subtype");
                    if (!(st.isName() && st.getName() == "/Widget")) { continue; }
                    if (a.isIndirect() && !seen.insert(a.getObjGen()).second) { continue; }
                    emit(a);
                }
            }
        }
        std::sort(rows.begin(), rows.end());
        list = std::move(rows);
    } else if (list_id == PDFCORE_LIST_OUTLINE_TREE) {
        QPDFOutlineDocumentHelper oh(doc.qpdf);
        if (oh.hasOutlines()) {
            std::function<void(std::vector<QPDFOutlineObjectHelper>, int)> walk =
                [&](std::vector<QPDFOutlineObjectHelper> kids, int depth) {
                for (auto& k : kids) {
                    std::string label;
                    QPDFObjectHandle t = k.getObjectHandle().getKey("/Title");
                    if (t.isString()) { label = t.getUTF8Value(); }
                    QPDFObjectHandle dest = k.getObjectHandle().getKey("/Dest");
                    if (dest.isNull()) {
                        QPDFObjectHandle action = k.getObjectHandle().getKey("/A");
                        if (!action.isNull() && action.isDictionary()) {
                            dest = action.getKey("/D");
                        }
                    }
                    list.push_back(std::to_string(depth) + "|"
                        + sanitize_list_field(label) + "|"
                        + std::to_string(destination_page_index(doc.qpdf, dest)));
                    walk(k.getKids(), depth + 1);
                }
            };
            walk(oh.getTopLevelOutlines(), 0);
        }
    } else if (list_id == PDFCORE_LIST_LINK_DETAILS) {
        auto pages = doc.qpdf.getAllPages();
        int pageIndex = 0;
        for (auto const& p : pages) {
            QPDFObjectHandle annots = p.getKey("/Annots");
            if (annots.isArray()) {
                for (auto const& a : annots.getArrayAsVector()) {
                    if (a.isNull() || !a.isDictionary()) { continue; }
                    QPDFObjectHandle st = a.getKey("/Subtype");
                    if (!(st.isName() && st.getName() == "/Link")) { continue; }

                    std::string destType = "none";
                    std::string namedDest;
                    QPDFObjectHandle target = QPDFObjectHandle::newNull();

                    QPDFObjectHandle dest = a.getKey("/Dest");
                    if (!dest.isNull()) {
                        target = dest;
                    } else if (a.hasKey("/A")) {
                        QPDFObjectHandle action = a.getKey("/A");
                        if (action.isDictionary() && action.getKey("/S").isName()) {
                            std::string kind = action.getKey("/S").getName();
                            if (kind == "/GoTo") {
                                target = action.getKey("/D");
                            } else if (kind == "/URI") {
                                destType = "uri";
                            }
                        }
                    }

                    if (!target.isNull()) {
                        if (target.isString() || target.isName()) {
                            destType = "named";
                            namedDest = target.isName()
                                ? target.getName() : target.getStringValue();
                            if (!namedDest.empty() && namedDest.front() == '/') {
                                namedDest.erase(namedDest.begin());
                            }
                        } else if (target.isArray()) {
                            destType = "explicit";
                        }
                    }

                    int targetPage = (destType == "uri" || destType == "none")
                        ? -2 : destination_page_index(doc.qpdf, target);

                    // Rahmen auf zwei Nachkommastellen: Ein Link, der um einen
                    // Zehntelpunkt wandert, ist derselbe Link. Einer, der auf
                    // einer anderen Stelle der Seite sitzt, nicht.
                    std::string rect = "-";
                    QPDFObjectHandle r = a.getKey("/Rect");
                    if (r.isArray() && r.getArrayNItems() == 4) {
                        char buf[128];
                        double v[4] = {0, 0, 0, 0};
                        bool ok = true;
                        for (int i = 0; i < 4; ++i) {
                            QPDFObjectHandle item = r.getArrayItem(i);
                            if (item.isInteger() || item.isReal()) {
                                v[i] = item.getNumericValue();
                            } else { ok = false; }
                        }
                        if (ok) {
                            std::snprintf(buf, sizeof(buf), "%.2f,%.2f,%.2f,%.2f",
                                          v[0], v[1], v[2], v[3]);
                            rect = buf;
                        }
                    }

                    list.push_back(std::to_string(pageIndex) + "|" + destType + "|"
                        + std::to_string(targetPage) + "|"
                        + sanitize_list_field(namedDest) + "|" + rect);
                }
            }
            ++pageIndex;
        }
    } else if (list_id == PDFCORE_LIST_DEST_TREE_ORDER) {
        // Masterplan E2: Namen in der Reihenfolge des Baums, NICHT sortiert –
        // so lässt sich prüfen, ob der Baum normgerecht sortiert ist.
        QPDFObjectHandle namesDict = doc.qpdf.getRoot().getKey("/Names");
        std::vector<std::pair<std::string, QPDFObjectHandle>> entries;
        if (namesDict.isDictionary()) {
            collect_name_tree_entries(namesDict.getKey("/Dests"), 0, entries);
        }
        for (auto const& e : entries) { list.push_back(sanitize_list_field(e.first)); }
    } else if (list_id == PDFCORE_LIST_ACROFORM_DR_FONTS) {
        QPDFObjectHandle acro = doc.qpdf.getRoot().getKey("/AcroForm");
        QPDFObjectHandle dr = acro.isDictionary() ? acro.getKey("/DR") : QPDFObjectHandle::newNull();
        QPDFObjectHandle fonts = dr.isDictionary() ? dr.getKey("/Font") : QPDFObjectHandle::newNull();
        if (fonts.isDictionary()) {
            for (auto const& key : fonts.getKeys()) { list.push_back(sanitize_list_field(key.substr(1))); }
        }
    } else if (list_id == PDFCORE_LIST_CATALOG_FEATURES) {
        // Masterplan E2: Was ein Neuaufbau aus mehreren Quellen NICHT
        // übernimmt – nur, was diese Datei tatsächlich hat.
        QPDFObjectHandle root = doc.qpdf.getRoot();
        QPDFObjectHandle names = root.getKey("/Names");
        if (root.getKey("/StructTreeRoot").isDictionary()) { list.push_back("tags"); }
        if (names.isDictionary() && count_name_tree_entries(names.getKey("/EmbeddedFiles"), 0) > 0) {
            list.push_back("attachments");
        }
        if (root.getKey("/OCProperties").isDictionary()) { list.push_back("layers"); }
        QPDFObjectHandle open = root.getKey("/OpenAction");
        bool scripts = (names.isDictionary() && count_name_tree_entries(names.getKey("/JavaScript"), 0) > 0)
            || root.getKey("/AA").isDictionary()
            || (open.isDictionary() && open.getKey("/S").isName() && open.getKey("/S").getName() == "/JavaScript");
        if (scripts) { list.push_back("scripts"); }
        if (doc.qpdf.isEncrypted()) { list.push_back("encryption"); }
        // Masterplan N24: auch XMP-Metadaten und verschachtelte Lesezeichen
        // übernimmt der Neuaufbau nicht (Lesezeichen nur die erste Ebene).
        if (root.getKey("/Metadata").isStream()) { list.push_back("metadata"); }
        bool nested = false;
        for (auto& top : QPDFOutlineDocumentHelper(doc.qpdf).getTopLevelOutlines()) {
            if (!top.getKids().empty()) { nested = true; break; }
        }
        if (nested) { list.push_back("nestedOutlines"); }
    } else if (list_id == PDFCORE_LIST_OUTLINE_LABELS) {
        QPDFOutlineDocumentHelper oh(doc.qpdf);
        if (oh.hasOutlines()) {
            collect_outline_labels(oh.getTopLevelOutlines(), list, 0);
        }
    }
    return doc.stringLists.emplace(list_id, std::move(list)).first->second;
}

int pdfcore_string_list_count(pdfcore_document_t *doc, int list_id, int *count)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !count) { return -1; }
    try {
        *count = static_cast<int>(ensure_list(*doc, list_id).size());
        return 0;
    } catch (...) {
        return -1;
    }
    PDFCORE_GUARD_END(-1)
}

int pdfcore_string_list_get(pdfcore_document_t *doc, int list_id, int index,
                            char *buf, size_t size)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return -1; }
    try {
        auto const& list = ensure_list(*doc, list_id);
        if (index < 0 || index >= static_cast<int>(list.size())) { return -1; }
        std::string const& s = list[static_cast<size_t>(index)];
        if (buf && size > 0) {
            size_t n = s.size() < size - 1 ? s.size() : size - 1;
            std::memcpy(buf, s.c_str(), n);
            buf[n] = '\0';
        }
        return static_cast<int>(s.size());
    } catch (...) {
        return -1;
    }
    PDFCORE_GUARD_END(-1)
}

void pdfcore_string_list_release(pdfcore_document_t *doc, int list_id)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return; }
    doc->stringLists.erase(list_id);
    PDFCORE_GUARD_END_VOID
}

int pdfcore_form_field_count(pdfcore_document_t *doc)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return -1; }
    try {
        // Benannte Felder zählen – auch wenn ein Writer das Dokument-Level-
        // /AcroForm weglässt (PDFKit tut das bei reinen Widget-Fixtures).
        int count = 0;
        for (auto const& ph : doc->qpdf.getAllPages()) {
            QPDFObjectHandle annots = ph.getKey("/Annots");
            if (!annots.isArray()) { continue; }
            for (auto const& a : annots.getArrayAsVector()) {
                if (a.isNull() || !a.isDictionary()) { continue; }
                QPDFObjectHandle st = a.getKey("/Subtype");
                if (st.isName() && st.getName() == "/Widget" && a.hasKey("/T")) {
                    ++count;
                }
            }
        }
        return count;
    } catch (...) {
        return -1;
    }
    PDFCORE_GUARD_END(-1)
}

int pdfcore_named_destination_count(pdfcore_document_t *doc)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return -1; }
    try {
        QPDFObjectHandle catalog = doc->qpdf.getRoot();
        int total = 0;
        QPDFObjectHandle namesDict = catalog.getKey("/Names");
        if (!namesDict.isNull() && namesDict.isDictionary()) {
            total += count_name_tree_entries(namesDict.getKey("/Dests"), 0);
        }
        QPDFObjectHandle oldDests = catalog.getKey("/Dests");
        if (!oldDests.isNull() && oldDests.isDictionary()) {
            total += static_cast<int>(oldDests.getKeys().size());
        }
        return total;
    } catch (...) {
        return -1;
    }
    PDFCORE_GUARD_END(-1)
}

int pdfcore_attachment_count(pdfcore_document_t *doc)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return -1; }
    try {
        QPDFObjectHandle catalog = doc->qpdf.getRoot();
        QPDFObjectHandle namesDict = catalog.getKey("/Names");
        if (namesDict.isNull() || !namesDict.isDictionary()) { return 0; }
        return count_name_tree_entries(namesDict.getKey("/EmbeddedFiles"), 0);
    } catch (...) {
        return -1;
    }
    PDFCORE_GUARD_END(-1)
}

// ============================================================================
// Masterplan E4 – PDF/A-Kennzeichnung
// ============================================================================

namespace {

/// XMP-Paket aus /Root/Metadata (entpackt), leer ohne Metadaten.
std::string read_catalog_xmp(QPDF& qpdf)
{
    QPDFObjectHandle meta = qpdf.getRoot().getKey("/Metadata");
    if (!meta.isStream()) { return {}; }
    std::shared_ptr<Buffer> data = meta.getStreamData(qpdf_dl_generalized);
    return std::string(reinterpret_cast<char const*>(data->getBuffer()), data->getSize());
}

/// PDF/A-Teil aus dem XMP (Attribut- oder Elementform), 0 = keine Behauptung.
int pdfa_part_in_xmp(std::string const& xmp)
{
    size_t at = xmp.find("pdfaid:part");
    while (at != std::string::npos) {
        size_t i = at + std::strlen("pdfaid:part");
        while (i < xmp.size() && (xmp[i] == ' ' || xmp[i] == '=' || xmp[i] == '"'
                                  || xmp[i] == '\'' || xmp[i] == '>')) { ++i; }
        if (i < xmp.size() && std::isdigit(static_cast<unsigned char>(xmp[i]))) {
            return xmp[i] - '0';
        }
        at = xmp.find("pdfaid:part", at + 1);
    }
    return 0;
}

/// Entfernt jede pdfaid:-Angabe: Attribute `pdfaid:x="…"` (samt führendem
/// Leerraum) und Elemente `<pdfaid:x>…</pdfaid:x>`. Der Namensraum-Eintrag
/// xmlns:pdfaid bleibt (unschädlich, und die XML bleibt wohlgeformt).
std::string strip_pdfaid(std::string xmp)
{
    for (;;) {
        size_t open = xmp.find("<pdfaid:");
        if (open == std::string::npos) { break; }
        size_t nameEnd = xmp.find_first_of(" >/", open + 8);
        if (nameEnd == std::string::npos) { break; }
        std::string name = xmp.substr(open + 1, nameEnd - open - 1);
        size_t close = xmp.find("</" + name + ">", nameEnd);
        size_t selfClose = xmp.find("/>", nameEnd);
        size_t end;
        if (close != std::string::npos && (selfClose == std::string::npos || close < selfClose)) {
            end = close + name.size() + 3;
        } else if (selfClose != std::string::npos) {
            end = selfClose + 2;
        } else { break; }
        xmp.erase(open, end - open);
    }
    for (;;) {
        size_t at = xmp.find("pdfaid:");
        while (at != std::string::npos && at >= 6 && xmp.compare(at - 6, 6, "xmlns:") == 0) {
            at = xmp.find("pdfaid:", at + 1);
        }
        if (at == std::string::npos) { break; }
        size_t eq = xmp.find('=', at);
        if (eq == std::string::npos || eq + 1 >= xmp.size()) { break; }
        char quote = xmp[eq + 1];
        if (quote != '"' && quote != '\'') { break; }
        size_t endQuote = xmp.find(quote, eq + 2);
        if (endQuote == std::string::npos) { break; }
        size_t start = at;
        while (start > 0 && std::isspace(static_cast<unsigned char>(xmp[start - 1]))) { --start; }
        xmp.erase(start, endQuote + 1 - start);
    }
    return xmp;
}

} // namespace

int pdfcore_pdfa_part(pdfcore_document_t *doc)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return -1; }
    return pdfa_part_in_xmp(read_catalog_xmp(doc->qpdf));
    PDFCORE_GUARD_END(-1)
}

int pdfcore_withdraw_pdfa_claim(pdfcore_document_t *doc)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return -1; }
    std::string xmp = read_catalog_xmp(doc->qpdf);
    if (pdfa_part_in_xmp(xmp) == 0) { return 0; }
    QPDFObjectHandle meta = doc->qpdf.getRoot().getKey("/Metadata");
    // Unkomprimiert zurück: XMP soll ohne PDF-Kenntnis lesbar bleiben.
    meta.replaceStreamData(strip_pdfaid(xmp), QPDFObjectHandle::newNull(), QPDFObjectHandle::newNull());
    return 1;
    PDFCORE_GUARD_END(-1)
}

int pdfcore_has_page_labels(pdfcore_document_t *doc)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return -1; }
    try {
        return doc->qpdf.getRoot().hasKey("/PageLabels") ? 1 : 0;
    } catch (...) {
        return -1;
    }
    PDFCORE_GUARD_END(-1)
}

// ============================================================================
// Epic Phase 9 – Page Copy Prototype (nicht Produktionsdefault)
// ============================================================================


/// Gemeinsame Implementierung aller drei Einstiegspunkte (Definition unten).
static int write_pages_impl(const char *const *source_paths,
                            const int *page_indices,
                            const int *rotations,
                            int count,
                            const char *output_path,
                            int remove_dangling_links,
                            const char *const *source_titles,
                            void (*on_page)(void *, int, int),
                            int (*should_continue)(void *),
                            void *context);

int pdfcore_write_pages(const char *const *source_paths,
                        const int *page_indices,
                        const int *rotations,
                        int count,
                        const char *output_path,
                        int remove_dangling_links)
{
    PDFCORE_GUARD_BEGIN
    return write_pages_impl(source_paths, page_indices, rotations, count,
                            output_path, remove_dangling_links,
                            nullptr, nullptr, nullptr, nullptr);
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_write_pages_progress(const char *const *source_paths,
                                 const int *page_indices,
                                 const int *rotations,
                                 int count,
                                 const char *output_path,
                                 int remove_dangling_links,
                                 void (*on_page)(void *context, int done, int total),
                                 void *context)
{
    PDFCORE_GUARD_BEGIN
    return write_pages_impl(source_paths, page_indices, rotations, count,
                            output_path, remove_dangling_links,
                            nullptr, on_page, nullptr, context);
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_write_pages_cancellable(const char *const *source_paths,
                                    const int *page_indices,
                                    const int *rotations,
                                    int count,
                                    const char *output_path,
                                    int remove_dangling_links,
                                    const char *const *source_titles,
                                    void (*on_page)(void *context, int done, int total),
                                    int (*should_continue)(void *context),
                                    void *context)
{
    PDFCORE_GUARD_BEGIN
    return write_pages_impl(source_paths, page_indices, rotations, count,
                            output_path, remove_dangling_links,
                            source_titles, on_page, should_continue, context);
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_write_outlines(pdfcore_document_t *doc,
                           const char *const *titles,
                           const int *page_indices,
                           int count)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || count < 0) { return PDFCORE_ERR_OPEN; }
    try {
        QPDF& qpdf = doc->qpdf;
        QPDFObjectHandle catalog = qpdf.getRoot();
        auto pages = qpdf.getAllPages();

        if (count == 0 || !titles || !page_indices) {
            catalog.removeKey("/Outlines");
            return PDFCORE_OK;
        }

        // Erst alle Einträge anlegen, dann verketten: /Prev und /Next
        // brauchen die Nachbarn als indirekte Objekte.
        QPDFObjectHandle outlines = QPDFObjectHandle::newDictionary();
        outlines.replaceKey("/Type", QPDFObjectHandle::newName("/Outlines"));
        QPDFObjectHandle outlinesRef = qpdf.makeIndirectObject(outlines);

        std::vector<QPDFObjectHandle> items;
        for (int i = 0; i < count; ++i) {
            int page = page_indices[i];
            if (page < 0 || page >= static_cast<int>(pages.size())) { continue; }
            QPDFObjectHandle item = QPDFObjectHandle::newDictionary();
            item.replaceKey("/Title",
                            QPDFObjectHandle::newUnicodeString(titles[i] ? titles[i] : ""));
            item.replaceKey("/Parent", outlinesRef);
            QPDFObjectHandle dest = QPDFObjectHandle::newArray();
            dest.appendItem(pages[static_cast<size_t>(page)]);
            dest.appendItem(QPDFObjectHandle::newName("/XYZ"));
            dest.appendItem(QPDFObjectHandle::newNull());
            dest.appendItem(QPDFObjectHandle::newNull());
            dest.appendItem(QPDFObjectHandle::newNull());
            item.replaceKey("/Dest", dest);
            items.push_back(qpdf.makeIndirectObject(item));
        }
        if (items.empty()) {
            catalog.removeKey("/Outlines");
            return PDFCORE_OK;
        }

        for (size_t i = 0; i < items.size(); ++i) {
            if (i > 0) { items[i].replaceKey("/Prev", items[i - 1]); }
            if (i + 1 < items.size()) { items[i].replaceKey("/Next", items[i + 1]); }
        }
        outlinesRef.replaceKey("/First", items.front());
        outlinesRef.replaceKey("/Last", items.back());
        outlinesRef.replaceKey("/Count",
                               QPDFObjectHandle::newInteger(
                                   static_cast<long long>(items.size())));
        catalog.replaceKey("/Outlines", outlinesRef);
        return PDFCORE_OK;
    } catch (const QPDFExc&) {
        return PDFCORE_ERR_OPEN;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_prototype_available(void)
{
    PDFCORE_GUARD_BEGIN
    try {
        QPDF probe;
        probe.emptyPDF();
        return 0;
    } catch (...) {
        return -1;
    }
    PDFCORE_GUARD_END(-1)
}

namespace {

/// Befund B11 – wird aus der Writer-Pipeline geworfen, wenn der Aufrufer
/// während des Schreibens abbricht. Eigener Typ, damit der Abbruch nicht mit
/// einem echten Fehler (QPDFExc, std::exception) verwechselt wird.
struct WritePagesCancelled {};

/// Befund B11 – Pipeline-Glied vor dem Datei-Output des QPDFWriters.
///
/// Der Writer gibt die Datei in Blöcken aus; vor jedem Block wird der
/// Aufrufer gefragt, ob es weitergehen soll. So greift „Abbrechen" auch in
/// der Schreibphase, in der die Streams wirklich kopiert werden – die
/// Seitenschleife davor kopiert nur Handles und ist in Millisekunden durch.
class Pl_CancelCheck final : public Pipeline {
public:
    Pl_CancelCheck(Pipeline *next, int (*should_continue)(void *), void *context)
        : Pipeline("pdfcore cancel check", next),
          should_continue_(should_continue), context_(context) {}

    void write(unsigned char const *data, size_t len) override {
        if (should_continue_ && !should_continue_(context_)) {
            throw WritePagesCancelled{};
        }
        getNext()->write(data, len);
    }
    void finish() override { getNext()->finish(); }

private:
    int (*should_continue_)(void *);
    void *context_;
};

} // namespace

/* Masterplan N1 (Prüfung 19.11.2026): Entfernte Seiten verlassen die Datei.
 *
 * Befund: Der Umbau nahm Seiten nur aus /Kids. Benannte Ziele, Strukturbaum
 * (/Pg), /OpenAction und Widgets hierarchischer Felder zeigten weiter auf
 * die Seitenobjekte – QPDFWriter schreibt alles Erreichbare, also blieben
 * Inhalt, Bilder und Texte gelöschter Seiten in der Ausgabe.
 *
 * Zwei Ebenen:
 *   1. Verweise aufräumen (Links, /OpenAction, Ziele, Strukturbaum, Felder),
 *      damit nichts ins Leere zeigt.
 *   2. Die entfernten Seitenobjekte selbst leeren (replaceObject → null).
 *      Das ist die Garantie: Welcher Verweis auch übersehen wurde, er
 *      erreicht keinen Inhalt mehr. */
namespace {

/// Zielseite eines Ziels: `[seite …]` oder `<< /D [seite …] >>`.
QPDFObjectHandle n1_dest_page(QPDFObjectHandle dest)
{
    if (dest.isDictionary() && dest.hasKey("/D")) { dest = dest.getKey("/D"); }
    if (dest.isArray() && dest.getArrayNItems() > 0) { return dest.getArrayItem(0); }
    return QPDFObjectHandle::newNull();
}

bool n1_is_removed(QPDFObjectHandle page, std::set<QPDFObjGen> const& removed)
{
    return page.isIndirect() && page.isDictionary() && removed.count(page.getObjGen()) != 0;
}

bool n1_name_is(QPDFObjectHandle obj, char const* name)
{
    return obj.isName() && obj.getName() == name;
}

/// Ziel eines Links, Lesezeichens oder einer /OpenAction: /Dest, sonst
/// /A mit /S /GoTo → /D; benannte Ziele werden aufgelöst.
QPDFObjectHandle n1_resolved_dest(QPDFObjectHandle holder, QPDF& qpdf)
{
    QPDFObjectHandle dest = QPDFObjectHandle::newNull();
    if (holder.isArray()) {
        dest = holder;
    } else if (holder.isDictionary()) {
        dest = holder.getKey("/Dest");
        if (dest.isNull()) {
            // Anmerkung/Lesezeichen tragen die Aktion unter /A; /OpenAction
            // IST die Aktion.
            QPDFObjectHandle action = holder.getKey("/A");
            if (!action.isDictionary()) { action = holder; }
            if (n1_name_is(action.getKey("/S"), "/GoTo")) { dest = action.getKey("/D"); }
        }
    }
    // Masterplan N11: eine einzige Auflösung benannter Ziele im Kern.
    if (dest.isName() || dest.isString()) {
        std::string name = dest.isName() ? dest.getName() : dest.getStringValue();
        if (!name.empty() && name.front() == '/') { name.erase(name.begin()); }
        dest = lookup_named_dest(qpdf, name);
    }
    return dest;
}

/// Strukturbaum: Elemente, deren Inhalt ausschließlich auf entfernten
/// Seiten lag, fallen heraus (sie tragen /ActualText, /Alt, /E – Text der
/// gelöschten Seite). Rekursion mit Tiefengrenze und Besucht-Set (D1).
struct N1StructPruner {
    std::set<QPDFObjGen> const& removed;
    std::set<QPDFObjGen> visited;
    std::vector<QPDFObjGen> dropped;
    static constexpr int maxDepth = 200;

    /// true = das Element bleibt.
    bool prune(QPDFObjectHandle elem, QPDFObjectHandle inheritedPg, int depth)
    {
        if (!elem.isDictionary() || depth > maxDepth) { return true; }
        if (elem.isIndirect() && !visited.insert(elem.getObjGen()).second) { return true; }
        QPDFObjectHandle ownPg = elem.getKey("/Pg");
        QPDFObjectHandle effPg = ownPg.isDictionary() ? ownPg : inheritedPg;
        QPDFObjectHandle k = elem.getKey("/K");
        std::vector<QPDFObjectHandle> kids;
        if (k.isArray()) {
            int n = k.getArrayNItems();
            for (int i = 0; i < n; ++i) { kids.push_back(k.getArrayItem(i)); }
        } else if (!k.isNull()) {
            kids.push_back(k);
        }
        std::vector<QPDFObjectHandle> kept;
        for (auto& kid : kids) {
            bool keep = true;
            if (kid.isInteger()) {
                keep = !n1_is_removed(effPg, removed);            // MCID auf der Seite des Elements
            } else if (kid.isDictionary()) {
                QPDFObjectHandle type = kid.getKey("/Type");
                if (n1_name_is(type, "/MCR") || n1_name_is(type, "/OBJR")) {
                    QPDFObjectHandle pg = kid.getKey("/Pg");
                    keep = !n1_is_removed(pg.isDictionary() ? pg : effPg, removed);
                } else {
                    keep = prune(kid, effPg, depth + 1);
                    if (!keep && kid.isIndirect()) { dropped.push_back(kid.getObjGen()); }
                }
            }
            if (keep) { kept.push_back(kid); }
        }
        if (kept.size() != kids.size()) {
            if (kept.empty()) { elem.removeKey("/K"); }
            else { elem.replaceKey("/K", QPDFObjectHandle::newArray(kept)); }
        }
        if (n1_is_removed(ownPg, removed)) { elem.removeKey("/Pg"); }
        // Mit Kindern: bleibt, solange eines bleibt. Ohne Kinder: gehört zu
        // seiner (ggf. geerbten) Seite.
        return kids.empty() ? !n1_is_removed(effPg, removed) : !kept.empty();
    }
};

/// `child` aus dem /Kids-Array von `parent` nehmen. true, wenn danach leer.
bool n1_erase_kid(QPDFObjectHandle parent, QPDFObjGen child)
{
    QPDFObjectHandle kids = parent.getKey("/Kids");
    if (!kids.isArray()) { return false; }
    std::vector<QPDFObjectHandle> rest;
    int n = kids.getArrayNItems();
    for (int i = 0; i < n; ++i) {
        QPDFObjectHandle kid = kids.getArrayItem(i);
        if (kid.isIndirect() && kid.getObjGen() == child) { continue; }
        rest.push_back(kid);
    }
    parent.replaceKey("/Kids", QPDFObjectHandle::newArray(rest));
    return rest.empty();
}

/// Alles, was auf die entfernten Seiten zeigt, kappen und die Seiten leeren.
/// `removedPages` sind die Handles der Seiten, die im Zielplan nicht mehr
/// vorkommen; `kept` die Seiten der Ausgabe (inkl. flacher Kopien).
void n1_detach_removed_pages(QPDF& qpdf,
                             std::vector<QPDFObjectHandle> const& removedPages,
                             std::vector<QPDFPageObjectHelper>& kept,
                             std::set<QPDFObjGen> const& keptFields,
                             std::set<QPDFObjGen> const& removedFields)
{
    std::set<QPDFObjGen> removed;
    for (auto const& page : removedPages) { removed.insert(page.getObjGen()); }
    QPDFObjectHandle root = qpdf.getRoot();
    // Schritte 1 und 2 lösen Ziele auf, ohne den Namensbaum zu ändern; der
    // Index endet vor Schritt 3, der Ziele entfernt (N25).
    auto destScope = std::make_unique<NamedDestScope>(qpdf);
    auto targetsRemoved = [&](QPDFObjectHandle holder) {
        return n1_is_removed(n1_dest_page(n1_resolved_dest(holder, qpdf)), removed);
    };

    // 1. Links der behaltenen Seiten, deren Ziel entfernt ist. Muss VOR dem
    //    Aufräumen der Ziele laufen – benannte Ziele werden hier aufgelöst.
    for (auto& page : kept) {
        QPDFObjectHandle po = page.getObjectHandle();
        QPDFObjectHandle annots = po.getKey("/Annots");
        if (!annots.isArray()) { continue; }
        std::vector<QPDFObjectHandle> rest;
        int n = annots.getArrayNItems();
        for (int i = 0; i < n; ++i) {
            QPDFObjectHandle annot = annots.getArrayItem(i);
            if (annot.isDictionary() && n1_name_is(annot.getKey("/Subtype"), "/Link")
                && targetsRemoved(annot)) { continue; }
            rest.push_back(annot);
        }
        if (static_cast<int>(rest.size()) != n) {
            po.replaceKey("/Annots", QPDFObjectHandle::newArray(rest));
        }
    }

    // 2. /OpenAction auf eine entfernte Seite.
    QPDFObjectHandle openAction = root.getKey("/OpenAction");
    if (!openAction.isNull() && targetsRemoved(openAction)) { root.removeKey("/OpenAction"); }
    destScope.reset();

    // 3. Benannte Ziele: Namensbaum und altes /Dests-Wörterbuch.
    QPDFObjectHandle names = root.getKey("/Names");
    if (names.isDictionary() && names.getKey("/Dests").isDictionary()) {
        QPDFNameTreeObjectHelper tree(names.getKey("/Dests"), qpdf);
        std::vector<std::string> drop;
        for (auto const& entry : tree) {
            if (n1_is_removed(n1_dest_page(entry.second), removed)) { drop.push_back(entry.first); }
        }
        for (auto const& key : drop) { tree.remove(key); }
    }
    QPDFObjectHandle oldDests = root.getKey("/Dests");
    if (oldDests.isDictionary()) {
        for (auto const& key : oldDests.getKeys()) {
            if (n1_is_removed(n1_dest_page(oldDests.getKey(key)), removed)) { oldDests.removeKey(key); }
        }
    }

    // 4. Strukturbaum: Elemente der entfernten Seiten, ParentTree, IDTree.
    QPDFObjectHandle structRoot = root.getKey("/StructTreeRoot");
    if (structRoot.isDictionary()) {
        N1StructPruner pruner{removed, {}, {}};
        pruner.prune(structRoot, QPDFObjectHandle::newNull(), 0);
        std::set<QPDFObjGen> droppedSet(pruner.dropped.begin(), pruner.dropped.end());
        if (structRoot.getKey("/ParentTree").isDictionary()) {
            QPDFNumberTreeObjectHelper parents(structRoot.getKey("/ParentTree"), qpdf);
            for (auto const& page : removedPages) {
                QPDFObjectHandle key = page.getKey("/StructParents");
                if (key.isInteger()) { parents.remove(key.getIntValue()); }
                QPDFObjectHandle annots = page.getKey("/Annots");
                int n = annots.isArray() ? annots.getArrayNItems() : 0;
                for (int i = 0; i < n; ++i) {
                    QPDFObjectHandle annot = annots.getArrayItem(i);
                    QPDFObjectHandle one = annot.isDictionary() ? annot.getKey("/StructParent")
                                                                : QPDFObjectHandle::newNull();
                    if (one.isInteger()) { parents.remove(one.getIntValue()); }
                }
            }
        }
        if (structRoot.getKey("/IDTree").isDictionary() && !droppedSet.empty()) {
            QPDFNameTreeObjectHelper ids(structRoot.getKey("/IDTree"), qpdf);
            std::vector<std::string> drop;
            for (auto const& entry : ids) {
                QPDFObjectHandle value = entry.second;
                if (value.isIndirect() && droppedSet.count(value.getObjGen())) { drop.push_back(entry.first); }
            }
            for (auto const& key : drop) { ids.remove(key); }
        }
        // Herausgefallene Elemente leeren: Ihr Text darf auch über einen
        // übersehenen Verweis (/Ref, Attribute) nicht erreichbar bleiben.
        for (auto const& og : droppedSet) { qpdf.replaceObject(og, QPDFObjectHandle::newNull()); }
    }

    // 5. Formularfelder. Felder ausschließlich auf entfernten Seiten hat der
    //    Aufrufer bereits aus /Fields genommen (nur oberste Ebene). Hier:
    //    hierarchische Felder aus dem /Kids ihres Elternknotens, leere
    //    Elternknoten nach oben, /CO – und das Feld selbst leeren (sein /V
    //    ist Inhalt der gelöschten Seite).
    QPDFAcroFormDocumentHelper afdh(qpdf);
    QPDFObjectHandle acroForm = root.getKey("/AcroForm");
    for (auto const& og : removedFields) {
        QPDFObjectHandle field = qpdf.getObject(og);
        QPDFObjGen child = og;
        QPDFObjectHandle parent = field.isDictionary() ? field.getKey("/Parent")
                                                       : QPDFObjectHandle::newNull();
        int guard = 0;
        while (parent.isDictionary() && parent.isIndirect() && guard++ < 64) {
            if (!n1_erase_kid(parent, child)) { break; }
            child = parent.getObjGen();
            QPDFObjectHandle next = parent.getKey("/Parent");
            if (!next.isDictionary()) {
                afdh.removeFormFields({child});     // leerer Wurzelknoten
                break;
            }
            parent = next;
        }
    }
    if (acroForm.isDictionary() && acroForm.getKey("/CO").isArray() && !removedFields.empty()) {
        QPDFObjectHandle order = acroForm.getKey("/CO");
        std::vector<QPDFObjectHandle> rest;
        int n = order.getArrayNItems();
        for (int i = 0; i < n; ++i) {
            QPDFObjectHandle item = order.getArrayItem(i);
            if (item.isIndirect() && removedFields.count(item.getObjGen())) { continue; }
            rest.push_back(item);
        }
        acroForm.replaceKey("/CO", QPDFObjectHandle::newArray(rest));
    }
    // Widgets entfernter Seiten, deren Feld bleibt: aus dem /Kids des Feldes.
    for (auto const& page : removedPages) {
        QPDFObjectHandle annots = page.getKey("/Annots");
        int n = annots.isArray() ? annots.getArrayNItems() : 0;
        for (int i = 0; i < n; ++i) {
            QPDFObjectHandle annot = annots.getArrayItem(i);
            if (!annot.isDictionary() || !annot.isIndirect()
                || !n1_name_is(annot.getKey("/Subtype"), "/Widget")) { continue; }
            QPDFObjectHandle parent = annot.getKey("/Parent");
            if (parent.isDictionary() && parent.isIndirect() && keptFields.count(parent.getObjGen())) {
                n1_erase_kid(parent, annot.getObjGen());
            }
        }
    }
    for (auto const& og : removedFields) { qpdf.replaceObject(og, QPDFObjectHandle::newNull()); }

    // 5b. Artikel-Threads (N1-Rest): Beads auf entfernten Seiten fallen aus
    //     dem Ring; ein Thread ohne Bead fällt ganz weg. Vorher blieben sie
    //     als leere Hülle stehen (Rechtecke ohne Seite).
    QPDFObjectHandle threads = root.getKey("/Threads");
    if (threads.isArray()) {
        std::vector<QPDFObjectHandle> keptThreads;
        std::vector<QPDFObjGen> droppedBeads;
        for (int t = 0; t < threads.getArrayNItems(); ++t) {
            QPDFObjectHandle thread = threads.getArrayItem(t);
            if (!thread.isDictionary()) { continue; }
            std::vector<QPDFObjectHandle> ring;
            std::set<QPDFObjGen> seen;
            QPDFObjectHandle bead = thread.getKey("/F");
            while (bead.isDictionary() && ring.size() < 100000) {
                if (bead.isIndirect() && !seen.insert(bead.getObjGen()).second) { break; }
                ring.push_back(bead);
                bead = bead.getKey("/N");
            }
            std::vector<QPDFObjectHandle> keptBeads;
            for (auto const& b : ring) {
                QPDFObjectHandle page = b.getKey("/P");
                if (page.isIndirect() && removed.count(page.getObjGen())) {
                    if (b.isIndirect()) { droppedBeads.push_back(b.getObjGen()); }
                } else {
                    keptBeads.push_back(b);
                }
            }
            if (keptBeads.empty()) { continue; }
            if (keptBeads.size() != ring.size()) {
                size_t n = keptBeads.size();
                for (size_t i = 0; i < n; ++i) {
                    keptBeads[i].replaceKey("/N", keptBeads[(i + 1) % n]);
                    keptBeads[i].replaceKey("/V", keptBeads[(i + n - 1) % n]);
                }
                thread.replaceKey("/F", keptBeads.front());
                keptBeads.front().replaceKey("/T", thread);
            }
            keptThreads.push_back(thread);
        }
        if (keptThreads.empty()) {
            root.removeKey("/Threads");
        } else if (static_cast<int>(keptThreads.size()) != threads.getArrayNItems()) {
            root.replaceKey("/Threads", QPDFObjectHandle::newArray(keptThreads));
        }
        for (auto const& og : droppedBeads) { qpdf.replaceObject(og, QPDFObjectHandle::newNull()); }
    }

    // 6. Die Garantie: entfernte Seitenobjekte leeren.
    for (auto const& og : removed) { qpdf.replaceObject(og, QPDFObjectHandle::newNull()); }
}

/// Nachbedingung an der geschriebenen Datei: Es gibt kein Seitenobjekt
/// außerhalb des Seitenbaums. true = sauber.
bool n1_output_is_clean(std::string const& path, char const* password)
{
    QPDF out;
    out.setSuppressWarnings(true);
    out.processFile(path.c_str(), password);
    std::set<QPDFObjGen> inTree;
    for (auto& page : QPDFPageDocumentHelper(out).getAllPages()) {
        inTree.insert(page.getObjectHandle().getObjGen());
    }
    for (auto& obj : out.getAllObjects()) {
        if (obj.isDictionary() && n1_name_is(obj.getKey("/Type"), "/Page")
            && !inTree.count(obj.getObjGen())) { return false; }
    }
    return true;
}

} // namespace

/* Masterplan E1: Ein-Quellen-Operation IM Quelldokument.
 *
 * Vorher baute write_pages_impl IMMER ein leeres Dokument auf und kopierte
 * nur Seiten, AcroForm und Ziele – Tags, Anhänge, XMP, Ebenen und
 * Verschlüsselung gingen verloren, auch wenn nur eine Seite gedreht wurde.
 * Hier bleibt der Katalog, wie er ist: Seiten werden entfernt, umgeordnet,
 * gedreht oder (bei Mehrfachnutzung) flach kopiert. Felder, deren Widgets
 * nur auf entfernten Seiten lagen, fliegen aus /AcroForm. Lesezeichen und
 * Ziele auf entfernte Seiten bereinigt danach der vorhandene Nachlauf
 * (remove_dangling_links). Die Verschlüsselung bleibt (qpdf-Standard).
 * Fortschritt und Abbruch wie write_pages_impl: je Seite on_page, vor jeder
 * Seite und vor jedem Ausgabeblock should_continue; bei Abbruch bleibt das
 * Ziel unberührt und die Zwischendatei verschwindet. */
int pdfcore_rewrite_single_source(const char *source_path, const char *password,
                                  const int *page_indices, const int *rotations,
                                  int count, const char *output_path,
                                  void (*on_page)(void *, int, int),
                                  int (*should_continue)(void *), void *context)
{
    PDFCORE_GUARD_BEGIN
    if (!source_path || !page_indices || !output_path || count <= 0) {
        return PDFCORE_ERR_OPEN;
    }
    pdfcore_status status = PDFCORE_OK;
    std::unique_ptr<pdfcore_document_t, void (*)(pdfcore_document_t*)> doc(
        open_impl(source_path, password, &status), pdfcore_close);
    if (!doc) { return status; }

    QPDFPageDocumentHelper pdh(doc->qpdf);
    std::vector<QPDFPageObjectHelper> pages = pdh.getAllPages();
    int const total = static_cast<int>(pages.size());
    for (int k = 0; k < count; ++k) {
        if (page_indices[k] < 0 || page_indices[k] >= total) {
            return PDFCORE_ERR_CHECK_FAILED;
        }
    }

    std::string tmp = std::string(output_path) + ".pdfcore-tmp";
    try {
    // Masterplan N2: Vererbtes (/MediaBox, /Resources, /Rotate, /CropBox)
    // auf die Seiten schieben, BEVOR Kopien entstehen. Sonst verliert die
    // Kopie es: Sie hängt beim Abflachen nicht im Baum, und danach steht es
    // am /Pages-Knoten nicht mehr. Der Mehr-Quellen-Weg tut dasselbe.
    pdh.pushInheritedAttributesToPage();

    // Zielreihenfolge; eine zweite Nutzung derselben Seite wird flach kopiert.
    // Erst ALLE Exemplare anlegen, dann drehen (N2): Die Kopie muss vom
    // ungedrehten Original stammen, sonst erbt sie dessen Drehung – Plan
    // „Seite 1 +90°, Seite 1 +0°" ergab zweimal 90°.
    std::vector<QPDFPageObjectHelper> order;
    std::set<int> used;
    for (int k = 0; k < count; ++k) {
        QPDFPageObjectHelper page = pages[static_cast<size_t>(page_indices[k])];
        if (!used.insert(page_indices[k]).second) { page = page.shallowCopyPage(); }
        order.push_back(page);
    }
    for (int k = 0; k < count; ++k) {
        int rotation = rotations ? rotations[k] : 0;
        if (rotation % 360 != 0) { order[static_cast<size_t>(k)].rotatePage(rotation, /*relative=*/true); }
    }

    // Felder, deren Widgets ausschließlich auf entfernten Seiten liegen.
    QPDFAcroFormDocumentHelper afdh(doc->qpdf);
    std::set<QPDFObjGen> keptFields;
    std::set<QPDFObjGen> candidateFields;
    for (int i = 0; i < total; ++i) {
        bool kept = used.count(i) != 0;
        for (auto& widget : afdh.getWidgetAnnotationsForPage(pages[static_cast<size_t>(i)])) {
            QPDFObjGen field = afdh.getFieldForAnnotation(widget).getObjectHandle().getObjGen();
            (kept ? keptFields : candidateFields).insert(field);
        }
    }
    std::set<QPDFObjGen> removedFields;
    for (auto const& field : candidateFields) {
        if (!keptFields.count(field)) { removedFields.insert(field); }
    }

    // Seitenbaum neu ordnen: alle heraus, Zielreihenfolge hinein.
    for (auto& page : pages) { pdh.removePage(page); }
    int done = 0;
    for (auto& page : order) {
        if (should_continue && !should_continue(context)) { return PDFCORE_ERR_CANCELLED; }
        pdh.addPage(page, /*first=*/false);
        ++done;
        if (on_page) { on_page(context, done, count); }
    }
    if (!removedFields.empty()) { afdh.removeFormFields(removedFields); }

    // Lesezeichen auf entfernte Seiten aushängen. Die Geschwister werden aus
    // dem tatsächlichen /First→/Next-Durchlauf neu verkettet (/Prev, /Last,
    // /Count): PDFKit schreibt Ketten, deren /Prev und /Last auf Kopien
    // zeigen – wer dort /Prev folgt, hängt den falschen Knoten aus.
    // Einträge ohne auflösbares Ziel bleiben.
    std::set<QPDFObjGen> keptPages;
    for (auto& page : order) { keptPages.insert(page.getObjectHandle().getObjGen()); }
    NamedDestScope destScope(doc->qpdf);   // N25: Lesezeichen ändern den Namensbaum nicht
    auto targetIsRemoved = [&](QPDFObjectHandle item) {
        QPDFObjectHandle dest = item.getKey("/Dest");
        if (dest.isNull()) {
            QPDFObjectHandle action = item.getKey("/A");
            if (action.isDictionary() && action.getKey("/S").isName()
                && action.getKey("/S").getName() == "/GoTo") {
                dest = action.getKey("/D");
            }
        }
        if (dest.isName() || dest.isString()) {
            std::string name = dest.isName() ? dest.getName() : dest.getStringValue();
            if (!name.empty() && name.front() == '/') { name.erase(name.begin()); }
            dest = lookup_named_dest(doc->qpdf, name);
        }
        if (dest.isDictionary() && dest.hasKey("/D")) { dest = dest.getKey("/D"); }
        QPDFObjectHandle target = (dest.isArray() && dest.getArrayNItems() > 0)
            ? dest.getArrayItem(0) : QPDFObjectHandle::newNull();
        return target.isDictionary() && !keptPages.count(target.getObjGen());
    };
    std::vector<QPDFObjectHandle> parents;
    QPDFObjectHandle outlines = doc->qpdf.getRoot().getKey("/Outlines");
    if (outlines.isDictionary()) { parents.push_back(outlines); }
    std::set<QPDFObjGen> visited;
    while (!parents.empty()) {
        QPDFObjectHandle parent = parents.back();
        parents.pop_back();
        std::vector<QPDFObjectHandle> kept;
        for (QPDFObjectHandle item = parent.getKey("/First"); item.isDictionary();
             item = item.getKey("/Next")) {
            if (item.isIndirect() && !visited.insert(item.getObjGen()).second) { break; }
            if (targetIsRemoved(item)) { continue; }
            kept.push_back(item);
            if (item.getKey("/First").isDictionary()) { parents.push_back(item); }
        }
        for (size_t k = 0; k < kept.size(); ++k) {
            kept[k].replaceKey("/Parent", parent);
            if (k > 0) { kept[k].replaceKey("/Prev", kept[k - 1]); } else { kept[k].removeKey("/Prev"); }
            if (k + 1 < kept.size()) { kept[k].replaceKey("/Next", kept[k + 1]); } else { kept[k].removeKey("/Next"); }
        }
        if (kept.empty()) {
            parent.removeKey("/First");
            parent.removeKey("/Last");
            if (parent.hasKey("/Count")) { parent.replaceKey("/Count", QPDFObjectHandle::newInteger(0)); }
        } else {
            parent.replaceKey("/First", kept.front());
            parent.replaceKey("/Last", kept.back());
            // Sichtbare Nachkommen zählen wir nicht neu; offen/zu (Vorzeichen)
            // bleibt, der Betrag ist die Zahl der direkten Kinder.
            QPDFObjectHandle count = parent.getKey("/Count");
            long long n = static_cast<long long>(kept.size());
            if (count.isInteger()) {
                parent.replaceKey("/Count", QPDFObjectHandle::newInteger(count.getIntValue() < 0 ? -n : n));
            }
        }
    }

    // Masterplan N1: Verweise auf entfernte Seiten kappen, Seiten leeren.
    std::vector<QPDFObjectHandle> removedPages;
    for (int i = 0; i < total; ++i) {
        if (!used.count(i)) { removedPages.push_back(pages[static_cast<size_t>(i)].getObjectHandle()); }
    }
    if (!removedPages.empty()) {
        n1_detach_removed_pages(doc->qpdf, removedPages, order, keptFields, removedFields);
    }

    FILE *tmpFile = QUtil::safe_fopen(tmp.c_str(), "wb");
    bool cancelled = false;
    try {
        Pl_StdioFile fileOut("pdfcore tmp output", tmpFile);
        Pl_CancelCheck cancelCheck(&fileOut, should_continue, context);
        QPDFWriter writer(doc->qpdf);
        writer.setOutputPipeline(&cancelCheck);
        std::shared_lock<std::shared_mutex> level(flate_level_mutex());
        writer.write();
    } catch (const WritePagesCancelled&) {
        cancelled = true;
    } catch (...) {
        fclose(tmpFile);
        std::remove(tmp.c_str());
        throw;
    }
    fclose(tmpFile);
    if (cancelled) {
        std::remove(tmp.c_str());
        return PDFCORE_ERR_CANCELLED;
    }
    // Masterplan N1 – Nachbedingung: kein Seitenobjekt außerhalb des
    // Seitenbaums. Sonst ist die Datei nicht auslieferbar; der Aufrufer baut
    // dann neu auf (wie 1.0.9).
    // Quelldokument vorher freigeben: Sonst liegen bei großen Dateien zwei
    // vollständig geladene Dokumente gleichzeitig im Speicher (gemessen an
    // 423 MB / 2.409 Seiten: 2,4 statt 1,3 GB).
    doc.reset();
    if (!n1_output_is_clean(tmp, password)) {
        std::remove(tmp.c_str());
        return PDFCORE_ERR_NEEDS_REBUILD;
    }
    } catch (const std::exception&) {
        // Der Umbau im Quelldokument ist an dieser Datei gescheitert (etwa
        // qpdf: „/Count is wrong after flattening pages tree“). Kein
        // Teilergebnis – der Aufrufer nimmt den Neuaufbau.
        std::remove(tmp.c_str());
        return PDFCORE_ERR_NEEDS_REBUILD;
    }
    std::remove(output_path);
    if (std::rename(tmp.c_str(), output_path) != 0) {
        std::remove(tmp.c_str());
        return PDFCORE_ERR_INTERNAL;
    }
    return PDFCORE_OK;
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

static int write_pages_impl(const char *const *source_paths,
                            const int *page_indices,
                            const int *rotations,
                            int count,
                            const char *output_path,
                            int remove_dangling_links,
                            const char *const *source_titles,
                            void (*on_page)(void *, int, int),
                            int (*should_continue)(void *),
                            void *context)
{
    if (!source_paths || !page_indices || !rotations || count <= 0 || !output_path) {
        return PDFCORE_ERR_OPEN;
    }
    // Abbruch-Abfrage; ohne Callback immer „weiter".
    auto wantsToContinue = [&]() -> bool {
        return !should_continue || should_continue(context) != 0;
    };
    try {
        QPDF out;
        out.emptyPDF();
        QPDFPageDocumentHelper outHelper(out);

        std::vector<std::unique_ptr<QPDF>> sources;
        std::map<std::string, size_t> byPath;
        std::map<std::string, int> byPathTotals;
        // (Quelle, Seiten-ObjGen) → kopiertes Handle im Ausgabedokument
        // (Phase 11). Masterplan E2: Der Schlüssel enthält die Quelle – zwei
        // gleich aufgebaute Quellen haben dieselben Objektnummern, und ein
        // Ziel aus B landete sonst auf der Seite aus A.
        std::map<std::pair<size_t, QPDFObjGen>, QPDFObjectHandle> copiedBySource;
        // Ausgabeseite → Quelle; je Quelle Titel und erste Ausgabeseite.
        std::map<QPDFObjGen, size_t> sourceOfOutputPage;
        std::vector<std::string> sourceTitles;
        std::vector<QPDFObjectHandle> firstOutputPageOfSource;

        auto sourceFor = [&](std::string const& path) -> QPDF& {
            auto it = byPath.find(path);
            if (it != byPath.end()) { return *sources[it->second]; }
            auto owned = std::make_unique<QPDF>();
            owned->processFile(path.c_str());
            // Vererbbare Attribute auf die Seiten materialisieren, damit beim
            // Kopieren nichts verloren geht.
            //
            // Geprüft und widerlegt: Der Aufruf ist NICHT die Ursache des
            // Textverlusts (Befund 15). Ohne ihn bleibt das Ergebnis
            // identisch – 242 statt 470 Wörter.
            QPDFPageDocumentHelper(*owned).pushInheritedAttributesToPage();
            byPathTotals[path] =
                static_cast<int>(QPDFPageDocumentHelper(*owned).getAllPages().size());
            sources.push_back(std::move(owned));
            byPath[path] = sources.size() - 1;
            return *sources.back();
        };

        for (int i = 0; i < count; ++i) {
            // Befund B11 – VOR jeder Seite fragen. Bis hierher ist nichts
            // geschrieben: Alle Quellen und das Ausgabedokument sind lokale
            // Objekte und werden beim Verlassen freigegeben.
            if (!wantsToContinue()) { return PDFCORE_ERR_CANCELLED; }

            std::string path(source_paths[i]);
            QPDF& src = sourceFor(path);
            size_t const srcIndex = byPath[path];
            if (sourceTitles.size() <= srcIndex) {
                std::string title;
                if (source_titles && source_titles[i]) {
                    title = source_titles[i];
                } else {
                    title = path.substr(path.find_last_of('/') + 1);
                    if (title.size() > 4 && title.compare(title.size() - 4, 4, ".pdf") == 0) {
                        title.erase(title.size() - 4);
                    }
                }
                sourceTitles.push_back(title);
                firstOutputPageOfSource.push_back(QPDFObjectHandle::newNull());
            }
            auto const& srcPages = src.getAllPages();
            int idx = page_indices[i];
            if (idx < 0 || idx >= static_cast<int>(srcPages.size())) {
                return PDFCORE_ERR_CHECK_FAILED;
            }

            QPDFObjectHandle original = srcPages[static_cast<size_t>(idx)];

            // Seiten über QPDFPageDocumentHelper kopieren, NICHT über
            // copyForeignObject.
            //
            // `copyForeignObject` kopiert den Objektbaum der Seite. Was dabei
            // verloren geht, sieht man nicht im Rendering, sondern im Text:
            // An einem arXiv-Paper wurde aus „In this paper, we introduce the
            // Inertial Manifold…" nach der Assemblierung
            // „Inthispaper,weintroducetheInertialManifold…", und die
            // ff-Ligatur in „Differential" wurde zu „Di!erential". Die Seite
            // sah unverändert aus, war aber nicht mehr durchsuchbar –
            // gezählt: 31 /ToUnicode-CMaps in der Quelle, 21 danach, während
            // die Zahl der Font-Objekte von 75 auf 93 stieg.
            //
            // `qpdf --pages` auf derselben Datei erhält den Text vollständig;
            // es benutzt intern diesen Weg. QPDFPageDocumentHelper::addPage
            // erkennt eine Seite aus einem fremden Dokument und übernimmt die
            // Kopie samt Ressourcenauflösung selbst.
            // Geprüft und verworfen: `removeUnreferencedResources()` vor dem
            // Kopieren verschlechtert das Ergebnis messbar – die
            // /ToUnicode-CMaps sanken von 21 auf 18, der Textverlust blieb
            // (Befund 15).
            outHelper.addPage(QPDFPageObjectHelper(original), false);
            QPDFObjectHandle copied = out.getAllPages().back();
            copiedBySource[{srcIndex, original.getObjGen()}] = copied;
            sourceOfOutputPage[copied.getObjGen()] = srcIndex;
            if (firstOutputPageOfSource[srcIndex].isNull()) { firstOutputPageOfSource[srcIndex] = copied; }

            // Effektive Basis-Rotation der Quelle + Plan-Rotation.
            int base = 0;
            QPDFObjectHandle rot = resolve_inheritable(original, "/Rotate");
            if (!rot.isNull() && rot.isInteger()) {
                base = static_cast<int>(rot.getNumericValue());
            }
            int combined = ((base + rotations[i]) % 360 + 360) % 360;
            copied.replaceKey("/Rotate", QPDFObjectHandle::newInteger(combined));

            // Fortschritt melden, nachdem die Seite wirklich kopiert ist.
            if (on_page) { on_page(context, i + 1, count); }
        }

        outHelper.pushInheritedAttributesToPage();

        // AcroForm rekonstruieren.
        //
        // `copyForeignObject` bringt die Widget-Annotationen mit, aber nicht
        // den Dokument-Level-/AcroForm-Baum. Ohne ihn verlieren die Widgets
        // ihre über /Parent geerbten /FT- und /T-Werte: Die Felder heißen
        // dann nicht mehr, haben keinen Typ und sind praktisch weg.
        // Aufgebaut wird aus den TATSÄCHLICH kopierten Widgets, damit keine
        // Felder von nicht übernommenen Seiten zurückbleiben.
        {
            std::set<QPDFObjGen> rootFields;
            std::vector<QPDFObjectHandle> fields;
            for (auto const& page : out.getAllPages()) {
                QPDFObjectHandle annots = page.getKey("/Annots");
                if (!annots.isArray()) { continue; }
                for (auto const& a : annots.getArrayAsVector()) {
                    if (a.isNull() || !a.isDictionary()) { continue; }
                    QPDFObjectHandle st = a.getKey("/Subtype");
                    if (!(st.isName() && st.getName() == "/Widget")) { continue; }
                    // Zur Wurzel der Feldkette aufsteigen: Das ist der
                    // Eintrag, der in /AcroForm→/Fields gehört.
                    QPDFObjectHandle node = a;
                    int guard = 0;
                    while (guard++ < 32) {
                        QPDFObjectHandle parent = node.getKey("/Parent");
                        if (parent.isNull() || !parent.isDictionary()) { break; }
                        // Die Seite selbst ist kein Feld-Parent.
                        QPDFObjectHandle parentType = parent.getKey("/Type");
                        if (parentType.isName() && parentType.getName() == "/Page") { break; }
                        node = parent;
                    }
                    if (!node.isIndirect()) { continue; }
                    if (rootFields.insert(node.getObjGen()).second) {
                        fields.push_back(node);
                    }
                }
            }

            // --- Namenskollisionen auflösen -----------------------------
            //
            // Zwei Quelldokumente können ein Feld gleichen Namens tragen.
            // Bleiben beide so, überschreiben sich Eingaben gegenseitig – es
            // sind aus Sicht des Formulars dasselbe Feld.
            //
            // Umbenannt wird auf FELD-Ebene, nicht auf Widget-Ebene: Ein Feld
            // mit mehreren Erscheinungsstellen ist EIN Feld (Plan 4.5). Die
            // Sammlung oben steigt zur Feldwurzel auf und dedupliziert über
            // die Objektidentität – zwei Widgets desselben Feldes ergeben
            // deshalb genau einen Eintrag und werden nie getrennt.
            //
            // Zuvor lief dieser Schritt über `PDFDocument.write(to:)` in
            // Swift. Ein PDFKit-Schreibvorgang zerstört die
            // /ToUnicode-Abbildungen von Type1-Fonts – gemessen beim
            // Zusammenführen zweier Formulare: 2 CMaps vorher, 0 danach
            // (Befund 15).
            {
                std::map<std::string, int> seen;
                for (auto& field : fields) {
                    QPDFObjectHandle t = field.getKey("/T");
                    if (!t.isString()) { continue; }
                    std::string name = t.getUTF8Value();

                    auto it = seen.find(name);
                    if (it == seen.end()) {
                        seen[name] = 1;
                        continue;
                    }
                    // Nächsten freien Namen suchen: name_2, name_3, …
                    int suffix = it->second + 1;
                    std::string candidate;
                    do {
                        candidate = name + "_" + std::to_string(suffix);
                        ++suffix;
                    } while (seen.count(candidate) > 0);
                    it->second = suffix - 1;
                    seen[candidate] = 1;
                    field.replaceKey("/T", QPDFObjectHandle::newUnicodeString(candidate));
                }
            }

            if (!fields.empty()) {
                QPDFObjectHandle acro = QPDFObjectHandle::newDictionary();
                QPDFObjectHandle fieldArray = QPDFObjectHandle::newArray();
                for (auto const& f : fields) { fieldArray.appendItem(f); }
                acro.replaceKey("/Fields", fieldArray);

                // copyForeignObject verlangt ein INDIREKTES Objekt. /DA, /Q
                // und /DR-Unterwörterbücher stehen oft direkt im Dictionary –
                // sie werden über ein indirektes Hilfsobjekt übertragen.
                auto copyIn = [&](QPDF& src, QPDFObjectHandle v) {
                    return v.isIndirect() ? out.copyForeignObject(v)
                                          : out.copyForeignObject(src.makeIndirectObject(v));
                };
                // /DA, /Q, /NeedAppearances, /SigFlags: der erste Wert gilt.
                // /DR (Masterplan E2): aus ALLEN Quellen vereinigt – Felder
                // der zweiten Quelle verloren sonst ihre Schrift. Gleichnamige
                // Einträge: der erste gilt.
                QPDFObjectHandle mergedDR = QPDFObjectHandle::newDictionary();
                for (auto const& src : sources) {
                    QPDFObjectHandle srcAcro = src->getRoot().getKey("/AcroForm");
                    if (srcAcro.isNull() || !srcAcro.isDictionary()) { continue; }
                    for (char const* key : {"/DA", "/Q", "/NeedAppearances", "/SigFlags"}) {
                        QPDFObjectHandle v = srcAcro.getKey(key);
                        if (v.isNull() || acro.hasKey(key)) { continue; }
                        acro.replaceKey(key, copyIn(*src, v));
                    }
                    QPDFObjectHandle dr = srcAcro.getKey("/DR");
                    if (!dr.isDictionary()) { continue; }
                    for (auto const& category : dr.getKeys()) {
                        QPDFObjectHandle srcSub = dr.getKey(category);
                        if (!srcSub.isDictionary()) {
                            if (!mergedDR.hasKey(category) && !srcSub.isNull()) {
                                mergedDR.replaceKey(category, copyIn(*src, srcSub));
                            }
                            continue;
                        }
                        QPDFObjectHandle outSub = mergedDR.getKey(category);
                        if (!outSub.isDictionary()) {
                            outSub = QPDFObjectHandle::newDictionary();
                            mergedDR.replaceKey(category, outSub);
                        }
                        for (auto const& entry : srcSub.getKeys()) {
                            if (outSub.hasKey(entry)) { continue; }
                            QPDFObjectHandle v = srcSub.getKey(entry);
                            if (v.isNull()) { continue; }
                            outSub.replaceKey(entry, copyIn(*src, v));
                        }
                    }
                }
                if (!mergedDR.getKeys().empty()) { acro.replaceKey("/DR", mergedDR); }
                out.getRoot().replaceKey("/AcroForm", out.makeIndirectObject(acro));
            }
        }

        // --- Named Destinations übertragen ---------------------------------
        //
        // Ohne das Zielverzeichnis ist JEDER interne Verweis unauflösbar. Die
        // dangling-Politik unten entfernt ihn daraufhin – und ein Dokument
        // verliert sämtliche Querverweise, obwohl beide Seiten übernommen
        // wurden. Gemessen an einem CVPR-Paper: 187 Link-Annotationen in der
        // Quelle, 2 nach `merge`; `qpdf --pages` auf derselben Datei erhält
        // alle 187.
        //
        // Übernommen wird ein Ziel nur, wenn die Seite, auf die es zeigt,
        // auch im Ausgabedokument liegt.
        //
        // Masterplan E2: Bei mehreren Quellen bekommt jeder Name die Vorsilbe
        // seiner Quelle („s2:sec“), und die Verweise dieser Quelle ziehen mit
        // – sonst sprang ein Verweis aus B auf das gleichnamige Ziel in A.
        // Der Baum wird sortiert geschrieben (PDF 32000-1, 7.9.6).
        bool const multiSource = sources.size() > 1;
        auto prefixFor = [&](size_t k) {
            return multiSource ? "s" + std::to_string(k + 1) + ":" : std::string();
        };
        if (multiSource) {
            std::set<QPDFObjGen> renamed;
            auto prefixed = [&](QPDFObjectHandle target, size_t k) -> QPDFObjectHandle {
                if (!(target.isString() || target.isName())) { return QPDFObjectHandle::newNull(); }
                std::string name = target.isName() ? target.getName() : target.getStringValue();
                if (target.isName() && !name.empty() && name.front() == '/') { name.erase(name.begin()); }
                return QPDFObjectHandle::newString(prefixFor(k) + name);
            };
            for (auto const& page : out.getAllPages()) {
                auto owner = sourceOfOutputPage.find(page.getObjGen());
                if (owner == sourceOfOutputPage.end()) { continue; }
                QPDFObjectHandle annots = page.getKey("/Annots");
                if (!annots.isArray()) { continue; }
                for (auto a : annots.getArrayAsVector()) {
                    if (!a.isDictionary()) { continue; }
                    if (a.isIndirect() && !renamed.insert(a.getObjGen()).second) { continue; }
                    QPDFObjectHandle st = a.getKey("/Subtype");
                    if (!(st.isName() && st.getName() == "/Link")) { continue; }
                    QPDFObjectHandle renamedDest = prefixed(a.getKey("/Dest"), owner->second);
                    if (!renamedDest.isNull()) { a.replaceKey("/Dest", renamedDest); continue; }
                    QPDFObjectHandle action = a.getKey("/A");
                    if (action.isDictionary() && action.getKey("/S").isName()
                        && action.getKey("/S").getName() == "/GoTo") {
                        QPDFObjectHandle d = prefixed(action.getKey("/D"), owner->second);
                        if (!d.isNull()) { action.replaceKey("/D", d); }
                    }
                }
            }
        }
        {
            std::set<QPDFObjGen> outputPageGens;
            for (auto const& op : out.getAllPages()) {
                outputPageGens.insert(op.getObjGen());
            }
            // Sortiert nach Bytes (std::string vergleicht wie memcmp).
            std::map<std::string, QPDFObjectHandle> destsByName;

            // Ein Ziel aus Quelle k übernehmen (Namensbaum und /Dests-Wörterbuch).
            auto takeDest = [&](size_t k, std::string const& name, QPDFObjectHandle dest) {
                if (dest.isDictionary() && dest.hasKey("/D")) {
                    dest = dest.getKey("/D");
                }
                if (!dest.isArray()) { return; }
                auto dv = dest.getArrayAsVector();
                if (dv.empty() || !dv[0].isIndirect()) { return; }
                auto it = copiedBySource.find({k, dv[0].getObjGen()});
                if (it == copiedBySource.end()) { return; }
                if (!outputPageGens.count(it->second.getObjGen())) { return; }
                std::string const outName = prefixFor(k) + name;
                if (destsByName.count(outName)) { return; }

                // Zielarray im AUSGABE-Dokument neu aufbauen: Das erste
                // Element ist die kopierte Seite, der Rest (Zoom) wird übernommen.
                QPDFObjectHandle newDest = QPDFObjectHandle::newArray();
                newDest.appendItem(it->second);
                for (size_t j = 1; j < dv.size(); ++j) {
                    newDest.appendItem(dv[j].isIndirect()
                        ? out.copyForeignObject(dv[j])
                        : dv[j].shallowCopy());
                }
                destsByName.emplace(outName, newDest);
            };

            for (size_t k = 0; k < sources.size(); ++k) {
                QPDF& src = *sources[k];
                // Form 1 (PDF 1.2+): /Root /Names /Dests – ein Namensbaum.
                // Iterativ (Masterplan D1); Rohbytes der Namen bleiben.
                QPDFObjectHandle names = src.getRoot().getKey("/Names");
                if (names.isDictionary()) {
                    std::vector<std::pair<QPDFObjectHandle, int>> stack{{names.getKey("/Dests"), 0}};
                    std::set<QPDFObjGen> seenNodes;
                    while (!stack.empty()) {
                        auto [node, depth] = stack.back();
                        stack.pop_back();
                        if (!node.isDictionary() || depth > 32) { continue; }
                        if (node.isIndirect() && !seenNodes.insert(node.getObjGen()).second) { continue; }
                        QPDFObjectHandle arr = node.getKey("/Names");
                        if (arr.isArray()) {
                            auto v = arr.getArrayAsVector();
                            for (size_t i = 0; i + 1 < v.size(); i += 2) {
                                if (v[i].isString()) { takeDest(k, v[i].getStringValue(), v[i + 1]); }
                            }
                        }
                        QPDFObjectHandle kids = node.getKey("/Kids");
                        if (kids.isArray()) {
                            for (auto const& kid : kids.getArrayAsVector()) { stack.emplace_back(kid, depth + 1); }
                        }
                    }
                }

                // Form 2 (PDF 1.1): /Root /Dests – ein flaches Wörterbuch.
                //
                // Ohne diesen Zweig blieben die Ziele solcher Dokumente
                // zurück, jeder interne Verweis wurde unauflösbar, und die
                // dangling-Politik entfernte ihn folgerichtig: An
                // `1409.1556.pdf` überlebten von 275 Link-Annotationen ganze 3.
                QPDFObjectHandle legacy = src.getRoot().getKey("/Dests");
                if (!legacy.isNull() && legacy.isDictionary()) {
                    for (auto const& key : legacy.getKeys()) {
                        std::string name = key;
                        if (!name.empty() && name.front() == '/') {
                            name.erase(name.begin());
                        }
                        takeDest(k, name, legacy.getKey(key));
                    }
                }
            }

            if (!destsByName.empty()) {
                QPDFObjectHandle destNames = QPDFObjectHandle::newArray();
                for (auto const& [name, dest] : destsByName) {
                    destNames.appendItem(QPDFObjectHandle::newString(name));
                    destNames.appendItem(dest);
                }
                QPDFObjectHandle destsNode = QPDFObjectHandle::newDictionary();
                destsNode.replaceKey("/Names", destNames);
                QPDFObjectHandle namesDict = out.getRoot().getKey("/Names");
                if (!namesDict.isDictionary()) {
                    namesDict = QPDFObjectHandle::newDictionary();
                }
                namesDict.replaceKey("/Dests", out.makeIndirectObject(destsNode));
                out.getRoot().replaceKey("/Names", out.makeIndirectObject(namesDict));
            }
        }

        // --- Lesezeichen aller Quellen (Masterplan E2) -----------------------
        //
        // Je Quelle ein Eintrag mit dem Dateinamen (zeigt auf ihre erste
        // Seite), darunter ihre Gliederung. Einträge, deren Zielseite nicht
        // übernommen wurde, entfallen – außer sie tragen noch Unterpunkte.
        // Nur, wenn mindestens eine Quelle Lesezeichen hat.
        if (multiSource) {
            struct Node {
                std::string title;           // Rohbytes des PDF-Strings
                bool unicodeTitle = false;
                // Ausdrücklich null: ein uninitialisiertes Handle ist NICHT isNull().
                QPDFObjectHandle dest = QPDFObjectHandle::newNull();
                int parent = -1;
                std::vector<int> children;
                bool kept = false;
            };
            std::vector<Node> nodes;
            std::vector<int> groups;
            bool anyOutlines = false;
            for (size_t k = 0; k < sources.size(); ++k) {
                QPDFObjectHandle outlines = sources[k]->getRoot().getKey("/Outlines");
                if (outlines.isDictionary() && outlines.getKey("/First").isDictionary()) { anyOutlines = true; }
            }
            if (anyOutlines) {
                for (size_t k = 0; k < sources.size(); ++k) {
                    QPDF& src = *sources[k];
                    QPDFObjectHandle outlines = src.getRoot().getKey("/Outlines");
                    bool const hasOwn = outlines.isDictionary() && outlines.getKey("/First").isDictionary();
                    if (sourceTitles[k].empty() && !hasOwn) { continue; }
                    Node group;
                    group.title = sourceTitles[k];
                    group.unicodeTitle = true;
                    if (!firstOutputPageOfSource[k].isNull()) {
                        QPDFObjectHandle d = QPDFObjectHandle::newArray();
                        d.appendItem(firstOutputPageOfSource[k]);
                        d.appendItem(QPDFObjectHandle::newName("/XYZ"));
                        d.appendItem(QPDFObjectHandle::newNull());
                        d.appendItem(QPDFObjectHandle::newNull());
                        d.appendItem(QPDFObjectHandle::newNull());
                        group.dest = d;
                    }
                    int const groupIndex = static_cast<int>(nodes.size());
                    nodes.push_back(group);
                    groups.push_back(groupIndex);
                    if (!hasOwn) { continue; }

                    // Iterativ: (erstes Kind der Kette, Elternknoten).
                    std::vector<std::pair<QPDFObjectHandle, int>> work{{outlines.getKey("/First"), groupIndex}};
                    std::set<QPDFObjGen> visited;
                    NamedDestScope destScope(src);   // N25
                    while (!work.empty()) {
                        auto [item, parent] = work.back();
                        work.pop_back();
                        for (; item.isDictionary(); item = item.getKey("/Next")) {
                            if (item.isIndirect() && !visited.insert(item.getObjGen()).second) { break; }
                            if (nodes.size() > 100000) { break; }
                            Node n;
                            QPDFObjectHandle t = item.getKey("/Title");
                            if (t.isString()) { n.title = t.getUTF8Value(); n.unicodeTitle = true; }
                            QPDFObjectHandle dest = item.getKey("/Dest");
                            if (dest.isNull()) {
                                QPDFObjectHandle action = item.getKey("/A");
                                if (action.isDictionary() && action.getKey("/S").isName()
                                    && action.getKey("/S").getName() == "/GoTo") {
                                    dest = action.getKey("/D");
                                }
                            }
                            if (dest.isName() || dest.isString()) {
                                std::string name = dest.isName() ? dest.getName() : dest.getStringValue();
                                if (dest.isName() && !name.empty() && name.front() == '/') { name.erase(name.begin()); }
                                dest = lookup_named_dest(src, name);
                            }
                            if (dest.isDictionary() && dest.hasKey("/D")) { dest = dest.getKey("/D"); }
                            if (dest.isArray() && dest.getArrayNItems() > 0 && dest.getArrayItem(0).isIndirect()) {
                                auto it = copiedBySource.find({k, dest.getArrayItem(0).getObjGen()});
                                if (it != copiedBySource.end()) {
                                    QPDFObjectHandle d = QPDFObjectHandle::newArray();
                                    d.appendItem(it->second);
                                    auto dv = dest.getArrayAsVector();
                                    for (size_t j = 1; j < dv.size(); ++j) {
                                        d.appendItem(dv[j].isIndirect() ? QPDFObjectHandle::newNull() : dv[j].shallowCopy());
                                    }
                                    n.dest = d;
                                }
                            }
                            n.parent = parent;
                            int const index = static_cast<int>(nodes.size());
                            nodes.push_back(n);
                            nodes[static_cast<size_t>(parent)].children.push_back(index);
                            if (item.getKey("/First").isDictionary()) {
                                work.emplace_back(item.getKey("/First"), index);
                            }
                        }
                    }
                }
                // Kinder entstehen nach ihren Eltern: rückwärts entscheiden.
                for (size_t i = nodes.size(); i-- > 0;) {
                    Node& n = nodes[i];
                    bool keptChild = false;
                    for (int c : n.children) { keptChild = keptChild || nodes[static_cast<size_t>(c)].kept; }
                    n.kept = !n.dest.isNull() || keptChild || n.parent < 0;
                }
                std::vector<QPDFObjectHandle> made(nodes.size());
                for (size_t i = 0; i < nodes.size(); ++i) {
                    if (!nodes[i].kept) { continue; }
                    QPDFObjectHandle item = QPDFObjectHandle::newDictionary();
                    item.replaceKey("/Title", QPDFObjectHandle::newUnicodeString(nodes[i].title));
                    if (!nodes[i].dest.isNull()) { item.replaceKey("/Dest", nodes[i].dest); }
                    made[i] = out.makeIndirectObject(item);
                }
                QPDFObjectHandle root = QPDFObjectHandle::newDictionary();
                root.replaceKey("/Type", QPDFObjectHandle::newName("/Outlines"));
                QPDFObjectHandle rootRef = out.makeIndirectObject(root);
                auto link = [&](QPDFObjectHandle parent, std::vector<int> const& kids, bool closed) {
                    std::vector<QPDFObjectHandle> kept;
                    for (int c : kids) {
                        if (nodes[static_cast<size_t>(c)].kept) { kept.push_back(made[static_cast<size_t>(c)]); }
                    }
                    for (size_t j = 0; j < kept.size(); ++j) {
                        kept[j].replaceKey("/Parent", parent);
                        if (j > 0) { kept[j].replaceKey("/Prev", kept[j - 1]); }
                        if (j + 1 < kept.size()) { kept[j].replaceKey("/Next", kept[j + 1]); }
                    }
                    if (kept.empty()) { return; }
                    parent.replaceKey("/First", kept.front());
                    parent.replaceKey("/Last", kept.back());
                    long long const n = static_cast<long long>(kept.size());
                    parent.replaceKey("/Count", QPDFObjectHandle::newInteger(closed ? -n : n));
                };
                link(rootRef, groups, false);
                for (size_t i = 0; i < nodes.size(); ++i) {
                    if (nodes[i].kept && !nodes[i].children.empty()) {
                        link(made[i], nodes[i].children, true);
                    }
                }
                if (rootRef.getKey("/First").isDictionary()) {
                    out.getRoot().replaceKey("/Outlines", rootRef);
                }
            }
        }

        if (remove_dangling_links) {
            // Phase-11-Policy direkt im Ausgabedokument.
            auto pages = out.getAllPages();
            // N25: Ziele über einen Index und eine Seitenmenge prüfen statt je
            // Link den Namensbaum und alle Seiten abzulaufen.
            NamedDestScope destScope(out);
            std::set<QPDFObjGen> outPageGens;
            for (auto const& op : pages) { outPageGens.insert(op.getObjGen()); }
            int removedTotal = 0;
            for (auto& p : pages) {
                QPDFObjectHandle annots = p.getKey("/Annots");
                if (!annots.isArray()) { continue; }
                auto items = annots.getArrayAsVector();
                std::vector<size_t> toErase;
                for (size_t i = 0; i < items.size(); ++i) {
                    auto const& a = items[i];
                    if (a.isNull() || !a.isDictionary()) { continue; }
                    QPDFObjectHandle st = a.getKey("/Subtype");
                    if (!(st.isName() && st.getName() == "/Link")) { continue; }
                    bool internalLink = false;
                    QPDFObjectHandle target = QPDFObjectHandle::newNull();
                    if (a.hasKey("/Dest")) { internalLink = true; target = a.getKey("/Dest"); }
                    else if (a.hasKey("/A")) {
                        QPDFObjectHandle action = a.getKey("/A");
                        if (action.isDictionary()
                            && action.getKey("/S").isName()
                            && action.getKey("/S").getName() == "/GoTo") {
                            internalLink = true;
                            target = action.getKey("/D");
                        }
                    }
                    if (!internalLink) { continue; }
                    bool dangling = true;
                    if (target.isArray()) {
                        auto v = target.getArrayAsVector();
                        if (!v.empty() && v[0].isIndirect()) {
                            if (outPageGens.count(v[0].getObjGen())) { dangling = false; }
                        }
                    } else if (target.isString() || target.isName()) {
                        // Named Destination: Ziel muss auflösbar UND im Output vorhanden sein.
                        std::string name = target.isName()
                            ? target.getName() : target.getStringValue();
                        if (!name.empty() && name.front() == '/') { name.erase(name.begin()); }
                        QPDFObjectHandle v = lookup_named_dest(out, name);
                        if (v.isArray()) {
                            auto vv = v.getArrayAsVector();
                            if (!vv.empty() && vv[0].isIndirect()) {
                                if (outPageGens.count(vv[0].getObjGen())) { dangling = false; }
                            }
                        }
                    }
                    if (dangling) { toErase.push_back(i); }
                }
                for (auto it = toErase.rbegin(); it != toErase.rend(); ++it) {
                    annots.eraseItem(static_cast<int>(*it));
                    ++removedTotal;
                }
            }
            (void)removedTotal;
        }

        if (!wantsToContinue()) { return PDFCORE_ERR_CANCELLED; }

        // Schreiben in eine Temp-Datei neben dem Ziel; erst nach Erfolg wird
        // umbenannt. Ein Abbruch oder Fehler mittendrin lässt deshalb nie
        // eine halbe Datei unter dem Zielpfad zurück.
        //
        // Befund B11: Der Output läuft über eine eigene Pipeline
        // (Pl_CancelCheck → Pl_StdioFile), nicht über setOutputFilename –
        // nur so lässt sich der Writer in der Schreibphase unterbrechen.
        // Die Pipeline-Kette ist dieselbe wie bei setOutputFilename
        // (dort steht ebenfalls ein Pl_StdioFile am Ende); die Bytes des
        // Ergebnisses sind identisch, bis auf das zweite /ID-Wort, in das
        // qpdf ohnehin Uhrzeit und Dateinamen mischt.
        std::string tmp = std::string(output_path) + ".pdfcore-tmp";
        FILE *tmpFile = QUtil::safe_fopen(tmp.c_str(), "wb");
        bool cancelled = false;
        try {
            Pl_StdioFile fileOut("pdfcore tmp output", tmpFile);
            Pl_CancelCheck cancelCheck(&fileOut, should_continue, context);
            QPDFWriter writer(out);
            writer.setOutputPipeline(&cancelCheck);
            std::shared_lock<std::shared_mutex> level(flate_level_mutex());
            writer.write();
        } catch (const WritePagesCancelled&) {
            cancelled = true;
        } catch (...) {
            fclose(tmpFile);
            std::remove(tmp.c_str());
            throw;
        }
        fclose(tmpFile);
        if (cancelled) {
            std::remove(tmp.c_str());
            return PDFCORE_ERR_CANCELLED;
        }
        std::remove(output_path);
        if (std::rename(tmp.c_str(), output_path) != 0) {
            std::remove(tmp.c_str());
            return PDFCORE_ERR_INTERNAL;
        }
        return PDFCORE_OK;
    } catch (const QPDFExc&) {
        return PDFCORE_ERR_OPEN;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
}

// ============================================================================
// Epic Phase 11 – Internal Links & Dangling-Policy
// ============================================================================

namespace {


} // namespace

int pdfcore_internal_link_targets(pdfcore_document_t *doc,
                                  int **out_indices, int *count)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !out_indices || !count) { return -1; }
    *count = 0;
    try {
        NamedDestScope destScope(doc->qpdf);   // N25
        auto pages = doc->qpdf.getAllPages();
        std::vector<std::pair<int, int>> results; // (pageIndexOfAnnot, target)

        int pageIndex = 0;
        for (auto const& p : pages) {
            QPDFObjectHandle annots = p.getKey("/Annots");
            if (annots.isArray()) {
                for (auto const& a : annots.getArrayAsVector()) {
                    if (a.isNull() || !a.isDictionary()) { continue; }
                    QPDFObjectHandle st = a.getKey("/Subtype");
                    if (!(st.isName() && st.getName() == "/Link")) { continue; }

                    QPDFObjectHandle dest = a.getKey("/Dest");
                    QPDFObjectHandle action = QPDFObjectHandle::newNull();
                    bool isInternal = false;
                    QPDFObjectHandle target = QPDFObjectHandle::newNull();

                    if (!dest.isNull()) { isInternal = true; target = dest; }
                    else if (a.hasKey("/A")) {
                        action = a.getKey("/A");
                        if (action.isDictionary()
                            && action.getKey("/S").isName()
                            && action.getKey("/S").getName() == "/GoTo") {
                            isInternal = true;
                            target = action.getKey("/D");
                        }
                    }

                    if (!isInternal) {
                        results.emplace_back(pageIndex, -2);   // extern
                        continue;
                    }

                    QPDFObjectHandle pageRef = QPDFObjectHandle::newNull();
                    if (target.isArray()) {
                        auto v = target.getArrayAsVector();
                        if (!v.empty()) { pageRef = v[0]; }
                    } else if (target.isString() || target.isName()) {
                        std::string name = target.isName()
                            ? target.getName() : target.getStringValue();
                        if (!name.empty() && name.front() == '/') { name.erase(name.begin()); }
                        pageRef = lookup_named_dest(doc->qpdf, name);
                        if (pageRef.isArray()) {
                            auto v = pageRef.getArrayAsVector();
                            if (!v.empty()) { pageRef = v[0]; }
                        }
                    }

                    int resolved = -1;
                    if (!pageRef.isNull() && pageRef.isIndirect()) {
                        QPDFObjGen og = pageRef.getObjGen();
                        for (size_t pi = 0; pi < pages.size(); ++pi) {
                            if (pages[pi].getObjGen() == og) {
                                resolved = static_cast<int>(pi);
                                break;
                            }
                        }
                    }
                    results.emplace_back(pageIndex, resolved);
                }
            }
            ++pageIndex;
        }

        int n = static_cast<int>(results.size());
        auto arr = static_cast<int *>(malloc(sizeof(int) * (n > 0 ? n : 1)));
        if (!arr) { return -1; }
        for (int i = 0; i < n; ++i) { arr[i] = results[static_cast<size_t>(i)].second; }
        *out_indices = arr;
        *count = n;
        return 0;
    } catch (...) {
        return -1;
    }
    PDFCORE_GUARD_END(-1)
}

int pdfcore_remove_dangling_link_annots(pdfcore_document_t *doc, int *removed)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return -1; }
    if (removed) { *removed = 0; }
    try {
        NamedDestScope destScope(doc->qpdf);   // N25: entfernt nur Links, keine Ziele
        int removedTotal = 0;
        for (auto& p : doc->qpdf.getAllPages()) {
            QPDFObjectHandle annots = p.getKey("/Annots");
            if (!annots.isArray()) { continue; }
            auto items = annots.getArrayAsVector();
            std::vector<size_t> toErase;
            for (size_t i = 0; i < items.size(); ++i) {
                auto const& a = items[i];
                if (a.isNull() || !a.isDictionary()) { continue; }
                QPDFObjectHandle st = a.getKey("/Subtype");
                if (!(st.isName() && st.getName() == "/Link")) { continue; }

                bool internalLink = false;
                QPDFObjectHandle target = QPDFObjectHandle::newNull();
                if (a.hasKey("/Dest")) { internalLink = true; target = a.getKey("/Dest"); }
                else if (a.hasKey("/A")) {
                    QPDFObjectHandle action = a.getKey("/A");
                    if (action.isDictionary()
                        && action.getKey("/S").isName()
                        && action.getKey("/S").getName() == "/GoTo") {
                        internalLink = true;
                        target = action.getKey("/D");
                    }
                }
                if (!internalLink) { continue; }

                QPDFObjectHandle pageRef = QPDFObjectHandle::newNull();
                if (target.isArray()) {
                    auto v = target.getArrayAsVector();
                    if (!v.empty()) { pageRef = v[0]; }
                } else if (target.isString() || target.isName()) {
                    std::string name = target.isName()
                        ? target.getName() : target.getStringValue();
                    if (!name.empty() && name.front() == '/') { name.erase(name.begin()); }
                    pageRef = lookup_named_dest(doc->qpdf, name);
                    if (pageRef.isArray()) {
                        auto v = pageRef.getArrayAsVector();
                        if (!v.empty()) { pageRef = v[0]; }
                    }
                }

                bool dangling = true;
                if (!pageRef.isNull() && pageRef.isIndirect()) {
                    QPDFObjGen og = pageRef.getObjGen();
                    for (auto const& op : doc->qpdf.getAllPages()) {
                        if (op.getObjGen() == og) { dangling = false; break; }
                    }
                }
                if (dangling) { toErase.push_back(i); }
            }
            // Von hinten löschen, Indizes bleiben stabil.
            for (auto it = toErase.rbegin(); it != toErase.rend(); ++it) {
                annots.eraseItem(static_cast<int>(*it));
                ++removedTotal;
            }
        }
        if (removed) { *removed = removedTotal; }
        return 0;
    } catch (...) {
        return -1;
    }
    PDFCORE_GUARD_END(-1)
}

int pdfcore_remove_page_thumbs(pdfcore_document_t *doc, int *removed)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return -1; }
    if (removed) { *removed = 0; }
    try {
        int removedTotal = 0;
        for (auto const& p : doc->qpdf.getAllPages()) {
            // Nur direkte Page-Dicts anfassen; geerbte /Thumb gibt es nicht
            // (Thumb ist page-level, nicht vererbbar). Die Kopie teilt das
            // Objekt (Handle-Semantik) – removeKey wirkt auf die Seite.
            // removeKey ohne den Schlüssel wäre ein No-op, aber hasKey
            // macht die Zählung exakt.
            QPDFObjectHandle page = p;
            if (page.hasKey("/Thumb")) {
                page.removeKey("/Thumb");
                ++removedTotal;
            }
        }
        if (removed) { *removed = removedTotal; }
        return 0;
    } catch (...) {
        return -1;
    }
    PDFCORE_GUARD_END(-1)
}


int pdfcore_save(pdfcore_document_t *doc, const char *path)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !path) { return PDFCORE_ERR_OPEN; }
    try {
        // Nie in die Quelldatei schreiben – qpdf liest lazy daraus.
        std::string tmp = std::string(path) + ".pdfcore-tmp";
        {
            QPDFWriter writer(doc->qpdf);
            writer.setOutputFilename(tmp.c_str());
            std::shared_lock<std::shared_mutex> level(flate_level_mutex());
            writer.write();
        }
        std::remove(path);
        if (std::rename(tmp.c_str(), path) != 0) {
            std::remove(tmp.c_str());
            return PDFCORE_ERR_INTERNAL;
        }
        return PDFCORE_OK;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_save_single_page(pdfcore_document_t *doc, int page_index, const char *path)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !path || page_index < 0) { return PDFCORE_ERR_OPEN; }
    try {
        std::vector<QPDFObjectHandle> pages = doc->qpdf.getAllPages();
        if (static_cast<size_t>(page_index) >= pages.size()) {
            return PDFCORE_ERR_INTERNAL;
        }
        QPDF single;
        single.emptyPDF();
        QPDFPageDocumentHelper dst_pages(single);
        dst_pages.addPage(single.copyForeignObject(pages[static_cast<size_t>(page_index)]), false);

        std::string tmp = std::string(path) + ".pdfcore-tmp";
        {
            QPDFWriter writer(single);
            writer.setOutputFilename(tmp.c_str());
            writer.setObjectStreamMode(qpdf_o_disable);
            writer.setCompressStreams(false);
            writer.write();
        }
        std::remove(path);
        if (std::rename(tmp.c_str(), path) != 0) {
            std::remove(tmp.c_str());
            return PDFCORE_ERR_INTERNAL;
        }
        return PDFCORE_OK;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

namespace {
// This context is scoped to one bridge save on the owning thread. Default
// QPDFWriter calls (including encryption/linearization) retain upstream behavior.
class StructureWriterScope;
thread_local StructureWriterScope* structureWriter = nullptr;

// Count is an xref-table statistic, not a walk/serialization of the tag graph.
// Packing paid off on tagged reports, but not on small image/product lists.
constexpr bool structurePackingWorthwhile(size_t objectCount, bool tagged) {
    return tagged ? objectCount >= 50000 : objectCount >= 100000;
}
static_assert(!structurePackingWorthwhile(49999, true));
static_assert(structurePackingWorthwhile(50000, true));
static_assert(!structurePackingWorthwhile(99999, false));
static_assert(structurePackingWorthwhile(100000, false));

class StructureWriterScope {
    StructureWriterScope* previous_;
    libdeflate_compressor* encoder_ = nullptr;
public:
    explicit StructureWriterScope(bool enabled) : previous_(structureWriter) {
        structureWriter = enabled ? this : nullptr;
    }
    ~StructureWriterScope() {
        structureWriter = previous_;
        if (encoder_) { libdeflate_free_compressor(encoder_); }
    }
    StructureWriterScope(StructureWriterScope const&) = delete;
    StructureWriterScope& operator=(StructureWriterScope const&) = delete;

    bool pack(std::string& bytes) {
        // Bound additional codec buffers, not qpdf's document/object storage.
        // Large exceptional streams stay on qpdf's streaming zlib path.
        if (bytes.empty() || bytes.size() > 8 * 1024 * 1024) { return false; }
        try {
            if (!encoder_) { encoder_ = libdeflate_alloc_compressor(10); }
            if (!encoder_) { return false; }
            std::string packed(libdeflate_zlib_compress_bound(encoder_, bytes.size()), '\0');
            size_t n = libdeflate_zlib_compress(encoder_, bytes.data(), bytes.size(),
                                              packed.data(), packed.size());
            if (!n) { return false; }
            packed.resize(n);
            std::string check(bytes.size(), '\0');
            uLongf decoded = static_cast<uLongf>(check.size());
            if (uncompress(reinterpret_cast<Bytef*>(check.data()), &decoded,
                           reinterpret_cast<Bytef const*>(packed.data()),
                           static_cast<uLong>(packed.size())) != Z_OK
                || decoded != bytes.size() || check != bytes) {
                return false;
            }
            bytes.swap(packed);
            return true;
        } catch (...) {
            return false; // never let a fallback allocation abort qpdf's write
        }
    }
};
} // namespace

// Private hooks used only by the pinned QPDFWriter.cc patch. No PDF parsing,
// object renumbering, xref widths/predictors, or semantic keys are changed here.
size_t pdfdownsize_structure_max_objects() {
    return structureWriter ? 1000 : 100;
}
bool pdfdownsize_pack_structure_stream(std::string& bytes) {
    return structureWriter && structureWriter->pack(bytes);
}

/* Phase V2-9 (Masterplan §15.6) – finaler Write mit Writer-Optionen.
 *
 * EIN Write statt images.pdf (Standard-Writer) + qpdf-CLI-Struktur-Pass:
 * Die Optionen bilden die CLI-Flags des Struktur-Passes 1:1 ab:
 *
 *   object_streams_generate  1 = --object-streams=generate
 *                            0 = --object-streams=disable (Kompatibilität)
 *   recompress_flate         1 = --recompress-flate
 *   compression_level        --compression-level=N (Pl_Flate, statisch;
 *                            < 0 = qpdf-Standard belassen)
 *   linearize                1 = --linearize
 *
 * Dekodierstufe und Stream-Verpackung bleiben auf den QPDFWriter-Defaults
 * (qpdf_dl_generalized + compress) – exakt die Werte, die der CLI-Pass
 * ohne --decode-Level/--compress-streams-Argument benutzt. /Producer und
 * Metadatenpolitik sind BRIDGESACHE (pdfcore_set_producer /
 * pdfcore_strip_metadata laufen davor am Dokument); der Writer ändert
 * /Info nicht – Parität zum CLI-Pass.
 *
 * Bewusst NICHT abgebildet: QPDF_ZOPFLI (FlatePolicy .maximum, §15.7) –
 * der Zopfli-Pfad fällt in Swift auf den Zwei-Write-Pfad zurück.
 *
 * Thread-Hinweis: Pl_Flate::setCompressionLevel ist prozessglobal – der
 * Level wird nach dem Write auf Z_DEFAULT_COMPRESSION ZURÜCKGESETZT, damit
 * Folgelaufe im selben Prozess (z. B. Flate-Encodes des Candidate-
 * Schedulers) den Level 9 nicht erben (gemessen: +45 s je Kandidatenlauf). */
int pdfcore_save_with_options(pdfcore_document_t *doc, const char *path,
                              int object_streams_generate,
                              int recompress_flate,
                              int compression_level,
                              int linearize)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !path) { return PDFCORE_ERR_OPEN; }
    try {
        // Nie in die Quelldatei schreiben – qpdf liest lazy daraus.
        std::string tmp = std::string(path) + ".pdfcore-tmp";
        {
            StructureWriterScope structureScope(object_streams_generate && !linearize
                && !doc->qpdf.isEncrypted() && !Pl_Flate::zopfli_enabled()
                && structurePackingWorthwhile(doc->qpdf.getObjectCount(),
                    doc->qpdf.getRoot().getKey("/StructTreeRoot").isDictionary()));
            QPDFWriter writer(doc->qpdf);
            writer.setOutputFilename(tmp.c_str());
            if (linearize) { writer.setLinearization(true); }
            writer.setObjectStreamMode(object_streams_generate
                                           ? qpdf_o_generate : qpdf_o_disable);
            if (recompress_flate) { writer.setRecompressFlate(true); }
            // Level nur für diesen Write (C7): exklusiv und mit Rücksetzen
            // auch bei Ausnahmen. Sonst erben Folgeläufe im selben Prozess
            // den Level 9 – gemessen +45 s Kandidatenzeit je Lauf.
            if (compression_level >= 0) {
                FlateLevelScope scope(compression_level);
                writer.write();
            } else {
                std::shared_lock<std::shared_mutex> level(flate_level_mutex());
                writer.write();
            }
        }
        std::remove(path);
        if (std::rename(tmp.c_str(), path) != 0) {
            std::remove(tmp.c_str());
            return PDFCORE_ERR_INTERNAL;
        }
        return PDFCORE_OK;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_write_page_labels(pdfcore_document_t *doc,
                              const char *const *encodings, int count)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || count < 0 || (count > 0 && !encodings)) { return PDFCORE_ERR_OPEN; }
    try {
        QPDFObjectHandle nums = QPDFObjectHandle::newArray();
        for (int i = 0; i < count; ++i) {
            std::string enc(encodings[i]);
            // Format: start|style|prefix|first
            auto split = [&](char sep) -> std::string {
                size_t pos = enc.find(sep);
                std::string token = enc.substr(0, pos);
                enc = (pos == std::string::npos) ? "" : enc.substr(pos + 1);
                return token;
            };
            int start = std::stoi(split('|'));
            std::string style = split('|');
            std::string prefix = split('|');
            std::string first = split('|');

            QPDFObjectHandle dict = QPDFObjectHandle::newDictionary();
            if (!style.empty()) {
                dict.replaceKey("/S", QPDFObjectHandle::newName(style.empty() ? std::string() : std::string("/") + style));
            }
            if (!prefix.empty()) {
                dict.replaceKey("/P", QPDFObjectHandle::newString(prefix));
            }
            if (!first.empty()) {
                dict.replaceKey("/St", QPDFObjectHandle::newInteger(std::stoi(first)));
            }
            nums.appendItem(QPDFObjectHandle::newInteger(start));
            nums.appendItem(dict);
        }
        if (nums.getArrayAsVector().empty()) { return PDFCORE_OK; }

        QPDFObjectHandle plDict = QPDFObjectHandle::newDictionary();
        plDict.replaceKey("/Nums", nums);
        doc->qpdf.getRoot().replaceKey("/PageLabels", plDict);
        return PDFCORE_OK;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_set_producer(pdfcore_document_t *doc, const char *producer)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !producer) { return PDFCORE_ERR_OPEN; }
    try {
        QPDFObjectHandle trailer = doc->qpdf.getTrailer();
        QPDFObjectHandle info = trailer.getKey("/Info");
        bool replacedWholeInfo = false;
        if (info.isNull() || !info.isDictionary()) {
            info = QPDFObjectHandle::newDictionary();
            trailer.replaceKey("/Info", info);
            replacedWholeInfo = true;
        }
        info.replaceKey("/Producer", QPDFObjectHandle::newString(producer));
        (void)replacedWholeInfo;
        return PDFCORE_OK;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}


// ============================================================================
// Epic Phase 22 – Compression Write Prototype
// ============================================================================

int pdfcore_replace_image(pdfcore_document_t *doc,
                          const char *image_name,
                          const unsigned char *jpeg, size_t jpeg_len,
                          int new_width, int new_height)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !image_name || !jpeg || jpeg_len == 0) { return PDFCORE_ERR_OPEN; }
    try {
        std::string want = image_name;
        // Dict-Keys tragen bei qpdf den führenden Slash – beide Formen erlauben.
        if (!want.empty() && want.front() != '/') { want = "/" + want; }
        bool created = false;
        bool replacedAny = false;
        QPDFObjectHandle newStream;

        auto pages = doc->qpdf.getAllPages();
        for (auto const& p : pages) {
            QPDFObjectHandle res = resolve_inheritable(p, "/Resources");
            if (res.isNull() || !res.isDictionary()) { continue; }
            QPDFObjectHandle xobjs = res.getKey("/XObject");
            if (xobjs.isNull() || !xobjs.isDictionary()) { continue; }
            if (!xobjs.hasKey(want)) { continue; }

            QPDFObjectHandle old = xobjs.getKey(want);
            QPDFObjectHandle stOld = dict_of(old).getKey("/Subtype");
            if (!(stOld.isName() && stOld.getName() == "/Image")) { continue; }

            if (!created) {
                std::string data(reinterpret_cast<const char *>(jpeg), jpeg_len);
                newStream = QPDFObjectHandle::newStream(&doc->qpdf, data);
                QPDFObjectHandle d = newStream.getDict();
                for (char const* key : {"/Type", "/Width", "/Height",
                                        "/BitsPerComponent", "/ColorSpace"}) {
                    QPDFObjectHandle v = dict_of(old).getKey(key);
                    if (!v.isNull()) { d.replaceKey(key, v.shallowCopy()); }
                }
                d.replaceKey("/Subtype",
                             QPDFObjectHandle::newName("/Image"));
                d.replaceKey("/Filter",
                             QPDFObjectHandle::newName("/DCTDecode"));
                if (new_width > 0) {
                    d.replaceKey("/Width", QPDFObjectHandle::newInteger(new_width));
                }
                if (new_height > 0) {
                    d.replaceKey("/Height", QPDFObjectHandle::newInteger(new_height));
                }
                created = true;
            }
            xobjs.replaceKey(want, newStream);
            replacedAny = true;
        }
        return replacedAny ? PDFCORE_OK : PDFCORE_ERR_CHECK_FAILED;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

// ============================================================================
// Masterplan Schritt 1/2 – Objektbasierter Bildzugriff
// ============================================================================

namespace {

/// Sucht ein Bild-XObject anhand seiner Objektidentität.
/// Gibt ein Null-Handle zurück, wenn es das Objekt nicht gibt oder es kein
/// Bild-XObject ist – niemals ein „ähnliches" Objekt.
///
/// Masterplan C1: Direkter Zugriff über die Querverweistabelle statt eines
/// Laufs über `getAllObjects()` je Aufruf. Der Lauf baute bei jedem Zugriff
/// die Liste ALLER Objekte neu – beim IPCC-Bericht (Tausende Bilder) stand
/// das JPEG-Umpacken damit über 90 % seiner Zeit in dieser Suche
/// (sample, 18.11.2026). Ein nicht vorhandenes Objekt liefert qpdf als
/// Null-Handle – dieselbe Semantik wie bisher.
QPDFObjectHandle find_image_object(QPDF& qpdf, int objNumber, int generation)
{
    if (objNumber <= 0 || generation < 0) { return QPDFObjectHandle::newNull(); }
    QPDFObjectHandle obj = qpdf.getObject(objNumber, generation);
    if (obj.isNull() || !obj.isStream()) { return QPDFObjectHandle::newNull(); }
    QPDFObjectHandle st = obj.getDict().getKey("/Subtype");
    return (st.isName() && st.getName() == "/Image") ? obj : QPDFObjectHandle::newNull();
}

/// Eigenschaften, die eine JPEG-Ersetzung unzulässig machen.
///
/// MASKEN SIND KEINE davon – entgegen der ersten Fassung.
///
/// Die alte Annahme war, Bild und Maske müssten gemeinsam umgerechnet
/// werden, damit sie zusammenpassen. Das verlangt die Norm nicht: Nach
/// PDF 32000-1 §8.9.6.4 muss eine weiche Maske NICHT dieselben Masse haben
/// wie ihr Basisbild – sie wird auf dessen Grösse skaliert. Dasselbe gilt
/// für eine Schablonenmaske über /Mask als Stream.
///
/// Die Annahme war teuer: Über den Korpus gemessen sind Bilder mit Maske
/// 143,5 MB, also 40 % aller Bilddaten – der grösste einzelne Posten, den
/// wir gar nicht angefasst haben. Logos, Diagramme und freigestellte Fotos
/// fallen alle in diese Gruppe.
///
/// Was WIRKLICH blockiert:
bool blocks_jpeg_replacement(QPDFObjectHandle imageDict, bool decodeApplied)
{
    // /Mask als ARRAY ist Farbschlüssel-Maskierung: Die Werte benennen
    // Farbbereiche im Farbraum und in der Bittiefe des Basisbildes. Eine
    // verlustbehaftete Neukodierung verschiebt genau diese Werte – die
    // Maskierung träfe danach andere Bildpunkte. Als Stream (Schablone) ist
    // /Mask dagegen unproblematisch, weil auch sie skaliert wird.
    QPDFObjectHandle mask = imageDict.getKey("/Mask");
    if (mask.isArray()) { return true; }

    // /Decode wird gesondert behandelt: Der Aufrufer erklärt über
    // `decode_applied`, dass er die Abbildung beim Dekodieren angewendet hat.
    // Ohne diese Erklärung bleibt es eine Sperre – ein unangewendetes
    // /Decode kehrt Bilder um oder verschiebt Tonwerte.

    if (imageDict.hasKey("/Decode") && !decodeApplied) { return true; }

    // Das Bild IST eine 1-Bit-Schablone – die kann JPEG nicht darstellen.
    QPDFObjectHandle im = imageDict.getKey("/ImageMask");
    if (im.isBool() && im.getBoolValue()) { return true; }

    return false;
}


/// Flächenmittelnde Umrechnung einer Zeile/Spalte von `srcN` auf `dstN`
/// Werte (Schrittweite `stride` in beiden Puffern). Jeder Zielwert ist das
/// mit der Überdeckung gewichtete Mittel seines Quellintervalls – beim
/// Vergrössern fällt das auf den nächsten Nachbarn zurück. Gerechnet wird in
/// double, gespeichert in `float`: Zwischenraster in double kosteten bei
/// einer 8000×6000-Maske über 400 MB.
template <typename In>
void area_resample_line(In const* src, int srcN, float* dst, int dstN,
                        size_t stride)
{
    double const scale = static_cast<double>(srcN) / dstN;
    for (int o = 0; o < dstN; ++o) {
        double const lo = o * scale;
        double const hi = (o + 1) * scale;
        int const first = static_cast<int>(std::floor(lo));
        int const last = std::min(srcN, static_cast<int>(std::ceil(hi)));
        double sum = 0, weight = 0;
        for (int i = first; i < last; ++i) {
            double const w = std::min(hi, i + 1.0) - std::max(lo, static_cast<double>(i));
            if (w <= 0) { continue; }
            sum += w * src[static_cast<size_t>(i) * stride];
            weight += w;
        }
        dst[static_cast<size_t>(o) * stride] =
            static_cast<float>(weight > 0 ? sum / weight : 0);
    }
}

/// Flächenmittelnde Umrechnung eines 8-Bit-Graurasters: erst waagrecht
/// (srcW → width je Quellzeile, direkt aus den Bytes), dann senkrecht.
std::string area_resample_gray(unsigned char const* in, int srcW, int srcH,
                               int width, int height)
{
    std::vector<float> mid(static_cast<size_t>(width) * srcH);
    for (int y = 0; y < srcH; ++y) {
        area_resample_line(in + static_cast<size_t>(y) * srcW, srcW,
                           &mid[static_cast<size_t>(y) * width], width, 1);
    }
    std::vector<float> out(static_cast<size_t>(width) * height);
    for (int x = 0; x < width; ++x) {
        area_resample_line(&mid[x], srcH, &out[x], height,
                           static_cast<size_t>(width));
    }
    std::string pixels(out.size(), '\0');
    for (size_t i = 0; i < out.size(); ++i) {
        pixels[i] = static_cast<char>(
            std::lround(std::min(255.0f, std::max(0.0f, out[i]))));
    }
    return pixels;
}

/// Weiche Maske mit /Matte an die NEUEN Bildmasse anpassen.
///
/// Die allgemeine Regel oben („eine SMask darf eigene Masse haben") hat
/// eine Ausnahme: Trägt die Maske /Matte, sind die Farben des Basisbildes
/// gegen die Matte-Farbe vorgemischt, und PDF 32000-1 §11.6.5.3 verlangt
/// dann dieselbe /Width und /Height wie das Basisbild – das Entmischen
/// braucht Bildpunkt-Entsprechung. Poppler meldet sonst „Softmask with
/// matte entry … must have same geometry", Leser zeigen Säume oder
/// ignorieren die Maske (CSWP.04162018, S. 19, im Klein-Modus).
///
/// Die Maske wird deshalb flächenmittelnd auf die Zielmasse gebracht. Das
/// ist beim vorgemischten Alpha genau die richtige Arithmetik: Mittelt man
/// c' = m + a·(c − m) und a getrennt, ergibt das Entmischen das alpha-
/// gewichtete Mittel der Originalfarben. Die Maske wird als NEUES Objekt
/// angelegt – eine geteilte Maske kann noch an anderen Bildern hängen.
///
/// Rückgabe false: Die Maske lässt sich nicht sicher umrechnen (nicht
/// dekodierbar, nicht 8 Bit, Grösse unstimmig) – dann muss der Aufrufer die
/// Ersetzung verweigern, bevor er irgendetwas am Dokument ändert.
bool fit_matte_smask(QPDF& qpdf, QPDFObjectHandle newDict,
                     int width, int height)
{
    QPDFObjectHandle mask = newDict.getKey("/SMask");
    if (!mask.isStream()) { return true; }
    QPDFObjectHandle md = mask.getDict();
    if (!md.hasKey("/Matte")) { return true; }
    QPDFObjectHandle mw = md.getKey("/Width");
    QPDFObjectHandle mh = md.getKey("/Height");
    if (!mw.isInteger() || !mh.isInteger()) { return false; }
    int const srcW = static_cast<int>(mw.getIntValue());
    int const srcH = static_cast<int>(mh.getIntValue());
    if (srcW == width && srcH == height) { return true; }
    if (srcW <= 0 || srcH <= 0 || width <= 0 || height <= 0) { return false; }
    QPDFObjectHandle bpc = md.getKey("/BitsPerComponent");
    if (!bpc.isInteger() || bpc.getIntValue() != 8) { return false; }

    Pl_Buffer collector("matte-smask");
    Pl_Limit collector_limit("decode-limit", &collector, pdfcore_decode_limit(mask));
    if (!mask.pipeStreamData(&collector_limit, nullptr, 0, qpdf_dl_all,
                             /*suppress_warnings=*/true, false)) {
        return false;
    }
    std::unique_ptr<Buffer> raw(collector.getBuffer());
    size_t const srcCount = static_cast<size_t>(srcW) * srcH;
    if (!raw || raw->getSize() < srcCount) { return false; }
    unsigned char const* in = raw->getBuffer();

    std::string pixels = area_resample_gray(in, srcW, srcH, width, height);

    uLong bound = compressBound(static_cast<uLong>(pixels.size()));
    std::string packed(static_cast<size_t>(bound), '\0');
    uLong destLen = bound;
    if (compress2(reinterpret_cast<Bytef*>(&packed[0]), &destLen,
                  reinterpret_cast<Bytef const*>(pixels.data()),
                  static_cast<uLong>(pixels.size()),
                  Z_BEST_COMPRESSION) != Z_OK) {
        return false;
    }
    packed.resize(static_cast<size_t>(destLen));

    QPDFObjectHandle fitted = QPDFObjectHandle::newStream(&qpdf, packed);
    QPDFObjectHandle fd = fitted.getDict();
    fd.replaceKey("/Type", QPDFObjectHandle::newName("/XObject"));
    fd.replaceKey("/Subtype", QPDFObjectHandle::newName("/Image"));
    fd.replaceKey("/Width", QPDFObjectHandle::newInteger(width));
    fd.replaceKey("/Height", QPDFObjectHandle::newInteger(height));
    fd.replaceKey("/BitsPerComponent", QPDFObjectHandle::newInteger(8));
    fd.replaceKey("/ColorSpace", QPDFObjectHandle::newName("/DeviceGray"));
    fd.replaceKey("/Filter", QPDFObjectHandle::newName("/FlateDecode"));
    // /Decode wirkt linear auf die Abtastwerte und vertauscht sich daher
    // mit dem Mitteln – Matte, Decode und Interpolate bleiben, wie sie sind.
    for (char const* key : {"/Matte", "/Decode", "/Interpolate"}) {
        QPDFObjectHandle v = md.getKey(key);
        if (!v.isNull()) { fd.replaceKey(key, v); }
    }
    fitted.setFilterOnWrite(false);
    newDict.replaceKey("/SMask", fitted);
    return true;
}

/// Ersetzung verkleinert das Bild: /Matte-Masken sofort anpassen, alle übrigen
/// weichen Masken für pdfcore_fit_soft_masks vormerken. Rückgabe wie
/// fit_matte_smask – false heisst: Ersetzung verweigern.
bool carry_smask_with_resize(pdfcore_document_t *doc, QPDFObjectHandle target,
                             QPDFObjectHandle oldDict, QPDFObjectHandle newDict,
                             int width, int height)
{
    if (!fit_matte_smask(doc->qpdf, newDict, width, height)) { return false; }
    QPDFObjectHandle mask = newDict.getKey("/SMask");
    QPDFObjectHandle oldW = oldDict.getKey("/Width");
    QPDFObjectHandle oldH = oldDict.getKey("/Height");
    if (mask.isStream() && !mask.getDict().hasKey("/Matte")
        && oldW.isInteger() && oldH.isInteger()
        && (width < oldW.getIntValue() || height < oldH.getIntValue())) {
        doc->shrunkenMaskedImages[target.getObjGen()] = {width, height};
    }
    return true;
}

/// Bis zu dieser Vielfachen des Bildrasters bleibt eine harte Maske stehen.
///
/// Das Bildraster genügt einer weichen Maske: Ein Schatten oder Verlauf trägt
/// keine feineren Details als die Farben darunter. Eine harte Kante dagegen
/// ist selbst das Detail – ein freigestelltes Logo oder eine Textform
/// verschwimmt sichtbar, wenn die Kante auf das Raster eines 110-DPI-Fotos
/// fällt. Solche Masken packt Flate ohnehin sehr gut, die Reserve kostet wenig.
int const kHardMaskRasterFactor = 2;

/// Harte Maske: Die meisten Änderungen zwischen Nachbarpunkten sind Sprünge
/// (auch eine geglättete Kante ist 1–2 Punkte breit), nicht sanfte Verläufe.
bool mask_has_hard_edges(unsigned char const* in, int w, int h)
{
    size_t varying = 0, steep = 0;
    auto count = [&](int a, int b) {
        int const d = std::abs(a - b);
        if (d >= 4) { ++varying; }
        if (d >= 64) { ++steep; }
    };
    for (int y = 0; y < h; ++y) {
        unsigned char const* row = in + static_cast<size_t>(y) * w;
        for (int x = 0; x < w; ++x) {
            if (x + 1 < w) { count(row[x], row[x + 1]); }
            if (y + 1 < h) { count(row[x], row[x + w]); }
        }
    }
    return varying > 0 && steep * 2 >= varying;
}

/// 8-Bit-Graustufen als Flate-Strom mit adaptivem PNG-Prädiktor (Predictor 15)
/// – je Zeile der Filter mit der kleinsten Betragssumme.
bool deflate_gray_png(std::string const& pixels, int w, int h, std::string& packed)
{
    size_t const width = static_cast<size_t>(w);
    std::string rows;
    rows.reserve((width + 1) * h);
    std::vector<unsigned char> none(width, 0);
    std::vector<unsigned char> candidate[3];
    for (auto& c : candidate) { c.resize(width); }
    auto const* data = reinterpret_cast<unsigned char const*>(pixels.data());
    for (int y = 0; y < h; ++y) {
        unsigned char const* cur = data + static_cast<size_t>(y) * width;
        unsigned char const* up = y > 0 ? cur - width : none.data();
        for (size_t x = 0; x < width; ++x) {
            int const a = x > 0 ? cur[x - 1] : 0;
            int const b = up[x];
            int const c = x > 0 ? up[x - 1] : 0;
            int const pa = std::abs(b - c), pb = std::abs(a - c),
                      pc = std::abs(a + b - 2 * c);
            int const paeth = (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
            candidate[0][x] = static_cast<unsigned char>(cur[x] - a);
            candidate[1][x] = static_cast<unsigned char>(cur[x] - b);
            candidate[2][x] = static_cast<unsigned char>(cur[x] - paeth);
        }
        auto cost = [&](unsigned char const* line) {
            size_t sum = 0;
            for (size_t x = 0; x < width; ++x) {
                sum += static_cast<size_t>(
                    std::abs(static_cast<signed char>(line[x])));
            }
            return sum;
        };
        unsigned char const* best = cur;
        char type = 0;
        size_t bestCost = cost(cur);
        char const types[3] = {1, 2, 4};
        for (int i = 0; i < 3; ++i) {
            size_t const value = cost(candidate[i].data());
            if (value < bestCost) {
                bestCost = value;
                best = candidate[i].data();
                type = types[i];
            }
        }
        rows.push_back(type);
        rows.append(reinterpret_cast<char const*>(best), width);
    }
    uLong destLen = compressBound(static_cast<uLong>(rows.size()));
    packed.resize(static_cast<size_t>(destLen));
    if (compress2(reinterpret_cast<Bytef*>(&packed[0]), &destLen,
                  reinterpret_cast<Bytef const*>(rows.data()),
                  static_cast<uLong>(rows.size()),
                  Z_BEST_COMPRESSION) != Z_OK) {
        return false;
    }
    packed.resize(static_cast<size_t>(destLen));
    return true;
}

/// Eine weiche Maske auf höchstens needW×needH bringen – in-place im eigenen
/// Objekt, damit alle Bilder, die sie teilen, dieselbe Maske behalten. Alles,
/// was nicht sicher geht (kein 8 Bit, kein qpdf-Decoder, kein Gewinn), lässt
/// die Maske unverändert; das ist immer korrekt, nur grösser.
bool reduce_soft_mask(QPDFObjectHandle mask, int needW, int needH)
{
    QPDFObjectHandle md = mask.getDict();
    QPDFObjectHandle mw = md.getKey("/Width");
    QPDFObjectHandle mh = md.getKey("/Height");
    QPDFObjectHandle bpc = md.getKey("/BitsPerComponent");
    if (!mw.isInteger() || !mh.isInteger() || !bpc.isInteger()
        || bpc.getIntValue() != 8) {
        return false;
    }
    int const srcW = static_cast<int>(mw.getIntValue());
    int const srcH = static_cast<int>(mh.getIntValue());
    if (srcW <= 0 || srcH <= 0 || needW <= 0 || needH <= 0) { return false; }
    // Liegt die Maske nirgends über dem Bildraster, gibt es nichts zu tun.
    if (srcW <= needW && srcH <= needH) { return false; }

    Pl_Buffer collector("soft-mask");
    Pl_Limit collector_limit("decode-limit", &collector, pdfcore_decode_limit(mask));
    bool decoded = false;
    if (!mask.pipeStreamData(&collector_limit, &decoded, 0, qpdf_dl_all,
                             /*suppress_warnings=*/true, false)
        || !decoded) {
        return false;
    }
    std::unique_ptr<Buffer> raw(collector.getBuffer());
    size_t const srcCount = static_cast<size_t>(srcW) * srcH;
    if (!raw || raw->getSize() < srcCount) { return false; }
    unsigned char const* in = raw->getBuffer();

    int const factor = mask_has_hard_edges(in, srcW, srcH)
        ? kHardMaskRasterFactor : 1;
    int const width = std::min(srcW, needW * factor);
    int const height = std::min(srcH, needH * factor);
    if (width == srcW && height == srcH) { return false; }

    std::string packed;
    if (!deflate_gray_png(area_resample_gray(in, srcW, srcH, width, height),
                          width, height, packed)) {
        return false;
    }
    if (packed.size() >= mask.getRawStreamData()->getSize()) { return false; }

    QPDFObjectHandle parms = QPDFObjectHandle::newDictionary();
    parms.replaceKey("/Predictor", QPDFObjectHandle::newInteger(15));
    parms.replaceKey("/Colors", QPDFObjectHandle::newInteger(1));
    parms.replaceKey("/BitsPerComponent", QPDFObjectHandle::newInteger(8));
    parms.replaceKey("/Columns", QPDFObjectHandle::newInteger(width));
    mask.replaceStreamData(packed, QPDFObjectHandle::newName("/FlateDecode"), parms);
    // /Decode wirkt linear auf die Abtastwerte und bleibt gültig (siehe oben).
    md.replaceKey("/Width", QPDFObjectHandle::newInteger(width));
    md.replaceKey("/Height", QPDFObjectHandle::newInteger(height));
    md.replaceKey("/ColorSpace", QPDFObjectHandle::newName("/DeviceGray"));
    // Wie beim Bildersatz: Der finale Writer soll den Prädiktor nicht verwerfen.
    mask.setFilterOnWrite(false);
    return true;
}

/// Gemeinsamer Kern beider Ersetzungsvarianten. `filterName` ist der Filter
/// des NEUEN Streams; die Bytes müssen bereits so kodiert sein.
///
/// `preserveSourceColorSpace` (Phase 6C, Masterplan N5): übernimmt einen
/// nicht-trivialen /ColorSpace auch beim VERLUSTBEHAFTETEN Ersatz, wenn die
/// Komponentenzahl passt. Der Flate-Ersatz tut das immer – dort sind die
/// übergebenen Bytes die Werte des ursprünglichen Farbraums. Beim JPEG-
/// Ersatz gilt dasselbe für CMYK (der YCCK-Kodierer gibt die CMYK-Werte der
/// Quelle zurück) und seit N5 für ein dreikanaliges /ICCBased: Die Pixel
/// werden nicht mehr nach sRGB umgerechnet, das Profil der Quelle beschreibt
/// die kodierten Werte weiterhin richtig. Andere RGB-Arrays (CalRGB, Lab)
/// bleiben beim JPEG-Ersatz /DeviceRGB wie bisher.
int replace_image_stream(pdfcore_document_t *doc,
                         int obj_number, int generation,
                         const unsigned char *bytes, size_t len,
                         int new_width, int new_height,
                         int components, char const* filterName,
                         bool decodeApplied, bool pngPredictor = false,
                         bool preserveSourceColorSpace = false)
{
    QPDFObjectHandle target = find_image_object(doc->qpdf, obj_number, generation);
    if (target.isNull()) { return PDFCORE_ERR_CHECK_FAILED; }

    QPDFObjectHandle oldDict = dict_of(target);
    if (blocks_jpeg_replacement(oldDict, decodeApplied)) { return PDFCORE_ERR_CHECK_FAILED; }

    QPDFObjectHandle newDict = QPDFObjectHandle::newDictionary();
    newDict.replaceKey("/Type", QPDFObjectHandle::newName("/XObject"));
    newDict.replaceKey("/Subtype", QPDFObjectHandle::newName("/Image"));
    newDict.replaceKey("/Filter", QPDFObjectHandle::newName(filterName));
    newDict.replaceKey("/BitsPerComponent", QPDFObjectHandle::newInteger(8));
    // Der Farbraum folgt der Komponentenzahl der übergebenen Bytes.
    //
    // Vorher gab es nur „grau oder RGB". Damit liessen sich CMYK-Bilder gar
    // nicht ersetzen – 42,4 MB im Korpus, durchweg Druckmaterial. Sie nach
    // RGB umzurechnen wäre falsch: Bei Druckdaten ändert das die Farben.
    // Verkleinert man sie dagegen verlustfrei im eigenen Farbraum, bleibt
    // jede Farbe, wie sie war, und die Ersparnis aus der Auflösung bleibt.
    // Ist der Farbraum der Quelle KEIN einfacher Name – etwa ICCBased –,
    // wird er unverändert übernommen, sofern die Komponentenzahl passt.
    //
    // Ihn durch /DeviceRGB zu ersetzen wäre eine Farbveränderung: Das Profil
    // beschreibt, wie die Werte zu deuten sind. Ghostscript wirft es weg;
    // wir behalten es. Die Ersparnis kommt aus der Auflösung, nicht aus dem
    // Weglassen des Profils.
    // NUR beim verlustfreien Ersatz: Dort sind die übergebenen Bytes die
    // Werte des ursprünglichen Farbraums, das Profil beschreibt sie weiterhin
    // richtig.
    //
    // Beim JPEG-Ersatz gilt das für CMYK und (seit Masterplan N5) für ein
    // dreikanaliges /ICCBased: Die Pixel bleiben Werte des Quellprofils.
    QPDFObjectHandle oldSpace = oldDict.getKey("/ColorSpace");
    bool keptOriginalSpace = false;
    bool lossless = std::string(filterName) == "/FlateDecode";
    if ((lossless || preserveSourceColorSpace)
        && !oldSpace.isNull() && !oldSpace.isName()) {
        // Eine aufgelöste Palette liegt in ihrem BASISfarbraum vor; /Indexed
        // beschriebe die Bytes nicht mehr, auch wenn ein Kanal übrig bliebe.
        if (oldSpace.isArray() && oldSpace.getArrayNItems() > 1
            && oldSpace.getArrayItem(0).isName()
            && oldSpace.getArrayItem(0).getName() == "/Indexed") {
            oldSpace = oldSpace.getArrayItem(1);
        }
        bool lossyAllowed = components == 4 || is_icc_based(oldSpace);
        if (!oldSpace.isName() && (lossless || lossyAllowed)
            && replacement_components(oldSpace) == components) {
            newDict.replaceKey("/ColorSpace", oldSpace);
            keptOriginalSpace = true;
        }
    }
    if (!keptOriginalSpace) {
        char const* space = "/DeviceRGB";
        if (components == 1) { space = "/DeviceGray"; }
        else if (components == 4) { space = "/DeviceCMYK"; }
        newDict.replaceKey("/ColorSpace", QPDFObjectHandle::newName(space));
    }
    newDict.replaceKey("/Width", QPDFObjectHandle::newInteger(
        new_width > 0 ? new_width
                      : static_cast<int>(oldDict.getKey("/Width").getNumericValue())));
    newDict.replaceKey("/Height", QPDFObjectHandle::newInteger(
        new_height > 0 ? new_height
                       : static_cast<int>(oldDict.getKey("/Height").getNumericValue())));

    // PDF-standardisierter adaptiver PNG-Prädiktor. Die Stream-Bytes tragen
    // vor jeder Bildzeile den Filtertyp 0...4; Flate komprimiert dadurch
    // Differenzen statt absoluter Farbwerte. Reader stellen daraus exakt die
    // ursprünglichen Pixel wieder her.
    if (lossless && pngPredictor) {
        QPDFObjectHandle parms = QPDFObjectHandle::newDictionary();
        parms.replaceKey("/Predictor", QPDFObjectHandle::newInteger(15));
        parms.replaceKey("/Colors", QPDFObjectHandle::newInteger(components));
        parms.replaceKey("/BitsPerComponent", QPDFObjectHandle::newInteger(8));
        parms.replaceKey("/Columns", QPDFObjectHandle::newInteger(
            new_width > 0 ? new_width
                          : static_cast<int>(oldDict.getKey("/Width").getNumericValue())));
        newDict.replaceKey("/DecodeParms", parms);
    }

    // Die Maskenbeziehung MUSS mitkommen – sonst verliert das Bild seine
    // Transparenz und ein freigestelltes Logo bekommt einen Kasten.
    for (char const* key : {"/SMask", "/Mask", "/SMaskInData"}) {
        QPDFObjectHandle v = oldDict.getKey(key);
        if (!v.isNull()) { newDict.replaceKey(key, v); }
    }
    // Ausnahme /Matte: Die Maske muss die neuen Masse mitgehen.
    if (!carry_smask_with_resize(doc, target, oldDict, newDict,
                                 newDict.getKey("/Width").getIntValueAsInt(),
                                 newDict.getKey("/Height").getIntValueAsInt())) {
        return PDFCORE_ERR_CHECK_FAILED;
    }

    // Übernommen wird die REFERENZ, nicht eine Kopie.
    //
    // Hier stand `v.shallowCopy()`. Das wirft bei Streams: „stream objects
    // cannot be cloned". Und `/Metadata` IST ein Stream – XMP-Daten hängen
    // regelmässig an Bildobjekten. Jedes Bild mit Metadaten liess sich damit
    // gar nicht ersetzen; die Kompression brach mit einem Fehler ab, dessen
    // Ursache im Auffang-catch verschwand.
    //
    // Der Fehler lag lange unentdeckt, weil kein Korpusdokument ihn traf.
    // Erst der 12-MB-Bundesregister-Auszug hat ihn sichtbar gemacht – neun
    // Fehlschläge auf zwei Dokumenten im Korpuslauf.
    //
    // Eine Kopie war ohnehin unnötig: Das alte Wörterbuch wird verworfen,
    // die Werte dürfen geteilt werden. Bei indirekten Objekten ist die
    // Referenz sogar das einzig Richtige.
    for (char const* key : {"/Intent", "/Interpolate", "/Metadata",
                            "/StructParent", "/OC"}) {
        QPDFObjectHandle v = oldDict.getKey(key);
        if (!v.isNull()) { newDict.replaceKey(key, v); }
    }

    std::string data(reinterpret_cast<const char *>(bytes), len);
    target.replaceStreamData(
        data, QPDFObjectHandle::newNull(), QPDFObjectHandle::newNull());
    QPDFObjectHandle streamDict = target.getDict();
    for (auto const& key : streamDict.getKeys()) {
        if (!newDict.hasKey(key) && key != "/Length") {
            streamDict.removeKey(key);
        }
    }
    for (auto const& key : newDict.getKeys()) {
        streamDict.replaceKey(key, newDict.getKey(key));
    }
    // Unsere Flate-Streams sind bereits optimiert (zlib + ggf. PNG-
    // Prädiktor). Der finale Writer (`--recompress-flate`) dekodierte sie
    // sonst und komprimierte ohne Prädiktor neu – geplant 38 KB, im Dokument
    // 48 KB (2026-10-01). DCT dekodiert er ohnehin nicht.
    if (std::strcmp(filterName, "/FlateDecode") == 0) {
        target.setFilterOnWrite(false);
    }
    return PDFCORE_OK;
}

/// Prüft eine Laufzeit-Umgebungsvariable zum Abschalten einzelner
/// Verlustfrei-Hebel im Messbuild (Standard: aktiv).
bool lever_disabled(char const* envName)
{
    char const* v = std::getenv(envName);
    return v != nullptr && v[0] != '\0' && std::strcmp(v, "0") != 0;
}

} // namespace

int pdfcore_fit_soft_masks(pdfcore_document_t *doc, int *fitted)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return PDFCORE_ERR_OPEN; }
    if (fitted) { *fitted = 0; }
    if (doc->shrunkenMaskedImages.empty()) { return PDFCORE_OK; }
    try {
        // Die Masse einer Maske folgen aus ALLEN Bildern, die sie benutzen:
        // Jedes Bild ist schon nach seiner grössten Platzierung bemessen, die
        // Maske nimmt das grösste dieser Raster je Achse. Ein Bild, das nicht
        // verkleinert wurde, braucht die Maske, wie sie ist.
        //
        // Nur Erreichbares zählt: Der Duplikat-Abgleich hinterlässt verwaiste
        // Bildobjekte, die der Writer verwirft – sie dürfen nichts sperren.
        // Eine Maske, die auch selbst als /XObject gezeichnet wird, bleibt.
        struct Use { QPDFObjectHandle mask; int w = 0, h = 0; bool keep = false; };
        std::map<QPDFObjGen, Use> uses;
        std::set<QPDFObjGen> drawn;
        std::set<QPDFObjGen> seen;
        std::vector<QPDFObjectHandle> todo{doc->qpdf.getTrailer()};
        while (!todo.empty()) {
            QPDFObjectHandle o = todo.back();
            todo.pop_back();
            if (o.isIndirect() && !seen.insert(o.getObjGen()).second) { continue; }
            if (o.isArray()) {
                for (auto const& item : o.getArrayAsVector()) { todo.push_back(item); }
                continue;
            }
            if (!o.isDictionary() && !o.isStream()) { continue; }
            QPDFObjectHandle d = o.isStream() ? o.getDict() : o;
            for (auto const& key : d.getKeys()) { todo.push_back(d.getKey(key)); }
            QPDFObjectHandle xobjects = d.getKey("/XObject");
            if (xobjects.isDictionary()) {
                for (auto const& key : xobjects.getKeys()) {
                    QPDFObjectHandle x = xobjects.getKey(key);
                    if (x.isIndirect()) { drawn.insert(x.getObjGen()); }
                }
            }
            if (!o.isStream()) { continue; }
            QPDFObjectHandle mask = d.getKey("/SMask");
            if (!mask.isStream()) { continue; }
            Use& use = uses[mask.getObjGen()];
            use.mask = mask;
            auto shrunk = doc->shrunkenMaskedImages.find(o.getObjGen());
            if (shrunk == doc->shrunkenMaskedImages.end()) {
                use.keep = true;
            } else {
                use.w = std::max(use.w, shrunk->second.first);
                use.h = std::max(use.h, shrunk->second.second);
            }
        }
        for (auto& entry : uses) {
            Use const& use = entry.second;
            if (use.keep || drawn.count(entry.first)
                || use.mask.getDict().hasKey("/Matte")) {
                continue;
            }
            if (reduce_soft_mask(use.mask, use.w, use.h) && fitted) { ++*fitted; }
        }
        doc->shrunkenMaskedImages.clear();
        return PDFCORE_OK;
    } catch (const QPDFExc&) {
        return PDFCORE_ERR_CHECK_FAILED;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_deduplicate_images(pdfcore_document_t *doc, int *merged)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return PDFCORE_ERR_OPEN; }
    if (merged) { *merged = 0; }
    try {
        // Schlüssel = Wörterbuch + Prüfsumme der ROHEN Stream-Bytes.
        //
        // Roh, nicht dekodiert: Zwei JPEG-Ströme mit identischen Bytes sind
        // dasselbe Bild. Sie erst zu dekodieren wäre langsamer und brächte
        // nichts – und für Filter, die wir nicht auflösen können, ginge es
        // gar nicht.
        std::map<std::string, QPDFObjectHandle> firstSeen;
        int rewritten = 0;

        for (auto& page : QPDFPageDocumentHelper(doc->qpdf).getAllPages()) {
            QPDFObjectHandle res = page.getObjectHandle().getKey("/Resources");
            if (!res.isDictionary()) { continue; }
            QPDFObjectHandle xobjs = res.getKey("/XObject");
            if (!xobjs.isDictionary()) { continue; }

            for (auto const& name : xobjs.getKeys()) {
                QPDFObjectHandle x = xobjs.getKey(name);
                if (!x.isStream() || !x.isIndirect()) { continue; }
                QPDFObjectHandle d = x.getDict();
                QPDFObjectHandle sub = d.getKey("/Subtype");
                if (!(sub.isName() && sub.getName() == "/Image")) { continue; }

                Pl_Buffer raw("raw");
                bool attempted = false;
                if (!x.pipeStreamData(&raw, &attempted, 0, qpdf_dl_none,
                                      true, false)) {
                    continue;   // nicht lesbar – dann lieber nichts tun
                }
                std::unique_ptr<Buffer> b(raw.getBuffer());
                if (!b) { continue; }

                unsigned long long h = 1469598103934665603ULL;
                unsigned char const* p = b->getBuffer();
                for (size_t i = 0; i < b->getSize(); ++i) {
                    h ^= p[i];
                    h *= 1099511628211ULL;
                }

                // Das Wörterbuch gehört in den Schlüssel: Gleiche Pixel mit
                // verschiedenem /Decode oder /SMask sind verschiedene Bilder.
                std::string key = d.unparse() + "|" + std::to_string(h)
                    + "|" + std::to_string(b->getSize());

                auto it = firstSeen.find(key);
                if (it == firstSeen.end()) {
                    firstSeen.emplace(key, x);
                    continue;
                }
                // Schon bekannt – auf das erste Objekt zeigen lassen.
                if (it->second.getObjGen() != x.getObjGen()) {
                    xobjs.replaceKey(name, it->second);
                    ++rewritten;
                }
            }
        }

        if (merged) { *merged = rewritten; }
        return PDFCORE_OK;
    } catch (const QPDFExc&) {
        return PDFCORE_ERR_CHECK_FAILED;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_replace_image_object(pdfcore_document_t *doc,
                                 int obj_number, int generation,
                                 const unsigned char *jpeg, size_t jpeg_len,
                                 int new_width, int new_height,
                                 int grayscale, int decode_applied)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !jpeg || jpeg_len == 0) { return PDFCORE_ERR_OPEN; }
    try {
        // Masterplan N5: Ein dreikanaliges /ICCBased der Quelle bleibt stehen –
        // die Pixel sind Werte dieses Profils (siehe replace_image_stream).
        return replace_image_stream(doc, obj_number, generation, jpeg, jpeg_len,
                                    new_width, new_height,
                                    grayscale ? 1 : 3, "/DCTDecode",
                                    decode_applied != 0, false,
                                    /*preserveSourceColorSpace=*/grayscale == 0);
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_replace_image_object_flate(pdfcore_document_t *doc,
                                       int obj_number, int generation,
                                       const unsigned char *flate, size_t flate_len,
                                       int new_width, int new_height,
                                       int components, int png_predictor,
                                       int decode_applied)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !flate || flate_len == 0) { return PDFCORE_ERR_OPEN; }
    try {
        return replace_image_stream(doc, obj_number, generation, flate, flate_len,
                                    new_width, new_height, components,
                                    "/FlateDecode", decode_applied != 0,
                                    png_predictor != 0);
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_replace_image_object_cmyk(pdfcore_document_t *doc,
                                      int obj_number, int generation,
                                      const unsigned char *jpeg, size_t jpeg_len,
                                      int new_width, int new_height,
                                      int decode_applied)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !jpeg || jpeg_len == 0) { return PDFCORE_ERR_OPEN; }
    try {
        // Vier Kanäle, DCTDecode – und der nicht-triviale /ColorSpace der
        // Quelle (ICCBased-4) bleibt stehen, siehe replace_image_stream.
        return replace_image_stream(doc, obj_number, generation, jpeg, jpeg_len,
                                    new_width, new_height, 4, "/DCTDecode",
                                    decode_applied != 0, false,
                                    /*preserveSourceColorSpace=*/true);
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

// ============================================================================
// Masterplan N20 – ICC-Profil eines Bildes (für den Grau-Weg)
// ============================================================================

namespace {


/// Das ICCBased-Profil eines Bildfarbraums (auch als Basis von /Indexed),
/// sonst null.
QPDFObjectHandle image_icc_stream(QPDFObjectHandle image)
{
    QPDFObjectHandle cs = image.getDict().getKey("/ColorSpace");
    if (cs.isArray() && cs.getArrayNItems() > 1 && cs.getArrayItem(0).isName()
        && cs.getArrayItem(0).getName() == "/Indexed") {
        cs = cs.getArrayItem(1);
    }
    if (cs.isArray() && cs.getArrayNItems() > 1 && cs.getArrayItem(0).isName()
        && cs.getArrayItem(0).getName() == "/ICCBased" && cs.getArrayItem(1).isStream()) {
        return cs.getArrayItem(1);
    }
    return QPDFObjectHandle::newNull();
}

} // namespace

int pdfcore_get_image_icc_profile(pdfcore_document_t *doc, int obj, int gen,
                                  unsigned char **out, size_t *out_len)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !out || !out_len) { return PDFCORE_ERR_INTERNAL; }
    *out = nullptr; *out_len = 0;
    QPDFObjectHandle image = find_image_object(doc->qpdf, obj, gen);
    if (!image.isStream()) { return PDFCORE_ERR_CHECK_FAILED; }
    QPDFObjectHandle icc = image_icc_stream(image);
    if (!icc.isStream()) { return PDFCORE_ERR_CHECK_FAILED; }
    // Masterplan N37: ICC-Profil mit Dekodiergrenze lesen (Dekompressionsbombe).
    static size_t constexpr max_icc_profile_bytes = 16 * 1024 * 1024;
    Pl_Buffer buf("icc");
    Pl_Limit limit("icc-limit", &buf, max_icc_profile_bytes);
    bool attempted = false;
    if (!icc.pipeStreamData(&limit, &attempted, 0, qpdf_dl_generalized, true, false)) {
        return PDFCORE_ERR_CHECK_FAILED;
    }
    std::unique_ptr<Buffer> data(buf.getBuffer());
    if (!data || data->getSize() == 0) { return PDFCORE_ERR_CHECK_FAILED; }
    *out = static_cast<unsigned char*>(std::malloc(data->getSize()));
    if (!*out) { return PDFCORE_ERR_INTERNAL; }
    std::memcpy(*out, data->getBuffer(), data->getSize());
    *out_len = data->getSize();
    return PDFCORE_OK;
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_get_image_soft_mask(pdfcore_document_t *doc, int obj, int gen,
                                unsigned char **out, size_t *out_len,
                                int *width, int *height)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !out || !out_len || !width || !height) { return PDFCORE_ERR_INTERNAL; }
    *out = nullptr; *out_len = 0; *width = 0; *height = 0;
    QPDFObjectHandle image = find_image_object(doc->qpdf, obj, gen);
    if (!image.isStream()) { return PDFCORE_ERR_CHECK_FAILED; }
    QPDFObjectHandle mask = image.getDict().getKey("/SMask");
    if (!mask.isStream()) { return PDFCORE_ERR_CHECK_FAILED; }
    QPDFObjectHandle md = mask.getDict();
    // /Matte bedeutet vorgemischte Farben – transparente Pixel nicht anrühren.
    if (md.hasKey("/Matte") || md.hasKey("/SMask") || md.hasKey("/Mask")
        || !md.getKey("/ColorSpace").isName()
        || md.getKey("/ColorSpace").getName() != "/DeviceGray") {
        return PDFCORE_ERR_CHECK_FAILED;
    }
    QPDFObjectHandle mw = md.getKey("/Width");
    QPDFObjectHandle mh = md.getKey("/Height");
    QPDFObjectHandle bpc = md.getKey("/BitsPerComponent");
    if (!mw.isInteger() || !mh.isInteger() || !bpc.isInteger()
        || bpc.getIntValue() != 8) {
        return PDFCORE_ERR_CHECK_FAILED;
    }
    if (mw.getIntValue() <= 0 || mh.getIntValue() <= 0
        || mw.getIntValue() > 8000000 || mh.getIntValue() > 8000000
        || mw.getIntValue() * mh.getIntValue() > 8000000) {
        return PDFCORE_ERR_CHECK_FAILED;
    }
    int const w = static_cast<int>(mw.getIntValue());
    int const h = static_cast<int>(mh.getIntValue());
    if (w <= 0 || h <= 0) { return PDFCORE_ERR_CHECK_FAILED; }
    // Nicht-triviale /Decode-Arrays auf der Maske (z. B. [1 0]) überspringen.
    QPDFObjectHandle dec = md.getKey("/Decode");
    if (!dec.isNull() && !dec.isArray()) { return PDFCORE_ERR_CHECK_FAILED; }
    if (dec.isArray()) {
        if (dec.getArrayNItems() != 2
            || !dec.getArrayItem(0).isNumber()
            || !dec.getArrayItem(1).isNumber()
            || dec.getArrayItem(0).getNumericValue() != 0.0
            || dec.getArrayItem(1).getNumericValue() != 1.0) {
            return PDFCORE_ERR_CHECK_FAILED;
        }
    }
    size_t const expected = static_cast<size_t>(w) * static_cast<size_t>(h);
    Pl_Buffer buf("smask-read");
    Pl_Limit limit("smask-limit", &buf, pdfcore_decode_limit(mask));
    bool attempted = false;
    if (!mask.pipeStreamData(&limit, &attempted, 0, qpdf_dl_all,
                             /*suppress_warnings=*/true, false)
        || !attempted) {
        return PDFCORE_ERR_CHECK_FAILED;
    }
    std::unique_ptr<Buffer> data(buf.getBuffer());
    if (!data || data->getSize() != expected) { return PDFCORE_ERR_CHECK_FAILED; }
    *out = static_cast<unsigned char*>(std::malloc(expected));
    if (!*out) { return PDFCORE_ERR_INTERNAL; }
    std::memcpy(*out, data->getBuffer(), expected);
    *out_len = expected;
    *width = w;
    *height = h;
    return PDFCORE_OK;
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_get_image_object_data(pdfcore_document_t *doc,
                                  int obj_number, int generation,
                                  int decoded,
                                  char **out, size_t *len)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !out || !len) { return PDFCORE_ERR_OPEN; }
    *out = nullptr; *len = 0;
    try {
        QPDFObjectHandle target = find_image_object(doc->qpdf, obj_number, generation);
        if (target.isNull()) { return PDFCORE_ERR_CHECK_FAILED; }

        std::shared_ptr<Buffer> buf;
        if (decoded == 2) {
            // Masterplan B5: Nur die Transportfilter VOR dem letzten Filter
            // auflösen. qpdf filtert eine Kette nur, wenn es alle Glieder auf
            // der verlangten Stufe kann – bei [ASCII85 DCT] kämen sonst die
            // Rohdaten. Deshalb: Rohbytes in ein Hilfsdokument, dort mit der
            // um das letzte Glied gekürzten Kette.
            QPDFObjectHandle dict = target.getDict();
            QPDFObjectHandle filters = dict.getKey("/Filter");
            QPDFObjectHandle parms = dict.getKey("/DecodeParms");
            if (!filters.isArray() || filters.getArrayNItems() < 2) {
                buf = target.getRawStreamData();
            } else {
                QPDF scratch;
                scratch.emptyPDF();
                QPDFObjectHandle prefix = QPDFObjectHandle::newArray();
                QPDFObjectHandle prefixParms = QPDFObjectHandle::newArray();
                int const n = filters.getArrayNItems() - 1;
                for (int i = 0; i < n; ++i) {
                    prefix.appendItem(filters.getArrayItem(i).shallowCopy());
                    QPDFObjectHandle p = parms.isArray() && i < parms.getArrayNItems()
                        ? parms.getArrayItem(i) : QPDFObjectHandle::newNull();
                    prefixParms.appendItem(p.isDictionary()
                        ? QPDFObjectHandle::parse(p.unparseResolved()) : QPDFObjectHandle::newNull());
                }
                std::shared_ptr<Buffer> raw = target.getRawStreamData();
                QPDFObjectHandle tmp = QPDFObjectHandle::newStream(
                    &scratch, std::string(reinterpret_cast<char const*>(raw->getBuffer()), raw->getSize()));
                tmp.replaceDict(QPDFObjectHandle::newDictionary());
                tmp.getDict().replaceKey("/Filter", prefix);
                tmp.getDict().replaceKey("/DecodeParms", prefixParms);
                Pl_Buffer collector("image-transport");
                Pl_Limit collector_limit("decode-limit", &collector, pdfcore_decode_limit(target));
                if (!tmp.pipeStreamData(&collector_limit, nullptr, 0, qpdf_dl_generalized, false, false)) {
                    return PDFCORE_ERR_CHECK_FAILED;
                }
                buf = std::shared_ptr<Buffer>(collector.getBuffer());
            }
        } else if (decoded) {
            // pipeStreamData meldet über den Rückgabewert, ob ALLE Filter
            // aufgelöst werden konnten. Nur dann sind die Bytes echte Pixel.
            Pl_Buffer collector("image");
            Pl_Limit collector_limit("decode-limit", &collector, pdfcore_decode_limit(target));
            // decoded == 2 (Masterplan B5): nur allgemeine Filter (ASCII85,
            // ASCIIHex, Flate, LZW, RunLength) auflösen – ein JPEG hinter
            // ASCII85 kommt so als JPEG an. Sonst alles bis zu den Pixeln.
            bool filtered = target.pipeStreamData(
                &collector_limit, nullptr, 0,
                decoded == 2 ? qpdf_dl_generalized : qpdf_dl_all, false, false);
            if (!filtered) { return PDFCORE_ERR_CHECK_FAILED; }
            buf = std::shared_ptr<Buffer>(collector.getBuffer());
        } else {
            buf = target.getRawStreamData();
        }
        if (!buf) { return PDFCORE_ERR_CHECK_FAILED; }

        size_t n = buf->getSize();
        char *copy = static_cast<char *>(malloc(n > 0 ? n : 1));
        if (!copy) { return PDFCORE_ERR_INTERNAL; }
        if (n > 0) { std::memcpy(copy, buf->getBuffer(), n); }
        *out = copy;
        *len = n;
        return PDFCORE_OK;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_structure_profile(pdfcore_document_t *doc)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return -1; }
    try {
        int flags = 0;
        // Objekt-Streams über die Xref-Tabelle: Typ-2-Einträge liegen in
        // einem ObjStm. Früher löste getAllObjects() JEDES Objekt der Datei
        // auf (Statistik-Jahrbuch: Sekunden allein für die Schnellschätzung).
        for (auto const& entry : doc->qpdf.getXRefTable()) {
            if (entry.second.getType() == 2) {
                flags |= 1;
                break;
            }
        }
        if (doc->qpdf.isLinearized()) { flags |= 2; }

        // Unkomprimierte Content-Streams sind der stärkste Hinweis darauf,
        // dass der Struktur-Pass noch viel holen kann. Es zählt ihr Byte-
        // Anteil an der Stichprobe: Ein 31-Byte-Deckblatt ohne Filter machte
        // das Statistik-Jahrbuch sonst zum Fall „65 % Ersparnis" (echt: 7 %).
        int inspected = 0;
        long long unfiltered_bytes = 0;
        long long filtered_bytes = 0;
        for (auto const& page : doc->qpdf.getAllPages()) {
            if (inspected++ >= 8) { break; }   // Stichprobe genügt
            QPDFObjectHandle contents = page.getKey("/Contents");
            std::vector<QPDFObjectHandle> streams;
            if (contents.isStream()) { streams.push_back(contents); }
            else if (contents.isArray()) { streams = contents.getArrayAsVector(); }
            for (auto const& stream : streams) {
                if (!stream.isStream()) { continue; }
                QPDFObjectHandle dict = stream.getDict();
                QPDFObjectHandle length = dict.getKey("/Length");
                long long bytes = length.isInteger() ? length.getIntValue() : 0;
                (dict.hasKey("/Filter") ? filtered_bytes : unfiltered_bytes) += bytes;
            }
        }
        if (unfiltered_bytes > 0 && unfiltered_bytes >= filtered_bytes) { flags |= 4; }
        return flags;
    } catch (...) {
        return -1;
    }
    PDFCORE_GUARD_END(-1)
}

int pdfcore_strip_metadata(pdfcore_document_t *doc, int keep_producer)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return PDFCORE_ERR_OPEN; }
    try {
        QPDFObjectHandle trailer = doc->qpdf.getTrailer();
        QPDFObjectHandle info = trailer.getKey("/Info");
        if (!info.isNull() && info.isDictionary()) {
            std::string producer;
            QPDFObjectHandle p = info.getKey("/Producer");
            if (keep_producer && p.isString()) { producer = p.getStringValue(); }
            for (auto const& key : info.getKeys()) {
                info.removeKey(key);
            }
            if (keep_producer && !producer.empty()) {
                info.replaceKey("/Producer", QPDFObjectHandle::newString(producer));
            }
        }
        QPDFObjectHandle catalog = doc->qpdf.getRoot();
        if (catalog.hasKey("/Metadata")) { catalog.removeKey("/Metadata"); }
        if (catalog.hasKey("/PieceInfo")) { catalog.removeKey("/PieceInfo"); }
        // Seitenbezogene Anwendungsdaten mitentfernen – sie enthalten
        // regelmäßig Erzeuger-/Bearbeitungsspuren.
        for (auto const& page : doc->qpdf.getAllPages()) {
            QPDFObjectHandle p = page;
            if (p.hasKey("/PieceInfo")) { p.removeKey("/PieceInfo"); }
            if (p.hasKey("/Metadata")) { p.removeKey("/Metadata"); }
        }
        return PDFCORE_OK;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

// ============================================================================
// Epic Phase 23 – JPEG-Passthrough-Lesezugriff
// ============================================================================

int pdfcore_get_image_jpeg(pdfcore_document_t *doc, int page_index,
                           const char *image_name,
                           char **out, size_t *len)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !image_name || !out || !len) { return PDFCORE_ERR_OPEN; }
    *out = nullptr; *len = 0;
    try {
        std::string want = image_name;
        if (!want.empty() && want.front() != '/') { want = "/" + want; }

        auto pages = doc->qpdf.getAllPages();
        if (page_index < 0 || page_index >= static_cast<int>(pages.size())) {
            return PDFCORE_ERR_CHECK_FAILED;
        }
        QPDFObjectHandle res =
            resolve_inheritable(pages[static_cast<size_t>(page_index)], "/Resources");
        if (res.isNull() || !res.isDictionary()) { return PDFCORE_ERR_CHECK_FAILED; }
        QPDFObjectHandle xobjs = res.getKey("/XObject");
        if (xobjs.isNull() || !xobjs.isDictionary()) { return PDFCORE_ERR_CHECK_FAILED; }
        if (!xobjs.hasKey(want)) { return PDFCORE_ERR_CHECK_FAILED; }

        QPDFObjectHandle img = xobjs.getKey(want);
        QPDFObjectHandle st = dict_of(img).getKey("/Subtype");
        if (!(st.isName() && st.getName() == "/Image")) {
            return PDFCORE_ERR_CHECK_FAILED;
        }

        // Nur exakt DCTDecode als EINZIGER Filter → Bytes sind JPEG.
        QPDFObjectHandle f = dict_of(img).getKey("/Filter");
        bool dctOnly = false;
        if (f.isName()) {
            dctOnly = (f.getName() == "/DCTDecode");
        } else if (f.isArray()) {
            auto fv = f.getArrayAsVector();
            dctOnly = (fv.size() == 1 && fv[0].isName()
                       && fv[0].getName() == "/DCTDecode");
        }
        if (!dctOnly) { return PDFCORE_ERR_CHECK_FAILED; }

        auto buf = img.getRawStreamData();
        if (!buf) { return PDFCORE_ERR_INTERNAL; }
        size_t n = buf->getSize();
        char *copy = static_cast<char *>(malloc(n > 0 ? n : 1));
        if (!copy) { return PDFCORE_ERR_INTERNAL; }
        std::memcpy(copy, buf->getBuffer(), n);
        *out = copy;
        *len = n;
        return PDFCORE_OK;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_get_page_content(pdfcore_document_t *doc, int page_index,
                             char **out, size_t *len)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !out || !len || page_index < 0) { return PDFCORE_ERR_OPEN; }
    *out = nullptr; *len = 0;
    try {
        auto pages = doc->qpdf.getAllPages();
        if (page_index >= static_cast<int>(pages.size())) {
            return PDFCORE_ERR_CHECK_FAILED;
        }
        QPDFObjectHandle page = pages[static_cast<size_t>(page_index)];
        QPDFObjectHandle c = page.getKey("/Contents");
        std::vector<QPDFObjectHandle> streams;
        if (c.isArray()) {
            for (auto const& part : c.getArrayAsVector()) { streams.push_back(part); }
        } else if (c.isStream()) {
            streams.push_back(c);
        }
        std::string combined;
        for (auto& s : streams) {
            if (!s.isStream()) { continue; }
            auto buf = s.getStreamData(qpdf_dl_generalized);
            if (!buf || buf->getSize() == 0) { continue; }
            // Masterplan D6: Die Grenze zwischen zwei Teilströmen ist nach
            // der Norm immer eine Token-Grenze. Ohne Trenner verschmolz ein
            // „Q“ am Ende mit einem „q“ am Anfang zu „Qq“.
            if (!combined.empty()) { combined.push_back('\n'); }
            combined.append(reinterpret_cast<const char*>(buf->getBuffer()),
                            static_cast<size_t>(buf->getSize()));
        }
        char *copy = static_cast<char *>(malloc(combined.size() + 1));
        if (!copy) { return PDFCORE_ERR_INTERNAL; }
        std::memcpy(copy, combined.data(), combined.size());
        copy[combined.size()] = '\0';
        *out = copy;
        *len = combined.size();
        return PDFCORE_OK;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

// ============================================================================
// Phase 1b – JPEG-Backend (mozjpeg)
// ============================================================================

namespace {

/* libjpeg bricht über error_exit ab, ohne zurückzukehren. Das setjmp hier
 * fängt den Abbruch und macht daraus einen Fehlercode – es verlässt nie eine
 * Exception oder ein longjmp diese Übersetzungseinheit. */
struct jpeg_jmp_context {
    jpeg_error_mgr pub;
    jmp_buf env;
};

void jpeg_jump_on_error(j_common_ptr cinfo)
{
    longjmp(reinterpret_cast<jpeg_jmp_context *>(cinfo->err)->env, 1);
}

char *malloc_copy(const unsigned char *src, size_t n)
{
    char *copy = static_cast<char *>(malloc(n > 0 ? n : 1));
    if (!copy) { return nullptr; }
    if (n > 0) { std::memcpy(copy, src, n); }
    return copy;
}

} // namespace

int pdfcore_jpeg_repack(const unsigned char *jpeg, size_t jpeg_len,
                        int progressive, unsigned char **out, size_t *out_len)
{
    PDFCORE_GUARD_BEGIN
    if (!jpeg || jpeg_len == 0 || !out || !out_len) { return PDFCORE_JPEG_REPACK_ERR; }
    *out = nullptr; *out_len = 0;

    jpeg_decompress_struct srcinfo;
    jpeg_compress_struct dstinfo;
    jpeg_jmp_context jerr;
    unsigned char *outbuffer = nullptr;
    unsigned long outsize = 0;
    std::memset(&srcinfo, 0, sizeof(srcinfo));
    std::memset(&dstinfo, 0, sizeof(dstinfo));

    if (setjmp(jerr.env)) {
        jpeg_destroy_decompress(&srcinfo);
        jpeg_destroy_compress(&dstinfo);
        if (outbuffer) { free(outbuffer); }
        return PDFCORE_JPEG_REPACK_ERR;
    }

    srcinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpeg_jump_on_error;
    jpeg_create_decompress(&srcinfo);

    dstinfo.err = srcinfo.err;
    jpeg_create_compress(&dstinfo);

    jpeg_mem_src(&srcinfo, jpeg, static_cast<unsigned long>(jpeg_len));
    jpeg_read_header(&srcinfo, TRUE);

    // Skip-Regel: SOF2 IST bereits die Zielverpackung – Koeffizienten und
    // Scans stehen schon so drin wie der Repack sie schreiben würde.
    if (srcinfo.progressive_mode) {
        jpeg_destroy_decompress(&srcinfo);
        jpeg_destroy_compress(&dstinfo);
        return PDFCORE_JPEG_REPACK_SKIP;
    }

    jvirt_barray_ptr *coef_arrays = jpeg_read_coefficients(&srcinfo);

    // Koeffizienten unverändert übernehmen. jpeg_copy_critical_parameters
    // startet mit den mozjpeg-Defaults (optimierte Huffman-Tabellen,
    // progressive Scans mit Scan-Optimierung) und kopiert Quantisierungs-
    // tabellen, Abtastfaktoren und Farbraum aus der Quelle.
    jpeg_copy_critical_parameters(&srcinfo, &dstinfo);
    dstinfo.optimize_coding = TRUE;
    if (!progressive) {
        // „Maximale Kompatibilität": Baseline ohne Progressive-Scans.
        dstinfo.scan_info = nullptr;
        dstinfo.num_scans = 0;
        jpeg_c_set_bool_param(&dstinfo, JBOOLEAN_OPTIMIZE_SCANS, FALSE);
    }

    jpeg_mem_dest(&dstinfo, &outbuffer, &outsize);
    jpeg_write_coefficients(&dstinfo, coef_arrays);
    jpeg_finish_compress(&dstinfo);

    jpeg_destroy_compress(&dstinfo);
    jpeg_destroy_decompress(&srcinfo);

    char *copy = malloc_copy(outbuffer, outsize);
    free(outbuffer);
    if (!copy) { return PDFCORE_JPEG_REPACK_ERR; }
    *out = reinterpret_cast<unsigned char *>(copy);
    *out_len = outsize;
    return PDFCORE_JPEG_REPACK_OK;
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

static int jpeg_encode_impl(const unsigned char *pixels, size_t pixels_len,
                            int width, int height, int components,
                            int quality, int fast_mode, int chroma_444,
                            unsigned char **out, size_t *out_len)
{
    if (!pixels || !out || !out_len) { return PDFCORE_ERR_INTERNAL; }
    if (width <= 0 || height <= 0 || quality < 1) { return PDFCORE_ERR_INTERNAL; }
    // Grau und RGB direkt; CMYK & Co. bewusst ablehnen – dort entscheidet
    // der Aufrufer über das Fallback-Backend (Adobe-APP14-Konvention).
    size_t needed = static_cast<size_t>(width) * static_cast<size_t>(height);
    if (components == 3) { needed *= 3; }
    else if (components != 1) { return PDFCORE_ERR_INTERNAL; }
    if (pixels_len < needed) { return PDFCORE_ERR_INTERNAL; }

    *out = nullptr; *out_len = 0;

    jpeg_compress_struct cinfo;
    jpeg_jmp_context jerr;
    unsigned char *outbuffer = nullptr;
    unsigned long outsize = 0;
    std::memset(&cinfo, 0, sizeof(cinfo));

    if (setjmp(jerr.env)) {
        jpeg_destroy_compress(&cinfo);
        if (outbuffer) { free(outbuffer); }
        return PDFCORE_ERR_INTERNAL;
    }

    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpeg_jump_on_error;
    jpeg_create_compress(&cinfo);

    // Profil explizit setzen: erst MAX_COMPRESSION vor jpeg_set_defaults, damit
    // dieselben Robidoux-Quantisierungstabellen gewählt werden; DANACH schaltet
    // fast_mode gezielt ab (1 = nur ohne Progressive-Scans → 100 % bitidentische
    // dekodierte Pixel; 2 = zusätzlich ohne Trellis/Deringing → ~10× schneller).
    jpeg_c_set_int_param(&cinfo, JINT_COMPRESS_PROFILE, JCP_MAX_COMPRESSION);
    cinfo.image_width = static_cast<JDIMENSION>(width);
    cinfo.image_height = static_cast<JDIMENSION>(height);
    cinfo.input_components = components;
    cinfo.in_color_space = components == 1 ? JCS_GRAYSCALE : JCS_RGB;
    jpeg_set_defaults(&cinfo);
    if (chroma_444 && components == 3) {
        cinfo.comp_info[0].h_samp_factor = 1;
        cinfo.comp_info[0].v_samp_factor = 1;
    }
    if (fast_mode >= 1) {
        jpeg_c_set_bool_param(&cinfo, JBOOLEAN_OPTIMIZE_SCANS, FALSE);
        cinfo.scan_info = nullptr;
        cinfo.num_scans = 0;
        cinfo.optimize_coding = FALSE;
    }
    if (fast_mode >= 2) {
        jpeg_c_set_bool_param(&cinfo, JBOOLEAN_TRELLIS_QUANT, FALSE);
        jpeg_c_set_bool_param(&cinfo, JBOOLEAN_TRELLIS_QUANT_DC, FALSE);
        jpeg_c_set_bool_param(&cinfo, JBOOLEAN_OVERSHOOT_DERINGING, FALSE);
    }
    jpeg_set_quality(&cinfo, std::min(quality, 100), TRUE);

    jpeg_mem_dest(&cinfo, &outbuffer, &outsize);
    jpeg_start_compress(&cinfo, TRUE);
    size_t stride = static_cast<size_t>(width) * static_cast<size_t>(components);
    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = const_cast<JSAMPROW>(
            pixels + static_cast<size_t>(cinfo.next_scanline) * stride);
        jpeg_write_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);

    char *copy = malloc_copy(outbuffer, outsize);
    free(outbuffer);
    if (!copy) { return PDFCORE_ERR_INTERNAL; }
    *out = reinterpret_cast<unsigned char *>(copy);
    *out_len = outsize;
    return PDFCORE_OK;
}

int pdfcore_jpeg_encode(const unsigned char *pixels, size_t pixels_len,
                        int width, int height, int components,
                        int quality, unsigned char **out, size_t *out_len)
{
    PDFCORE_GUARD_BEGIN
    return jpeg_encode_impl(pixels, pixels_len, width, height, components,
                            quality, 0, 0, out, out_len);
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_jpeg_encode_fast(const unsigned char *pixels, size_t pixels_len,
                             int width, int height, int components,
                             int quality, int fast_mode,
                             unsigned char **out, size_t *out_len)
{
    PDFCORE_GUARD_BEGIN
    return jpeg_encode_impl(pixels, pixels_len, width, height, components,
                            quality, fast_mode < 1 ? 1 : fast_mode, 0, out, out_len);
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_jpeg_encode_ex(const unsigned char *pixels, size_t pixels_len,
                           int width, int height, int components,
                           int quality, int fast_mode, int chroma_444,
                           unsigned char **out, size_t *out_len)
{
    PDFCORE_GUARD_BEGIN
    return jpeg_encode_impl(pixels, pixels_len, width, height, components,
                            quality, fast_mode < 0 ? 0 : fast_mode,
                            chroma_444 != 0 ? 1 : 0, out, out_len);
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

// MARK: - Phase 6C – verlustbehafteter CMYK-Re-Encode (mozjpeg)

int pdfcore_jpeg_encode_cmyk(const unsigned char *pixels, size_t pixels_len,
                             int width, int height,
                             int quality, unsigned char **out, size_t *out_len)
{
    PDFCORE_GUARD_BEGIN
    if (!pixels || !out || !out_len) { return PDFCORE_ERR_INTERNAL; }
    if (width <= 0 || height <= 0 || quality < 1) { return PDFCORE_ERR_INTERNAL; }
    size_t needed = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
    if (pixels_len < needed) { return PDFCORE_ERR_INTERNAL; }

    *out = nullptr; *out_len = 0;

    jpeg_compress_struct cinfo;
    jpeg_jmp_context jerr;
    unsigned char *outbuffer = nullptr;
    unsigned char *swapped = nullptr;
    unsigned long outsize = 0;
    std::memset(&cinfo, 0, sizeof(cinfo));

    if (setjmp(jerr.env)) {
        jpeg_destroy_compress(&cinfo);
        if (outbuffer) { free(outbuffer); }
        if (swapped) { free(swapped); }
        return PDFCORE_ERR_INTERNAL;
    }

    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpeg_jump_on_error;
    jpeg_create_compress(&cinfo);

    // Profil explizit setzen (ist der Bibliotheksdefault): progressive Scans
    // mit Scan-Optimierung, Trellis-Quantisierung, optimierte Huffman-Tabellen.
    jpeg_c_set_int_param(&cinfo, JINT_COMPRESS_PROFILE, JCP_MAX_COMPRESSION);
    cinfo.image_width = static_cast<JDIMENSION>(width);
    cinfo.image_height = static_cast<JDIMENSION>(height);
    cinfo.input_components = 4;
    cinfo.in_color_space = JCS_CMYK;
    jpeg_set_defaults(&cinfo);
    // Adobe-Konvention: YCCK, transform 2. jpeg_set_colorspace setzt den
    // Adobe-APP14-Marker samt Transform-Byte selbst (jcmarker.c: 2 für
    // JCS_YCCK, 0 für JCS_CMYK) – genau die Konvention, die auch die Leser
    // im Feld erwarten.
    jpeg_set_colorspace(&cinfo, JCS_YCCK);
    jpeg_set_quality(&cinfo, std::min(quality, 100), TRUE);
    // 4:4:4 – keine Subsampling-Faktoren auf irgendeiner der vier Platten.
    // Die Entscheidung steht im Header: Druckfarbenplatten sind gleichwertig,
    // und CMYK-JPEGs im Feld sind üblicherweise ebenfalls ungesampelt.
    for (int ci = 0; ci < cinfo.num_components; ++ci) {
        cinfo.comp_info[ci].h_samp_factor = 1;
        cinfo.comp_info[ci].v_samp_factor = 1;
    }

    jpeg_mem_dest(&cinfo, &outbuffer, &outsize);

    // Adobe-Konvention, YCCK (transform 2): Die Datei trägt YCC über den
    // UNINVERTIERTEN CMY-Werten und den K-Kanal INVERTIERT (255 - K).
    // Adobe-konforme Leser (ImageIO/CoreGraphics, PDFKit, Acrobat, pdf.js)
    // nehmen CMY unverändert aus dem YCC-Umlauf und invertieren K zurück.
    // libjpegs cmyk_ycck_convert invertiert C/M/Y dagegen SELBST vor dem
    // YCC-Umlauf und lässt K unangetastet – der Shim gleicht beides aus,
    // indem er ALLE VIER Komponenten vor der Übergabe invertiert: Die
    // Doppelinversion von C/M/Y hebt sich auf, K landet invertiert in der
    // Datei. Bodenwahrheit: Re-Encode eines echten Adobe-CMYK-JPEG
    // (IPCC/CVF-Korpus, transform 0) durch diesen Weg dekodiert ImageIO
    // wieder farbgleich zum Original.
    swapped = static_cast<unsigned char *>(malloc(needed));
    if (!swapped) {
        jpeg_destroy_compress(&cinfo);
        return PDFCORE_ERR_INTERNAL;
    }
    for (size_t i = 0; i < needed; ++i) {
        swapped[i] = static_cast<unsigned char>(0xFF - pixels[i]);
    }

    jpeg_start_compress(&cinfo, TRUE);
    size_t stride = static_cast<size_t>(width) * 4;
    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = const_cast<JSAMPROW>(
            swapped + static_cast<size_t>(cinfo.next_scanline) * stride);
        jpeg_write_scanlines(&cinfo, &row, 1);
    }
    free(swapped);
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);

    char *copy = malloc_copy(outbuffer, outsize);
    free(outbuffer);
    if (!copy) { return PDFCORE_ERR_INTERNAL; }
    *out = reinterpret_cast<unsigned char *>(copy);
    *out_len = outsize;
    return PDFCORE_OK;
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

// MARK: - Phase 4b – JPX/JPEG2000-Eingabedekodierung (OpenJPEG)

namespace {

void jpx_quiet_message(const char *, void *)
{
    // Openjpeg schreibt Fehler auf stderr – im App-/Testlauf Lärm ohne Wert,
    // der Fehlerfall wird über den Rückgabecode gemeldet.
}

/// In-Memory-Stream über die ÖFFENTLICHE opj_stream_create-API.
/// (opj_stream_create_memory_stream ist in OpenJPEG 2.5 nicht exportiert.)
struct jpx_mem_source {
    const unsigned char *data;
    OPJ_SIZE_T size;
    OPJ_SIZE_T pos;
};

OPJ_SIZE_T jpx_mem_read(void *dst, OPJ_SIZE_T n, void *user)
{
    jpx_mem_source *src = static_cast<jpx_mem_source *>(user);
    if (!src || src->pos >= src->size || n == 0) {
        return static_cast<OPJ_SIZE_T>(-1);   // EOF-Signal
    }
    OPJ_SIZE_T avail = src->size - src->pos;
    if (n > avail) { n = avail; }
    std::memcpy(dst, src->data + src->pos, n);
    src->pos += n;
    return n;
}

OPJ_OFF_T jpx_mem_skip(OPJ_OFF_T n, void *user)
{
    jpx_mem_source *src = static_cast<jpx_mem_source *>(user);
    if (!src || n < 0) { return -1; }
    OPJ_SIZE_T remaining = src->size - src->pos;
    OPJ_SIZE_T ask = static_cast<OPJ_SIZE_T>(n);
    if (ask > remaining) {
        // Über das Ende hinaus skippen ist bei unseekable Strömen ein
        // Fehler; wir melden ihn, statt still am EOF vorbeizurutschen.
        return -1;
    }
    src->pos += ask;
    return n;
}

OPJ_BOOL jpx_mem_seek(OPJ_OFF_T n, void *user)
{
    jpx_mem_source *src = static_cast<jpx_mem_source *>(user);
    if (!src || n < 0 || static_cast<OPJ_SIZE_T>(n) > src->size) { return OPJ_FALSE; }
    src->pos = static_cast<OPJ_SIZE_T>(n);
    return OPJ_TRUE;
}

void jpx_put_u32(std::vector<unsigned char> &out, OPJ_UINT32 v)
{
    out.push_back(static_cast<unsigned char>(v & 0xFF));
    out.push_back(static_cast<unsigned char>((v >> 8) & 0xFF));
    out.push_back(static_cast<unsigned char>((v >> 16) & 0xFF));
    out.push_back(static_cast<unsigned char>((v >> 24) & 0xFF));
}

/// Quelle als JP2-Datei (mit Boxen) oder nackter Codestream? Die jP-
/// Signaturbox steht in JP2-/JPX-Dateien immer zuerst.
bool jpx_has_jp2_signature(const unsigned char *data, size_t len)
{
    static const unsigned char sig[12] = {
        0x00, 0x00, 0x00, 0x0C, 0x6A, 0x50, 0x20, 0x20,   /* "jP  " */
        0x0D, 0x0A, 0x87, 0x0A
    };
    return len >= 12 && std::memcmp(data, sig, 12) == 0;
}

} // namespace

int pdfcore_jpx_decode(const unsigned char *data, size_t data_len,
                       int reduce, unsigned char **out, size_t *out_len)
{
    PDFCORE_GUARD_BEGIN
    if (!data || data_len == 0 || !out || !out_len) { return PDFCORE_ERR_INTERNAL; }
    *out = nullptr; *out_len = 0;

    opj_codec_t *codec = nullptr;
    opj_stream_t *stream = nullptr;
    opj_image_t *image = nullptr;
    jpx_mem_source source{ data, static_cast<OPJ_SIZE_T>(data_len), 0 };

    auto fail = [&](int code) {
        if (image) { opj_image_destroy(image); }
        if (stream) { opj_stream_destroy(stream); }
        if (codec) { opj_destroy_codec(codec); }
        return code;
    };

    /* Codec-Instanz je Aufruf – openjpeg ist instanzweise nicht threadsafe,
     * ein frischer Codec je Aufruf macht die Funktion frei benutzbar. */
    int format = jpx_has_jp2_signature(data, data_len) ? OPJ_CODEC_JP2
                                                       : OPJ_CODEC_J2K;
    codec = opj_create_decompress(static_cast<OPJ_CODEC_FORMAT>(format));
    if (!codec) { return fail(PDFCORE_ERR_INTERNAL); }
    opj_set_error_handler(codec, jpx_quiet_message, nullptr);

    opj_dparameters_t params;
    opj_set_default_decoder_parameters(&params);
    params.cp_reduce = reduce < 0 ? 0 : (reduce > 30 ? 30u
                                    : static_cast<OPJ_UINT32>(reduce));
    if (!opj_setup_decoder(codec, &params)) { return fail(PDFCORE_ERR_INTERNAL); }

    stream = opj_stream_create(1 << 16, OPJ_TRUE);
    if (!stream) { return fail(PDFCORE_ERR_INTERNAL); }
    opj_stream_set_read_function(stream, jpx_mem_read);
    opj_stream_set_skip_function(stream, jpx_mem_skip);
    opj_stream_set_seek_function(stream, jpx_mem_seek);
    opj_stream_set_user_data(stream, &source, nullptr);
    opj_stream_set_user_data_length(stream, source.size);

    if (!opj_read_header(stream, codec, &image) || !image) {
        return fail(PDFCORE_ERR_CHECK_FAILED);
    }
    /* Ganze Adresse (0,0,0,0) = gesamtes Bild dekodieren. */
    if (!opj_set_decode_area(codec, image, 0, 0, 0, 0) ||
        !opj_decode(codec, stream, image) ||
        !opj_end_decompress(codec, stream)) {
        return fail(PDFCORE_ERR_CHECK_FAILED);
    }

    int comps = image->numcomps;
    if (comps < 1 || comps > 4) { return fail(PDFCORE_ERR_CHECK_FAILED); }
    for (int c = 0; c < comps; ++c) {
        /* prec > 16 ist in PDF unrealistisch; ohne Daten keine Ausgabe. */
        if (image->comps[c].prec < 1 || image->comps[c].prec > 16 ||
            image->comps[c].w < 1 || image->comps[c].h < 1 ||
            !image->comps[c].data) {
            return fail(PDFCORE_ERR_CHECK_FAILED);
        }
    }

    /* Referenzraster = Masse der Komponente 0 (nach cp_reduce). Alle
     * anderen Komponenten werden notfalls darauf hochgerechnet. */
    OPJ_UINT32 refW = image->comps[0].w;
    OPJ_UINT32 refH = image->comps[0].h;
    bool uniform = true;
    for (int c = 1; c < comps; ++c) {
        if (image->comps[c].w != refW || image->comps[c].h != refH) { uniform = false; }
    }

    size_t payloadLen = static_cast<size_t>(refW) * static_cast<size_t>(refH)
                        * static_cast<size_t>(comps);

    std::vector<unsigned char> buffer;
    buffer.reserve(32 + static_cast<size_t>(comps) * 24 + payloadLen);
    buffer.push_back('J'); buffer.push_back('P');
    buffer.push_back('X'); buffer.push_back('D');
    buffer.push_back(1);                      /* Version */
    buffer.push_back(static_cast<unsigned char>(comps));
    buffer.push_back(static_cast<unsigned char>(image->comps[0].prec));
    buffer.push_back(image->comps[0].sgnd ? 1 : 0);
    jpx_put_u32(buffer, uniform ? 1u : 0u);
    jpx_put_u32(buffer, refW);
    jpx_put_u32(buffer, refH);
    jpx_put_u32(buffer, 32);
    jpx_put_u32(buffer, static_cast<OPJ_UINT32>(32 + comps * 24));
    jpx_put_u32(buffer, static_cast<OPJ_UINT32>(payloadLen));
    for (int c = 0; c < comps; ++c) {
        jpx_put_u32(buffer, image->comps[c].w);
        jpx_put_u32(buffer, image->comps[c].h);
        jpx_put_u32(buffer, image->comps[c].dx);
        jpx_put_u32(buffer, image->comps[c].dy);
        jpx_put_u32(buffer, image->comps[c].prec);
        jpx_put_u32(buffer, image->comps[c].sgnd ? 1u : 0u);
    }
    const size_t payloadOffset = buffer.size();

    /* Planar (je Komponente eigenes w/h) → interleaved 8-bit Zielpuffer.
     * prec ≤ 8 roh, 9..16 um (prec-8) geschoben, vorzeichenbehaftete Werte
     * bekommen vorher den Offset 2^(prec-1). */
    buffer.resize(payloadOffset + payloadLen);
    for (int c = 0; c < comps; ++c) {
        const opj_image_comp &comp = image->comps[c];
        OPJ_UINT32 shift = comp.prec > 8 ? comp.prec - 8 : 0;
        OPJ_INT32 offset = comp.sgnd ? static_cast<OPJ_INT32>(1u << (comp.prec - 1)) : 0;
        const OPJ_INT32 *srcData = comp.data;
        OPJ_UINT32 compW = comp.w, compH = comp.h;
        for (OPJ_UINT32 y = 0; y < refH; ++y) {
            OPJ_UINT32 srcY = compH == refH ? y : y * compH / refH;
            for (OPJ_UINT32 x = 0; x < refW; ++x) {
                OPJ_UINT32 srcX = compW == refW ? x : x * compW / refW;
                OPJ_INT32 v = srcData[static_cast<size_t>(srcY) * compW + srcX];
                v += offset;
                v >>= static_cast<int>(shift);
                if (v < 0) { v = 0; }
                if (v > 255) { v = 255; }
                buffer[payloadOffset
                       + (static_cast<size_t>(y) * refW + x) * comps + c]
                    = static_cast<unsigned char>(v);
            }
        }
    }

    opj_image_destroy(image);
    opj_stream_destroy(stream);
    opj_destroy_codec(codec);

    char *copy = malloc_copy(buffer.data(), buffer.size());
    if (!copy) { return PDFCORE_ERR_INTERNAL; }
    *out = reinterpret_cast<unsigned char *>(copy);
    *out_len = buffer.size();
    return PDFCORE_OK;
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_replace_image_stream_bytes(pdfcore_document_t *doc,
                                       int obj_number, int generation,
                                       const unsigned char *bytes, size_t len)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !bytes || len == 0) { return PDFCORE_ERR_OPEN; }
    try {
        QPDFObjectHandle target = find_image_object(doc->qpdf, obj_number, generation);
        if (target.isNull()) { return PDFCORE_ERR_CHECK_FAILED; }

        // Ein DCTDecode-Stream, höchstens mit Transportfiltern davor
        // (ASCII85/Hex, Flate, LZW, RunLength). Die übergebenen Bytes sind
        // ein JPEG; Vorfilter fallen weg (Masterplan B5: ASCII85 kostet ein
        // Viertel mehr Bytes und ist nur Transportkodierung).
        QPDFObjectHandle f = dict_of(target).getKey("/Filter");
        QPDFObjectHandle parms = dict_of(target).getKey("/DecodeParms");
        std::vector<QPDFObjectHandle> fv;
        if (f.isName()) { fv.push_back(f); }
        else if (f.isArray()) { fv = f.getArrayAsVector(); }
        auto isName = [](QPDFObjectHandle h, std::initializer_list<char const*> names) {
            if (!h.isName()) { return false; }
            for (char const* n : names) { if (h.getName() == n) { return true; } }
            return false;
        };
        if (fv.empty() || !isName(fv.back(), {"/DCTDecode", "/DCT"})) { return PDFCORE_ERR_CHECK_FAILED; }
        for (size_t i = 0; i + 1 < fv.size(); ++i) {
            if (!isName(fv[i], {"/ASCII85Decode", "/A85", "/ASCIIHexDecode", "/AHx", "/FlateDecode",
                                "/Fl", "/LZWDecode", "/LZW", "/RunLengthDecode", "/RL"})) {
                return PDFCORE_ERR_CHECK_FAILED;
            }
        }

        std::string data(reinterpret_cast<const char *>(bytes), len);
        if (fv.size() == 1) {
            // replaceStreamData erhält den BISHERIGEN Filter und DecodeParms
            // zurück: Ein leeres Handle würde /Filter durch null ERSETZEN – der
            // Key fiele beim Schreiben weg und der JPEG-Strom verlöre seinen
            // Filter. So bleibt das Wörterbuch exakt, wie es war, bis auf /Length.
            target.replaceStreamData(data, f, parms);
        } else {
            QPDFObjectHandle dctParms = parms.isArray() && parms.getArrayNItems() == static_cast<int>(fv.size())
                ? parms.getArrayItem(static_cast<int>(fv.size()) - 1) : QPDFObjectHandle::newNull();
            target.replaceStreamData(data, QPDFObjectHandle::newName("/DCTDecode"),
                                     dctParms.isDictionary() ? dctParms : QPDFObjectHandle::newNull());
        }
        return PDFCORE_OK;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

// ============================================================================
// Phase 3-Followup – Zopfli-Repack einzelner Flate-Streams (nur Max-Preset).
// Konventionen siehe pdfcore.h. Der Repack operiert auf der ROHEN
// zlib-Stufe: inflate (ohne Predictor – der ist reine Dekodier-Semantik
// und bleibt im Wörterbuch gültig), dann Zopfli-DEFLATE. Dekodierte Bytes
// sind dadurch bitidentisch; nur die Verpackung schrumpft.
// ============================================================================

namespace {

/* Findet ein beliebiges Stream-Objekt anhand seiner Objektidentität. */
/* Direkter Zugriff wie find_image_object (Masterplan C1). */
QPDFObjectHandle find_stream_object(QPDF& qpdf, int objNumber, int generation)
{
    if (objNumber <= 0 || generation < 0) { return QPDFObjectHandle::newNull(); }
    QPDFObjectHandle obj = qpdf.getObject(objNumber, generation);
    return (!obj.isNull() && obj.isStream()) ? obj : QPDFObjectHandle::newNull();
}

/* true, wenn /Filter EXAKT /FlateDecode ist (Name oder Ein-Element-Array). */
bool filter_is_flate_only(QPDFObjectHandle streamDict)
{
    QPDFObjectHandle f = streamDict.getKey("/Filter");
    if (f.isName()) { return f.getName() == "/FlateDecode"; }
    if (f.isArray()) {
        auto fv = f.getArrayAsVector();
        return fv.size() == 1 && fv[0].isName()
            && fv[0].getName() == "/FlateDecode";
    }
    return false;
}

} // namespace

int pdfcore_zlib_inflate(const unsigned char *data, size_t data_len,
                         size_t max_content_bytes,
                         unsigned char **out, size_t *out_len)
{
    PDFCORE_GUARD_BEGIN
    if (!data || data_len == 0 || !out || !out_len) { return PDFCORE_ERR_OPEN; }
    *out = nullptr; *out_len = 0;

    z_stream stream;
    std::memset(&stream, 0, sizeof(stream));
    if (inflateInit(&stream) != Z_OK) { return PDFCORE_ERR_INTERNAL; }

    std::vector<unsigned char> content;
    unsigned char chunk[65536];
    stream.next_in = const_cast<Bytef *>(data);
    stream.avail_in = static_cast<uInt>(data_len);
    int status = Z_OK;
    while (true) {
        stream.next_out = chunk;
        stream.avail_out = sizeof(chunk);
        status = inflate(&stream, Z_NO_FLUSH);
        if (status != Z_OK && status != Z_STREAM_END && status != Z_BUF_ERROR) {
            break;
        }
        size_t produced = sizeof(chunk) - stream.avail_out;
        content.insert(content.end(), chunk, chunk + produced);
        if (content.size() > max_content_bytes) {
            // Speicherschutz: Ein kleiner zlib-Strom kann gigantisch
            // aufblähen. Solche Streams überspringt der Aufrufer.
            inflateEnd(&stream);
            return PDFCORE_ERR_CHECK_FAILED;
        }
        if (status == Z_STREAM_END) {
            char *copy = malloc_copy(content.data(), content.size());
            inflateEnd(&stream);
            if (!copy) { return PDFCORE_ERR_INTERNAL; }
            *out = reinterpret_cast<unsigned char *>(copy);
            *out_len = content.size();
            return PDFCORE_OK;
        }
        if (status == Z_BUF_ERROR && produced == 0) { break; }
    }
    inflateEnd(&stream);
    return PDFCORE_ERR_CHECK_FAILED;
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_zopfli_compress(const unsigned char *data, size_t data_len,
                            unsigned char **out, size_t *out_len)
{
    PDFCORE_GUARD_BEGIN
    if (!data || data_len == 0 || !out || !out_len) { return PDFCORE_ERR_OPEN; }
    *out = nullptr; *out_len = 0;

    ZopfliOptions options;
    ZopfliInitOptions(&options);
    // Voreinstellungen des zopfli-CLI (numiterations 15) – der Kompromiss
    // aus Größe und Laufzeit, den die Phase-3a-Messung zugrunde legt.
    unsigned char *buffer = nullptr;
    size_t size = 0;
    ZopfliCompress(&options, ZOPFLI_FORMAT_ZLIB,
                   data, data_len, &buffer, &size);
    if (!buffer || size == 0) { return PDFCORE_ERR_INTERNAL; }
    char *copy = malloc_copy(buffer, size);
    free(buffer);
    if (!copy) { return PDFCORE_ERR_INTERNAL; }
    *out = reinterpret_cast<unsigned char *>(copy);
    *out_len = size;
    return PDFCORE_OK;
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_flate_stream_list(pdfcore_document_t *doc, size_t min_raw_bytes,
                              char ***out, int *count)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !out || !count) { return PDFCORE_ERR_OPEN; }
    *out = nullptr; *count = 0;
    try {
        std::vector<std::string> entries;
        for (auto& obj : doc->qpdf.getAllObjects()) {
            if (!obj.isStream()) { continue; }
            QPDFObjectHandle dict = obj.getDict();
            if (!filter_is_flate_only(dict)) { continue; }
            // ObjStm und XRef schreibt der qpdf-Writer ohnehin selbst neu –
            // dort wäre jede Mühe verloren.
            QPDFObjectHandle type = dict.getKey("/Type");
            if (type.isName()
                && (type.getName() == "/ObjStm" || type.getName() == "/XRef")) {
                continue;
            }
            size_t rawLen = 0;
            if (auto raw = obj.getRawStreamData()) { rawLen = raw->getSize(); }
            if (rawLen < min_raw_bytes) { continue; }
            QPDFObjGen og = obj.getObjGen();
            entries.push_back(std::to_string(og.getObj())
                              + "|" + std::to_string(og.getGen())
                              + "|" + std::to_string(rawLen));
        }
        if (entries.empty()) { return PDFCORE_OK; }
        char **array = static_cast<char **>(calloc(entries.size(), sizeof(char *)));
        if (!array) { return PDFCORE_ERR_INTERNAL; }
        for (size_t i = 0; i < entries.size(); ++i) {
            array[i] = strdup(entries[i].c_str());
            if (!array[i]) {
                pdfcore_free_strings(array, static_cast<int>(i));
                return PDFCORE_ERR_INTERNAL;
            }
        }
        *out = array;
        *count = static_cast<int>(entries.size());
        return PDFCORE_OK;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_get_image_indexed_lookup(pdfcore_document_t *doc,
                                     int obj_number, int generation,
                                     int *hival,
                                     unsigned char **out, size_t *len)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !hival || !out || !len) { return PDFCORE_ERR_OPEN; }
    *out = nullptr; *len = 0; *hival = 0;
    try {
        QPDFObjectHandle target = find_image_object(doc->qpdf, obj_number, generation);
        if (target.isNull()) { return PDFCORE_ERR_CHECK_FAILED; }
        QPDFObjectHandle cs = dict_of(target).getKey("/ColorSpace");
        if (!cs.isArray() || cs.getArrayNItems() < 4
            || !cs.getArrayItem(0).isName()
            || cs.getArrayItem(0).getName() != "/Indexed"
            || !cs.getArrayItem(2).isInteger()) {
            return PDFCORE_ERR_CHECK_FAILED;
        }
        long long high = cs.getArrayItem(2).getIntValue();
        if (high < 0 || high > 255) { return PDFCORE_ERR_CHECK_FAILED; }

        // Die Tabelle steht als String ODER als Stream im Dokument.
        QPDFObjectHandle lookup = cs.getArrayItem(3);
        std::string bytes;
        if (lookup.isString()) {
            bytes = lookup.getStringValue();
        } else if (lookup.isStream()) {
            std::shared_ptr<Buffer> data = lookup.getStreamData(qpdf_dl_all);
            bytes.assign(reinterpret_cast<const char *>(data->getBuffer()),
                         data->getSize());
        } else {
            return PDFCORE_ERR_CHECK_FAILED;
        }
        if (bytes.empty()) { return PDFCORE_ERR_CHECK_FAILED; }
        char *copy = malloc_copy(
            reinterpret_cast<const unsigned char *>(bytes.data()), bytes.size());
        if (!copy) { return PDFCORE_ERR_INTERNAL; }
        *out = reinterpret_cast<unsigned char *>(copy);
        *len = bytes.size();
        *hival = static_cast<int>(high);
        return PDFCORE_OK;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_get_stream_bytes(pdfcore_document_t *doc,
                             int obj_number, int generation,
                             unsigned char **out, size_t *len)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !out || !len) { return PDFCORE_ERR_OPEN; }
    *out = nullptr; *len = 0;
    try {
        QPDFObjectHandle target = find_stream_object(doc->qpdf, obj_number, generation);
        if (target.isNull()) { return PDFCORE_ERR_CHECK_FAILED; }
        auto buf = target.getRawStreamData();
        if (!buf) { return PDFCORE_ERR_INTERNAL; }
        size_t n = buf->getSize();
        char *copy = static_cast<char *>(malloc(n > 0 ? n : 1));
        if (!copy) { return PDFCORE_ERR_INTERNAL; }
        if (n > 0) { std::memcpy(copy, buf->getBuffer(), n); }
        *out = reinterpret_cast<unsigned char *>(copy);
        *len = n;
        return PDFCORE_OK;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_get_object_stream_bytes(pdfcore_document_t *doc,
                                    int obj_number, int generation,
                                    int decoded,
                                    char **out, size_t *len)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !out || !len) { return PDFCORE_ERR_OPEN; }
    *out = nullptr; *len = 0;
    try {
        QPDFObjectHandle target = find_stream_object(doc->qpdf, obj_number, generation);
        if (target.isNull()) { return PDFCORE_ERR_CHECK_FAILED; }

        std::shared_ptr<Buffer> buf;
        if (decoded) {
            // pipeStreamData meldet über den Rückgabewert, ob ALLE Filter
            // aufgelöst werden konnten. Nur dann sind die Bytes der Inhalt –
            // niemals Ersatzdaten liefern.
            Pl_Buffer collector("object-stream");
            Pl_Limit collector_limit("decode-limit", &collector, pdfcore_decode_limit(target));
            // decoded == 2 (Masterplan B5): nur allgemeine Filter (ASCII85,
            // ASCIIHex, Flate, LZW, RunLength) auflösen – ein JPEG hinter
            // ASCII85 kommt so als JPEG an. Sonst alles bis zu den Pixeln.
            bool filtered = target.pipeStreamData(
                &collector_limit, nullptr, 0,
                decoded == 2 ? qpdf_dl_generalized : qpdf_dl_all, false, false);
            if (!filtered) { return PDFCORE_ERR_CHECK_FAILED; }
            buf = std::shared_ptr<Buffer>(collector.getBuffer());
        } else {
            buf = target.getRawStreamData();
        }
        if (!buf) { return PDFCORE_ERR_CHECK_FAILED; }

        size_t n = buf->getSize();
        char *copy = static_cast<char *>(malloc(n > 0 ? n : 1));
        if (!copy) { return PDFCORE_ERR_INTERNAL; }
        if (n > 0) { std::memcpy(copy, buf->getBuffer(), n); }
        *out = copy;
        *len = n;
        return PDFCORE_OK;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_replace_stream_bytes(pdfcore_document_t *doc,
                                 int obj_number, int generation,
                                 const unsigned char *bytes, size_t len)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !bytes || len == 0) { return PDFCORE_ERR_OPEN; }
    try {
        QPDFObjectHandle target = find_stream_object(doc->qpdf, obj_number, generation);
        if (target.isNull()) { return PDFCORE_ERR_CHECK_FAILED; }
        if (!filter_is_flate_only(target.getDict())) {
            return PDFCORE_ERR_CHECK_FAILED;
        }
        // Wörterbuch UNVERÄNDERT – inklusive /DecodeParms: Der Predictor
        // wirkt auf den Inhalt, nicht auf die Verpackung, und bleibt damit
        // gültig. replaceStreamData mit den bisherigen Keys (gleiche
        // Begründung wie pdfcore_replace_image_stream_bytes).
        std::string data(reinterpret_cast<const char *>(bytes), len);
        target.replaceStreamData(data, target.getDict().getKey("/Filter"),
                                 target.getDict().getKey("/DecodeParms"));
        return PDFCORE_OK;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

void pdfcore_free_strings(char **arr, int count)
{
    PDFCORE_GUARD_BEGIN
    if (!arr) { return; }
    for (int i = 0; i < count; ++i) { free(arr[i]); }
    free(arr);
    PDFCORE_GUARD_END_VOID
}

// ============================================================================
// Phase 2b – Bilevel: CCITT G4 (libtiff, in-memory) + lossless JBIG2
// (jbig2enc + Leptonica). Konventionen siehe pdfcore.h.
// ============================================================================

namespace {

/* In-Memory-Datei für TIFFClientOpen – der Puffer wächst per realloc. */
struct tiff_memfile {
    unsigned char *buffer;
    size_t len;
    size_t cap;
    toff_t offset;
};

tsize_t tiff_mem_read(thandle_t handle, tdata_t dst, tsize_t n)
{
    tiff_memfile *mem = static_cast<tiff_memfile *>(handle);
    if (mem->offset >= static_cast<toff_t>(mem->len)) { return 0; }
    size_t available = mem->len - static_cast<size_t>(mem->offset);
    size_t take = static_cast<size_t>(n) < available ? static_cast<size_t>(n) : available;
    std::memcpy(dst, mem->buffer + mem->offset, take);
    mem->offset += take;
    return static_cast<tsize_t>(take);
}

tsize_t tiff_mem_write(thandle_t handle, tdata_t src, tsize_t n)
{
    tiff_memfile *mem = static_cast<tiff_memfile *>(handle);
    size_t end = static_cast<size_t>(mem->offset) + static_cast<size_t>(n);
    if (end > mem->cap) {
        size_t grown = end * 2 + 1024;
        unsigned char *next = static_cast<unsigned char *>(std::realloc(mem->buffer, grown));
        if (!next) { return 0; }
        mem->buffer = next;
        mem->cap = grown;
    }
    std::memcpy(mem->buffer + mem->offset, src, static_cast<size_t>(n));
    mem->offset += static_cast<toff_t>(n);
    if (end > mem->len) { mem->len = end; }
    return n;
}

toff_t tiff_mem_seek(thandle_t handle, toff_t offset, int whence)
{
    tiff_memfile *mem = static_cast<tiff_memfile *>(handle);
    switch (whence) {
        case SEEK_SET: mem->offset = offset; break;
        case SEEK_CUR: mem->offset += offset; break;
        case SEEK_END: mem->offset = static_cast<toff_t>(mem->len) + offset; break;
        default: return static_cast<toff_t>(-1);
    }
    return mem->offset;
}

int tiff_mem_close(thandle_t) { return 0; }

toff_t tiff_mem_size(thandle_t handle)
{
    return static_cast<toff_t>(static_cast<tiff_memfile *>(handle)->len);
}

int tiff_mem_map(thandle_t, tdata_t *, toff_t *) { return 0; }
void tiff_mem_unmap(thandle_t, tdata_t, toff_t) {}

/* Ein G4-Strom wird als EIN Strip geschrieben (RowsPerStrip = Höhe). */
bool g4_strip_payload(tiff_memfile &mem, unsigned char **out, size_t *out_len)
{
    TIFF *reader = TIFFClientOpen("pdfcore-g4", "r",
                                  reinterpret_cast<thandle_t>(&mem),
                                  tiff_mem_read, tiff_mem_write, tiff_mem_seek,
                                  tiff_mem_close, tiff_mem_size,
                                  tiff_mem_map, tiff_mem_unmap);
    if (!reader) { return false; }
    uint64_t *counts = nullptr;
    uint64_t *offsets = nullptr;
    bool ok = TIFFNumberOfStrips(reader) == 1
        && TIFFGetField(reader, TIFFTAG_STRIPBYTECOUNTS, &counts) != 0
        && TIFFGetField(reader, TIFFTAG_STRIPOFFSETS, &offsets) != 0
        && counts != nullptr && offsets != nullptr
        && counts[0] > 0
        && static_cast<size_t>(offsets[0]) + static_cast<size_t>(counts[0]) <= mem.len;
    if (ok) {
        char *copy = malloc_copy(mem.buffer + offsets[0],
                                 static_cast<size_t>(counts[0]));
        if (copy) {
            *out = reinterpret_cast<unsigned char *>(copy);
            *out_len = static_cast<size_t>(counts[0]);
        } else {
            ok = false;
        }
    }
    TIFFClose(reader);
    return ok;
}

/* Reihenbytes invertieren – Übersetzung zwischen der Bilevel-Pixelfolge
 * (1 = schwarz) und der Belegung des Fax-Codecs (0 = weiss / 1 = schwarz
 * MINISWHITE: der Codec rechnet mit 0-Bits als weissen Läufen). */
void complement_rows(unsigned char *rows, size_t row_bytes, int height)
{
    const size_t total = row_bytes * static_cast<size_t>(height);
    for (size_t i = 0; i < total; ++i) { rows[i] = static_cast<unsigned char>(~rows[i]); }
}

/* Bilevel-Pixelfolge (1 = schwarz, MSB-first je Byte) in ein Leptonica-1bpp-
 * Pix übernehmen. Pixel x sitzt im Bit 31-(x&31) des Wortes x/32 – je Wort
 * Big-Endian-Belegung, auf Little-Endian-Maschinen also Bytetausch. Bits
 * über der Bildbreite werden auf weiss (0) gezogen, damit der Symbol- und
 * Generic-Encoder keine Phantompixel am Zeilenende sieht. */
void fill_lept_pix(Pix *pix, const unsigned char *pixels, int width, int height)
{
    const size_t row_bytes = (static_cast<size_t>(width) + 7) / 8;
    const int trailing_mask_shift = width & 7;
    l_uint32 *data = pixGetData(pix);
    const l_int32 wpl = pixGetWpl(pix);
    for (int y = 0; y < height; ++y) {
        const unsigned char *src = pixels + static_cast<size_t>(y) * row_bytes;
        l_uint32 *row = data + static_cast<size_t>(y) * wpl;
        size_t x = 0;
        for (l_int32 word = 0; word < wpl; ++word) {
            l_uint32 value = 0;
            for (l_int32 b = 0; b < 4; ++b, ++x) {
                unsigned char byte = x < row_bytes ? src[x] : 0;
                if (trailing_mask_shift != 0
                    && x == row_bytes - 1) {
                    byte &= static_cast<unsigned char>(0xFFu << (8 - trailing_mask_shift));
                }
                value = (value << 8) | byte;
            }
            row[word] = value;
        }
    }
    pixSetPadBits(pix, 0);
}

/* Wörterbuch-Aufbau für die Bilevel-Ersetzung – strukturell derselbe Weg wie
 * replace_image_stream, aber mit BitsPerComponent 1 und den Phase-2b-
 * DecodeParms. `decode_parms` wird als vollständiges Dictionary übergeben. */
int replace_image_bilevel(pdfcore_document_t *doc,
                          int obj_number, int generation,
                          const unsigned char *bytes, size_t len,
                          int width, int height,
                          char const *filterName,
                          QPDFObjectHandle decode_parms)
{
    QPDFObjectHandle target = find_image_object(doc->qpdf, obj_number, generation);
    if (target.isNull()) { return PDFCORE_ERR_CHECK_FAILED; }

    QPDFObjectHandle oldDict = dict_of(target);
    // Explicit identity Decode is equivalent to the default for 1-bit
    // DeviceGray. Inversion and every other Decode remain protected.
    QPDFObjectHandle decode = oldDict.getKey("/Decode");
    QPDFObjectHandle bpc = oldDict.getKey("/BitsPerComponent");
    QPDFObjectHandle cs = oldDict.getKey("/ColorSpace");
    bool identityDecode = bpc.isInteger() && bpc.getIntValue() == 1 &&
        cs.isName() && cs.getName() == "/DeviceGray" &&
        decode.isArray() && decode.getArrayNItems() == 2 &&
        decode.getArrayItem(0).isNumber() && decode.getArrayItem(1).isNumber() &&
        decode.getArrayItem(0).getNumericValue() == 0.0 &&
        decode.getArrayItem(1).getNumericValue() == 1.0;
    if (blocks_jpeg_replacement(oldDict, identityDecode)) {
        return PDFCORE_ERR_CHECK_FAILED;
    }

    QPDFObjectHandle newDict = QPDFObjectHandle::newDictionary();
    newDict.replaceKey("/Type", QPDFObjectHandle::newName("/XObject"));
    newDict.replaceKey("/Subtype", QPDFObjectHandle::newName("/Image"));
    newDict.replaceKey("/Filter", QPDFObjectHandle::newName(filterName));
    newDict.replaceKey("/BitsPerComponent", QPDFObjectHandle::newInteger(1));
    newDict.replaceKey("/ColorSpace", QPDFObjectHandle::newName("/DeviceGray"));
    newDict.replaceKey("/Width", QPDFObjectHandle::newInteger(width));
    newDict.replaceKey("/Height", QPDFObjectHandle::newInteger(height));
    if (decode_parms.isDictionary()) {
        newDict.replaceKey("/DecodeParms", decode_parms);
    }

    // Masken- und Erklärbeziehungen mitnehmen (wie beim JPEG-Ersatz): Eine
    // 1-bit-Bildfläche mit /SMask behält ihre Transparenz.
    for (char const* key : {"/SMask", "/Mask", "/SMaskInData"}) {
        QPDFObjectHandle v = oldDict.getKey(key);
        if (!v.isNull()) { newDict.replaceKey(key, v); }
    }
    if (!carry_smask_with_resize(doc, target, oldDict, newDict, width, height)) {
        return PDFCORE_ERR_CHECK_FAILED;
    }
    for (char const* key : {"/Intent", "/Interpolate", "/Metadata",
                            "/StructParent", "/OC"}) {
        QPDFObjectHandle v = oldDict.getKey(key);
        if (!v.isNull()) { newDict.replaceKey(key, v); }
    }

    std::string data(reinterpret_cast<const char *>(bytes), len);
    target.replaceStreamData(
        data, QPDFObjectHandle::newNull(), QPDFObjectHandle::newNull());
    QPDFObjectHandle streamDict = target.getDict();
    for (auto const& key : streamDict.getKeys()) {
        if (!newDict.hasKey(key) && key != "/Length") {
            streamDict.removeKey(key);
        }
    }
    for (auto const& key : newDict.getKeys()) {
        streamDict.replaceKey(key, newDict.getKey(key));
    }
    return PDFCORE_OK;
}

} // namespace

int pdfcore_g4_encode(const unsigned char *pixels, size_t pixels_len,
                      int width, int height,
                      unsigned char **out, size_t *out_len)
{
    PDFCORE_GUARD_BEGIN
    if (!pixels || !out || !out_len) { return PDFCORE_ERR_INTERNAL; }
    *out = nullptr; *out_len = 0;
    if (width <= 0 || height <= 0) { return PDFCORE_ERR_INTERNAL; }
    const size_t row_bytes = (static_cast<size_t>(width) + 7) / 8;
    if (pixels_len < row_bytes * static_cast<size_t>(height)) { return PDFCORE_ERR_INTERNAL; }

    tiff_memfile mem = {};
    TIFF *tif = TIFFClientOpen("pdfcore-g4", "w",
                               reinterpret_cast<thandle_t>(&mem),
                               tiff_mem_read, tiff_mem_write, tiff_mem_seek,
                               tiff_mem_close, tiff_mem_size,
                               tiff_mem_map, tiff_mem_unmap);
    if (!tif) { std::free(mem.buffer); return PDFCORE_ERR_INTERNAL; }

    bool ok = true;
    std::vector<unsigned char> scratch(row_bytes);
    ok = TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, static_cast<uint32_t>(width))
      && TIFFSetField(tif, TIFFTAG_IMAGELENGTH, static_cast<uint32_t>(height))
      && TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, 1)
      && TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, 1)
      && TIFFSetField(tif, TIFFTAG_COMPRESSION, COMPRESSION_CCITTFAX4)
      && TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_MINISWHITE)
      && TIFFSetField(tif, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT)
      && TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG)
      && TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, static_cast<uint32_t>(height));
    for (int y = 0; ok && y < height; ++y) {
        std::memcpy(scratch.data(), pixels + static_cast<size_t>(y) * row_bytes, row_bytes);
        complement_rows(scratch.data(), row_bytes, 1);
        if (TIFFWriteScanline(tif, scratch.data(), static_cast<uint32_t>(y), 0) < 0) {
            ok = false;
        }
    }
    if (ok) { ok = TIFFWriteDirectory(tif) != 0; }
    TIFFClose(tif);

    if (ok) {
        mem.offset = 0;
        ok = g4_strip_payload(mem, out, out_len);
    }
    std::free(mem.buffer);
    if (!ok) {
        if (*out) { std::free(*out); *out = nullptr; *out_len = 0; }
        return PDFCORE_ERR_INTERNAL;
    }
    return PDFCORE_OK;
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

/* Synthetischer TIFF-Wrapper um einen nackten T6-Strom: libtiff liest
 * Faxdaten nur aus TIFF-Struktur heraus. Layout: 8-Byte-Header (II, IFD
 * bei 8), IFD mit neun Tags, Nutzdaten als einziger Strip ab Offset 122. */
bool g4_wrap_for_decode(const unsigned char *g4, size_t g4_len,
                        int width, int height, tiff_memfile *mem)
{
    const size_t payload_offset = 122;
    if (payload_offset + g4_len < payload_offset) { return false; }
    mem->cap = payload_offset + g4_len;
    mem->buffer = static_cast<unsigned char *>(malloc(mem->cap));
    if (!mem->buffer) { return false; }
    mem->len = mem->cap;
    mem->offset = 0;

    unsigned char *b = mem->buffer;
    b[0] = 'I'; b[1] = 'I'; b[2] = 42; b[3] = 0;
    b[4] = 8; b[5] = 0; b[6] = 0; b[7] = 0;   /* IFD-Offset */
    auto put16 = [&](size_t at, unsigned v) {
        b[at] = v & 0xFF; b[at + 1] = (v >> 8) & 0xFF;
    };
    auto put32 = [&](size_t at, unsigned long v) {
        b[at] = v & 0xFF; b[at + 1] = (v >> 8) & 0xFF;
        b[at + 2] = (v >> 16) & 0xFF; b[at + 3] = (v >> 24) & 0xFF;
    };
    put16(8, 9);                              /* Anzahl IFD-Einträge */
    size_t at = 10;
    auto entry = [&](unsigned tag, unsigned type, unsigned long value) {
        put16(at, tag); put16(at + 2, type);
        put32(at + 4, 1);                     /* count */
        put32(at + 8, value);
        at += 12;
    };
    entry(256, 4, static_cast<unsigned long>(width));        /* ImageWidth */
    entry(257, 4, static_cast<unsigned long>(height));       /* ImageLength */
    entry(258, 3, 1);                                        /* BitsPerSample */
    entry(259, 3, 4);                                        /* CCITTFax4 */
    entry(262, 3, 0);                                        /* MINISWHITE */
    entry(273, 4, payload_offset);                           /* StripOffsets */
    entry(278, 4, static_cast<unsigned long>(height));       /* RowsPerStrip */
    entry(279, 4, static_cast<unsigned long>(g4_len));       /* StripByteCounts */
    entry(284, 3, 1);                                        /* PlanarConfig */
    put32(at, 0);                             /* keine weitere IFD */
    std::memcpy(mem->buffer + payload_offset, g4, g4_len);
    return true;
}

int pdfcore_g4_decode(const unsigned char *g4, size_t g4_len,
                      int width, int height,
                      unsigned char **out, size_t *out_len)
{
    PDFCORE_GUARD_BEGIN
    if (!g4 || g4_len == 0 || !out || !out_len) {
        return PDFCORE_ERR_INTERNAL;
    }
    *out = nullptr; *out_len = 0;
    if (width <= 0 || height <= 0) { return PDFCORE_ERR_INTERNAL; }
    const size_t row_bytes = (static_cast<size_t>(width) + 7) / 8;

    tiff_memfile mem = {};
    if (!g4_wrap_for_decode(g4, g4_len, width, height, &mem)) {
        std::free(mem.buffer);
        return PDFCORE_ERR_INTERNAL;
    }
    TIFF *tif = TIFFClientOpen("pdfcore-g4", "r",
                               reinterpret_cast<thandle_t>(&mem),
                               tiff_mem_read, tiff_mem_write, tiff_mem_seek,
                               tiff_mem_close, tiff_mem_size,
                               tiff_mem_map, tiff_mem_unmap);
    if (!tif) { std::free(mem.buffer); return PDFCORE_ERR_INTERNAL; }

    unsigned char *rows = static_cast<unsigned char *>(
        malloc(row_bytes * static_cast<size_t>(height)));
    bool ok = rows != nullptr;
    for (int y = 0; ok && y < height; ++y) {
        if (TIFFReadScanline(tif, rows + static_cast<size_t>(y) * row_bytes,
                             static_cast<uint32_t>(y), 0) < 0) {
            ok = false;
        }
    }
    TIFFClose(tif);
    std::free(mem.buffer);
    if (!ok) {
        std::free(rows);
        return PDFCORE_ERR_INTERNAL;
    }
    // Zurück zur Bilevel-Pixelfolge (1 = schwarz) – spiegelbildlich zur
    // Umkehrung beim Encode. Die Bits ÜBER der Bildbreite zieht der
    // Fax-Dekodierer nicht zuverlässig auf weiss (fillruns stoppt bei
    // `width`), deshalb werden sie anschliessend maskiert – sonst trüge
    // der Vergleichspuffer Müll im Zeilenende.
    complement_rows(rows, row_bytes, height);
    const int valid_bits = width & 7;
    if (valid_bits != 0) {
        const unsigned char pad_mask =
            static_cast<unsigned char>(0xFFu << (8 - valid_bits));
        for (int y = 0; y < height; ++y) {
            rows[static_cast<size_t>(y) * row_bytes + row_bytes - 1] &= pad_mask;
        }
    }
    *out = rows;
    *out_len = row_bytes * static_cast<size_t>(height);
    return PDFCORE_OK;
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

/* V2-3c – synthetischer TIFF-Wrapper für G3-/G4-Ströme: wie
 * g4_wrap_for_decode, aber mit wählbarer Kompression und T4Options
 * (2D-Bit für K > 0). Zehn IFD-Einträge, Nutzdaten ab Offset 134. */
bool ccitt_wrap_for_decode(const unsigned char *data, size_t data_len,
                           int width, int height,
                           unsigned short compression,
                           unsigned long t4options,
                           tiff_memfile *mem)
{
    const size_t payload_offset = 134;
    if (payload_offset + data_len < payload_offset) { return false; }
    mem->cap = payload_offset + data_len;
    mem->buffer = static_cast<unsigned char *>(malloc(mem->cap));
    if (!mem->buffer) { return false; }
    mem->len = mem->cap;
    mem->offset = 0;

    unsigned char *b = mem->buffer;
    b[0] = 'I'; b[1] = 'I'; b[2] = 42; b[3] = 0;
    b[4] = 8; b[5] = 0; b[6] = 0; b[7] = 0;   /* IFD-Offset */
    auto put16 = [&](size_t at, unsigned v) {
        b[at] = v & 0xFF; b[at + 1] = (v >> 8) & 0xFF;
    };
    auto put32 = [&](size_t at, unsigned long v) {
        b[at] = v & 0xFF; b[at + 1] = (v >> 8) & 0xFF;
        b[at + 2] = (v >> 16) & 0xFF; b[at + 3] = (v >> 24) & 0xFF;
    };
    put16(8, 10);                             /* Anzahl IFD-Einträge */
    size_t at = 10;
    auto entry = [&](unsigned tag, unsigned type, unsigned long value) {
        put16(at, tag); put16(at + 2, type);
        put32(at + 4, 1);                     /* count */
        put32(at + 8, value);
        at += 12;
    };
    entry(256, 4, static_cast<unsigned long>(width));        /* ImageWidth */
    entry(257, 4, static_cast<unsigned long>(height));       /* ImageLength */
    entry(258, 3, 1);                                        /* BitsPerSample */
    entry(259, 3, compression);                              /* G3/G4 */
    entry(262, 3, 0);                                        /* MINISWHITE */
    entry(273, 4, payload_offset);                           /* StripOffsets */
    entry(278, 4, static_cast<unsigned long>(height));       /* RowsPerStrip */
    entry(279, 4, static_cast<unsigned long>(data_len));     /* StripByteCounts */
    entry(284, 3, 1);                                        /* PlanarConfig */
    entry(292, 4, t4options);                                /* T4Options (G3) */
    put32(at, 0);                             /* keine weitere IFD */
    std::memcpy(mem->buffer + payload_offset, data, data_len);
    return true;
}

int pdfcore_ccitt_decode(const unsigned char *data, size_t data_len,
                         const pdfcore_ccitt_parms_t *parms,
                         unsigned char **out, size_t *out_len)
{
    PDFCORE_GUARD_BEGIN
    if (!data || data_len == 0 || !parms || !out || !out_len) {
        return PDFCORE_ERR_INTERNAL;
    }
    *out = nullptr; *out_len = 0;
    const int width = parms->columns;
    const int height = parms->rows;
    if (width <= 0 || height <= 0) { return PDFCORE_ERR_INTERNAL; }
    /* Defensive Verdopplung der Swift-Politik: nur G4 (K -1), G3 1D (K 0)
     * und G3 2D (K 1..64). Byte-Align und damaged rows lehnt Swift ab;
     * auch hier keine Ausnahme. */
    if (parms->k < -1 || parms->k > 64) { return PDFCORE_ERR_INTERNAL; }
    if (parms->byte_aligned != 0 || parms->damaged_rows != 0) {
        return PDFCORE_ERR_INTERNAL;
    }

    const bool g4 = parms->k < 0;
    const unsigned short compression = g4 ? COMPRESSION_CCITTFAX4
                                          : COMPRESSION_CCITTFAX3;
    const unsigned long t4options =
        (!g4 && parms->k > 0) ? GROUP3OPT_2DENCODING : 0ul;

    tiff_memfile mem = {};
    if (!ccitt_wrap_for_decode(data, data_len, width, height,
                               compression, t4options, &mem)) {
        std::free(mem.buffer);
        return PDFCORE_ERR_INTERNAL;
    }
    TIFF *tif = TIFFClientOpen("pdfcore-ccitt", "r",
                               reinterpret_cast<thandle_t>(&mem),
                               tiff_mem_read, tiff_mem_write, tiff_mem_seek,
                               tiff_mem_close, tiff_mem_size,
                               tiff_mem_map, tiff_mem_unmap);
    if (!tif) { std::free(mem.buffer); return PDFCORE_ERR_INTERNAL; }

    /* Fax-Modus nur für G3 explizit; G4 bleibt exakt auf dem Pfad von
     * pdfcore_g4_decode (kein FAXMODE – libtiff-Default). Ohne EOL-Codes
     * (PDF-Default) ohne EOL-Synchronisation dekodieren, mit EOLs im
     * T.4-Stil (EOL vor jeder Zeile) ohne RTC-Erwartung. Empirisch gegen
     * die vendored libtiff verifiziert: 2D OHNE EOLs dekodiert nicht
     * ("Uncompressed data not supported") – deshalb verlangt die Swift-
     * Politik EndOfLine für K > 0. */
    if (!g4) {
        const int faxmode = parms->end_of_line
            ? FAXMODE_NORTC
            : (FAXMODE_NOEOL | FAXMODE_NORTC);
        if (TIFFSetField(tif, TIFFTAG_FAXMODE, faxmode) == 0) {
            TIFFClose(tif);
            std::free(mem.buffer);
            return PDFCORE_ERR_INTERNAL;
        }
    }

    const size_t row_bytes = (static_cast<size_t>(width) + 7) / 8;
    unsigned char *rows = static_cast<unsigned char *>(
        malloc(row_bytes * static_cast<size_t>(height)));
    bool ok = rows != nullptr;
    for (int y = 0; ok && y < height; ++y) {
        if (TIFFReadScanline(tif, rows + static_cast<size_t>(y) * row_bytes,
                             static_cast<uint32_t>(y), 0) < 0) {
            ok = false;
        }
    }
    TIFFClose(tif);
    std::free(mem.buffer);
    if (!ok) {
        std::free(rows);
        return PDFCORE_ERR_INTERNAL;
    }
    /* Zurück zur Bilevel-Pixelfolge (1 = schwarz) – konsistent mit dem, was
     * ein Leser ANZEIGT: Der Fax-Dekodierer füllt weisse Läufe mit 0-Bits
     * und schwarze mit 1-Bits; ohne BlackIs1 ist diese Belegung bereits die
     * sichtbare Tinte. BlackIs1 true erklärt den Strom für invertiert –
     * dann kehrt die Extraktion um (genau wie der Leser). Ein zum Flag
     * passender Strom liefert so dieselbe Tinten-1-Folge. Pad-Bits werden
     * anschliessend auf weiss (0) gezogen. */
    if (parms->black_is_1) {
        complement_rows(rows, row_bytes, height);
    }
    const int valid_bits = width & 7;
    if (valid_bits != 0) {
        const unsigned char pad_mask =
            static_cast<unsigned char>(0xFFu << (8 - valid_bits));
        for (int y = 0; y < height; ++y) {
            rows[static_cast<size_t>(y) * row_bytes + row_bytes - 1] &= pad_mask;
        }
    }
    *out = rows;
    *out_len = row_bytes * static_cast<size_t>(height);
    return PDFCORE_OK;
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

/* Liest /DecodeParms eines Bild-XObjects (V2-3c). Bekannte Schlüssel
 * erhalten ihre PDF-Defaults; ein fremder Schlüssel wird als
 * known_keys_only = 0 gemeldet – die Verweigerungspolitik liegt in Swift. */
int pdfcore_get_image_ccitt_parms(pdfcore_document_t *doc,
                                  int obj_number, int generation,
                                  pdfcore_ccitt_parms_t *out)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !out) { return PDFCORE_ERR_OPEN; }
    try {
        *out = {};
        QPDFObjectHandle target = find_image_object(doc->qpdf, obj_number,
                                                    generation);
        if (target.isNull()) { return PDFCORE_ERR_CHECK_FAILED; }
        QPDFObjectHandle dict = dict_of(target);

        /* Terminale Filterkette muss CCITTFaxDecode sein (Name oder Array). */
        QPDFObjectHandle filter = dict.getKey("/Filter");
        if (filter.isName()) {
            if (filter.getName() != "/CCITTFaxDecode") {
                return PDFCORE_ERR_CHECK_FAILED;
            }
        } else if (filter.isArray() && filter.getArrayNItems() == 1) {
            QPDFObjectHandle last = filter.getArrayItem(0);
            if (!last.isName() || last.getName() != "/CCITTFaxDecode") {
                return PDFCORE_ERR_CHECK_FAILED;
            }
        } else {
            return PDFCORE_ERR_CHECK_FAILED;
        }

        QPDFObjectHandle parms = dict.getKey("/DecodeParms");
        if (parms.isArray()) {
            if (parms.getArrayNItems() != 1) { return PDFCORE_ERR_CHECK_FAILED; }
            parms = parms.getArrayItem(0);
        }
        if (parms.isNull()) {
            /* Kein /DecodeParms: /K ist Pflicht – ohne ihn nicht
             * rekonstruierbar. present = 0 signalisiert das der Politik. */
            out->present = 0;
            return PDFCORE_OK;
        }
        if (!parms.isDictionary()) { return PDFCORE_ERR_CHECK_FAILED; }
        out->present = 1;

        static const char *const known_keys[] = {
            "/K", "/Columns", "/Rows", "/BlackIs1", "/EncodedByteAlign",
            "/EndOfLine", "/EndOfBlock", "/DamagedRowsBeforeError",
        };
        out->known_keys_only = 1;
        for (auto const& key : parms.getKeys()) {
            bool known = false;
            for (char const* candidate : known_keys) {
                if (key == candidate) { known = true; break; }
            }
            if (!known) { out->known_keys_only = 0; }
        }

        QPDFObjectHandle k = parms.getKey("/K");
        if (!k.isInteger()) { return PDFCORE_ERR_CHECK_FAILED; }
        out->k = static_cast<int>(k.getIntValue());

        QPDFObjectHandle columns = parms.getKey("/Columns");
        if (!columns.isInteger()) { return PDFCORE_ERR_CHECK_FAILED; }
        out->columns = static_cast<int>(columns.getIntValue());

        /* /Rows ist optional (Vorgabe 0 = Höhe aus dem Bildwörterbuch). */
        QPDFObjectHandle rows = parms.getKey("/Rows");
        if (!rows.isNull() && !rows.isInteger()) { return PDFCORE_ERR_CHECK_FAILED; }
        out->rows = rows.isInteger() ? static_cast<int>(rows.getIntValue()) : 0;

        auto boolOrDefault = [&](char const* key) -> int {
            QPDFObjectHandle v = parms.getKey(key);
            return (v.isBool() && v.getBoolValue()) ? 1 : 0;
        };
        out->black_is_1 = boolOrDefault("/BlackIs1");
        out->end_of_line = boolOrDefault("/EndOfLine");
        out->end_of_block = boolOrDefault("/EndOfBlock");
        out->byte_aligned = boolOrDefault("/EncodedByteAlign");

        QPDFObjectHandle damaged = parms.getKey("/DamagedRowsBeforeError");
        out->damaged_rows = damaged.isInteger()
            ? static_cast<int>(damaged.getIntValue()) : 0;
        return PDFCORE_OK;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_ccitt_encode_fixture(const unsigned char *pixels, size_t pixels_len,
                                 int width, int height,
                                 int k, int end_of_line,
                                 unsigned char **out, size_t *out_len)
{
    PDFCORE_GUARD_BEGIN
    if (!pixels || !out || !out_len) { return PDFCORE_ERR_INTERNAL; }
    *out = nullptr; *out_len = 0;
    if (width <= 0 || height <= 0 || k < -1 || k > 64) {
        return PDFCORE_ERR_INTERNAL;
    }
    const size_t row_bytes = (static_cast<size_t>(width) + 7) / 8;
    if (pixels_len < row_bytes * static_cast<size_t>(height)) {
        return PDFCORE_ERR_INTERNAL;
    }

    const bool g4 = k < 0;
    tiff_memfile mem = {};
    TIFF *tif = TIFFClientOpen("pdfcore-ccitt-fixture", "w",
                               reinterpret_cast<thandle_t>(&mem),
                               tiff_mem_read, tiff_mem_write, tiff_mem_seek,
                               tiff_mem_close, tiff_mem_size,
                               tiff_mem_map, tiff_mem_unmap);
    if (!tif) { std::free(mem.buffer); return PDFCORE_ERR_INTERNAL; }

    bool ok = TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, static_cast<uint32_t>(width))
      && TIFFSetField(tif, TIFFTAG_IMAGELENGTH, static_cast<uint32_t>(height))
      && TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, 1)
      && TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, 1)
      && TIFFSetField(tif, TIFFTAG_COMPRESSION,
                      g4 ? COMPRESSION_CCITTFAX4 : COMPRESSION_CCITTFAX3)
      && TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_MINISWHITE)
      && TIFFSetField(tif, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT)
      && TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG)
      && TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, static_cast<uint32_t>(height));
    if (!g4) {
        ok = ok
          && TIFFSetField(tif, TIFFTAG_GROUP3OPTIONS,
                          k > 0 ? GROUP3OPT_2DENCODING : 0ul) != 0
          && TIFFSetField(tif, TIFFTAG_FAXMODE,
                          end_of_line ? FAXMODE_NORTC
                                      : (FAXMODE_NOEOL | FAXMODE_NORTC)) != 0;
    }
    std::vector<unsigned char> scratch(row_bytes);
    for (int y = 0; ok && y < height; ++y) {
        std::memcpy(scratch.data(),
                    pixels + static_cast<size_t>(y) * row_bytes, row_bytes);
        /* FAX-NATIV: Der Eingabepuffer trägt 1 = Tinte, der Fax-Codec
         * belegt schwarze Läufe mit 1-Bits – also OHNE Komplement schreiben
         * (anders als pdfcore_g4_encode, dessen eigener Output die
         * komplementierte Konvention mit /BlackIs1 true verwendet).
         * Die Fixture entspricht damit einem realen Standard-Stream mit
         * PDF-Default (Abtastwert 1 = schwarz). */
        if (TIFFWriteScanline(tif, scratch.data(), static_cast<uint32_t>(y), 0) < 0) {
            ok = false;
        }
    }
    if (ok) { ok = TIFFWriteDirectory(tif) != 0; }
    TIFFClose(tif);

    if (ok) {
        mem.offset = 0;
        ok = g4_strip_payload(mem, out, out_len);
    }
    std::free(mem.buffer);
    if (!ok) {
        if (*out) { std::free(*out); *out = nullptr; *out_len = 0; }
        return PDFCORE_ERR_INTERNAL;
    }
    return PDFCORE_OK;
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_jbig2_encode(const unsigned char *pixels, size_t pixels_len,
                         int width, int height,
                         unsigned char **page_out, size_t *page_len,
                         unsigned char **globals_out, size_t *globals_len)
{
    PDFCORE_GUARD_BEGIN
    if (!pixels || !page_out || !page_len) { return PDFCORE_ERR_INTERNAL; }
    *page_out = nullptr; *page_len = 0;
    if (globals_out) { *globals_out = nullptr; *globals_len = 0; }
    if (width <= 0 || height <= 0) { return PDFCORE_ERR_INTERNAL; }
    const size_t row_bytes = (static_cast<size_t>(width) + 7) / 8;
    if (pixels_len < row_bytes * static_cast<size_t>(height)) { return PDFCORE_ERR_INTERNAL; }

    Pix *pix = pixCreate(width, height, 1);
    if (!pix) { return PDFCORE_ERR_INTERNAL; }
    fill_lept_pix(pix, pixels, width, height);

    // refine_level = -1 ist HART: Refinement-Coding ist der bekannte
    // Acrobat-Crasher und wird in keinem Pfad dieser Bridge aktiviert.
    struct jbig2ctx *ctx = jbig2_init(0.92f, 0.5f, 72, 72, false, -1);
    if (!ctx) { pixDestroy(&pix); return PDFCORE_ERR_INTERNAL; }
    jbig2_add_page(ctx, pix);
    pixDestroy(&pix);

    int sym_len = 0;
    int raw_page_len = 0;
    uint8_t *globals = jbig2_pages_complete(ctx, &sym_len);
    uint8_t *page = jbig2_produce_page(ctx, 0, -1, -1, &raw_page_len);
    jbig2_destroy(ctx);

    bool ok = page != nullptr && raw_page_len > 0;
    if (ok) {
        char *page_copy = malloc_copy(page, static_cast<size_t>(raw_page_len));
        if (page_copy) {
            *page_out = reinterpret_cast<unsigned char *>(page_copy);
            *page_len = static_cast<size_t>(raw_page_len);
        } else {
            ok = false;
        }
    }
    if (ok && globals_out && globals != nullptr && sym_len > 0) {
        char *globals_copy = malloc_copy(globals, static_cast<size_t>(sym_len));
        if (globals_copy) {
            *globals_out = reinterpret_cast<unsigned char *>(globals_copy);
            *globals_len = static_cast<size_t>(sym_len);
        } else {
            ok = false;
            std::free(*page_out); *page_out = nullptr; *page_len = 0;
        }
    }
    std::free(page);
    std::free(globals);
    if (!ok) {
        if (*page_out) { std::free(*page_out); *page_out = nullptr; *page_len = 0; }
        if (globals_out) { std::free(*globals_out); *globals_out = nullptr; *globals_len = 0; }
        return PDFCORE_ERR_INTERNAL;
    }
    return PDFCORE_OK;
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_jbig2_encode_generic(const unsigned char *pixels, size_t pixels_len,
                                 int width, int height,
                                 unsigned char **out, size_t *out_len)
{
    PDFCORE_GUARD_BEGIN
    if (!pixels || !out || !out_len) { return PDFCORE_ERR_INTERNAL; }
    *out = nullptr; *out_len = 0;
    if (width <= 0 || height <= 0) { return PDFCORE_ERR_INTERNAL; }
    const size_t row_bytes = (static_cast<size_t>(width) + 7) / 8;
    if (pixels_len < row_bytes * static_cast<size_t>(height)) { return PDFCORE_ERR_INTERNAL; }

    Pix *pix = pixCreate(width, height, 1);
    if (!pix) { return PDFCORE_ERR_INTERNAL; }
    fill_lept_pix(pix, pixels, width, height);

    int raw_len = 0;
    uint8_t *raw = jbig2_encode_generic(pix, false, 72, 72, false, &raw_len);
    pixDestroy(&pix);
    if (!raw || raw_len <= 0) {
        std::free(raw);
        return PDFCORE_ERR_INTERNAL;
    }
    char *copy = malloc_copy(raw, static_cast<size_t>(raw_len));
    std::free(raw);
    if (!copy) { return PDFCORE_ERR_INTERNAL; }
    *out = reinterpret_cast<unsigned char *>(copy);
    *out_len = static_cast<size_t>(raw_len);
    return PDFCORE_OK;
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_replace_image_object_ccitt(pdfcore_document_t *doc,
                                       int obj_number, int generation,
                                       const unsigned char *g4, size_t g4_len,
                                       int width, int height)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !g4 || g4_len == 0 || width <= 0 || height <= 0) {
        return PDFCORE_ERR_OPEN;
    }
    try {
        QPDFObjectHandle parms = QPDFObjectHandle::newDictionary();
        parms.replaceKey("/K", QPDFObjectHandle::newInteger(-1));
        parms.replaceKey("/Columns", QPDFObjectHandle::newInteger(width));
        parms.replaceKey("/Rows", QPDFObjectHandle::newInteger(height));
        parms.replaceKey("/BlackIs1", QPDFObjectHandle::newBool(true));
        return replace_image_bilevel(doc, obj_number, generation,
                                     g4, g4_len, width, height,
                                     "/CCITTFaxDecode", parms);
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_replace_image_object_jbig2(pdfcore_document_t *doc,
                                       int obj_number, int generation,
                                       const unsigned char *page_data, size_t page_len,
                                       const unsigned char *globals, size_t globals_len,
                                       int width, int height)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !page_data || page_len == 0 || width <= 0 || height <= 0) {
        return PDFCORE_ERR_OPEN;
    }
    try {
        QPDFObjectHandle parms = QPDFObjectHandle::newNull();
        if (globals && globals_len > 0) {
            // Globals als EIGENES indirektes Stream-Objekt – unkomprimiert,
            // genau wie jbig2topdf.py sie referenziert.
            QPDFObjectHandle globalsStream = doc->qpdf.newStream(
                std::string(reinterpret_cast<const char *>(globals), globals_len));
            parms = QPDFObjectHandle::newDictionary();
            parms.replaceKey("/JBIG2Globals", doc->qpdf.makeIndirectObject(globalsStream));
        }
        return replace_image_bilevel(doc, obj_number, generation,
                                     page_data, page_len, width, height,
                                     "/JBIG2Decode", parms);
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

// ============================================================================
// Phase 3b (Roadmap) – Content-Hash-Dedup über alle indirekten Objekte.
//
// Merge-Dokumente tragen dasselbe Bild, denselben Content-Stream, dasselbe
// Font-Dict oft mehrfach als getrennte Objekte. Dieser Pass hashet jeden
// Stream (dekomprimiert), vergleicht die Wörterbücher nach Whitelist und
// hängt Referenzen auf das kanonische Objekt (niedrigste Objektnummer) um.
// Verlustfrei: kein Byte wird neu kodiert; verwaiste Objekte verwirft der
// Writer. Die Regeln sind bewusst konservativ (Whitelist-Ansatz) – was nicht
// sicher vergleichbar ist, bleibt getrennt.
// ============================================================================

namespace {

/// SHA-256 als Hexstring (CommonCrypto aus libSystem).
std::string dedup_sha256(unsigned char const* data, size_t len)
{
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    static unsigned char const empty[1] = { 0 };
    CC_SHA256(data ? data : empty, static_cast<CC_LONG>(len), digest);
    static char const* digits = "0123456789abcdef";
    std::string hex;
    hex.reserve(CC_SHA256_DIGEST_LENGTH * 2);
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; ++i) {
        hex.push_back(digits[digest[i] >> 4]);
        hex.push_back(digits[digest[i] & 15]);
    }
    return hex;
}

/// Schlüssel, deren Werte beim Stream-Vergleich übereinstimmen müssen.
/// V2-8 (§14.5) – ICC-Dedup: /N (Komponentenzahl), /Range (Ausgabeklemmung)
/// und /Alternate (Fallback-Farbraum nicht-ICC-fähiger Leser) sind der
/// SEMANTISCHE Vertrag eines /ICCBased-Farbraumstroms. Zwei Profile sind nur
/// dann austauschbar, wenn die Programmbytes UND dieser Vertrag gleich sind.
/// Die drei Schlüssel kommen in Stream-Dicts praktisch nur bei ICCBased vor;
/// Funktionsströme (Typ 0/2/3/4) tragen zwar teils /Range, scheitern aber an
/// ihren übrigen nicht whitelisted Schlüsseln (/Domain, /C0 …) und bleiben
/// damit weiterhin konservativ getrennt.
///
/// L2: Zusätzlich whitelisted werden /FormType, /Matrix, /Group (Form-/AP-
/// XObjects wie Kontrollkästchen-Appearances), /Length1..3 (Font-Ströme),
/// /ImageMask, /SMaskInData, /Metadata, /OC (Bilder/Metadaten).
/// /StructParent und /StructParents bleiben bewusst AUSGESCHLOSSEN (Tag-Index).
static char const* const kDedupCompareKeysBase[] = {
    "/Type", "/Subtype", "/Width", "/Height", "/BitsPerComponent",
    "/ColorSpace", "/SMask", "/Mask", "/Decode", "/Intent",
    "/Interpolate", "/Name", "/BBox", "/Resources",
    "/N", "/Range", "/Alternate"
};

static char const* const kDedupCompareKeysL2[] = {
    "/Type", "/Subtype", "/Width", "/Height", "/BitsPerComponent",
    "/ColorSpace", "/SMask", "/Mask", "/ImageMask", "/SMaskInData",
    "/Decode", "/Intent", "/Interpolate",
    "/Name", "/BBox", "/Matrix", "/FormType", "/Resources", "/Group",
    "/N", "/Range", "/Alternate",
    "/Length1", "/Length2", "/Length3",
    "/Metadata", "/OC"
};

bool dedup_is_compare_key(std::string const& key, bool l2Enabled = true)
{
    if (l2Enabled) {
        static std::set<std::string> const keys(
            std::begin(kDedupCompareKeysL2), std::end(kDedupCompareKeysL2));
        return keys.count(key) != 0;
    }
    static std::set<std::string> const baseKeys(
        std::begin(kDedupCompareKeysBase), std::end(kDedupCompareKeysBase));
    return baseKeys.count(key) != 0;
}

/// Vom Vergleich ausgenommene Schlüssel: /Length führt der Writer neu,
/// /Filter und /DecodeParms (/DP als Kurzform) dürfen abweichen, wenn die
/// DEKODIERTEN Bytes identisch sind.
bool dedup_is_ignored_key(std::string const& key)
{
    return key == "/Length" || key == "/Filter"
        || key == "/DecodeParms" || key == "/DP";
}

/// Kanonische Serialisierung für Objektvergleiche.
///
/// Bewusst eigene Umsetzung statt unparse(): Indirekte Container/Stream-
/// Referenzen werden bei ihrer Objektnummer belassen – zwei Werte, die auf
/// verschiedene (noch nicht zusammengeführte) Container zeigen, gelten im
/// aktuellen Durchlauf als verschieden (der Fixpunkt-Lauf führt erst Kinder,
/// dann Eltern zusammen). Indirekte Skalare (Integer, Real, Bool, Name wie
/// /Length1 1301 0 R) tragen in PDF reine Wertsemantik und werden unter L2
/// direkt aufgelöst.
///
/// `topLevel` markiert das zu vergleichende Objekt selbst: Objekte aus
/// getAllObjects() sind stets indirekt, dürfen aber inhaltlich zerlegt
/// werden – nur NESTED Referenzen bleiben bei ihrer Nummer.
bool dedup_canonical(QPDFObjectHandle const& value, int depth, std::string& out,
                     bool topLevel = false, bool l2Enabled = true)
{
    if (depth > 32) { return false; }
    if (value.isNull()) { out += "N"; return true; }
    if (!topLevel && value.isIndirect()) {
        if (!l2Enabled || (!value.isInteger() && !value.isReal()
                           && !value.isBool() && !value.isName())) {
            out += "R" + std::to_string(value.getObjectID())
                 + ":" + std::to_string(value.getGeneration()) + ";";
            return true;
        }
    }
    if (value.isBool()) { out += value.getBoolValue() ? "B1;" : "B0;"; return true; }
    if (value.isInteger()) {
        out += "I" + std::to_string(value.getIntValue()) + ";";
        return true;
    }
    if (value.isReal()) { out += "F" + value.getRealValue() + ";"; return true; }
    if (value.isName()) {
        std::string const& name = value.getName();
        out += "n" + std::to_string(name.size()) + ":" + name + ";";
        return true;
    }
    if (value.isString()) {
        std::string const& s = value.getStringValue();
        out += "s" + std::to_string(s.size()) + ":" + s + ";";
        return true;
    }
    if (value.isDictionary()) {
        // getKeys() liefert ein sortiertes set – die Reihenfolge ist damit
        // für gleiche Dicts gleich. Benannte Kopie: Iteration über das
        // Temporary selbst ist hier nicht haltbar (siehe dedup_redirect).
        std::set<std::string> const keys = value.getKeys();
        out += "D{";
        for (auto const& key : keys) {
            out += key;
            if (!dedup_canonical(value.getKey(key), depth + 1, out, false, l2Enabled)) {
                return false;
            }
        }
        out += "}";
        return true;
    }
    if (value.isArray()) {
        std::vector<QPDFObjectHandle> const items = value.getArrayAsVector();
        out += "A[";
        for (auto const& item : items) {
            if (!dedup_canonical(item, depth + 1, out, false, l2Enabled)) { return false; }
        }
        out += "]";
        return true;
    }
    // Unbekannter Typ – nicht sicher vergleichbar.
    return false;
}

/// Numerische Normalisierung für /BBox und /Matrix: [0 0 8 8] und
/// [0.0 0.0 8.0 8.0] liefern denselben kanonischen Schlüssel.
bool dedup_canonical_num_array(QPDFObjectHandle const& value, std::string& out)
{
    if (!value.isArray()) { return false; }
    std::vector<QPDFObjectHandle> const items = value.getArrayAsVector();
    out += "NA[";
    char buf[64];
    for (auto const& item : items) {
        if (!item.isNumber()) { return false; }
        double d = item.getNumericValue();
        if (d == 0.0) { d = 0.0; }   // -0.0 == +0.0
        std::snprintf(buf, sizeof(buf), "%.17g;", d);
        out += buf;
    }
    out += "]";
    return true;
}

/// Enthält /DecodeParms (oder /DP) eine /JBIG2Globals-Referenz? Globals
/// sind kontextabhängig: Gleiche Seitenströme mit fremdem Symbolwörterbuch
/// rendern verschieden – solche Streams werden nie zusammengeführt.
bool dedup_has_jbig2_globals(QPDFObjectHandle const& dict)
{
    for (char const* key : { "/DecodeParms", "/DP" }) {
        QPDFObjectHandle parms = dict.getKey(key);
        if (parms.isDictionary() && parms.hasKey("/JBIG2Globals")) { return true; }
        if (parms.isArray()) {
            std::vector<QPDFObjectHandle> const entries =
                parms.getArrayAsVector();
            for (auto const& p : entries) {
                if (p.isDictionary() && p.hasKey("/JBIG2Globals")) { return true; }
            }
        }
    }
    return false;
}

/// Whitelist-Serial des Stream-Dicts: nur die Vergleichsschlüssel, in
/// fester Reihenfolge. Liefert false, wenn ein Schlüssel außerhalb von
/// Whitelist und den ausgenommenen Einträgen vorkommt – dann ist das Dict
/// nicht sicher vergleichbar.
bool dedup_stream_dict_part(QPDFObjectHandle const& dict, std::string& out,
                            bool l2Enabled = true)
{
    std::set<std::string> const presentKeys = dict.getKeys();
    for (auto const& key : presentKeys) {
        if (!dedup_is_compare_key(key, l2Enabled) && !dedup_is_ignored_key(key)) {
            return false;
        }
    }
    auto emitKeys = [&](char const* const* list, size_t count) -> bool {
        for (size_t i = 0; i < count; ++i) {
            char const* key = list[i];
            if (!dict.hasKey(key)) { continue; }
            out += key;
            QPDFObjectHandle val = dict.getKey(key);
            if (l2Enabled && (std::strcmp(key, "/BBox") == 0
                              || std::strcmp(key, "/Matrix") == 0)
                && val.isArray()) {
                if (!dedup_canonical_num_array(val, out)) { return false; }
            } else {
                if (!dedup_canonical(val, 0, out, false, l2Enabled)) { return false; }
            }
        }
        return true;
    };
    if (l2Enabled) {
        return emitKeys(kDedupCompareKeysL2,
                        sizeof(kDedupCompareKeysL2) / sizeof(kDedupCompareKeysL2[0]));
    }
    return emitKeys(kDedupCompareKeysBase,
                    sizeof(kDedupCompareKeysBase) / sizeof(kDedupCompareKeysBase[0]));
}

/// Kanonische Form von /Filter und /DecodeParms – gehört nur dann in den
/// Schlüssel, wenn rohe (nicht dekodierte) Bytes verglichen werden.
bool dedup_filter_part(QPDFObjectHandle const& dict, std::string& out,
                       bool l2Enabled = true)
{
    if (!dedup_canonical(dict.getKey("/Filter"), 0, out, false, l2Enabled)) { return false; }
    if (!dedup_canonical(dict.getKey("/DecodeParms"), 0, out, false, l2Enabled)) { return false; }
    if (!dedup_canonical(dict.getKey("/DP"), 0, out, false, l2Enabled)) { return false; }
    return true;
}

struct dedup_stream_fingerprint {
    bool valid = false;
    bool decoded = false;      // true: dekodierte Bytes gehasht
    std::string hash;
    std::string filterPart;    // nur bei rohen Bytes gefüllt
    long long rawSize = 0;     // gespeicherte Bytes – Basis der Schätzung
};

/// Fingerabdruck eines Streams: möglichst dekomprimiert hashen, sonst auf
/// rohe Bytes inklusive Filter-Form ausweichen. pipeStreamData meldet über
/// den Rückgabewert, ob ALLE Filter aufgelöst wurden (Muster wie oben).
dedup_stream_fingerprint dedup_fingerprint_stream(QPDFObjectHandle stream,
                                                  bool l2Enabled = true)
{
    dedup_stream_fingerprint fp;
    try {
        // Die gespeicherten (rohen) Bytes sind die Basis der Größenschätzung,
        // unabhängig davon, worüber gehasht wird.
        std::shared_ptr<Buffer> raw = stream.getRawStreamData();
        if (raw) {
            fp.rawSize = static_cast<long long>(raw->getSize());
        }
        Pl_Buffer collector("dedup");
        Pl_Limit collector_limit("decode-limit", &collector, pdfcore_decode_limit(stream));
        bool decoded = false;
        if (stream.pipeStreamData(&collector_limit, &decoded, 0,
                                  l2Enabled ? qpdf_dl_generalized : qpdf_dl_all,
                                  /*suppress_warnings=*/true, false)
            && (decoded || stream.getDict().getKey("/Filter").isNull())) {
            std::shared_ptr<Buffer> b(collector.getBuffer());
            if (b) {
                fp.decoded = true;
                fp.hash = dedup_sha256(b->getBuffer(), b->getSize());
                fp.valid = true;
                return fp;
            }
        }
        if (!raw || !fp.rawSize) { return fp; }
        QPDFObjectHandle dict = stream.getDict();
        if (!dedup_filter_part(dict, fp.filterPart, l2Enabled)) { return fp; }
        fp.hash = dedup_sha256(raw->getBuffer(), raw->getSize());
        fp.valid = true;
        return fp;
    } catch (...) {
        fp.valid = false;
        return fp;
    }
}

/// Lossless sample key: only qpdf's generalized filters, never DCT/JPX.
/// Packed-row padding may differ without changing any sample. Image codecs
/// remain raw-byte comparisons (including all DecodeParms).
bool dedup_image_pixel_key(pdfcore_document_t *, QPDFObjectHandle stream,
                           dedup_stream_fingerprint const& fp,
                           std::string& outKey)
{
    outKey.clear();
    if (!fp.decoded || !stream.isStream()) { return false; }
    auto d = stream.getDict();
    auto width = d.getKey("/Width"), height = d.getKey("/Height");
    if (!width.isInteger() || !height.isInteger()) { return false; }
    auto w = width.getIntValue(), h = height.getIntValue();
    if (w <= 0 || h <= 0 || w > 65536 || h > 65536) { return false; }
    auto mask = d.getKey("/ImageMask");
    bool isMask = mask.isBool() && mask.getBoolValue();
    auto bits = d.getKey("/BitsPerComponent");
    if (!isMask && !bits.isInteger()) { return false; }
    auto bpc = isMask ? 1 : bits.getIntValue();
    if (bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8 && bpc != 16) { return false; }
    int comps = isMask ? 1 : color_space_components(d.getKey("/ColorSpace"));
    if (comps <= 0 || comps > 4) { return false; }
    size_t rowBits = static_cast<size_t>(w) * comps * bpc;
    size_t rowBytes = (rowBits + 7) / 8;
    size_t expected = rowBytes * static_cast<size_t>(h);
    if (expected > (64u << 20)) { return false; }
    try {
        Pl_Buffer collector("dedup-samples");
        Pl_Limit limit("decode-limit", &collector, pdfcore_decode_limit(stream));
        bool decoded = false;
        if (!stream.pipeStreamData(&limit, &decoded, 0, qpdf_dl_generalized, true, false)
            || !decoded) { return false; }
        std::unique_ptr<Buffer> bytes(collector.getBuffer());
        if (!bytes || bytes->getSize() != expected) { return false; }
        unsigned remainder = rowBits % 8;
        if (remainder) {
            unsigned char keep = static_cast<unsigned char>(0xffu << (8 - remainder));
            for (size_t y = 0; y < static_cast<size_t>(h); ++y) {
                bytes->getBuffer()[y * rowBytes + rowBytes - 1] &= keep;
            }
        }
        outKey = "samples|" + dedup_sha256(bytes->getBuffer(), expected);
        return true;
    } catch (...) { return false; }
}

/// Ersetzt in direkt besessenen Containern Referenzen auf Duplikate durch
/// das kanonische Objekt. Rekursion nur über direkte Container – indirekte
/// Objekte werden separat besucht; die Tiefe ist gekappt.
void dedup_redirect(QPDFObjectHandle container,
                    std::map<QPDFObjGen, QPDFObjectHandle> const& canonical,
                    int depth, bool handleStreams = true)
{
    if (depth > 64) { return; }
    if (handleStreams && container.isStream()) {
        // L2-Fix: Stream-Dicts (/SMask, /ColorSpace, /Metadata, direkte
        // /Resources in Form-XObjects) MÜSSEN mit umgebogen werden – in qpdf
        // liefert stream.isDictionary() false!
        container = container.getDict();
    }
    if (container.isDictionary()) {
        // Benannte Kopie der Schlüssel: (a) überlebt replaceKey während des
        // Laufs, (b) Iteration über das getKeys()-Temporary selbst ist auf
        // dieser Toolchain nicht haltbar (Baum-Zugriff auf toten Speicher).
        std::set<std::string> const keys = container.getKeys();
        for (auto const& key : keys) {
            QPDFObjectHandle value = container.getKey(key);
            if (value.isNull()) { continue; }
            if (value.isIndirect()) {
                auto it = canonical.find(value.getObjGen());
                if (it != canonical.end()) { container.replaceKey(key, it->second); }
                continue;
            }
            if (value.isDictionary() || value.isArray()) {
                dedup_redirect(value, canonical, depth + 1, handleStreams);
            }
        }
    } else if (container.isArray()) {
        int n = container.getArrayNItems();
        for (int i = 0; i < n; ++i) {
            QPDFObjectHandle value = container.getArrayItem(i);
            if (value.isNull()) { continue; }
            if (value.isIndirect()) {
                auto it = canonical.find(value.getObjGen());
                if (it != canonical.end()) { container.setArrayItem(i, it->second); }
                continue;
            }
            if (value.isDictionary() || value.isArray()) {
                dedup_redirect(value, canonical, depth + 1, handleStreams);
            }
        }
    }
}

/// Objekte des Seitenbaums sammeln – sie werden nie zusammengeführt. Zwei
/// identische Page-Dicts gehören zu VERSCHIEDENEN Seiten; ein Merge würde
/// Seiten unterschlagen. Der Walk läuft über /Kids und deckt damit auch
/// Knoten ohne gültiges /Type ab.
/// Masterplan D3: Objekte ohne eigene Identität – zwei inhaltsgleiche
/// Exemplare sind austauschbar. Alles mit Identität (/OCG, /OCMD, /Annot,
/// /StructElem, /Action, /Page, Formularfelder, Baumknoten …) bleibt einzeln.
bool dedup_is_value_object(QPDFObjectHandle const& obj, bool l2Enabled = true)
{
    if (obj.isArray()) {
        // Farbräume: [/ICCBased …], [/Indexed …], [/Separation …] usw.
        if (obj.getArrayNItems() == 0) { return false; }
        QPDFObjectHandle family = obj.getArrayItem(0);
        if (!family.isName()) { return false; }
        static std::set<std::string> const colourSpaces = {
            "/ICCBased", "/Indexed", "/Separation", "/DeviceN", "/CalRGB",
            "/CalGray", "/Lab", "/Pattern"};
        return colourSpaces.count(family.getName()) != 0;
    }
    if (!obj.isDictionary()) { return false; }
    QPDFObjectHandle type = obj.getKey("/Type");
    if (type.isName()) {
        std::string const tn = type.getName();
        if (l2Enabled && tn == "/Group") {
            QPDFObjectHandle s = obj.getKey("/S");
            return s.isName() && s.getName() == "/Transparency";
        }
        static std::set<std::string> const valueTypes = {
            "/ExtGState", "/FontDescriptor", "/Encoding", "/Font", "/Pattern",
            "/Mask", "/Halftone"};
        return valueTypes.count(tn) != 0;
    }
    // Ohne /Type: Wert, solange nichts auf Identität hinweist. /Subtype
    // (Annotationen), /S (Aktionen, Strukturelemente), /P und /Parent
    // (Rückverweise), /T, /Names, /Limits, /Kids (Felder und Bäume).
    static char const* const identityKeys[] = {
        "/Subtype", "/S", "/P", "/Parent", "/T", "/Names", "/Limits", "/Kids",
        "/OCGs", "/Name"};
    for (auto const* key : identityKeys) {
        if (obj.hasKey(key)) { return false; }
    }
    return true;
}

/// Masterplan D1: Arbeitsliste statt Rekursion; ein Knoten wird höchstens
/// einmal betreten (ein /Kids-Zyklus lief vorher endlos).
void dedup_protect_page_tree(QPDFObjectHandle const& root,
                             std::set<QPDFObjGen>& out)
{
    std::vector<QPDFObjectHandle> work{root};
    while (!work.empty()) {
        QPDFObjectHandle node = work.back();
        work.pop_back();
        if (node.isNull() || !node.isDictionary()) { continue; }
        if (node.isIndirect() && !out.insert(node.getObjGen()).second) { continue; }
        QPDFObjectHandle kids = node.getKey("/Kids");
        if (kids.isArray()) {
            for (auto const& kid : kids.getArrayAsVector()) { work.push_back(kid); }
        }
    }
}

} // namespace

static int deduplicate_document_impl(pdfcore_document_t *doc,
                                     pdfcore_dedup_stats_t *stats, bool preserveFonts)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return PDFCORE_ERR_OPEN; }
    if (stats) {
        stats->merged_streams = 0;
        stats->merged_objects = 0;
        stats->estimated_bytes_saved = 0;
    }
    try {
        // Fallback: verschlüsselte Dokumente bleiben unangetastet.
        if (doc->qpdf.getTrailer().hasKey("/Encrypt")) { return PDFCORE_OK; }

        bool const l2Enabled = !lever_disabled("PDFTOOLS_DISABLE_L2");

        // Alle indirekten Objekte aufsteigend – die erste Begegnung eines
        // Schlüssels ist das kanonische Objekt (niedrigste Objektnummer).
        std::vector<QPDFObjectHandle> objects = doc->qpdf.getAllObjects();
        std::sort(objects.begin(), objects.end(),
                  [](QPDFObjectHandle const& a, QPDFObjectHandle const& b) {
                      QPDFObjGen ga = a.getObjGen();
                      QPDFObjGen gb = b.getObjGen();
                      if (ga.getObj() != gb.getObj()) {
                          return ga.getObj() < gb.getObj();
                      }
                      return ga.getGen() < gb.getGen();
                  });

        QPDFObjectHandle root = doc->qpdf.getRoot();
        std::set<QPDFObjGen> protectedObjects;
        if (root.isIndirect()) { protectedObjects.insert(root.getObjGen()); }
        dedup_protect_page_tree(root.getKey("/Pages"), protectedObjects);

        if (preserveFonts) {
            // FontPolicy.off also protects fonts from the general fixed-point
            // deduper. Preserve all descendants (program, CMap, descriptor,
            // Type3 CharProcs/resources), while unrelated images still dedup.
            std::set<QPDFObjGen> visited;
            std::function<void(QPDFObjectHandle, int)> protect =
                [&](QPDFObjectHandle value, int depth) {
                    if (depth > 64 || value.isNull()) { return; }
                    if (value.isIndirect()) {
                        if (!visited.insert(value.getObjGen()).second) { return; }
                        protectedObjects.insert(value.getObjGen());
                    }
                    if (value.isStream()) { value = value.getDict(); }
                    if (value.isDictionary()) {
                        for (auto const& key : value.getKeys()) {
                            protect(value.getKey(key), depth + 1);
                        }
                    } else if (value.isArray()) {
                        for (auto const& item : value.getArrayAsVector()) {
                            protect(item, depth + 1);
                        }
                    }
                };
            for (auto const& object : objects) {
                if (!object.isDictionary()) { continue; }
                auto type = object.getKey("/Type");
                if (type.isName() && (type.getName() == "/Font"
                    || type.getName() == "/FontDescriptor")) {
                    protect(object, 0);
                }
            }
        }

        int mergedStreams = 0;
        int mergedObjects = 0;
        long long savedBytes = 0;

        if (!l2Enabled) {
            std::map<std::string, QPDFObjectHandle> canonicalByKey;
            std::map<QPDFObjGen, QPDFObjectHandle> canonicalByObjGen;
            for (auto const& obj : objects) {
                QPDFObjGen og = obj.getObjGen();
                if (protectedObjects.count(og)) { continue; }
                if (!obj.isStream()) {
                    if (!obj.isDictionary() && !obj.isArray()) { continue; }
                    if (protectedObjects.count(og)) { continue; }
                    if (!dedup_is_value_object(obj, false)) { continue; }
                    std::string serial;
                    if (!dedup_canonical(obj, 0, serial, true, false)) { continue; }
                    auto it = canonicalByKey.find(serial);
                    if (it == canonicalByKey.end()) {
                        canonicalByKey.emplace(serial, obj);
                        continue;
                    }
                    canonicalByObjGen[og] = it->second;
                    ++mergedObjects;
                    savedBytes += static_cast<long long>(serial.size());
                    continue;
                }
                QPDFObjectHandle dict = obj.getDict();
                QPDFObjectHandle type = dict.getKey("/Type");
                std::string t = type.isName() ? type.getName() : std::string();
                if (t == "/ObjStm" || t == "/XRef") { continue; }
                if (dedup_has_jbig2_globals(dict)) { continue; }
                dedup_stream_fingerprint fp = dedup_fingerprint_stream(obj, false);
                std::string dictPart;
                if (!fp.valid || !dedup_stream_dict_part(dict, dictPart, false)) { continue; }
                std::string key = fp.decoded
                    ? "D|" + fp.hash + "|" + dictPart
                    : "R|" + fp.filterPart + "|" + fp.hash + "|" + dictPart;
                auto it = canonicalByKey.find(key);
                if (it == canonicalByKey.end()) {
                    canonicalByKey.emplace(key, obj);
                    continue;
                }
                canonicalByObjGen[og] = it->second;
                ++mergedStreams;
                savedBytes += fp.rawSize;
            }
            if (!canonicalByObjGen.empty()) {
                for (auto const& obj : objects) {
                    dedup_redirect(obj, canonicalByObjGen, 0, false);
                }
                dedup_redirect(doc->qpdf.getTrailer(), canonicalByObjGen, 0, false);
            }
        } else {
            // L2: Fixpunkt-Dedup (Kinder → Eltern, max. 8 Durchläufe).
            // Stream-Fingerprints werden einmalig gecacht; nur die Dict-Teile
            // ändern sich durch Redirects. Bei Duplikaten gewinnt das kleinste
            // rawSize (Tie-Break: niedrigste Objektnummer).
            std::map<QPDFObjGen, dedup_stream_fingerprint> fpCache;
            std::map<QPDFObjGen, std::string> pixelKeyCache;
            std::set<QPDFObjGen> superseded;

            // Vorauswahl potenzieller Dedup-Kandidaten (filtert z. B. 950k
            // StructElems einmalig im ersten Durchlauf aus).
            std::vector<QPDFObjectHandle> candidates;
            candidates.reserve(objects.size());
            for (auto const& obj : objects) {
                QPDFObjGen og = obj.getObjGen();
                if (protectedObjects.count(og)) { continue; }
                if (obj.isStream()) {
                    QPDFObjectHandle dict = obj.getDict();
                    QPDFObjectHandle type = dict.getKey("/Type");
                    std::string t = type.isName() ? type.getName() : std::string();
                    if (t == "/ObjStm" || t == "/XRef") { continue; }
                    if (dedup_has_jbig2_globals(dict)) { continue; }
                    candidates.push_back(obj);
                } else if ((obj.isDictionary() || obj.isArray())
                           && !protectedObjects.count(og)
                           && dedup_is_value_object(obj, true)) {
                    candidates.push_back(obj);
                }
            }

            int const maxPasses = 8;
            for (int pass = 0; pass < maxPasses; ++pass) {
                struct StreamEntry {
                    QPDFObjectHandle obj;
                    long long rawSize;
                    std::string dictPart;
                    dedup_stream_fingerprint fp;
                };
                std::map<std::string, std::vector<QPDFObjectHandle>> valueGroups;
                std::map<std::string, std::vector<StreamEntry>> streamGroups;
                std::map<std::string, std::vector<StreamEntry>> imageByDictPart;

                for (auto const& obj : candidates) {
                    QPDFObjGen og = obj.getObjGen();
                if (protectedObjects.count(og)) { continue; }
                    if (superseded.count(og)) { continue; }

                    if (!obj.isStream()) {
                        std::string serial;
                        if (!dedup_canonical(obj, 0, serial, true, true)) { continue; }
                        valueGroups[serial].push_back(obj);
                        continue;
                    }

                    QPDFObjectHandle dict = obj.getDict();
                    std::string dictPart;
                    if (!dedup_stream_dict_part(dict, dictPart, true)) { continue; }

                    auto fit = fpCache.find(og);
                    if (fit == fpCache.end()) {
                        fit = fpCache.emplace(og, dedup_fingerprint_stream(obj, true)).first;
                    }
                    dedup_stream_fingerprint const& fp = fit->second;
                    if (!fp.valid) { continue; }

                    std::string key = fp.decoded
                        ? "D|" + fp.hash + "|" + dictPart
                        : "R|" + fp.filterPart + "|" + fp.hash + "|" + dictPart;
                    StreamEntry se{obj, fp.rawSize, dictPart, fp};
                    streamGroups[key].push_back(se);

                    QPDFObjectHandle st = dict.getKey("/Subtype");
                    if (st.isName() && st.getName() == "/Image") {
                        imageByDictPart[dictPart].push_back(std::move(se));
                    }
                }

                std::map<QPDFObjGen, QPDFObjectHandle> passCanonical;

                // 1. Value-Objekte zusammenführen (niedrigste Objektnummer).
                for (auto const& entry : valueGroups) {
                    auto const& grp = entry.second;
                    if (grp.size() < 2) { continue; }
                    QPDFObjectHandle const& canon = grp[0];
                    for (size_t i = 1; i < grp.size(); ++i) {
                        QPDFObjGen og = grp[i].getObjGen();
                        passCanonical[og] = canon;
                        superseded.insert(og);
                        ++mergedObjects;
                        savedBytes += static_cast<long long>(entry.first.size());
                    }
                }

                // 2. Exakte/dekodierte Stream-Gruppen (kleinstes rawSize gewinnt).
                for (auto const& entry : streamGroups) {
                    auto const& grp = entry.second;
                    if (grp.size() < 2) { continue; }
                    size_t bestIdx = 0;
                    for (size_t i = 1; i < grp.size(); ++i) {
                        if (grp[i].rawSize < grp[bestIdx].rawSize) {
                            bestIdx = i;
                        }
                    }
                    QPDFObjectHandle const& canon = grp[bestIdx].obj;
                    for (size_t i = 0; i < grp.size(); ++i) {
                        if (i == bestIdx) { continue; }
                        QPDFObjGen og = grp[i].obj.getObjGen();
                        passCanonical[og] = canon;
                        superseded.insert(og);
                        ++mergedStreams;
                        savedBytes += grp[i].rawSize;
                    }
                }

                // 3. Lossless sample dedup, including packed-row padding.
                // DCT/JPX/CCITT never enter this path; codec parameters remain
                // part of their exact raw-stream comparison above.
                for (auto const& bucket : imageByDictPart) {
                    std::vector<StreamEntry const*> live;
                    for (auto const& se : bucket.second) {
                        if (!superseded.count(se.obj.getObjGen())) {
                            live.push_back(&se);
                        }
                    }
                    if (live.size() < 2) { continue; }
                    std::map<std::string, std::vector<StreamEntry const*>> pixGroups;
                    for (auto const* se : live) {
                        QPDFObjGen og = se->obj.getObjGen();
                        auto pit = pixelKeyCache.find(og);
                        if (pit == pixelKeyCache.end()) {
                            std::string pk;
                            dedup_image_pixel_key(doc, se->obj, se->fp, pk);
                            pit = pixelKeyCache.emplace(og, std::move(pk)).first;
                        }
                        if (!pit->second.empty()) {
                            pixGroups[pit->second].push_back(se);
                        }
                    }
                    for (auto const& pg : pixGroups) {
                        auto const& grp = pg.second;
                        if (grp.size() < 2) { continue; }
                        size_t bestIdx = 0;
                        for (size_t i = 1; i < grp.size(); ++i) {
                            if (grp[i]->rawSize < grp[bestIdx]->rawSize) {
                                bestIdx = i;
                            }
                        }
                        QPDFObjectHandle const& canon = grp[bestIdx]->obj;
                        for (size_t i = 0; i < grp.size(); ++i) {
                            if (i == bestIdx) { continue; }
                            QPDFObjGen og = grp[i]->obj.getObjGen();
                            passCanonical[og] = canon;
                            superseded.insert(og);
                            ++mergedStreams;
                            savedBytes += grp[i]->rawSize;
                        }
                    }
                }

                if (passCanonical.empty()) { break; }

                for (auto& redirect : passCanonical) {
                    std::set<QPDFObjGen> seenRedirects;
                    while (true) {
                        QPDFObjGen targetOg = redirect.second.getObjGen();
                        auto target = passCanonical.find(targetOg);
                        if (target == passCanonical.end()
                            || !seenRedirects.insert(targetOg).second) {
                            break;
                        }
                        redirect.second = target->second;
                    }
                }

                // Referenzen über alle nicht-verwaisten Objekte (inkl. Stream-Dicts)
                // und den Trailer umbiegen.
                for (auto const& obj : objects) {
                    if (superseded.count(obj.getObjGen())) { continue; }
                    dedup_redirect(obj, passCanonical, 0, true);
                }
                dedup_redirect(doc->qpdf.getTrailer(), passCanonical, 0, true);
            }
        }

        if (stats) {
            stats->merged_streams = mergedStreams;
            stats->merged_objects = mergedObjects;
            stats->estimated_bytes_saved = savedBytes;
        }
        return PDFCORE_OK;
    } catch (const QPDFExc&) {
        return PDFCORE_ERR_CHECK_FAILED;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_deduplicate_document(pdfcore_document_t *doc,
                                 pdfcore_dedup_stats_t *stats)
{
    PDFCORE_GUARD_BEGIN
    return deduplicate_document_impl(doc, stats, false);
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_deduplicate_document_preserving_fonts(pdfcore_document_t *doc,
                                                  pdfcore_dedup_stats_t *stats)
{
    PDFCORE_GUARD_BEGIN
    return deduplicate_document_impl(doc, stats, true);
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

// ============================================================================
// Phase 5a (Roadmap) – Font-Attribution, Font-Dedup, Unused-Font-GC.
//
// Merge-Dokumente tragen denselben Font mehrfach als getrennte Objekte;
// der Document-Dedup fasst sie nicht zusammen, weil ihre /ToUnicode-,
// /FontDescriptor- und /FontFile-Referenzen auf VERSCHIEDENE Objektnummern
// zeigen. Dieser Pass vergleicht stattdessen die SEMANTISCHE Form: Der
// FontFile-Programmstrom per SHA-256 (dekodierte Bytes), der Rest des Dicts
// inline serialisiert – gleiche Inhalte gelten damit über verschiedene
// Objektnummern hinweg als gleich. Danach beräumt die GC Font-Einträge, die
// kein Tf ihres Contents je benutzt. Beides verlustfrei: Es wird kein Byte
// neu kodiert, nur umgehängt und aus Resources-Maps getragen; verwaiste
// Objekte verwirft der Writer. Die Regeln sind bewusst konservativ – was
// nicht sicher vergleichbar oder vollständig scanbar ist, bleibt getrennt.
// ============================================================================

namespace {

bool font5_is_font_dict(QPDFObjectHandle const& obj)
{
    if (!obj.isDictionary()) { return false; }
    QPDFObjectHandle type = obj.getKey("/Type");
    return type.isName() && type.getName() == "/Font";
}

/// FontDescriptor eines Font-Dicts – bei Type0 über /DescendantFonts[0].
QPDFObjectHandle font5_descriptor_of(QPDFObjectHandle const& dict)
{
    QPDFObjectHandle desc = dict.getKey("/FontDescriptor");
    if (desc.isDictionary()) { return desc; }
    QPDFObjectHandle kids = dict.getKey("/DescendantFonts");
    if (kids.isArray()) {
        std::vector<QPDFObjectHandle> const entries = kids.getArrayAsVector();
        for (auto const& entry : entries) {
            QPDFObjectHandle d = entry.getKey("/FontDescriptor");
            if (d.isDictionary()) { return d; }
        }
    }
    return QPDFObjectHandle::newNull();
}

/// FontFile-/FontFile2-/FontFile3-Programmstrom (oder Null).
QPDFObjectHandle font5_file_stream(QPDFObjectHandle const& dict)
{
    QPDFObjectHandle desc = font5_descriptor_of(dict);
    if (desc.isNull()) { return QPDFObjectHandle::newNull(); }
    for (char const* key : { "/FontFile", "/FontFile2", "/FontFile3" }) {
        QPDFObjectHandle file = desc.getKey(key);
        if (file.isStream()) { return file; }
    }
    return QPDFObjectHandle::newNull();
}

/// Dekodierte Stream-Bytes (alle Filter aufgelöst). false = nicht sicher
/// lesbar – Verbraucher mit solchen Streams gelten als unscanbar.
bool font5_stream_bytes(QPDFObjectHandle stream, std::string& out)
{
    try {
        Pl_Buffer collector("font5");
        Pl_Limit collector_limit("decode-limit", &collector, pdfcore_decode_limit(stream));
        if (!stream.pipeStreamData(&collector_limit, nullptr, 0, qpdf_dl_all,
                                   /*suppress_warnings=*/true, false)) {
            return false;
        }
        std::shared_ptr<Buffer> b(collector.getBuffer());
        if (!b) { return false; }
        out.assign(reinterpret_cast<char const*>(b->getBuffer()), b->getSize());
        return true;
    } catch (...) {
        return false;
    }
}

/// V2-8 – Dekodierte CONTENT-Bytes nur bei vollständig auflösbarer
/// Filterkette. Wichtig: qpdf pipeStreamData meldet für NICHT auflösbare
/// Filter (fremde Namen, Bildcodecs) trotzdem Erfolg und liefert die ROHEN
/// Bytes – ein Scan über komprimiertem Müll würde jede Benutzung verlieren
/// und die GC/das Subsetting würden Glyphen tilgen, die längst benutzt
/// werden. Nur die Inhaltsfilter, die qpdf wirklich dekodiert, gelten als
/// scanbar; alles andere macht den Verbraucher konservativ unscanbar.
bool font6_content_stream_bytes(QPDFObjectHandle stream, std::string& out)
{
    QPDFObjectHandle filter = stream.getDict().getKey("/Filter");
    std::vector<std::string> names;
    if (filter.isName()) {
        names.push_back(filter.getName());
    } else if (filter.isArray()) {
        for (auto const& item : filter.getArrayAsVector()) {
            if (!item.isName()) { return false; }
            names.push_back(item.getName());
        }
    } else if (!filter.isNull()) {
        return false;
    }
    for (auto const& name : names) {
        if (!(name == "/FlateDecode" || name == "/LZWDecode"
              || name == "/ASCIIHexDecode" || name == "/ASCII85Decode"
              || name == "/RunLengthDecode")) {
            return false;
        }
    }
    return font5_stream_bytes(stream, out);
}

/// Budget der V2-5-Konkatenation (§11.7-Fix): Die /Contents-Streams eines
/// Verbrauchers werden ZUSAMMEN gescannt (Tf-Nutzung darf über Array-Grenzen
/// geteilt sein – statab_2012). Der Wert deckelt den Spitzenverbrauch und
/// folgt den bestehenden Pass-Budgets (Zopfli-Inhalte 64 MB, CandidateStore
/// 64 MB): Seiteninhalte dieser Größenklasse sind real Vektor-Extremfälle,
/// für die die GC dann konservativ unberäumt bleibt.
size_t const font5_concat_budget_bytes = 64 * 1024 * 1024;

/// Semantische Serialisierung eines Font-Dicts. Der Unterschied zum
/// Document-Dedup: Indirekte Dicts und Arrays (Encoding, FontDescriptor,
/// DescendantFonts, CIDSystemInfo) werden INHALTLICH eingebettet, Streams
/// (ToUnicode, CIDToGIDMap, FontFile) durch ihren dekodierten Byte-Hash
/// vertreten – gleiche Inhalte gelten damit über verschiedene Objektnummern
/// hinweg als gleich. Alles andere folgt der kanonischen Form; Tiefe und
/// unbekannte Typen brechen ab (dann bleibt der Font unangetastet).
bool font5_serial(QPDFObjectHandle const& value, std::string& out, int depth)
{
    if (depth > 16) { return false; }
    if (value.isNull()) { out += "N;"; return true; }
    if (value.isBool()) { out += value.getBoolValue() ? "B1;" : "B0;"; return true; }
    if (value.isInteger()) {
        out += "I" + std::to_string(value.getIntValue()) + ";";
        return true;
    }
    if (value.isReal()) { out += "F" + value.getRealValue() + ";"; return true; }
    if (value.isName()) {
        std::string const& name = value.getName();
        out += "n" + std::to_string(name.size()) + ":" + name + ";";
        return true;
    }
    if (value.isString()) {
        std::string const& s = value.getStringValue();
        out += "s" + std::to_string(s.size()) + ":" + s + ";";
        return true;
    }
    if (value.isStream()) {
        // FontFile, /ToUnicode, CIDToGIDMap-Strom: der Inhalt zählt, nicht
        // die Verpackung.
        dedup_stream_fingerprint fp = dedup_fingerprint_stream(value);
        if (!fp.valid) { return false; }
        out += fp.decoded ? "SD|" : "SR|";
        out += fp.hash + ";";
        return true;
    }
    if (value.isArray()) {
        out += "A[";
        for (auto const& item : value.getArrayAsVector()) {
            if (!font5_serial(item, out, depth + 1)) { return false; }
        }
        out += "]";
        return true;
    }
    if (value.isDictionary()) {
        // getKeys() liefert sortierte Schlüssel – gleiche Dicts serialisieren
        // gleich (Muster wie im Document-Dedup).
        std::set<std::string> const keys = value.getKeys();
        out += "D{";
        for (auto const& key : keys) {
            out += key;
            if (!font5_serial(value.getKey(key), out, depth + 1)) { return false; }
        }
        out += "}";
        return true;
    }
    // Restliche indirekte Referenzen (Skalare): bei ihrer Objektnummer
    // bleiben – zwei Werte, die auf verschiedene Objekte zeigen, gelten
    // als verschieden.
    if (value.isIndirect()) {
        out += "R" + std::to_string(value.getObjectID())
             + ":" + std::to_string(value.getGeneration()) + ";";
        return true;
    }
    return false;
}

// --- Erreichbarkeit und Tf-Benutzung ---------------------------------------

struct font5_bucket {
    /// Die /Font-Subdicts dieses Buckets – bei indirekten Maps genau eines,
    /// bei direkten (je Verbraucher eigenen) alle Kopien mit gleichem Inhalt.
    std::vector<QPDFObjectHandle> maps;
    std::set<std::string> usedNames;
    bool allScanned = true;
};

struct font5_walk {
    std::map<std::string, font5_bucket> buckets;
    /// Bekannte Referenzierungen je Font-Objekt – Basis der Schätzung: Erst
    /// wenn ALLE entfernt wurden, ist das Programm wirklich verwaist.
    std::map<QPDFObjGen, int> bindings;
    std::set<QPDFObjGen> protectedFonts;   // /AcroForm/DR
    std::set<QPDFObjGen> type3Seen;
    std::vector<QPDFObjectHandle> type3Queue;
    /// Tf-Namen je Form-XObject mit eigenen /Resources (Cache): Mehrfach-
    /// aufrufer bekommen dieselben Namen gespiegelt, ohne den Content
    /// erneut zu dekodieren.
    std::map<QPDFObjGen, std::set<std::string>> formNames;
};

/// Registriert eine /Font-Map unter ihrer Identität: indirekt nach ObjGen,
/// direkt nach kanonischem Serial (gleiche Inhalte teilen den Bucket –
/// Benutzung wird über alle Verbraucher vereinigt, Removal erfolgt je Kopie).
std::string font5_bucket_key(QPDFObjectHandle const& fontMap, bool* ok)
{
    *ok = true;
    if (fontMap.isIndirect()) {
        return "I:" + std::to_string(fontMap.getObjectID())
             + ":" + std::to_string(fontMap.getGeneration());
    }
    std::string serial;
    if (!dedup_canonical(fontMap, 0, serial, true)) {
        *ok = false;
        return std::string();
    }
    return "S:" + serial;
}

/// Trägt eine Font-Map in ihren Bucket ein: Bindings zählen, Type3-Fonts
/// landen im Schutz-Queue.
void font5_register_map(QPDFObjectHandle const& fontMap, font5_walk& w)
{
    std::set<std::string> const keys = fontMap.getKeys();
    for (auto const& name : keys) {
        QPDFObjectHandle value = fontMap.getKey(name);
        if (!value.isIndirect()) { continue; }
        QPDFObjGen og = value.getObjGen();
        w.bindings[og] += 1;
        if (w.protectedFonts.count(og) || w.type3Seen.count(og)) { continue; }
        if (font5_is_font_dict(value)) {
            QPDFObjectHandle subtype = value.getKey("/Subtype");
            if (subtype.isName() && subtype.getName() == "/Type3") {
                // Type3: Glyphenprozeduren nutzen Font-Ressourcen auf eigene
                // Weise – solche Fonts werden nie beräumt, aber ihre
                // /Resources mit den CharProcs gescannt.
                w.type3Seen.insert(og);
                w.type3Queue.push_back(value);
            }
        }
    }
}

/// Inline-Bild überspringen (2026-10-15, NASA-Bericht Seite 7): Nach `BI`
/// folgt ein Dict, dann `ID`, EIN Whitespace und Binärdaten bis `EI`. Die
/// Binärdaten enthalten alles – „(", „%", „<<" –, und die Token-Scanner
/// lasen sie als Literal-String oder Kommentar und verloren jede Referenz
/// dahinter (8 519 CCITT-Stencils, Schriften und ein XObject beräumt, die
/// Seite verlor Text). `i` steht hinter `BI`; bei Erfolg hinter `EI`.
///
/// `EI` gilt nur, wenn davor Whitespace steht, dahinter Whitespace/EOF und
/// die nächsten Bytes wie Operatoren aussehen (druckbares ASCII): Ein
/// zufälliges „ EI " in Binärdaten geht sonst als Ende durch. Ohne gültiges
/// `EI` bleibt `i` auf dem Ende – konservativer als Binärdaten zu deuten.
/// Masterplan D2: Namen aus Content-Streams können Bytes als `#xx` tragen
/// (`/Im#20A` = „Im A“). qpdf liefert Ressourcen-Schlüssel dekodiert; die
/// Scanner verglichen den rohen Text und hielten benutzte Einträge für
/// unbenutzt. EINE Stelle, benutzt von allen Content-Scannern.
static std::string pdf_name_decode(std::string const& raw)
{
    if (raw.find('#') == std::string::npos) { return raw; }
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') { return c - '0'; }
        if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
        if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
        return -1;
    };
    std::string out;
    out.reserve(raw.size());
    for (size_t k = 0; k < raw.size(); ++k) {
        if (raw[k] == '#' && k + 2 < raw.size()) {
            int hi = hex(raw[k + 1]);
            int lo = hex(raw[k + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>(hi * 16 + lo));
                k += 2;
                continue;
            }
        }
        out.push_back(raw[k]);
    }
    return out;
}

static bool pdfcore_skip_inline_image(std::string const& bytes, size_t& i)
{
    size_t const n = bytes.size();
    auto isWS = [](unsigned char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'
            || c == 0;
    };
    auto isDelim = [&](unsigned char c) {
        return isWS(c) || c == '/' || c == '[' || c == ']' || c == '<'
            || c == '>' || c == '(' || c == ')' || c == '{' || c == '}'
            || c == '%';
    };
    // Bis zum Operator `ID` (eigenes Token).
    size_t p = i;
    bool found = false;
    while (p + 1 < n) {
        if (bytes[p] == 'I' && bytes[p + 1] == 'D'
            && (p == 0 || isDelim(static_cast<unsigned char>(bytes[p - 1])))
            && (p + 2 >= n || isWS(static_cast<unsigned char>(bytes[p + 2])))) {
            found = true;
            break;
        }
        ++p;
    }
    if (!found) { i = n; return false; }
    p += 2;
    if (p < n) { ++p; }   // genau ein Whitespace vor den Daten
    while (p + 1 < n) {
        if (bytes[p] == 'E' && bytes[p + 1] == 'I'
            && isWS(static_cast<unsigned char>(bytes[p - 1]))
            && (p + 2 >= n || isDelim(static_cast<unsigned char>(bytes[p + 2])))) {
            bool plausible = true;
            size_t const probeEnd = std::min(n, p + 2 + 24);
            for (size_t q = p + 2; q < probeEnd; ++q) {
                unsigned char c = static_cast<unsigned char>(bytes[q]);
                if (!(isWS(c) || (c >= 0x20 && c <= 0x7e))) {
                    plausible = false;
                    break;
                }
            }
            if (plausible) { i = p + 2; return true; }
        }
        ++p;
    }
    i = n;
    return false;
}

/// N14 (D2): Farbraum-Ressourcen, die der Kopf eines Inline-Bilds nennt
/// (`BI /CS /Cs1 …` oder `/CS [/I /Cs1 255 <…>]`). Der Ressourcen-Scanner
/// übersprang den Kopf samt Daten; ein benannter Farbraum galt dann als
/// unbenutzt und wurde entfernt – das Inline-Bild verlor seine Farben.
/// `i` steht hinter `BI` und bleibt unverändert. Gerätefarbräume und ihre
/// Kurzformen sind keine Ressourcen und fehlen in der Liste.
static std::vector<std::string> inline_image_colorspace_names(std::string const& bytes, size_t i)
{
    static const std::set<std::string> device = {
        "DeviceGray", "DeviceRGB", "DeviceCMYK", "G", "RGB", "CMYK",
        "Indexed", "I", "Pattern", "CalGray", "CalRGB", "Lab", "ICCBased",
        "Separation", "DeviceN"};
    std::vector<std::string> out;
    size_t const n = bytes.size();
    auto isDelim = [](unsigned char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == 0
            || c == '/' || c == '[' || c == ']' || c == '<' || c == '>' || c == '('
            || c == ')' || c == '{' || c == '}' || c == '%';
    };
    auto readName = [&](size_t& p) -> std::string {
        size_t start = ++p;   // hinter '/'
        while (p < n && !isDelim(static_cast<unsigned char>(bytes[p]))) { ++p; }
        return pdf_name_decode(bytes.substr(start, p - start));
    };
    size_t p = i;
    while (p < n) {
        unsigned char c = static_cast<unsigned char>(bytes[p]);
        // Ende des Kopfs: Operator ID.
        if (c == 'I' && p + 1 < n && bytes[p + 1] == 'D'
            && (p == 0 || isDelim(static_cast<unsigned char>(bytes[p - 1])))
            && (p + 2 >= n || isDelim(static_cast<unsigned char>(bytes[p + 2])))) {
            break;
        }
        if (c != '/') { ++p; continue; }
        std::string key = readName(p);
        if (key != "CS" && key != "ColorSpace") { continue; }
        while (p < n && (bytes[p] == ' ' || bytes[p] == '\t' || bytes[p] == '\n'
                         || bytes[p] == '\r' || bytes[p] == '\f')) { ++p; }
        if (p < n && bytes[p] == '/') {
            std::string name = readName(p);
            if (!device.count(name)) { out.push_back(name); }
        } else if (p < n && bytes[p] == '[') {
            ++p;
            while (p < n && bytes[p] != ']') {
                if (bytes[p] == '/') {
                    std::string name = readName(p);
                    if (!device.count(name)) { out.push_back(name); }
                } else if (bytes[p] == '(') {
                    // Lookup als Literal-String: bis zur passenden Klammer.
                    int d = 0;
                    while (p < n) {
                        if (bytes[p] == '\\') { p += 2; continue; }
                        if (bytes[p] == '(') { ++d; }
                        else if (bytes[p] == ')' && --d == 0) { ++p; break; }
                        ++p;
                    }
                } else { ++p; }
            }
        }
    }
    return out;
}

// Vorwärtsdeklaration – Form-XObjects rekursieren.
bool font5_walk_consumer(std::vector<QPDFObjectHandle> const& contents,
                         QPDFObjectHandle const& resources,
                         font5_walk& w, int depth,
                         std::vector<std::set<std::string>*>* mirror,
                         std::set<std::string>* collected);

/// Tokenisiert Content-Bytes: /Name … Tf → benutzter Ressourcenname;
/// /Name … Do → Form-XObject wird als eigener Verbraucher gegangen.
///
/// `mirror` trägt die Mengen OBERGEORDNETER Scopes mit: Ein Name, den ein
/// Form-XObject per Tf belegt, belegt denselben Namen im Namensraum des
/// Aufrufers mit (nicht-konforme Writer lösen Form-Fonts über die
/// Seitenressourcen auf). Überprotection ist hier die sichere Richtung.
/// Rückgabe (Masterplan D2): false, wenn ein Inline-Bild nicht sicher
/// übersprungen werden konnte – dann ist alles dahinter ungelesen, und der
/// Aufrufer darf nichts als unbenutzt behandeln.
bool font5_scan_tokens(std::string const& bytes,
                       QPDFObjectHandle const& resources,
                       std::set<std::string>& usedNames,
                       std::vector<std::set<std::string>*>* mirror,
                       font5_walk& w, int depth)
{
    size_t i = 0;
    size_t const n = bytes.size();
    std::string lastName;
    while (i < n) {
        unsigned char ch = static_cast<unsigned char>(bytes[i]);
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f'
            || ch == 0) {
            ++i;
            continue;
        }
        if (ch == '%') {
            while (i < n && bytes[i] != '\n' && bytes[i] != '\r') { ++i; }
            continue;
        }
        if (ch == '/') {
            size_t start = ++i;
            while (i < n) {
                unsigned char c = static_cast<unsigned char>(bytes[i]);
                bool delim = (c == ' ' || c == '\t' || c == '\n' || c == '\r'
                    || c == '\f' || c == 0 || c == '/' || c == '(' || c == ')'
                    || c == '<' || c == '>' || c == '[' || c == ']' || c == '{'
                    || c == '}' || c == '%');
                if (delim) { break; }
                ++i;
            }
            // Ressourcen-Map-Schlüssel tragen den führenden Slash.
            lastName = "/" + pdf_name_decode(bytes.substr(start, i - start));
            continue;
        }
        if (ch == '(') {
            // Literal-String mit Verschachtelung und Escapes überspringen.
            int stringDepth = 1;
            ++i;
            while (i < n && stringDepth > 0) {
                char c = bytes[i];
                if (c == '\\') { i += 2; continue; }
                if (c == '(') { ++stringDepth; }
                else if (c == ')') { --stringDepth; }
                ++i;
            }
            continue;
        }
        if (ch == '<') {
            if (i + 1 < n && bytes[i + 1] == '<') {
                // Dict überspringen – er ist nie Operand eines Tf.
                int dictDepth = 1;
                i += 2;
                while (i < n && dictDepth > 0) {
                    if (bytes[i] == '<' && i + 1 < n && bytes[i + 1] == '<') {
                        ++dictDepth; i += 2;
                    } else if (bytes[i] == '>' && i + 1 < n
                               && bytes[i + 1] == '>') {
                        --dictDepth; i += 2;
                    } else { ++i; }
                }
                continue;
            }
            while (i < n && bytes[i] != '>') { ++i; }
            if (i < n) { ++i; }
            continue;
        }
        if (ch == '>' || ch == '[' || ch == ']' || ch == '{' || ch == '}') {
            ++i;
            continue;
        }
        if ((ch >= '0' && ch <= '9') || ch == '+' || ch == '-' || ch == '.') {
            while (i < n) {
                char c = bytes[i];
                if ((c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.'
                    || c == 'e' || c == 'E') {
                    ++i;
                } else {
                    break;
                }
            }
            continue;
        }
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')
            || ch == '\'' || ch == '"' || ch == '*') {
            size_t start = i;
            while (i < n) {
                char c = bytes[i];
                bool tokenChar = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
                    || (c >= '0' && c <= '9') || c == '*' || c == '\''
                    || c == '"' || static_cast<unsigned char>(c) >= 128;
                if (!tokenChar) { break; }
                ++i;
            }
            std::string op = bytes.substr(start, i - start);
            if (op == "BI") {
                if (!pdfcore_skip_inline_image(bytes, i)) { return false; }
                lastName.clear();
                continue;
            }
            if (op == "Tf" && !lastName.empty()) {
                // Ein Name vor Tf belegt die Font-Ressource – konservativ
                // genügt jede Begegnung, Scoping-Fehler gehen Richtung
                // „benutzt“ und schützen den Eintrag.
                usedNames.insert(lastName);
                if (mirror) {
                    for (auto* set : *mirror) { set->insert(lastName); }
                }
            } else if (op == "Do" && !lastName.empty()) {
                // Form-XObject auflösen und als eigenen Verbraucher gehen.
                if (depth < 16 && !resources.isNull() && resources.isDictionary()) {
                    QPDFObjectHandle xobjects = resources.getKey("/XObject");
                    if (xobjects.isDictionary()) {
                        QPDFObjectHandle form = xobjects.getKey(lastName);
                        if (form.isStream()) {
                            QPDFObjectHandle subtype = dict_of(form).getKey("/Subtype");
                            if (subtype.isName() && subtype.getName() == "/Form") {
                                QPDFObjectHandle own = dict_of(form).getKey("/Resources");
                                bool hasOwn = !own.isNull() && own.isDictionary();
                                QPDFObjGen fog = form.getObjGen();
                                if (!hasOwn) {
                                    // Ohne eigene Ressourcen hängt der
                                    // Namensraum am Aufrufer: gegen DIESEN
                                    // Stand scannen (kein Cache möglich).
                                    std::vector<std::set<std::string>*> none;
                                    std::vector<QPDFObjectHandle> one = { form };
                                    font5_walk_consumer(one, resources, w,
                                                        depth + 1, &none, nullptr);
                                } else {
                                    auto cached = w.formNames.find(fog);
                                    if (cached != w.formNames.end()) {
                                        // Zweitaufrufer: die bekannten Namen
                                        // in den eigenen Scope und die
                                        // Aufruferkette spiegeln.
                                        usedNames.insert(cached->second.begin(),
                                                         cached->second.end());
                                        if (mirror) {
                                            for (auto* set : *mirror) {
                                                set->insert(cached->second.begin(),
                                                            cached->second.end());
                                            }
                                        }
                                    } else {
                                        std::vector<std::set<std::string>*>
                                            childMirror;
                                        if (mirror) { childMirror = *mirror; }
                                        childMirror.push_back(&usedNames);
                                        std::set<std::string> collected;
                                        std::vector<QPDFObjectHandle> one = { form };
                                        font5_walk_consumer(one, own, w, depth + 1,
                                                            &childMirror, &collected);
                                        // Auch bei Scan-Fehlern cachen –
                                        // unvollständige Namen schützen nur
                                        // zu viel, nie zu wenig.
                                        w.formNames.emplace(fog, std::move(collected));
                                    }
                                }
                            }
                        }
                    }
                }
            }
            lastName.clear();
            continue;
        }
        ++i;
    }
    return true;
}

/// Geht die Content-Streams eines Verbrauchers gegen seine (bereits
/// aufgelösten, ggf. geerbten) Ressourcen. Liefert false, wenn ein Content
/// nicht vollständig dekodiert werden konnte – der Bucket bleibt dann
/// unberäumt (konservativ). `collected` (optional) erhält alle Tf-Namen
/// dieses Verbrauchers – Basis des Form-Namenscaches.
bool font5_walk_consumer(std::vector<QPDFObjectHandle> const& contents,
                         QPDFObjectHandle const& resources,
                         font5_walk& w, int depth,
                         std::vector<std::set<std::string>*>* mirror,
                         std::set<std::string>* collected)
{
    if (depth > 16) { return false; }
    QPDFObjectHandle fontMap;
    if (!resources.isNull() && resources.isDictionary()) {
        fontMap = resources.getKey("/Font");
    }
    bool hasMap = !fontMap.isNull() && fontMap.isDictionary();
    std::set<std::string> usedNames;
    bool scanned = true;
    if (hasMap) {
        // V2-5-Fix (§11.7, statab_2012): Die Contents-Streams einer Seite
        // bzw. Form bilden laut PDF 32000 EINEN logischen Content – Token
        // dürfen Operand und Operator über ARRAY-Grenzen tragen. Der frühere
        // Scan je Eintrag verlor den Namen am Ende von Stream k und sah
        // „1 Tf" am Anfang von Stream k+1 ohne Namen: Die Nutzung einer
        // Schrift wurde nicht erkannt, die GC trug sie zu Recht Nicht-.
        //
        // Deshalb: KONKATENATION aller Streams mit Trenn-Byte (Leerzeichen),
        // damit Token nicht über die Grenze verschmelzen. Schlägt ein Stream
        // fehl oder sprengt die Summe das Budget, gilt der Verbraucher als
        // unscanbar (konservativ: seine Map bleibt unberäumt) – gescannt
        // wird der zusammenhängende Teil trotzdem, Überprotection ist die
        // sichere Richtung.
        std::string bytes;
        for (auto const& stream : contents) {
            std::string part;
            if (!stream.isStream() || !font5_stream_bytes(stream, part)) {
                scanned = false;
                continue;
            }
            if (part.empty()) { continue; }
            if (!bytes.empty()) { bytes.push_back(' '); }
            if (bytes.size() + part.size() > font5_concat_budget_bytes) {
                scanned = false;
                break;
            }
            bytes += part;
        }
        if (!bytes.empty()
            && !font5_scan_tokens(bytes, resources, usedNames, mirror, w, depth)) {
            scanned = false;
        }
    }
    if (hasMap) {
        bool ok = false;
        std::string key = font5_bucket_key(fontMap, &ok);
        if (ok) {
            if (w.buckets.find(key) == w.buckets.end()) {
                font5_bucket fresh;
                w.buckets.emplace(key, std::move(fresh));
            }
            font5_bucket& bucket = w.buckets[key];
            // Dieselbe Map darf mehrfach begegnen (direkte Kopien mit gleichem
            // Serial, in-memory geteilte Handles) – nur einmal eintragen.
            bool alreadyListed = false;
            for (auto const& listed : bucket.maps) {
                if (listed.isSameObjectAs(fontMap)) {
                    alreadyListed = true;
                    break;
                }
            }
            if (!alreadyListed) {
                bucket.maps.push_back(fontMap);
                font5_register_map(fontMap, w);
            }
            bucket.allScanned = bucket.allScanned && scanned;
            bucket.usedNames.insert(usedNames.begin(), usedNames.end());
        }
    }
    if (collected) { *collected = usedNames; }
    return scanned;
}

/// Effektive /Resources einer Seite inklusive Vererbung über /Parent.
QPDFObjectHandle font5_inherited_resources(QPDFObjectHandle const& page)
{
    QPDFObjectHandle node = page;
    for (int i = 0; i < 64 && !node.isNull() && node.isDictionary(); ++i) {
        QPDFObjectHandle res = node.getKey("/Resources");
        if (!res.isNull()) { return res; }
        node = node.getKey("/Parent");
    }
    return QPDFObjectHandle::newNull();
}

/// Alle /Contents-Streams einer Seite.
std::vector<QPDFObjectHandle> font5_page_contents(QPDFObjectHandle const& page)
{
    std::vector<QPDFObjectHandle> out;
    QPDFObjectHandle c = page.getKey("/Contents");
    if (c.isStream()) {
        out.push_back(c);
    } else if (c.isArray()) {
        for (auto const& item : c.getArrayAsVector()) {
            if (item.isStream()) { out.push_back(item); }
        }
    }
    return out;
}

} // namespace

int pdfcore_font_audit(pdfcore_document_t *doc,
                       pdfcore_font_audit_stats_t *stats)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return PDFCORE_ERR_OPEN; }
    if (stats) {
        stats->font_objects = 0;
        stats->font_file_streams = 0;
        stats->duplicate_font_refs_removed = 0;
        stats->unused_fonts_removed = 0;
        stats->estimated_bytes_saved = 0;
    }
    try {
        // Fallback: verschlüsselte Dokumente bleiben unangetastet.
        if (doc->qpdf.getTrailer().hasKey("/Encrypt")) { return PDFCORE_OK; }

        std::vector<QPDFObjectHandle> objects = doc->qpdf.getAllObjects();
        std::sort(objects.begin(), objects.end(),
                  [](QPDFObjectHandle const& a, QPDFObjectHandle const& b) {
                      QPDFObjGen ga = a.getObjGen();
                      QPDFObjGen gb = b.getObjGen();
                      if (ga.getObj() != gb.getObj()) {
                          return ga.getObj() < gb.getObj();
                      }
                      return ga.getGen() < gb.getGen();
                  });

        // --- 1. Inventar + Dedup -------------------------------------------
        // Aufsteigend: die erste Begegnung eines semantischen Schlüssels ist
        // das kanonische Objekt (niedrigste Objektnummer).
        std::map<std::string, QPDFObjectHandle> canonicalByKey;
        std::map<QPDFObjGen, QPDFObjectHandle> canonicalByObjGen;
        std::map<QPDFObjGen, long long> fileRawSizeByOg;
        std::map<QPDFObjGen, QPDFObjGen> fileByFontDict;
        std::set<QPDFObjGen> fileStreams;
        // Ein FontFile kann über mehrere Dicts (Type0 + DescendantFonts)
        // verwaisten – in die Schätzung zählt es trotzdem nur EINMAL.
        std::set<QPDFObjGen> countedOrphanedFiles;
        int fontObjects = 0;
        long long savedBytes = 0;

        for (auto const& obj : objects) {
            try {
            if (!font5_is_font_dict(obj)) { continue; }
            ++fontObjects;
            if (!obj.isIndirect()) {
                // Direkte Font-Dicts können nicht umgehängt werden.
                continue;
            }
            QPDFObjectHandle subtype = obj.getKey("/Subtype");
            if (subtype.isName() && subtype.getName() == "/Type3") {
                // Type3-Fonts: Glyphenprozeduren und eingebettete
                // Resources sind zu speziell – nie anfassen.
                continue;
            }
            QPDFObjectHandle file = font5_file_stream(obj);
            if (!file.isNull()) {
                QPDFObjGen fog = file.getObjGen();
                fileByFontDict[obj.getObjGen()] = fog;
                if (fileStreams.insert(fog).second) {
                    std::shared_ptr<Buffer> raw = file.getRawStreamData();
                    fileRawSizeByOg[fog] =
                        raw ? static_cast<long long>(raw->getSize()) : 0;
                }
            }
            std::string key;
            if (!font5_serial(obj, key, 0)) { continue; }
            auto it = canonicalByKey.find(key);
            if (it == canonicalByKey.end()) {
                canonicalByKey.emplace(key, obj);
                continue;
            }
            canonicalByObjGen[obj.getObjGen()] = it->second;
            // Das Programm des Duplikats wird beim Schreiben verwaisten –
            // seine rohe Größe ist die Schätzbasis.
            QPDFObjectHandle dupFile = font5_file_stream(obj);
            if (!dupFile.isNull()
                && dupFile.getObjGen() != font5_file_stream(it->second).getObjGen()
                && countedOrphanedFiles.insert(dupFile.getObjGen()).second) {
                auto size = fileRawSizeByOg.find(dupFile.getObjGen());
                if (size != fileRawSizeByOg.end()) {
                    savedBytes += size->second;
                }
            }
            } catch (const std::exception& e) {
                throw;
            }
        }
        if (stats) {
            stats->font_objects = fontObjects;
            stats->font_file_streams = static_cast<int>(fileStreams.size());
        }

        bool const l2Enabled = !lever_disabled("PDFTOOLS_DISABLE_L2");
        if (!canonicalByObjGen.empty()) {
            // Referenzen über alle Objekte und den Trailer umbiegen (Muster
            // wie im Document-Dedup); der Writer verwirft die Verwaisten.
            for (auto const& obj : objects) {
                dedup_redirect(obj, canonicalByObjGen, 0, l2Enabled);
            }
            dedup_redirect(doc->qpdf.getTrailer(), canonicalByObjGen, 0, l2Enabled);
            if (stats) {
                stats->duplicate_font_refs_removed =
                    static_cast<int>(canonicalByObjGen.size());
            }
        }

        // L2: Identische /FontFile*-Ströme und /FontDescriptor-Dicts teilen,
        // auch wenn /W, /CIDToGIDMap oder /Encoding der Font-Dicts abweichen
        // (z. B. 3× 370 KB DejaVuSans in arxiv_2103_00020).
        if (l2Enabled) {
            std::map<std::string, std::pair<QPDFObjectHandle, long long>> canonFontFile;
            std::map<QPDFObjGen, QPDFObjectHandle> fileRedirect;
            std::vector<QPDFObjectHandle> descriptors;
            std::set<QPDFObjGen> seenDescs;
            for (auto const& obj : objects) {
                if (!font5_is_font_dict(obj)) { continue; }
                if (canonicalByObjGen.count(obj.getObjGen())) { continue; }
                QPDFObjectHandle subtype = obj.getKey("/Subtype");
                if (subtype.isName() && subtype.getName() == "/Type3") { continue; }
                QPDFObjectHandle desc = font5_descriptor_of(obj);
                if (!desc.isDictionary()) { continue; }
                if (desc.isIndirect() && !seenDescs.insert(desc.getObjGen()).second) {
                    continue;
                }
                descriptors.push_back(desc);
                for (char const* fk : { "/FontFile", "/FontFile2", "/FontFile3" }) {
                    QPDFObjectHandle file = desc.getKey(fk);
                    if (!file.isStream() || !file.isIndirect()) { continue; }
                    QPDFObjGen fog = file.getObjGen();
                    auto fit = fileRedirect.find(fog);
                    if (fit != fileRedirect.end()) {
                        desc.replaceKey(fk, fit->second);
                        continue;
                    }
                    dedup_stream_fingerprint fp = dedup_fingerprint_stream(file, true);
                    if (!fp.valid) { continue; }
                    QPDFObjectHandle fdict = file.getDict();
                    std::string fkey = std::string(fk) + "|"
                        + (fp.decoded ? "D|" : "R|" + fp.filterPart + "|")
                        + fp.hash + "|";
                    if (!dedup_stream_dict_part(fdict, fkey, true)) { continue; }
                    auto cit = canonFontFile.find(fkey);
                    if (cit == canonFontFile.end()) {
                        canonFontFile.emplace(fkey, std::make_pair(file, fp.rawSize));
                    } else if (cit->second.first.getObjGen() != fog) {
                        desc.replaceKey(fk, cit->second.first);
                        fileRedirect.emplace(fog, cit->second.first);
                        if (countedOrphanedFiles.insert(fog).second) {
                            savedBytes += fp.rawSize;
                        }
                    }
                }
            }
            // Danach identische indirekte /FontDescriptor-Dicts teilen.
            std::map<std::string, QPDFObjectHandle> canonDesc;
            std::map<QPDFObjGen, QPDFObjectHandle> descRedirect;
            for (auto const& desc : descriptors) {
                if (!desc.isIndirect()) { continue; }
                std::string dkey;
                if (!font5_serial(desc, dkey, 0)) { continue; }
                auto dit = canonDesc.find(dkey);
                if (dit == canonDesc.end()) {
                    canonDesc.emplace(dkey, desc);
                } else if (dit->second.getObjGen() != desc.getObjGen()) {
                    descRedirect[desc.getObjGen()] = dit->second;
                }
            }
            if (!descRedirect.empty()) {
                for (auto const& obj : objects) {
                    dedup_redirect(obj, descRedirect, 0, true);
                }
                dedup_redirect(doc->qpdf.getTrailer(), descRedirect, 0, true);
            }
        }

        // --- 2. Erreichbarkeit + Tf-Benutzung -------------------------------
        font5_walk w;

        // /AcroForm/DR: Feld-DA-Strings nutzen diese Fonts ohne Seitenevent –
        // sie bleiben grundsätzlich stehen.
        QPDFObjectHandle root = doc->qpdf.getRoot();
        QPDFObjectHandle acro = root.getKey("/AcroForm");
        if (acro.isDictionary()) {
            QPDFObjectHandle dr = acro.getKey("/DR");
            if (dr.isDictionary()) {
                QPDFObjectHandle fm = dr.getKey("/Font");
                if (fm.isDictionary()) {
                    std::set<std::string> const keys = fm.getKeys();
                    for (auto const& name : keys) {
                        QPDFObjectHandle value = fm.getKey(name);
                        if (value.isIndirect()) {
                            w.protectedFonts.insert(value.getObjGen());
                        }
                    }
                }
            }
        }

        // Seiten: Contents (inkl. Vererbung), Annotations-Appearances.
        std::vector<QPDFPageObjectHelper> pages =
            QPDFPageDocumentHelper(doc->qpdf).getAllPages();
        for (auto const& ph : pages) {
            QPDFObjectHandle page = ph.getObjectHandle();
            QPDFObjectHandle resources = font5_inherited_resources(page);
            if (!resources.isNull() && !resources.isDictionary()) {
                resources = QPDFObjectHandle::newNull();
            }
            font5_walk_consumer(font5_page_contents(page), resources, w, 0,
                                nullptr, nullptr);

            QPDFObjectHandle annots = page.getKey("/Annots");
            if (!annots.isArray()) { continue; }
            for (auto const& annot : annots.getArrayAsVector()) {
                if (!annot.isDictionary()) { continue; }
                QPDFObjectHandle ap = annot.getKey("/AP");
                if (!ap.isDictionary()) { continue; }
                for (char const* key : { "/N", "/D", "/R" }) {
                    QPDFObjectHandle appearance = ap.getKey(key);
                    std::vector<QPDFObjectHandle> streams;
                    if (appearance.isStream()) {
                        streams.push_back(appearance);
                    } else if (appearance.isArray()) {
                        for (auto const& item : appearance.getArrayAsVector()) {
                            if (item.isStream()) { streams.push_back(item); }
                        }
                    }
                    for (auto const& stream : streams) {
                        QPDFObjectHandle own = dict_of(stream).getKey("/Resources");
                        if (!own.isNull() && !own.isDictionary()) {
                            own = QPDFObjectHandle::newNull();
                        }
                        if (own.isNull()) { own = resources; }
                        std::vector<QPDFObjectHandle> one = { stream };
                        font5_walk_consumer(one, own, w, 1, nullptr, nullptr);
                    }
                }
            }
        }

        // Type3-CharProcs: ihre Tf-Namen belegen die Ressourcen DES TYPE3.
        while (!w.type3Queue.empty()) {
            QPDFObjectHandle t3 = w.type3Queue.back();
            w.type3Queue.pop_back();
            QPDFObjectHandle res = t3.getKey("/Resources");
            if (!res.isNull() && !res.isDictionary()) { res = QPDFObjectHandle::newNull(); }
            std::vector<QPDFObjectHandle> charProcs;
            QPDFObjectHandle cp = t3.getKey("/CharProcs");
            if (cp.isDictionary()) {
                std::set<std::string> const keys = cp.getKeys();
                for (auto const& name : keys) {
                    QPDFObjectHandle proc = cp.getKey(name);
                    if (proc.isStream()) { charProcs.push_back(proc); }
                }
            }
            font5_walk_consumer(charProcs, res, w, 1, nullptr, nullptr);
        }

        // --- 3. GC: unbenutzte Einträge aus den Font-Maps tragen ------------
        int removedEntries = 0;
        for (auto& entry : w.buckets) {
            font5_bucket& bucket = entry.second;
            if (!bucket.allScanned) { continue; }
            for (auto& fontMap : bucket.maps) {
                if (!fontMap.isDictionary()) { continue; }
                // Benannte Kopie der Schlüssel: removeKey während des Laufs
                // (Muster wie im Document-Dedup).
                std::set<std::string> const keys = fontMap.getKeys();
                for (auto const& name : keys) {
                    if (bucket.usedNames.count(name)) { continue; }
                    QPDFObjectHandle value = fontMap.getKey(name);
                    if (!value.isIndirect()) {
                        // Nur Referenzen werden beräumt – direkte Dicts
                        // bleiben (konservativ).
                        continue;
                    }
                    QPDFObjGen og = value.getObjGen();
                    if (w.protectedFonts.count(og)) { continue; }
                    if (!font5_is_font_dict(value)) { continue; }
                    QPDFObjectHandle subtype = value.getKey("/Subtype");
                    if (subtype.isName() && subtype.getName() == "/Type3") {
                        continue;
                    }
                    fontMap.removeKey(name);
                    ++removedEntries;
                    auto binding = w.bindings.find(og);
                    if (binding != w.bindings.end()
                        && --(binding->second) == 0) {
                        // Erst wenn ALLE Referenzierungen entfernt sind, ist
                        // das Programm wirklich verwaist.
                        auto fileOg = fileByFontDict.find(og);
                        if (fileOg != fileByFontDict.end()
                            && countedOrphanedFiles.insert(fileOg->second).second) {
                            auto size = fileRawSizeByOg.find(fileOg->second);
                            if (size != fileRawSizeByOg.end()) {
                                savedBytes += size->second;
                            }
                        }
                    }
                }
            }
        }

        if (stats) {
            stats->unused_fonts_removed = removedEntries;
            stats->estimated_bytes_saved = savedBytes;
        }
        return PDFCORE_OK;
    } catch (const QPDFExc&) {
        return PDFCORE_ERR_CHECK_FAILED;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

// ============================================================================
// Phase 5b (Roadmap) – Font-Subsetting über HarfBuzz hb-subset.
//
// Der Pass schreibt Fontprogramme neu und ist damit der riskanteste Eingriff
// der Pipeline. Alles folgt einer Whitelist: Nur Simple-TrueType-Fonts mit
// /FontFile2 und sauber auflösbarem Code→Unicode-Pfad sowie Type0-Fonts mit
// Identity-H/V, CIDFontType2-Nachfolger und /CIDToGIDMap Identity werden
// subsettet. Codes, /Encoding//Differences und /ToUnicode bleiben unverändert
// – nur die Glyphen im Programm verschwinden; /Widths bzw. /W werden auf die
// benutzten Codes eingedampft, FontFile2 ersetzt (/Length1 neu).
//
// Benutzung wird aus dem Content ermittelt (Tf-Kontext mit q/Q-Stack,
// Strings von Tj/TJ/'/"): Simple-Fonts sammeln Byte-Codes, Identity-H
// 2-Byte-CIDs (= GIDs). Unscanbarer Content, fehlende Benutzung oder
// unauflösbare Encodings führen dazu, dass der Font KOMPLETT bleibt.
//
// Subset-Konfiguration (dokumentierte Defaults von hb-subset 11.x): Hints
// bleiben (kein NO_HINTING), GSUB/GPOS/GDEF bleiben und werden auf die
// Default-Feature-Menge gekürzt (rvrn ccmp liga locl mark mkmk rlig frac
// numr dnom calt clig curs kern rclt valt vert vkrn vpal vrt2 ltra ltrm
// rtla rtlm rand jalt chws vchw halt vhal …), glyphtreue GIDs durch
// RETAIN_GIDS im CID-Fall, keine Namens-/CFF-Sonderbehandlung, recognized
// Layout-/AAT-Exotik (morx mort kerx kern JSTF DSIG EBDT EBLC EBSC SVG
// PCLT LTSH Graphite) fällt nach hb-Default weg – für PDF-Textfonts ohne
// Wirkung. retain-gids ist im Simple-Fall aus (kleiner), im Identity-H-Fall
// an (Pflicht: CID==GID).
// ============================================================================

namespace {

// --- Code→Unicode-Auflösung (Annex D / AGL) ---------------------------------

/// WinAnsiEncoding: Code → Unicode, 0 = im Encoding nicht belegt.
/// 0x20–0x7E und 0xA0–0xFF decken sich mit ASCII/Latin-1, 0x80–0x9F sind
/// die cp1252-Spezialitäten, 0x81/0x8D/0x8F/0x90/0x9D sind unbesetzt.
uint32_t font6_winansi_unicode(unsigned char code)
{
    if (code >= 0x20 && code <= 0x7E) { return code; }
    if (code >= 0xA0) { return code; }
    switch (code) {
    case 0x80: return 0x20AC; case 0x82: return 0x201A;
    case 0x83: return 0x0192; case 0x84: return 0x201E;
    case 0x85: return 0x2026; case 0x86: return 0x2020;
    case 0x87: return 0x2021; case 0x88: return 0x02C6;
    case 0x89: return 0x2030; case 0x8A: return 0x0160;
    case 0x8B: return 0x2039; case 0x8C: return 0x0152;
    case 0x8E: return 0x017D; case 0x91: return 0x2018;
    case 0x92: return 0x2019; case 0x93: return 0x201C;
    case 0x94: return 0x201D; case 0x95: return 0x2022;
    case 0x96: return 0x2013; case 0x97: return 0x2014;
    case 0x98: return 0x02DC; case 0x99: return 0x2122;
    case 0x9A: return 0x0161; case 0x9B: return 0x203A;
    case 0x9C: return 0x0153; case 0x9E: return 0x017E;
    case 0x9F: return 0x0178; default: return 0;
    }
}

/// AGL-empfohlene Glyphennamen → Unicode (Kompakttabelle: ASCII-Punktion,
/// Latin-1-Buchstaben, gebräuchliche Interpunktions-/Symboleinträge).
/// Namen außerhalb der Tabelle lassen den Font konservativ ganz bleiben.
struct font6_name_entry { char const* name; uint32_t unicode; };

uint32_t font6_agl_lookup(std::string const& name)
{
    static font6_name_entry const table[] = {
        {"space", 0x0020}, {"nbspace", 0x00A0}, {"exclam", 0x0021},
        {"quotedbl", 0x0022}, {"numbersign", 0x0023}, {"dollar", 0x0024},
        {"percent", 0x0025}, {"ampersand", 0x0026}, {"quotesingle", 0x0027},
        {"quoteright", 0x2019}, {"parenleft", 0x0028}, {"parenright", 0x0029},
        {"asterisk", 0x002A}, {"plus", 0x002B}, {"comma", 0x002C},
        {"hyphen", 0x002D}, {"period", 0x002E}, {"slash", 0x002F},
        {"colon", 0x003A}, {"semicolon", 0x003B}, {"less", 0x003C},
        {"equal", 0x003D}, {"greater", 0x003E}, {"question", 0x003F},
        {"at", 0x0040}, {"bracketleft", 0x005B}, {"backslash", 0x005C},
        {"bracketright", 0x005D}, {"asciicircum", 0x005E},
        {"underscore", 0x005F}, {"grave", 0x0060}, {"quoteleft", 0x2018},
        {"braceleft", 0x007B}, {"bar", 0x007C}, {"braceright", 0x007D},
        {"asciitilde", 0x007E},
        {"Agrave", 0x00C0}, {"Aacute", 0x00C1}, {"Acircumflex", 0x00C2},
        {"Atilde", 0x00C3}, {"Adieresis", 0x00C4}, {"Aring", 0x00C5},
        {"AE", 0x00C6}, {"Ccedilla", 0x00C7}, {"Egrave", 0x00C8},
        {"Eacute", 0x00C9}, {"Ecircumflex", 0x00CA}, {"Edieresis", 0x00CB},
        {"Igrave", 0x00CC}, {"Iacute", 0x00CD}, {"Icircumflex", 0x00CE},
        {"Idieresis", 0x00CF}, {"Eth", 0x00D0}, {"Ntilde", 0x00D1},
        {"Ograve", 0x00D2}, {"Oacute", 0x00D3}, {"Ocircumflex", 0x00D4},
        {"Otilde", 0x00D5}, {"Odieresis", 0x00D6}, {"Oslash", 0x00D8},
        {"Ugrave", 0x00D9}, {"Uacute", 0x00DA}, {"Ucircumflex", 0x00DB},
        {"Udieresis", 0x00DC}, {"Yacute", 0x00DD}, {"Thorn", 0x00DE},
        {"germandbls", 0x00DF}, {"agrave", 0x00E0}, {"aacute", 0x00E1},
        {"acircumflex", 0x00E2}, {"atilde", 0x00E3}, {"adieresis", 0x00E4},
        {"aring", 0x00E5}, {"ae", 0x00E6}, {"ccedilla", 0x00E7},
        {"egrave", 0x00E8}, {"eacute", 0x00E9}, {"ecircumflex", 0x00EA},
        {"edieresis", 0x00EB}, {"igrave", 0x00EC}, {"iacute", 0x00ED},
        {"icircumflex", 0x00EE}, {"idieresis", 0x00EF}, {"eth", 0x00F0},
        {"ntilde", 0x00F1}, {"ograve", 0x00F2}, {"oacute", 0x00F3},
        {"ocircumflex", 0x00F4}, {"otilde", 0x00F5}, {"odieresis", 0x00F6},
        {"oslash", 0x00F8}, {"ugrave", 0x00F9}, {"uacute", 0x00FA},
        {"ucircumflex", 0x00FB}, {"udieresis", 0x00FC}, {"yacute", 0x00FD},
        {"thorn", 0x00FE}, {"ydieresis", 0x00FF},
        {"Scaron", 0x0160}, {"scaron", 0x0161}, {"Zcaron", 0x017D},
        {"zcaron", 0x017E}, {"florin", 0x0192}, {"OE", 0x0152}, {"oe", 0x0153},
        {"endash", 0x2013}, {"emdash", 0x2014}, {"quotedblleft", 0x201C},
        {"quotedblright", 0x201D}, {"bullet", 0x2022}, {"ellipsis", 0x2026},
        {"perthousand", 0x2030}, {"guillemotleft", 0x00AB},
        {"guillemotright", 0x00BB}, {"guilsinglleft", 0x2039},
        {"guilsinglright", 0x203A}, {"trademark", 0x2122},
        {"copyright", 0x00A9}, {"registered", 0x00AE}, {"degree", 0x00B0},
        {"plusminus", 0x00B1}, {"multiply", 0x00D7}, {"divide", 0x00F7},
        {"onesuperior", 0x00B9}, {"twosuperior", 0x00B2},
        {"threesuperior", 0x00B3}, {"onequarter", 0x00BC},
        {"onehalf", 0x00BD}, {"threequarters", 0x00BE},
        {"brokenbar", 0x00A6}, {"section", 0x00A7}, {"dieresis", 0x00A8},
        {"ordfeminine", 0x00AA},
        {"logicalnot", 0x00AC}, {"registeredserif", 0x00AE},
        {"macron", 0x00AF}, {"cent", 0x00A2}, {"sterling", 0x00A3},
        {"currency", 0x00A4}, {"yen", 0x00A5}, {"ordmasculine", 0x00BA},
        {"acute", 0x00B4}, {"mu", 0x00B5}, {"paragraph", 0x00B6},
        {"periodcentered", 0x00B7}, {"cedilla", 0x00B8},
        {"superscriptone", 0x00B9},
        {"superscripttwo", 0x00B2}, {"superscriptthree", 0x00B3},
        {"fi", 0xFB01}, {"fl", 0xFB02}, {"euro", 0x20AC},
        {"dotaccent", 0x02D9}, {"ring", 0x02DA}, {"circumflex", 0x02C6},
        {"caron", 0x02C7}, {"breve", 0x02D8}, {"tilde", 0x02DC},
        {"Lslash", 0x0141}, {"lslash", 0x0142}, {"Sacute", 0x015A},
        {"sacute", 0x015B}, {"Zacute", 0x0179}, {"zacute", 0x017A},
        {"Zdotaccent", 0x017B}, {"zdotaccent", 0x017C},
    };
    static std::map<std::string, uint32_t> const lookup = [] {
        std::map<std::string, uint32_t> m;
        for (auto const& e : table) { m[e.name] = e.unicode; }
        // A-Z a-z sind der Buchstabe selbst, Ziffern die AGL-Namen.
        for (unsigned c = 'A'; c <= 'Z'; ++c) { m[std::string(1, char(c))] = c; }
        for (unsigned c = 'a'; c <= 'z'; ++c) { m[std::string(1, char(c))] = c; }
        char const* digits[] = {"zero", "one", "two", "three", "four",
                                "five", "six", "seven", "eight", "nine"};
        for (int d = 0; d < 10; ++d) { m[digits[d]] = (uint32_t)('0' + d); }
        return m;
    }();
    auto it = lookup.find(name);
    return it == lookup.end() ? 0 : it->second;
}

/// AGL-Name auflösen: /uniXXXX und /uXXXX[XX] nach AGL-Spezifikation,
/// sonst Kompakttabelle. 0 = unauflösbar.
uint32_t font6_agl_unicode(std::string const& rawName)
{
    std::string name = rawName;
    if (!name.empty() && name.front() == '/') { name.erase(name.begin()); }
    if (name.empty()) { return 0; }
    auto hex_run = [&](size_t begin, size_t end, uint32_t& v) -> bool {
        v = 0;
        for (size_t i = begin; i < end; ++i) {
            char c = name[i];
            v <<= 4;
            if (c >= '0' && c <= '9') { v |= (uint32_t)(c - '0'); }
            else if (c >= 'A' && c <= 'F') { v |= (uint32_t)(c - 'A' + 10); }
            else if (c >= 'a' && c <= 'f') { v |= (uint32_t)(c - 'a' + 10); }
            else { return false; }
        }
        return true;
    };
    if (name.size() == 8 && name.compare(0, 3, "uni") == 0) {
        uint32_t v = 0;
        if (hex_run(3, 7, v) && v > 0) { return v; }
    }
    if (name.size() >= 5 && name.size() <= 7 && name.compare(0, 1, "u") == 0) {
        uint32_t v = 0;
        if (hex_run(1, name.size(), v) && v > 0 && v <= 0x10FFFF) { return v; }
    }
    return font6_agl_lookup(name);
}

// --- ToUnicode-CMap (bfchar/bfrange) ----------------------------------------

bool font6_hex_nibble(char c, unsigned& v)
{
    if (c >= '0' && c <= '9') { v = (unsigned)(c - '0'); return true; }
    if (c >= 'A' && c <= 'F') { v = (unsigned)(c - 'A' + 10); return true; }
    if (c >= 'a' && c <= 'f') { v = (unsigned)(c - 'a' + 10); return true; }
    return false;
}

/// UTF-16BE-Hexstring → Codepoints (Surrogatpaare kombiniert). Liefert den
/// ERSTEN Codepoint – Ligatur-Mehrzeicheneinträge fallen auf das Hauptzeichen
/// zusammen, was die Glyphenauswahl über cmap konservativ annähert.
uint32_t font6_utf16be_first(std::string const& hex)
{
    std::vector<unsigned> values;
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        unsigned hi = 0, lo = 0;
        if (!font6_hex_nibble(hex[i], hi) || !font6_hex_nibble(hex[i + 1], lo)) {
            return 0;
        }
        values.push_back((hi << 4) | lo);
    }
    if (values.empty()) { return 0; }
    if (values[0] >= 0xD800 && values[0] <= 0xDBFF && values.size() >= 2
        && values[1] >= 0xDC00 && values[1] <= 0xDFFF) {
        return 0x10000u + ((values[0] - 0xD800u) << 10) + (values[1] - 0xDC00u);
    }
    return values[0];
}

/// ToUnicode-CMap → Code→Unicode (nur 1-Byte-Codes; Simple-Fonts).
/// bfchar-Paare und bfrange (fortlaufende und Array-Form) werden gelesen;
/// alles andere im CMap-Body (Namen, dictionaries, Kommentare) wird
/// übersprungen. Mehrdeutige oder überlange Einträge fallen weg.
std::map<unsigned, uint32_t> font6_parse_tounicode(std::string const& b)
{
    std::map<unsigned, uint32_t> out;
    size_t i = 0;
    size_t const n = b.size();
    enum { none, bfchar, bfrange } mode = none;
    std::vector<std::string> hexes;      // laufende Eintragssammlung
    std::vector<std::string> arrayHexes; // bfrange-Array-Form
    bool inArray = false;

    auto first_codepoint = [&](std::string const& hex) -> uint32_t {
        return font6_utf16be_first(hex);
    };
    auto hex_byte = [&](std::string const& hex, unsigned& value) -> bool {
        if (hex.size() != 2) { return false; }
        unsigned hi = 0, lo = 0;
        if (!font6_hex_nibble(hex[0], hi) || !font6_hex_nibble(hex[1], lo)) {
            return false;
        }
        value = (hi << 4) | lo;
        return true;
    };
    auto interpret_bfchar = [&]() {
        for (size_t p = 0; p + 1 < hexes.size(); p += 2) {
            unsigned code = 0;
            if (hex_byte(hexes[p], code)) {
                uint32_t u = first_codepoint(hexes[p + 1]);
                if (u != 0) { out.emplace(code, u); }
            }
        }
    };
    auto interpret_bfrange_sequential = [&]() {
        if (hexes.size() < 3) { return; }
        unsigned lo = 0, hi = 0;
        if (!hex_byte(hexes[0], lo) || !hex_byte(hexes[1], hi)) { return; }
        if (hi < lo || hi - lo > 65535) { return; }
        uint32_t start = first_codepoint(hexes[2]);
        if (start == 0) { return; }
        for (unsigned code = lo; code <= hi; ++code) {
            out.emplace(code, start + (code - lo));
        }
    };
    auto interpret_bfrange_array = [&]() {
        if (hexes.size() < 2) { return; }
        unsigned lo = 0, hi = 0;
        if (!hex_byte(hexes[0], lo) || !hex_byte(hexes[1], hi)) { return; }
        if (hi < lo) { return; }
        for (size_t k = 0; k < arrayHexes.size() && lo + k <= hi; ++k) {
            uint32_t u = first_codepoint(arrayHexes[k]);
            if (u != 0) { out.emplace(lo + (unsigned)k, u); }
        }
    };
    auto reset_entry = [&]() {
        hexes.clear(); arrayHexes.clear(); inArray = false;
    };

    while (i < n) {
        // Masterplan D5 (Fuzz-Fund hang-2724): DIESELBE Leerraum-Definition wie
        // beim Wortlesen unten (isspace + NUL). Vorher fehlte hier der
        // vertikale Tab – das Wortlesen stoppte an ihm, ohne vorzurücken.
        while (i < n && (isspace(static_cast<unsigned char>(b[i])) || b[i] == 0)) { ++i; }
        if (i >= n) { break; }
        char c = b[i];
        if (c == '%') {
            while (i < n && b[i] != '\n' && b[i] != '\r') { ++i; }
            continue;
        }
        if (c == '/') {
            // Name überspringen (z. B. /CIDInit) – ihn zu lesen brächte nichts.
            ++i;
            while (i < n && !isspace(static_cast<unsigned char>(b[i]))
                   && b[i] != '<' && b[i] != '>' && b[i] != '['
                   && b[i] != ']' && b[i] != '/' && b[i] != '%') { ++i; }
            continue;
        }
        if (c == '<') {
            std::string hex;
            ++i;
            while (i < n && b[i] != '>') { hex += b[i]; ++i; }
            if (i < n) { ++i; }
            if (mode != none && !inArray) {
                // Fortlaufende bfrange-Form: mit dem vierten Hexstring beginnt
                // ein neuer Eintrag – den vorigen zuerst auswerten.
                if (mode == bfrange && hexes.size() == 3) {
                    interpret_bfrange_sequential();
                    reset_entry();
                }
                hexes.push_back(std::move(hex));
            } else if (mode != none && inArray) {
                arrayHexes.push_back(std::move(hex));
            }
            continue;
        }
        if (c == '[') {
            ++i;
            if (mode == bfrange && hexes.size() == 2) {
                inArray = true; arrayHexes.clear();
            } else {
                reset_entry();
            }
            continue;
        }
        if (c == ']') {
            ++i;
            if (mode == bfrange && inArray) {
                interpret_bfrange_array();
                reset_entry();
            }
            continue;
        }
        if (c == '>') { ++i; continue; }
        // Wort (Keyword) lesen
        size_t start = i;
        while (i < n && !isspace(static_cast<unsigned char>(b[i]))
               && b[i] != '/' && b[i] != '<' && b[i] != '>' && b[i] != '['
               && b[i] != ']' && b[i] != '%') { ++i; }
        // Fortschritt garantiert: ein Zeichen, das weder Leerraum noch Token
        // ist, wird übersprungen statt die Schleife anzuhalten.
        if (i == start) { ++i; continue; }
        std::string word = b.substr(start, i - start);
        if (word == "beginbfchar") { mode = bfchar; reset_entry(); }
        else if (word == "endbfchar") {
            if (mode == bfchar) { interpret_bfchar(); }
            mode = none; reset_entry();
        }
        else if (word == "beginbfrange") { mode = bfrange; reset_entry(); }
        else if (word == "endbfrange") {
            if (mode == bfrange) { interpret_bfrange_sequential(); }
            mode = none; reset_entry();
        }
        else if (mode == bfrange && !inArray && hexes.size() == 3) {
            // Drittes Element war kein Hexstring/Array: fortlaufende Form
            // ist komplett, bevor das nächste <lo> beginnt.
            interpret_bfrange_sequential();
            reset_entry();
        }
    }
    return out;
}

// --- Benutzung aus Content ermitteln ----------------------------------------

/// Benutzung gesamt: Codes/CIDs je Font-Dict-Objekt plus Fonts, deren
/// Content nicht vollständig scanbar war (diese bleiben komplett stehen).
/// V2-8 (§14.4): `pages` hält je Font-Dict die Seiten, von denen aus der
/// Content den Font erreicht (Seiten-, Form- und Annotation-Walk) – Basis
/// der Render-Stichprobe im selektiven Subsetting. Fonts ohne Seitentreffer
/// (z. B. nur über Type3-CharProcs benutzt) tragen eine leere Menge.
struct font6_usage {
    std::map<QPDFObjGen, std::set<unsigned>> codes;
    std::set<QPDFObjGen> unscannable;
    std::map<QPDFObjGen, std::set<int>> pages;
    bool complete = true; // any ambiguous consumer disables all subsetting
    /// Memoisierung bereits gescannter Form-XObjects (formOg, resOg) → darin
    /// referenzierte Font-ObjGens (spart 168× Redekodierung identischer Formen).
    std::map<std::pair<QPDFObjGen, QPDFObjGen>, std::set<QPDFObjGen>> visitedForms;
    std::set<QPDFObjGen> visitedFormStreams;
};

/// Rohe String-Bytes je Font-Typ interpretieren: Simple = Byte je Code,
/// Type0/Identity = 2-Byte-Wörter (CID == GID; hängendes Byte entfällt).
void font6_codes_from_bytes(std::string const& raw, bool cid,
                            std::set<unsigned>& out)
{
    if (!cid) {
        for (char c : raw) { out.insert((unsigned)(unsigned char)c); }
        return;
    }
    for (size_t i = 0; i + 1 < raw.size(); i += 2) {
        out.insert(((unsigned)(unsigned char)raw[i] << 8)
                   | (unsigned)(unsigned char)raw[i + 1]);
    }
}

/// Benutzung EINES Content-Verbrauchers: Tf-Namen → rohe String-Bytes.
/// `unbound` nimmt Strings ohne aktiven Font auf (der Aufrufer bucht sie
/// auf alle Fonts seiner Map – überprotektiv, nie zu wenig).
struct font6_consumer_usage {
    std::map<std::string, std::string> byName;
    std::string unbound;
};

/// Literal-String ab '(' lesen (Verschachtelung, Escapes, Oktal).
void font6_read_literal(std::string const& b, size_t& i, size_t n,
                        std::string& out)
{
    ++i;   // '('
    int depth = 1;
    while (i < n && depth > 0) {
        char c = b[i];
        if (c == '\\') {
            ++i;
            if (i >= n) { break; }
            char e = b[i];
            switch (e) {
            case 'n': out += '\n'; ++i; break;
            case 'r': out += '\r'; ++i; break;
            case 't': out += '\t'; ++i; break;
            case 'b': out += '\b'; ++i; break;
            case 'f': out += '\f'; ++i; break;
            case '(': case ')': case '\\': out += e; ++i; break;
            case '\r': ++i; if (i < n && b[i] == '\n') { ++i; } break;
            case '\n': ++i; break;
            default:
                if (e >= '0' && e <= '7') {
                    int v = 0; int digits = 0;
                    while (i < n && digits < 3 && b[i] >= '0' && b[i] <= '7') {
                        v = v * 8 + (b[i] - '0');
                        ++i;
                        ++digits;
                    }
                    out += static_cast<char>(v);
                } else {
                    out += e;
                    ++i;
                }
                break;
            }
            continue;
        }
        if (c == '(') { ++depth; }
        else if (c == ')') {
            --depth;
            ++i;
            if (depth == 0) { break; }
            out += c;
            continue;
        }
        out += c;
        ++i;
    }
}

// Vorwärtsdeklaration – Do-Rekursion über Form-XObjects.
// `page` trägt den 0-basierten Seitenindex des Walks (-1 ohne Seitenkontext,
// z. B. Type3-CharProcs) – V2-8 (§14.4) Render-Stichprobe.
bool font6_walk_consumer(std::vector<QPDFObjectHandle> const& contents,
                         QPDFObjectHandle const& resources,
                         font6_usage& usage, int depth, int page = -1);

/// Tokenisiert Content-Bytes: Strings sammeln, Tf-Kontext mit q/Q-Stack
/// (Textzustand ist Grafikzustand), Textanzeige-Operatoren buchen die
/// Strings auf den aktiven Font, Do löst Form-XObjects rekursiv auf.
///
/// N14 (D2): Inline-Bilder (`BI … ID <binär> EI`) werden übersprungen wie in
/// den übrigen Scannern. Vorher las dieser Scanner die Binärdaten als
/// Literal-Strings – ein offenes „(" verschluckte die Textoperatoren
/// dahinter, deren Glyphen fehlten dann im Subset. Rückgabe false: ein
/// Inline-Bild ließ sich nicht sicher überspringen; der Aufrufer behandelt
/// den Verbraucher dann als unscanbar (Fonts bleiben vollständig).
bool font6_scan_tokens(std::string const& bytes,
                       QPDFObjectHandle const& resources,
                       font6_consumer_usage& out, font6_usage& usage,
                       int depth, int page)
{
    size_t i = 0;
    size_t const n = bytes.size();
    std::string lastName;
    std::vector<std::string> fontStack;   // q/Q – Tf ist Grafikzustand
    std::string currentFont;
    std::vector<std::string> pending;

    auto flush = [&]() {
        if (pending.empty()) { return; }
        std::string& sink = currentFont.empty()
            ? out.unbound : out.byName[currentFont];
        for (auto const& s : pending) { sink += s; }
        pending.clear();
    };
    auto clearPending = [&]() { pending.clear(); };

    while (i < n) {
        unsigned char ch = static_cast<unsigned char>(bytes[i]);
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f'
            || ch == 0) {
            ++i;
            continue;
        }
        if (ch == '%') {
            while (i < n && bytes[i] != '\n' && bytes[i] != '\r') { ++i; }
            continue;
        }
        if (ch == '/') {
            size_t start = ++i;
            while (i < n) {
                unsigned char c = static_cast<unsigned char>(bytes[i]);
                bool delim = (c == ' ' || c == '\t' || c == '\n' || c == '\r'
                    || c == '\f' || c == 0 || c == '/' || c == '(' || c == ')'
                    || c == '<' || c == '>' || c == '[' || c == ']' || c == '{'
                    || c == '}' || c == '%');
                if (delim) { break; }
                ++i;
            }
            lastName = pdf_name_decode(bytes.substr(start, i - start));
            continue;
        }
        if (ch == '(') {
            std::string s;
            font6_read_literal(bytes, i, n, s);
            pending.push_back(std::move(s));
            continue;
        }
        if (ch == '<') {
            if (i + 1 < n && bytes[i + 1] == '<') {
                // Dict – nie Operand eines Textanzeige-Operators.
                int dictDepth = 1;
                i += 2;
                while (i < n && dictDepth > 0) {
                    if (bytes[i] == '<' && i + 1 < n && bytes[i + 1] == '<') {
                        ++dictDepth; i += 2;
                    } else if (bytes[i] == '>' && i + 1 < n
                               && bytes[i + 1] == '>') {
                        --dictDepth; i += 2;
                    } else { ++i; }
                }
                clearPending();
                continue;
            }
            std::string hex;
            ++i;
            while (i < n && bytes[i] != '>') {
                unsigned char hc = static_cast<unsigned char>(bytes[i]);
                if (!(hc == ' ' || hc == '\t' || hc == '\n' || hc == '\r'
                      || hc == '\f' || hc == 0)) {
                    hex += bytes[i];
                }
                ++i;
            }
            if (i >= n) { return false; }
            ++i;
            // PDF 32000-1 §7.3.4.3: Whitespace ignorieren, ungerade Nibble-Zahl
            // mit angehängter 0 auffüllen.
            std::string raw;
            for (size_t k = 0; k < hex.size(); k += 2) {
                unsigned hi = 0, lo = 0;
                if (!font6_hex_nibble(hex[k], hi)) { return false; }
                if (k + 1 < hex.size()) {
                    if (!font6_hex_nibble(hex[k + 1], lo)) { return false; }
                }
                raw += static_cast<char>((hi << 4) | lo);
            }
            pending.push_back(std::move(raw));
            continue;
        }
        if (ch == '>' || ch == '[' || ch == ']' || ch == '{' || ch == '}') {
            ++i;
            continue;
        }
        if ((ch >= '0' && ch <= '9') || ch == '+' || ch == '-' || ch == '.') {
            while (i < n) {
                char c = bytes[i];
                if ((c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.'
                    || c == 'e' || c == 'E') {
                    ++i;
                } else {
                    break;
                }
            }
            continue;
        }
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')
            || ch == '\'' || ch == '"' || ch == '*') {
            size_t start = i;
            while (i < n) {
                char c = bytes[i];
                bool tokenChar = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
                    || (c >= '0' && c <= '9') || c == '*' || c == '\''
                    || c == '"' || static_cast<unsigned char>(c) >= 128;
                if (!tokenChar) { break; }
                ++i;
            }
            std::string op = bytes.substr(start, i - start);
            if (op == "BI") {
                clearPending();
                if (!pdfcore_skip_inline_image(bytes, i)) { return false; }
                lastName.clear();
                continue;
            }
            if (op == "Tj" || op == "TJ" || op == "'" || op == "\"") {
                flush();
            } else if (op == "Tf") {
                clearPending();
                currentFont = lastName;
            } else if (op == "q") {
                clearPending();
                fontStack.push_back(currentFont);
            } else if (op == "Q") {
                clearPending();
                if (!fontStack.empty()) {
                    currentFont = fontStack.back();
                    fontStack.pop_back();
                }
            } else if (op == "gs" && !lastName.empty()) {
                clearPending();
                auto ext = resources.isDictionary() ? resources.getKey("/ExtGState")
                                                     : QPDFObjectHandle::newNull();
                auto state = ext.isDictionary() ? ext.getKey("/" + lastName)
                                                : QPDFObjectHandle::newNull();
                if (state.isDictionary() && state.hasKey("/Font")) {
                    usage.complete = false;
                }
            } else if (op == "Do" && !lastName.empty()) {
                clearPending();
                if (depth >= 16) { usage.complete = false; }
                if (depth < 16 && !resources.isNull()
                    && resources.isDictionary()) {
                    QPDFObjectHandle xobjects = resources.getKey("/XObject");
                    if (xobjects.isDictionary()) {
                        QPDFObjectHandle form = xobjects.getKey("/" + lastName);
                        if (form.isStream()) {
                            QPDFObjectHandle subtype = dict_of(form).getKey("/Subtype");
                            if (subtype.isName()
                                && subtype.getName() == "/Form") {
                                QPDFObjectHandle own = dict_of(form).getKey("/Resources");
                                if (own.isNull() || !own.isDictionary()) {
                                    own = resources;   // Namensraum erben
                                }
                                QPDFObjGen formOg = form.isIndirect()
                                    ? form.getObjGen() : QPDFObjGen(0, 0);
                                QPDFObjGen resOg = own.isIndirect()
                                    ? own.getObjGen() : QPDFObjGen(0, 0);
                                if (form.isIndirect()) {
                                    usage.visitedFormStreams.insert(formOg);
                                }
                                auto visitKey = std::make_pair(formOg, resOg);
                                auto vit = form.isIndirect() && own.isIndirect()
                                    ? usage.visitedForms.find(visitKey)
                                    : usage.visitedForms.end();
                                if (vit != usage.visitedForms.end()) {
                                    if (page >= 0) {
                                        for (auto const& fog : vit->second) {
                                            usage.pages[fog].insert(page);
                                        }
                                    }
                                } else {
                                    std::set<QPDFObjGen> usedInForm;
                                    if (form.isIndirect() && own.isIndirect()) {
                                        usage.visitedForms.emplace(visitKey, usedInForm);
                                    }
                                    std::vector<QPDFObjectHandle> one = { form };
                                    if (!font6_walk_consumer(one, own, usage, depth + 1, page)) {
                                        usage.complete = false;
                                    }
                                    if (form.isIndirect() && own.isIndirect()) {
                                        auto fm = own.getKey("/Font");
                                        if (fm.isDictionary()) {
                                            for (auto const& fk : fm.getKeys()) {
                                                auto fv = fm.getKey(fk);
                                                if (fv.isIndirect()) {
                                                    usedInForm.insert(fv.getObjGen());
                                                }
                                            }
                                        }
                                        usage.visitedForms[visitKey] = std::move(usedInForm);
                                    }
                                }
                            }
                        }
                    }
                }
            } else {
                clearPending();
            }
            lastName.clear();
            continue;
        }
        ++i;
    }
    return true;
}

/// Auflösen EINES Verbrauchers: Content scannen, Namen über die /Font-Map
/// des Verbrauchers auf Font-Dict-Objekte buchen (die Deutung der Bytes –
/// Simple-Byte-Codes oder 2-Byte-CIDs – folgt dem /Subtype), unscanbare
/// Contents markieren alle Fonts der Map als unscanbar. Liefert die
/// Scan-Vollständigkeit.
bool font6_walk_consumer(std::vector<QPDFObjectHandle> const& contents,
                         QPDFObjectHandle const& resources,
                         font6_usage& usage, int depth, int page)
{
    if (depth > 16) { return false; }
    QPDFObjectHandle fontMap;
    bool hasMap = false;
    bool hasXObj = false;
    if (!resources.isNull() && resources.isDictionary()) {
        fontMap = resources.getKey("/Font");
        hasMap = !fontMap.isNull() && fontMap.isDictionary();
        QPDFObjectHandle xobjs = resources.getKey("/XObject");
        hasXObj = !xobjs.isNull() && xobjs.isDictionary();
    }
    // Auch ohne eigene /Font-Map müssen /XObject-Form-Aufrufe (Do) gescannt
    // werden – eingebettete Diagramme (z. B. matplotlib) tragen eigene /Font-Maps!

    font6_consumer_usage local;
    bool scanned = true;
    {
        // V2-5-Fix – dieselbe Konkatenations-Regel wie in font5_walk_consumer:
        // Tf-Kontext und String-Operanden (Tj/TJ/'/") dürfen über
        // /Contents-Array-Grenzen geteilt sein; je-Stream-Scannen verliert
        // die Zustände an der Grenze. Trenn-Byte gegen Tokenverschmelzung,
        // Budget wie bestehende Scans; Überschreitung = unscanbar
        // (konservativ: die Fonts bleiben komplett stehen). V2-8: Nur
        // vollständig auflösbare Filterketten sind scanbar (siehe
        // font6_content_stream_bytes – Rohbytes sind kein Scan).
        std::string bytes;
        for (auto const& stream : contents) {
            std::string part;
            if (!stream.isStream()
                || !font6_content_stream_bytes(stream, part)) {
                scanned = false;
                continue;
            }
            if (part.empty()) { continue; }
            if (!bytes.empty()) { bytes.push_back(' '); }
            if (bytes.size() + part.size() > font5_concat_budget_bytes) {
                scanned = false;
                break;
            }
            bytes += part;
        }
        if (!bytes.empty()
            && !font6_scan_tokens(bytes, resources, local, usage, depth, page)) {
            scanned = false;
        }
    }

    if (!scanned) { usage.complete = false; }
    // A Form can inherit the caller's text state even with its own
    // Resources. We cannot resolve that state by resource name here.
    if (!hasMap && (!local.unbound.empty() || !local.byName.empty())) {
        usage.complete = false;
    }
    for (auto const& entry : local.byName) {
        if (!hasMap || !fontMap.getKey("/" + entry.first).isIndirect()) {
            usage.complete = false;
        }
    }
    if (!hasMap) {
        // Konservativ: wenn ein Container mit /XObject unscanbar war, markiere
        // alle Fonts in seinen Kind-Formen als unscanbar.
        if (!scanned && hasXObj) {
            QPDFObjectHandle xobjs = resources.getKey("/XObject");
            std::set<std::string> const xkeys = xobjs.getKeys();
            for (auto const& xk : xkeys) {
                QPDFObjectHandle xo = xobjs.getKey(xk);
                if (!xo.isStream()) { continue; }
                QPDFObjectHandle xres = dict_of(xo).getKey("/Resources");
                if (!xres.isDictionary()) { continue; }
                QPDFObjectHandle xfm = xres.getKey("/Font");
                if (!xfm.isDictionary()) { continue; }
                std::set<std::string> const fkeys = xfm.getKeys();
                for (auto const& fk : fkeys) {
                    QPDFObjectHandle fv = xfm.getKey(fk);
                    if (fv.isIndirect()) { usage.unscannable.insert(fv.getObjGen()); }
                }
            }
        }
        return scanned;
    }

    std::set<std::string> const keys = fontMap.getKeys();
    for (auto const& name : keys) {
        QPDFObjectHandle value = fontMap.getKey(name);
        if (!value.isIndirect()) { continue; }
        // V2-8 (§14.4) – Seitenherkunft je Font-Dict festhalten (für die
        // Render-Stichprobe des selektiven Subsettings).
        if (page >= 0) {
            usage.pages[value.getObjGen()].insert(page);
        }
        bool cid = false;
        QPDFObjectHandle subtype = value.getKey("/Subtype");
        if (subtype.isName() && subtype.getName() == "/Type0") { cid = true; }
        std::string key = name;
        if (!key.empty() && key.front() == '/') { key.erase(key.begin()); }
        auto it = local.byName.find(key);
        if (it != local.byName.end() && !it->second.empty()) {
            std::set<unsigned> codes;
            font6_codes_from_bytes(it->second, cid, codes);
            std::set<unsigned>& target = usage.codes[value.getObjGen()];
            target.insert(codes.begin(), codes.end());
        }
        if (!local.unbound.empty()) {
            std::set<unsigned> codes;
            font6_codes_from_bytes(local.unbound, cid, codes);
            std::set<unsigned>& target = usage.codes[value.getObjGen()];
            target.insert(codes.begin(), codes.end());
        }
        if (!scanned) {
            usage.unscannable.insert(value.getObjGen());
        }
    }
    return scanned;
}

// --- Subset-Ausführung über hb-subset ---------------------------------------

/// Führt hb_subset_or_fail über die Sets-API (HarfBuzz 11.x) aus.
/// `unicodes`: zu erhaltende Unicode-Codepoints (Simple-Pfad, cmap-closure),
/// `glyphs`: zu erhaltende GIDs (Identity-H-Pfad; > glyphCount wird verworfen
/// – solche CIDs waren .notdef und bleiben es). retainGids hält die
/// Glyphennummerierung stabil – Pflicht, damit CID==GID bestehen bleibt.
bool font6_run_subset(std::string const& program,
                      std::set<unsigned> const& unicodes,
                      std::set<unsigned> const& glyphs,
                      bool retainGids, std::string& out)
{
    out.clear();
    hb_blob_t* blob = hb_blob_create(program.data(),
                                     static_cast<unsigned int>(program.size()),
                                     HB_MEMORY_MODE_READONLY, nullptr, nullptr);
    if (!blob) { return false; }
    hb_face_t* face = hb_face_create(blob, 0);
    bool ok = false;
    do {
        // TTC/Sammlungen und kaputte Programme: konservativ behalten.
        if (hb_face_count(blob) != 1) { break; }
        unsigned glyphCount = hb_face_get_glyph_count(face);
        if (glyphCount == 0) { break; }
        hb_subset_input_t* input = hb_subset_input_create_or_fail();
        if (!input) { break; }
        if (retainGids) {
            hb_subset_input_set_flags(input, HB_SUBSET_FLAGS_RETAIN_GIDS);
        }
        if (!unicodes.empty()) {
            hb_set_t* set = hb_subset_input_unicode_set(input);
            for (unsigned u : unicodes) { hb_set_add(set, u); }
        }
        if (!glyphs.empty()) {
            hb_set_t* set = hb_subset_input_glyph_set(input);
            for (unsigned g : glyphs) {
                if (g < glyphCount) { hb_set_add(set, g); }
            }
        }
        hb_face_t* result = hb_subset_or_fail(face, input);
        hb_subset_input_destroy(input);
        if (!result) { break; }
        hb_blob_t* outBlob = hb_face_reference_blob(result);
        unsigned len = outBlob ? hb_blob_get_length(outBlob) : 0;
        char const* data = outBlob ? hb_blob_get_data(outBlob, nullptr) : nullptr;
        if (data && len > 0) { out.assign(data, data + len); ok = true; }
        if (outBlob) { hb_blob_destroy(outBlob); }
        hb_face_destroy(result);
    } while (false);
    hb_face_destroy(face);
    hb_blob_destroy(blob);
    return ok && !out.empty();
}

/// /W auf benutzte CIDs einkürzen. false = Array nicht sicher parsebar –
/// dann bleibt der Font komplett stehen (alles-oder-nichts je Font).
/// Rebuild als Läufe: c [w] bzw. c1 c2 [w…], Originalwerte unverändert.
bool font6_rewrite_w(QPDFObjectHandle const& w,
                     std::set<unsigned> const& used,
                     std::vector<QPDFObjectHandle>& out)
{
    std::vector<QPDFObjectHandle> const items = w.getArrayAsVector();
    size_t i = 0;
    // Segmente: StartCID + Breitenliste (Klammer- und Skalarform normalisiert).
    std::vector<std::pair<unsigned, std::vector<QPDFObjectHandle>>> segments;
    while (i < items.size()) {
        QPDFObjectHandle a = items[i];
        if (!a.isInteger() || a.getIntValue() < 0) { return false; }
        unsigned c = static_cast<unsigned>(a.getIntValue());
        if (i + 1 >= items.size()) { return false; }
        QPDFObjectHandle b = items[i + 1];
        if (b.isArray()) {
            // c [w…] – einzelner CID oder Bereichsbeginn in Klammerform
            std::vector<QPDFObjectHandle> const ws = b.getArrayAsVector();
            if (ws.empty()) { return false; }
            for (auto const& x : ws) {
                if (!x.isInteger() && !x.isReal()) { return false; }
            }
            segments.push_back({c, ws});
            i += 2;
            continue;
        }
        if (!b.isInteger() || b.getIntValue() < 0
            || b.getIntValue() < static_cast<long long>(c)) {
            return false;
        }
        unsigned last = static_cast<unsigned>(b.getIntValue());
        if (i + 2 >= items.size()) { return false; }
        QPDFObjectHandle d = items[i + 2];
        if (d.isArray()) {
            std::vector<QPDFObjectHandle> const ws = d.getArrayAsVector();
            if (static_cast<long long>(ws.size())
                != static_cast<long long>(last) - static_cast<long long>(c) + 1) {
                return false;
            }
            for (auto const& x : ws) {
                if (!x.isInteger() && !x.isReal()) { return false; }
            }
            segments.push_back({c, ws});
            i += 3;
            continue;
        }
        if (!d.isInteger() && !d.isReal()) { return false; }
        segments.push_back({c, std::vector<QPDFObjectHandle>{d}});
        i += 3;
    }
    // Rebuild: nur benutzte CIDs, zusammenhängende zu Läufen gefasst.
    for (auto const& seg : segments) {
        unsigned base = seg.first;
        size_t count = seg.second.size();
        size_t idx = 0;
        while (idx < count) {
            if (!used.count(base + static_cast<unsigned>(idx))) { ++idx; continue; }
            size_t runStart = idx;
            while (idx + 1 < count
                   && used.count(base + static_cast<unsigned>(idx + 1))) {
                ++idx;
            }
            std::vector<QPDFObjectHandle> ws(
                seg.second.begin() + static_cast<long>(runStart),
                seg.second.begin() + static_cast<long>(idx) + 1);
            out.push_back(QPDFObjectHandle::newInteger(
                base + static_cast<unsigned>(runStart)));
            if (ws.size() > 1) {
                out.push_back(QPDFObjectHandle::newInteger(
                    base + static_cast<unsigned>(idx)));
            }
            out.push_back(QPDFObjectHandle::newArray(ws));
            ++idx;
        }
    }
    return true;
}

/// L1: Löst einen Type0/CIDFontType2-Font samt /CIDToGIDMap (/Identity oder
/// 2-Byte-Big-Endian-Stream) auf die tatsächlich benötigten TrueType-GIDs auf.
/// Liefert false bei jedem Zweifel (unbekanntes Encoding, Nicht-CIDFontType2,
/// fehlendes FontFile2, unlesbare/ungerade CIDToGIDMap).
bool font6_resolve_cid_font(QPDFObjectHandle const& dict,
                            std::set<unsigned> const& usedCids,
                            bool allowCidMapStream,
                            QPDFObjectHandle& outDescendant,
                            QPDFObjectHandle& outDescriptor,
                            QPDFObjectHandle& outFile,
                            std::set<unsigned>& outGids)
{
    outGids.clear();
    QPDFObjectHandle st = dict.getKey("/Subtype");
    if (!st.isName() || st.getName() != "/Type0") { return false; }
    QPDFObjectHandle enc = dict.getKey("/Encoding");
    if (!enc.isName()) { return false; }
    std::string const encName = enc.getName();
    if (encName != "/Identity-H" && encName != "/Identity-V") {
        return false;   // vordefinierte CJK-CMaps: konservativ behalten
    }
    QPDFObjectHandle kids = dict.getKey("/DescendantFonts");
    if (!kids.isArray()) { return false; }
    std::vector<QPDFObjectHandle> const entries = kids.getArrayAsVector();
    if (entries.size() != 1 || !entries[0].isDictionary()) { return false; }
    outDescendant = entries[0];
    QPDFObjectHandle dst = outDescendant.getKey("/Subtype");
    if (!dst.isName() || dst.getName() != "/CIDFontType2") { return false; }
    QPDFObjectHandle ddesc = outDescendant.getKey("/FontDescriptor");
    if (!ddesc.isDictionary()) { return false; }
    outDescriptor = ddesc;
    outFile = ddesc.getKey("/FontFile2");
    if (!outFile.isStream()) { return false; }

    QPDFObjectHandle gidMap = outDescendant.getKey("/CIDToGIDMap");
    if (gidMap.isNull() || (gidMap.isName() && gidMap.getName() == "/Identity")) {
        outGids = usedCids;
        outGids.insert(0);
        return true;
    }
    if (gidMap.isStream()) {
        if (!allowCidMapStream) { return false; }
        std::string mapBytes;
        if (!font6_content_stream_bytes(gidMap, mapBytes)) { return false; }
        if (mapBytes.empty() || (mapBytes.size() % 2 != 0)) { return false; }
        for (unsigned cid : usedCids) {
            size_t const off = static_cast<size_t>(cid) * 2;
            if (off + 1 < mapBytes.size()) {
                unsigned const gid =
                    (static_cast<unsigned>(static_cast<unsigned char>(mapBytes[off])) << 8)
                    | static_cast<unsigned>(static_cast<unsigned char>(mapBytes[off + 1]));
                outGids.insert(gid);
            }
        }
        outGids.insert(0);   // .notdef immer erhalten
        return true;
    }
    return false;
}

/// Subsettet EINEN Font-Dict (alles-oder-nichts). false = Font bleibt
/// unangetastet. Bei Erfolg trägt `savedBytes` die gesparten Programmbytes.
/// `dict` ist eine Kopie des Handles – qpdf-Handles teilen das Objekt,
/// Mutationen wirken am Dokument.
///
/// V2-8 (§14.1): `mutate = false` macht den Lauf zum TROCKENEN PLANEN –
/// Whitelist, Benutzung und hb-subset laufen vollständig, aber es wird keine
/// Mutation vorgenommen; das Ergebnis ist die ehrliche Ersparnisschätzung
/// der Candidate-Liste (derselbe Code wie die Ausführung, Finding 11).
/// `originalProgramBytes` (optional) erhält die dekodierte Größe des
/// Fontprogramms VOR dem Subset – Basis der relativen Aktivierungspolitik.
bool font6_subset_one(QPDF& qpdf, QPDFObjectHandle dict,
                      std::set<unsigned> const& used, long long threshold,
                      long long& savedBytes, bool mutate = true,
                      long long* originalProgramBytes = nullptr)
{
    if (originalProgramBytes) { *originalProgramBytes = 0; }
    try {
        QPDFObjectHandle subtype = dict.getKey("/Subtype");
        if (!subtype.isName()) { return false; }
        std::string const st = subtype.getName();
        if (used.empty()) { return false; }   // ohne Benutzung nichts tun

        bool const l1Enabled = !lever_disabled("PDFTOOLS_DISABLE_L1");
        bool cidMode = false;
        QPDFObjectHandle file;          // FontFile2-Programmstrom
        QPDFObjectHandle descriptor;    // Dict, das /FontFile2 trägt
        QPDFObjectHandle descendant;    // CIDFontType2 bei Type0
        std::set<unsigned> targetGids;

        if (st == "/TrueType") {
            descriptor = font5_descriptor_of(dict);
            if (!descriptor.isDictionary()) { return false; }
            file = descriptor.getKey("/FontFile2");
            if (!file.isStream()) { return false; }
        } else if (st == "/Type0") {
            cidMode = true;
            if (!font6_resolve_cid_font(dict, used, l1Enabled,
                                        descendant, descriptor, file, targetGids)) {
                return false;
            }
        } else {
            return false;   // Type1/CFF/Type3/OpenType/…: Phase 5b fasst sie nicht an
        }

        // Programm dekodieren und sfnt-Whitelist: nur echte TrueType-Kapsel
        // (kein TTC, kein OTTO/CFF-Wrapper).
        std::string program;
        if (!font5_stream_bytes(file, program)) { return false; }
        if (program.size() < 12) { return false; }
        if (originalProgramBytes) {
            *originalProgramBytes = static_cast<long long>(program.size());
        }
        uint32_t version =
            (static_cast<uint32_t>(static_cast<unsigned char>(program[0])) << 24)
            | (static_cast<uint32_t>(static_cast<unsigned char>(program[1])) << 16)
            | (static_cast<uint32_t>(static_cast<unsigned char>(program[2])) << 8)
            | static_cast<uint32_t>(static_cast<unsigned char>(program[3]));
        if (version != 0x00010000u && version != 0x74727565u /*'true'*/) {
            return false;
        }

        // --- Simple-Pfad: Encoding/ToUnicode auflösen, Widths prüfen ------
        long long firstChar = 0, lastChar = 0;
        std::vector<QPDFObjectHandle> widths;
        unsigned newFirst = 0, newLast = 0;
        bool widthsShrink = false;
        std::set<unsigned> unicodes;

        if (!cidMode) {
            QPDFObjectHandle fc = dict.getKey("/FirstChar");
            QPDFObjectHandle lc = dict.getKey("/LastChar");
            QPDFObjectHandle w = dict.getKey("/Widths");
            if (!fc.isInteger() || !lc.isInteger() || fc.getIntValue() < 0
                || lc.getIntValue() < 0 || !w.isArray()) {
                return false;
            }
            firstChar = fc.getIntValue();
            lastChar = lc.getIntValue();
            if (lastChar < firstChar || lastChar - firstChar > 65535) { return false; }
            widths = w.getArrayAsVector();
            if (static_cast<long long>(widths.size())
                != lastChar - firstChar + 1) {
                return false;
            }
            bool have = false;
            for (unsigned code : used) {
                if (code <= 255 && static_cast<long long>(code) >= firstChar
                    && static_cast<long long>(code) <= lastChar) {
                    if (!have || code < newFirst) { newFirst = code; }
                    if (!have || code > newLast) { newLast = code; }
                    have = true;
                }
            }
            if (!have) { return false; }   // Benutzung komplett außerhalb: unklar
            widthsShrink = (newFirst != firstChar) || (newLast != lastChar);

            // Encoding: /Encoding-Name oder Dict (/BaseEncoding + /Differences).
            // Eingebettete /Encoding-Streams und unbekannte Basen: behalten.
            std::map<unsigned, std::string> differences;
            bool winAnsi = false;
            QPDFObjectHandle enc = dict.getKey("/Encoding");
            if (enc.isName()) {
                winAnsi = (enc.getName() == "/WinAnsiEncoding");
            } else if (enc.isDictionary()) {
                QPDFObjectHandle base = enc.getKey("/BaseEncoding");
                winAnsi = base.isName() && base.getName() == "/WinAnsiEncoding";
                QPDFObjectHandle diffs = enc.getKey("/Differences");
                if (diffs.isArray()) {
                    long long code = -1;
                    for (auto const& item : diffs.getArrayAsVector()) {
                        if (item.isInteger()) {
                            code = item.getIntValue();
                        } else if (item.isName() && code >= 0 && code <= 255) {
                            differences[static_cast<unsigned>(code)] =
                                item.getName();
                            ++code;
                        } else {
                            ++code;   // Lücke zählt weiter
                        }
                    }
                }
            } else if (!enc.isNull()) {
                return false;   // /Encoding-Stream: nicht sicher handhabbar
            }

            QPDFObjectHandle tu = dict.getKey("/ToUnicode");
            std::map<unsigned, uint32_t> codeToUni;
            bool hasToUnicode = false;
            if (tu.isStream()) {
                std::string cmapBytes;
                if (font5_stream_bytes(tu, cmapBytes)) {
                    codeToUni = font6_parse_tounicode(cmapBytes);
                    hasToUnicode = true;
                }
            }

            if (hasToUnicode) {
                // Je benutztem Code: ToUnicode, sonst Base-Encoding, sonst
                // Differences-Name. Unauflösbar → Font bleibt ganz.
                for (unsigned code : used) {
                    uint32_t u = 0;
                    auto mapped = codeToUni.find(code);
                    if (mapped != codeToUni.end()) {
                        u = mapped->second;
                    } else {
                        auto diff = differences.find(code);
                        if (diff != differences.end()) {
                            u = font6_agl_unicode(diff->second);
                        } else if (winAnsi && code <= 255) {
                            u = font6_winansi_unicode(
                                static_cast<unsigned char>(code));
                        }
                    }
                    if (u == 0) { return false; }
                    unicodes.insert(u);
                    if (code <= 0xFF) {
                        // Symbolische (3,0)-Variante mitnehmen – ohne Schaden,
                        // falls der Renderer über den PUA-Bereich mappt.
                        unicodes.insert(0xF000u | code);
                    }
                }
            } else {
                // Ohne ToUnicode: volle Code-Raum-Abdeckung 0–255 über
                // WinAnsi + Differences (Sicherheitsnetz gegen Scanlücken).
                if (!winAnsi) { return false; }
                for (unsigned code = 0; code <= 255; ++code) {
                    uint32_t u = 0;
                    auto diff = differences.find(code);
                    if (diff != differences.end()) {
                        u = font6_agl_unicode(diff->second);
                        if (u == 0) { return false; }   // fremder Name: behalten
                    } else {
                        u = font6_winansi_unicode(
                            static_cast<unsigned char>(code));
                    }
                    if (u != 0) { unicodes.insert(u); }
                    unicodes.insert(0xF000u | code);
                }
            }
        }

        // --- Subset ausführen ----------------------------------------------
        std::string subset;
        if (!font6_run_subset(program, unicodes, cidMode ? targetGids : used,
                              cidMode, subset)) {
            return false;
        }
        if (subset.size() >= program.size()) { return false; }   // Never-Grow je Font
        long long saving = static_cast<long long>(program.size())
            - static_cast<long long>(subset.size());
        if (saving < threshold) { return false; }

        // --- Mutationen (erst nach vollständig verifizierter Planung) ------
        // V2-8: im Trockenlauf (mutate = false) entfällt dieser Block –
        // geplant wurde trotzdem vollständig, die Schätzung ist echt.
        if (mutate) {
            std::string content(subset);
            QPDFObjectHandle newFile = qpdf.newStream(content);
            newFile.getDict().replaceKey(
                "/Length1", QPDFObjectHandle::newInteger(
                    static_cast<long long>(subset.size())));
            QPDFObjectHandle indirect = qpdf.makeIndirectObject(newFile);
            descriptor.replaceKey("/FontFile2", indirect);
            if (cidMode && descriptor.hasKey("/CIDSet")) {
                descriptor.removeKey("/CIDSet");
            }

            if (!cidMode && widthsShrink) {
                std::vector<QPDFObjectHandle> trimmed(
                    widths.begin() + static_cast<long>(newFirst - firstChar),
                    widths.begin() + static_cast<long>(newLast - firstChar) + 1);
                dict.replaceKey("/Widths", QPDFObjectHandle::newArray(trimmed));
                dict.replaceKey("/FirstChar",
                                QPDFObjectHandle::newInteger(newFirst));
                dict.replaceKey("/LastChar",
                                QPDFObjectHandle::newInteger(newLast));
                if (descriptor.isDictionary()
                    && !descriptor.hasKey("/MissingWidth")) {
                    // Codes außerhalb des neuen FirstChar/LastChar fallen auf
                    // MissingWidth – Vorgabe laut Spec ist ohnehin 0.
                    descriptor.replaceKey("/MissingWidth",
                                          QPDFObjectHandle::newInteger(0));
                }
            }
        }
        savedBytes = saving;
        return true;
    } catch (...) {
        return false;
    }
}

/// L1: Subsettet ein von mehreren Type0/CIDFontType2-Dicts GETEILTES /FontFile2
/// einmalig über die Vereinigung aller benötigten GIDs (HB_SUBSET_FLAGS_RETAIN_GIDS).
bool font6_subset_shared_cid(QPDF& qpdf, QPDFObjectHandle file,
                             std::vector<QPDFObjectHandle> const& descriptors,
                             std::set<unsigned> const& unionGids,
                             long long threshold, long long& savedBytes,
                             bool mutate = true,
                             long long* originalProgramBytes = nullptr)
{
    if (originalProgramBytes) { *originalProgramBytes = 0; }
    try {
        if (!file.isStream() || unionGids.empty() || descriptors.empty()) {
            return false;
        }
        std::string program;
        if (!font5_stream_bytes(file, program)) { return false; }
        if (program.size() < 12) { return false; }
        if (originalProgramBytes) {
            *originalProgramBytes = static_cast<long long>(program.size());
        }
        uint32_t version =
            (static_cast<uint32_t>(static_cast<unsigned char>(program[0])) << 24)
            | (static_cast<uint32_t>(static_cast<unsigned char>(program[1])) << 16)
            | (static_cast<uint32_t>(static_cast<unsigned char>(program[2])) << 8)
            | static_cast<uint32_t>(static_cast<unsigned char>(program[3]));
        if (version != 0x00010000u && version != 0x74727565u /*'true'*/) {
            return false;
        }
        std::set<unsigned> emptyUnicodes;
        std::string subset;
        if (!font6_run_subset(program, emptyUnicodes, unionGids,
                              /*retainGids=*/true, subset)) {
            return false;
        }
        if (subset.size() >= program.size()) { return false; }
        long long saving = static_cast<long long>(program.size())
            - static_cast<long long>(subset.size());
        if (saving < threshold) { return false; }

        if (mutate) {
            std::string content(subset);
            QPDFObjectHandle newFile = qpdf.newStream(content);
            newFile.getDict().replaceKey(
                "/Length1", QPDFObjectHandle::newInteger(
                    static_cast<long long>(subset.size())));
            QPDFObjectHandle indirect = qpdf.makeIndirectObject(newFile);
            for (auto desc : descriptors) {
                if (desc.isDictionary()) {
                    desc.replaceKey("/FontFile2", indirect);
                    if (desc.hasKey("/CIDSet")) { desc.removeKey("/CIDSet"); }
                }
            }
        }
        savedBytes = saving;
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace

// ============================================================================
// Phase V2-8 (Masterplan §14.1/§21) – Selektives Font-Subsetting.
//
// Die drei Eintritte teilen sich EINE Basis (Inventar, Schutz, Benutzung):
//
//   pdfcore_font_subset           – alles Subsettette (Phase 5b, unverändert)
//   pdfcore_font_subset_candidates– Trockenplanung je Font (mutate=false),
//                                   liefert ObjGen + ehrliche Ersparnis +
//                                   安全-Klassifikation (safe vs. Behalte-Grund)
//   pdfcore_font_subset_selected  – subsettet NUR die genannten Objekte;
//                                   verweigert der Kern konservativ, bleibt
//                                   der Font stehen (kept)
// ============================================================================

namespace {

/// Gemeinsame Basis: Font-Dicts, FontFile-Referenzzähler, /AcroForm/DR-
/// Schutz, Nachfolger-Menge und die Benutzung aus dem Content. Rückgabe
/// false = verschlüsseltes Dokument – alle Eintritte laufen dann leer.
struct font6_context {
    std::map<QPDFObjGen, QPDFObjectHandle> fontDicts;   // nur indirekte erreichbare
    std::map<QPDFObjGen, int> fileRefs;
    std::map<QPDFObjGen, std::vector<QPDFObjGen>> fileReferrers;
    std::set<QPDFObjGen> protectedFonts;                // /AcroForm/DR, /DA, /AP
    std::set<QPDFObjGen> descendants;
    std::set<QPDFObjGen> reachable;
    font6_usage usage;
};

/// Schützt alle indirekten Fonts in einem /Resources-Dict (inkl. verschachtelter
/// Form-XObjects unter /XObject, z. B. aus /AP-Streams).
void font6_protect_resources_fonts(QPDFObjectHandle const& res,
                                   std::set<QPDFObjGen>& protectedFonts,
                                   std::set<QPDFObjGen>& seenForms,
                                   int depth = 0)
{
    if (depth > 8 || res.isNull() || !res.isDictionary()) { return; }
    QPDFObjectHandle fm = res.getKey("/Font");
    if (fm.isDictionary()) {
        std::set<std::string> const keys = fm.getKeys();
        for (auto const& name : keys) {
            QPDFObjectHandle value = fm.getKey(name);
            if (value.isIndirect()) {
                protectedFonts.insert(value.getObjGen());
            }
        }
    }
    QPDFObjectHandle xobjs = res.getKey("/XObject");
    if (xobjs.isDictionary()) {
        std::set<std::string> const xkeys = xobjs.getKeys();
        for (auto const& name : xkeys) {
            QPDFObjectHandle xo = xobjs.getKey(name);
            if (!xo.isStream()) { continue; }
            if (xo.isIndirect() && !seenForms.insert(xo.getObjGen()).second) {
                continue;
            }
            QPDFObjectHandle st = dict_of(xo).getKey("/Subtype");
            if (st.isName() && st.getName() == "/Form") {
                font6_protect_resources_fonts(
                    dict_of(xo).getKey("/Resources"),
                    protectedFonts, seenForms, depth + 1);
            }
        }
    }
}

/// Extrahiert Font-Ressourcennamen aus einem /DA-String (z. B. "/Helv 0 Tf 0 g").
void font6_extract_da_font_names(std::string const& da,
                                 std::set<std::string>& outNames)
{
    size_t i = 0, n = da.size();
    std::string lastName;
    while (i < n) {
        unsigned char ch = static_cast<unsigned char>(da[i]);
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f' || ch == 0) {
            ++i; continue;
        }
        if (ch == '/') {
            size_t start = ++i;
            while (i < n) {
                unsigned char c = static_cast<unsigned char>(da[i]);
                if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == 0
                    || c == '/' || c == '(' || c == ')' || c == '<' || c == '>'
                    || c == '[' || c == ']' || c == '{' || c == '}' || c == '%') {
                    break;
                }
                ++i;
            }
            lastName = "/" + pdf_name_decode(da.substr(start, i - start));
            continue;
        }
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')) {
            size_t start = i;
            while (i < n && ((da[i] >= 'A' && da[i] <= 'Z')
                             || (da[i] >= 'a' && da[i] <= 'z')
                             || (da[i] >= '0' && da[i] <= '9'))) {
                ++i;
            }
            if (da.substr(start, i - start) == "Tf" && !lastName.empty()) {
                outNames.insert(lastName);
            }
            continue;
        }
        ++i;
    }
}

bool font6_build_context(pdfcore_document_t *doc, font6_context& ctx)
{
    if (doc->qpdf.getTrailer().hasKey("/Encrypt")) { return false; }

    // Erreichbarkeit ab Trailer bestimmen, damit verwaiste Duplikat-Fonts nach
    // L2-Dedup/Font-Audit nicht mehr als Referenten eines geteilten FontFile2 zählen.
    {
        std::vector<QPDFObjectHandle> work{doc->qpdf.getTrailer()};
        while (!work.empty()) {
            QPDFObjectHandle o = work.back();
            work.pop_back();
            if (o.isIndirect() && !ctx.reachable.insert(o.getObjGen()).second) {
                continue;
            }
            // Direct font dictionaries have no stable identity for the usage
            // map and may alias the program of an indirect font. Do not subset
            // any program if such a consumer is reachable.
            if (o.isDictionary() && !o.isIndirect() && font5_is_font_dict(o)) {
                ctx.usage.complete = false;
            }
            if (o.isArray()) {
                for (auto const& item : o.getArrayAsVector()) { work.push_back(item); }
            } else if (o.isDictionary() || o.isStream()) {
                QPDFObjectHandle d = o.isStream() ? o.getDict() : o;
                std::set<std::string> const keys = d.getKeys();
                for (auto const& k : keys) { work.push_back(d.getKey(k)); }
            }
        }
    }

    std::vector<QPDFObjectHandle> objects = doc->qpdf.getAllObjects();
    std::set<QPDFObjGen> protectedFormSeen;
    std::set<std::string> daFontNames;

    // 1. /AcroForm: /DR/Font, /DA sowie rekursiv alle /Fields (inkl. /Kids, /DR,
    //    /DA und /AP-Streams) schützen und /AP-Benutzung erfassen.
    //    Text-/Choice-Felder sind editierbar: ihre Werte können Zeichen
    //    erzeugen, die im momentanen Content nicht vorkommen.
    std::vector<QPDFObjectHandle> extraApAnnots;
    {
        QPDFObjectHandle acro = doc->qpdf.getRoot().getKey("/AcroForm");
        if (acro.isDictionary()) {
            font6_protect_resources_fonts(acro.getKey("/DR"),
                                          ctx.protectedFonts, protectedFormSeen);
            QPDFObjectHandle da = acro.getKey("/DA");
            if (da.isString()) {
                font6_extract_da_font_names(da.getStringValue(), daFontNames);
            }
            QPDFObjectHandle fields = acro.getKey("/Fields");
            if (fields.isArray()) {
                std::vector<QPDFObjectHandle> fwork = fields.getArrayAsVector();
                std::set<QPDFObjGen> seenFields;
                while (!fwork.empty()) {
                    QPDFObjectHandle f = fwork.back();
                    fwork.pop_back();
                    if (!f.isDictionary()) { continue; }
                    if (f.isIndirect() && !seenFields.insert(f.getObjGen()).second) {
                        continue;
                    }
                    font6_protect_resources_fonts(f.getKey("/DR"),
                                                  ctx.protectedFonts, protectedFormSeen);
                    QPDFObjectHandle fda = f.getKey("/DA");
                    if (fda.isString()) {
                        font6_extract_da_font_names(fda.getStringValue(), daFontNames);
                    }
                    // A field can inherit /FT from its parent; protect its
                    // fonts via every /DA resource and appearance below.
                    if (f.getKey("/DA").isString() && f.hasKey("/DR")) {
                        font6_protect_resources_fonts(f.getKey("/DR"),
                                                      ctx.protectedFonts,
                                                      protectedFormSeen);
                    }
                    if (f.hasKey("/AP")) {
                        extraApAnnots.push_back(f);
                    }
                    QPDFObjectHandle kids = f.getKey("/Kids");
                    if (kids.isArray()) {
                        for (auto const& k : kids.getArrayAsVector()) {
                            fwork.push_back(k);
                        }
                    }
                }
            }
        }
    }

    for (auto const& obj : objects) {
        if (obj.isIndirect() && !ctx.reachable.count(obj.getObjGen())) { continue; }
        if (!font5_is_font_dict(obj)) { continue; }
        QPDFObjectHandle subtype = obj.getKey("/Subtype");
        bool isType0 = subtype.isName() && subtype.getName() == "/Type0";
        if (isType0 && obj.isDictionary()) {
            QPDFObjectHandle kids = obj.getKey("/DescendantFonts");
            if (kids.isArray()) {
                for (auto const& entry : kids.getArrayAsVector()) {
                    if (entry.isIndirect()) {
                        ctx.descendants.insert(entry.getObjGen());
                    }
                }
            }
        }
        if (obj.isIndirect()) {
            ctx.fontDicts.emplace(obj.getObjGen(), obj);
        }
    }
    // Referenzzähler in einem ZWEITEN Durchlauf: erst jetzt ist die
    // Nachfolger-Menge vollständig – sonst zählt ein CIDFontType2, der
    // zufällig vor seinem Type0-Dict liegt, sein Programm doppelt und
    // der Teilungs-Schutz sperrt fälschlich (auftragsabhängig).
    for (auto const& entry : ctx.fontDicts) {
        QPDFObjGen og = entry.first;
        QPDFObjectHandle const& obj = entry.second;
        if (ctx.descendants.count(og)) { continue; }
        QPDFObjectHandle file = font5_file_stream(obj);
        if (file.isStream() && !file.isIndirect()) {
            ctx.protectedFonts.insert(og); // stream dict may alias this object
        }
        if (!file.isNull() && file.isIndirect()) {
            QPDFObjGen fog = file.getObjGen();
            ctx.fileRefs[fog] += 1;
            ctx.fileReferrers[fog].push_back(og);
        }
    }

    auto scanAnnotAP = [&](QPDFObjectHandle const& annot,
                           QPDFObjectHandle const& fallbackResources,
                           int pageIndex) {
        if (!annot.isDictionary()) { return; }
        font6_protect_resources_fonts(annot.getKey("/DR"),
                                      ctx.protectedFonts, protectedFormSeen);
        QPDFObjectHandle ada = annot.getKey("/DA");
        if (ada.isString()) {
            font6_extract_da_font_names(ada.getStringValue(), daFontNames);
        }
        QPDFObjectHandle ap = annot.getKey("/AP");
        if (!ap.isDictionary()) { return; }
        for (char const* key : { "/N", "/D", "/R" }) {
            QPDFObjectHandle appearance = ap.getKey(key);
            std::vector<QPDFObjectHandle> streams;
            if (appearance.isStream()) {
                streams.push_back(appearance);
            } else if (appearance.isArray()) {
                for (auto const& item : appearance.getArrayAsVector()) {
                    if (item.isStream()) { streams.push_back(item); }
                }
            } else if (appearance.isDictionary()) {
                // Masterplan D6: Zustands-Appearances (/N << /On … /Off … >>).
                std::set<std::string> const states = appearance.getKeys();
                for (auto const& state : states) {
                    QPDFObjectHandle item = appearance.getKey(state);
                    if (item.isStream()) { streams.push_back(item); }
                }
            }
            for (auto const& stream : streams) {
                if (stream.isIndirect()) {
                    ctx.usage.visitedFormStreams.insert(stream.getObjGen());
                }
                QPDFObjectHandle own = dict_of(stream).getKey("/Resources");
                if (!own.isNull() && !own.isDictionary()) {
                    own = QPDFObjectHandle::newNull();
                }
                if (own.isNull()) { own = fallbackResources; }
                // Masterplan D6: Schriften einer Appearance (inkl. verschachtelter
                // Formen) werden nie subsettet – Viewer regenerieren Appearances.
                font6_protect_resources_fonts(own, ctx.protectedFonts,
                                              protectedFormSeen);
                std::vector<QPDFObjectHandle> one = { stream };
                font6_walk_consumer(one, own, ctx.usage, 1, pageIndex);
            }
        }
    };

    // Benutzung ermitteln (Seiten, Annotations-Appearances, AcroForm-Felder,
    // Tiling-Patterns, ExtGState-SMask-Gruppen, Type3-CharProcs, übrige Formen).
    std::vector<QPDFObjectHandle> type3Queue;
    {
        std::vector<QPDFPageObjectHelper> pages =
            QPDFPageDocumentHelper(doc->qpdf).getAllPages();
        int pageIndex = 0;
        for (auto const& ph : pages) {
            QPDFObjectHandle page = ph.getObjectHandle();
            QPDFObjectHandle resources = font5_inherited_resources(page);
            if (!resources.isNull() && !resources.isDictionary()) {
                resources = QPDFObjectHandle::newNull();
            }
            font6_walk_consumer(font5_page_contents(page), resources,
                                ctx.usage, 0, pageIndex);
            QPDFObjectHandle annots = page.getKey("/Annots");
            if (annots.isArray()) {
                for (auto const& annot : annots.getArrayAsVector()) {
                    scanAnnotAP(annot, resources, pageIndex);
                }
            }
            ++pageIndex;
        }
        // AcroForm-Felder (auch falls ein Feld nicht in /Page/Annots hängt).
        for (auto const& field : extraApAnnots) {
            scanAnnotAP(field, QPDFObjectHandle::newNull(), -1);
        }
        // Falls /DA-Strings Namen nennen, auch passende Einträge in Seiten-/Resources
        // schützen (zusätzlich zu /AcroForm/DR und Feld-/DR).
        if (!daFontNames.empty()) {
            for (auto const& ph : pages) {
                QPDFObjectHandle res = font5_inherited_resources(ph.getObjectHandle());
                if (!res.isDictionary()) { continue; }
                QPDFObjectHandle fm = res.getKey("/Font");
                if (!fm.isDictionary()) { continue; }
                for (auto const& dn : daFontNames) {
                    QPDFObjectHandle fv = fm.getKey(dn);
                    if (fv.isIndirect()) {
                        ctx.protectedFonts.insert(fv.getObjGen());
                    }
                }
            }
        }
        // Tiling-Patterns (/PatternType 1), ExtGState-/SMask-/G-Gruppen und
        // Type3-CharProcs über alle erreichbaren Objekte erfassen.
        for (auto const& obj : objects) {
            if (obj.isIndirect() && !ctx.reachable.count(obj.getObjGen())) { continue; }
            if (obj.isStream()) {
                QPDFObjectHandle d = obj.getDict();
                QPDFObjectHandle pt = d.getKey("/PatternType");
                if (pt.isInteger() && pt.getIntValue() == 1) {
                    QPDFObjectHandle pres = d.getKey("/Resources");
                    if (!pres.isNull() && !pres.isDictionary()) {
                        pres = QPDFObjectHandle::newNull();
                    }
                    std::vector<QPDFObjectHandle> one = { obj };
                    font6_walk_consumer(one, pres, ctx.usage, 1);
                }
                continue;
            }
            if (!obj.isDictionary()) { continue; }
            if (font5_is_font_dict(obj)) {
                QPDFObjectHandle subtype = obj.getKey("/Subtype");
                if (subtype.isName() && subtype.getName() == "/Type3") {
                    type3Queue.push_back(obj);
                }
            }
            // /ExtGState /SMask << /G <Form> >>
            QPDFObjectHandle smask = obj.getKey("/SMask");
            if (smask.isDictionary()) {
                QPDFObjectHandle g = smask.getKey("/G");
                if (g.isStream()) {
                    if (g.isIndirect()) {
                        ctx.usage.visitedFormStreams.insert(g.getObjGen());
                    }
                    QPDFObjectHandle gres = dict_of(g).getKey("/Resources");
                    if (!gres.isNull() && !gres.isDictionary()) {
                        gres = QPDFObjectHandle::newNull();
                    }
                    std::vector<QPDFObjectHandle> one = { g };
                    font6_walk_consumer(one, gres, ctx.usage, 1);
                }
            }
        }
        while (!type3Queue.empty()) {
            QPDFObjectHandle t3 = type3Queue.back();
            type3Queue.pop_back();
            QPDFObjectHandle res = t3.getKey("/Resources");
            if (!res.isNull() && !res.isDictionary()) {
                res = QPDFObjectHandle::newNull();
            }
            std::vector<QPDFObjectHandle> charProcs;
            QPDFObjectHandle cp = t3.getKey("/CharProcs");
            if (cp.isDictionary()) {
                std::set<std::string> const keys = cp.getKeys();
                for (auto const& name : keys) {
                    QPDFObjectHandle proc = cp.getKey(name);
                    if (proc.isStream()) { charProcs.push_back(proc); }
                }
            }
            font6_walk_consumer(charProcs, res, ctx.usage, 1);
        }
        // Sicherheitsnetz: Alle übrigen erreichbaren Form-XObjects mit eigenen
        // /Resources ebenfalls scannen (kann nur benutzte Glyphen ergänzen).
        for (auto const& obj : objects) {
            if (!obj.isStream() || !obj.isIndirect()) { continue; }
            QPDFObjGen og = obj.getObjGen();
            if (!ctx.reachable.count(og)) { continue; }
            if (ctx.usage.visitedFormStreams.count(og)) { continue; }
            QPDFObjectHandle d = obj.getDict();
            QPDFObjectHandle st = d.getKey("/Subtype");
            if (!st.isName() || st.getName() != "/Form") { continue; }
            QPDFObjectHandle fres = d.getKey("/Resources");
            if (fres.isDictionary()) {
                ctx.usage.visitedFormStreams.insert(og);
                std::vector<QPDFObjectHandle> one = { obj };
                font6_walk_consumer(one, fres, ctx.usage, 1);
            }
        }
    }
    for (auto const& entry : ctx.fontDicts) {
        auto kids = entry.second.getKey("/DescendantFonts");
        if (!kids.isArray()) { continue; }
        for (auto const& kid : kids.getArrayAsVector()) {
            if (kid.isIndirect() && ctx.protectedFonts.count(kid.getObjGen())) {
                ctx.protectedFonts.insert(entry.first);
            }
        }
    }
    if (!ctx.usage.complete) {
        for (auto const& entry : ctx.fontDicts) {
            ctx.usage.unscannable.insert(entry.first);
        }
    }
    return true;
}

/// Codes/CIDs EINES Font-Dicts aus der ermittelten Benutzung.
std::set<unsigned> font6_used_codes(font6_context const& ctx, QPDFObjGen og)
{
    auto it = ctx.usage.codes.find(og);
    return it != ctx.usage.codes.end() ? it->second : std::set<unsigned>();
}

/// L1: Prüft, ob ein geteiltes /FontFile2 ausschließlich von sicheren,
/// vollständig scanbaren Type0/CIDFontType2-Fonts genutzt wird, und bildet die
/// Vereinigung aller benötigten GIDs sowie die Liste ihrer /FontDescriptors.
bool font6_shared_cid_group(font6_context const& ctx, QPDFObjGen fileOg,
                            std::set<unsigned>& outUnionGids,
                            std::vector<QPDFObjectHandle>& outDescriptors,
                            QPDFObjectHandle& outFile)
{
    outUnionGids.clear();
    outDescriptors.clear();
    if (lever_disabled("PDFTOOLS_DISABLE_L1")) { return false; }
    auto rit = ctx.fileReferrers.find(fileOg);
    if (rit == ctx.fileReferrers.end() || rit->second.size() < 2) { return false; }

    bool anyUsed = false;
    std::set<QPDFObjGen> seenDescs;
    for (auto const& refOg : rit->second) {
        if (ctx.protectedFonts.count(refOg) != 0) { return false; }
        if (ctx.usage.unscannable.count(refOg) != 0) { return false; }
        auto dit = ctx.fontDicts.find(refOg);
        if (dit == ctx.fontDicts.end()) { return false; }
        QPDFObjectHandle const& fdict = dit->second;
        std::set<unsigned> used = font6_used_codes(ctx, refOg);
        if (!used.empty()) { anyUsed = true; }
        QPDFObjectHandle desc, descriptor, fstream;
        std::set<unsigned> gids;
        if (!font6_resolve_cid_font(fdict, used, /*allowCidMapStream=*/true,
                                    desc, descriptor, fstream, gids)) {
            return false;
        }
        if (!fstream.isIndirect() || fstream.getObjGen() != fileOg) {
            return false;
        }
        outFile = fstream;
        outUnionGids.insert(gids.begin(), gids.end());
        if (descriptor.isIndirect()) {
            if (seenDescs.insert(descriptor.getObjGen()).second) {
                outDescriptors.push_back(descriptor);
            }
        } else {
            outDescriptors.push_back(descriptor);
        }
    }
    return anyUsed && !outUnionGids.empty() && !outDescriptors.empty();
}

/// 安全-Klassifikation EINES Font-Dicts: 0 = subsetting-safe, sonst der
/// dokumentierte Behalte-Grund (Codes siehe pdfcore.h).
int font6_classify(font6_context const& ctx, QPDFObjGen og,
                   QPDFObjectHandle const& dict)
{
    QPDFObjectHandle subtype = dict.getKey("/Subtype");
    if (subtype.isName() && subtype.getName() == "/Type3") { return 1; }
    if (ctx.protectedFonts.count(og) != 0) { return 2; }
    if (ctx.descendants.count(og) != 0) { return 3; }
    if (ctx.usage.unscannable.count(og) != 0) { return 5; }
    // Geteilte Fontprogramme bleiben ganz – außer L1 kann sie sicher als
    // gemeinsame CIDFontType2-Gruppe über die GID-Vereinigung subsetten.
    QPDFObjectHandle file = font5_file_stream(dict);
    if (!file.isNull() && file.isIndirect()) {
        QPDFObjGen fog = file.getObjGen();
        auto fit = ctx.fileRefs.find(fog);
        if (fit != ctx.fileRefs.end() && fit->second > 1) {
            std::set<unsigned> unionGids;
            std::vector<QPDFObjectHandle> descs;
            QPDFObjectHandle fhandle;
            if (!font6_shared_cid_group(ctx, fog, unionGids, descs, fhandle)) {
                return 4;
            }
        }
    }
    return 0;
}

} // namespace

int pdfcore_font_subset(pdfcore_document_t *doc,
                        long long min_bytes_saved_threshold,
                        pdfcore_font_subset_stats_t *stats)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return PDFCORE_ERR_OPEN; }
    if (stats) {
        stats->subsetted_fonts = 0;
        stats->kept_fonts = 0;
        stats->estimated_bytes_saved = 0;
    }
    try {
        font6_context ctx;
        if (!font6_build_context(doc, ctx)) { return PDFCORE_OK; }

        int subsetted = 0;
        int kept = 0;
        long long savedBytes = 0;
        std::set<QPDFObjGen> processedSharedFonts;
        for (auto const& entry : ctx.fontDicts) {
            QPDFObjGen og = entry.first;
            QPDFObjectHandle dict = entry.second;
            if (processedSharedFonts.count(og)) { ++subsetted; continue; }
            if (font6_classify(ctx, og, dict) != 0) { ++kept; continue; }
            QPDFObjectHandle file = font5_file_stream(dict);
            if (!file.isNull() && file.isIndirect()
                && ctx.fileRefs[file.getObjGen()] > 1) {
                QPDFObjGen fog = file.getObjGen();
                std::set<unsigned> unionGids;
                std::vector<QPDFObjectHandle> descs;
                QPDFObjectHandle fhandle;
                long long saved = 0;
                if (font6_shared_cid_group(ctx, fog, unionGids, descs, fhandle)
                    && font6_subset_shared_cid(doc->qpdf, fhandle, descs,
                                               unionGids,
                                               min_bytes_saved_threshold, saved)) {
                    processedSharedFonts.insert(ctx.fileReferrers[fog].begin(),
                                                ctx.fileReferrers[fog].end());
                    ++subsetted;
                    savedBytes += saved;
                } else {
                    ++kept;
                }
                continue;
            }
            long long saved = 0;
            if (font6_subset_one(doc->qpdf, dict,
                                 font6_used_codes(ctx, og),
                                 min_bytes_saved_threshold, saved)) {
                ++subsetted;
                savedBytes += saved;
            } else {
                ++kept;
            }
        }

        // --- NEVER-BREAK: Strukturprüfung nach allen Mutationen ------------
        if (subsetted > 0 && pdfcore_check(doc) != PDFCORE_OK) {
            return PDFCORE_ERR_CHECK_FAILED;
        }

        if (stats) {
            stats->subsetted_fonts = subsetted;
            stats->kept_fonts = kept;
            stats->estimated_bytes_saved = savedBytes;
        }
        return PDFCORE_OK;
    } catch (const QPDFExc&) {
        return PDFCORE_ERR_CHECK_FAILED;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

int pdfcore_font_subset_candidates(pdfcore_document_t *doc,
                                   long long min_bytes_saved_threshold,
                                   pdfcore_font_subset_candidate_t **out,
                                   int *count, int **out_pages,
                                   int *pages_count)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !out || !count || !out_pages || !pages_count) {
        return PDFCORE_ERR_OPEN;
    }
    *out = nullptr;
    *count = 0;
    *out_pages = nullptr;
    *pages_count = 0;
    try {
        font6_context ctx;
        if (!font6_build_context(doc, ctx)) { return PDFCORE_OK; }

        std::vector<pdfcore_font_subset_candidate_t> list;
        std::vector<int> flatPages;
        for (auto const& entry : ctx.fontDicts) {
            QPDFObjGen og = entry.first;
            QPDFObjectHandle dict = entry.second;
            pdfcore_font_subset_candidate_t item;
            std::memset(&item, 0, sizeof(item));
            item.obj_number = og.getObj();
            item.generation = og.getGen();

            int reason = font6_classify(ctx, og, dict);
            auto plannedFile = font5_file_stream(dict);
            if (reason == 0 && plannedFile.isIndirect()
                && ctx.fileRefs[plannedFile.getObjGen()] > 1) {
                reason = 4; // no independent per-font rollback for a shared group
            }
            item.reason_code = reason;
            item.subsettable = 0;
            item.estimated_bytes_saved = 0;
            item.original_program_bytes = 0;

            if (reason == 0) {
                // V2-8 (§14.1) – TROCKENPLANUNG: Whitelist, Benutzung und
                // hb-subset laufen vollständig; mutiert wird nicht (mutate =
                // false). Die Schätzung ist dieselbe wie bei der Ausführung
                // (Finding 11 – derselbe Code plant und fährt).
                long long saved = 0;
                long long original = 0;
                bool ok = false;
                QPDFObjectHandle file = font5_file_stream(dict);
                if (!file.isNull() && file.isIndirect()
                    && ctx.fileRefs[file.getObjGen()] > 1) {
                    std::set<unsigned> unionGids;
                    std::vector<QPDFObjectHandle> descs;
                    QPDFObjectHandle fhandle;
                    if (font6_shared_cid_group(ctx, file.getObjGen(),
                                               unionGids, descs, fhandle)) {
                        ok = font6_subset_shared_cid(doc->qpdf, fhandle, descs,
                                                     unionGids,
                                                     min_bytes_saved_threshold,
                                                     saved, /*mutate=*/false,
                                                     &original);
                    }
                } else {
                    ok = font6_subset_one(doc->qpdf, dict,
                                          font6_used_codes(ctx, og),
                                          min_bytes_saved_threshold, saved,
                                          /*mutate=*/false, &original);
                }
                if (ok) {
                    item.subsettable = 1;
                    item.reason_code = 0;
                    item.estimated_bytes_saved = saved;
                    item.original_program_bytes = original;
                } else {
                    item.reason_code = 6;
                }
            }

            // Seitenherkunft (§14.4) – Basis der Render-Stichprobe.
            item.page_first = static_cast<int>(flatPages.size());
            auto pit = ctx.usage.pages.find(og);
            if (pit != ctx.usage.pages.end()) {
                for (int p : pit->second) { flatPages.push_back(p); }
            }
            item.page_count
                = static_cast<int>(flatPages.size()) - item.page_first;
            list.push_back(item);
        }

        if (list.empty()) { return PDFCORE_OK; }
        *out = static_cast<pdfcore_font_subset_candidate_t *>(
            std::malloc(sizeof(pdfcore_font_subset_candidate_t)
                        * list.size()));
        if (!*out) { return PDFCORE_ERR_INTERNAL; }
        std::memcpy(*out, list.data(),
                    sizeof(pdfcore_font_subset_candidate_t) * list.size());
        *count = static_cast<int>(list.size());
        if (!flatPages.empty()) {
            *out_pages = static_cast<int *>(
                std::malloc(sizeof(int) * flatPages.size()));
            if (!*out_pages) {
                std::free(*out);
                *out = nullptr;
                *count = 0;
                return PDFCORE_ERR_INTERNAL;
            }
            std::memcpy(*out_pages, flatPages.data(),
                        sizeof(int) * flatPages.size());
            *pages_count = static_cast<int>(flatPages.size());
        }
        return PDFCORE_OK;
    } catch (const QPDFExc&) {
        return PDFCORE_ERR_CHECK_FAILED;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

void pdfcore_font_subset_candidates_free(pdfcore_font_subset_candidate_t *out,
                                         int *pages)
{
    PDFCORE_GUARD_BEGIN
    std::free(out);
    std::free(pages);
    PDFCORE_GUARD_END_VOID
}

int pdfcore_font_subset_selected(pdfcore_document_t *doc,
                                 const int *obj_numbers, const int *generations,
                                 int count, pdfcore_font_subset_stats_t *stats)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return PDFCORE_ERR_OPEN; }
    if (count > 0 && (!obj_numbers || !generations)) {
        return PDFCORE_ERR_OPEN;
    }
    if (stats) {
        stats->subsetted_fonts = 0;
        stats->kept_fonts = 0;
        stats->estimated_bytes_saved = 0;
    }
    try {
        font6_context ctx;
        if (!font6_build_context(doc, ctx)) { return PDFCORE_OK; }

        int subsetted = 0;
        int kept = 0;
        long long savedBytes = 0;
        std::set<QPDFObjGen> processedSharedFonts;
        std::set<QPDFObjGen> selectedFonts;
        for (int i = 0; i < count; ++i) {
            selectedFonts.insert(QPDFObjGen(obj_numbers[i], generations[i]));
        }
        for (int i = 0; i < count; ++i) {
            QPDFObjGen og(obj_numbers[i], generations[i]);
            if (processedSharedFonts.count(og)) { ++subsetted; continue; }
            auto it = ctx.fontDicts.find(og);
            QPDFObjectHandle dict;
            if (it != ctx.fontDicts.end()) {
                dict = it->second;
            } else {
                // Objektidentität ist gedriftet (Dedup/Font-Merge zwischen
                // Planung und Ausführung) oder verwaist: wenn das Font-Dict
                // bereits von Dedup/Font-Audit eliminiert wurde (nicht mehr
                // erreichbar), zählt es im Batch nicht als Fehler.
                dict = doc->qpdf.getObjectByObjGen(og);
                if (!font5_is_font_dict(dict)) { ++kept; continue; }
                if (!ctx.reachable.count(og)) { ++subsetted; continue; }
            }
            if (font6_classify(ctx, og, dict) != 0) { ++kept; continue; }
            QPDFObjectHandle file = font5_file_stream(dict);
            if (!file.isNull() && file.isIndirect()
                && ctx.fileRefs[file.getObjGen()] > 1) {
                QPDFObjGen fog = file.getObjGen();
                bool allSelected = true;
                for (auto const& ref : ctx.fileReferrers[fog]) {
                    if (!selectedFonts.count(ref)) { allSelected = false; break; }
                }
                if (!allSelected) { ++kept; continue; }
                std::set<unsigned> unionGids;
                std::vector<QPDFObjectHandle> descs;
                QPDFObjectHandle fhandle;
                long long saved = 0;
                if (font6_shared_cid_group(ctx, fog, unionGids, descs, fhandle)
                    && font6_subset_shared_cid(doc->qpdf, fhandle, descs,
                                               unionGids, 0, saved)) {
                    processedSharedFonts.insert(ctx.fileReferrers[fog].begin(),
                                                ctx.fileReferrers[fog].end());
                    ++subsetted;
                    savedBytes += saved;
                } else {
                    ++kept;
                }
                continue;
            }
            long long saved = 0;
            // Schwellwert 0: Die Aktivierungspolitik (§14.3) hat der Plan
            // bereits entschieden; hier zählt nur noch der Never-Grow-Schutz
            // des Kernels selbst.
            if (font6_subset_one(doc->qpdf, dict,
                                 font6_used_codes(ctx, og), 0, saved)) {
                ++subsetted;
                savedBytes += saved;
            } else {
                ++kept;
            }
        }

        // --- NEVER-BREAK: Strukturprüfung nach allen Mutationen ------------
        if (subsetted > 0 && pdfcore_check(doc) != PDFCORE_OK) {
            return PDFCORE_ERR_CHECK_FAILED;
        }

        if (stats) {
            stats->subsetted_fonts = subsetted;
            stats->kept_fonts = kept;
            stats->estimated_bytes_saved = savedBytes;
        }
        return PDFCORE_OK;
    } catch (const QPDFExc&) {
        return PDFCORE_ERR_CHECK_FAILED;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

// ============================================================================
// Phase V2-8 (Masterplan §14.6) – Resource GC.
// Mechanik und Schutzregeln siehe pdfcore.h (pdfcore_remove_unused_resources).
// ============================================================================

namespace {

/// Kategorien der Resource-Map und ihre zugehörigen Operatoren. Font-Maps
/// gehören bewusst NICHT dazu – die Unused-Font-GC ist Phase 5a (§14.6
/// Inventarliste nennt Font, aber der Font-GC-Pass deckt sie bereits ab;
/// zwei Beräumungen derselben Maps wären Doppelbuchung).
enum rgc_category {
    rgc_xobject = 0,
    rgc_extgstate,
    rgc_colorspace,
    rgc_pattern,
    rgc_shading,
    rgc_properties,
    rgc_category_count
};

char const* rgc_category_key(rgc_category c)
{
    switch (c) {
    case rgc_xobject: return "/XObject";
    case rgc_extgstate: return "/ExtGState";
    case rgc_colorspace: return "/ColorSpace";
    case rgc_pattern: return "/Pattern";
    case rgc_shading: return "/Shading";
    case rgc_properties: return "/Properties";
    default: return "";
    }
}

/// EIN Sub-Map-Bucket: identische Maps (indirekt per ObjGen, direkt per
/// kanonischem Serial – Muster des Font-GC) teilen die Benutzung; Removal
/// erfolgt je Kopie. allScanned=false schützt den ganzen Bucket.
struct rgc_bucket {
    std::vector<QPDFObjectHandle> maps;
    // Identität der registrierten Kopien: Jeder Verbraucher registriert
    // seine Maps erneut (Seite, Annotation, jede Form-Ebene) – dieselbe
    // Map-Instanz zweimal zu beräumen ist ein No-op, kostete aber je
    // Registrierung einen getKeys()-Lauf. `maps` hält die Objekte am Leben,
    // die Zeiger bleiben deshalb eindeutig.
    std::set<QPDFObject const*> mapIdentities;
    std::set<std::string> usedNames;
    bool allScanned = true;
};

/// Bucket-Key-Memo für DIREKTE Maps (kanonischer Serial, siehe
/// rgc_bucket_key). Der Walk mutiert nichts, ein einmal berechneter Key
/// bleibt bis zur Beräumung gültig. `keepAlive` verhindert, dass ein
/// freigegebenes Objekt seinen Zeiger an ein anderes vererbt.
struct rgc_key_memo_entry {
    QPDFObjectHandle keepAlive;
    std::string key;
    bool ok = false;
};

/// Scan-Zustand EINES Walks: Buckets je Kategorie + Schutz.
struct rgc_walk {
    // [Kategorie][BucketKey] → Bucket
    std::map<std::string, rgc_bucket> buckets[rgc_category_count];
    std::set<std::string> visitedConsumers;
    std::map<QPDFObject const*, rgc_key_memo_entry> directKeyMemo;
    bool protectProperties = false;   // StructTreeRoot / OCProperties / OC
};

/// Identität eines Objekts (geteiltes QPDFObject hinter dem Handle).
QPDFObject const* rgc_identity(QPDFObjectHandle const& h)
{
    QPDFObjectHandle copy = h;   // getObj() ist nicht const
    return copy.getObj().get();
}

/// Bucket-Key einer Map (indirekt per ObjGen, direkt per kanonischem Serial).
bool rgc_bucket_key(QPDFObjectHandle const& sub, std::string& out,
                    rgc_walk& w)
{
    if (sub.isIndirect()) {
        out = "I:" + std::to_string(sub.getObjectID())
            + ":" + std::to_string(sub.getGeneration());
        return true;
    }
    // Direkte Map: kanonischer Serial, einmal je Objektinstanz. Tief
    // geschachtelte Formen erben dieselbe direkte Map über viele Ebenen –
    // ohne Memo serialisierte jeder Besuch sie mehrfach neu.
    QPDFObject const* id = rgc_identity(sub);
    if (id) {
        auto it = w.directKeyMemo.find(id);
        if (it != w.directKeyMemo.end()) {
            if (!it->second.ok) { return false; }
            out = it->second.key;
            return true;
        }
    }
    std::string serial;
    bool ok = dedup_canonical(sub, 0, serial, true);
    if (ok) { out = "S:" + serial; }
    if (id) {
        rgc_key_memo_entry& entry = w.directKeyMemo[id];
        entry.keepAlive = sub;
        entry.ok = ok;
        if (ok) { entry.key = out; }
    }
    return ok;
}

/// Registriert die Sub-Maps EINES Resources-Dict in den Buckets.
/// Rückgabe false = eine Map war nicht sicher vergleichbar (fremder Typ,
/// nicht kanonisierbar) – der Aufrufer behandelt den Verbraucher dann als
/// unscanbar (alle Buckets dieses Verbrauchers bleiben stehen).
bool rgc_register_maps(QPDFObjectHandle const& resources, rgc_walk& w)
{
    for (int c = 0; c < rgc_category_count; ++c) {
        QPDFObjectHandle sub = resources.getKey(rgc_category_key(
            static_cast<rgc_category>(c)));
        if (sub.isNull()) { continue; }
        if (!sub.isDictionary()) { return false; }
        std::string key;
        if (!rgc_bucket_key(sub, key, w)) { return false; }
        rgc_bucket& bucket = w.buckets[c][key];
        QPDFObject const* id = rgc_identity(sub);
        if (!id || bucket.mapIdentities.insert(id).second) {
            bucket.maps.push_back(sub);
        }
    }
    return true;
}

/// Markiert alle Buckets eines Resources-Dicts als unscanbar (Schutz).
void rgc_protect_maps(QPDFObjectHandle const& resources, rgc_walk& w)
{
    for (int c = 0; c < rgc_category_count; ++c) {
        QPDFObjectHandle sub = resources.getKey(rgc_category_key(
            static_cast<rgc_category>(c)));
        if (!sub.isDictionary()) { continue; }
        std::string key;
        if (!rgc_bucket_key(sub, key, w)) { continue; }
        auto it = w.buckets[c].find(key);
        if (it != w.buckets[c].end()) { it->second.allScanned = false; }
    }
}

/// Normalisierter Map-Schlüssel (ohne führendes '/') – die Content-Scanner
/// liefern Namen ohne Slash, getKeys() mit.
std::string rgc_name(std::string const& raw)
{
    std::string out = raw;
    if (!out.empty() && out.front() == '/') { out.erase(out.begin()); }
    return out;
}

/// Buchet eine Benutzung. Leerer Name → nichts zu tun.
void rgc_mark(rgc_walk& w, rgc_category c, std::string const& mapKey,
              std::string const& name)
{
    if (name.empty()) { return; }
    auto it = w.buckets[c].find(mapKey);
    if (it == w.buckets[c].end()) { return; }
    it->second.usedNames.insert(name);
}

// Vorwärtsdeklaration – Do-/SMask-/Pattern-Rekursion.
bool rgc_walk_consumer(std::vector<QPDFObjectHandle> const& contents,
                       QPDFObjectHandle const& resources, rgc_walk& w,
                       int depth);

/// Rekursive Nutzungsaufnahme aus BENUTZTEN Ressourcen-Objekten:
/// Form-XObjects (Content + eigene/ererbte /Resources), ExtGState-SMask-
/// Gruppen (/G), tiling Patterns (PatternType 1, eigene /Resources und
/// zeichnender Content). NUR BENUTZTE Einträge werden rekuriert –
/// unbenutzte werden ohnehin entfernt, ihre Maps brauchen keine
/// Nutzungsbuchung.
void rgc_walk_object(QPDFObjectHandle const& obj,
                     QPDFObjectHandle const& inheritedResources,
                     rgc_walk& w, int depth)
{
    if (depth > 16) { return; }
    try {
        if (obj.isStream()) {
            QPDFObjectHandle dict = dict_of(obj);
            QPDFObjectHandle subtype = dict.getKey("/Subtype");
            bool isForm = subtype.isName() && subtype.getName() == "/Form";
            // Tiling-Patterns zeichnen eigenen Content und tragen eigene
            // /Resources – ihre Nutzung muss genauso mitgebucht werden.
            QPDFObjectHandle patternType = dict.getKey("/PatternType");
            bool isTiling = patternType.isInteger()
                && patternType.getIntValue() == 1;
            QPDFObjectHandle res = dict.getKey("/Resources");
            if (!res.isNull() && !res.isDictionary()) {
                res = QPDFObjectHandle::newNull();
            }
            if (res.isNull()) { res = inheritedResources; }   // Namensraum erben
            if ((isForm || isTiling) && res.isDictionary()) {
                rgc_register_maps(res, w);
                std::vector<QPDFObjectHandle> one = { obj };
                rgc_walk_consumer(one, res, w, depth + 1);
            }
            return;
        }
        if (obj.isDictionary()) {
            // ExtGState: /SMask → /G (Form-Gruppe) weiterlaufen.
            QPDFObjectHandle smask = obj.getKey("/SMask");
            if (smask.isDictionary()) {
                QPDFObjectHandle group = smask.getKey("/G");
                if (group.isStream()) {
                    rgc_walk_object(group, QPDFObjectHandle::newNull(),
                                    w, depth + 1);
                }
            }
            return;
        }
    } catch (...) {
        // Fehlerhaftes Einzelobjekt: konservativ abbrechen, ohne zu mutieren.
    }
}

/// Tokenisiert Content-Bytes auf Ressourcen-Nutzung. Andere Operatoren als
/// die Kategorien-Operatoren werden übersprungen; Namen landen erst bei den
/// Operatoren in den Buckets. Muster der Text-Scanner (Strings/Dicts
/// überspringen, letzter Name je Token) – bewusst großzügig bei sc(n): Der
/// letzte Name-Operand davor wird als mögliche Pattern-Nutzung gebucht
/// (überprotektiv, nie zu wenig).
/// Rückgabe wie font5_scan_tokens (Masterplan D2).
bool rgc_scan_tokens(std::string const& bytes,
                     std::string const mapKeys[rgc_category_count],
                     rgc_walk& w)
{
    size_t i = 0;
    size_t const n = bytes.size();
    std::string lastName;
    bool lastNameIsName = false;

    auto markName = [&](rgc_category c) {
        if (lastNameIsName) { rgc_mark(w, c, mapKeys[c], lastName); }
    };

    while (i < n) {
        unsigned char ch = static_cast<unsigned char>(bytes[i]);
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f'
            || ch == 0) {
            ++i;
            continue;
        }
        if (ch == '%') {
            while (i < n && bytes[i] != '\n' && bytes[i] != '\r') { ++i; }
            continue;
        }
        if (ch == '/') {
            size_t start = ++i;
            while (i < n) {
                unsigned char c = static_cast<unsigned char>(bytes[i]);
                bool delim = (c == ' ' || c == '\t' || c == '\n' || c == '\r'
                    || c == '\f' || c == 0 || c == '/' || c == '(' || c == ')'
                    || c == '<' || c == '>' || c == '[' || c == ']' || c == '{'
                    || c == '}' || c == '%');
                if (delim) { break; }
                ++i;
            }
            lastName = pdf_name_decode(bytes.substr(start, i - start));
            lastNameIsName = true;
            continue;
        }
        if (ch == '(') {
            std::string s;
            font6_read_literal(bytes, i, n, s);
            lastNameIsName = false;
            continue;
        }
        if (ch == '<') {
            if (i + 1 < n && bytes[i + 1] == '<') {
                int dictDepth = 1;
                i += 2;
                while (i < n && dictDepth > 0) {
                    if (bytes[i] == '<' && i + 1 < n && bytes[i + 1] == '<') {
                        ++dictDepth; i += 2;
                    } else if (bytes[i] == '>' && i + 1 < n
                               && bytes[i + 1] == '>') {
                        --dictDepth; i += 2;
                    } else { ++i; }
                }
                lastNameIsName = false;
                continue;
            }
            while (i < n && bytes[i] != '>') { ++i; }
            if (i < n) { ++i; }
            lastNameIsName = false;
            continue;
        }
        if (ch == '>' || ch == '[' || ch == ']' || ch == '{' || ch == '}') {
            ++i;
            lastNameIsName = false;
            continue;
        }
        if ((ch >= '0' && ch <= '9') || ch == '+' || ch == '-' || ch == '.') {
            while (i < n) {
                char c = bytes[i];
                if ((c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.'
                    || c == 'e' || c == 'E') {
                    ++i;
                } else {
                    break;
                }
            }
            lastNameIsName = false;
            continue;
        }
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')
            || ch == '\'' || ch == '"' || ch == '*') {
            size_t start = i;
            while (i < n) {
                char c = bytes[i];
                bool tokenChar = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
                    || (c >= '0' && c <= '9') || c == '*' || c == '\''
                    || c == '"' || static_cast<unsigned char>(c) >= 128;
                if (!tokenChar) { break; }
                ++i;
            }
            std::string op = bytes.substr(start, i - start);
            if (op == "BI") {
                for (auto const& name : inline_image_colorspace_names(bytes, i)) {
                    rgc_mark(w, rgc_colorspace, mapKeys[rgc_colorspace], name);
                }
                if (!pdfcore_skip_inline_image(bytes, i)) { return false; }
                lastNameIsName = false;
                continue;
            }
            if (op == "Do") { markName(rgc_xobject); }
            else if (op == "gs") { markName(rgc_extgstate); }
            else if (op == "sh") { markName(rgc_shading); }
            else if (op == "cs" || op == "CS") { markName(rgc_colorspace); }
            else if (op == "scn" || op == "SCN" || op == "sc" || op == "SC") {
                markName(rgc_pattern);
            } else if (op == "BDC" || op == "DP") {
                markName(rgc_properties);
            }
            lastNameIsName = false;
            continue;
        }
        ++i;
    }
    return true;
}

/// Auflösen EINES Verbrauchers: Content scannen (Konkatenations-Regel des
/// V2-5-Fix), Namen über die Kategorie-Maps buchen, benutzte Formen
/// rekursiv auflösen. Liefert die Scan-Vollständigkeit.
bool rgc_walk_consumer(std::vector<QPDFObjectHandle> const& contents,
                       QPDFObjectHandle const& resources, rgc_walk& w,
                       int depth)
{
    if (depth > 16) { return false; }
    if (resources.isNull() || !resources.isDictionary()) { return true; }
    if (!rgc_register_maps(resources, w)) { return false; }

    // Bucket-Keys dieses Verbrauchers (für die Buchung der Namen).
    std::string mapKeys[rgc_category_count];
    bool keysOk = true;
    for (int c = 0; c < rgc_category_count; ++c) {
        QPDFObjectHandle sub = resources.getKey(rgc_category_key(
            static_cast<rgc_category>(c)));
        if (!sub.isDictionary()) { continue; }
        if (!rgc_bucket_key(sub, mapKeys[c], w)) { keysOk = false; }
    }

    // A shared Form can occur under different inherited resource maps.
    // Cache the ordered content identities together with all effective map
    // keys, never the Form identity alone. Mark before descent to break cycles.
    std::string consumerKey;
    bool cacheable = keysOk && !contents.empty();
    for (auto const& stream : contents) {
        if (!stream.isIndirect()) { cacheable = false; break; }
        consumerKey += std::to_string(stream.getObjectID()) + ":"
            + std::to_string(stream.getGeneration()) + ";";
    }
    for (auto const& key : mapKeys) {
        consumerKey += std::to_string(key.size()) + ":" + key;
    }
    if (cacheable && !w.visitedConsumers.insert(consumerKey).second) {
        return true;
    }

    // Content konkatenieren (V2-5: Zustände dürfen Array-Grenzen teilen;
    // V2-8: nur vollständig auflösbare Filterketten sind scanbar).
    std::string bytes;
    bool scanned = true;
    for (auto const& stream : contents) {
        std::string part;
        if (!stream.isStream()
            || !font6_content_stream_bytes(stream, part)) {
            scanned = false;
            continue;
        }
        if (part.empty()) { continue; }
        if (!bytes.empty()) { bytes.push_back(' '); }
        if (bytes.size() + part.size() > font5_concat_budget_bytes) {
            scanned = false;
            break;
        }
        bytes += part;
    }
    if (!bytes.empty() && keysOk && !rgc_scan_tokens(bytes, mapKeys, w)) {
        scanned = false;
    }

    if (!scanned || !keysOk) {
        rgc_protect_maps(resources, w);
        return false;
    }

    // Benutzte Einträge rekursiv auflösen (Formen, SMask-Gruppen, tiling
    // Patterns) – deren Maps brauchen ihre eigene Nutzungsbuchung.
    if (keysOk) {
        for (int c = 0; c < rgc_category_count; ++c) {
            auto it = w.buckets[c].find(mapKeys[c]);
            if (it == w.buckets[c].end() || it->second.usedNames.empty()) {
                continue;
            }
            QPDFObjectHandle sub = resources.getKey(rgc_category_key(
                static_cast<rgc_category>(c)));
            if (!sub.isDictionary()) { continue; }
            for (auto const& name : it->second.usedNames) {
                QPDFObjectHandle value = sub.getKey("/" + name);
                if (!value.isIndirect()) { continue; }
                rgc_walk_object(value, resources, w, depth + 1);
            }
        }
    }
    return scanned;
}

/// Rohbytes eines entfernteten Werts schätzen: Streams direkt, in Arrays/
/// Dicts indirekte Stream-Kinder (z. B. [/ICCBased …]-Farbräume).
long long rgc_estimate_bytes(QPDFObjectHandle const& value, int depth)
{
    if (depth > 8) { return 0; }
    try {
        if (value.isStream()) {
            QPDFObjectHandle stream = value;   // getRawStreamData ist nicht const
            std::shared_ptr<Buffer> raw = stream.getRawStreamData();
            return raw ? static_cast<long long>(raw->getSize()) : 0;
        }
        if (value.isArray()) {
            long long total = 0;
            for (auto const& item : value.getArrayAsVector()) {
                total += rgc_estimate_bytes(item, depth + 1);
            }
            return total;
        }
        if (value.isDictionary()) {
            long long total = 0;
            std::set<std::string> const keys = value.getKeys();
            for (auto const& key : keys) {
                total += rgc_estimate_bytes(value.getKey(key), depth + 1);
            }
            return total;
        }
    } catch (...) {
        return 0;
    }
    return 0;
}

} // namespace

int pdfcore_remove_unused_resources(pdfcore_document_t *doc,
                                    pdfcore_resource_gc_stats_t *stats)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return PDFCORE_ERR_OPEN; }
    if (stats) {
        stats->xobjects_removed = 0;
        stats->extgstates_removed = 0;
        stats->colorspaces_removed = 0;
        stats->patterns_removed = 0;
        stats->shadings_removed = 0;
        stats->properties_removed = 0;
        stats->estimated_bytes_saved = 0;
    }
    try {
        // Fallback: verschlüsselte Dokumente bleiben unangetastet.
        if (doc->qpdf.getTrailer().hasKey("/Encrypt")) { return PDFCORE_OK; }

        QPDFObjectHandle root = doc->qpdf.getRoot();

        rgc_walk w;
        // Struktur-Tagging und optionale Inhalte referenzieren Properties
        // auf Wegen, die kein BDC-Name abdeckt (MCID-/OC-Vertrag) – solche
        // Dokumente behalten ihre Properties-Maps KOMPLETT.
        if (root.hasKey("/StructTreeRoot") || root.hasKey("/OCProperties")) {
            w.protectProperties = true;
        }

        // /AcroForm/DR: Feld-DA-Strings nutzen die Map ohne Seitenevent –
        // die Default-Ressourcen bleiben grundsätzlich unberäumt.
        {
            QPDFObjectHandle acro = root.getKey("/AcroForm");
            if (acro.isDictionary()) {
                QPDFObjectHandle dr = acro.getKey("/DR");
                if (dr.isDictionary()) {
                    // Registrieren + sofort schützen: Benutzung bleibt leer.
                    if (rgc_register_maps(dr, w)) {
                        rgc_protect_maps(dr, w);
                    }
                }
            }
        }

        // OC-Beliebigkeit: Ein /OC auf EINEM erreichbaren XObject schützt
        // ALLE Properties-Maps (der Marker lebt dort). Strukturierte
        // Erreichbarkeitsanalyse lohnt den Aufwand nicht.
        if (!w.protectProperties) {
            std::vector<QPDFPageObjectHelper> pages =
                QPDFPageDocumentHelper(doc->qpdf).getAllPages();
            bool ocFound = false;
            for (auto const& ph : pages) {
                QPDFObjectHandle page = ph.getObjectHandle();
                QPDFObjectHandle res = font5_inherited_resources(page);
                if (!res.isDictionary()) { continue; }
                QPDFObjectHandle xo = res.getKey("/XObject");
                if (!xo.isDictionary()) { continue; }
                std::set<std::string> const keys = xo.getKeys();
                for (auto const& name : keys) {
                    QPDFObjectHandle value = xo.getKey(name);
                    if (value.isStream() && dict_of(value).hasKey("/OC")) {
                        ocFound = true;
                        break;
                    }
                }
                if (ocFound) { break; }
            }
            if (ocFound) { w.protectProperties = true; }
        }

        // Verbraucher ablaufen: Seiten (inkl. Vererbung), Annotations-
        // Appearances, Type3-CharProcs. Formen rekursiert rgc_walk_consumer
        // selbst über Do.
        {
            std::vector<QPDFPageObjectHelper> pages =
                QPDFPageDocumentHelper(doc->qpdf).getAllPages();
            for (auto const& ph : pages) {
                QPDFObjectHandle page = ph.getObjectHandle();
                QPDFObjectHandle resources = font5_inherited_resources(page);
                if (!resources.isNull() && !resources.isDictionary()) {
                    resources = QPDFObjectHandle::newNull();
                }
                rgc_walk_consumer(font5_page_contents(page), resources, w, 0);

                QPDFObjectHandle annots = page.getKey("/Annots");
                if (!annots.isArray()) { continue; }
                for (auto const& annot : annots.getArrayAsVector()) {
                    if (!annot.isDictionary()) { continue; }
                    QPDFObjectHandle ap = annot.getKey("/AP");
                    if (!ap.isDictionary()) { continue; }
                    for (char const* key : { "/N", "/D", "/R" }) {
                        QPDFObjectHandle appearance = ap.getKey(key);
                        std::vector<QPDFObjectHandle> streams;
                        if (appearance.isStream()) {
                            streams.push_back(appearance);
                        } else if (appearance.isArray()) {
                            for (auto const& item :
                                 appearance.getArrayAsVector()) {
                                if (item.isStream()) { streams.push_back(item); }
                            }
                        } else if (appearance.isDictionary()) {
                            // Zustände (/Yes, /Off): Teilen sie sich /Resources
                            // mit der Seite, darf ihre Nutzung nicht fehlen.
                            for (auto const& state : appearance.getKeys()) {
                                QPDFObjectHandle item = appearance.getKey(state);
                                if (item.isStream()) { streams.push_back(item); }
                            }
                        }
                        for (auto const& stream : streams) {
                            QPDFObjectHandle own =
                                dict_of(stream).getKey("/Resources");
                            if (!own.isNull() && !own.isDictionary()) {
                                own = QPDFObjectHandle::newNull();
                            }
                            if (own.isNull()) { own = resources; }
                            std::vector<QPDFObjectHandle> one = { stream };
                            rgc_walk_consumer(one, own, w, 1);
                        }
                    }
                }
            }
            // Type3-CharProcs können gs/Do nutzen – mitzählen.
            std::vector<QPDFObjectHandle> objects = doc->qpdf.getAllObjects();
            for (auto const& obj : objects) {
                if (!font5_is_font_dict(obj)) { continue; }
                QPDFObjectHandle subtype = obj.getKey("/Subtype");
                if (!(subtype.isName() && subtype.getName() == "/Type3")) {
                    continue;
                }
                QPDFObjectHandle res = obj.getKey("/Resources");
                if (!res.isNull() && !res.isDictionary()) {
                    res = QPDFObjectHandle::newNull();
                }
                std::vector<QPDFObjectHandle> charProcs;
                QPDFObjectHandle cp = obj.getKey("/CharProcs");
                if (cp.isDictionary()) {
                    std::set<std::string> const keys = cp.getKeys();
                    for (auto const& name : keys) {
                        QPDFObjectHandle proc = cp.getKey(name);
                        if (proc.isStream()) { charProcs.push_back(proc); }
                    }
                }
                rgc_walk_consumer(charProcs, res, w, 1);
            }
        }

        // Beräumen: nur vollständig gescannte Buckets; Properties je nach
        // Schutzpolitik. Font-Maps gehören nicht zu den Kategorien.
        int *counters[rgc_category_count] = {
            stats ? &stats->xobjects_removed : nullptr,
            stats ? &stats->extgstates_removed : nullptr,
            stats ? &stats->colorspaces_removed : nullptr,
            stats ? &stats->patterns_removed : nullptr,
            stats ? &stats->shadings_removed : nullptr,
            stats ? &stats->properties_removed : nullptr,
        };
        long long savedBytes = 0;
        for (int c = 0; c < rgc_category_count; ++c) {
            if (c == rgc_properties && w.protectProperties) { continue; }
            for (auto& pair : w.buckets[c]) {
                rgc_bucket& bucket = pair.second;
                if (!bucket.allScanned) { continue; }
                for (auto& map : bucket.maps) {
                    if (!map.isDictionary()) { continue; }
                    std::set<std::string> const keys = map.getKeys();
                    for (auto const& key : keys) {
                        if (bucket.usedNames.count(rgc_name(key)) != 0) {
                            continue;
                        }
                        // Masterplan D2: Die Default-Farbräume nennt nie ein
                        // Operator – sie gelten implizit für jedes
                        // Device-Bild der Seite. Nie entfernen.
                        if (c == rgc_colorspace
                            && (key == "/DefaultGray" || key == "/DefaultRGB"
                                || key == "/DefaultCMYK")) {
                            continue;
                        }
                        QPDFObjectHandle value = map.getKey(key);
                        savedBytes += rgc_estimate_bytes(value, 0);
                        map.removeKey(key);
                        if (counters[c]) { *counters[c] += 1; }
                    }
                }
            }
        }

        if (stats) {
            stats->estimated_bytes_saved = savedBytes;
        }
        return PDFCORE_OK;
    } catch (const QPDFExc&) {
        return PDFCORE_ERR_CHECK_FAILED;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

// ============================================================================
// Phase V2-1 (Masterplan §7.5) – Native Byte-Attribution.
// Definitionen und Klassifikationsreihenfolge siehe pdfcore.h. Der Grad an
// Genauigkeit ist bewusst „deterministisch und dokumentiert", nicht
// „vollständig": Jede Kategorie ist vor und nach einem Pass auf DEMSELBEN
// Dokument mit derselben Definition messbar.
// ============================================================================

namespace {

/* Terminale Bildklasse anhand der /Filter-Kette (letzte bekannte Filter
 * entscheidet, ASCII-Transportfilter werden übergangen) – Muster wie
 * image_filter_key in Scripts/byte-attribution.py. */
char const* space_image_class(QPDFObjectHandle dict)
{
    QPDFObjectHandle f = dict.getKey("/Filter");
    std::vector<std::string> filters;
    if (f.isName()) {
        filters.push_back(f.getName());
    } else if (f.isArray()) {
        for (auto const& item : f.getArrayAsVector()) {
            if (item.isName()) { filters.push_back(item.getName()); }
        }
    }
    for (auto it = filters.rbegin(); it != filters.rend(); ++it) {
        if (*it == "/DCTDecode") { return "jpeg"; }
        if (*it == "/JPXDecode") { return "jpx"; }
        if (*it == "/CCITTFaxDecode") { return "ccitt"; }
        if (*it == "/JBIG2Decode") { return "jbig2"; }
        if (*it == "/FlateDecode") { return "flate_image"; }
    }
    return "other_image";
}

/* Objekt-IDs aller /Contents-Streams der Seiten (direkt oder Array,
 * indirekte Auflösung). Nicht erreichbare Verweise fallen still weg –
 * sie tragen ohnehin keine Bytes. */
void collect_page_content_ids(QPDF& qpdf, std::set<QPDFObjGen>& out)
{
    for (auto& page : qpdf.getAllPages()) {
        try {
            QPDFObjectHandle contents = page.getKey("/Contents");
            // Indirekte Objekte löst qpdf transparent auf: isStream() gilt
            // dem referenzierten Objekt, getObjGen() dessen Identität.
            if (contents.isStream()) {
                out.insert(contents.getObjGen());
                continue;
            }
            if (!contents.isArray()) { continue; }
            for (auto const& item : contents.getArrayAsVector()) {
                if (item.isStream()) { out.insert(item.getObjGen()); }
            }
        } catch (...) {
            // Einzelne defekte Seite: Der Rest des Dokuments bleibt messbar.
        }
    }
}

} // namespace

// MARK: - Content-Stream-Minify (verlustfrei, Whitelist-Regeln)
//
// Kompaktiert Seiten-/Contents- und Form-XObject-Streams OHNE jede
// semantische Änderung – ausschließlich:
//   1. Whitespace-Minimierung (ein Space nur dort, wo die Grammatik ihn
//      zum Trennen braucht; Kommentare bleiben unangetastet).
//   2. Zahlen-Normalisierung (Trailing-Nullen, führendes +, führende
//      Nullen – strikt wertexakt, niemals gerundet).
//   3. Leere `q Q`-Paare streichen (Graphics-State-Push/Pop ohne Inhalt
//      ist beweisbar ein No-op).
//
// Alles andere (Operatoren, Operanden-Reihenfolge, Strings, Inline-Images,
// Dictionaries, cm-Faltung, Kommentar-Entfernung) ist bewusst NICHT
// enthalten. Unbekannte Bytes, Inline-Image-Fehlformen, Streams über dem
// Größen-Cap oder ohne Größenvorteil bleiben unangetastet (fail-closed pro
// Stream). Nur Filterketten ohne Filter oder mit EINEM /FlateDecode ohne
// /DecodeParms – alles andere kann die Bridge nicht byteexakt
// zurückschreiben und wird übersprungen (der qpdf-Struktur-Pass packt es
// ohnehin mit Level 9 nach).

namespace {

/// Token-Typen des Minify-Parsers. Strings/Hex/Dicts/Arrays/Inline-Images
/// und Kommentare sind opake Einheiten (verbatim kopiert); nur Zahlen werden
/// normalisiert, nur Top-Level-Operatoren q/Q gefiltert.
enum class MinTok { Num, Op, Name, Str, Hex, Dict, Arr, Inline, Comment };

struct MinToken {
    MinTok type;
    std::string text;
};

/// Bedarf ein Space zwischen zwei Tokens? Alphanumerische Tokens
/// (Zahl/Operator/Name) sowie Inline-Images (enden auf "EI", beginnen mit
/// "BI" – beides Buchstaben!) können miteinander verschmelzen – alles, was
/// mit einem Delimiter beginnt oder endet (Strings, Hex, Dicts, Arrays,
/// Kommentare, Namen nach '/'), trennt sich selbst.
bool minNeedSpace(MinTok prev, MinTok cur)
{
    bool prevAlpha = (prev == MinTok::Num || prev == MinTok::Op
                      || prev == MinTok::Name || prev == MinTok::Inline);
    bool curAlpha = (cur == MinTok::Num || cur == MinTok::Op
                     || cur == MinTok::Inline);
    return prevAlpha && curAlpha;
}

bool minIsWs(unsigned char ch)
{
    return ch == 0 || ch == 9 || ch == 10 || ch == 12 || ch == 13
        || ch == 32;
}

bool minIsDelim(unsigned char ch)
{
    switch (ch) {
    case 0: case 9: case 10: case 12: case 13: case 32:
    case '(': case ')': case '<': case '>': case '[': case ']':
    case '{': case '}': case '/': case '%':
        return true;
    default:
        return false;
    }
}

bool minIsOpChar(unsigned char ch)
{
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')
        || (ch >= '0' && ch <= '9') || ch == '*' || ch == '\''
        || ch == '"';
}

/// Wertexakte Zahlen-Normalisierung: führendes +, führende Nullen und
/// Trailing-Nullen fallen; gerundet wird nie. Länger als das Original wird
/// es nie – sonst gilt das Original.
bool minNormNumber(std::string const& t, std::string& out)
{
    size_t i = 0;
    bool neg = false;
    if (i < t.size() && (t[i] == '+' || t[i] == '-')) {
        neg = (t[i] == '-');
        ++i;
    }
    size_t intStart = i;
    while (i < t.size() && t[i] >= '0' && t[i] <= '9') { ++i; }
    std::string intPart = t.substr(intStart, i - intStart);
    std::string fracPart;
    if (i < t.size() && t[i] == '.') {
        ++i;
        size_t fracStart = i;
        while (i < t.size() && t[i] >= '0' && t[i] <= '9') { ++i; }
        fracPart = t.substr(fracStart, i - fracStart);
    }
    // Rest muss leer sein, mindestens eine Ziffer insgesamt.
    if (i != t.size() || (intPart.empty() && fracPart.empty())) {
        return false;
    }
    // Führende Nullen (eine Stelle bleibt).
    size_t nz = intPart.find_first_not_of('0');
    intPart = (nz == std::string::npos) ? "0" : intPart.substr(nz);
    // Trailing-Nullen der Fraktion.
    while (!fracPart.empty() && fracPart.back() == '0') {
        fracPart.pop_back();
    }
    std::string norm;
    if (neg && !(intPart == "0" && fracPart.empty())) { norm.push_back('-'); }
    norm += intPart;
    if (!fracPart.empty()) { norm.push_back('.'); norm += fracPart; }
    // "-0" wird zu "0" (wertexakt, kürzer).
    if (norm.size() < t.size()) { out = norm; return true; }
    out = t;
    return true;
}

struct MinParser {
    std::string const& in;
    size_t pos = 0;
    bool failed = false;

    explicit MinParser(std::string const& bytes) : in(bytes) {}

    void skipWs()
    {
        while (pos < in.size()
               && minIsWs(static_cast<unsigned char>(in[pos]))) {
            ++pos;
        }
    }

    // Literalstring ab '(' (pos zeigt darauf), verbatim inkl. Hülle.
    bool readLiteral(std::string& out)
    {
        size_t start = pos;
        ++pos; // '('
        int depth = 1;
        while (pos < in.size()) {
            unsigned char c = static_cast<unsigned char>(in[pos]);
            if (c == '\\') {
                pos += 2;
                continue;
            }
            if (c == '(') { ++depth; }
            if (c == ')') {
                --depth;
                ++pos;
                if (depth == 0) break;
                continue;
            }
            ++pos;
        }
        if (depth != 0) { return false; }
        out = in.substr(start, pos - start);
        return true;
    }

    // Hexstring ab '<' (kein '<<'), verbatim inkl. Hülle.
    bool readHex(std::string& out)
    {
        size_t start = pos;
        ++pos; // '<'
        while (pos < in.size() && in[pos] != '>') { ++pos; }
        if (pos >= in.size()) { return false; }
        ++pos; // '>'
        out = in.substr(start, pos - start);
        return true;
    }

    // Inline-Image ab "BI"-Operator: "BI … ID <binär> EI", verbatim.
    // Aufruf NACHDEM "BI" als Operator gelesen wurde (Start wird
    // mitgegeben); Fehlform → false (Stream wird übersprungen).
    bool readInline(size_t biStart, std::string& out)
    {
        size_t i = pos;
        size_t const n = in.size();
        auto isWs = [](unsigned char ch) { return minIsWs(ch); };
        // "ID" als eigenständiges Token nach Whitespace finden.
        bool foundID = false;
        size_t dataStart = 0;
        while (i < n) {
            if (isWs(static_cast<unsigned char>(in[i]))) { ++i; continue; }
            if (in[i] == 'I' && i + 1 < n && in[i + 1] == 'D'
                && (i + 2 >= n || minIsDelim(
                        static_cast<unsigned char>(in[i + 2])))) {
                i += 2;
                // Genau EIN Whitespace nach ID gehört zum Tokenizer.
                if (i < n && isWs(static_cast<unsigned char>(in[i]))) { ++i; }
                dataStart = i;
                foundID = true;
                break;
            }
            // Nur Dict-/Namen-Material (…/W 1…) zwischen BI und ID.
            if (minIsOpChar(static_cast<unsigned char>(in[i]))
                || in[i] == '/' || in[i] == '[' || in[i] == ']'
                || (in[i] >= '0' && in[i] <= '9')
                || in[i] == '.' || in[i] == '+' || in[i] == '-'
                || (in[i] == '<' && i + 1 < n && in[i + 1] != '<')
                || in[i] == '>') {
                ++i;
                continue;
            }
            return false;
        }
        if (!foundID) { return false; }
        // Binärdaten bis Whitespace + "EI" + Delimiter/EOF.
        i = dataStart;
        while (i < n) {
            if (isWs(static_cast<unsigned char>(in[i]))) {
                size_t j = i + 1;
                if (j + 1 < n && in[j] == 'E' && in[j + 1] == 'I'
                    && (j + 2 >= n || minIsDelim(
                            static_cast<unsigned char>(in[j + 2])))) {
                    pos = j + 2;
                    out = in.substr(biStart, pos - biStart);
                    return true;
                }
            }
            ++i;
        }
        return false;
    }

    bool parseTokens(std::vector<MinToken>& tokens, char terminator)
    {
        // terminator: 0 = Top-Level (bis EOF), ']' = Array, '>' x2 = Dict.
        while (true) {
            skipWs();
            if (pos >= in.size()) {
                return terminator == 0;
            }
            unsigned char c = static_cast<unsigned char>(in[pos]);
            if (terminator == ']' && c == ']') {
                ++pos;
                return true;
            }
            if (terminator == '>' && c == '>'
                && pos + 1 < in.size() && in[pos + 1] == '>') {
                pos += 2;
                return true;
            }
            if (c == '%') {
                size_t start = pos;
                while (pos < in.size() && in[pos] != '\n'
                       && in[pos] != '\r') {
                    ++pos;
                }
                // Der Zeilenumbruch gehört zum Kommentar-Token: Ohne ihn
                // würde das Folgetoken in den Kommentar hineinlaufen und
                // Inhalt verloren gehen. Am Stream-Ende ohne Umbruch endet
                // das Token (nichts folgt mehr).
                if (pos < in.size()) {
                    if (in[pos] == '\r') {
                        ++pos;
                        if (pos < in.size() && in[pos] == '\n') { ++pos; }
                    } else {
                        ++pos; // '\n'
                    }
                }
                tokens.push_back({ MinTok::Comment,
                                   in.substr(start, pos - start) });
                continue;
            }
            if (c == '(') {
                std::string s;
                if (!readLiteral(s)) { return false; }
                tokens.push_back({ MinTok::Str, s });
                continue;
            }
            if (c == '<') {
                if (pos + 1 < in.size() && in[pos + 1] == '<') {
                    pos += 2;
                    std::vector<MinToken> inner;
                    if (!parseTokens(inner, '>')) { return false; }
                    std::string s = "<<";
                    bool first = true;
                    MinTok prev = MinTok::Comment;
                    for (auto const& t : inner) {
                        if (!first && minNeedSpace(prev, t.type)) {
                            s.push_back(' ');
                        }
                        s += t.text;
                        prev = t.type;
                        first = false;
                    }
                    if (!first
                        && (prev == MinTok::Num || prev == MinTok::Op
                            || prev == MinTok::Name)) {
                        s.push_back(' ');
                    }
                    s += ">>";
                    tokens.push_back({ MinTok::Dict, s });
                    continue;
                }
                std::string s;
                if (!readHex(s)) { return false; }
                tokens.push_back({ MinTok::Hex, s });
                continue;
            }
            if (c == '[') {
                ++pos;
                std::vector<MinToken> inner;
                if (!parseTokens(inner, ']')) { return false; }
                std::string s = "[";
                bool first = true;
                MinTok prev = MinTok::Comment;
                for (auto const& t : inner) {
                    if (!first && minNeedSpace(prev, t.type)) {
                        s.push_back(' ');
                    }
                    s += t.text;
                    prev = t.type;
                    first = false;
                }
                s.push_back(']');
                tokens.push_back({ MinTok::Arr, s });
                continue;
            }
            if (c == '/') {
                size_t start = pos;
                ++pos;
                while (pos < in.size()
                       && !minIsDelim(
                           static_cast<unsigned char>(in[pos]))) {
                    ++pos;
                }
                if (pos - start < 2) { return false; } // "/" allein
                tokens.push_back({ MinTok::Name,
                                   in.substr(start, pos - start) });
                continue;
            }
            if ((c >= '0' && c <= '9') || c == '+' || c == '-'
                || c == '.') {
                // Zahl: optionales Vorzeichen, Ziffern, höchstens EIN Punkt.
                size_t start = pos;
                if (c == '+' || c == '-') { ++pos; }
                bool anyDigit = false;
                bool seenDot = false;
                while (pos < in.size()) {
                    unsigned char d =
                        static_cast<unsigned char>(in[pos]);
                    if (d >= '0' && d <= '9') {
                        anyDigit = true;
                        ++pos;
                    } else if (d == '.' && !seenDot) {
                        seenDot = true;
                        ++pos;
                    } else {
                        break;
                    }
                }
                // Eine Zahl endet an Whitespace oder Delimiter. Fehlformen wie
                // „0.00-62992127“ oder „1.2.3“ sind für die Grammatik EIN
                // Token; sie hier in zwei Zahlen zu zerlegen ändert die
                // Operanden (echte Google-Slides-Datei: ein cm schob damit
                // einen Textblock aus der Seite). Was Leser daraus machen,
                // ist uneinheitlich – der Stream bleibt also, wie er ist.
                if (pos < in.size()
                    && !minIsDelim(static_cast<unsigned char>(in[pos]))) {
                    return false;
                }
                std::string raw = in.substr(start, pos - start);
                if (!anyDigit) { return false; }
                std::string norm;
                if (!minNormNumber(raw, norm)) { return false; }
                tokens.push_back({ MinTok::Num, norm });
                continue;
            }
            if (minIsOpChar(c)) {
                size_t start = pos;
                while (pos < in.size()
                       && minIsOpChar(
                           static_cast<unsigned char>(in[pos]))) {
                    ++pos;
                }
                // Dieselbe Regel wie bei Zahlen: „q-1“ ist ein Token, nicht
                // zwei; ein eingefügtes Space hätte Bedeutung.
                if (pos < in.size()
                    && !minIsDelim(static_cast<unsigned char>(in[pos]))) {
                    return false;
                }
                std::string op = in.substr(start, pos - start);
                if (op == "BI") {
                    std::string blob;
                    if (!readInline(start, blob)) { return false; }
                    tokens.push_back({ MinTok::Inline, blob });
                } else {
                    tokens.push_back({ MinTok::Op, op });
                }
                continue;
            }
            // Unbekanntes Byte (u. a. '{', '}', '\\', '@', '|') –
            // kein Whitelist-Token: Stream bleibt unangetastet.
            return false;
        }
    }
};

/// Entfernt adjazente Top-Level `q`/`Q`-Paare (Fixpunkt). Kommentare
/// zwischen beiden bleiben erhalten (reine Trennzeichen ohne Semantik).
void minDropEmptySaveRestore(std::vector<MinToken>& tokens)
{
    bool changed = true;
    while (changed) {
        changed = false;
        std::vector<MinToken> out;
        for (size_t i = 0; i < tokens.size(); ++i) {
            if (i + 1 < tokens.size() && tokens[i].type == MinTok::Op
                && tokens[i].text == "q" && tokens[i + 1].type == MinTok::Op
                && tokens[i + 1].text == "Q") {
                ++i; // Beide fallen.
                changed = true;
                continue;
            }
            // Kommentar zwischen q und Q überbrücken.
            if (i + 2 < tokens.size() && tokens[i].type == MinTok::Op
                && tokens[i].text == "q"
                && tokens[i + 1].type == MinTok::Comment
                && tokens[i + 2].type == MinTok::Op
                && tokens[i + 2].text == "Q") {
                out.push_back(tokens[i + 1]);
                i += 2;
                changed = true;
                continue;
            }
            out.push_back(tokens[i]);
        }
        tokens.swap(out);
    }
}

/// Minifiziert EINEN dekodierten Content-Strom (verlustfrei). false = unverändert
/// lassen (Fehlform, Cap, kein Vorteil). true + out = kleinere Bytes.
size_t minSerializedSize(std::vector<MinToken> const& tokens)
{
    size_t sz = 0;
    bool first = true;
    MinTok prev = MinTok::Comment;
    for (auto const& t : tokens) {
        if (!first && minNeedSpace(prev, t.type)) { ++sz; }
        sz += t.text.size();
        prev = t.type;
        first = false;
    }
    return sz;
}

std::string minEmitTokens(std::vector<MinToken> const& tokens, size_t reserveHint)
{
    std::string compact;
    compact.reserve(reserveHint);
    bool first = true;
    MinTok prev = MinTok::Comment;
    for (auto const& t : tokens) {
        if (!first && minNeedSpace(prev, t.type)) {
            compact.push_back(' ');
        }
        compact += t.text;
        prev = t.type;
        first = false;
    }
    return compact;
}

bool minMinifyOne(std::string const& decoded, std::string& out)
{
    MinParser parser(decoded);
    std::vector<MinToken> tokens;
    if (!parser.parseTokens(tokens, 0)) { return false; }
    minDropEmptySaveRestore(tokens);
    std::string compact = minEmitTokens(tokens, decoded.size());
    if (compact.size() >= decoded.size()) { return false; }
    out.swap(compact);
    return true;
}

// MARK: - Stage-2 Impl A: CTM-Scale-Aware Path-Only Vector Coordinate Quantizer
//
// Aktiviert NUR für Smart/Klein (`quantize_vectors != 0` in
// `pdfcore_minify_content_streams_v2`). Qualität ruft stets mit 0 auf und
// bleibt 100 % verlustfrei auf allen Vektorkoordinaten.
//
// Sicherheitsgrenzen (fail-closed):
//   - BT..ET Textblöcke, cm-Matrizen, Marked Content (BMC/BDC/EMC/MP/DP +
//     /MCID), Farb-/Zustandsoperatoren, Clip-Pfade (W/W*) und gemischte
//     Zustands-Pfade werden NIE quantisiert.
//   - Lokaler CTM-Stack (q/Q/cm) + Seiten-/UserUnit + konservative Form-XObject-
//     Spektralnorm-Obergrenzen; unsichere/unbekannte/zyklische Formen sowie
//     /AP-/SMask-/Pattern-/CharProcs-/AcroForm-Formen bleiben unquantisiert.
//   - m/l-Polylines: 0.10 pt Seitenraum-Euklid-Grenze (in kubikhaltigen Pfaden
//     0.05 pt, um Kinks an umrissenen Glyphen wie SRM auszuschließen).
//   - c/v/y kubische Kurven & re Rechtecke: 0.05 pt Seitenraum-Grenze (bei re
//     zusätzlicher Hairline-Schutz: w/h != 0 rundet nie auf 0).
//   - Exakte Ganzzahl-Gitter-Kollabierung redundanter/monoton-achsenkollinearer
//     Innen-`l`-Punkte ausschließlich in reinen Füllpfaden (f/F/f*).

struct MinMat2D {
    double a = 1.0, b = 0.0, c = 0.0, d = 1.0, e = 0.0, f = 0.0;
};

inline MinMat2D minMatMul(MinMat2D const& m, MinMat2D const& n)
{
    return {
        m.a * n.a + m.c * n.b,
        m.b * n.a + m.d * n.b,
        m.a * n.c + m.c * n.d,
        m.b * n.c + m.d * n.d,
        m.a * n.e + m.c * n.f + m.e,
        m.b * n.e + m.d * n.f + m.f
    };
}

inline bool minMatIsFinite(MinMat2D const& m)
{
    return std::isfinite(m.a) && std::isfinite(m.b)
        && std::isfinite(m.c) && std::isfinite(m.d)
        && std::isfinite(m.e) && std::isfinite(m.f);
}

inline bool minMatIsIdentity(MinMat2D const& m)
{
    return m.a == 1.0 && m.b == 0.0 && m.c == 0.0
        && m.d == 1.0 && m.e == 0.0 && m.f == 0.0;
}

/// Größter Singulärwert (Spektralnorm) des 2x2-Linearteils [[a,c],[b,d]].
inline double minMatSpectralNorm(MinMat2D const& m)
{
    double s = m.a * m.a + m.b * m.b + m.c * m.c + m.d * m.d;
    double det = m.a * m.d - m.b * m.c;
    double disc = s * s - 4.0 * det * det;
    if (disc < 0.0) { disc = 0.0; }
    double lambdaMax = 0.5 * (s + std::sqrt(disc));
    return lambdaMax > 0.0 ? std::sqrt(lambdaMax) : 0.0;
}

struct MinQuantContext {
    bool enabled = false;
    double outerScale = 1.0;
    MinMat2D initialCTM{};
    std::vector<MinMat2D> initialStack;
    bool initialInText = false;
};

/// Locale-unabhängiger ASCII-Dezimalparser für `MinTok::Num`.
inline bool minParseAsciiDouble(std::string const& s, double& out)
{
    if (s.empty()) { return false; }
    size_t i = 0;
    bool neg = false;
    if (s[i] == '-') { neg = true; ++i; }
    else if (s[i] == '+') { ++i; }
    double val = 0.0;
    bool anyDigit = false;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
        anyDigit = true;
        val = val * 10.0 + static_cast<double>(s[i] - '0');
        ++i;
    }
    if (i < s.size() && s[i] == '.') {
        ++i;
        double frac = 0.0;
        double div = 1.0;
        int sig = 0;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
            anyDigit = true;
            if (sig < 18) {
                frac = frac * 10.0 + static_cast<double>(s[i] - '0');
                div *= 10.0;
                ++sig;
            }
            ++i;
        }
        val += frac / div;
    }
    if (i != s.size() || !anyDigit || !std::isfinite(val)) { return false; }
    out = neg ? -val : val;
    return true;
}

/// Wählt die maximale Zehnerpotenz-Gitterweite `10^exp10 <= limit` (wie im
/// Stage-2-C-Prototyp). Gibt false zurück, wenn das Gitter feiner als 1e-6 ist.
inline bool minChooseGridExp10(double limit, int& exp10Out)
{
    if (!std::isfinite(limit) || limit <= 0.0) { return false; }
    int e = static_cast<int>(std::floor(std::log10(limit)));
    if (e < -6) { return false; }
    if (e > 6) { e = 6; }
    exp10Out = e;
    return true;
}

/// Quantisiert `v` auf das Gitter `10^exp10` (-6 <= exp10 <= 6) und erzeugt
/// den kürzesten gültigen PDF-Zahlenstring (nie "-0").
inline bool minQuantizeCoord(double v, int exp10, int64_t& qOut, std::string& strOut)
{
    static constexpr double kPow10[7] = {
        1.0, 10.0, 100.0, 1000.0, 10000.0, 100000.0, 1000000.0
    };
    static constexpr uint64_t kPow10U[7] = {
        1ULL, 10ULL, 100ULL, 1000ULL, 10000ULL, 100000ULL, 1000000ULL
    };
    if (!std::isfinite(v)) { return false; }
    double scaled = (exp10 < 0) ? (v * kPow10[-exp10]) : (v / kPow10[exp10]);
    if (!std::isfinite(scaled) || std::fabs(scaled) > 1e15) { return false; }
    int64_t q = static_cast<int64_t>(std::llround(scaled));
    qOut = q;
    if (q == 0) {
        strOut = "0";
        return true;
    }
    bool neg = (q < 0);
    uint64_t u = neg
        ? (static_cast<uint64_t>(-(q + 1)) + 1ULL)
        : static_cast<uint64_t>(q);
    char buf[64];
    if (exp10 >= 0) {
        uint64_t val = u * kPow10U[exp10];
        int n = std::snprintf(buf, sizeof(buf), "%s%llu",
                              neg ? "-" : "",
                              static_cast<unsigned long long>(val));
        if (n <= 0 || static_cast<size_t>(n) >= sizeof(buf)) { return false; }
        strOut.assign(buf, static_cast<size_t>(n));
        return true;
    }
    int fracDigits = -exp10; // 1..6
    uint64_t inv = kPow10U[fracDigits];
    uint64_t ip = u / inv;
    uint64_t fp = u % inv;
    if (fp == 0) {
        int n = std::snprintf(buf, sizeof(buf), "%s%llu",
                              neg ? "-" : "",
                              static_cast<unsigned long long>(ip));
        if (n <= 0 || static_cast<size_t>(n) >= sizeof(buf)) { return false; }
        strOut.assign(buf, static_cast<size_t>(n));
        return true;
    }
    char fracBuf[8];
    for (int d = fracDigits - 1; d >= 0; --d) {
        fracBuf[d] = static_cast<char>('0' + (fp % 10ULL));
        fp /= 10ULL;
    }
    int fracLen = fracDigits;
    while (fracLen > 0 && fracBuf[fracLen - 1] == '0') { --fracLen; }
    strOut.clear();
    if (neg) { strOut.push_back('-'); }
    if (ip > 0) {
        int n = std::snprintf(buf, sizeof(buf), "%llu",
                              static_cast<unsigned long long>(ip));
        if (n <= 0 || static_cast<size_t>(n) >= sizeof(buf)) { return false; }
        strOut.append(buf, static_cast<size_t>(n));
    }
    strOut.push_back('.');
    strOut.append(fracBuf, static_cast<size_t>(fracLen));
    return true;
}

inline int minPathOpArity(std::string const& op)
{
    if (op == "m" || op == "l") { return 2; }
    if (op == "c") { return 6; }
    if (op == "v" || op == "y" || op == "re") { return 4; }
    if (op == "h") { return 0; }
    return -1;
}

inline bool minIsPaintOp(std::string const& op)
{
    return op == "S" || op == "s" || op == "f" || op == "F" || op == "f*"
        || op == "B" || op == "B*" || op == "b" || op == "b*" || op == "n";
}

inline bool minIsFillOnlyPaintOp(std::string const& op)
{
    return op == "f" || op == "F" || op == "f*";
}

inline bool minIsClipOp(std::string const& op)
{
    return op == "W" || op == "W*";
}

struct MinStmt {
    size_t startIdx = 0; // inklusiv
    size_t opIdx = 0;    // Index des Op/Inline-Tokens
};

/// Hilfsfunktion: extrahiert 6 endliche Zahlen für `cm` aus einer Anweisung
/// (ignoriert Kommentare zwischen Operanden; schlägt bei fremden Typen fehl).
bool minParseCmOperands(std::vector<MinToken> const& tokens,
                        MinStmt const& stmt,
                        MinMat2D& out)
{
    double vals[6];
    int n = 0;
    for (size_t i = stmt.startIdx; i < stmt.opIdx; ++i) {
        if (tokens[i].type == MinTok::Comment) { continue; }
        if (tokens[i].type != MinTok::Num || n >= 6) { return false; }
        if (!minParseAsciiDouble(tokens[i].text, vals[n])) { return false; }
        ++n;
    }
    if (n != 6) { return false; }
    out = { vals[0], vals[1], vals[2], vals[3], vals[4], vals[5] };
    return minMatIsFinite(out);
}

/// Wendet die CTM-skalenbewusste Pfad-Koordinaten-Quantisierung auf einen
/// vollständig geparsten Token-Strom an. Verändert ausschließlich numerische
/// Operanden sicherer Pfad-Operatoren außerhalb von BT..ET/Clip/Mixed-State.
void minQuantizePathTokens(std::vector<MinToken>& tokens,
                           MinQuantContext const& qctx,
                           bool& didQuantize)
{
    didQuantize = false;
    if (!qctx.enabled || !std::isfinite(qctx.outerScale)
        || qctx.outerScale <= 0.0 || !minMatIsFinite(qctx.initialCTM)) {
        return;
    }

    static constexpr double kSqrt2 = 1.4142135623730950488;
    static constexpr double kTolPolylinePt = 0.10;
    static constexpr double kTolCurveRectPt = 0.05;
    static constexpr size_t kMaxCtmStackDepth = 1024;

    MinMat2D ctm = qctx.initialCTM;
    std::vector<MinMat2D> ctmStack = qctx.initialStack;
    bool inText = qctx.initialInText;
    bool broken = (ctmStack.size() > kMaxCtmStackDepth);

    std::vector<MinToken> out;
    out.reserve(tokens.size());

    std::vector<MinStmt> curPath;
    MinMat2D pathCTM = ctm;
    bool pathUnsafe = false;

    auto emitRange = [&](size_t from, size_t toExclusive) {
        for (size_t i = from; i < toExclusive; ++i) {
            out.push_back(tokens[i]);
        }
    };

    auto emitStmtVerbatim = [&](MinStmt const& st) {
        emitRange(st.startIdx, st.opIdx + 1);
    };

    auto flushPath = [&](MinStmt const* paintStmt) {
        if (curPath.empty()) { return; }
        bool eligible = (paintStmt != nullptr) && !pathUnsafe && !broken
            && !inText;
        std::string const* paintOp = nullptr;
        if (eligible) {
            paintOp = &tokens[paintStmt->opIdx].text;
            // `n` zeichnet nicht (Clip-Endoperator oder No-op) – nicht anfassen.
            if (*paintOp == "n") { eligible = false; }
            // Paint-Operator darf keine Operanden tragen.
            if (paintStmt->startIdx != paintStmt->opIdx) { eligible = false; }
        }
        double localNorm = 0.0;
        if (eligible) {
            localNorm = minMatSpectralNorm(pathCTM) * qctx.outerScale;
            if (!std::isfinite(localNorm) || localNorm <= 1e-12
                || localNorm >= 1e12) {
                eligible = false;
            }
        }
        if (!eligible) {
            for (auto const& st : curPath) { emitStmtVerbatim(st); }
            if (paintStmt) { emitStmtVerbatim(*paintStmt); }
            curPath.clear();
            pathUnsafe = false;
            return;
        }

        // Subpath-Weise Erkennung kubik-dominierter Pfade (z. B. umrissene
        // Glyphen wie in SRM): nur dort bleiben m/l auf dem 0.05-pt-Gitter der
        // Kubiken, um Kinks an Stämmen zu verhindern. Reine und dominierte
        // Polylines (z. B. statab-Kartenpolygone) nutzen volle 0.10 pt für m/l,
        // während alle c/v/y und re stets konservativ bei 0.05 pt bleiben.
        std::vector<bool> stmtCubicTight(curPath.size(), false);
        {
            size_t subStart = 0;
            int subML = 0;
            int subCubic = 0;
            auto closeSub = [&](size_t subEnd) {
                if (subCubic > 0 && subML <= subCubic * 2) {
                    for (size_t j = subStart; j < subEnd; ++j) {
                        stmtCubicTight[j] = true;
                    }
                }
            };
            for (size_t idx = 0; idx < curPath.size(); ++idx) {
                std::string const& op = tokens[curPath[idx].opIdx].text;
                if (op == "m" || op == "re") {
                    if (idx > subStart) { closeSub(idx); }
                    subStart = idx;
                    subML = (op == "m") ? 1 : 0;
                    subCubic = 0;
                } else if (op == "l") {
                    ++subML;
                } else if (op == "c" || op == "v" || op == "y") {
                    ++subCubic;
                }
            }
            closeSub(curPath.size());
        }

        int expMLPoly = 0;
        int expCubic = 0;
        int expRe = 0;
        bool const hasMLPolyGrid = minChooseGridExp10(kSqrt2 * kTolPolylinePt / localNorm, expMLPoly);
        bool const hasCubicGrid = minChooseGridExp10(kSqrt2 * kTolCurveRectPt / localNorm, expCubic);
        // Für `re` addieren sich x+w und y+h: halbe Gitterweite hält alle 4 Ecken <= 0.05 pt.
        bool const hasReGrid = minChooseGridExp10(kTolCurveRectPt / (kSqrt2 * localNorm), expRe);

        struct QuantStmtResult {
            std::string qNums[6];
            int numCount = 0;
            bool hasGridPoint = false;
            int gridExp = 0;
            int64_t qx = 0;
            int64_t qy = 0;
            bool removed = false;
        };
        std::vector<QuantStmtResult> qres(curPath.size());

        for (size_t idx = 0; idx < curPath.size(); ++idx) {
            MinStmt const& st = curPath[idx];
            std::string const& op = tokens[st.opIdx].text;
            int arity = minPathOpArity(op);
            if (arity <= 0) { continue; }
            qres[idx].numCount = arity;

            bool useGrid = false;
            int expUse = 0;
            bool isRe = false;
            bool isML = false;
            if (op == "m" || op == "l") {
                useGrid = stmtCubicTight[idx] ? hasCubicGrid : hasMLPolyGrid;
                expUse = stmtCubicTight[idx] ? expCubic : expMLPoly;
                isML = true;
            } else if (op == "c" || op == "v" || op == "y") {
                useGrid = hasCubicGrid;
                expUse = expCubic;
            } else if (op == "re") {
                useGrid = hasReGrid;
                expUse = expRe;
                isRe = true;
            }

            bool allOk = useGrid;
            int64_t qvals[6] = { 0, 0, 0, 0, 0, 0 };
            for (int k = 0; k < arity; ++k) {
                std::string const& orig = tokens[st.startIdx + static_cast<size_t>(k)].text;
                qres[idx].qNums[k] = orig;
                if (!useGrid) { continue; }
                double val = 0.0;
                if (!minParseAsciiDouble(orig, val)) {
                    allOk = false;
                    continue;
                }
                int64_t qv = 0;
                std::string qs;
                if (!minQuantizeCoord(val, expUse, qv, qs)) {
                    allOk = false;
                    continue;
                }
                // Hairline-Schutz für `re`: nicht-null Breite/Höhe darf nie auf 0 kollabieren.
                if (isRe && k >= 2 && val != 0.0 && qv == 0) {
                    continue;
                }
                qvals[k] = qv;
                if (qs != orig) {
                    qres[idx].qNums[k] = std::move(qs);
                    didQuantize = true;
                }
            }
            if (isML && allOk) {
                qres[idx].hasGridPoint = true;
                qres[idx].gridExp = expUse;
                qres[idx].qx = qvals[0];
                qres[idx].qy = qvals[1];
            }
        }

        // Exakte Ganzzahl-Gitter-Kollabierung in reinen Füllpfaden (f/F/f*):
        // entfernt aufeinanderfolgende Null-Längen-`l` und monoton
        // achsenkollineare Innen-`l`-Punkte ohne jede zusätzliche Geometrieänderung.
        if (paintOp && minIsFillOnlyPaintOp(*paintOp)) {
            std::vector<size_t> chain;
            int chainExp = 0;
            for (size_t idx = 0; idx < curPath.size(); ++idx) {
                std::string const& op = tokens[curPath[idx].opIdx].text;
                if (op == "m" && qres[idx].hasGridPoint) {
                    chain.clear();
                    chain.push_back(idx);
                    chainExp = qres[idx].gridExp;
                } else if (op == "l" && qres[idx].hasGridPoint && !chain.empty()
                           && qres[idx].gridExp == chainExp) {
                    auto const& prevPt = qres[chain.back()];
                    auto const& curPt = qres[idx];
                    if (curPt.qx == prevPt.qx && curPt.qy == prevPt.qy) {
                        qres[idx].removed = true;
                        didQuantize = true;
                        continue;
                    }
                    chain.push_back(idx);
                    while (chain.size() >= 3) {
                        size_t n = chain.size();
                        auto const& p0 = qres[chain[n - 3]];
                        auto const& p1 = qres[chain[n - 2]];
                        auto const& p2 = qres[chain[n - 1]];
                        bool vertCol = (p0.qx == p1.qx && p1.qx == p2.qx)
                            && ((p0.qy <= p1.qy && p1.qy <= p2.qy)
                                || (p2.qy <= p1.qy && p1.qy <= p0.qy));
                        bool horizCol = (p0.qy == p1.qy && p1.qy == p2.qy)
                            && ((p0.qx <= p1.qx && p1.qx <= p2.qx)
                                || (p2.qx <= p1.qx && p1.qx <= p0.qx));
                        if (!vertCol && !horizCol) { break; }
                        qres[chain[n - 2]].removed = true;
                        didQuantize = true;
                        chain.erase(chain.begin() + static_cast<std::ptrdiff_t>(n - 2));
                    }
                } else {
                    chain.clear();
                }
            }
        }

        for (size_t idx = 0; idx < curPath.size(); ++idx) {
            if (qres[idx].removed) { continue; }
            MinStmt const& st = curPath[idx];
            if (qres[idx].numCount > 0) {
                for (int k = 0; k < qres[idx].numCount; ++k) {
                    out.push_back({ MinTok::Num, qres[idx].qNums[k] });
                }
                out.push_back(tokens[st.opIdx]);
            } else {
                emitStmtVerbatim(st);
            }
        }
        emitStmtVerbatim(*paintStmt);
        curPath.clear();
        pathUnsafe = false;
    };

    size_t stmtStart = 0;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (tokens[i].type != MinTok::Op && tokens[i].type != MinTok::Inline) {
            continue;
        }
        MinStmt stmt{ stmtStart, i };
        stmtStart = i + 1;

        if (tokens[i].type == MinTok::Inline) {
            if (!curPath.empty()) {
                curPath.push_back(stmt);
                pathUnsafe = true;
            } else {
                emitStmtVerbatim(stmt);
            }
            continue;
        }

        std::string const& op = tokens[i].text;
        int pathArity = minPathOpArity(op);
        if (pathArity >= 0) {
            if (curPath.empty()) {
                pathCTM = ctm;
                pathUnsafe = broken || inText;
            }
            size_t operandCount = stmt.opIdx - stmt.startIdx;
            if (operandCount != static_cast<size_t>(pathArity)) {
                pathUnsafe = true;
            } else {
                for (size_t k = stmt.startIdx; k < stmt.opIdx; ++k) {
                    if (tokens[k].type != MinTok::Num) {
                        pathUnsafe = true;
                        break;
                    }
                }
            }
            curPath.push_back(stmt);
            continue;
        }

        if (minIsClipOp(op)) {
            if (!curPath.empty()) {
                curPath.push_back(stmt);
                pathUnsafe = true;
            } else {
                emitStmtVerbatim(stmt);
            }
            continue;
        }

        if (minIsPaintOp(op) && !curPath.empty()) {
            flushPath(&stmt);
            continue;
        }

        // Sonstiger Operator (BT/ET/q/Q/cm/BMC/BDC/EMC/Farben/Zustand/Do/...):
        if (!curPath.empty()) {
            curPath.push_back(stmt);
            pathUnsafe = true;
        } else {
            emitStmtVerbatim(stmt);
        }

        if (op == "BT") {
            inText = true;
        } else if (op == "ET") {
            inText = false;
        } else if (op == "q") {
            if (ctmStack.size() >= kMaxCtmStackDepth) {
                broken = true;
            } else {
                ctmStack.push_back(ctm);
            }
        } else if (op == "Q") {
            if (ctmStack.empty()) {
                broken = true;
            } else {
                ctm = ctmStack.back();
                ctmStack.pop_back();
            }
        } else if (op == "cm") {
            MinMat2D cmMat;
            if (!minParseCmOperands(tokens, stmt, cmMat)) {
                broken = true;
            } else {
                ctm = minMatMul(ctm, cmMat);
                if (!minMatIsFinite(ctm)) { broken = true; }
            }
        }
    }

    // Offener Pfad am Stream-Ende bleibt immer unverändert.
    flushPath(nullptr);
    if (stmtStart < tokens.size()) {
        emitRange(stmtStart, tokens.size());
    }

    if (didQuantize) {
        tokens.swap(out);
    }
}

/// Erweiterte Minify-Funktion mit optionaler Vektor-Koordinaten-Quantisierung.
/// Bei `!qctx.enabled` identisch zu `minMinifyOne`.
/// Bei `qctx.enabled` gibt sie true zurück, sobald sich der Strom ändert
/// (entweder kürzer oder quantisiert) – das Strikt-Never-Grow prüft der
/// Aufrufer auf komprimierten Bytes (bzw. Rohbytes bei unkomprimierten Strömen).
bool minMinifyOneEx(std::string const& decoded,
                    MinQuantContext const& qctx,
                    std::string& out,
                    bool& didQuantize,
                    size_t* unquantizedSizeOut = nullptr)
{
    didQuantize = false;
    MinParser parser(decoded);
    std::vector<MinToken> tokens;
    if (!parser.parseTokens(tokens, 0)) { return false; }

    if (!qctx.enabled) {
        minDropEmptySaveRestore(tokens);
        std::string compact = minEmitTokens(tokens, decoded.size());
        if (unquantizedSizeOut) { *unquantizedSizeOut = compact.size(); }
        if (compact.size() >= decoded.size()) { return false; }
        out.swap(compact);
        return true;
    }

    if (unquantizedSizeOut) {
        *unquantizedSizeOut = minSerializedSize(tokens);
    }
    minQuantizePathTokens(tokens, qctx, didQuantize);
    minDropEmptySaveRestore(tokens);
    std::string compact = minEmitTokens(tokens, decoded.size());
    if (!didQuantize) {
        if (compact.size() >= decoded.size()) { return false; }
    } else if (compact == decoded) {
        didQuantize = false;
        return false;
    }
    out.swap(compact);
    return true;
}

/// Liest ein optionales 6-Element-PDF-Matrix-Array (Default: Identität).
bool minReadPdfMatrix(QPDFObjectHandle const& obj, MinMat2D& out)
{
    out = MinMat2D{};
    if (obj.isNull()) { return true; }
    if (!obj.isArray() || obj.getArrayNItems() != 6) { return false; }
    double v[6];
    for (int i = 0; i < 6; ++i) {
        QPDFObjectHandle item = obj.getArrayItem(i);
        if (!item.isNumber()) { return false; }
        v[i] = item.getNumericValue();
        if (!std::isfinite(v[i])) { return false; }
    }
    out = { v[0], v[1], v[2], v[3], v[4], v[5] };
    return true;
}

/// Extrahiert alle `/Subtype /Form`-Einträge aus `/Resources /XObject`.
void minCollectResourceForms(QPDFObjectHandle const& resources,
                             std::map<std::string, QPDFObjectHandle>& out)
{
    if (!resources.isDictionary()) { return; }
    QPDFObjectHandle xobjs = resources.getKey("/XObject");
    if (!xobjs.isDictionary()) { return; }
    for (auto const& key : xobjs.getKeys()) {
        QPDFObjectHandle xo = xobjs.getKey(key);
        if (!xo.isStream()) { continue; }
        QPDFObjectHandle sub = dict_of(xo).getKey("/Subtype");
        if (sub.isName() && sub.getName() == "/Form") {
            out[key] = xo;
        }
    }
}

/// Markiert rekursiv alle Form-Streams, die in einem Dict/Array (z. B. /AP)
/// vorkommen, als unsicher für Koordinaten-Quantisierung.
void minMarkFormsInObjectUnsafe(QPDFObjectHandle const& obj,
                                std::set<QPDFObjGen>& unsafeForms,
                                int depth)
{
    if (depth > 6 || obj.isNull()) { return; }
    if (obj.isStream()) {
        QPDFObjectHandle sub = dict_of(obj).getKey("/Subtype");
        if (sub.isName() && sub.getName() == "/Form") {
            unsafeForms.insert(obj.getObjGen());
        }
        return;
    }
    if (obj.isDictionary()) {
        for (auto const& key : obj.getKeys()) {
            minMarkFormsInObjectUnsafe(obj.getKey(key), unsafeForms, depth + 1);
        }
        return;
    }
    if (obj.isArray()) {
        for (auto const& item : obj.getArrayAsVector()) {
            minMarkFormsInObjectUnsafe(item, unsafeForms, depth + 1);
        }
    }
}

struct MinDoCall {
    std::string name;
    MinMat2D ctm;
    bool unsafe = false;
};

/// Schneller CTM/Do-Pre-Scan eines Content-Streams (für Mehr-Stream-Seiten und
/// Seiten/Formen mit Form-XObjects). Nutzt denselben strengen `MinParser`.
bool minScanStreamCtmAndDo(std::string const& decoded,
                           MinMat2D& ctm,
                           std::vector<MinMat2D>& stack,
                           bool& inText,
                           bool& inPath,
                           bool& broken,
                           std::vector<MinDoCall>& doCalls)
{
    MinParser parser(decoded);
    std::vector<MinToken> tokens;
    if (!parser.parseTokens(tokens, 0)) {
        broken = true;
        return false;
    }
    static constexpr size_t kMaxCtmStackDepth = 1024;
    size_t stmtStart = 0;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (tokens[i].type != MinTok::Op && tokens[i].type != MinTok::Inline) {
            continue;
        }
        MinStmt stmt{ stmtStart, i };
        stmtStart = i + 1;
        if (tokens[i].type != MinTok::Op) { continue; }
        std::string const& op = tokens[i].text;
        if (minPathOpArity(op) >= 0) {
            inPath = true;
        } else if (minIsPaintOp(op)) {
            inPath = false;
        } else if (op == "BT") {
            inText = true;
        } else if (op == "ET") {
            inText = false;
        } else if (op == "q") {
            if (stack.size() >= kMaxCtmStackDepth) {
                broken = true;
            } else {
                stack.push_back(ctm);
            }
        } else if (op == "Q") {
            if (stack.empty()) {
                broken = true;
            } else {
                ctm = stack.back();
                stack.pop_back();
            }
        } else if (op == "cm") {
            MinMat2D cmMat;
            if (!minParseCmOperands(tokens, stmt, cmMat)) {
                broken = true;
            } else {
                ctm = minMatMul(ctm, cmMat);
                if (!minMatIsFinite(ctm)) { broken = true; }
            }
        } else if (op == "Do") {
            std::string targetName;
            for (size_t k = stmt.opIdx; k > stmt.startIdx; --k) {
                if (tokens[k - 1].type == MinTok::Comment) { continue; }
                if (tokens[k - 1].type == MinTok::Name) {
                    targetName = tokens[k - 1].text;
                }
                break;
            }
            if (!targetName.empty()) {
                doCalls.push_back({ targetName, ctm, broken || inText });
            }
        }
    }
    return !broken;
}

/// Analysiert Seiten-/UserUnit, Mehr-Stream-CTMs und konservative
/// Form-XObject-Aufruf-Spektralnorm-Grenzen für die Vektor-Quantisierung.
void minBuildQuantContexts(QPDF& qpdf,
                           std::map<QPDFObjGen, QPDFObjectHandle> const& formStreams,
                           size_t streamCap,
                           std::map<QPDFObjGen, MinQuantContext>& contexts)
{
    std::set<QPDFObjGen> unsafeForms;

    // Schritt 1: Formen in /AP, /SMask, /Pattern, /CharProcs, /AcroForm /DR
    // sind nicht über normale Seiten-CTMs gebunden → konservativ ausschließen.
    for (auto& obj : qpdf.getAllObjects()) {
        try {
            if (!obj.isDictionary() && !obj.isStream()) { continue; }
            QPDFObjectHandle d = obj.isStream() ? obj.getDict() : obj;
            if (d.hasKey("/AP")) {
                minMarkFormsInObjectUnsafe(d.getKey("/AP"), unsafeForms, 0);
            }
            if (d.hasKey("/SMask")) {
                QPDFObjectHandle sm = d.getKey("/SMask");
                if (sm.isDictionary() && sm.hasKey("/G")) {
                    minMarkFormsInObjectUnsafe(sm.getKey("/G"), unsafeForms, 0);
                }
            }
            if (d.hasKey("/PatternType")
                || (d.getKey("/Type").isName()
                    && d.getKey("/Type").getName() == "/Pattern")) {
                std::map<std::string, QPDFObjectHandle> pf;
                minCollectResourceForms(d.getKey("/Resources"), pf);
                for (auto const& kv : pf) {
                    unsafeForms.insert(kv.second.getObjGen());
                }
            }
            if (d.hasKey("/CharProcs")) {
                std::map<std::string, QPDFObjectHandle> cf;
                minCollectResourceForms(d.getKey("/Resources"), cf);
                for (auto const& kv : cf) {
                    unsafeForms.insert(kv.second.getObjGen());
                }
            }
            if (d.hasKey("/AcroForm")) {
                QPDFObjectHandle af = d.getKey("/AcroForm");
                if (af.isDictionary() && af.hasKey("/DR")) {
                    std::map<std::string, QPDFObjectHandle> drf;
                    minCollectResourceForms(af.getKey("/DR"), drf);
                    for (auto const& kv : drf) {
                        unsafeForms.insert(kv.second.getObjGen());
                    }
                }
            }
        } catch (...) {
        }
    }

    auto markAllFormsUnsafe = [&](std::map<std::string, QPDFObjectHandle> const& forms) {
        for (auto const& kv : forms) {
            unsafeForms.insert(kv.second.getObjGen());
        }
    };

    // Schritt 2: Seiten durchlaufen – UserUnit, Mehr-Stream-CTMs, Page->Form-Kanten.
    std::set<QPDFObjGen> disabledPageStreams;
    std::map<QPDFObjGen, double> formRootBounds;

    for (auto& page : qpdf.getAllPages()) {
        try {
            double userUnit = 1.0;
            bool pageUnitOk = true;
            if (page.hasKey("/UserUnit")) {
                QPDFObjectHandle uu = page.getKey("/UserUnit");
                if (uu.isNumber()) {
                    userUnit = uu.getNumericValue();
                    if (!std::isfinite(userUnit) || userUnit <= 0.0) {
                        pageUnitOk = false;
                    }
                } else {
                    pageUnitOk = false;
                }
            }

            std::vector<QPDFObjectHandle> pageStreams = font5_page_contents(page);
            if (pageStreams.empty()) { continue; }

            QPDFObjectHandle res = font5_inherited_resources(page);
            std::map<std::string, QPDFObjectHandle> pageForms;
            minCollectResourceForms(res, pageForms);

            if (!pageUnitOk) {
                for (auto const& s : pageStreams) {
                    disabledPageStreams.insert(s.getObjGen());
                }
                markAllFormsUnsafe(pageForms);
                continue;
            }

            // Fast-Path: genau 1 Seitenstream und keine Form-XObjects → kein Pre-Scan!
            if (pageStreams.size() == 1 && pageForms.empty()) {
                QPDFObjGen og = pageStreams[0].getObjGen();
                if (disabledPageStreams.count(og)) { continue; }
                auto it = contexts.find(og);
                if (it == contexts.end()) {
                    MinQuantContext ctx;
                    ctx.enabled = true;
                    ctx.outerScale = userUnit;
                    contexts.emplace(og, std::move(ctx));
                } else if (minMatIsIdentity(it->second.initialCTM)
                           && it->second.initialStack.empty()
                           && !it->second.initialInText) {
                    it->second.outerScale = std::max(it->second.outerScale, userUnit);
                } else {
                    disabledPageStreams.insert(og);
                    contexts.erase(it);
                }
                continue;
            }

            // Mehr-Stream-Seite oder Seite mit Form-XObjects: CTM & Do scannen.
            MinMat2D ctm{};
            std::vector<MinMat2D> stack;
            bool inText = false;
            bool inPath = false;
            bool broken = false;

            for (auto const& s : pageStreams) {
                QPDFObjGen og = s.getObjGen();
                if (broken || inPath) {
                    disabledPageStreams.insert(og);
                    contexts.erase(og);
                    markAllFormsUnsafe(pageForms);
                    continue;
                }

                // Kontext für diesen Seitenstream eintragen.
                if (!disabledPageStreams.count(og)) {
                    auto it = contexts.find(og);
                    if (it == contexts.end()) {
                        MinQuantContext ctx;
                        ctx.enabled = true;
                        ctx.outerScale = userUnit;
                        ctx.initialCTM = ctm;
                        ctx.initialStack = stack;
                        ctx.initialInText = inText;
                        contexts.emplace(og, std::move(ctx));
                    } else if (minMatIsIdentity(ctm) && stack.empty() && !inText
                               && minMatIsIdentity(it->second.initialCTM)
                               && it->second.initialStack.empty()
                               && !it->second.initialInText) {
                        it->second.outerScale = std::max(it->second.outerScale, userUnit);
                    } else {
                        // Geteilter Seitenstream mit abweichendem Start-CTM → nicht quantisieren.
                        disabledPageStreams.insert(og);
                        contexts.erase(it);
                    }
                }

                // Nur für Folgestreams oder Form-XObjects müssen wir diesen Stream vorab scannen.
                bool needScan = (pageStreams.size() > 1) || !pageForms.empty();
                if (!needScan) { continue; }

                std::string decoded;
                if (!font6_content_stream_bytes(s, decoded)
                    || decoded.size() > streamCap) {
                    broken = true;
                    markAllFormsUnsafe(pageForms);
                    continue;
                }

                std::vector<MinDoCall> doCalls;
                if (!minScanStreamCtmAndDo(decoded, ctm, stack, inText, inPath,
                                           broken, doCalls)) {
                    markAllFormsUnsafe(pageForms);
                }
                for (auto const& call : doCalls) {
                    auto fit = pageForms.find(call.name);
                    if (fit == pageForms.end()) { continue; }
                    QPDFObjGen fog = fit->second.getObjGen();
                    if (call.unsafe) {
                        unsafeForms.insert(fog);
                        continue;
                    }
                    MinMat2D formMat;
                    if (!minReadPdfMatrix(dict_of(fit->second).getKey("/Matrix"), formMat)) {
                        unsafeForms.insert(fog);
                        continue;
                    }
                    MinMat2D combined = minMatMul(call.ctm, formMat);
                    double edgeNorm = minMatIsFinite(combined)
                        ? minMatSpectralNorm(combined) : 0.0;
                    double totalScale = userUnit * edgeNorm;
                    if (!std::isfinite(totalScale) || totalScale <= 0.0) {
                        unsafeForms.insert(fog);
                        continue;
                    }
                    auto& cur = formRootBounds[fog];
                    if (totalScale > cur) { cur = totalScale; }
                }
            }
        } catch (...) {
        }
    }

    // Schritt 3: Konservative Form-XObject-Propagierung über verschachtelte Do-Kanten.
    struct FormEdge {
        QPDFObjGen child;
        double edgeNorm;
    };
    std::map<QPDFObjGen, std::vector<FormEdge>> formEdges;
    std::set<QPDFObjGen> scannedForms;
    std::vector<QPDFObjGen> queue;
    for (auto const& kv : formRootBounds) {
        if (!unsafeForms.count(kv.first)) {
            queue.push_back(kv.first);
        }
    }

    while (!queue.empty()) {
        QPDFObjGen fog = queue.back();
        queue.pop_back();
        if (!scannedForms.insert(fog).second) { continue; }
        if (unsafeForms.count(fog)) { continue; }
        auto fit = formStreams.find(fog);
        if (fit == formStreams.end()) { continue; }

        QPDFObjectHandle fdict = dict_of(fit->second);
        bool hasOwnResources = fdict.hasKey("/Resources");
        std::map<std::string, QPDFObjectHandle> childForms;
        if (hasOwnResources) {
            minCollectResourceForms(fdict.getKey("/Resources"), childForms);
        }
        // Formen ohne Kind-Formen und mit eigenem /Resources (oder ohne Do) brauchen
        // keinen Kind-Edge-Scan, außer wenn /Resources fehlt (könnte geerbte Formen rufen).
        if (childForms.empty() && hasOwnResources) { continue; }

        std::string decoded;
        if (!font6_content_stream_bytes(fit->second, decoded)
            || decoded.size() > streamCap) {
            markAllFormsUnsafe(childForms);
            continue;
        }
        MinMat2D ctm{};
        std::vector<MinMat2D> stack;
        bool inText = false;
        bool inPath = false;
        bool broken = false;
        std::vector<MinDoCall> doCalls;
        if (!minScanStreamCtmAndDo(decoded, ctm, stack, inText, inPath,
                                   broken, doCalls)) {
            markAllFormsUnsafe(childForms);
        }
        if (!hasOwnResources && !doCalls.empty()) {
            // Form ohne /Resources führt Do aus – vererbte Ziele sind unbekannt.
            // Sicherheitsnetz: alle Formen dieser Runde als unsicher markieren.
            for (auto const& fkv : formStreams) {
                unsafeForms.insert(fkv.first);
            }
            break;
        }
        auto& edges = formEdges[fog];
        for (auto const& call : doCalls) {
            auto cit = childForms.find(call.name);
            if (cit == childForms.end()) { continue; }
            QPDFObjGen cog = cit->second.getObjGen();
            if (call.unsafe) {
                unsafeForms.insert(cog);
                continue;
            }
            MinMat2D childMat;
            if (!minReadPdfMatrix(dict_of(cit->second).getKey("/Matrix"), childMat)) {
                unsafeForms.insert(cog);
                continue;
            }
            MinMat2D combined = minMatMul(call.ctm, childMat);
            double edgeNorm = minMatIsFinite(combined)
                ? minMatSpectralNorm(combined) : 0.0;
            if (!std::isfinite(edgeNorm) || edgeNorm <= 0.0) {
                unsafeForms.insert(cog);
                continue;
            }
            edges.push_back({ cog, edgeNorm });
            if (!scannedForms.count(cog) && !unsafeForms.count(cog)) {
                queue.push_back(cog);
            }
        }
    }

    // Transitiv alle Kinder unsicherer Formen ebenfalls als unsicher markieren.
    {
        std::vector<QPDFObjGen> uq(unsafeForms.begin(), unsafeForms.end());
        while (!uq.empty()) {
            QPDFObjGen u = uq.back();
            uq.pop_back();
            auto fit = formStreams.find(u);
            if (fit == formStreams.end()) { continue; }
            std::map<std::string, QPDFObjectHandle> cf;
            minCollectResourceForms(dict_of(fit->second).getKey("/Resources"), cf);
            for (auto const& kv : cf) {
                if (unsafeForms.insert(kv.second.getObjGen()).second) {
                    uq.push_back(kv.second.getObjGen());
                }
            }
        }
    }

    // DFS mit Zyklus- & Tiefenerkennung: konservatives Maximum über alle Aufrufpfade.
    std::map<QPDFObjGen, double> formBounds;
    std::set<QPDFObjGen> visiting;
    std::function<void(QPDFObjGen, double, int)> propagate =
        [&](QPDFObjGen node, double scale, int depth) {
            if (unsafeForms.count(node)) { return; }
            if (depth > 32 || visiting.count(node)
                || !std::isfinite(scale) || scale <= 0.0) {
                unsafeForms.insert(node);
                return;
            }
            auto it = formBounds.find(node);
            if (it != formBounds.end() && scale <= it->second) {
                return; // Bereits mit >= dieser Schranke propagiert.
            }
            formBounds[node] = scale;
            visiting.insert(node);
            auto eit = formEdges.find(node);
            if (eit != formEdges.end()) {
                for (auto const& e : eit->second) {
                    propagate(e.child, scale * e.edgeNorm, depth + 1);
                }
            }
            visiting.erase(node);
        };

    for (auto const& kv : formRootBounds) {
        propagate(kv.first, kv.second, 0);
    }

    for (auto const& kv : formBounds) {
        if (unsafeForms.count(kv.first)) { continue; }
        if (!std::isfinite(kv.second) || kv.second <= 0.0) { continue; }
        MinQuantContext ctx;
        ctx.enabled = true;
        ctx.outerScale = kv.second;
        contexts[kv.first] = std::move(ctx);
    }
}

} // namespace

/// Größen-Cap pro Stream (dekodiert): Darüber lohnt kein Halten im Speicher.
long const minContentStreamCapBytes = 8 * 1024 * 1024;
/// Erweitertes serielles Cap für Vektor-Quantisierung (z. B. 20-MB-Kartenstrom in statab).
size_t const minVectorQuantStreamCapBytes = 32 * 1024 * 1024;

namespace {

/// Paket B: libdeflate-Level für vorab kodierte Inhaltsstreams (1..12;
/// 0 = System-zlib Level 9). Level 10 (near-optimal) trifft in der Messung
/// (Runs/writer-B2-20261206) nahezu die B3-Größe (-17 % Produktliste) bei
/// begrenzter P-Core-Parallelisierung unterhalb der seriellen B2-Wandzeit.
int const kContentFlateLevel = 10;

/// Gesamtbudget je Auftrag für parallele Kodierung (Eingabepuffer + max.
/// Ausgabepuffer + Verifikations-/Minify-Arbeitsbereich + Encoder-Zustand).
constexpr size_t contentFlateBudgetForPhysicalMemory(uint64_t physicalBytes)
{
    constexpr uint64_t minimum = 64ULL * 1024 * 1024;
    constexpr uint64_t maximum = 512ULL * 1024 * 1024;
    return static_cast<size_t>(std::clamp(physicalBytes / 64, minimum, maximum));
}
static_assert(contentFlateBudgetForPhysicalMemory(0) == 64 * 1024 * 1024);
static_assert(contentFlateBudgetForPhysicalMemory(4ULL << 30) == 64 * 1024 * 1024);
static_assert(contentFlateBudgetForPhysicalMemory(24ULL << 30) == 384 * 1024 * 1024);
static_assert(contentFlateBudgetForPhysicalMemory(UINT64_MAX) == 512 * 1024 * 1024);

size_t contentFlateParallelBudgetBytes()
{
    static size_t const cached = [] {
        uint64_t physicalBytes = 0;
        size_t size = sizeof(physicalBytes);
        if (sysctlbyname("hw.memsize", &physicalBytes, &size, nullptr, 0) != 0
            || size != sizeof(physicalBytes)) {
            physicalBytes = 0; // conservative 64 MiB fallback
        }
        return contentFlateBudgetForPhysicalMemory(physicalBytes);
    }();
    return cached;
}

/// Einzelner Stream über dieser dekodierten Grenze läuft direkt seriell,
/// damit weder Batch-Puffer noch Minify-Token den Speicher aufblähen.
size_t const kContentFlateSingleStreamParallelCap = 2 * 1024 * 1024;

size_t contentFlateEncoderStateBytes(int level)
{
    // Gemessen mit libdeflate 1.25 (libdeflate_alloc_compressor_ex):
    // Level 1..9: 668 KiB; Level 10..12 (near-optimal): 8.6 MiB.
    if (level <= 0) { return 512 * 1024; }
    return level >= 10 ? (9 * 1024 * 1024) : (768 * 1024);
}

size_t contentFlateMaxOutBound(int level, size_t inBytes)
{
    if (level <= 0) {
        return static_cast<size_t>(compressBound(static_cast<uLong>(inBytes)));
    }
    return libdeflate_zlib_compress_bound(nullptr, inBytes);
}

unsigned contentFlatePCoreCount()
{
    static unsigned const cached = []() -> unsigned {
        int32_t pcores = 0;
        size_t sz = sizeof(pcores);
        if (sysctlbyname("hw.perflevel0.physicalcpu", &pcores, &sz,
                         nullptr, 0) == 0 && pcores > 0) {
            return static_cast<unsigned>(pcores);
        }
        unsigned hc = std::thread::hardware_concurrency();
        return std::min<unsigned>(4u, std::max<unsigned>(1u, hc));
    }();
    return cached;
}

std::atomic<unsigned>& contentFlateActiveSlots()
{
    static std::atomic<unsigned> slots{0};
    return slots;
}

/// Reserviert bis zu `wanted` Worker-Slots aus dem prozessweiten P-Core-Budget
/// (berücksichtigt gleichzeitige Aufträge). Mindestens 1 (Caller) bleibt lokal.
class ContentFlateSlotLease {
    unsigned reserved_ = 0;
    unsigned workers_ = 1;
public:
    ContentFlateSlotLease() = default;
    void acquire(unsigned wanted, unsigned limit)
    {
        release();
        if (wanted <= 1 || limit <= 1) { workers_ = 1; return; }
        unsigned cap = std::min(wanted, limit);
        auto& active = contentFlateActiveSlots();
        unsigned cur = active.load(std::memory_order_relaxed);
        while (true) {
            unsigned avail = cur < limit ? (limit - cur) : 0;
            unsigned take = std::min(cap, avail);
            if (take <= 1) {
                reserved_ = 0;
                workers_ = 1;
                return;
            }
            if (active.compare_exchange_weak(cur, cur + take,
                                             std::memory_order_acq_rel,
                                             std::memory_order_relaxed)) {
                reserved_ = take;
                workers_ = take;
                return;
            }
        }
    }
    void release()
    {
        if (reserved_ > 0) {
            contentFlateActiveSlots().fetch_sub(reserved_,
                                                std::memory_order_acq_rel);
            reserved_ = 0;
        }
        workers_ = 1;
    }
    ~ContentFlateSlotLease() { release(); }
    unsigned workers() const { return workers_; }
    ContentFlateSlotLease(ContentFlateSlotLease const&) = delete;
    ContentFlateSlotLease& operator=(ContentFlateSlotLease const&) = delete;
};

/// Thread-sicherer Abbruch-Prüfer für parallele Worker.
struct ContentFlateCancelCheck {
    int (*fn)(void*) = nullptr;
    void* ctx = nullptr;
    std::atomic<bool> tripped{false};
    std::mutex mu;

    bool isCancelled()
    {
        if (tripped.load(std::memory_order_acquire)) { return true; }
        if (!fn) { return false; }
        std::lock_guard<std::mutex> g(mu);
        if (tripped.load(std::memory_order_relaxed)) { return true; }
        if (fn(ctx) == 0) {
            tripped.store(true, std::memory_order_release);
            return true;
        }
        return false;
    }
};

/// Kodiert `plain` als zlib-Strom (RFC 1950) in einen temporären Puffer und
/// prüft das vollständige Ergebnis durch Dekodieren mit System-zlib (dem
/// Dekoder von qpdf). false = nichts übernehmen, alte Bytes bleiben.
class ContentFlatePacker {
    int level_;
    libdeflate_compressor* ld_ = nullptr;
    std::string check_;
public:
    explicit ContentFlatePacker(int level) : level_(level) {
        if (level_ > 0) {
            ld_ = libdeflate_alloc_compressor(level_);
        }
    }
    ~ContentFlatePacker() { if (ld_) { libdeflate_free_compressor(ld_); } }
    ContentFlatePacker(ContentFlatePacker const&) = delete;
    ContentFlatePacker& operator=(ContentFlatePacker const&) = delete;

    bool pack(std::string const& plain, std::string& packed, bool verify = true)
    {
        if (plain.empty()) { return false; }
        std::string tmp;
        if (level_ <= 0) {
            uLong bound = compressBound(static_cast<uLong>(plain.size()));
            tmp.resize(static_cast<size_t>(bound));
            uLong destLen = bound;
            if (compress2(reinterpret_cast<Bytef*>(&tmp[0]), &destLen,
                          reinterpret_cast<Bytef const*>(plain.data()),
                          static_cast<uLong>(plain.size()), Z_BEST_COMPRESSION)
                != Z_OK) {
                return false;
            }
            tmp.resize(static_cast<size_t>(destLen));
        } else {
            if (!ld_) { return false; }
            size_t bound = libdeflate_zlib_compress_bound(ld_, plain.size());
            tmp.resize(bound);
            size_t written = libdeflate_zlib_compress(ld_, plain.data(),
                                                      plain.size(),
                                                      &tmp[0], bound);
            if (written == 0) { return false; }
            tmp.resize(written);
        }
        // Vollständig zurücklesen: exakt die Ausgangsbytes, kein Rest.
        if (verify) {
        check_.resize(plain.size());
        uLongf checkLen = static_cast<uLongf>(check_.size());
        if (uncompress(reinterpret_cast<Bytef*>(&check_[0]), &checkLen,
                       reinterpret_cast<Bytef const*>(tmp.data()),
                       static_cast<uLong>(tmp.size())) != Z_OK
            || checkLen != plain.size()
            || std::memcmp(check_.data(), plain.data(), plain.size()) != 0) {
            return false;
        }
        }
        if (tmp.capacity() > tmp.size() + 4096) {
            std::string tight(tmp.data(), tmp.size());
            packed.swap(tight);
        } else {
            packed.swap(tmp);
        }
        return true;
    }
};

struct ContentEncodeJob {
    QPDFObjectHandle stream; // Nur vom besitzenden Thread anfassen!
    QPDFObjectHandle filter;
    QPDFObjectHandle decodeParms;
    long long before = 0;
    MinQuantContext quantCtx;
    std::string input;       // unveränderliche dekodierte Bytes für Worker
    std::string packed;
    bool changed = false;
    bool packedOk = false;
    bool packUnchanged = false; // only the single-write, encoded-byte path
    bool packOnly = false; // never change decoded bytes (post-minify repack)
};

bool minZlibCompress9(std::string const& plain, std::string& out)
{
    if (plain.empty()) { return false; }
    uLong bound = compressBound(static_cast<uLong>(plain.size()));
    std::string tmp;
    tmp.resize(static_cast<size_t>(bound));
    uLong destLen = bound;
    if (compress2(reinterpret_cast<Bytef*>(&tmp[0]), &destLen,
                  reinterpret_cast<Bytef const*>(plain.data()),
                  static_cast<uLong>(plain.size()),
                  Z_BEST_COMPRESSION) != Z_OK) {
        return false;
    }
    tmp.resize(static_cast<size_t>(destLen));
    out.swap(tmp);
    return true;
}

/// Führt Minify (+ optional Vektor-Quantisierung) und Flate-Packing mit
/// striktem Never-Grow auf komprimierten Bytes (sowohl gegen Original als auch
/// gegen unquantisiertes Minify) für einen Job aus.
void processContentEncodeJob(ContentEncodeJob& job, ContentFlatePacker& packer)
{
    std::string minified;
    bool didQuantize = false;
    size_t unqLen = 0;
    if (job.packOnly || !minMinifyOneEx(job.input, job.quantCtx, minified, didQuantize, &unqLen)) {
        // Minification is optional; packing the ORIGINAL decoded bytes is
        // still useful (and often substantially smaller than serial zlib-9).
        // Never reinterpret rejected syntax, never accept equal/larger bytes.
        if (job.packUnchanged && packer.pack(job.input, job.packed)
            && static_cast<long long>(job.packed.size()) < job.before) {
            job.changed = true;
            job.packedOk = true;
        } else {
            job.changed = false;
            job.packedOk = false;
            std::string().swap(job.packed);
        }
        std::string().swap(job.input);
        return;
    }

    std::string packedQ;
    bool packedQOk = packer.pack(minified, packedQ);

    if (didQuantize) {
        bool checkUnq = (job.input.size() <= 4096)
            || (minified.size() * 100 >= unqLen * 98)
            || !packedQOk
            || (static_cast<long long>(packedQ.size()) >= job.before);
        if (checkUnq) {
            std::string unq;
            std::string packedU;
            bool packedUOk = false;
            if (minMinifyOne(job.input, unq)) {
                packedUOk = packer.pack(unq, packedU);
            }
            if (packedQOk
                && static_cast<long long>(packedQ.size()) < job.before
                && (!packedUOk || packedQ.size() < packedU.size())) {
                job.changed = true;
                job.packedOk = true;
                job.packed.swap(packedQ);
                std::string().swap(job.input);
                return;
            }
            if (packedUOk
                && static_cast<long long>(packedU.size()) < job.before) {
                job.changed = true;
                job.packedOk = true;
                job.packed.swap(packedU);
                std::string().swap(job.input);
                return;
            }
            if (!packedQOk && !packedUOk) {
                // Fallback auf zlib-9 im Main-Thread (selten).
                if (!unq.empty()) {
                    job.changed = true;
                    job.packedOk = false;
                    job.input.swap(unq);
                    return;
                }
            }
            job.changed = false;
            job.packedOk = false;
            std::string().swap(job.input);
            return;
        }
        // Großer Stream (>64 KB) mit >5 % dekodierter Ersparnis & packedQ < before:
        job.changed = true;
        job.packedOk = true;
        job.packed.swap(packedQ);
        std::string().swap(job.input);
        return;
    }

    // Verlustfreier Pfad (keine Quantisierung geändert):
    if (packedQOk) {
        if (static_cast<long long>(packedQ.size()) < job.before) {
            job.changed = true;
            job.packedOk = true;
            job.packed.swap(packedQ);
        } else {
            job.changed = false;
            job.packedOk = false;
        }
        std::string().swap(job.input);
    } else {
        job.changed = true;
        job.packedOk = false;
        job.input.swap(minified);
    }
}

/// Begrenzter Worker-Pool für einen `pdfcore_minify_content_streams`-Aufruf.
/// Hält je Worker genau einen Compressor über mehrere Batches und fährt beim
/// Verlassen (auch bei Abbruch/Ausnahme) alle Threads sauber herunter.
class ContentFlatePool {
    int level_;
    ContentFlateSlotLease lease_;
    ContentFlatePacker mainPacker_;
    std::vector<std::thread> workers_;
    std::mutex mu_;
    std::condition_variable cvStart_;
    std::condition_variable cvDone_;
    bool stop_ = false;
    size_t batchGen_ = 0;
    unsigned activeWorkers_ = 0;
    std::vector<ContentEncodeJob>* jobs_ = nullptr;
    std::vector<size_t> const* order_ = nullptr;
    std::atomic<size_t> nextIdx_{0};
    ContentFlateCancelCheck* cancel_ = nullptr;

    void processSlice(ContentFlatePacker& packer)
    {
        auto& jobs = *jobs_;
        auto const& order = *order_;
        size_t const n = order.size();
        while (true) {
            if (cancel_ && cancel_->isCancelled()) { break; }
            size_t k = nextIdx_.fetch_add(1, std::memory_order_relaxed);
            if (k >= n) { break; }
            auto& job = jobs[order[k]];
            try {
                processContentEncodeJob(job, packer);
            } catch (...) {
                job.changed = false;
                job.packedOk = false;
                std::string().swap(job.input);
            }
        }
    }

    void workerLoop()
    {
        ContentFlatePacker packer(level_);
        size_t seenGen = 0;
        while (true) {
            {
                std::unique_lock<std::mutex> g(mu_);
                cvStart_.wait(g, [&] { return stop_ || batchGen_ != seenGen; });
                if (stop_) { return; }
                seenGen = batchGen_;
            }
            processSlice(packer);
            {
                std::lock_guard<std::mutex> g(mu_);
                if (--activeWorkers_ == 0) {
                    cvDone_.notify_one();
                }
            }
        }
    }

public:
    ContentFlatePool(int level, unsigned wantedWorkers, unsigned pcoreLimit)
        : level_(level),
          mainPacker_(level)
    {
        lease_.acquire(wantedWorkers, pcoreLimit);
        unsigned bg = lease_.workers() > 1 ? (lease_.workers() - 1) : 0;
        workers_.reserve(bg);
        try {
            for (unsigned i = 0; i < bg; ++i) {
                workers_.emplace_back([this] { workerLoop(); });
            }
        } catch (...) {
            shutdown();
            throw;
        }
    }

    ~ContentFlatePool() { shutdown(); }

    void shutdown()
    {
        if (workers_.empty()) { return; }
        {
            std::lock_guard<std::mutex> g(mu_);
            stop_ = true;
        }
        cvStart_.notify_all();
        for (auto& t : workers_) {
            if (t.joinable()) { t.join(); }
        }
        workers_.clear();
        lease_.release();
    }

    unsigned workerCount() const { return static_cast<unsigned>(workers_.size() + 1); }

    ContentFlatePacker& mainPacker() { return mainPacker_; }

    void runBatch(std::vector<ContentEncodeJob>& jobs,
                  std::vector<size_t> const& order,
                  ContentFlateCancelCheck* cancel)
    {
        jobs_ = &jobs;
        order_ = &order;
        cancel_ = cancel;
        nextIdx_.store(0, std::memory_order_release);
        if (!workers_.empty()) {
            {
                std::lock_guard<std::mutex> g(mu_);
                activeWorkers_ = static_cast<unsigned>(workers_.size());
                ++batchGen_;
            }
            cvStart_.notify_all();
        }
        processSlice(mainPacker_);
        if (!workers_.empty()) {
            std::unique_lock<std::mutex> g(mu_);
            cvDone_.wait(g, [&] { return activeWorkers_ == 0; });
        }
        jobs_ = nullptr;
        order_ = nullptr;
        cancel_ = nullptr;
    }

    ContentFlatePool(ContentFlatePool const&) = delete;
    ContentFlatePool& operator=(ContentFlatePool const&) = delete;
};

void applyLegacyFlateFallback(QPDFObjectHandle& stream,
                              QPDFObjectHandle const& filter,
                              QPDFObjectHandle const& decodeParms,
                              std::string const& minified,
                              long long before,
                              int& count,
                              long long& saved)
{
    std::string packed;
    if (!minZlibCompress9(minified, packed)) { return; }
    long long after = static_cast<long long>(packed.size());
    if (after < before) {
        stream.replaceStreamData(packed, filter, decodeParms);
        saved += before - after;
        ++count;
    }
}

} // namespace

int pdfcore_minify_content_streams(pdfcore_document_t *doc,
                                   int *streamsMinified,
                                   long long *bytesSavedEstimate)
{
    PDFCORE_GUARD_BEGIN
    return pdfcore_minify_content_streams_v2(
        doc, 0, 0, nullptr, nullptr, streamsMinified, bytesSavedEstimate);
    PDFCORE_GUARD_END(-1)
}

int pdfcore_minify_content_streams_ex(pdfcore_document_t *doc,
                                      int writer_takes_encoded,
                                      int *streamsMinified,
                                      long long *bytesSavedEstimate)
{
    PDFCORE_GUARD_BEGIN
    return pdfcore_minify_content_streams_v2(
        doc, writer_takes_encoded, 0, nullptr, nullptr,
        streamsMinified, bytesSavedEstimate);
    PDFCORE_GUARD_END(-1)
}

int pdfcore_minify_content_streams_cancellable(
    pdfcore_document_t *doc,
    int writer_takes_encoded,
    int (*should_continue)(void *context),
    void *context,
    int *streamsMinified,
    long long *bytesSavedEstimate)
{
    PDFCORE_GUARD_BEGIN
    return pdfcore_minify_content_streams_v2(
        doc, writer_takes_encoded, 0, should_continue, context,
        streamsMinified, bytesSavedEstimate);
    PDFCORE_GUARD_END(-1)
}

static int minifyContentStreamsImpl(
    pdfcore_document_t *doc,
    int writer_takes_encoded,
    int quantize_vectors,
    bool pack_only,
    int (*should_continue)(void *context),
    void *context,
    int *streamsMinified,
    long long *bytesSavedEstimate)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return -1; }
    if (streamsMinified) { *streamsMinified = 0; }
    if (bytesSavedEstimate) { *bytesSavedEstimate = 0; }
    try {
        ContentFlateCancelCheck cancel{should_continue, context};
        if (cancel.isCancelled()) { return PDFCORE_ERR_CANCELLED; }

        bool const doQuant = (quantize_vectors != 0);
        size_t const streamCap = (doQuant || pack_only)
            ? minVectorQuantStreamCapBytes
            : static_cast<size_t>(minContentStreamCapBytes);

        // Ziele: Seiten-/Contents + Form-XObjects (Tiling-Patterns bewusst
        // ausgenommen – selten, eigene Semantik, eigener Pass).
        std::set<QPDFObjGen> pageContents;
        collect_page_content_ids(doc->qpdf, pageContents);

        struct Target {
            QPDFObjectHandle stream;
        };
        std::vector<Target> targets;
        std::set<QPDFObjGen> seen;
        std::map<QPDFObjGen, QPDFObjectHandle> formStreams;
        for (auto const& og : pageContents) {
            QPDFObjectHandle obj =
                doc->qpdf.getObjectByObjGen(og);
            if (obj.isStream() && seen.insert(og).second) {
                targets.push_back({ obj });
            }
        }
        for (auto& obj : doc->qpdf.getAllObjects()) {
            if (!obj.isStream()) { continue; }
            QPDFObjectHandle sub =
                dict_of(obj).getKey("/Subtype");
            if (!(sub.isName() && sub.getName() == "/Form")) {
                continue;
            }
            formStreams[obj.getObjGen()] = obj;
            if (seen.insert(obj.getObjGen()).second) {
                targets.push_back({ obj });
            }
        }

        // CTM-/UserUnit-/Form-Skalenanalyse nur bei aktivierter Quantisierung.
        std::map<QPDFObjGen, MinQuantContext> quantContexts;
        if (doQuant) {
            minBuildQuantContexts(doc->qpdf, formStreams, streamCap, quantContexts);
            if (cancel.isCancelled()) { return PDFCORE_ERR_CANCELLED; }
        }

        // Paket B: Vorab kodieren nur, wenn der Aufrufer zusichert, dass der
        // finale Write diese Bytes übernehmen darf (Single-Write ohne
        // Linearisierung). Verschlüsselte Eingaben und ein Writer mit Zopfli
        // (QPDF_ZOPFLI) bleiben ohne setFilterOnWrite(false), nutzen aber
        // denselben parallelen libdeflate-Pool (Level 6) für schnelles Never-Grow.
        bool const preEncode = writer_takes_encoded != 0
            && !doc->qpdf.isEncrypted() && !Pl_Flate::zopfli_enabled();

        if (pack_only && !preEncode) return 0;

        int const level = preEncode ? kContentFlateLevel : 6;
        size_t const memBudget = contentFlateParallelBudgetBytes();
        unsigned const pcores = contentFlatePCoreCount();
        size_t const encState = contentFlateEncoderStateBytes(level);
        unsigned maxWorkers = pcores;
        // Encoder-Zustand darf höchstens 5/8 des Budgets belegen, damit stets
        // ausreichend Datenbudget für den Batch bleibt.
        size_t const maxEncBudget = (memBudget * 5) / 8;
        if (encState > 0 && maxWorkers > 1) {
            unsigned byMem = static_cast<unsigned>(maxEncBudget / encState);
            maxWorkers = std::max(1u, std::min(maxWorkers, byMem));
        }

        size_t const minParallelBytes = (level >= 10)
            ? (96 * 1024) : (256 * 1024);
        size_t const minBytesPerWorker = (level >= 10)
            ? (64 * 1024) : (128 * 1024);

        int count = 0;
        long long saved = 0;

        std::unique_ptr<ContentFlatePacker> serialPacker;
        std::unique_ptr<ContentFlatePool> pool;
        std::vector<ContentEncodeJob> batch;
        size_t batchDataBytes = 0;
        size_t batchInputBytes = 0;
        size_t batchMaxStream = 0;

        auto ensureSerialPacker = [&]() -> ContentFlatePacker& {
            if (!serialPacker) {
                serialPacker = std::make_unique<ContentFlatePacker>(level);
            }
            return *serialPacker;
        };

        auto commitJob = [&](ContentEncodeJob& job) {
            if (!job.changed) { return; }
            if (job.packedOk) {
                long long after = static_cast<long long>(job.packed.size());
                if (after < job.before) {
                    if (preEncode) {
                        job.stream.replaceStreamData(
                            job.packed,
                            QPDFObjectHandle::newName("/FlateDecode"),
                            QPDFObjectHandle::newNull());
                        job.stream.setFilterOnWrite(false);
                    } else {
                        job.stream.replaceStreamData(
                            job.packed, job.filter, job.decodeParms);
                    }
                    saved += job.before - after;
                    ++count;
                }
            } else {
                applyLegacyFlateFallback(job.stream, job.filter,
                                         job.decodeParms, job.input,
                                         job.before, count, saved);
            }
        };

        auto flushBatch = [&]() -> bool {
            if (batch.empty()) { return true; }
            if (cancel.isCancelled()) {
                batch.clear();
                batchDataBytes = 0;
                batchInputBytes = 0;
                batchMaxStream = 0;
                return false;
            }
            bool useParallel = (maxWorkers > 1 && batch.size() >= 2
                                && batchInputBytes >= minParallelBytes);
            if (useParallel) {
                if (!pool) {
                    unsigned byWork = static_cast<unsigned>(
                        std::max<size_t>(1, batchInputBytes / minBytesPerWorker));
                    unsigned want = std::min<unsigned>(
                        maxWorkers,
                        std::min<unsigned>(static_cast<unsigned>(batch.size()),
                                           std::max(2u, byWork)));
                    serialPacker.reset();
                    pool = std::make_unique<ContentFlatePool>(
                        level, want, pcores);
                }
                // LPT-Reihenfolge: größte Streams zuerst, minimiert Tail-Latenz.
                std::vector<size_t> order(batch.size());
                for (size_t i = 0; i < batch.size(); ++i) { order[i] = i; }
                std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
                    return batch[a].input.size() > batch[b].input.size();
                });
                pool->runBatch(batch, order, &cancel);
            } else {
                ContentFlatePacker& packer = pool
                    ? pool->mainPacker()
                    : ensureSerialPacker();
                for (auto& job : batch) {
                    if (cancel.isCancelled()) { break; }
                    processContentEncodeJob(job, packer);
                }
            }
            if (cancel.isCancelled()) {
                batch.clear();
                batchDataBytes = 0;
                batchInputBytes = 0;
                batchMaxStream = 0;
                return false;
            }
            // Übernahme in qpdf deterministisch auf dem besitzenden Thread.
            for (auto& job : batch) {
                commitJob(job);
            }
            batch.clear();
            batchDataBytes = 0;
            batchInputBytes = 0;
            batchMaxStream = 0;
            return true;
        };

        auto batchMemoryFor = [&](size_t nextDataBytes, size_t nextMaxStream) -> size_t {
            unsigned w = pool ? pool->workerCount() : maxWorkers;
            // Je Worker: Encoder-Zustand + Verifikationspuffer + Minify-Arbeitsbereich.
            size_t workerMem = static_cast<size_t>(w) * (encState + 2 * nextMaxStream);
            return workerMem + nextDataBytes;
        };

        for (auto const& target : targets) {
            if (cancel.isCancelled()) {
                batch.clear();
                return PDFCORE_ERR_CANCELLED;
            }
            QPDFObjectHandle stream = target.stream;
            QPDFObjectHandle dict = dict_of(stream);
            QPDFObjectHandle filter = dict.getKey("/Filter");
            bool plain = filter.isNull();
            bool flateOnly = filter_is_flate_only(dict);
            // Nur verpackungsfreie oder reine Flate-Streams – Ketten mit
            // LZW/ASCII85/RunLength kann die Bridge nicht zurückschreiben;
            // /DecodeParms (z. B. Predictor-Semantik) bleibt unberührt.
            if (!plain && !flateOnly) { continue; }
            if (!plain && dict.hasKey("/DecodeParms")) { continue; }

            std::string decoded;
            if (!font6_content_stream_bytes(stream, decoded)) { continue; }
            if (decoded.empty() || decoded.size() > streamCap) {
                continue;
            }

            MinQuantContext qctx;
            if (doQuant) {
                auto qit = quantContexts.find(stream.getObjGen());
                if (qit != quantContexts.end()) {
                    qctx = qit->second;
                }
            }

            if (plain && !preEncode) {
                std::string minified;
                bool didQuantize = false;
                size_t unqLen = 0;
                if (!minMinifyOneEx(decoded, qctx, minified, didQuantize, &unqLen)) {
                    continue;
                }
                std::shared_ptr<Buffer> rawBuf = stream.getRawStreamData();
                long long before =
                    rawBuf ? static_cast<long long>(rawBuf->getSize()) : 0;
                if (didQuantize && minified.size() >= unqLen) {
                    std::string unq;
                    if (minMinifyOne(decoded, unq)) {
                        minified.swap(unq);
                    } else {
                        continue;
                    }
                }
                long long after = static_cast<long long>(minified.size());
                if (after < before) {
                    stream.replaceStreamData(minified, filter,
                                             dict.getKey("/DecodeParms"));
                    saved += before - after;
                    ++count;
                }
                continue;
            }

            // Paket B: vorab kodieren (ggf. parallel im Speicherbudget).
            std::shared_ptr<Buffer> rawBuf = stream.getRawStreamData();
            long long before =
                rawBuf ? static_cast<long long>(rawBuf->getSize()) : 0;

            size_t inBytes = decoded.size();
            size_t itemDataBytes = inBytes + contentFlateMaxOutBound(level, inBytes);
            bool tooBigForParallel =
                (inBytes > kContentFlateSingleStreamParallelCap)
                || (maxWorkers <= 1)
                || (batchMemoryFor(itemDataBytes, inBytes) > memBudget);

            if (tooBigForParallel) {
                // Flush pending input before allocating serial scratch space.
                if (!flushBatch()) { return PDFCORE_ERR_CANCELLED; }
                // Großer Einzelstrom (oder serieller Pfad): direkt seriell.
                ContentEncodeJob job;
                job.stream = stream;
                job.filter = filter;
                job.decodeParms = dict.getKey("/DecodeParms");
                job.before = before;
                job.packUnchanged = preEncode;
                job.packOnly = pack_only;
                job.quantCtx = std::move(qctx);
                job.input.swap(decoded);
                ContentFlatePacker& packer = pool
                    ? pool->mainPacker()
                    : ensureSerialPacker();
                processContentEncodeJob(job, packer);
                commitJob(job);
                continue;
            }

            // Passt der nächste Stream noch ins Budget? Sonst Batch flushen.
            size_t nextData = batchDataBytes + itemDataBytes;
            size_t nextMax = std::max(batchMaxStream, inBytes);
            if (!batch.empty() && batchMemoryFor(nextData, nextMax) > memBudget) {
                if (!flushBatch()) { return PDFCORE_ERR_CANCELLED; }
            }

            ContentEncodeJob job;
            job.stream = stream;
            job.filter = filter;
            job.decodeParms = dict.getKey("/DecodeParms");
            job.before = before;
            job.packUnchanged = preEncode;
            job.packOnly = pack_only;
            job.quantCtx = std::move(qctx);
            job.input.swap(decoded);
            batchDataBytes += itemDataBytes;
            batchInputBytes += inBytes;
            batchMaxStream = std::max(batchMaxStream, inBytes);
            batch.push_back(std::move(job));
        }

        if (!flushBatch()) { return PDFCORE_ERR_CANCELLED; }

        if (streamsMinified) { *streamsMinified = count; }
        if (bytesSavedEstimate) { *bytesSavedEstimate = saved; }
        return 0;
    } catch (...) {
        return -1;
    }
    PDFCORE_GUARD_END(-1)
}
int pdfcore_minify_content_streams_v2(
    pdfcore_document_t *doc, int writer_takes_encoded, int quantize_vectors,
    int (*should_continue)(void *context), void *context,
    int *streamsMinified, long long *bytesSavedEstimate)
{
    PDFCORE_GUARD_BEGIN
    return minifyContentStreamsImpl(doc, writer_takes_encoded, quantize_vectors,
        false, should_continue, context, streamsMinified, bytesSavedEstimate);
    PDFCORE_GUARD_END(-1)
}

int pdfcore_pack_content_streams_losslessly(
    pdfcore_document_t *doc, int (*should_continue)(void *context), void *context,
    int *streamsPacked, long long *bytesSaved)
{
    PDFCORE_GUARD_BEGIN
    return minifyContentStreamsImpl(doc, 1, 0, true, should_continue, context,
        streamsPacked, bytesSaved);
    PDFCORE_GUARD_END(-1)
}

int pdfcore_space_inventory(pdfcore_document_t *doc,
                            long long document_bytes,
                            pdfcore_space_inventory_t *out)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !out) { return PDFCORE_ERR_OPEN; }
    std::memset(out, 0, sizeof(*out));
    try {
        out->document_bytes = document_bytes > 0 ? document_bytes : 0;

        std::set<QPDFObjGen> pageContents;
        collect_page_content_ids(doc->qpdf, pageContents);

        long long attributed = 0;
        for (auto& obj : doc->qpdf.getAllObjects()) {
            try {
            if (!obj.isStream()) { continue; }
            QPDFObjectHandle dict = obj.getDict();
            auto raw = obj.getRawStreamData();
            long long bytes = raw ? static_cast<long long>(raw->getSize()) : 0;

            QPDFObjectHandle type = dict.getKey("/Type");
            std::string typeName
                = type.isName() ? type.getName() : std::string();
            QPDFObjectHandle subtype = dict_of(obj).getKey("/Subtype");
            std::string subName
                = subtype.isName() ? subtype.getName() : std::string();

            char const* target = nullptr;
            if (subName == "/Image") {
                char const* imageClass = space_image_class(dict);
                if (std::strcmp(imageClass, "jpeg") == 0) {
                    out->jpeg_bytes += bytes;
                } else if (std::strcmp(imageClass, "jpx") == 0) {
                    out->jpx_bytes += bytes;
                } else if (std::strcmp(imageClass, "ccitt") == 0) {
                    out->ccitt_bytes += bytes;
                } else if (std::strcmp(imageClass, "jbig2") == 0) {
                    out->jbig2_bytes += bytes;
                } else if (std::strcmp(imageClass, "flate_image") == 0) {
                    out->flate_image_bytes += bytes;
                } else {
                    out->other_image_bytes += bytes;
                }
                attributed += bytes;
                continue;
            }
            if (typeName == "/FontFile" || typeName == "/FontFile2"
                || typeName == "/FontFile3" || dict.hasKey("/Length1")) {
                target = "font_program";
            } else if (typeName == "/Metadata" || subName == "/XML") {
                target = "metadata";
            } else if (typeName == "/EmbeddedFile") {
                target = "embedded_file";
            } else if (typeName == "/ObjStm") {
                target = "object_stream";
            } else if (subName == "/Form"
                       || pageContents.count(obj.getObjGen()) > 0) {
                target = "content_stream";
            }
            if (target == nullptr) { continue; }   // Rest → unattributed

            if (std::strcmp(target, "font_program") == 0) {
                out->font_program_bytes += bytes;
            } else if (std::strcmp(target, "content_stream") == 0) {
                out->content_stream_bytes += bytes;
            } else if (std::strcmp(target, "metadata") == 0) {
                out->metadata_bytes += bytes;
            } else if (std::strcmp(target, "embedded_file") == 0) {
                out->embedded_file_bytes += bytes;
            } else if (std::strcmp(target, "object_stream") == 0) {
                out->object_stream_bytes += bytes;
            }
            attributed += bytes;
            } catch (...) {
                // Einzelnes defektes Objekt: Restbilanz fängt es auf.
            }
        }

        long long residual = out->document_bytes - attributed;
        out->unattributed_bytes = residual > 0 ? residual : 0;
        return PDFCORE_OK;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

// ============================================================================
// Masterplan §9.6 (V2-3b) – Exact Palette / Indexed
// ============================================================================

int pdfcore_replace_image_object_indexed(pdfcore_document_t *doc,
                                         int obj_number, int generation,
                                         const unsigned char *indices, size_t indices_len,
                                         const unsigned char *palette, size_t palette_len,
                                         int width, int height,
                                         int bits_per_component,
                                         int palette_components,
                                         int decode_applied)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !indices || indices_len == 0 || !palette || palette_len == 0
        || width <= 0 || height <= 0) {
        return PDFCORE_ERR_OPEN;
    }
    try {
        // Strukturprüfung, bevor irgendetwas berührt wird. Die Bytes müssen
        // exakt zur Beschreibung passen – der Never-Grow und der Verlust-
        // freiheitsbeweis liegen beim Aufrufer (Swift), hier gilt: Was nicht
        // strukturell stimmig ist, wird verweigert, nicht repariert.
        if (bits_per_component != 1 && bits_per_component != 2
            && bits_per_component != 4 && bits_per_component != 8) {
            return PDFCORE_ERR_CHECK_FAILED;
        }
        if (palette_components != 1 && palette_components != 3) {
            return PDFCORE_ERR_CHECK_FAILED;
        }
        if (palette_len % static_cast<size_t>(palette_components) != 0) {
            return PDFCORE_ERR_CHECK_FAILED;
        }
        size_t const entries = palette_len / static_cast<size_t>(palette_components);
        if (entries == 0
            || entries > (static_cast<size_t>(1) << bits_per_component)) {
            // Mehr Einträge als 2^bpc könnten hinter hival zeigen – unbestimmt.
            return PDFCORE_ERR_CHECK_FAILED;
        }
        // Die Länge der Indizes kann der C-Kern nicht gegen die Zeilen-
        // packung prüfen: Die übergebenen Bytes sind bereits FLATE-KODIERT
        // (der Stream trägt /Filter /FlateDecode), die entpackte Länge
        // stünde erst nach dem Inflate fest. Die Zeilenpackung
        // (ceil(width*bpc/8) * height) ist damit Sache des Aufrufers –
        // bewiesen durch dessen bitgenaues Gate.

        QPDFObjectHandle target = find_image_object(doc->qpdf, obj_number, generation);
        if (target.isNull()) { return PDFCORE_ERR_CHECK_FAILED; }
        QPDFObjectHandle oldDict = dict_of(target);
        if (blocks_jpeg_replacement(oldDict, decode_applied != 0)) {
            return PDFCORE_ERR_CHECK_FAILED;
        }

        // Lookup IMMER als String – qpdf schreibt binäre Strings als Hex;
        // höchstens 768 Byte, der String ist die kleinste Form.
        QPDFObjectHandle lookup = QPDFObjectHandle::newString(
            std::string(reinterpret_cast<const char *>(palette), palette_len));
        QPDFObjectHandle indexed = QPDFObjectHandle::newArray();
        indexed.appendItem(QPDFObjectHandle::newName("/Indexed"));
        // War die Quelle schon indiziert, bleibt ihre Basis (etwa ein
        // ICC-Profil): Die Palette trägt die Werte dieses Farbraums.
        QPDFObjectHandle oldSpace = oldDict.getKey("/ColorSpace");
        QPDFObjectHandle sourceBase;
        if (oldSpace.isArray() && oldSpace.getArrayNItems() > 1
            && oldSpace.getArrayItem(0).isName()
            && oldSpace.getArrayItem(0).getName() == "/Indexed") {
            sourceBase = oldSpace.getArrayItem(1);
        }
        // Masterplan N5: War die Quelle direkt ein ICC-Bild, ist ihr Profil
        // die Basis – die Palette trägt Werte dieses Profils.
        if (!sourceBase.isArray() && is_icc_based(oldSpace)) {
            sourceBase = oldSpace;
        }
        if (sourceBase.isArray()
            && replacement_components(sourceBase) == palette_components) {
            indexed.appendItem(sourceBase);
        } else {
            indexed.appendItem(QPDFObjectHandle::newName(
                palette_components == 1 ? "/DeviceGray" : "/DeviceRGB"));
        }
        indexed.appendItem(QPDFObjectHandle::newInteger(
            static_cast<long long>(entries) - 1));
        indexed.appendItem(lookup);

        // Predictor 15 über die GEPACKTEN Indizes: /Colors 1 (ein Index je
        // Bildpunkt), /BitsPerComponent bpc, /Columns width. Jede PNG-Zeile
        // ist ceil(width*1*bpc/8) Bytes – exakt die Zeilenlänge der
        // byte-ausgerichteten Indizes oben.
        QPDFObjectHandle parms = QPDFObjectHandle::newDictionary();
        parms.replaceKey("/Predictor", QPDFObjectHandle::newInteger(15));
        parms.replaceKey("/Colors", QPDFObjectHandle::newInteger(1));
        parms.replaceKey("/BitsPerComponent",
                         QPDFObjectHandle::newInteger(bits_per_component));
        parms.replaceKey("/Columns", QPDFObjectHandle::newInteger(width));

        QPDFObjectHandle newDict = QPDFObjectHandle::newDictionary();
        newDict.replaceKey("/Type", QPDFObjectHandle::newName("/XObject"));
        newDict.replaceKey("/Subtype", QPDFObjectHandle::newName("/Image"));
        newDict.replaceKey("/Filter", QPDFObjectHandle::newName("/FlateDecode"));
        newDict.replaceKey("/DecodeParms", parms);
        newDict.replaceKey("/ColorSpace", indexed);
        newDict.replaceKey("/BitsPerComponent",
                           QPDFObjectHandle::newInteger(bits_per_component));
        newDict.replaceKey("/Width", QPDFObjectHandle::newInteger(width));
        newDict.replaceKey("/Height", QPDFObjectHandle::newInteger(height));

        // Masken- und Erklärbeziehungen mitnehmen (dieselbe Politik wie beim
        // Bilevel-Ersatz) – die Verweigerung steht oben in
        // blocks_jpeg_replacement (Farbschlüssel-/Stencil-/Decode-Fälle).
        for (char const* key : {"/SMask", "/Mask", "/SMaskInData"}) {
            QPDFObjectHandle v = oldDict.getKey(key);
            if (!v.isNull()) { newDict.replaceKey(key, v); }
        }
        if (!carry_smask_with_resize(doc, target, oldDict, newDict, width, height)) {
            return PDFCORE_ERR_CHECK_FAILED;
        }
        for (char const* key : {"/Intent", "/Interpolate", "/Metadata",
                                "/StructParent", "/OC"}) {
            QPDFObjectHandle v = oldDict.getKey(key);
            if (!v.isNull()) { newDict.replaceKey(key, v); }
        }

        std::string data(reinterpret_cast<const char *>(indices), indices_len);
        target.replaceStreamData(
            data, QPDFObjectHandle::newNull(), QPDFObjectHandle::newNull());
        QPDFObjectHandle streamDict = target.getDict();
        for (auto const& key : streamDict.getKeys()) {
            if (!newDict.hasKey(key) && key != "/Length") {
                streamDict.removeKey(key);
            }
        }
        for (auto const& key : newDict.getKeys()) {
            streamDict.replaceKey(key, newDict.getKey(key));
        }
        // Wie beim Flate-Ersatz: Der Index-Strom ist bereits optimiert.
        target.setFilterOnWrite(false);
        return PDFCORE_OK;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

// ============================================================================
// Phase V2-7 (Masterplan §13.7) – MRC Scan Engine: PDF-Rekonstruktion.
//
// Primitive, transaktionale Ersetzung des Full-Page-Raster-Draws einer
// Scan-Seite durch MRC-Layer:
//
//   Background-Image (JPEG) → Photo-Regionen (JPEG, Sub-Rects) →
//   Foreground-Maske (ImageMask: JBIG2 oder CCITT G4, schwarze Tinte)
//
// Die bestehende nicht-raster Semantik bleibt UNBERÜHRT: Text-Operatoren
// (inkl. unsichtbarer OCR-Layer, §13.2), Annotationen, Forms, Boxes und
// /Rotate werden nicht angefasst – ersetzt wird ausschließlich die
// cm/Do-Sequenz um das dominante Raster. Kein Seitenraster als
// Rekonstruktionsbasis (§13.7), keine lossy Symbol-Substitution (§13.11).
//
// Transaktionalität: ALLE Verweigerungsprüfungen laufen, bevor das erste
// Objekt erzeugt wird. Scheitert eine Prüfung, bleibt das Dokument
// vollständig unangetastet (PDFCORE_ERR_CHECK_FAILED).
// ============================================================================

namespace {

/* MRC-Konkatenationsbudget – dasselbe Maß wie die Font-Scans. Überschreitung
 * = Verweigerung (konservativ KEEP), nie still weiterscannen. */
size_t const mrc_concat_budget_bytes = 64 * 1024 * 1024;

/// Zahl minimal-dezimal für Content-Streams. PDF kennt KEINE
/// Exponentialschreibweise in Zahlen – %.6f mit Nullentrimmung, alles unter
/// 5e-7 wird zu "0". Genauigkeit 1e-6 pt ist um Größenordnungen feiner als
/// jede Scan-Platzierung. */
std::string mrc_num(double v)
{
    if (!(std::fabs(v) >= 5e-7)) { return "0"; }   // inkl. NaN → "0"
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.6f", v);
    std::string s(buf);
    if (s.find('.') != std::string::npos) {
        auto last = s.find_last_not_of('0');
        if (s[last] == '.') { --last; }
        s.erase(last + 1);
    }
    return s;
}

/// Fundstelle des Raster-Draws: die SECHS Zahlen vor "cm" plus das folgende
/// "/Name Do". Spann-Ende ist das Byte NACH dem "Do".
struct MrcDrawMatch {
    bool found = false;
    size_t spanStart = 0;
    size_t spanEnd = 0;
    double matrix[6] = { 1, 0, 0, 1, 0, 0 };
};

/// Scannt die KONKATENIERTEN Content-Bytes nach der cm/Do-Sequenz um `want`
/// (Name MIT führendem Slash). Rückgabe: doCount = Anzahl ALLER "Do"-Aufrufe
/// mit diesem Namen (adjazent zum cm oder nicht); match.found nur bei
/// exakt adjazenter Sequenz "n n n n n n cm /want Do".
///
/// Tokenisierung in der Art der bestehenden Scanner: Strings, Dictionaries,
/// Arrays und Inline-Images (BI…ID…EI) werden übersprungen – ihr Binärmaterial
/// darf keine Operatoren vortäuschen. Zwischen cm und /Name Do sind KEINE
/// weiteren Tokens zulässig (die übliche Scan-Schreibweise); alles andere
/// wird verwiegert, statt geraten zu werden.
void mrc_scan_draw(std::string const& c, std::string const& want,
                   MrcDrawMatch& match, int& doCount)
{
    match = MrcDrawMatch();
    doCount = 0;

    size_t i = 0;
    size_t const n = c.size();

    // Rollendes Fenster der letzten ≤ 6 Zahlen mit der Startposition der
    // ersten davon (Potential-Spann-Anfang).
    double nums[6] = { 0, 0, 0, 0, 0, 0 };
    size_t numPos[6] = { 0, 0, 0, 0, 0, 0 };
    int numCount = 0;
    bool pendingCm = false;     // letzter Operator war "cm"
    size_t cmStart = 0;
    double cmMatrix[6] = { 1, 0, 0, 1, 0, 0 };
    bool awaitDo = false;       // "/want" gesehen, "Do" erwartet

    auto clearWindow = [&]() { numCount = 0; };
    auto clearAll = [&]() { pendingCm = false; awaitDo = false; clearWindow(); };

    auto isWs = [](unsigned char ch) {
        return ch == 0 || ch == 9 || ch == 10 || ch == 12 || ch == 13 || ch == 32;
    };
    auto isDelim = [](unsigned char ch) {
        switch (ch) {
        case 0: case 9: case 10: case 12: case 13: case 32:
        case '(': case ')': case '<': case '>': case '[': case ']':
        case '{': case '}': case '/': case '%':
            return true;
        default:
            return false;
        }
    };

    while (i < n) {
        unsigned char ch = static_cast<unsigned char>(c[i]);
        if (isWs(ch)) { ++i; continue; }
        if (ch == '%') {
            while (i < n && c[i] != '\n' && c[i] != '\r') { ++i; }
            continue;
        }
        if (ch == '(') {
            // Literal-String mit Schachtelung und Escapes überspringen.
            int depth = 1;
            ++i;
            while (i < n && depth > 0) {
                if (c[i] == '\\') { i += 2; continue; }
                if (c[i] == '(') { ++depth; }
                else if (c[i] == ')') { --depth; }
                ++i;
            }
            clearAll();
            continue;
        }
        if (ch == '<') {
            if (i + 1 < n && c[i + 1] == '<') {
                // Dictionary überspringen (balanciert).
                int depth = 1;
                i += 2;
                while (i < n && depth > 0) {
                    if (c[i] == '<' && i + 1 < n && c[i + 1] == '<') { ++depth; i += 2; }
                    else if (c[i] == '>' && i + 1 < n && c[i + 1] == '>') { --depth; i += 2; }
                    else { ++i; }
                }
            } else {
                // Hex-String überspringen.
                ++i;
                while (i < n && c[i] != '>') { ++i; }
                if (i < n) { ++i; }
            }
            clearAll();
            continue;
        }
        if (ch == '[' || ch == ']' || ch == '{' || ch == '}') {
            // Array-/Prozedur-Inhalt überspringen (Operandenlisten für cm
            // enthalten sie nie; konservativ Fenster leeren).
            if (ch == '[') {
                int depth = 1;
                ++i;
                while (i < n && depth > 0) {
                    if (c[i] == '[') { ++depth; }
                    else if (c[i] == ']') { --depth; }
                    ++i;
                }
            } else {
                ++i;
            }
            clearAll();
            continue;
        }
        if (ch == '/') {
            // Name lesen.
            std::string name;
            ++i;
            while (i < n && !isDelim(static_cast<unsigned char>(c[i]))) {
                name.push_back(c[i]);
                ++i;
            }
            if (awaitDo) {
                // Auf "Do" erwartet – ein weiterer Name bricht die Adjazenz.
                clearAll();
            } else {
                pendingCm = pendingCm && ("/" + name == want);
                awaitDo = pendingCm;
                clearWindow();
            }
            continue;
        }
        if ((ch >= '0' && ch <= '9') || ch == '+' || ch == '-' || ch == '.') {
            size_t start = i;
            bool seenDot = false;
            while (i < n) {
                unsigned char d = static_cast<unsigned char>(c[i]);
                if (d >= '0' && d <= '9') { ++i; }
                else if (d == '.' && !seenDot) { seenDot = true; ++i; }
                else if ((d == '+' || d == '-') && i == start) { ++i; }
                else { break; }
            }
            if (i == start) { ++i; clearAll(); continue; }
            if (!pendingCm) {
                double v = std::atof(c.substr(start, i - start).c_str());
                if (numCount == 6) {
                    for (int k = 1; k < 6; ++k) {
                        nums[k - 1] = nums[k];
                        numPos[k - 1] = numPos[k];
                    }
                    numCount = 5;
                }
                nums[numCount] = v;
                numPos[numCount] = start;
                ++numCount;
            }
            continue;
        }
        if (isalpha(ch)) {
            size_t start = i;
            while (i < n && (isalnum(static_cast<unsigned char>(c[i]))
                             || c[i] == '*')) {
                ++i;
            }
            std::string op = c.substr(start, i - start);
            if (op == "cm") {
                if (numCount == 6) {
                    pendingCm = true;
                    cmStart = numPos[0];
                    for (int k = 0; k < 6; ++k) { cmMatrix[k] = nums[k]; }
                }
                clearWindow();
            } else if (op == "BI") {
                // Inline-Image überspringen: "ID" suchen, dann Binärdaten bis
                // whitespace-"EI"-Delimitierer (gleiche Semantik wie der
                // Swift-ContentOperatorScanner).
                bool seenId = false;
                while (i < n) {
                    if (!seenId) {
                        if (c[i] == 'I' && i + 1 < n && c[i + 1] == 'D'
                            && i >= 1 && isWs(static_cast<unsigned char>(c[i - 1]))) {
                            seenId = true;
                            i += 2;
                            if (i < n && isWs(static_cast<unsigned char>(c[i]))) { ++i; }
                            continue;
                        }
                        ++i;
                    } else {
                        if (c[i] == 'E' && i + 1 < n && c[i + 1] == 'I'
                            && i >= 1 && isWs(static_cast<unsigned char>(c[i - 1]))
                            && (i + 2 >= n
                                || isDelim(static_cast<unsigned char>(c[i + 2])))) {
                            i += 2;
                            break;
                        }
                        ++i;
                    }
                }
                clearAll();
            } else if (op == "Do") {
                if (awaitDo) {
                    ++doCount;
                    if (!match.found) {
                        match.found = true;
                        match.spanStart = cmStart;
                        match.spanEnd = i;
                        for (int k = 0; k < 6; ++k) { match.matrix[k] = cmMatrix[k]; }
                    }
                }
                clearAll();
            } else {
                clearAll();
            }
            continue;
        }
        // Unbekanntes Byte – Zustand verwerfen.
        ++i;
        clearAll();
    }
}

/// Liefert einen EINDEUTigen Layer-Namen im XObject-Dict – Kollisionen mit
/// bestehenden Schlüsseln UND bereits vergebenen Layer-Namen sind
/// ausgeschlossen (sonst übernimmt der letzte Layer den Namen des ersten).
std::string mrc_unique_name(QPDFObjectHandle const& xobjs,
                            std::vector<std::string> const& assigned,
                            char const* base)
{
    for (int index = 0; index < 10000; ++index) {
        std::string name = index == 0
            ? std::string("/") + base
            : std::string("/") + base + std::to_string(index);
        if (xobjs.hasKey(name)) { continue; }
        bool taken = false;
        for (auto const& used : assigned) {
            if (used == name) { taken = true; break; }
        }
        if (!taken) { return name; }
    }
    return std::string();
}

/// Masterplan A2 Stufe 2: Füllfarbe einer Maske – schwarz („0 g“) wie
/// bisher oder die Farbe der Tinte („r g b rg“).
static std::string mrc_mask_fill(pdfcore_mrc_layer_t const& layer,
                                 std::string const& iccName = "")
{
    if (!layer.has_fill) { return "0 g"; }
    std::string values = mrc_num(layer.fill[0]) + " " + mrc_num(layer.fill[1]) + " "
        + mrc_num(layer.fill[2]);
    // Masterplan N21: Füllfarben sind Rohwerte im Quellprofil.
    if (!iccName.empty()) { return iccName + " cs " + values + " sc"; }
    return values + " rg";
}

/// Erzeugt EINEN Layer-XObject-Stream (indirekt) gemäß kind/is_mask.
QPDFObjectHandle mrc_make_layer(pdfcore_document_t* doc,
                                pdfcore_mrc_layer_t const& layer,
                                QPDFObjectHandle const& sourceICC)
{
    std::string data(reinterpret_cast<const char*>(layer.bytes), layer.len);
    QPDFObjectHandle stream =
        QPDFObjectHandle::newStream(&doc->qpdf, data);
    QPDFObjectHandle indirect = doc->qpdf.makeIndirectObject(stream);
    QPDFObjectHandle d = indirect.getDict();
    d.replaceKey("/Type", QPDFObjectHandle::newName("/XObject"));
    d.replaceKey("/Subtype", QPDFObjectHandle::newName("/Image"));
    d.replaceKey("/Width", QPDFObjectHandle::newInteger(layer.width));
    d.replaceKey("/Height", QPDFObjectHandle::newInteger(layer.height));

    if (layer.is_mask) {
        // Schablonenmaske: 1 Bit, /Decode [0 1] – Abtastwert 1 (Tinte in der
        // Bilevel-Pixelfolge) wird mit der aktuellen Füllfarbe (0 g, schwarz)
        // gemalt. Kein /ColorSpace bei ImageMask.
        d.replaceKey("/ImageMask", QPDFObjectHandle::newBool(true));
        d.replaceKey("/BitsPerComponent", QPDFObjectHandle::newInteger(1));
        QPDFObjectHandle decode = QPDFObjectHandle::newArray();
        decode.appendItem(QPDFObjectHandle::newInteger(0));
        decode.appendItem(QPDFObjectHandle::newInteger(1));
        d.replaceKey("/Decode", decode);
        if (layer.kind == 1) {
            d.replaceKey("/Filter", QPDFObjectHandle::newName("/JBIG2Decode"));
            if (layer.globals && layer.globals_len > 0) {
                QPDFObjectHandle globals = doc->qpdf.makeIndirectObject(
                    QPDFObjectHandle::newStream(&doc->qpdf, std::string(
                        reinterpret_cast<const char*>(layer.globals),
                        layer.globals_len)));
                QPDFObjectHandle parms = QPDFObjectHandle::newDictionary();
                parms.replaceKey("/JBIG2Globals", globals);
                d.replaceKey("/DecodeParms", parms);
            }
        } else {
            d.replaceKey("/Filter", QPDFObjectHandle::newName("/CCITTFaxDecode"));
            QPDFObjectHandle parms = QPDFObjectHandle::newDictionary();
            parms.replaceKey("/K", QPDFObjectHandle::newInteger(-1));
            parms.replaceKey("/Columns",
                             QPDFObjectHandle::newInteger(layer.width));
            parms.replaceKey("/Rows",
                             QPDFObjectHandle::newInteger(layer.height));
            parms.replaceKey("/BlackIs1", QPDFObjectHandle::newBool(true));
            d.replaceKey("/DecodeParms", parms);
        }
        return indirect;
    }

    // Bildlayer (Hintergrund/Photos): 8 Bit, JPEG.
    d.replaceKey("/BitsPerComponent", QPDFObjectHandle::newInteger(8));
    // Masterplan N21: Ein Quellbild mit eigenem Profil liefert Rohwerte in
    // diesem Profil (N5) – die RGB-Ebenen tragen es weiter statt /DeviceRGB.
    if (layer.components == 3 && sourceICC.isArray()) {
        d.replaceKey("/ColorSpace", sourceICC);
    } else {
        d.replaceKey("/ColorSpace", QPDFObjectHandle::newName(
            layer.components == 1 ? "/DeviceGray" : "/DeviceRGB"));
    }
    d.replaceKey("/Filter", QPDFObjectHandle::newName("/DCTDecode"));
    return indirect;
}

/// Sub-Rect-Verifikation gegen die Bilddimensionen (Pixelraum, oben-links).
bool mrc_rect_valid(pdfcore_mrc_layer_t const& layer, double w, double h)
{
    if (layer.rect[0] == 0 && layer.rect[1] == 0
        && layer.rect[2] == 0 && layer.rect[3] == 0) {
        return true;   // Vollbild
    }
    return layer.rect[0] >= 0 && layer.rect[1] >= 0
        && layer.rect[2] > layer.rect[0] && layer.rect[3] > layer.rect[1]
        && layer.rect[2] <= w + 0.5 && layer.rect[3] <= h + 0.5;
}

} // namespace

int pdfcore_replace_page_image_draw_with_layers(
    pdfcore_document_t *doc,
    int page_index,
    int image_obj_number, int image_generation,
    const char *resource_name,
    const pdfcore_mrc_layer_t *layers, int layer_count)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !resource_name || !layers || layer_count <= 0
        || layer_count > 64) {
        return PDFCORE_ERR_OPEN;
    }
    try {
        // --- 1. Alle Prüfungen VOR der ersten Mutation (transaktional) -----

        std::vector<QPDFObjectHandle> pages = doc->qpdf.getAllPages();
        if (page_index < 0
            || static_cast<size_t>(page_index) >= pages.size()) {
            return PDFCORE_ERR_CHECK_FAILED;
        }
        QPDFObjectHandle page = pages[static_cast<size_t>(page_index)];

        std::string want = resource_name;
        if (!want.empty() && want.front() != '/') { want = "/" + want; }

        // Layer-Semantik: JPEG nie Maske, JBIG2/CCITT in V1 immer Maske.
        for (int i = 0; i < layer_count; ++i) {
            pdfcore_mrc_layer_t const& layer = layers[i];
            if (!layer.bytes || layer.len == 0
                || layer.width <= 0 || layer.height <= 0) {
                return PDFCORE_ERR_CHECK_FAILED;
            }
            if (layer.kind == 0 && layer.is_mask) { return PDFCORE_ERR_CHECK_FAILED; }
            // A2 Stufe 2: Füllfarbe nur für Masken und nur im Bereich 0…1.
            if (layer.has_fill) {
                if (!layer.is_mask) { return PDFCORE_ERR_CHECK_FAILED; }
                for (double v : layer.fill) {
                    if (!(v >= 0.0 && v <= 1.0)) { return PDFCORE_ERR_CHECK_FAILED; }
                }
            }
            if ((layer.kind == 1 || layer.kind == 2) && !layer.is_mask) {
                return PDFCORE_ERR_CHECK_FAILED;
            }
            if (layer.kind < 0 || layer.kind > 2) { return PDFCORE_ERR_CHECK_FAILED; }
        }

        // Zielbild: Identität + Subtype + Dimensionen (Sub-Rect-Grenzen).
        QPDFObjGen wantObjGen(image_obj_number, image_generation);
        QPDFObjectHandle image = doc->qpdf.getObjectByObjGen(wantObjGen);
        if (image.isNull() || !image.isStream()) { return PDFCORE_ERR_CHECK_FAILED; }
        QPDFObjectHandle imageDict = dict_of(image);
        QPDFObjectHandle st = imageDict.getKey("/Subtype");
        if (!(st.isName() && st.getName() == "/Image")) {
            return PDFCORE_ERR_CHECK_FAILED;
        }
        double imgW = imageDict.getKey("/Width").getNumericValue();
        double imgH = imageDict.getKey("/Height").getNumericValue();
        if (imgW <= 0 || imgH <= 0) { return PDFCORE_ERR_CHECK_FAILED; }
        for (int i = 0; i < layer_count; ++i) {
            if (!mrc_rect_valid(layers[i], imgW, imgH)) {
                return PDFCORE_ERR_CHECK_FAILED;
            }
        }

        // Resources (vererbt aufgelöst) + XObject-Map + Namensauflösung.
        QPDFObjectHandle resources = resolve_inheritable(page, "/Resources");
        if (resources.isNull() || !resources.isDictionary()) {
            return PDFCORE_ERR_CHECK_FAILED;
        }
        QPDFObjectHandle xobjs = resources.getKey("/XObject");
        if (xobjs.isNull() || !xobjs.isDictionary()) {
            return PDFCORE_ERR_CHECK_FAILED;
        }
        QPDFObjectHandle named = xobjs.getKey(want);
        if (named.isNull() || !named.isStream()) { return PDFCORE_ERR_CHECK_FAILED; }
        if (named.getObjGen() != wantObjGen) { return PDFCORE_ERR_CHECK_FAILED; }

        // Mehrfachplatzierung des Namens im Seiten-Content: V1 verweigert
        // (dokumentierte Grenze – nur EIN dominantes Vollbild, §13.4).
        std::string content;
        {
            QPDFObjectHandle c = page.getKey("/Contents");
            std::vector<QPDFObjectHandle> streams;
            if (c.isStream()) { streams.push_back(c); }
            else if (c.isArray()) { streams = c.getArrayAsVector(); }
            for (auto const& stream : streams) {
                std::string part;
                if (!stream.isStream() || !font5_stream_bytes(stream, part)) {
                    return PDFCORE_ERR_CHECK_FAILED;
                }
                if (part.empty()) { continue; }
                if (!content.empty()) { content.push_back(' '); }
                if (content.size() + part.size() > mrc_concat_budget_bytes) {
                    return PDFCORE_ERR_CHECK_FAILED;
                }
                content += part;
            }
        }
        MrcDrawMatch match;
        int doCount = 0;
        mrc_scan_draw(content, want, match, doCount);
        if (!match.found || doCount != 1) { return PDFCORE_ERR_CHECK_FAILED; }

        // --- 2. Mutation: Layer-Streams → Resources → Content --------------

        // Layer in ZEICHNUNGSREIHENFOEGE des Aufrufers (Hintergrund zuerst,
        // Maske zuletzt) unter eindeutigen Namen anlegen.
        // Masterplan N21/N31: dreikanaliges /ICCBased der Quelle (auch als
        // Basis von /Indexed) für die Ebenen übernehmen.
        QPDFObjectHandle sourceICC = imageDict.getKey("/ColorSpace");
        if (sourceICC.isArray() && sourceICC.getArrayNItems() > 1
            && sourceICC.getArrayItem(0).isName()
            && sourceICC.getArrayItem(0).getName() == "/Indexed") {
            sourceICC = sourceICC.getArrayItem(1);
        }
        if (!(is_icc_based(sourceICC) && replacement_components(sourceICC) == 3)) {
            sourceICC = QPDFObjectHandle::newNull();
        }
        std::vector<std::string> names;
        std::vector<QPDFObjectHandle> streams;
        for (int i = 0; i < layer_count; ++i) {
            std::string name = mrc_unique_name(xobjs, names, "MRCL");
            if (name.empty()) { return PDFCORE_ERR_INTERNAL; }
            names.push_back(name);
            streams.push_back(mrc_make_layer(doc, layers[i], sourceICC));
        }

        // Copy-on-Write für /Resources (geteilte Dicts bleiben unberührt):
        // frisches Dict mit den GLEICHEN Werten, XObject-Map ohne den
        // ersetzten Namen (das Original-Objekt bleibt bestehen und wird –
        // wenn nun unreferenziert – vom Writer verworfen).
        QPDFObjectHandle newResources = QPDFObjectHandle::newDictionary();
        for (auto const& key : resources.getKeys()) {
            newResources.replaceKey(key, resources.getKey(key));
        }
        QPDFObjectHandle newXobjs = QPDFObjectHandle::newDictionary();
        for (auto const& key : xobjs.getKeys()) {
            if (key == want) { continue; }
            newXobjs.replaceKey(key, xobjs.getKey(key));
        }
        for (int i = 0; i < layer_count; ++i) {
            newXobjs.replaceKey(names[i], streams[i]);
        }
        newResources.replaceKey("/XObject", newXobjs);

        // Masterplan N21: Farbmasken malen in Rohwerten des Quellprofils –
        // dafür ein Farbraum-Eintrag in den Seitenressourcen (Copy-on-Write).
        std::string iccName;
        bool anyFill = false;
        for (int i = 0; i < layer_count; ++i) { anyFill = anyFill || layers[i].has_fill; }
        if (anyFill && sourceICC.isArray()) {
            QPDFObjectHandle oldSpaces = resources.getKey("/ColorSpace");
            QPDFObjectHandle spaces = QPDFObjectHandle::newDictionary();
            if (oldSpaces.isDictionary()) {
                for (auto const& key : oldSpaces.getKeys()) { spaces.replaceKey(key, oldSpaces.getKey(key)); }
            }
            std::vector<std::string> none;
            iccName = mrc_unique_name(spaces, none, "MRCCS");
            if (iccName.empty()) { return PDFCORE_ERR_INTERNAL; }
            spaces.replaceKey(iccName, sourceICC);
            newResources.replaceKey("/ColorSpace", spaces);
        }

        // Ersetzungstext: ursprüngliche cm-Transform bewahren (die Layer
        // füllen dieselbe Fläche wie das Raster), Photo-Sub-Rects über eine
        // innere cm-Multiplikation (Bildpixelraum, oben-links → Bildraum),
        // Maske als ImageMask in schwarzer Tinte ÜBER dem Hintergrund.
        std::string replacement = "q\n";
        for (int k = 0; k < 6; ++k) {
            replacement += mrc_num(match.matrix[k]);
            replacement += " ";
        }
        replacement += "cm\n";
        for (int i = 0; i < layer_count; ++i) {
            pdfcore_mrc_layer_t const& layer = layers[i];
            bool fullFrame = layer.rect[0] == 0 && layer.rect[1] == 0
                && layer.rect[2] == 0 && layer.rect[3] == 0;
            if (fullFrame) {
                // Vollbild-Layer teilen die cm-Transform des Rasters.
                if (layer.is_mask) { replacement += mrc_mask_fill(layer, iccName) + "\n"; }
                replacement += names[i] + " Do\n";
            } else {
                // Sub-Rect (Photo-Region): EIGENE q/Q-Klammer – ein cm würde
                // sonst für alle Folgelayer (z. B. die Vollbild-Maske)
                // bestehen bleiben und sie in das Teilrechteck drängen.
                double sx = (layer.rect[2] - layer.rect[0]) / imgW;
                double sy = (layer.rect[3] - layer.rect[1]) / imgH;
                double tx = layer.rect[0] / imgW;
                double ty = (imgH - layer.rect[3]) / imgH;
                replacement += "q " + mrc_num(sx) + " 0 0 " + mrc_num(sy) + " "
                    + mrc_num(tx) + " " + mrc_num(ty) + " cm";
                if (layer.is_mask) { replacement += " " + mrc_mask_fill(layer, iccName); }
                replacement += " " + names[i] + " Do Q\n";
            }
        }
        replacement += "Q\n";
        // Masterplan D6: Das Original „M cm /Im Do“ ließ M für den Rest des
        // Inhalts stehen, wenn es nicht selbst in q/Q stand. Unser q/Q setzt
        // M zurück – nachfolgender Inhalt rutschte. M danach erneut setzen
        // ergibt in beiden Fällen den Zustand des Originals (innerhalb eines
        // umgebenden q/Q hebt dessen Q es ohnehin wieder auf).
        for (int k = 0; k < 6; ++k) {
            replacement += mrc_num(match.matrix[k]);
            replacement += " ";
        }
        replacement += "cm\n";

        std::string newContent = content.substr(0, match.spanStart)
            + replacement + content.substr(match.spanEnd);
        QPDFObjectHandle contentStream = doc->qpdf.makeIndirectObject(
            QPDFObjectHandle::newStream(&doc->qpdf, newContent));
        page.replaceKey("/Contents", contentStream);
        page.replaceKey("/Resources",
                        doc->qpdf.makeIndirectObject(newResources));

        return PDFCORE_OK;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

/* Ink-Overlay (Freihand-Tinte) – siehe Header. Angehängt wird IMMER hinter
 * den bestehenden Content (addPageContents first=false): Die Tinte liegt
 * über Text/Bildern/Annotationen, statt darunter begraben zu werden. */
int pdfcore_append_page_content(pdfcore_document_t *doc,
                                const int *page_indices,
                                const char *const *contents,
                                int count)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !page_indices || !contents || count <= 0) { return -1; }
    try {
        std::vector<QPDFObjectHandle> pages = doc->qpdf.getAllPages();
        for (int i = 0; i < count; ++i) {
            int idx = page_indices[i];
            if (idx < 0 || static_cast<size_t>(idx) >= pages.size()) { return -1; }
            const char *ops = contents[i];
            if (!ops || ops[0] == '\0') { continue; }
            QPDFObjectHandle overlay =
                QPDFObjectHandle::newStream(&(doc->qpdf), std::string(ops));
            pages[static_cast<size_t>(idx)].addPageContents(overlay, false);
        }
        return 0;
    } catch (...) {
        return -1;
    }
    PDFCORE_GUARD_END(-1)
}

// MARK: - echtes zlib für Kandidaten-Streams (2026-10-01)

int pdfcore_flate_compress(const unsigned char *data, size_t data_len, int level,
                           unsigned char **out, size_t *out_len)
{
    PDFCORE_GUARD_BEGIN
    if (!data || !out || !out_len || data_len == 0) { return PDFCORE_ERR_INTERNAL; }
    *out = nullptr; *out_len = 0;
    // libdeflate (v1.2): Level 9 ist ~2× schneller UND ~3–6 % kleiner als
    // System-zlib Level 6 bei 100 % RFC-1950-konformem zlib-Format.
    int ld_level = level < 0 ? 9 : std::max(1, std::min(level, 12));
    struct libdeflate_compressor *comp = libdeflate_alloc_compressor(ld_level);
    if (comp) {
        size_t bound = libdeflate_zlib_compress_bound(comp, data_len);
        unsigned char *buffer = static_cast<unsigned char *>(malloc(bound));
        if (!buffer) {
            libdeflate_free_compressor(comp);
            return PDFCORE_ERR_INTERNAL;
        }
        size_t written = libdeflate_zlib_compress(comp, data, data_len, buffer, bound);
        libdeflate_free_compressor(comp);
        if (written > 0) {
            *out = buffer;
            *out_len = written;
            return PDFCORE_OK;
        }
        free(buffer);
    }
    // Fallback auf System-zlib.
    uLong bound = compressBound(static_cast<uLong>(data_len));
    unsigned char *buffer = static_cast<unsigned char *>(malloc(bound));
    if (!buffer) { return PDFCORE_ERR_INTERNAL; }
    uLong dest = bound;
    int z = level < 0 ? Z_DEFAULT_COMPRESSION : std::min(level, 9);
    if (compress2(buffer, &dest, data, static_cast<uLong>(data_len), z) != Z_OK) {
        free(buffer);
        return PDFCORE_ERR_INTERNAL;
    }
    *out = buffer;
    *out_len = static_cast<size_t>(dest);
    return PDFCORE_OK;
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

// MARK: - OCR-Textebene (2026-10-01)

namespace {

/// N14 (E5): Kleinstes gültiges TrueType-Programm für die glyphenlose
/// OCR-Schrift – zwei leere Glyphen (.notdef und 1), alle 500/1000 em breit.
/// Vorher war die Schrift nicht eingebettet; Betrachter müssen dann eine
/// „GlyphLessFont“ suchen (Acrobat: „Schrift nicht gefunden“, PDF/A
/// verlangt eingebettete Schriften). Die Textebene ist unsichtbar (3 Tr),
/// gezeichnet wird nie; das Programm muss nur gültig sein.
std::string glyphless_truetype()
{
    auto u16 = [](std::string& b, unsigned v) { b.push_back(char((v >> 8) & 0xFF)); b.push_back(char(v & 0xFF)); };
    auto u32 = [](std::string& b, unsigned long v) {
        for (int k = 3; k >= 0; --k) { b.push_back(char((v >> (8 * k)) & 0xFF)); }
    };
    auto checksum = [](std::string const& t) {
        unsigned long sum = 0;
        for (size_t k = 0; k < t.size(); k += 4) {
            unsigned long w = 0;
            for (size_t j = 0; j < 4; ++j) {
                w = (w << 8) | (k + j < t.size() ? static_cast<unsigned char>(t[k + j]) : 0);
            }
            sum = (sum + w) & 0xFFFFFFFFul;
        }
        return sum;
    };
    std::map<std::string, std::string> t;
    { std::string b;                       // head
      u32(b, 0x00010000); u32(b, 0x00010000); u32(b, 0); u32(b, 0x5F0F3CF5);
      u16(b, 0x000B); u16(b, 1000); u32(b, 0); u32(b, 0); u32(b, 0); u32(b, 0);
      u16(b, 0); u16(b, 0xFF38 /* -200 */); u16(b, 500); u16(b, 800);
      u16(b, 0); u16(b, 8); u16(b, 2); u16(b, 0); u16(b, 0);
      t["head"] = b; }
    { std::string b;                       // hhea
      // CoreGraphics verlangt Ober- UND Unterlänge („Failed to determine
      // ascent and descent“ – die ganze Textebene fiel sonst weg).
      u32(b, 0x00010000); u16(b, 800); u16(b, 0xFF38 /* -200 */); u16(b, 0); u16(b, 500);
      u16(b, 0); u16(b, 0); u16(b, 0); u16(b, 1); u16(b, 0); u16(b, 0);
      for (int k = 0; k < 4; ++k) { u16(b, 0); }
      u16(b, 0); u16(b, 2);
      t["hhea"] = b; }
    { std::string b;                       // maxp 1.0
      u32(b, 0x00010000); u16(b, 2);
      for (int k = 0; k < 4; ++k) { u16(b, 0); }
      u16(b, 2); for (int k = 0; k < 8; ++k) { u16(b, 0); }
      t["maxp"] = b; }
    t["glyf"] = std::string(4, '\0');      // beide Glyphen leer (loca 0,0,0)
    { std::string b; u16(b, 0); u16(b, 0); u16(b, 0); t["loca"] = b; }
    { std::string b; u16(b, 500); u16(b, 0); u16(b, 500); u16(b, 0); t["hmtx"] = b; }
    { std::string b;                       // cmap: (3,1) Format 4, nur 0xFFFF
      u16(b, 0); u16(b, 1); u16(b, 3); u16(b, 1); u32(b, 12);
      u16(b, 4); u16(b, 24); u16(b, 0); u16(b, 2); u16(b, 2); u16(b, 0); u16(b, 0);
      u16(b, 0xFFFF); u16(b, 0); u16(b, 0xFFFF); u16(b, 1); u16(b, 0);
      t["cmap"] = b; }
    { std::string b;                       // name: 1, 2, 4, 6 (Windows, UTF-16BE)
      std::vector<std::pair<unsigned, std::string>> names = {
          {1, "GlyphLessFont"}, {2, "Regular"}, {4, "GlyphLessFont"}, {6, "GlyphLessFont"}};
      std::string strings;
      u16(b, 0); u16(b, static_cast<unsigned>(names.size()));
      u16(b, static_cast<unsigned>(6 + 12 * names.size()));
      for (auto const& n : names) {
          std::string utf16;
          for (char c : n.second) { utf16.push_back('\0'); utf16.push_back(c); }
          u16(b, 3); u16(b, 1); u16(b, 0x0409); u16(b, n.first);
          u16(b, static_cast<unsigned>(utf16.size())); u16(b, static_cast<unsigned>(strings.size()));
          strings += utf16;
      }
      t["name"] = b + strings; }
    { std::string b;                       // post 3.0
      u32(b, 0x00030000); u32(b, 0); u16(b, 0); u16(b, 0); u32(b, 1);
      for (int k = 0; k < 4; ++k) { u32(b, 0); }
      t["post"] = b; }
    { std::string b;                       // OS/2 Version 4 (96 Byte)
      u16(b, 4); u16(b, 500); u16(b, 400); u16(b, 5); u16(b, 0);
      for (int k = 0; k < 11; ++k) { u16(b, 0); }
      b += std::string(10, '\0');          // PANOSE
      b += std::string(16, '\0');          // ulUnicodeRange
      b += "NONE";
      u16(b, 0x0040); u16(b, 0xFFFF); u16(b, 0xFFFF);
      u16(b, 800); u16(b, 0xFF38 /* -200 */); u16(b, 0); u16(b, 800); u16(b, 200);
      u32(b, 1); u32(b, 0);
      u16(b, 500); u16(b, 700); u16(b, 0); u16(b, 32); u16(b, 1);
      t["OS/2"] = b; }

    // Tabellenverzeichnis (sortiert nach Tag), 4-Byte-Ausrichtung.
    unsigned const numTables = static_cast<unsigned>(t.size());
    unsigned searchRange = 1, entrySelector = 0;
    while (searchRange * 2 <= numTables) { searchRange *= 2; ++entrySelector; }
    searchRange *= 16;
    std::string font;
    u32(font, 0x00010000); u16(font, numTables); u16(font, searchRange);
    u16(font, entrySelector); u16(font, numTables * 16 - searchRange);
    unsigned long offset = 12 + 16ul * numTables;
    std::string body;
    size_t headOffset = 0;
    for (auto const& entry : t) {            // std::map: Tags aufsteigend (ASCII)
        std::string data = entry.second;
        font += entry.first;
        u32(font, checksum(data)); u32(font, offset); u32(font, data.size());
        if (entry.first == "head") { headOffset = offset; }
        while (data.size() % 4) { data.push_back('\0'); }
        body += data;
        offset += data.size();
    }
    font += body;
    unsigned long adjust = (0xB1B0AFBAul - checksum(font)) & 0xFFFFFFFFul;
    for (int k = 0; k < 4; ++k) {
        font[headOffset + 8 + k] = char((adjust >> (8 * (3 - k))) & 0xFF);
    }
    return font;
}

} // namespace


int pdfcore_append_ocr_layer(pdfcore_document_t *doc, int page_index,
                             const char *content, size_t content_len)
{
    PDFCORE_GUARD_BEGIN
    if (!doc || !content || page_index < 0) { return PDFCORE_ERR_INTERNAL; }
    try {
        QPDFPageDocumentHelper helper(doc->qpdf);
        auto pages = helper.getAllPages();
        if (page_index >= static_cast<int>(pages.size())) { return PDFCORE_ERR_CHECK_FAILED; }
        QPDFPageObjectHelper page = pages[static_cast<size_t>(page_index)];

        // Font-Ressource NUR für diese Seite (copy_if_shared).
        QPDFObjectHandle resources = page.getAttribute("/Resources", true);
        if (!resources.isDictionary()) {
            resources = QPDFObjectHandle::newDictionary();
            page.getObjectHandle().replaceKey("/Resources", resources);
        }
        QPDFObjectHandle fonts = resources.getKey("/Font");
        if (!fonts.isDictionary()) {
            fonts = QPDFObjectHandle::newDictionary();
        } else {
            fonts = fonts.shallowCopy();   // geteiltes Font-Dict nie verändern
        }
        // Masterplan E5: glyphenlose Type0-Schrift mit Identity-H und
        // ToUnicode – der Text steht als UTF-16-Codeeinheiten (CID =
        // Codeeinheit) und deckt jede Schrift ab. Vorher Helvetica/WinAnsi:
        // alles jenseits Westeuropas wurde „?“. Unsichtbar (3 Tr), also nie
        // gezeichnet; jede Glyphe ist 500/1000 em breit, Tz passt die Zeile an.
        if (!doc->ocrFont.isIndirect()) {   // uninitialisiert ist NICHT isNull()
            QPDF& q = doc->qpdf;
            std::string cmap =
                "/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n"
                "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
                "/CMapName /Adobe-Identity-UCS def\n/CMapType 2 def\n"
                "1 begincodespacerange\n<0000> <FFFF>\nendcodespacerange\n";
            // Je Bereich höchstens das letzte Byte variieren (PDF 32000-1,
            // 9.10.3); höchstens 100 Einträge je Block.
            for (int block = 0; block < 256; block += 100) {
                int const n = std::min(100, 256 - block);
                cmap += std::to_string(n) + " beginbfrange\n";
                for (int hi = block; hi < block + n; ++hi) {
                    char line[40];
                    std::snprintf(line, sizeof line, "<%02X00> <%02XFF> <%02X00>\n", hi, hi, hi);
                    cmap += line;
                }
                cmap += "endbfrange\n";
            }
            cmap += "endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n";
            QPDFObjectHandle toUnicode = QPDFObjectHandle::newStream(&q, cmap);

            QPDFObjectHandle descriptor = QPDFObjectHandle::parse(
                "<< /Type /FontDescriptor /FontName /GlyphLessFont /Flags 5"
                " /FontBBox [0 -200 500 800] /ItalicAngle 0 /Ascent 800 /Descent -200"
                " /CapHeight 700 /StemV 80 >>");
            // N14 (E5): eingebettetes Programm; jede CID zeigt auf Glyphe 1.
            std::string const program = glyphless_truetype();
            QPDFObjectHandle fontFile = QPDFObjectHandle::newStream(&q, program);
            fontFile.getDict().replaceKey("/Length1", QPDFObjectHandle::newInteger(
                static_cast<long long>(program.size())));
            descriptor.replaceKey("/FontFile2", fontFile);
            std::string gidMap;
            gidMap.reserve(65536 * 2);
            for (int cid = 0; cid < 65536; ++cid) { gidMap.push_back('\0'); gidMap.push_back('\1'); }
            QPDFObjectHandle cidToGid = QPDFObjectHandle::newStream(&q, gidMap);
            QPDFObjectHandle cidFont = QPDFObjectHandle::parse(
                "<< /Type /Font /Subtype /CIDFontType2 /BaseFont /GlyphLessFont"
                " /CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >>"
                " /DW 500 >>");
            cidFont.replaceKey("/CIDToGIDMap", cidToGid);
            cidFont.replaceKey("/FontDescriptor", q.makeIndirectObject(descriptor));
            QPDFObjectHandle type0 = QPDFObjectHandle::parse(
                "<< /Type /Font /Subtype /Type0 /BaseFont /GlyphLessFont /Encoding /Identity-H >>");
            QPDFObjectHandle descendants = QPDFObjectHandle::newArray();
            descendants.appendItem(q.makeIndirectObject(cidFont));
            type0.replaceKey("/DescendantFonts", descendants);
            type0.replaceKey("/ToUnicode", toUnicode);
            doc->ocrFont = q.makeIndirectObject(type0);
        }
        fonts.replaceKey("/PDFToolsOCR", doc->ocrFont);
        resources.replaceKey("/Font", fonts);

        // Bestehenden Inhalt kapseln, Textebene anhängen.
        page.addPageContents(QPDFObjectHandle::newStream(&doc->qpdf, "q\n"), true);
        std::string layer = "Q\n" + std::string(content, content_len);
        page.addPageContents(QPDFObjectHandle::newStream(&doc->qpdf, layer), false);
        return PDFCORE_OK;
    } catch (...) {
        return PDFCORE_ERR_INTERNAL;
    }
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

// Type1→CFF: normative Datentabellen der Spezifikationen –
//   t1cffStandardStrings  = Adobe TN #5176 (CFF 1.0), Appendix A „Standard Strings" (SID 0–390)
//   t1cffStandardEncoding = Adobe TN #5176, Appendix B / PLRM3 Appendix E.6 „StandardEncoding"
// Maschinell übernommen aus fontTools 4.69.1 (MIT, © Just van Rossum u. a.;
// cffLib.cffStandardStrings, encodings.StandardEncoding.StandardEncoding) und
// mit Scripts/verify-t1cff-tables.py gegen das veröffentlichte fontTools-Wheel
// (PyPI, SHA-256 dort hinterlegt) Eintrag für Eintrag nachprüfbar. Attribution: NOTICE.
static char const* const t1cffStandardStrings[391] = {
    ".notdef", "space", "exclam", "quotedbl", "numbersign", "dollar",
    "percent", "ampersand", "quoteright", "parenleft", "parenright",
    "asterisk", "plus", "comma", "hyphen", "period", "slash", "zero", "one",
    "two", "three", "four", "five", "six", "seven", "eight", "nine", "colon",
    "semicolon", "less", "equal", "greater", "question", "at", "A", "B", "C",
    "D", "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O", "P", "Q", "R",
    "S", "T", "U", "V", "W", "X", "Y", "Z", "bracketleft", "backslash",
    "bracketright", "asciicircum", "underscore", "quoteleft", "a", "b", "c",
    "d", "e", "f", "g", "h", "i", "j", "k", "l", "m", "n", "o", "p", "q", "r",
    "s", "t", "u", "v", "w", "x", "y", "z", "braceleft", "bar", "braceright",
    "asciitilde", "exclamdown", "cent", "sterling", "fraction", "yen",
    "florin", "section", "currency", "quotesingle", "quotedblleft",
    "guillemotleft", "guilsinglleft", "guilsinglright", "fi", "fl", "endash",
    "dagger", "daggerdbl", "periodcentered", "paragraph", "bullet",
    "quotesinglbase", "quotedblbase", "quotedblright", "guillemotright",
    "ellipsis", "perthousand", "questiondown", "grave", "acute", "circumflex",
    "tilde", "macron", "breve", "dotaccent", "dieresis", "ring", "cedilla",
    "hungarumlaut", "ogonek", "caron", "emdash", "AE", "ordfeminine",
    "Lslash", "Oslash", "OE", "ordmasculine", "ae", "dotlessi", "lslash",
    "oslash", "oe", "germandbls", "onesuperior", "logicalnot", "mu",
    "trademark", "Eth", "onehalf", "plusminus", "Thorn", "onequarter",
    "divide", "brokenbar", "degree", "thorn", "threequarters", "twosuperior",
    "registered", "minus", "eth", "multiply", "threesuperior", "copyright",
    "Aacute", "Acircumflex", "Adieresis", "Agrave", "Aring", "Atilde",
    "Ccedilla", "Eacute", "Ecircumflex", "Edieresis", "Egrave", "Iacute",
    "Icircumflex", "Idieresis", "Igrave", "Ntilde", "Oacute", "Ocircumflex",
    "Odieresis", "Ograve", "Otilde", "Scaron", "Uacute", "Ucircumflex",
    "Udieresis", "Ugrave", "Yacute", "Ydieresis", "Zcaron", "aacute",
    "acircumflex", "adieresis", "agrave", "aring", "atilde", "ccedilla",
    "eacute", "ecircumflex", "edieresis", "egrave", "iacute", "icircumflex",
    "idieresis", "igrave", "ntilde", "oacute", "ocircumflex", "odieresis",
    "ograve", "otilde", "scaron", "uacute", "ucircumflex", "udieresis",
    "ugrave", "yacute", "ydieresis", "zcaron", "exclamsmall",
    "Hungarumlautsmall", "dollaroldstyle", "dollarsuperior", "ampersandsmall",
    "Acutesmall", "parenleftsuperior", "parenrightsuperior", "twodotenleader",
    "onedotenleader", "zerooldstyle", "oneoldstyle", "twooldstyle",
    "threeoldstyle", "fouroldstyle", "fiveoldstyle", "sixoldstyle",
    "sevenoldstyle", "eightoldstyle", "nineoldstyle", "commasuperior",
    "threequartersemdash", "periodsuperior", "questionsmall", "asuperior",
    "bsuperior", "centsuperior", "dsuperior", "esuperior", "isuperior",
    "lsuperior", "msuperior", "nsuperior", "osuperior", "rsuperior",
    "ssuperior", "tsuperior", "ff", "ffi", "ffl", "parenleftinferior",
    "parenrightinferior", "Circumflexsmall", "hyphensuperior", "Gravesmall",
    "Asmall", "Bsmall", "Csmall", "Dsmall", "Esmall", "Fsmall", "Gsmall",
    "Hsmall", "Ismall", "Jsmall", "Ksmall", "Lsmall", "Msmall", "Nsmall",
    "Osmall", "Psmall", "Qsmall", "Rsmall", "Ssmall", "Tsmall", "Usmall",
    "Vsmall", "Wsmall", "Xsmall", "Ysmall", "Zsmall", "colonmonetary",
    "onefitted", "rupiah", "Tildesmall", "exclamdownsmall", "centoldstyle",
    "Lslashsmall", "Scaronsmall", "Zcaronsmall", "Dieresissmall",
    "Brevesmall", "Caronsmall", "Dotaccentsmall", "Macronsmall", "figuredash",
    "hypheninferior", "Ogoneksmall", "Ringsmall", "Cedillasmall",
    "questiondownsmall", "oneeighth", "threeeighths", "fiveeighths",
    "seveneighths", "onethird", "twothirds", "zerosuperior", "foursuperior",
    "fivesuperior", "sixsuperior", "sevensuperior", "eightsuperior",
    "ninesuperior", "zeroinferior", "oneinferior", "twoinferior",
    "threeinferior", "fourinferior", "fiveinferior", "sixinferior",
    "seveninferior", "eightinferior", "nineinferior", "centinferior",
    "dollarinferior", "periodinferior", "commainferior", "Agravesmall",
    "Aacutesmall", "Acircumflexsmall", "Atildesmall", "Adieresissmall",
    "Aringsmall", "AEsmall", "Ccedillasmall", "Egravesmall", "Eacutesmall",
    "Ecircumflexsmall", "Edieresissmall", "Igravesmall", "Iacutesmall",
    "Icircumflexsmall", "Idieresissmall", "Ethsmall", "Ntildesmall",
    "Ogravesmall", "Oacutesmall", "Ocircumflexsmall", "Otildesmall",
    "Odieresissmall", "OEsmall", "Oslashsmall", "Ugravesmall", "Uacutesmall",
    "Ucircumflexsmall", "Udieresissmall", "Yacutesmall", "Thornsmall",
    "Ydieresissmall", "001.000", "001.001", "001.002", "001.003", "Black",
    "Bold", "Book", "Light", "Medium", "Regular", "Roman", "Semibold",
};
static char const* const t1cffStandardEncoding[256] = {
    ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", ".notdef", "space", "exclam", "quotedbl", "numbersign",
    "dollar", "percent", "ampersand", "quoteright", "parenleft", "parenright",
    "asterisk", "plus", "comma", "hyphen", "period", "slash", "zero", "one",
    "two", "three", "four", "five", "six", "seven", "eight", "nine", "colon",
    "semicolon", "less", "equal", "greater", "question", "at", "A", "B", "C",
    "D", "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O", "P", "Q", "R",
    "S", "T", "U", "V", "W", "X", "Y", "Z", "bracketleft", "backslash",
    "bracketright", "asciicircum", "underscore", "quoteleft", "a", "b", "c",
    "d", "e", "f", "g", "h", "i", "j", "k", "l", "m", "n", "o", "p", "q", "r",
    "s", "t", "u", "v", "w", "x", "y", "z", "braceleft", "bar", "braceright",
    "asciitilde", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", "exclamdown",
    "cent", "sterling", "fraction", "yen", "florin", "section", "currency",
    "quotesingle", "quotedblleft", "guillemotleft", "guilsinglleft",
    "guilsinglright", "fi", "fl", ".notdef", "endash", "dagger", "daggerdbl",
    "periodcentered", ".notdef", "paragraph", "bullet", "quotesinglbase",
    "quotedblbase", "quotedblright", "guillemotright", "ellipsis",
    "perthousand", ".notdef", "questiondown", ".notdef", "grave", "acute",
    "circumflex", "tilde", "macron", "breve", "dotaccent", "dieresis",
    ".notdef", "ring", "cedilla", ".notdef", "hungarumlaut", "ogonek",
    "caron", "emdash", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", ".notdef",
    ".notdef", ".notdef", ".notdef", ".notdef", ".notdef", "AE", ".notdef",
    "ordfeminine", ".notdef", ".notdef", ".notdef", ".notdef", "Lslash",
    "Oslash", "OE", "ordmasculine", ".notdef", ".notdef", ".notdef",
    ".notdef", ".notdef", "ae", ".notdef", ".notdef", ".notdef", "dotlessi",
    ".notdef", ".notdef", "lslash", "oslash", "oe", "germandbls", ".notdef",
    ".notdef", ".notdef", ".notdef",
};

// MARK: - Type1 → CFF (Type1C), verlustfrei mit Selbstprüfung
//
// Eingebettete Type1-Programme (/FontFile) sind eexec-verschlüsselt: Flate
// findet darin praktisch keine Redundanz. Dasselbe Programm als „nacktes"
// CFF (/FontFile3 /Subtype /Type1C, PDF 1.2) trägt identische Umrisse,
// Breiten, Hints und Kodierung in typisch 25–40 % der Bytes.
//
// Ablauf je Font, alles fail-closed (jede Unklarheit → Font bleibt Type1):
//   1. Klartext/Binärteil trennen (Length1/Length2, PFB-Segmente, Hex-eexec).
//   2. eexec- und Charstring-Entschlüsselung, Private-Dict + Subrs +
//      CharStrings lesen.
//   3. Jede Glyphe mit einem Type1-Interpreter auf absolute 16.16-Umrisse
//      auflösen (Subrs inline, Flex → zwei Kurven wie in FreeType,
//      Hint-Replacement → hintmask). seac, sbw, MM-/Counter-OtherSubrs und
//      PaintType ≠ 0 werden verweigert.
//   4. Type2-Charstrings + CFF schreiben.
//   5. Das geschriebene CFF unabhängig zurücklesen (INDEX/DICT/charset/
//      Encoding/Type2-Interpreter) und Glyphe für Glyphe gegen Schritt 3
//      vergleichen: Breite, jedes Pfadsegment, jede Hint-Menge und jede
//      Code→Glyphe-Zuordnung müssen exakt übereinstimmen.
namespace t1cff {

typedef long long fx;            // 16.16-Festkomma in 64 Bit
static fx const ONE = 65536;

// Wertebereich jeder Koordinate/Breite/Stem-Angabe im Interpreter: |v| ≤ 2^46
// (Ganzzahlteil ≤ 2^30). Operanden auf dem Stack sind ≤ 2^47 (int32 · 2^16);
// Summen aus einem geprüften Zustand und ≤ 3 Operanden bleiben < 2^49, also
// weit unter 2^63 – nach JEDER Zustandsänderung wird gegen FX_MAX geprüft,
// sodass kein Überlauf (UB) entstehen kann. Werte außerhalb wären in Type2
// ohnehin nicht kodierbar (putT2Num: ±32767 ganz, int32 als 16.16).
static fx const FX_MAX = static_cast<fx>(1) << 46;
static inline bool inRange(fx v) { return v >= -FX_MAX && v <= FX_MAX; }

/// Grenzen je Font. Die Rekursionstiefe allein deckelt die Arbeit nicht
/// (eine Subr, die eine andere zweimal ruft, verdoppelt sie je Ebene, und das
/// je Glyphe) – darum zählt ein kumulatives Budget über ALLE Subr-Aufrufe und
/// Glyphen eines Fonts, inklusive Rückleseprüfung.
struct Limits {
    size_t   decodedBytes;   // dekodiertes /FontFile-Programm (beim Lesen erzwungen)
    uint64_t steps;          // interpretierte Charstring-Bytes (Type1 + Type2-Rücklesen)
    uint64_t units;          // erzeugte Pfadsegmente + Stems + Hint-Sätze (Speicher)
    size_t   cffBytes;       // geschriebenes CFF
};
// Kalibriert am Korpus (größter realer Font: Messwerte im Abnahmebericht);
// units = 2 Mio. · sizeof(Seg) ≈ 128 MB Spitzenbedarf.
static Limits const kDefaultLimits = { size_t(16) << 20, 50000000ull, 2000000ull, size_t(16) << 20 };

struct Budget {
    Limits lim;
    uint64_t steps = 0, units = 0;
    bool exhausted = false;
    explicit Budget(Limits const& l) : lim(l) {}
    bool step(uint64_t n, std::string& why) {
        steps += n;
        if (steps > lim.steps) { exhausted = true; why = "budget: steps"; return false; }
        return true;
    }
    bool unit(uint64_t n, std::string& why) {
        units += n;
        if (units > lim.units) { exhausted = true; why = "budget: units"; return false; }
        return true;
    }
};

struct Stem { fx pos; fx width; bool operator<(Stem const& o) const {
    return pos != o.pos ? pos < o.pos : width < o.width; }
    bool operator==(Stem const& o) const { return pos == o.pos && width == o.width; } };

struct Seg { char op; fx v[6]; int mask; };   // 'M','L','C' oder 'H' (mask = Hint-Satz)

struct Glyph {
    std::string name;
    fx width = 0;
    std::vector<std::vector<Stem>> hsets;   // je Hint-Satz: h-Stems
    std::vector<std::vector<Stem>> vsets;   // je Hint-Satz: v-Stems
    std::vector<Seg> segs;
    std::string t2;                         // kodierter Type2-Charstring
};

struct Font {
    std::string fontName;
    std::vector<std::string> fontMatrix;    // Tokens (6) oder leer
    std::vector<std::string> fontBBox;      // Tokens (4)
    bool standardEncoding = true;
    std::vector<std::string> encoding;      // 256 Namen (leer = .notdef), falls custom
    std::map<std::string, std::string> info;  // version/Notice/… (Rohbytes)
    std::map<std::string, std::string> infoNum; // ItalicAngle/…
    int isFixedPitch = -1;
    long long uniqueID = -1;                // Top DICT 13 (falls vorhanden)
    std::vector<long long> xuid;            // Top DICT 14
    // Metadaten ohne eigenen CFF-Operator (FSType, /ascent, …): wörtlich als
    // PostScript-Definitionen im Top-DICT-Operator 12 21 (TN #5176 §9,
    // so auch Adobe makeotf/tx). Reihenfolge = Quelle; Rücklesen prüft.
    std::vector<std::pair<std::string, std::string>> psDefs;  // key → Werttext
    std::map<std::string, std::vector<std::string>> privArrays;
    std::map<std::string, std::string> privNums;
    int forceBold = -1;
    int lenIV = 4;
    std::map<int, std::string> subrs;       // entschlüsselt
    std::vector<std::pair<std::string, std::string>> charStrings; // Reihenfolge
};

// ---------------------------------------------------------------- Tokenizer

struct Tok {
    enum Kind { End, Num, Real, Name, Lit, Str, Hex, LBrack, RBrack, LBrace, RBrace } kind;
    std::string text;      // Name ohne '/', Zahl als Text, Str dekodiert
    long long ival = 0;
};

static bool isWs(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == 0;
}
static bool isDelim(unsigned char c) {
    return c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']'
        || c == '{' || c == '}' || c == '/' || c == '%';
}

struct Lexer {
    std::string const& s;
    size_t p;
    size_t end;
    Lexer(std::string const& str, size_t start, size_t stop) : s(str), p(start), end(stop) {}

    bool next(Tok& t) {
        for (;;) {
            while (p < end && isWs(static_cast<unsigned char>(s[p]))) { ++p; }
            if (p >= end) { t.kind = Tok::End; return true; }
            if (s[p] == '%') { while (p < end && s[p] != '\n' && s[p] != '\r') { ++p; } continue; }
            break;
        }
        unsigned char c = static_cast<unsigned char>(s[p]);
        t.text.clear(); t.ival = 0;
        if (c == '[') { ++p; t.kind = Tok::LBrack; return true; }
        if (c == ']') { ++p; t.kind = Tok::RBrack; return true; }
        if (c == '{') { ++p; t.kind = Tok::LBrace; return true; }
        if (c == '}') { ++p; t.kind = Tok::RBrace; return true; }
        if (c == '(') {
            ++p; int depth = 1;
            while (p < end) {
                char ch = s[p++];
                if (ch == '\\') {
                    if (p >= end) { return false; }
                    char e = s[p++];
                    switch (e) {
                    case 'n': t.text += '\n'; break; case 'r': t.text += '\r'; break;
                    case 't': t.text += '\t'; break; case 'b': t.text += '\b'; break;
                    case 'f': t.text += '\f'; break;
                    case '\r': if (p < end && s[p] == '\n') { ++p; } break;
                    case '\n': break;
                    default:
                        if (e >= '0' && e <= '7') {
                            int v = e - '0';
                            for (int k = 0; k < 2 && p < end && s[p] >= '0' && s[p] <= '7'; ++k) {
                                v = v * 8 + (s[p++] - '0');
                            }
                            t.text += static_cast<char>(v & 0xFF);
                        } else { t.text += e; }
                    }
                    continue;
                }
                if (ch == '(') { ++depth; } else if (ch == ')') { if (--depth == 0) { break; } }
                t.text += ch;
            }
            if (depth != 0) { return false; }
            t.kind = Tok::Str; return true;
        }
        if (c == '<') {
            ++p; std::string hex;
            while (p < end && s[p] != '>') { if (!isWs(static_cast<unsigned char>(s[p]))) { hex += s[p]; } ++p; }
            if (p >= end) { return false; }
            ++p;
            if (hex.size() % 2) { hex += '0'; }
            // Ohne Ausnahmen: std::stoi wirft bei Nicht-Hex bzw. liest „1g" still als 1.
            auto nib = [](char h) -> int {
                if (h >= '0' && h <= '9') { return h - '0'; }
                if (h >= 'a' && h <= 'f') { return h - 'a' + 10; }
                if (h >= 'A' && h <= 'F') { return h - 'A' + 10; }
                return -1;
            };
            for (size_t i = 0; i < hex.size(); i += 2) {
                int hi = nib(hex[i]), lo = nib(hex[i + 1]);
                if (hi < 0 || lo < 0) { return false; }
                t.text += static_cast<char>((hi << 4) | lo);
            }
            t.kind = Tok::Hex; return true;
        }
        if (c == '>' || c == ')') { return false; }
        bool lit = false;
        if (c == '/') { lit = true; ++p; }
        size_t b = p;
        while (p < end && !isWs(static_cast<unsigned char>(s[p])) && !isDelim(static_cast<unsigned char>(s[p]))) { ++p; }
        t.text = s.substr(b, p - b);
        if (lit) { t.kind = Tok::Lit; return true; }
        // Zahl?
        std::string const& x = t.text;
        if (!x.empty()) {
            size_t i = 0; bool neg = false;
            if (x[0] == '+' || x[0] == '-') { neg = x[0] == '-'; i = 1; }
            bool allDigits = i < x.size();
            for (size_t k = i; k < x.size(); ++k) { if (x[k] < '0' || x[k] > '9') { allDigits = false; break; } }
            if (allDigits && x.size() - i <= 15) {
                long long v = 0; for (size_t k = i; k < x.size(); ++k) { v = v * 10 + (x[k] - '0'); }
                t.ival = neg ? -v : v; t.kind = Tok::Num; return true;
            }
            char* e = nullptr;
            errno = 0;
            std::strtod(x.c_str(), &e);
            if (e && *e == 0 && errno == 0 && (std::isdigit(static_cast<unsigned char>(x.back())) || x.back() == '.')) {
                bool hasDigit = false;
                for (char ch : x) { if (std::isdigit(static_cast<unsigned char>(ch))) { hasDigit = true; } }
                if (hasDigit && x.find('#') == std::string::npos) { t.kind = Tok::Real; return true; }
            }
        }
        t.kind = Tok::Name; return true;
    }
};

// ------------------------------------------------------------ Entschlüsseln

static std::string decrypt(std::string const& in, size_t from, size_t to, unsigned short r, int skip) {
    std::string out;
    out.reserve(to > from ? to - from : 0);
    unsigned short const c1 = 52845, c2 = 22719;
    for (size_t i = from; i < to; ++i) {
        unsigned char c = static_cast<unsigned char>(in[i]);
        out += static_cast<char>(c ^ (r >> 8));
        r = static_cast<unsigned short>((c + r) * c1 + c2);
    }
    if (skip > 0) { if (out.size() < static_cast<size_t>(skip)) { return std::string(); } out.erase(0, static_cast<size_t>(skip)); }
    return out;
}

static bool isHexDigit(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

// ------------------------------------------------------------ Parser

static bool readNumberArray(Lexer& lx, std::vector<std::string>& out) {
    Tok t;
    if (!lx.next(t)) { return false; }
    if (t.kind != Tok::LBrack && t.kind != Tok::LBrace) { return false; }
    Tok::Kind close = t.kind == Tok::LBrack ? Tok::RBrack : Tok::RBrace;
    for (;;) {
        if (!lx.next(t)) { return false; }
        if (t.kind == close) { return true; }
        if (t.kind != Tok::Num && t.kind != Tok::Real) { return false; }
        out.push_back(t.text);
        if (out.size() > 64) { return false; }
    }
}

static bool parseCleartext(std::string const& s, size_t end, Font& f, std::string& why) {
    Lexer lx(s, 0, end);
    Tok t;
    bool sawEncoding = false;
    int procDepth = 0;   // Literale in Prozeduren {…} sind Code, keine Font-Definitionen
    while (lx.next(t) && t.kind != Tok::End) {
        if (t.kind == Tok::LBrace) { ++procDepth; continue; }
        if (t.kind == Tok::RBrace) { if (--procDepth < 0) { why = "cleartext braces"; return false; } continue; }
        if (t.kind != Tok::Lit || procDepth > 0) { continue; }
        std::string key = t.text;
        size_t save = lx.p;
        if (key == "FontName") {
            Tok v; if (!lx.next(v)) { why = "FontName"; return false; }
            if (v.kind == Tok::Lit) { if (f.fontName.empty()) { f.fontName = v.text; } } else { lx.p = save; }
        } else if (key == "PaintType") {
            Tok v; if (!lx.next(v)) { why = "PaintType"; return false; }
            if (v.kind == Tok::Num) { if (v.ival != 0) { why = "PaintType != 0"; return false; } } else { lx.p = save; }
        } else if (key == "FontType") {
            Tok v; if (!lx.next(v)) { why = "FontType"; return false; }
            if (v.kind == Tok::Num) { if (v.ival != 1) { why = "FontType"; return false; } } else { lx.p = save; }
        } else if (key == "FontMatrix") {
            std::vector<std::string> m;
            if (readNumberArray(lx, m) && m.size() == 6) {
                // Mehrfachdefinitionen: Leser sind uneins (erste vs. letzte) → verweigern.
                if (!f.fontMatrix.empty() && f.fontMatrix != m) { why = "conflicting FontMatrix"; return false; }
                f.fontMatrix = m;
            } else { lx.p = save; }
        } else if (key == "FontBBox") {
            std::vector<std::string> m;
            if (readNumberArray(lx, m) && m.size() == 4) {
                if (!f.fontBBox.empty() && f.fontBBox != m) { why = "conflicting FontBBox"; return false; }
                f.fontBBox = m;
            } else { lx.p = save; }
        } else if (key == "WeightVector" || key == "BlendDesignPositions" || key == "BlendAxisTypes"
                   || key == "CDevProc" || key == "Metrics" || key == "Metrics2") {
            why = "unsupported /" + key; return false;
        } else if (key == "version" || key == "Notice" || key == "Copyright" || key == "FullName"
                   || key == "FamilyName" || key == "Weight") {
            // Nicht übernehmbare Form oder widersprüchliche Doppeldefinition → Type1 bleibt.
            Tok v; if (!lx.next(v) || !(v.kind == Tok::Str || v.kind == Tok::Hex)) { why = "/" + key + " form"; return false; }
            auto it = f.info.find(key);
            if (it != f.info.end() && it->second != v.text) { why = "conflicting /" + key; return false; }
            f.info[key] = v.text;
        } else if (key == "ItalicAngle" || key == "UnderlinePosition" || key == "UnderlineThickness") {
            Tok v; if (!lx.next(v) || !(v.kind == Tok::Num || v.kind == Tok::Real)) { why = "/" + key + " form"; return false; }
            auto it = f.infoNum.find(key);
            if (it != f.infoNum.end() && it->second != v.text) { why = "conflicting /" + key; return false; }
            f.infoNum[key] = v.text;
        } else if (key == "isFixedPitch") {
            Tok v; if (!lx.next(v) || !(v.kind == Tok::Name && (v.text == "true" || v.text == "false"))) { why = "/isFixedPitch form"; return false; }
            int fp = v.text == "true";
            if (f.isFixedPitch != -1 && f.isFixedPitch != fp) { why = "conflicting /isFixedPitch"; return false; }
            f.isFixedPitch = fp;
        } else if (key == "FontInfo") {
            // `/FontInfo n dict dup begin … end readonly def` – die Einträge
            // folgen als eigene Schlüssel und laufen durch diese Kette.
        } else if (key == "UniqueID") {
            Tok v;
            if (!lx.next(v) || v.kind != Tok::Num || v.ival < 0 || v.ival > 0x7FFFFFFF) { why = "/UniqueID form"; return false; }
            if (f.uniqueID >= 0 && f.uniqueID != v.ival) { why = "conflicting /UniqueID"; return false; }
            f.uniqueID = v.ival;
        } else if (key == "XUID") {
            Tok v; std::vector<long long> xs;
            if (!lx.next(v) || v.kind != Tok::LBrack) { why = "/XUID form"; return false; }
            for (;;) {
                if (!lx.next(v)) { why = "/XUID form"; return false; }
                if (v.kind == Tok::RBrack) { break; }
                if (v.kind != Tok::Num || v.ival < -0x7FFFFFFFLL || v.ival > 0x7FFFFFFFLL || xs.size() >= 16) { why = "/XUID form"; return false; }
                xs.push_back(v.ival);
            }
            if (xs.empty() || (!f.xuid.empty() && f.xuid != xs)) { why = "/XUID"; return false; }
            f.xuid = xs;
        } else if (key == "WMode" || key == "StrokeWidth") {
            // CFF (nicht-CID) kennt kein WMode; StrokeWidth wirkt nur bei
            // PaintType 2. Nur der Standardwert 0 ist verlustfrei.
            Tok v;
            if (!lx.next(v) || !((v.kind == Tok::Num && v.ival == 0)
                                 || (v.kind == Tok::Real && std::strtod(v.text.c_str(), nullptr) == 0.0))) {
                why = "/" + key + " != 0"; return false;
            }
        } else if (key != "Encoding") {
            // Unbekannter Schlüssel (FSType, /ascent, …): nur die einfache
            // Definitionsform `/k <Zahl|Bool|/Name|(ASCII)> [readonly|noaccess|executeonly] def`
            // wird wörtlich in den PostScript-Operator (12 21) übernommen und
            // beim Rücklesen geprüft. Jede andere Form (Arrays, Prozeduren,
            // Operanden-Nutzung, Doppeldefinition) → Font bleibt Type1.
            Tok v; std::string val;
            if (!lx.next(v)) { why = "/" + key + " form"; return false; }
            // Operand eines Operators (`FontDirectory/CMR10 known`, `/X findfont`)
            // ist keine Definition: Position zurück, weiter.
            if (v.kind == Tok::Name && v.text != "true" && v.text != "false") { lx.p = save; continue; }
            if (v.kind == Tok::Num || v.kind == Tok::Real) { val = v.text; }
            else if (v.kind == Tok::Name && (v.text == "true" || v.text == "false")) { val = v.text; }
            else if (v.kind == Tok::Lit && !v.text.empty()) { val = "/" + v.text; }
            else if (v.kind == Tok::Str) {
                for (unsigned char ch : v.text) {
                    if (ch < 0x20 || ch > 0x7E || ch == '(' || ch == ')' || ch == '\\') { why = "/" + key + " string"; return false; }
                }
                val = "(" + v.text + ")";
            } else { why = "unsupported /" + key; return false; }
            bool isDef = false;
            for (;;) {
                Tok d; size_t at = lx.p;
                if (!lx.next(d)) { why = "unsupported /" + key; return false; }
                if (d.kind == Tok::Name && d.text == "def") { isDef = true; break; }
                if (d.kind == Tok::Name && (d.text == "readonly" || d.text == "noaccess" || d.text == "executeonly")) { continue; }
                // `… put`/`store` o. Ä. schreibt in ein Dict, das wir nicht
                // nachbilden → Type1 bleibt. Sonst: Operanden-Nutzung.
                if (d.kind == Tok::Name && (d.text == "put" || d.text == "store")) { why = "unsupported /" + key + " put"; return false; }
                // Unbekanntes Unter-Dict (`/X n dict dup begin … end def`): seine
                // Einträge würden sonst flach als Top-Level-Metadaten erscheinen.
                if (d.kind == Tok::Name && d.text == "dict") { why = "unsupported sub-dict /" + key; return false; }
                lx.p = at; break;
            }
            if (!isDef) { continue; }
            bool dup = false;
            for (auto const& kv : f.psDefs) {
                if (kv.first == key) { if (kv.second != val) { why = "conflicting /" + key; return false; } dup = true; }
            }
            if (!dup) {
                if (f.psDefs.size() >= 64) { why = "too many metadata keys"; return false; }
                f.psDefs.emplace_back(key, val);
            }
        } else if (key == "Encoding") {
            // poppler nimmt die ERSTE, PostScript/FreeType die LETZTE
            // Definition – bei mehr als einer bleibt der Font Type1.
            if (sawEncoding) { why = "multiple /Encoding"; return false; }
            sawEncoding = true;
            Tok v; if (!lx.next(v)) { why = "Encoding"; return false; }
            if (v.kind == Tok::Name && v.text == "StandardEncoding") { f.standardEncoding = true; continue; }
            f.standardEncoding = false;
            f.encoding.assign(256, std::string());
            if (v.kind == Tok::LBrack) {
                for (int i = 0;; ++i) {
                    Tok n; if (!lx.next(n)) { why = "Encoding array"; return false; }
                    if (n.kind == Tok::RBrack) { break; }
                    if (n.kind != Tok::Lit || i >= 256) { why = "Encoding array"; return false; }
                    if (n.text != ".notdef") { f.encoding[static_cast<size_t>(i)] = n.text; }
                }
                continue;
            }
            if (v.kind != Tok::Num) { why = "Encoding form"; return false; }
            // `256 array 0 1 255 {1 index exch /.notdef put} for` dann `dup c /n put`
            // bis `readonly def` / `def`.
            for (;;) {
                Tok n; if (!lx.next(n)) { why = "Encoding"; return false; }
                if (n.kind == Tok::End) { why = "Encoding unterminated"; return false; }
                if (n.kind == Tok::Name && n.text == "def") { break; }
                if (n.kind == Tok::LBrace) {   // Initialisierungsprozedur überspringen
                    int depth = 1;
                    while (depth > 0) {
                        Tok q; if (!lx.next(q) || q.kind == Tok::End) { why = "Encoding proc"; return false; }
                        if (q.kind == Tok::LBrace) { ++depth; } else if (q.kind == Tok::RBrace) { --depth; }
                    }
                    continue;
                }
                if (n.kind == Tok::Name && n.text == "dup") {
                    Tok c, nm, put;
                    if (!lx.next(c) || !lx.next(nm) || !lx.next(put)) { why = "Encoding entry"; return false; }
                    if (c.kind != Tok::Num || c.ival < 0 || c.ival > 255 || nm.kind != Tok::Lit
                        || put.kind != Tok::Name || put.text != "put") { why = "Encoding entry"; return false; }
                    f.encoding[static_cast<size_t>(c.ival)] = nm.text == ".notdef" ? std::string() : nm.text;
                }
            }
        }
    }
    if (!sawEncoding) { why = "no Encoding"; return false; }
    if (f.fontName.empty() || f.fontBBox.size() != 4) { why = "FontName/FontBBox missing"; return false; }
    return true;
}

static bool isRD(std::string const& n) { return n == "RD" || n == "-|"; }

static bool parsePrivate(std::string const& d, Font& f, std::string& why) {
    Lexer lx(d, 0, d.size());
    std::vector<Tok> hist;   // letzte Tokens
    std::set<std::string> names;
    Tok t;
    std::string pendingKey;
    // Werte, die wir übernehmen: Arrays und Einzelwerte.
    static char const* const arrayKeys[] = { "BlueValues", "OtherBlues", "FamilyBlues",
        "FamilyOtherBlues", "StemSnapH", "StemSnapV", "StdHW", "StdVW" };
    static char const* const numKeys[] = { "BlueScale", "BlueShift", "BlueFuzz",
        "LanguageGroup", "ExpansionFactor" };
    bool sawLenIV = false;
    while (true) {
        size_t before = lx.p;
        (void)before;
        if (!lx.next(t)) { why = "private lex"; return false; }
        if (t.kind == Tok::End) { break; }
        if (t.kind == Tok::Name && t.text == "closefile") { break; }
        if (t.kind == Tok::Lit) {
            std::string const& k = t.text;
            bool handled = false;
            for (char const* ak : arrayKeys) {
                if (k == ak) {
                    size_t save = lx.p;
                    std::vector<std::string> vals;
                    if (readNumberArray(lx, vals)) {
                        auto it = f.privArrays.find(k);
                        if (it != f.privArrays.end() && it->second != vals) { why = "conflicting /" + k; return false; }
                        f.privArrays[k] = vals;
                        handled = true;
                    } else { lx.p = save; }
                }
            }
            for (char const* nk : numKeys) {
                if (k == nk) {
                    size_t save = lx.p; Tok v;
                    if (lx.next(v) && (v.kind == Tok::Num || v.kind == Tok::Real)) {
                        auto it = f.privNums.find(k);
                        if (it != f.privNums.end() && it->second != v.text) { why = "conflicting /" + k; return false; }
                        f.privNums[k] = v.text;
                        handled = true;
                    } else { lx.p = save; }
                }
            }
            if (k == "lenIV") {
                size_t save = lx.p; Tok v;
                if (lx.next(v) && v.kind == Tok::Num) {
                    // Bereich VOR dem int-Cast prüfen (Token bis 15 Ziffern).
                    if (v.ival < -1 || v.ival > 255) { why = "/lenIV range"; return false; }
                    if (sawLenIV && f.lenIV != static_cast<int>(v.ival)) { why = "conflicting /lenIV"; return false; }
                    if (!f.subrs.empty() || !f.charStrings.empty()) { why = "late /lenIV"; return false; }
                    f.lenIV = static_cast<int>(v.ival); sawLenIV = true; handled = true;
                }
                else { lx.p = save; }
            }
            if (k == "ForceBold") {
                size_t save = lx.p; Tok v;
                if (lx.next(v) && v.kind == Tok::Name && (v.text == "true" || v.text == "false")) {
                    int fb = v.text == "true";
                    if (f.forceBold != -1 && f.forceBold != fb) { why = "conflicting /ForceBold"; return false; }
                    f.forceBold = fb; handled = true;
                } else { lx.p = save; }
            }
            if (k == "OtherSubrs") {
                // Nur die Standard-OtherSubrs (Flex/Hint-Replacement) werden
                // interpretiert; ein abweichender Satz fällt beim Aufruf auf.
            }
            if (handled) { hist.clear(); continue; }
        }
        if (t.kind == Tok::Name && isRD(t.text) && !hist.empty() && hist.back().kind == Tok::Num) {
            long long len = hist.back().ival;
            if (len < 0 || lx.p + 1 + static_cast<size_t>(len) > d.size()) { why = "RD length"; return false; }
            size_t start = lx.p + 1;    // genau EIN Trennzeichen
            std::string bin = d.substr(start, static_cast<size_t>(len));
            lx.p = start + static_cast<size_t>(len);
            std::string plain = f.lenIV < 0 ? bin
                : decrypt(bin, 0, bin.size(), 4330, f.lenIV);
            if (f.lenIV >= 0 && bin.size() < static_cast<size_t>(f.lenIV)) { why = "charstring < lenIV"; return false; }
            size_t n = hist.size();
            if (n >= 3 && hist[n - 2].kind == Tok::Num && hist[n - 3].kind == Tok::Name && hist[n - 3].text == "dup") {
                long long rawIdx = hist[n - 2].ival;   // vor dem Cast prüfen
                if (rawIdx < 0 || rawIdx > 65535) { why = "subr index"; return false; }
                int idx = static_cast<int>(rawIdx);
                if (f.subrs.count(idx)) { why = "duplicate subr"; return false; }
                f.subrs[idx] = plain;
            } else if (n >= 2 && hist[n - 2].kind == Tok::Lit) {
                std::string const& gname = hist[n - 2].text;
                if (!names.insert(gname).second) { why = "duplicate glyph " + gname; return false; }
                f.charStrings.emplace_back(gname, plain);
            } else {
                why = "RD context"; return false;
            }
            hist.clear();
            continue;
        }
        hist.push_back(t);
        if (hist.size() > 4) { hist.erase(hist.begin()); }
    }
    if (f.charStrings.empty()) { why = "no CharStrings"; return false; }
    if (names.count(".notdef") == 0) { why = "no .notdef"; return false; }
    return true;
}

// ---------------------------------------------------- Type1-Interpreter

/// Wie FT_DivFix (rundend), Operanden in 16.16. Operanden sind Stackwerte
/// (|v| ≤ 2^47), also passt a << 16 in __int128. false, wenn das Ergebnis
/// FX_MAX überschreitet oder b == 0.
static bool divFix(fx a, fx b, fx& out) {
    if (b == 0 || a < -(static_cast<fx>(1) << 47) || a > (static_cast<fx>(1) << 47)
        || b < -(static_cast<fx>(1) << 47) || b > (static_cast<fx>(1) << 47)) { return false; }
    int s = 1;
    if (a < 0) { a = -a; s = -s; }
    if (b < 0) { b = -b; s = -s; }
    __int128 q = ((static_cast<__int128>(a) << 16) + (b >> 1)) / b;
    if (q > FX_MAX) { return false; }
    fx r = static_cast<fx>(q);
    out = s < 0 ? -r : r;
    return true;
}

struct T1Interp {
    Font const& font;
    Glyph& g;
    std::string& why;
    Budget& budget;              // kumulativ je Font (alle Glyphen, alle Subr-Aufrufe)
    std::vector<fx> st;
    std::vector<fx> ps;          // OtherSubr-Ergebnisse (pop liest von vorn)
    size_t psPos = 0;
    fx x = 0, y = 0, sbx = 0;
    bool haveWidth = false, ended = false, pathStarted = false;
    bool flex = false;
    std::vector<std::pair<fx, fx>> flexPts;
    bool pendingMask = false;
    int depth = 0;

    T1Interp(Font const& f, Glyph& gl, std::string& w, Budget& b) : font(f), g(gl), why(w), budget(b) {}

    bool emit(Seg const& s) {
        if (!budget.unit(1, why)) { return false; }
        g.segs.push_back(s);
        return true;
    }
    bool newSet() {
        if (!budget.unit(1, why)) { return false; }
        g.hsets.emplace_back(); g.vsets.emplace_back();
        return true;
    }
    bool ensureSet() {
        if (g.hsets.empty()) { return newSet(); }
        return true;
    }
    bool posOK() {
        if (!inRange(x) || !inRange(y)) { why = "coord range"; return false; }
        return true;
    }
    bool pathOp() {
        if (!haveWidth) { why = "path before hsbw"; return false; }
        if (!pathStarted) {
            pathStarted = true;
            if (!g.hsets.empty() && !emit({ 'H', {0,0,0,0,0,0}, 0 })) { return false; }
            pendingMask = false;
        } else if (pendingMask) {
            if (!emit({ 'H', {0,0,0,0,0,0}, static_cast<int>(g.hsets.size()) - 1 })) { return false; }
            pendingMask = false;
        }
        return true;
    }
    bool moveTo(fx dx, fx dy) {
        if (flex) { x += dx; y += dy; return posOK(); }   // Flex sammelt Punkte über othersubr 2
        if (!pathOp()) { return false; }
        x += dx; y += dy;
        if (!posOK()) { return false; }
        return emit({ 'M', {x, y, 0, 0, 0, 0}, 0 });
    }
    bool lineTo(fx dx, fx dy) {
        if (flex) { why = "line in flex"; return false; }
        if (!pathOp()) { return false; }
        x += dx; y += dy;
        if (!posOK()) { return false; }
        return emit({ 'L', {x, y, 0, 0, 0, 0}, 0 });
    }
    bool curveTo(fx a, fx b, fx c, fx d, fx e, fx f2) {
        if (flex) { why = "curve in flex"; return false; }
        if (!pathOp()) { return false; }
        // x geprüft (≤ 2^46), a..f2 Stackwerte (≤ 2^47): Summen < 2^49.
        fx x1 = x + a, y1 = y + b, x2 = x1 + c, y2 = y1 + d, x3 = x2 + e, y3 = y2 + f2;
        if (!inRange(x1) || !inRange(y1) || !inRange(x2) || !inRange(y2) || !inRange(x3) || !inRange(y3)) {
            why = "coord range"; return false;
        }
        if (!emit({ 'C', {x1, y1, x2, y2, x3, y3}, 0 })) { return false; }
        x = x3; y = y3;
        return true;
    }
    bool stem(bool horizontal, fx pos, fx width) {
        if (!haveWidth) { why = "stem before hsbw"; return false; }
        if (pathStarted && !pendingMask) { why = "stem after path without replacement"; return false; }
        if (!ensureSet() || !budget.unit(1, why)) { return false; }
        fx p = horizontal ? pos : pos + sbx;
        if (!inRange(p) || !inRange(width)) { why = "stem range"; return false; }
        if (horizontal) { g.hsets.back().push_back({ p, width }); }
        else { g.vsets.back().push_back({ p, width }); }
        return true;
    }

    bool run(std::string const& cs) {
        if (++depth > 12) { why = "subr depth"; return false; }
        size_t i = 0;
        while (i < cs.size() && !ended) {
            // Ein Schritt je gelesenem Operator-/Zahl-Byte, kumulativ über alle
            // Subr-Aufrufe und Glyphen des Fonts (Tiefe allein deckelt nichts).
            if (!budget.step(1, why)) { return false; }
            unsigned char v = static_cast<unsigned char>(cs[i++]);
            if (v >= 32) {
                fx val;
                if (v <= 246) { val = static_cast<fx>(static_cast<int>(v) - 139); }
                else if (v <= 250) { if (i >= cs.size()) { why = "num"; return false; }
                    val = static_cast<fx>((static_cast<int>(v) - 247) * 256 + static_cast<unsigned char>(cs[i++]) + 108); }
                else if (v <= 254) { if (i >= cs.size()) { why = "num"; return false; }
                    val = static_cast<fx>(-(static_cast<int>(v) - 251) * 256 - static_cast<unsigned char>(cs[i++]) - 108); }
                else {
                    if (i + 4 > cs.size()) { why = "num32"; return false; }
                    int32_t n = static_cast<int32_t>(
                        (static_cast<uint32_t>(static_cast<unsigned char>(cs[i])) << 24)
                        | (static_cast<uint32_t>(static_cast<unsigned char>(cs[i + 1])) << 16)
                        | (static_cast<uint32_t>(static_cast<unsigned char>(cs[i + 2])) << 8)
                        | static_cast<uint32_t>(static_cast<unsigned char>(cs[i + 3])));
                    i += 4; val = n;
                }
                st.push_back(val * ONE);
                if (st.size() > 64) { why = "stack"; return false; }
                continue;
            }
            int op = v;
            if (v == 12) { if (i >= cs.size()) { why = "esc"; return false; } op = 1200 + static_cast<unsigned char>(cs[i++]); }
            auto need = [&](size_t n) -> bool { if (st.size() < n) { why = "stack underflow op " + std::to_string(op); return false; } return true; };
            auto arg = [&](size_t k, size_t n) -> fx { return st[st.size() - n + k]; };
            switch (op) {
            case 13: { // hsbw
                if (!need(2) || haveWidth) { if (haveWidth) { why = "double hsbw"; } return false; }
                sbx = arg(0, 2); g.width = arg(1, 2); x = sbx; y = 0; haveWidth = true;
                if (!inRange(sbx) || !inRange(g.width)) { why = "hsbw range"; return false; }
                st.clear(); break; }
            case 1207: why = "sbw"; return false;
            case 1: if (!need(2) || !stem(true, arg(0, 2), arg(1, 2))) { return false; } st.clear(); break;
            case 3: if (!need(2) || !stem(false, arg(0, 2), arg(1, 2))) { return false; } st.clear(); break;
            case 1202: // hstem3
                if (!need(6)) { return false; }
                for (int k = 0; k < 3; ++k) { if (!stem(true, arg(2 * k, 6), arg(2 * k + 1, 6))) { return false; } }
                st.clear(); break;
            case 1201: // vstem3
                if (!need(6)) { return false; }
                for (int k = 0; k < 3; ++k) { if (!stem(false, arg(2 * k, 6), arg(2 * k + 1, 6))) { return false; } }
                st.clear(); break;
            case 1200: st.clear(); break;   // dotsection
            case 21: if (!need(2) || !moveTo(arg(0, 2), arg(1, 2))) { return false; } st.clear(); break;
            case 22: if (!need(1) || !moveTo(arg(0, 1), 0)) { return false; } st.clear(); break;
            case 4: if (!need(1) || !moveTo(0, arg(0, 1))) { return false; } st.clear(); break;
            case 5: if (!need(2) || !lineTo(arg(0, 2), arg(1, 2))) { return false; } st.clear(); break;
            case 6: if (!need(1) || !lineTo(arg(0, 1), 0)) { return false; } st.clear(); break;
            case 7: if (!need(1) || !lineTo(0, arg(0, 1))) { return false; } st.clear(); break;
            case 8: if (!need(6) || !curveTo(arg(0, 6), arg(1, 6), arg(2, 6), arg(3, 6), arg(4, 6), arg(5, 6))) { return false; } st.clear(); break;
            case 30: if (!need(4) || !curveTo(0, arg(0, 4), arg(1, 4), arg(2, 4), arg(3, 4), 0)) { return false; } st.clear(); break;
            case 31: if (!need(4) || !curveTo(arg(0, 4), 0, arg(1, 4), arg(2, 4), 0, arg(3, 4))) { return false; } st.clear(); break;
            case 9: st.clear(); break;   // closepath: implizit in Type2
            case 14:
                if (flex) { why = "endchar in flex"; return false; }
                if (pendingMask) { g.hsets.pop_back(); g.vsets.pop_back(); pendingMask = false; }
                ended = true; st.clear(); break;
            case 1206: why = "seac"; return false;
            case 1212: { // div
                if (!need(2)) { return false; }
                fx b = st.back(); st.pop_back(); fx a = st.back(); st.pop_back();
                fx q;
                if (!divFix(a, b, q)) { why = b == 0 ? "div0" : "div range"; return false; }
                st.push_back(q); break; }
            case 10: { // callsubr
                if (!need(1)) { return false; }
                fx idx = st.back(); st.pop_back();
                if (idx % ONE || idx < 0 || idx / ONE > 65535) { why = "subr idx"; return false; }
                auto it = font.subrs.find(static_cast<int>(idx / ONE));
                if (it == font.subrs.end()) { why = "missing subr"; return false; }
                if (!run(it->second)) { return false; }
                break; }
            case 11: --depth; return true;   // return
            case 1216: { // callothersubr
                if (!need(2)) { return false; }
                fx othersubr = st.back(); st.pop_back();
                fx nArgs = st.back(); st.pop_back();
                // Bereiche vor dem int-Cast (Stackwerte bis 2^47).
                if (othersubr % ONE || nArgs % ONE || nArgs < 0 || nArgs / ONE > 64
                    || othersubr < 0 || othersubr / ONE > 65535) { why = "othersubr args"; return false; }
                int os = static_cast<int>(othersubr / ONE), n = static_cast<int>(nArgs / ONE);
                if (!need(static_cast<size_t>(n))) { return false; }
                std::vector<fx> a(st.end() - n, st.end());
                st.resize(st.size() - static_cast<size_t>(n));
                ps.clear(); psPos = 0;
                if (os == 1 && n == 0) {
                    if (flex) { why = "nested flex"; return false; }
                    flex = true; flexPts.clear();
                } else if (os == 2 && n == 0) {
                    if (!flex) { why = "flex point outside flex"; return false; }
                    if (flexPts.size() >= 7) { why = "flex shape"; return false; }
                    flexPts.emplace_back(x, y);
                } else if (os == 0 && n == 3) {
                    if (!flex || flexPts.size() != 7) { why = "flex shape"; return false; }
                    flex = false;
                    // Vom Punkt VOR dem Flex (x/y wurden nur gesammelt).
                    fx sx = flexPts[0].first, sy = flexPts[0].second;
                    (void)sx; (void)sy;
                    // Startpunkt = Position vor dem ersten Flex-rmoveto; die
                    // Segmente sind absolut, der Startpunkt ist der letzte
                    // ausgegebene Punkt.
                    if (!pathOp()) { return false; }
                    // flexPts stammen aus moveTo im Flex-Modus (posOK geprüft).
                    if (!emit({ 'C', { flexPts[1].first, flexPts[1].second, flexPts[2].first,
                            flexPts[2].second, flexPts[3].first, flexPts[3].second }, 0 })
                        || !emit({ 'C', { flexPts[4].first, flexPts[4].second, flexPts[5].first,
                            flexPts[5].second, flexPts[6].first, flexPts[6].second }, 0 })) { return false; }
                    x = flexPts[6].first; y = flexPts[6].second;
                    ps.push_back(a[1]); ps.push_back(a[2]);
                } else if (os == 3 && n == 1) {
                    if (!haveWidth) { why = "replacement before hsbw"; return false; }
                    if (pathStarted) {
                        if (pendingMask) { g.hsets.back().clear(); g.vsets.back().clear(); }
                        else { if (!newSet()) { return false; } pendingMask = true; }
                    } else {
                        // Vor dem ersten Pfad: der neue Satz ersetzt den alten.
                        g.hsets.clear(); g.vsets.clear();
                        if (!ensureSet()) { return false; }
                    }
                    ps.push_back(a[0]);
                } else {
                    why = "othersubr " + std::to_string(os); return false;
                }
                break; }
            case 1217: { // pop
                if (psPos >= ps.size()) { why = "pop without result"; return false; }
                st.push_back(ps[psPos++]);
                if (st.size() > 64) { why = "stack"; return false; }
                break; }
            case 1233: { // setcurrentpoint
                if (!need(2)) { return false; }
                if (arg(0, 2) != x || arg(1, 2) != y) { why = "setcurrentpoint mismatch"; return false; }
                st.clear(); break; }
            default:
                why = "op " + std::to_string(op); return false;
            }
        }
        --depth;
        return true;
    }
};

// ------------------------------------------------------- Type2-Encoder

static bool putT2Num(std::string& o, fx v) {
    if ((v & 0xFFFF) == 0) {
        long long i = v >> 16;
        if (i >= -107 && i <= 107) { o += static_cast<char>(i + 139); return true; }
        if (i >= 108 && i <= 1131) { i -= 108; o += static_cast<char>((i >> 8) + 247); o += static_cast<char>(i & 0xFF); return true; }
        if (i >= -1131 && i <= -108) { i = -i - 108; o += static_cast<char>((i >> 8) + 251); o += static_cast<char>(i & 0xFF); return true; }
        if (i >= -32768 && i <= 32767) { o += static_cast<char>(28); o += static_cast<char>((i >> 8) & 0xFF); o += static_cast<char>(i & 0xFF); return true; }
        return false;
    }
    if (v >= -(static_cast<fx>(1) << 31) && v < (static_cast<fx>(1) << 31)) {
        uint32_t u = static_cast<uint32_t>(static_cast<int32_t>(v));
        o += static_cast<char>(255);
        o += static_cast<char>((u >> 24) & 0xFF); o += static_cast<char>((u >> 16) & 0xFF);
        o += static_cast<char>((u >> 8) & 0xFF); o += static_cast<char>(u & 0xFF);
        return true;
    }
    return false;
}

struct Unions { std::vector<Stem> h, v; };

static Unions unionsOf(Glyph const& g) {
    Unions u;
    for (auto const& s : g.hsets) { u.h.insert(u.h.end(), s.begin(), s.end()); }
    for (auto const& s : g.vsets) { u.v.insert(u.v.end(), s.begin(), s.end()); }
    std::sort(u.h.begin(), u.h.end()); u.h.erase(std::unique(u.h.begin(), u.h.end()), u.h.end());
    std::sort(u.v.begin(), u.v.end()); u.v.erase(std::unique(u.v.begin(), u.v.end()), u.v.end());
    return u;
}

static bool encodeGlyph(Glyph& g, fx defaultW, fx nominalW, std::string& why) {
    std::string o;
    bool widthPending = g.width != defaultW;
    auto withWidth = [&]() -> bool {
        if (widthPending) { widthPending = false; return putT2Num(o, g.width - nominalW); }
        return true;
    };
    Unions u = unionsOf(g);
    bool useMask = g.hsets.size() > 1 && !(u.h.empty() && u.v.empty());
    if (u.h.size() + u.v.size() > 96) { why = "too many stems"; return false; }
    auto emitStems = [&](std::vector<Stem> const& list, int op) -> bool {
        size_t k = 0;
        while (k < list.size()) {
            size_t chunk = std::min<size_t>(22, list.size() - k);
            if (!withWidth()) { return false; }
            fx prev = 0;
            for (size_t j = k; j < k + chunk; ++j) {
                if (!putT2Num(o, list[j].pos - prev) || !putT2Num(o, list[j].width)) { return false; }
                prev = list[j].pos + list[j].width;
            }
            // Folgeblöcke: relativ zur Kante des letzten Stems im Vorblock
            // ist in Type2 nicht vorgesehen – jeder Operator beginnt bei 0.
            o += static_cast<char>(op);
            k += chunk;
        }
        return true;
    };
    // Mehrere hstem-Operatoren hintereinander würden in Type2 jeweils bei 0
    // beginnen; das ist erlaubt, aber selten getestet – darum Grenze 22.
    if (u.h.size() > 22 || u.v.size() > 22) { why = "stem chunking"; return false; }
    if (!u.h.empty() && !emitStems(u.h, useMask ? 18 : 1)) { why = "stem num"; return false; }
    if (!u.v.empty() && !emitStems(u.v, useMask ? 23 : 3)) { why = "stem num"; return false; }
    size_t nStems = u.h.size() + u.v.size();
    fx cx = 0, cy = 0;
    // Laufende Ketten zusammenfassen: rlineto- und rrcurveto-Folgen.
    std::string chain; int chainOp = 0; int chainCount = 0;
    auto flush = [&]() {
        if (chainOp) { o += chain; o += static_cast<char>(chainOp); }
        chain.clear(); chainOp = 0; chainCount = 0;
    };
    for (auto const& s : g.segs) {
        if (s.op == 'H') {
            if (!useMask) { continue; }
            flush();
            if (!withWidth()) { return false; }
            std::vector<unsigned char> bits((nStems + 7) / 8, 0);
            auto setBit = [&](size_t idx) { bits[idx / 8] |= static_cast<unsigned char>(0x80 >> (idx % 8)); };
            for (auto const& st : g.hsets[static_cast<size_t>(s.mask)]) {
                size_t idx = static_cast<size_t>(std::lower_bound(u.h.begin(), u.h.end(), st) - u.h.begin());
                setBit(idx);
            }
            for (auto const& st : g.vsets[static_cast<size_t>(s.mask)]) {
                size_t idx = static_cast<size_t>(std::lower_bound(u.v.begin(), u.v.end(), st) - u.v.begin());
                setBit(u.h.size() + idx);
            }
            o += static_cast<char>(19);
            for (unsigned char b : bits) { o += static_cast<char>(b); }
            continue;
        }
        if (s.op == 'M') {
            flush();
            if (!withWidth()) { return false; }
            fx dx = s.v[0] - cx, dy = s.v[1] - cy;
            bool ok;
            if (dy == 0) { ok = putT2Num(o, dx); o += static_cast<char>(22); }
            else if (dx == 0) { ok = putT2Num(o, dy); o += static_cast<char>(4); }
            else { ok = putT2Num(o, dx) && putT2Num(o, dy); o += static_cast<char>(21); }
            if (!ok) { why = "move num"; return false; }
            cx = s.v[0]; cy = s.v[1];
            continue;
        }
        if (s.op == 'L') {
            fx dx = s.v[0] - cx, dy = s.v[1] - cy;
            if (dx != 0 && dy != 0) {
                if (chainOp != 5 || chainCount >= 24) { flush(); chainOp = 5; }
                if (!putT2Num(chain, dx) || !putT2Num(chain, dy)) { why = "line num"; return false; }
                ++chainCount;
            } else {
                flush();
                bool ok;
                if (dy == 0) { ok = putT2Num(o, dx); o += static_cast<char>(6); }
                else { ok = putT2Num(o, dy); o += static_cast<char>(7); }
                if (!ok) { why = "line num"; return false; }
            }
            cx = s.v[0]; cy = s.v[1];
            continue;
        }
        if (s.op == 'C') {
            fx d[6] = { s.v[0] - cx, s.v[1] - cy, s.v[2] - s.v[0], s.v[3] - s.v[1], s.v[4] - s.v[2], s.v[5] - s.v[3] };
            if (d[1] == 0 && d[4] == 0) {          // hvcurveto: dx1 dx2 dy2 dy3
                flush();
                if (!putT2Num(o, d[0]) || !putT2Num(o, d[2]) || !putT2Num(o, d[3]) || !putT2Num(o, d[5])) { why = "curve num"; return false; }
                o += static_cast<char>(31);
            } else if (d[0] == 0 && d[5] == 0) {   // vhcurveto: dy1 dx2 dy2 dx3
                flush();
                if (!putT2Num(o, d[1]) || !putT2Num(o, d[2]) || !putT2Num(o, d[3]) || !putT2Num(o, d[4])) { why = "curve num"; return false; }
                o += static_cast<char>(30);
            } else {
                if (chainOp != 8 || chainCount >= 8) { flush(); chainOp = 8; }
                for (fx v : d) { if (!putT2Num(chain, v)) { why = "curve num"; return false; } }
                ++chainCount;
            }
            cx = s.v[4]; cy = s.v[5];
            continue;
        }
    }
    flush();
    if (!withWidth()) { return false; }
    o += static_cast<char>(14);
    g.t2 = o;
    return true;
}

// ------------------------------------------------------- CFF-Schreiber

static void putCard16(std::string& o, unsigned v) { o += static_cast<char>((v >> 8) & 0xFF); o += static_cast<char>(v & 0xFF); }

static std::string makeIndex(std::vector<std::string> const& items) {
    std::string o;
    putCard16(o, static_cast<unsigned>(items.size()));
    if (items.empty()) { return o; }
    size_t total = 1;
    for (auto const& it : items) { total += it.size(); }
    int offSize = total < 0x100 ? 1 : total < 0x10000 ? 2 : total < 0x1000000 ? 3 : 4;
    o += static_cast<char>(offSize);
    size_t off = 1;
    auto putOff = [&](size_t v) { for (int k = offSize - 1; k >= 0; --k) { o += static_cast<char>((v >> (8 * k)) & 0xFF); } };
    putOff(off);
    for (auto const& it : items) { off += it.size(); putOff(off); }
    for (auto const& it : items) { o += it; }
    return o;
}

/// DICT-Ganzzahl. false (statt still auf int32 abzuschneiden), wenn v nicht
/// in int32 passt – z. B. BlueValues-Deltas aus 9-stelligen Tokens.
static bool dictInt(std::string& o, long long v) {
    if (v < INT32_MIN || v > INT32_MAX) { return false; }
    if (v >= -107 && v <= 107) { o += static_cast<char>(v + 139); }
    else if (v >= 108 && v <= 1131) { v -= 108; o += static_cast<char>((v >> 8) + 247); o += static_cast<char>(v & 0xFF); }
    else if (v >= -1131 && v <= -108) { v = -v - 108; o += static_cast<char>((v >> 8) + 251); o += static_cast<char>(v & 0xFF); }
    else if (v >= -32768 && v <= 32767) { o += static_cast<char>(28); o += static_cast<char>((v >> 8) & 0xFF); o += static_cast<char>(v & 0xFF); }
    else { o += static_cast<char>(29); uint32_t u = static_cast<uint32_t>(static_cast<int32_t>(v));
        for (int k = 3; k >= 0; --k) { o += static_cast<char>((u >> (8 * k)) & 0xFF); } }
    return true;
}
static void dictInt5(std::string& o, long long v) {
    o += static_cast<char>(29); uint32_t u = static_cast<uint32_t>(static_cast<int32_t>(v));
    for (int k = 3; k >= 0; --k) { o += static_cast<char>((u >> (8 * k)) & 0xFF); }
}

static bool isIntToken(std::string const& s, long long& v) {
    if (s.empty()) { return false; }
    size_t i = (s[0] == '-' || s[0] == '+') ? 1 : 0;
    if (i >= s.size() || s.size() - i > 9) { return false; }
    for (size_t k = i; k < s.size(); ++k) { if (s[k] < '0' || s[k] > '9') { return false; } }
    v = std::stoll(s);
    return true;
}

// Reelle Zahl exakt aus dem Dezimaltext (Nibble-Kodierung, CFF 1.0 §4).
static bool dictNumToken(std::string& o, std::string const& s) {
    long long iv;
    if (isIntToken(s, iv)) { return dictInt(o, iv); }
    std::vector<int> nib;
    size_t i = 0;
    if (i < s.size() && (s[i] == '+')) { ++i; }
    if (i < s.size() && s[i] == '-') { nib.push_back(0xe); ++i; }
    bool any = false;
    for (; i < s.size(); ++i) {
        char c = s[i];
        if (c >= '0' && c <= '9') { nib.push_back(c - '0'); any = true; }
        else if (c == '.') { nib.push_back(0xa); }
        else if (c == 'e' || c == 'E') {
            if (i + 1 < s.size() && s[i + 1] == '-') { nib.push_back(0xc); ++i; }
            else { if (i + 1 < s.size() && s[i + 1] == '+') { ++i; } nib.push_back(0xb); }
        } else { return false; }
    }
    if (!any) { return false; }
    nib.push_back(0xf);
    if (nib.size() % 2) { nib.push_back(0xf); }
    o += static_cast<char>(30);
    for (size_t k = 0; k < nib.size(); k += 2) { o += static_cast<char>((nib[k] << 4) | nib[k + 1]); }
    return true;
}
static void dictOp(std::string& o, int op) {
    if (op >= 1200) { o += static_cast<char>(12); o += static_cast<char>(op - 1200); }
    else { o += static_cast<char>(op); }
}

struct Strings {
    std::map<std::string, int> std_;
    std::vector<std::string> custom;
    std::map<std::string, int> customIdx;
    Strings() { for (int i = 0; i < 391; ++i) { std_[t1cffStandardStrings[i]] = i; } }
    int sid(std::string const& s) {
        auto it = std_.find(s);
        if (it != std_.end()) { return it->second; }
        auto jt = customIdx.find(s);
        if (jt != customIdx.end()) { return jt->second; }
        int id = 391 + static_cast<int>(custom.size());
        custom.push_back(s); customIdx[s] = id;
        return id;
    }
};

static bool approxEq(std::string const& tok, double v) {
    char* e = nullptr; double d = std::strtod(tok.c_str(), &e);
    return e && *e == 0 && d == v;
}

struct Built {
    std::string cff;
    std::vector<int> order;     // GID → Index in glyphs
};

/// Wörtlicher Text des PostScript-Operators (12 21): "/k v def" je Eintrag.
static std::string psDefsText(Font const& f) {
    std::string t;
    for (auto const& kv : f.psDefs) {
        if (!t.empty()) { t += ' '; }
        t += "/" + kv.first + " " + kv.second + " def";
    }
    return t;
}

static bool buildCFF(Font const& f, std::vector<Glyph>& glyphs, Built& out, Limits const& lim,
                     bool& exhausted, std::string& why) {
    // GID-Reihenfolge: .notdef, kodierte Glyphen nach kleinstem Code, Rest.
    std::map<std::string, int> byName;
    for (size_t i = 0; i < glyphs.size(); ++i) { byName[glyphs[i].name] = static_cast<int>(i); }
    std::vector<int> order;
    std::vector<char> used(glyphs.size(), 0);
    order.push_back(byName[".notdef"]); used[static_cast<size_t>(order[0])] = 1;
    std::vector<std::pair<int, int>> codeGlyph;      // (code, glyph) – Primärcodes
    std::vector<std::pair<int, int>> supplements;    // (code, glyph)
    if (!f.standardEncoding) {
        // Code 0 nie als Primärcode: Format-0-Leser wie fontTools werten
        // ihn als „unkodiert"; als Supplement lesen ihn alle (CMSY: minus).
        for (int c = 0; c < 256; ++c) {
            std::string const& n = f.encoding[static_cast<size_t>(c)];
            if (n.empty()) { continue; }
            auto it = byName.find(n);
            if (it == byName.end() || n == ".notdef") { continue; }
            if (c == 0) { supplements.emplace_back(c, it->second); continue; }
            if (!used[static_cast<size_t>(it->second)]) {
                used[static_cast<size_t>(it->second)] = 1;
                order.push_back(it->second);
                codeGlyph.emplace_back(c, it->second);
            } else {
                supplements.emplace_back(c, it->second);
            }
        }
        if (codeGlyph.size() > 255) { why = "encoding > 255"; return false; }
    }
    for (size_t i = 0; i < glyphs.size(); ++i) { if (!used[i]) { order.push_back(static_cast<int>(i)); } }
    if (order.size() > 65535) { why = "too many glyphs"; return false; }

    // Breiten: default = häufigste, nominal = default.
    std::map<fx, int> freq;
    for (auto const& g : glyphs) { ++freq[g.width]; }
    fx defaultW = 0; int best = -1;
    for (auto const& kv : freq) { if (kv.second > best) { best = kv.second; defaultW = kv.first; } }
    if (defaultW % ONE) { defaultW = 0; }
    fx nominalW = defaultW;
    for (auto& g : glyphs) { if (!encodeGlyph(g, defaultW, nominalW, why)) { return false; } }

    Strings strings;
    // Top DICT (ohne Offsets) – Strings zuerst, damit SIDs feststehen.
    std::string topHead;
    static char const* const infoKeys[] = { "version", "Notice", "FullName", "FamilyName", "Weight" };
    for (int k = 0; k < 5; ++k) {
        auto it = f.info.find(infoKeys[k]);
        if (it != f.info.end()) { dictInt(topHead, strings.sid(it->second)); dictOp(topHead, k); }
    }
    {
        auto it = f.info.find("Copyright");
        if (it != f.info.end()) { dictInt(topHead, strings.sid(it->second)); dictOp(topHead, 1200); }
    }
    if (f.isFixedPitch == 1) { dictInt(topHead, 1); dictOp(topHead, 1201); }
    if (f.uniqueID >= 0) { if (!dictInt(topHead, f.uniqueID)) { why = "UniqueID"; return false; } dictOp(topHead, 13); }
    if (!f.xuid.empty()) {
        for (long long v : f.xuid) { if (!dictInt(topHead, v)) { why = "XUID"; return false; } }
        dictOp(topHead, 14);
    }
    // FSType und weitere Metadaten ohne CFF-Operator: PostScript (12 21).
    std::string psText = psDefsText(f);
    if (!psText.empty()) { dictInt(topHead, strings.sid(psText)); dictOp(topHead, 1221); }
    {
        auto it = f.infoNum.find("ItalicAngle");
        if (it != f.infoNum.end() && !approxEq(it->second, 0)) { if (!dictNumToken(topHead, it->second)) { why = "ItalicAngle"; return false; } dictOp(topHead, 1202); }
        it = f.infoNum.find("UnderlinePosition");
        if (it != f.infoNum.end() && !approxEq(it->second, -100)) { if (!dictNumToken(topHead, it->second)) { why = "UnderlinePosition"; return false; } dictOp(topHead, 1203); }
        it = f.infoNum.find("UnderlineThickness");
        if (it != f.infoNum.end() && !approxEq(it->second, 50)) { if (!dictNumToken(topHead, it->second)) { why = "UnderlineThickness"; return false; } dictOp(topHead, 1204); }
    }
    if (!f.fontMatrix.empty()) {
        static double const def[6] = { 0.001, 0, 0, 0.001, 0, 0 };
        bool isDefault = true;
        for (int k = 0; k < 6; ++k) { if (!approxEq(f.fontMatrix[static_cast<size_t>(k)], def[k])) { isDefault = false; } }
        if (!isDefault) {
            for (auto const& tkn : f.fontMatrix) { if (!dictNumToken(topHead, tkn)) { why = "FontMatrix num"; return false; } }
            dictOp(topHead, 1207);
        }
    }
    {
        bool allZero = true;
        for (auto const& tkn : f.fontBBox) { if (!approxEq(tkn, 0)) { allZero = false; } }
        if (!allZero) {
            for (auto const& tkn : f.fontBBox) { if (!dictNumToken(topHead, tkn)) { why = "FontBBox num"; return false; } }
            dictOp(topHead, 5);
        }
    }

    // charset (Format 0)
    std::string charset;
    charset += static_cast<char>(0);
    for (size_t k = 1; k < order.size(); ++k) {
        putCard16(charset, static_cast<unsigned>(strings.sid(glyphs[static_cast<size_t>(order[k])].name)));
    }
    // Encoding
    std::string encoding;
    if (!f.standardEncoding) {
        std::map<int, int> gidOf;
        for (size_t k = 0; k < order.size(); ++k) { gidOf[order[k]] = static_cast<int>(k); }
        encoding += static_cast<char>(supplements.empty() ? 0 : 0x80);
        encoding += static_cast<char>(codeGlyph.size());
        for (size_t k = 0; k < codeGlyph.size(); ++k) {
            if (gidOf[codeGlyph[k].second] != static_cast<int>(k) + 1) { why = "encoding order"; return false; }
            encoding += static_cast<char>(codeGlyph[k].first);
        }
        if (!supplements.empty()) {
            if (supplements.size() > 255) { why = "supplements"; return false; }
            encoding += static_cast<char>(supplements.size());
            for (auto const& sp : supplements) {
                encoding += static_cast<char>(sp.first);
                putCard16(encoding, static_cast<unsigned>(strings.sid(glyphs[static_cast<size_t>(sp.second)].name)));
            }
        }
    }
    // Private DICT
    std::string priv;
    static char const* const deltaKeys[] = { "BlueValues", "OtherBlues", "FamilyBlues", "FamilyOtherBlues" };
    static int const deltaOps[] = { 6, 7, 8, 9 };
    auto putDelta = [&](std::vector<std::string> const& vals, int op) -> bool {
        if (vals.empty()) { return true; }
        long long prev = 0;
        for (auto const& tkn : vals) {
            long long v; if (!isIntToken(tkn, v)) { return false; }
            if (!dictInt(priv, v - prev)) { return false; }
            prev = v;
        }
        dictOp(priv, op);
        return true;
    };
    for (int k = 0; k < 4; ++k) {
        auto it = f.privArrays.find(deltaKeys[k]);
        if (it != f.privArrays.end() && !putDelta(it->second, deltaOps[k])) { why = "blue values"; return false; }
    }
    {
        auto it = f.privNums.find("BlueScale");
        if (it != f.privNums.end() && !approxEq(it->second, 0.039625)) { if (!dictNumToken(priv, it->second)) { why = "BlueScale"; return false; } dictOp(priv, 1209); }
        it = f.privNums.find("BlueShift");
        if (it != f.privNums.end() && !approxEq(it->second, 7)) { if (!dictNumToken(priv, it->second)) { why = "BlueShift"; return false; } dictOp(priv, 1210); }
        it = f.privNums.find("BlueFuzz");
        if (it != f.privNums.end() && !approxEq(it->second, 1)) { if (!dictNumToken(priv, it->second)) { why = "BlueFuzz"; return false; } dictOp(priv, 1211); }
    }
    {
        auto it = f.privArrays.find("StdHW");
        if (it != f.privArrays.end() && it->second.size() > 1) { why = "StdHW size"; return false; }
        if (it != f.privArrays.end() && !it->second.empty()) { if (!dictNumToken(priv, it->second[0])) { why = "StdHW"; return false; } dictOp(priv, 10); }
        it = f.privArrays.find("StdVW");
        if (it != f.privArrays.end() && it->second.size() > 1) { why = "StdVW size"; return false; }
        if (it != f.privArrays.end() && !it->second.empty()) { if (!dictNumToken(priv, it->second[0])) { why = "StdVW"; return false; } dictOp(priv, 11); }
        it = f.privArrays.find("StemSnapH");
        if (it != f.privArrays.end() && !putDelta(it->second, 1212)) { why = "StemSnapH"; return false; }
        it = f.privArrays.find("StemSnapV");
        if (it != f.privArrays.end() && !putDelta(it->second, 1213)) { why = "StemSnapV"; return false; }
    }
    if (f.forceBold == 1) { dictInt(priv, 1); dictOp(priv, 1214); }
    {
        auto it = f.privNums.find("LanguageGroup");
        if (it != f.privNums.end() && !approxEq(it->second, 0)) { if (!dictNumToken(priv, it->second)) { why = "LanguageGroup"; return false; } dictOp(priv, 1217); }
        it = f.privNums.find("ExpansionFactor");
        if (it != f.privNums.end() && !approxEq(it->second, 0.06)) { if (!dictNumToken(priv, it->second)) { why = "ExpansionFactor"; return false; } dictOp(priv, 1218); }
    }
    if (defaultW != 0) { if (!dictInt(priv, defaultW / ONE)) { why = "defaultWidthX"; return false; } dictOp(priv, 20); }
    if (nominalW != 0) { if (!dictInt(priv, nominalW / ONE)) { why = "nominalWidthX"; return false; } dictOp(priv, 21); }

    std::vector<std::string> charstrings;
    for (int gi : order) { charstrings.push_back(glyphs[static_cast<size_t>(gi)].t2); }

    // SIDs sind Card16: mehr Strings würden in charset/Supplements still abgeschnitten.
    if (391 + strings.custom.size() > 65535) { why = "too many strings"; return false; }
    std::string header = std::string("\x01\x00\x04\x04", 4);
    std::string nameIndex = makeIndex({ f.fontName });
    std::string stringIndex = makeIndex(strings.custom);
    std::string gsubrIndex = makeIndex({});
    std::string csIndex = makeIndex(charstrings);

    // Top DICT mit festen 5-Byte-Offsets: Größe steht vorab fest.
    auto topWith = [&](long long charsetOff, long long encOff, long long csOff, long long privOff) {
        std::string t = topHead;
        dictInt5(t, charsetOff); dictOp(t, 15);
        if (!f.standardEncoding) { dictInt5(t, encOff); dictOp(t, 16); }
        dictInt5(t, csOff); dictOp(t, 17);
        dictInt5(t, static_cast<long long>(priv.size())); dictInt5(t, privOff); dictOp(t, 18);
        return t;
    };
    std::string topProbe = makeIndex({ topWith(0, 0, 0, 0) });
    size_t base = header.size() + nameIndex.size() + topProbe.size() + stringIndex.size() + gsubrIndex.size();
    size_t encOff = base;
    size_t charsetOff = encOff + encoding.size();
    size_t csOff = charsetOff + charset.size();
    size_t privOff = csOff + csIndex.size();
    std::string topIndex = makeIndex({ topWith(static_cast<long long>(charsetOff), static_cast<long long>(encOff),
                                               static_cast<long long>(csOff), static_cast<long long>(privOff)) });
    if (topIndex.size() != topProbe.size()) { why = "top size"; return false; }
    size_t total = header.size() + nameIndex.size() + topIndex.size() + stringIndex.size() + gsubrIndex.size()
        + encoding.size() + charset.size() + csIndex.size() + priv.size();
    if (total > lim.cffBytes) { why = "budget: cff bytes"; exhausted = true; return false; }
    out.cff = header + nameIndex + topIndex + stringIndex + gsubrIndex + encoding + charset + csIndex + priv;
    out.order = order;
    return true;
}

// ------------------------------------------------------- Rücklesen + Vergleich

struct Reader {
    std::string const& d;
    std::string& why;
    Reader(std::string const& data, std::string& w) : d(data), why(w) {}
    bool card(size_t p, int n, size_t& v) {
        if (p + static_cast<size_t>(n) > d.size()) { why = "read oob"; return false; }
        v = 0; for (int k = 0; k < n; ++k) { v = (v << 8) | static_cast<unsigned char>(d[p + static_cast<size_t>(k)]); }
        return true;
    }
    bool index(size_t p, std::vector<std::string>& items, size_t& endPos) {
        size_t count; if (!card(p, 2, count)) { return false; }
        if (count == 0) { endPos = p + 2; return true; }
        size_t offSize; if (!card(p + 2, 1, offSize) || offSize < 1 || offSize > 4) { why = "offSize"; return false; }
        size_t offBase = p + 3, dataBase = offBase + (count + 1) * offSize - 1;
        size_t prev; if (!card(offBase, static_cast<int>(offSize), prev) || prev != 1) { why = "first off"; return false; }
        for (size_t k = 1; k <= count; ++k) {
            size_t cur; if (!card(offBase + k * offSize, static_cast<int>(offSize), cur) || cur < prev) { why = "off order"; return false; }
            if (dataBase + cur > d.size()) { why = "index oob"; return false; }
            items.push_back(d.substr(dataBase + prev, cur - prev));
            prev = cur;
        }
        endPos = dataBase + prev;
        return true;
    }
};

// DICT parsen: op → Operanden (als double; Offsets sind ganzzahlig).
static bool parseDict(std::string const& s, std::map<int, std::vector<double>>& out, std::string& why) {
    std::vector<double> ops;
    size_t i = 0;
    while (i < s.size()) {
        unsigned char b = static_cast<unsigned char>(s[i++]);
        if (b <= 21) {
            int op = b;
            if (b == 12) { if (i >= s.size()) { why = "dict esc"; return false; } op = 1200 + static_cast<unsigned char>(s[i++]); }
            out[op] = ops; ops.clear(); continue;
        }
        if (b == 28) { if (i + 2 > s.size()) { return false; } ops.push_back(static_cast<int16_t>((static_cast<unsigned char>(s[i]) << 8) | static_cast<unsigned char>(s[i + 1]))); i += 2; continue; }
        if (b == 29) { if (i + 4 > s.size()) { return false; }
            uint32_t u = (static_cast<uint32_t>(static_cast<unsigned char>(s[i])) << 24) | (static_cast<uint32_t>(static_cast<unsigned char>(s[i + 1])) << 16)
                | (static_cast<uint32_t>(static_cast<unsigned char>(s[i + 2])) << 8) | static_cast<unsigned char>(s[i + 3]);
            ops.push_back(static_cast<int32_t>(u)); i += 4; continue; }
        if (b == 30) {
            std::string txt;
            bool done = false;
            while (i < s.size() && !done) {
                unsigned char byte = static_cast<unsigned char>(s[i++]);
                for (int h = 0; h < 2 && !done; ++h) {
                    int nb = h == 0 ? byte >> 4 : byte & 0xF;
                    if (nb <= 9) { txt += static_cast<char>('0' + nb); }
                    else if (nb == 0xa) { txt += '.'; } else if (nb == 0xb) { txt += 'E'; }
                    else if (nb == 0xc) { txt += "E-"; } else if (nb == 0xe) { txt += '-'; }
                    else if (nb == 0xf) { done = true; } else { why = "real nibble"; return false; }
                }
            }
            ops.push_back(std::strtod(txt.c_str(), nullptr)); continue;
        }
        if (b >= 32 && b <= 246) { ops.push_back(static_cast<int>(b) - 139); continue; }
        if (b >= 247 && b <= 250) { if (i >= s.size()) { return false; } ops.push_back((static_cast<int>(b) - 247) * 256 + static_cast<unsigned char>(s[i++]) + 108); continue; }
        if (b >= 251 && b <= 254) { if (i >= s.size()) { return false; } ops.push_back(-(static_cast<int>(b) - 251) * 256 - static_cast<unsigned char>(s[i++]) - 108); continue; }
        why = "dict byte"; return false;
    }
    return true;
}

// Unabhängiger Type2-Interpreter für die verwendete Operatormenge.
// Überlauf: jeder Operand ≤ 2^47 (int16·2^16 bzw. int32), Akkumulation über
// höchstens Limits::units Segmente (≤ 2^21 in der Voreinstellung) bleibt < 2^63.
static bool decodeT2(std::string const& cs, fx defaultW, fx nominalW, Glyph& g, Budget& budget, std::string& why) {
    std::vector<fx> st;
    fx x = 0, y = 0;
    bool widthDone = false;
    size_t nh = 0, nv = 0;
    std::vector<Stem> hs, vs;
    bool sawMask = false;
    g.width = defaultW;
    auto takeWidth = [&](size_t expectEvenOrN, bool evenRule) {
        if (widthDone) { return; }
        widthDone = true;
        bool extra = evenRule ? (st.size() % 2 == 1) : (st.size() > expectEvenOrN);
        if (extra) { g.width = nominalW + st.front(); st.erase(st.begin()); }
    };
    size_t i = 0;
    while (i < cs.size()) {
        if (!budget.step(1, why)) { return false; }
        if (st.size() > 48) { why = "t2 stack"; return false; }
        if (g.segs.size() > budget.lim.units) { why = "budget: units"; budget.exhausted = true; return false; }
        unsigned char b = static_cast<unsigned char>(cs[i++]);
        if (b == 28) { if (i + 2 > cs.size()) { why = "t2 num"; return false; }
            st.push_back(static_cast<fx>(static_cast<int16_t>((static_cast<unsigned char>(cs[i]) << 8) | static_cast<unsigned char>(cs[i + 1]))) * ONE); i += 2; continue; }
        if (b == 255) { if (i + 4 > cs.size()) { why = "t2 fixed"; return false; }
            uint32_t u = (static_cast<uint32_t>(static_cast<unsigned char>(cs[i])) << 24) | (static_cast<uint32_t>(static_cast<unsigned char>(cs[i + 1])) << 16)
                | (static_cast<uint32_t>(static_cast<unsigned char>(cs[i + 2])) << 8) | static_cast<unsigned char>(cs[i + 3]);
            st.push_back(static_cast<int32_t>(u)); i += 4; continue; }
        if (b >= 32 && b <= 246) { st.push_back(static_cast<fx>(static_cast<int>(b) - 139) * ONE); continue; }
        if (b >= 247 && b <= 250) { if (i >= cs.size()) { return false; } st.push_back(static_cast<fx>((static_cast<int>(b) - 247) * 256 + static_cast<unsigned char>(cs[i++]) + 108) * ONE); continue; }
        if (b >= 251 && b <= 254) { if (i >= cs.size()) { return false; } st.push_back(static_cast<fx>(-(static_cast<int>(b) - 251) * 256 - static_cast<unsigned char>(cs[i++]) - 108) * ONE); continue; }
        switch (b) {
        case 1: case 18: case 3: case 23: {
            takeWidth(0, true);
            if (st.size() % 2) { why = "stem args"; return false; }
            fx prev = 0;
            for (size_t k = 0; k < st.size(); k += 2) {
                Stem s{ prev + st[k], st[k + 1] };
                prev = s.pos + s.width;
                if (b == 1 || b == 18) { hs.push_back(s); } else { vs.push_back(s); }
            }
            st.clear();
            nh = hs.size(); nv = vs.size();
            break; }
        case 19: {
            // implizite vstemhm-Argumente
            if (!st.empty()) {
                takeWidth(0, true);
                fx prev = 0;
                for (size_t k = 0; k + 1 < st.size(); k += 2) { Stem s{ prev + st[k], st[k + 1] }; prev = s.pos + s.width; vs.push_back(s); }
                st.clear(); nv = vs.size();
            } else { takeWidth(0, true); }
            size_t nbytes = (nh + nv + 7) / 8;
            if (i + nbytes > cs.size()) { why = "mask oob"; return false; }
            std::vector<Stem> hset, vset;
            for (size_t k = 0; k < nh + nv; ++k) {
                bool on = (static_cast<unsigned char>(cs[i + k / 8]) & (0x80 >> (k % 8))) != 0;
                if (on) { if (k < nh) { hset.push_back(hs[k]); } else { vset.push_back(vs[k - nh]); } }
            }
            i += nbytes;
            g.hsets.push_back(hset); g.vsets.push_back(vset);
            g.segs.push_back({ 'H', {0,0,0,0,0,0}, static_cast<int>(g.hsets.size()) - 1 });
            sawMask = true;
            break; }
        case 21: takeWidth(2, false); if (st.size() != 2) { why = "rmoveto"; return false; }
            x += st[0]; y += st[1]; g.segs.push_back({ 'M', {x, y, 0,0,0,0}, 0 }); st.clear(); break;
        case 22: takeWidth(1, false); if (st.size() != 1) { why = "hmoveto"; return false; }
            x += st[0]; g.segs.push_back({ 'M', {x, y, 0,0,0,0}, 0 }); st.clear(); break;
        case 4: takeWidth(1, false); if (st.size() != 1) { why = "vmoveto"; return false; }
            y += st[0]; g.segs.push_back({ 'M', {x, y, 0,0,0,0}, 0 }); st.clear(); break;
        case 5: if (st.empty() || st.size() % 2) { why = "rlineto"; return false; }
            for (size_t k = 0; k < st.size(); k += 2) { x += st[k]; y += st[k + 1]; g.segs.push_back({ 'L', {x, y, 0,0,0,0}, 0 }); }
            st.clear(); break;
        case 6: case 7: {
            if (st.empty()) { why = "hvlineto"; return false; }
            bool horiz = b == 6;
            for (fx v : st) { if (horiz) { x += v; } else { y += v; } g.segs.push_back({ 'L', {x, y, 0,0,0,0}, 0 }); horiz = !horiz; }
            st.clear(); break; }
        case 8: if (st.empty() || st.size() % 6) { why = "rrcurveto"; return false; }
            for (size_t k = 0; k < st.size(); k += 6) {
                fx x1 = x + st[k], y1 = y + st[k + 1], x2 = x1 + st[k + 2], y2 = y1 + st[k + 3], x3 = x2 + st[k + 4], y3 = y2 + st[k + 5];
                g.segs.push_back({ 'C', {x1, y1, x2, y2, x3, y3}, 0 }); x = x3; y = y3;
            }
            st.clear(); break;
        case 30: case 31: {
            if (st.size() != 4) { why = "hv/vhcurveto form"; return false; }
            fx x1, y1, x2, y2, x3, y3;
            if (b == 31) { x1 = x + st[0]; y1 = y; x2 = x1 + st[1]; y2 = y1 + st[2]; x3 = x2; y3 = y2 + st[3]; }
            else { x1 = x; y1 = y + st[0]; x2 = x1 + st[1]; y2 = y1 + st[2]; x3 = x2 + st[3]; y3 = y2; }
            g.segs.push_back({ 'C', {x1, y1, x2, y2, x3, y3}, 0 }); x = x3; y = y3;
            st.clear(); break; }
        case 14:
            takeWidth(0, false);
            if (!st.empty()) { why = "endchar args"; return false; }
            if (!sawMask) {
                if (!hs.empty() || !vs.empty()) { g.hsets.push_back(hs); g.vsets.push_back(vs); }
            }
            if (i != cs.size()) { why = "data after endchar"; return false; }
            return true;
        default:
            why = "t2 op " + std::to_string(b); return false;
        }
    }
    why = "no endchar";
    return false;
}

static void normalizeSets(Glyph& g) {
    for (auto& s : g.hsets) { std::sort(s.begin(), s.end()); s.erase(std::unique(s.begin(), s.end()), s.end()); }
    for (auto& s : g.vsets) { std::sort(s.begin(), s.end()); s.erase(std::unique(s.begin(), s.end()), s.end()); }
}

static bool sameGlyph(Glyph a, Glyph b, std::string& why) {
    if (a.width != b.width) { why = "width " + a.name; return false; }
    normalizeSets(a); normalizeSets(b);
    // Ein einzelner Satz ohne Replacement: Masken-Marker sind nur Form.
    auto hasMarker = [](Glyph const& g) { for (auto const& s : g.segs) { if (s.op == 'H') { return true; } } return false; };
    Unions ua0 = unionsOf(a);
    bool aMask = a.hsets.size() > 1 && !(ua0.h.empty() && ua0.v.empty());
    bool bMask = hasMarker(b);
    if (aMask != bMask) { why = "mask use " + a.name; return false; }
    if (!aMask) {
        Unions ua = unionsOf(a), ub = unionsOf(b);
        if (!(ua.h == ub.h) || !(ua.v == ub.v)) { why = "stems " + a.name; return false; }
        auto strip = [](std::vector<Seg>& v) { v.erase(std::remove_if(v.begin(), v.end(), [](Seg const& s) { return s.op == 'H'; }), v.end()); };
        strip(a.segs); strip(b.segs);
    } else {
        if (a.hsets.size() != b.hsets.size()) { why = "set count " + a.name; return false; }
        for (size_t k = 0; k < a.hsets.size(); ++k) {
            if (!(a.hsets[k] == b.hsets[k]) || !(a.vsets[k] == b.vsets[k])) { why = "set " + a.name; return false; }
        }
    }
    if (a.segs.size() != b.segs.size()) { why = "seg count " + a.name; return false; }
    for (size_t k = 0; k < a.segs.size(); ++k) {
        Seg const& p = a.segs[k]; Seg const& q = b.segs[k];
        if (p.op != q.op) { why = "seg op " + a.name; return false; }
        if (p.op == 'H') { if (p.mask != q.mask) { why = "mask idx " + a.name; return false; } continue; }
        int n = p.op == 'C' ? 6 : 2;
        for (int j = 0; j < n; ++j) { if (p.v[j] != q.v[j]) { why = "coord " + a.name; return false; } }
    }
    return true;
}

static bool checkDicts(Font const& f, std::map<int, std::vector<double>> const& top,
                       std::map<int, std::vector<double>> const& pd,
                       std::vector<std::string> const& strs, std::string& why) {
    typedef std::map<int, std::vector<double>> Dict;
    auto num = [](std::string const& t) { return std::strtod(t.c_str(), nullptr); };
    auto nums = [&](std::vector<std::string> const& v) { std::vector<double> o; for (auto const& t : v) { o.push_back(num(t)); } return o; };
    // want leer = Quelle hat den Wert nicht; def = CFF-Standardwert (Operator darf fehlen).
    auto expect = [&](Dict const& d, int op, std::vector<double> const& want, std::vector<double> const& def) -> bool {
        auto it = d.find(op);
        if (it == d.end()) {
            if (want.empty() || want == def) { return true; }
            why = "missing op " + std::to_string(op); return false;
        }
        if (it->second != want) { why = "value op " + std::to_string(op); return false; }
        return true;
    };
    auto expectDelta = [&](Dict const& d, int op, char const* key) -> bool {
        auto src = f.privArrays.find(key);
        auto it = d.find(op);
        if (src == f.privArrays.end() || src->second.empty()) {
            if (it != d.end()) { why = std::string("unexpected ") + key; return false; }
            return true;
        }
        if (it == d.end() || it->second.size() != src->second.size()) { why = std::string("delta ") + key; return false; }
        double acc = 0;
        for (size_t k = 0; k < it->second.size(); ++k) {
            acc += it->second[k];
            if (acc != num(src->second[k])) { why = std::string("delta ") + key; return false; }
        }
        return true;
    };
    auto expectSid = [&](int op, std::string const* want) -> bool {
        auto it = top.find(op);
        if (!want) { if (it != top.end()) { why = "unexpected string op " + std::to_string(op); return false; } return true; }
        if (it == top.end() || it->second.size() != 1) { why = "missing string op " + std::to_string(op); return false; }
        double sv = it->second[0];
        if (!(sv >= 0 && sv < 65536) || sv != std::floor(sv)) { why = "sid"; return false; }
        size_t sid = static_cast<size_t>(sv);
        std::string got;
        if (sid < 391) { got = t1cffStandardStrings[sid]; }
        else if (sid - 391 < strs.size()) { got = strs[sid - 391]; }
        else { why = "sid oob"; return false; }
        if (got != *want) { why = "string op " + std::to_string(op); return false; }
        return true;
    };
    static int const topAllowed[] = { 0, 1, 2, 3, 4, 5, 13, 14, 15, 16, 17, 18, 1200, 1201, 1202, 1203, 1204, 1207, 1221 };
    static int const privAllowed[] = { 6, 7, 8, 9, 10, 11, 20, 21, 1209, 1210, 1211, 1212, 1213, 1214, 1217, 1218 };
    for (auto const& kv : top) {
        if (std::find(std::begin(topAllowed), std::end(topAllowed), kv.first) == std::end(topAllowed)) { why = "top op " + std::to_string(kv.first); return false; }
    }
    for (auto const& kv : pd) {
        if (std::find(std::begin(privAllowed), std::end(privAllowed), kv.first) == std::end(privAllowed)) { why = "private op " + std::to_string(kv.first); return false; }
    }
    static char const* const infoKeys[] = { "version", "Notice", "FullName", "FamilyName", "Weight" };
    for (int k = 0; k < 5; ++k) {
        auto it = f.info.find(infoKeys[k]);
        if (!expectSid(k, it == f.info.end() ? nullptr : &it->second)) { return false; }
    }
    { auto it = f.info.find("Copyright"); if (!expectSid(1200, it == f.info.end() ? nullptr : &it->second)) { return false; } }
    { std::string ps = psDefsText(f); if (!expectSid(1221, ps.empty() ? nullptr : &ps)) { return false; } }
    if (!expect(top, 1201, f.isFixedPitch == 1 ? std::vector<double>{ 1 } : std::vector<double>{}, { 0 })) { return false; }
    auto infoNum = [&](char const* key) { auto it = f.infoNum.find(key); return it == f.infoNum.end() ? std::vector<double>{} : std::vector<double>{ num(it->second) }; };
    if (!expect(top, 1202, infoNum("ItalicAngle"), { 0 })) { return false; }
    if (!expect(top, 1203, infoNum("UnderlinePosition"), { -100 })) { return false; }
    if (!expect(top, 1204, infoNum("UnderlineThickness"), { 50 })) { return false; }
    if (!expect(top, 1207, nums(f.fontMatrix), { 0.001, 0, 0, 0.001, 0, 0 })) { return false; }
    if (!expect(top, 5, nums(f.fontBBox), { 0, 0, 0, 0 })) { return false; }
    if (!expect(top, 13, f.uniqueID >= 0 ? std::vector<double>{ static_cast<double>(f.uniqueID) } : std::vector<double>{}, {})) { return false; }
    { std::vector<double> xs; for (long long v : f.xuid) { xs.push_back(static_cast<double>(v)); } if (!expect(top, 14, xs, {})) { return false; } }
    if (!expectDelta(pd, 6, "BlueValues") || !expectDelta(pd, 7, "OtherBlues") || !expectDelta(pd, 8, "FamilyBlues")
        || !expectDelta(pd, 9, "FamilyOtherBlues") || !expectDelta(pd, 1212, "StemSnapH") || !expectDelta(pd, 1213, "StemSnapV")) { return false; }
    auto privNum = [&](char const* key) { auto it = f.privNums.find(key); return it == f.privNums.end() ? std::vector<double>{} : std::vector<double>{ num(it->second) }; };
    auto privFirst = [&](char const* key) { auto it = f.privArrays.find(key); return it == f.privArrays.end() || it->second.empty() ? std::vector<double>{} : std::vector<double>{ num(it->second[0]) }; };
    if (!expect(pd, 1209, privNum("BlueScale"), { 0.039625 })) { return false; }
    if (!expect(pd, 1210, privNum("BlueShift"), { 7 })) { return false; }
    if (!expect(pd, 1211, privNum("BlueFuzz"), { 1 })) { return false; }
    if (!expect(pd, 10, privFirst("StdHW"), {})) { return false; }
    if (!expect(pd, 11, privFirst("StdVW"), {})) { return false; }
    if (!expect(pd, 1214, f.forceBold == 1 ? std::vector<double>{ 1 } : std::vector<double>{}, { 0 })) { return false; }
    if (!expect(pd, 1217, privNum("LanguageGroup"), { 0 })) { return false; }
    if (!expect(pd, 1218, privNum("ExpansionFactor"), { 0.06 })) { return false; }
    return true;
}

static bool verify(Font const& f, std::vector<Glyph> const& glyphs, std::string const& cff,
                   Budget& budget, std::string& why) {
    Reader r(cff, why);
    if (cff.size() < 4 || cff[0] != 1) { why = "header"; return false; }
    size_t p = static_cast<unsigned char>(cff[2]);
    std::vector<std::string> names, tops, strs, gsubrs, css;
    if (!r.index(p, names, p) || !r.index(p, tops, p) || !r.index(p, strs, p) || !r.index(p, gsubrs, p)) { return false; }
    if (names.size() != 1 || names[0] != f.fontName || tops.size() != 1 || !gsubrs.empty()) { why = "indexes"; return false; }
    std::map<int, std::vector<double>> top;
    if (!parseDict(tops[0], top, why)) { return false; }
    if (!top.count(17) || !top.count(15) || !top.count(18) || top[18].size() != 2) { why = "top keys"; return false; }
    if (top.count(1206) && top[1206].size() == 1 && top[1206][0] != 2) { why = "charstring type"; return false; }
    auto sidName = [&](size_t sid, std::string& out) -> bool {
        if (sid < 391) { out = t1cffStandardStrings[sid]; return true; }
        if (sid - 391 >= strs.size()) { why = "sid oob"; return false; }
        out = strs[sid - 391]; return true;
    };
    // Offsets aus doubles nur nach Bereichsprüfung casten (negativ/NaN → UB).
    auto offOf = [&](double v, size_t& out) -> bool {
        if (!(v >= 0 && v <= static_cast<double>(cff.size())) || v != std::floor(v)) { why = "offset"; return false; }
        out = static_cast<size_t>(v); return true;
    };
    size_t csEnd, csOff, cp;
    if (!offOf(top[17][0], csOff) || !offOf(top[15][0], cp)) { return false; }
    if (!r.index(csOff, css, csEnd)) { return false; }
    size_t nGlyphs = css.size();
    if (nGlyphs != glyphs.size()) { why = "glyph count"; return false; }
    std::vector<std::string> gidName(nGlyphs);
    gidName[0] = ".notdef";
    size_t fmt; if (!r.card(cp, 1, fmt) || fmt != 0) { why = "charset fmt"; return false; }
    for (size_t k = 1; k < nGlyphs; ++k) {
        size_t sid; if (!r.card(cp + 1 + 2 * (k - 1), 2, sid) || !sidName(sid, gidName[k])) { return false; }
    }
    std::map<int, std::string> codeName;   // CFF-Kodierung
    if (top.count(16) && top[16].size() == 1 && top[16][0] != 0) {
        size_t ep; if (!offOf(top[16][0], ep)) { return false; }
        size_t efmt, n; if (!r.card(ep, 1, efmt) || !r.card(ep + 1, 1, n)) { return false; }
        if ((efmt & 0x7F) != 0) { why = "enc fmt"; return false; }
        for (size_t k = 0; k < n; ++k) {
            size_t code; if (!r.card(ep + 2 + k, 1, code)) { return false; }
            if (k + 1 >= nGlyphs || code == 0) { why = "enc gid/code0"; return false; }
            codeName[static_cast<int>(code)] = gidName[k + 1];
        }
        if (efmt & 0x80) {
            size_t sp = ep + 2 + n, ns; if (!r.card(sp, 1, ns)) { return false; }
            for (size_t k = 0; k < ns; ++k) {
                size_t code, sid; std::string nm;
                if (!r.card(sp + 1 + 3 * k, 1, code) || !r.card(sp + 2 + 3 * k, 2, sid) || !sidName(sid, nm)) { return false; }
                codeName[static_cast<int>(code)] = nm;
            }
        }
    } else {
        if (top.count(16) && !(top[16].size() == 1 && top[16][0] == 0)) { why = "enc form"; return false; }
        for (int c = 0; c < 256; ++c) { if (*t1cffStandardEncoding[c] && std::string(t1cffStandardEncoding[c]) != ".notdef") { codeName[c] = t1cffStandardEncoding[c]; } }
    }
    std::set<std::string> present(gidName.begin(), gidName.end());
    if (present.size() != nGlyphs) { why = "duplicate names"; return false; }
    // Erwartete Kodierung aus Type1 (nur vorhandene Glyphen zählen).
    for (int c = 0; c < 256; ++c) {
        std::string want = f.standardEncoding ? std::string(t1cffStandardEncoding[c]) : f.encoding[static_cast<size_t>(c)];
        if (want == ".notdef") { want.clear(); }
        if (!want.empty() && !present.count(want)) { want.clear(); }
        std::string got;
        auto it = codeName.find(c);
        if (it != codeName.end() && present.count(it->second)) { got = it->second; }
        if (got == ".notdef") { got.clear(); }
        if (want != got) { why = "encoding code " + std::to_string(c); return false; }
    }
    // Private
    size_t privSize, privOff;
    if (!offOf(top[18][0], privSize) || !offOf(top[18][1], privOff)) { return false; }
    if (privOff + privSize > cff.size()) { why = "private oob"; return false; }
    std::map<int, std::vector<double>> pd;
    if (!parseDict(cff.substr(privOff, privSize), pd, why)) { return false; }
    if (pd.count(19)) { why = "unexpected subrs"; return false; }
    if (pd.count(20) && pd[20].size() != 1) { why = "defaultWidthX"; return false; }
    if (pd.count(21) && pd[21].size() != 1) { why = "nominalWidthX"; return false; }
    // Top-/Private-DICT gegen die Type1-Quelle: jeder geschriebene Wert muss
    // zurückgelesen dem Quelltoken entsprechen, kein unerwarteter Operator.
    if (!checkDicts(f, top, pd, strs, why)) { why = "dict: " + why; return false; }
    // Werte stammen aus dictInt (int32-geprüft) – Cast und · ONE sind sicher.
    fx defaultW = pd.count(20) ? static_cast<fx>(pd[20][0]) * ONE : 0;
    fx nominalW = pd.count(21) ? static_cast<fx>(pd[21][0]) * ONE : 0;
    std::map<std::string, Glyph const*> want;
    for (auto const& g : glyphs) { want[g.name] = &g; }
    for (size_t k = 0; k < nGlyphs; ++k) {
        auto it = want.find(gidName[k]);
        if (it == want.end()) { why = "unknown glyph " + gidName[k]; return false; }
        Glyph got; got.name = gidName[k];
        if (!decodeT2(css[k], defaultW, nominalW, got, budget, why)) { why += " in " + gidName[k]; return false; }
        if (!sameGlyph(*it->second, got, why)) { return false; }
    }
    return true;
}

// ------------------------------------------------------- Einstieg

/// program = DEKODIERTE /FontFile-Bytes; len1/len2 aus dem Stream-Dict
/// (≤ 0 = unbekannt). true + cffOut nur, wenn alles verifiziert ist.
static bool convert(std::string const& program, long long len1, long long len2,
                    Limits const& lim, bool& budgetExhausted,
                    std::string& cffOut, std::string& why) {
    budgetExhausted = false;
    if (program.size() > lim.decodedBytes) { budgetExhausted = true; why = "budget: decoded bytes"; return false; }
    Budget budget(lim);
    std::string prog = program;
    // PFB-Segmente (0x80 0x01 …) zusammensetzen.
    if (prog.size() > 6 && static_cast<unsigned char>(prog[0]) == 0x80 && prog[1] == 1) {
        std::string ascii, bin; size_t p = 0;
        while (p + 2 <= prog.size() && static_cast<unsigned char>(prog[p]) == 0x80) {
            int type = prog[p + 1];
            if (type == 3) { break; }
            if (p + 6 > prog.size()) { why = "pfb"; return false; }
            size_t n = static_cast<unsigned char>(prog[p + 2]) | (static_cast<size_t>(static_cast<unsigned char>(prog[p + 3])) << 8)
                | (static_cast<size_t>(static_cast<unsigned char>(prog[p + 4])) << 16) | (static_cast<size_t>(static_cast<unsigned char>(prog[p + 5])) << 24);
            if (p + 6 + n > prog.size()) { why = "pfb len"; return false; }
            if (type == 1 && bin.empty()) { ascii += prog.substr(p + 6, n); }
            else if (type == 2) { bin += prog.substr(p + 6, n); }
            p += 6 + n;
        }
        len1 = static_cast<long long>(ascii.size()); len2 = static_cast<long long>(bin.size());
        prog = ascii + bin;
    }
    size_t eex = prog.find("eexec");
    if (eex == std::string::npos || eex > 1 << 20) { why = "no eexec"; return false; }
    size_t binStart = eex + 5;
    while (binStart < prog.size() && (prog[binStart] == ' ' || prog[binStart] == '\r' || prog[binStart] == '\n' || prog[binStart] == '\t')) { ++binStart; }
    if (len1 > 0 && static_cast<size_t>(len1) > eex + 5 && static_cast<size_t>(len1) <= prog.size()) {
        bool ws = true;
        for (size_t k = eex + 5; k < static_cast<size_t>(len1); ++k) {
            char c = prog[k]; if (!(c == ' ' || c == '\r' || c == '\n' || c == '\t')) { ws = false; break; }
        }
        if (ws) { binStart = static_cast<size_t>(len1); }
    }
    size_t binEnd = prog.size();
    if (len2 > 0 && binStart + static_cast<size_t>(len2) <= prog.size()) { binEnd = binStart + static_cast<size_t>(len2); }
    if (binEnd <= binStart + 4) { why = "short binary"; return false; }
    Font f;
    if (!parseCleartext(prog, eex, f, why)) { return false; }
    // Hex-eexec?
    std::string binary;
    if (isHexDigit(static_cast<unsigned char>(prog[binStart])) && isHexDigit(static_cast<unsigned char>(prog[binStart + 1]))
        && isHexDigit(static_cast<unsigned char>(prog[binStart + 2])) && isHexDigit(static_cast<unsigned char>(prog[binStart + 3]))) {
        std::string hex;
        for (size_t k = binStart; k < binEnd; ++k) {
            unsigned char c = static_cast<unsigned char>(prog[k]);
            if (isHexDigit(c)) { hex += static_cast<char>(c); }
            else if (!isWs(c)) { break; }
        }
        for (size_t k = 0; k + 1 < hex.size(); k += 2) { binary += static_cast<char>(std::stoi(hex.substr(k, 2), nullptr, 16)); }
    } else {
        binary = prog.substr(binStart, binEnd - binStart);
    }
    std::string priv = decrypt(binary, 0, binary.size(), 55665, 4);
    if (priv.empty()) { why = "decrypt"; return false; }
    if (!parsePrivate(priv, f, why)) { return false; }
    std::vector<Glyph> glyphs;
    glyphs.reserve(f.charStrings.size());
    for (auto const& cs : f.charStrings) {
        Glyph g; g.name = cs.first;
        T1Interp in(f, g, why, budget);
        if (!in.run(cs.second)) { budgetExhausted = budget.exhausted; why += " in /" + cs.first; return false; }
        if (!in.ended) { why = "no endchar in /" + cs.first; return false; }
        if (!in.haveWidth) { why = "no hsbw in /" + cs.first; return false; }
        glyphs.push_back(std::move(g));
    }
    Built built;
    bool cffTooBig = false;
    if (!buildCFF(f, glyphs, built, lim, cffTooBig, why)) { budgetExhausted = cffTooBig; return false; }
    if (!verify(f, glyphs, built.cff, budget, why)) { budgetExhausted = budget.exhausted; why = "verify: " + why; return false; }
#ifdef PDFCORE_T1CFF_TRACE
    std::fprintf(stderr, "t1cff-usage decoded=%zu steps=%llu units=%llu cff=%zu glyphs=%zu\n", program.size(),
                 static_cast<unsigned long long>(budget.steps), static_cast<unsigned long long>(budget.units),
                 built.cff.size(), glyphs.size());
#endif
    cffOut = built.cff;
    return true;
}

} // namespace t1cff

/// Dekodiertes /FontFile-Programm mit HARTER Obergrenze während des Lesens:
/// Pl_Limit bricht die Filterkette ab, sobald mehr als `limit` Bytes
/// anfallen – es wird nie mehr als limit (+ ein Pipeline-Block) gepuffert.
/// Nur vollständig auflösbare Inhaltsfilter (wie font6_content_stream_bytes).
/// Rückgabe: 1 = ok, 0 = nicht lesbar, -1 = Grenze überschritten.
namespace {
/// Wie Pl_Limit, merkt sich aber die Überschreitung: qpdf kann die Ausnahme
/// in pipeStreamData abfangen und nur false melden.
class Pl_T1cffLimit final : public Pipeline {
    size_t seen_ = 0;
    size_t limit_;
public:
    bool tripped = false;
    Pl_T1cffLimit(char const* id, Pipeline* next, size_t limit) : Pipeline(id, next), limit_(limit) {}
    void write(unsigned char const* data, size_t len) override {
        if (tripped || len > limit_ - seen_) { tripped = true; throw std::length_error("t1cff decode limit"); }
        seen_ += len;
        getNext()->write(data, len);
    }
    void finish() override { if (!tripped) { getNext()->finish(); } }
};
} // namespace

static int t1cff_program_bytes(QPDFObjectHandle stream, size_t limit, std::string& out)
{
    QPDFObjectHandle filter = stream.getDict().getKey("/Filter");
    std::vector<std::string> names;
    if (filter.isName()) {
        names.push_back(filter.getName());
    } else if (filter.isArray()) {
        for (auto const& item : filter.getArrayAsVector()) {
            if (!item.isName()) { return 0; }
            names.push_back(item.getName());
        }
    } else if (!filter.isNull()) {
        return 0;
    }
    for (auto const& name : names) {
        if (!(name == "/FlateDecode" || name == "/LZWDecode" || name == "/ASCIIHexDecode"
              || name == "/ASCII85Decode" || name == "/RunLengthDecode")) {
            return 0;
        }
    }
    try {
        Pl_Buffer collector("t1cff");
        Pl_T1cffLimit limiter("t1cff-decode-limit", &collector, limit);
        bool piped = false;
        try {
            piped = stream.pipeStreamData(&limiter, nullptr, 0, qpdf_dl_all,
                                          /*suppress_warnings=*/true, false);
        } catch (...) {
            if (limiter.tripped) { return -1; }
            throw;
        }
        if (limiter.tripped) { return -1; }
        if (!piped) { return 0; }
        std::shared_ptr<Buffer> b(collector.getBuffer());
        if (!b) { return 0; }
        out.assign(reinterpret_cast<char const*>(b->getBuffer()), b->getSize());
        return 1;
    } catch (std::length_error const&) {
        return -1;
    } catch (...) {
        return 0;
    }
}

/// Type1 → CFF (Type1C) für alle eingebetteten /FontFile-Programme.
/// Je Font-Stream: dekodieren (16-MiB-Grenze beim Lesen), konvertieren +
/// Selbstprüfung (t1cff::convert, kumulatives Arbeits-/Ausgabebudget je
/// Font), Flate Level 9; nur bei echtem Gewinn (Never-Grow gegen die rohen
/// Bytes) wird der Stream ersetzt und JEDER Deskriptor, der ihn als
/// /FontFile trägt, auf /FontFile3 umgehängt. Fonts, deren Font-Dict nicht
/// /Type1 ist, Dokumente unter PDF 1.2, jede Verweigerung des Konverters,
/// jede Budgetüberschreitung und jede Ausnahme bleiben unverändert (je Font
/// isoliert – der Pass läuft mit dem nächsten Font weiter).
int pdfcore_convert_type1_fonts_limited(pdfcore_document_t *doc,
                                        pdfcore_type1_cff_limits const *limits,
                                        int *fontsConverted,
                                        int *fontsCandidates,
                                        int *fontsSkippedLimit,
                                        long long *bytesSavedEstimate)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) { return -1; }
    if (fontsConverted) { *fontsConverted = 0; }
    if (fontsCandidates) { *fontsCandidates = 0; }
    if (fontsSkippedLimit) { *fontsSkippedLimit = 0; }
    if (bytesSavedEstimate) { *bytesSavedEstimate = 0; }
    // Aufrufer-Grenzen dürfen nur SENKEN (> 0 und kleiner als der Standard).
    t1cff::Limits lim = t1cff::kDefaultLimits;
    if (limits) {
        if (limits->max_decoded_bytes > 0 && static_cast<unsigned long long>(limits->max_decoded_bytes) < lim.decodedBytes) {
            lim.decodedBytes = static_cast<size_t>(limits->max_decoded_bytes);
        }
        if (limits->max_interpreter_steps > 0 && static_cast<unsigned long long>(limits->max_interpreter_steps) < lim.steps) {
            lim.steps = static_cast<uint64_t>(limits->max_interpreter_steps);
        }
        if (limits->max_outline_units > 0 && static_cast<unsigned long long>(limits->max_outline_units) < lim.units) {
            lim.units = static_cast<uint64_t>(limits->max_outline_units);
        }
        if (limits->max_cff_bytes > 0 && static_cast<unsigned long long>(limits->max_cff_bytes) < lim.cffBytes) {
            lim.cffBytes = static_cast<size_t>(limits->max_cff_bytes);
        }
    }
    try {
        {
            std::string v = doc->qpdf.getPDFVersion();
            int major = 0, minor = 0;
            if (std::sscanf(v.c_str(), "%d.%d", &major, &minor) != 2
                || major < 1 || (major == 1 && minor < 2)) {
                return 0;
            }
        }
        // Deskriptoren (indirekt ODER direkt im Font-Dict) je FontFile-Stream.
        std::map<QPDFObjGen, std::vector<QPDFObjectHandle>> descriptorsOf;
        std::map<QPDFObjGen, QPDFObjectHandle> streamOf;
        std::set<QPDFObjGen> blocked;   // Stream hängt an Nicht-Type1-Font
        auto consider = [&](QPDFObjectHandle desc, QPDFObjectHandle font) {
            if (!desc.isDictionary()) { return; }
            QPDFObjectHandle ff = desc.getKey("/FontFile");
            if (!ff.isStream() || !ff.isIndirect()) { return; }
            QPDFObjGen og = ff.getObjGen();
            if (desc.hasKey("/FontFile2") || desc.hasKey("/FontFile3")) { blocked.insert(og); }
            if (font.isDictionary()) {
                QPDFObjectHandle sub = font.getKey("/Subtype");
                if (!(sub.isName() && sub.getName() == "/Type1")) { blocked.insert(og); }
            }
            auto& list = descriptorsOf[og];
            for (auto const& d : list) {
                if (d.isIndirect() && desc.isIndirect() && d.getObjGen() == desc.getObjGen()) { return; }
            }
            list.push_back(desc);
            streamOf[og] = ff;
        };
        for (auto& obj : doc->qpdf.getAllObjects()) {
            if (!obj.isDictionary()) { continue; }
            QPDFObjectHandle type = obj.getKey("/Type");
            if (type.isName() && type.getName() == "/FontDescriptor") {
                consider(obj, QPDFObjectHandle::newNull());
            }
            QPDFObjectHandle fd = obj.getKey("/FontDescriptor");
            if (fd.isDictionary()) { consider(fd, obj); }
        }
        int converted = 0, candidates = 0, skippedLimit = 0;
        long long saved = 0;
        for (auto const& entry : streamOf) {
            if (blocked.count(entry.first)) { continue; }
            ++candidates;
            // Jede Ausnahme (bad_alloc, qpdf-Fehler, …) betrifft nur diesen
            // Font: er bleibt Type1, der Pass läuft weiter.
            try {
                QPDFObjectHandle stream = entry.second;
                QPDFObjectHandle dict = stream.getDict();
                std::string program;
                int rd = t1cff_program_bytes(stream, lim.decodedBytes, program);
                if (rd < 0) { ++skippedLimit; continue; }
                if (rd == 0 || program.empty()) { continue; }
                auto lengthOf = [&](char const* key) -> long long {
                    QPDFObjectHandle v = dict.getKey(key);
                    return v.isInteger() ? v.getIntValue() : 0;
                };
                std::string cff, why;
                bool overBudget = false;
                bool ok = t1cff::convert(program, lengthOf("/Length1"), lengthOf("/Length2"),
                                         lim, overBudget, cff, why);
#ifdef PDFCORE_T1CFF_TRACE
                std::fprintf(stderr, "t1cff %d %d: %s%s\n", entry.first.getObj(), entry.first.getGen(),
                             ok ? "ok" : "skip ", ok ? "" : why.c_str());
#endif
                if (!ok) {
                    if (overBudget) { ++skippedLimit; }
                    continue;
                }
                uLong bound = compressBound(static_cast<uLong>(cff.size()));
                std::string packed;
                packed.resize(static_cast<size_t>(bound));
                uLong destLen = bound;
                if (compress2(reinterpret_cast<Bytef*>(&packed[0]), &destLen,
                              reinterpret_cast<Bytef const*>(cff.data()),
                              static_cast<uLong>(cff.size()), Z_BEST_COMPRESSION) != Z_OK) {
                    continue;
                }
                packed.resize(static_cast<size_t>(destLen));
                std::shared_ptr<Buffer> rawBuf = stream.getRawStreamData();
                long long before = rawBuf ? static_cast<long long>(rawBuf->getSize()) : 0;
                long long after = static_cast<long long>(packed.size());
                if (after >= before) { continue; }
                stream.replaceStreamData(packed, QPDFObjectHandle::newName("/FlateDecode"),
                                         QPDFObjectHandle::newNull());
                dict.removeKey("/Length1");
                dict.removeKey("/Length2");
                dict.removeKey("/Length3");
                dict.replaceKey("/Subtype", QPDFObjectHandle::newName("/Type1C"));
                for (auto& desc : descriptorsOf[entry.first]) {
                    desc.removeKey("/FontFile");
                    desc.replaceKey("/FontFile3", stream);
                }
                saved += before - after;
                ++converted;
            } catch (...) {
                continue;
            }
        }
        if (fontsConverted) { *fontsConverted = converted; }
        if (fontsCandidates) { *fontsCandidates = candidates; }
        if (fontsSkippedLimit) { *fontsSkippedLimit = skippedLimit; }
        if (bytesSavedEstimate) { *bytesSavedEstimate = saved; }
        return 0;
    } catch (...) {
        return -1;
    }
    PDFCORE_GUARD_END(-1)
}

int pdfcore_convert_type1_fonts(pdfcore_document_t *doc,
                                int *fontsConverted,
                                int *fontsCandidates,
                                long long *bytesSavedEstimate)
{
    PDFCORE_GUARD_BEGIN
    return pdfcore_convert_type1_fonts_limited(doc, nullptr, fontsConverted, fontsCandidates,
                                               nullptr, bytesSavedEstimate);
    PDFCORE_GUARD_END(-1)
}

// Stage 3: exact translated filled-contour groups. No font synthesis, no
// coordinate quantization, no traversal/reconstruction of the document tree.
namespace {
constexpr int64_t pfgScale = 1000000000LL;
// Bounded decimal arithmetic: reject rather than round more than nine places.
// |coordinate| <= 10^6 also bounds all differences away from int64 overflow.
bool pfgNumber(std::string const& s, int64_t& value)
{
    size_t i = 0; bool neg = false, digit = false;
    if (s.empty()) return false;
    if (s[i] == '-' || s[i] == '+') { neg = s[i++] == '-'; }
    int64_t whole = 0, frac = 0, scale = pfgScale;
    while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
        digit = true; whole = whole * 10 + (s[i++] - '0');
        if (whole > 1000000) return false;
    }
    if (i < s.size() && s[i] == '.') {
        ++i;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
            digit = true;
            if (scale == 1) { if (s[i++] != '0') return false; continue; }
            scale /= 10; frac += (s[i++] - '0') * scale;
        }
    }
    if (!digit || i != s.size() || (whole == 1000000 && frac)) return false;
    value = (whole * pfgScale + frac) * (neg ? -1 : 1); return true;
}
std::string pfgDecimal(int64_t v)
{
    if (!v) return "0";
    bool neg = v < 0; if (neg) v = -v;
    std::string s = (neg ? "-" : "") + std::to_string(v / pfgScale);
    if (v % pfgScale) {
        std::string f = std::to_string(pfgScale + v % pfgScale).substr(1);
        while (f.back() == '0') f.pop_back();
        s += "." + f;
    }
    return s;
}
struct PfgCommand { std::string op; std::vector<int64_t> xy; };
struct PfgBox {
    int64_t x0 = INT64_MAX, y0 = INT64_MAX, x1 = INT64_MIN, y1 = INT64_MIN;
    void add(int64_t x, int64_t y) {
        x0 = std::min(x0, x); x1 = std::max(x1, x);
        y0 = std::min(y0, y); y1 = std::max(y1, y);
    }
    bool touches(PfgBox const& b) const {
        return x0 <= b.x1 && b.x0 <= x1 && y0 <= b.y1 && b.y0 <= y1;
    }
};
struct PfgPart { std::string key, original; int64_t x, y; PfgBox box; };
struct PfgBlock { size_t begin, end; std::vector<PfgPart> parts; };
struct PfgShape { size_t count = 0; PfgBox box; std::string name; QPDFObjectHandle form = QPDFObjectHandle::newNull(); };
struct PfgPage {
    QPDFObjectHandle page, stream, resources;
    std::vector<MinToken> tokens;
    std::vector<PfgBlock> blocks;
    std::set<std::string> safeStates;
    std::string decoded, packed;
    int calls = 0;
};
std::string pfgEmit(std::vector<PfgCommand> const& commands, int64_t x, int64_t y,
                    std::string const& paint)
{
    std::string s;
    for (auto const& c : commands) {
        for (size_t j = 0; j < c.xy.size(); ++j) {
            s += pfgDecimal(c.xy[j] - ((j % 2) ? y : x)); s += ' ';
        }
        s += c.op; s += '\n';
    }
    return s + paint + '\n';
}
bool pfgGroups(std::vector<PfgCommand> const& path, std::string const& paint,
               std::vector<PfgPart>& parts)
{
    std::vector<std::vector<PfgCommand>> contours;
    std::vector<PfgBox> boxes;
    for (auto const& c : path) {
        if (c.op == "m") { contours.emplace_back(); boxes.emplace_back(); }
        if (contours.empty() || contours.size() > 512) return false;
        contours.back().push_back(c);
        for (size_t i = 0; i < c.xy.size(); i += 2) boxes.back().add(c.xy[i], c.xy[i+1]);
    }
    std::vector<size_t> parent(contours.size());
    for (size_t i = 0; i < parent.size(); ++i) parent[i] = i;
    auto root = [&](size_t i) { while (parent[i] != i) i = parent[i]; return i; };
    for (size_t i = 0; i < boxes.size(); ++i)
        for (size_t j = 0; j < i; ++j)
            if (boxes[i].touches(boxes[j])) parent[root(i)] = root(j);
    std::map<size_t, std::vector<PfgCommand>> groups;
    for (size_t i = 0; i < contours.size(); ++i) {
        auto& dst = groups[root(i)]; dst.insert(dst.end(), contours[i].begin(), contours[i].end());
    }
    for (auto const& g : groups) {
        auto const& c = g.second;
        int64_t x = c.front().xy[0], y = c.front().xy[1]; PfgBox box;
        for (auto const& t : c)
            for (size_t j = 0; j < t.xy.size(); j += 2) box.add(t.xy[j]-x, t.xy[j+1]-y);
        // Degenerate BBoxes clip unpredictably across renderers.
        if (box.x0 == box.x1 || box.y0 == box.y1) return false;
        parts.push_back({pfgEmit(c,x,y,paint), pfgEmit(c,0,0,paint), x,y,box});
    }
    return !parts.empty();
}
bool pfgSafeGS(QPDFObjectHandle res, std::string const& name)
{
    auto states = res.getKey("/ExtGState");
    if (!states.isDictionary()) return false;
    auto gs = states.getKey(name);
    if (!gs.isDictionary()) return false;
    for (auto const& k : gs.getKeys()) {
        auto v = gs.getKey(k);
        if (k == "/Type") continue;
        if (k == "/BM" && v.isName() && v.getName() == "/Normal") continue;
        if (k == "/SMask" && v.isName() && v.getName() == "/None") continue;
        int64_t alpha;
        if ((k == "/ca" || k == "/CA") && v.isNumber()
            && pfgNumber(v.unparse(),alpha) && alpha == pfgScale) continue;
        // Line state is inherited but these Forms never stroke.
        if (k == "/LW" || k == "/LC" || k == "/LJ" || k == "/ML" || k == "/D") continue;
        return false;
    }
    return true;
}
bool pfgParse(PfgPage& p)
{
    bool safe = true, text = false, pathBad = false; int marked = 0;
    std::vector<bool> stack; std::vector<PfgCommand> path;
    size_t start = 0, pathStart = 0;
    for (size_t i = 0; i < p.tokens.size(); ++i) {
        auto const& t = p.tokens[i];
        if (t.type != MinTok::Op && t.type != MinTok::Inline) continue;
        auto const& op = t.text;
        static std::set<std::string> const allowed = {
            "q","Q","cm","w","J","j","M","d","ri","i","gs",
            "m","l","c","v","y","h","re","S","s","f","F","f*","B","B*","b","b*","n","W","W*",
            "BT","ET","Tc","Tw","Tz","TL","Tf","Tr","Ts","Td","TD","Tm","T*","Tj","TJ","'","\"",
            "CS","cs","SC","SCN","sc","scn","G","g","RG","rg","K","k","sh","Do",
            "MP","DP","BMC","BDC","EMC"
        };
        if (t.type != MinTok::Op || !allowed.count(op)) return false;
        int n = minPathOpArity(op);
        if (n >= 0 && op != "re") {
            if (path.empty()) pathStart = start;
            PfgCommand c{op,{}};
            for (size_t j = start; j < i; ++j) {
                if (p.tokens[j].type == MinTok::Comment) continue;
                int64_t v;
                if (p.tokens[j].type != MinTok::Num || !pfgNumber(p.tokens[j].text,v)) { pathBad = true; break; }
                c.xy.push_back(v);
            }
            if (static_cast<int>(c.xy.size()) != n) pathBad = true;
            if (path.empty() && op != "m") pathBad = true;
            path.push_back(std::move(c));
        } else {
            if (!path.empty()) {
                if (!pathBad && safe && !text && minIsFillOnlyPaintOp(op) && start == i) {
                    PfgBlock b{pathStart,i+1,{}};
                    if (pfgGroups(path,op,b.parts)) p.blocks.push_back(std::move(b));
                }
                // Mixed construction/state/clip paths must stay wholly intact.
                path.clear(); pathBad = !minIsPaintOp(op);
            } else if (minIsPaintOp(op)) pathBad = false;
            if (op == "re") pathBad = true;
            if (op == "q") { if (stack.size() >= 1024) return false; stack.push_back(safe); }
            else if (op == "Q") { if (stack.empty()) return false; safe = stack.back(); stack.pop_back(); }
            else if (op == "BT") { if (text) return false; text = true; }
            else if (op == "ET") { if (!text) return false; text = false; }
            else if (op == "BDC" || op == "BMC") ++marked;
            else if (op == "EMC") { if (--marked < 0) return false; }
            else if (op == "gs") {
                safe = safe && i == start+1 && p.tokens[start].type == MinTok::Name
                    && p.safeStates.count(p.tokens[start].text) != 0;
            } else if (op == "cs" || op == "scn" || op == "sc") {
                // Custom/pattern color spaces can depend on the caller's Resources.
                safe = false;
            } else if (op == "g" || op == "rg" || op == "k") {
                // Do not re-enable a scope poisoned by unsafe gs.
            } else if (t.type == MinTok::Inline || op == "BX" || op == "EX") return false;
        }
        start = i+1;
    }
    return stack.empty() && !text && marked == 0 && path.empty();
}
// Count a real writer output without retaining a second document-sized buffer.
class PfgCounter : public Pipeline {
public:
    size_t size = 0;
    PfgCounter() : Pipeline("contour-size", nullptr) {}
    void write(unsigned char const*, size_t n) override { size += n; }
    void finish() override {}
};
size_t pfgWrittenSize(QPDF& q)
{
    StructureWriterScope structureScope(!Pl_Flate::zopfli_enabled()
        && structurePackingWorthwhile(q.getObjectCount(),q.getRoot().getKey("/StructTreeRoot").isDictionary()));
    PfgCounter counter; QPDFWriter w(q);
    w.setOutputPipeline(&counter); w.setObjectStreamMode(qpdf_o_generate);
    w.setRecompressFlate(true); w.write(); return counter.size;
}
}

int pdfcore_factor_repeated_vector_contours(pdfcore_document_t* doc, int* calls)
{
    PDFCORE_GUARD_BEGIN
    if (!doc) return PDFCORE_ERR_OPEN;
    if (calls) *calls = 0;
    if (doc->qpdf.isEncrypted()) return PDFCORE_OK;
    auto pages = QPDFPageDocumentHelper(doc->qpdf).getAllPages();
    std::map<QPDFObjGen,int> uses;
    for (auto& pg : pages) {
        auto s = pg.getObjectHandle().getKey("/Contents");
        if (s.isStream()) ++uses[s.getObjGen()];
        else if (s.isArray()) for (auto v : s.getArrayAsVector()) if (v.isStream()) ++uses[v.getObjGen()];
    }
    std::vector<PfgPage> targets; std::map<std::string,PfgShape> shapes;
    std::set<std::string> names; size_t decodedTotal = 0;
    for (auto& pg : pages) {
        auto page = pg.getObjectHandle(); auto s = page.getKey("/Contents");
        // Arrays may carry state/path continuations; shared streams may also be
        // invoked with another resource environment. Neither is rewritten.
        if (!s.isStream() || uses[s.getObjGen()] != 1) continue;
        auto group = page.getKey("/Group");
        auto knockout = group.isDictionary() ? group.getKey("/K") : QPDFObjectHandle::newNull();
        if (knockout.isBool() && knockout.getBoolValue()) continue;
        auto sd = s.getDict();
        if ((!sd.getKey("/Filter").isNull() && !filter_is_flate_only(sd)) || sd.hasKey("/DecodeParms")) continue;
        std::string decoded;
        try {
            Pl_Buffer collector("contour-decode");
            Pl_Limit limit("contour-cap", &collector, 16u<<20);
            if (!s.pipeStreamData(&limit,nullptr,0,qpdf_dl_generalized,true,false)) continue;
            std::unique_ptr<Buffer> bytes(collector.getBuffer());
            if (!bytes) continue;
            decoded.assign(reinterpret_cast<char const*>(bytes->getBuffer()),bytes->getSize());
        } catch (...) { continue; }
        decodedTotal += decoded.size();
        if (decodedTotal > (128u<<20)) return PDFCORE_OK;
        if (decoded.size() > (16u<<20) || (std::count(decoded.begin(),decoded.end(),'c') < 24
            && std::count(decoded.begin(),decoded.end(),'f') < 12
            && std::count(decoded.begin(),decoded.end(),'F') < 12)) continue;
        PfgPage p{page,s,font5_inherited_resources(page),{}, {}};
        if (!p.resources.isDictionary()) continue;
        auto xo = p.resources.getKey("/XObject");
        if (xo.isDictionary()) for (auto const& k : xo.getKeys()) names.insert(k);
        auto states = p.resources.getKey("/ExtGState");
        if (states.isDictionary()) for (auto const& key : states.getKeys())
            if (pfgSafeGS(p.resources,key)) p.safeStates.insert(key);
        p.decoded.swap(decoded);
        targets.push_back(std::move(p));
    }
    // QPDF graph prefetch above and deterministic aggregation below remain
    // serial. Workers only tokenize/group immutable owned page buffers.
    auto parallelPages = [&](auto work) {
        ContentFlateSlotLease lease;
        lease.acquire(std::min<unsigned>(4,targets.size()),contentFlatePCoreCount());
        std::atomic<size_t> next{0}; std::vector<std::thread> threads;
        std::atomic<bool> failed{false};
        auto run = [&] {
            for (;;) {
                size_t i = next.fetch_add(1); if (i >= targets.size()) break;
                try { work(targets[i]); } catch (...) { failed = true; }
            }
        };
        try { for (unsigned i=1;i<lease.workers();++i) threads.emplace_back(run); } catch (...) {}
        run(); for (auto& t : threads) t.join();
        if (failed) throw std::runtime_error("contour worker failed");
    };
    parallelPages([&](PfgPage& p) {
        MinParser parser(p.decoded);
        if (!parser.parseTokens(p.tokens,0) || !pfgParse(p)) { p.tokens.clear(); p.blocks.clear(); }
        std::string().swap(p.decoded);
    });
    for (auto const& p : targets) for (auto const& b : p.blocks) for (auto const& part : b.parts) {
        auto& shape = shapes[part.key]; ++shape.count; shape.box = part.box;
    }
    size_t number = 0, winners = 0;
    for (auto& kv : shapes) {
        auto& shape = kv.second; std::string packed;
        if (shape.count < 3 || kv.first.size() < 70 || !minZlibCompress9(kv.first,packed)
            || shape.count * (kv.first.size() > 64 ? kv.first.size()-64 : 0) <= packed.size()+256) continue;
        do { shape.name = "/PFG" + std::to_string(number++); } while (names.count(shape.name));
        names.insert(shape.name); ++winners;
    }
    if (!winners) return PDFCORE_OK;
    // Build replacement bytes and encode independently; no graph access.
    parallelPages([&](PfgPage& p) {
        std::string output; size_t pos=0;
        auto emit=[&](size_t a,size_t b) {
            for(size_t j=a;j<b;++j) {output+=p.tokens[j].text;output+='\n';}
        };
        auto const& lookup=shapes;
        for(auto const& block:p.blocks) {
            bool change=false;
            for(auto const& part:block.parts) if(!lookup.at(part.key).name.empty()) change=true;
            if(!change) continue;
            emit(pos,block.begin);
            for(auto const& part:block.parts) {
                auto const& shape=lookup.at(part.key);
                if(shape.name.empty()) {output+=part.original;continue;}
                output+="q 1 0 0 1 "+pfgDecimal(part.x)+" "+pfgDecimal(part.y)+" cm "+shape.name+" Do Q\n";
                ++p.calls;
            }
            pos=block.end;
        }
        if(p.calls) {
            emit(pos,p.tokens.size());
            if(!minZlibCompress9(output,p.packed)) throw std::runtime_error("contour Flate failed");
        }
    });
    // Roll back both content and page-local Resources on ALL failure paths.
    struct Undo {
        QPDFObjectHandle page, stream, resources, filter, parms;
        bool hadResources; std::string raw;
    };
    std::vector<Undo> undo;
    auto restore = [&] {
        for (auto& u : undo) {
            u.stream.replaceStreamData(u.raw,u.filter,u.parms);
            if (u.hadResources) u.page.replaceKey("/Resources",u.resources);
            else u.page.removeKey("/Resources");
        }
    };
    FlateLevelScope level(9);
    size_t before = pfgWrittenSize(doc->qpdf); int totalCalls = 0;
    try {
        for (auto& p : targets) {
            auto res = p.resources.shallowCopy(); auto xo = res.getKey("/XObject");
            xo = xo.isDictionary() ? xo.shallowCopy() : QPDFObjectHandle::newDictionary();
            if (!p.calls) continue;
            for (auto const& block : p.blocks) for (auto const& part : block.parts) {
                    auto& shape = shapes[part.key];
                    if (shape.name.empty()) continue;
                    if (!shape.form.isStream()) {
                        shape.form = QPDFObjectHandle::newStream(&doc->qpdf,part.key);
                        auto d = shape.form.getDict();
                        d.replaceKey("/Type",QPDFObjectHandle::newName("/XObject"));
                        d.replaceKey("/Subtype",QPDFObjectHandle::newName("/Form"));
                        d.replaceKey("/Resources",QPDFObjectHandle::newDictionary());
                        auto b = shape.box;
                        d.replaceKey("/BBox",QPDFObjectHandle::parse("["+pfgDecimal(b.x0)+" "+pfgDecimal(b.y0)+" "+pfgDecimal(b.x1)+" "+pfgDecimal(b.y1)+"]"));
                    }
                    xo.replaceKey(shape.name,shape.form);
            }
            auto d = p.stream.getDict(); auto raw = p.stream.getRawStreamData();
            undo.push_back({p.page,p.stream,p.page.getKey("/Resources"),d.getKey("/Filter"),d.getKey("/DecodeParms"),p.page.hasKey("/Resources"),
                std::string(reinterpret_cast<char const*>(raw->getBuffer()),raw->getSize())});
            // The preceding minifier may have set filterOnWrite(false).
            // Supply encoded Flate bytes ourselves; do not rely on the writer
            // to compress a replacement of such an already-packed stream.
            p.stream.replaceStreamData(p.packed,QPDFObjectHandle::newName("/FlateDecode"),QPDFObjectHandle::newNull());
            res.replaceKey("/XObject",xo); p.page.replaceKey("/Resources",res);
            totalCalls += p.calls;
        }
        if (!totalCalls || pfgWrittenSize(doc->qpdf) >= before) { restore(); return PDFCORE_OK; }
    } catch (...) { restore(); throw; }
    if (calls) *calls = totalCalls;
    return PDFCORE_OK;
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}

namespace {
// Workers only see owned bytes and scalar metadata, never QPDF objects.
struct FlateImageJob {
    QPDFObjectHandle stream, base;
    int w=0,h=0,bpc=0,channels=0,colors=0,predictor=1;
    bool indexed=false, paletteAllowed=false, smask=false;
    std::string raw, palette, samples, packed, outputPalette;
    int outputBpc=0, outputChannels=0, outputPredictor=1;
    bool outputIndexed=false;
};
int fiPaeth(int a,int b,int c) {
    int p=a+b-c, pa=std::abs(p-a),pb=std::abs(p-b),pc=std::abs(p-c);
    return pa<=pb && pa<=pc ? a : (pb<=pc ? b : c);
}
unsigned fiGet(std::string const& s,size_t row,size_t x,int bits) {
    size_t bit=x*bits; return (static_cast<unsigned char>(s[row+bit/8]) >> (8-bits-bit%8)) & ((1u<<bits)-1);
}
void fiSet(std::string& s,size_t row,size_t x,int bits,unsigned v) {
    size_t bit=x*bits; s[row+bit/8] = static_cast<char>(static_cast<unsigned char>(s[row+bit/8]) | (v << (8-bits-bit%8)));
}
bool fiInflate(std::string const& raw,size_t cap,std::string& out) {
    out.resize(cap); uLongf len=cap;
    if (uncompress(reinterpret_cast<Bytef*>(&out[0]),&len,
        reinterpret_cast<Bytef const*>(raw.data()),raw.size())!=Z_OK) return false;
    out.resize(len); return true;
}
bool fiUnfilter(std::string const& encoded,int w,int h,int bits,int channels,int predictor,std::string& out) {
    size_t rb=(size_t(w)*channels*bits+7)/8, bpp=std::max(1,(channels*bits+7)/8);
    size_t need=(rb+(predictor>=10 ? 1:0))*h;
    if (encoded.size()<need) return false;
    out.assign(rb*h,'\0');
    if (predictor==1) { out.assign(encoded.data(),need); return true; }
    if (predictor==2) {
        out.assign(encoded.data(),need); unsigned mask=(1u<<bits)-1;
        for (int y=0;y<h;++y) for (size_t x=channels;x<size_t(w)*channels;++x) {
            unsigned v=(fiGet(out,y*rb,x,bits)+fiGet(out,y*rb,x-channels,bits))&mask;
            size_t bit=x*bits,off=y*rb+bit/8; unsigned shift=8-bits-bit%8;
            out[off]=static_cast<char>((static_cast<unsigned char>(out[off]) & ~(mask<<shift)) | (v<<shift));
        }
        return true;
    }
    if (predictor<10 || predictor>15) return false;
    size_t pos=0;
    for (int y=0;y<h;++y) {
        int f=static_cast<unsigned char>(encoded[pos++]); if(f>4) return false;
        for (size_t x=0;x<rb;++x) {
            int a=x>=bpp ? static_cast<unsigned char>(out[y*rb+x-bpp]):0;
            int b=y ? static_cast<unsigned char>(out[(y-1)*rb+x]):0;
            int c=y && x>=bpp ? static_cast<unsigned char>(out[(y-1)*rb+x-bpp]):0;
            int p=f==0 ? 0 : f==1 ? a : f==2 ? b : f==3 ? (a+b)/2 : fiPaeth(a,b,c);
            out[y*rb+x]=static_cast<char>(static_cast<unsigned char>(encoded[pos++])+p);
        }
    }
    return true;
}
std::string fiPNG(std::string const& raw,int w,int h,int bits,int channels) {
    size_t rb=(size_t(w)*channels*bits+7)/8,bpp=std::max(1,(channels*bits+7)/8);
    std::string out((rb+1)*h,'\0');
    std::vector<unsigned char> candidates(rb*5), zero(rb,0);
    auto const* data=reinterpret_cast<unsigned char const*>(raw.data());
    for(int y=0;y<h;++y) {
        auto const* row=data+y*rb;auto const* up=y ? row-rb:zero.data();
        uint64_t scores[5]{};
        // Separate vectorizable loops: no per-sample filter dispatch and no
        // dependency on the previous output byte (only original input rows).
        for(size_t x=0;x<rb;++x) {
            unsigned char r=row[x];candidates[x]=r;
            scores[0]+=std::abs(static_cast<int>(static_cast<int8_t>(r)));
        }
        for(size_t x=0;x<rb;++x) {
            unsigned char r=row[x]-(x>=bpp ? row[x-bpp]:0);candidates[rb+x]=r;
            scores[1]+=std::abs(static_cast<int>(static_cast<int8_t>(r)));
        }
        for(size_t x=0;x<rb;++x) {
            unsigned char r=row[x]-up[x];candidates[2*rb+x]=r;
            scores[2]+=std::abs(static_cast<int>(static_cast<int8_t>(r)));
        }
        for(size_t x=0;x<rb;++x) {
            unsigned char r=row[x]-((int(x>=bpp ? row[x-bpp]:0)+up[x])/2);candidates[3*rb+x]=r;
            scores[3]+=std::abs(static_cast<int>(static_cast<int8_t>(r)));
        }
        for(size_t x=0;x<rb;++x) {
            unsigned char r=row[x]-fiPaeth(x>=bpp ? row[x-bpp]:0,up[x],x>=bpp ? up[x-bpp]:0);candidates[4*rb+x]=r;
            scores[4]+=std::abs(static_cast<int>(static_cast<int8_t>(r)));
        }
        int best=0;for(int f=1;f<5;++f) if(scores[f]<scores[best]) best=f;
        out[y*(rb+1)]=static_cast<char>(best);
        std::memcpy(&out[y*(rb+1)+1],candidates.data()+best*rb,rb);
    }
    return out;
}
std::string fiSamples(std::string const& raw,int w,int h,int bits,int channels,
                      bool indexed,std::string const& palette,int colors) {
    size_t rb=(size_t(w)*(indexed?1:channels)*bits+7)/8;
    if(!indexed && bits==8) return raw.substr(0,size_t(w)*h*channels);
    std::string out(size_t(w)*h*channels,'\0'); unsigned max=(1u<<bits)-1;
    for(int y=0;y<h;++y) for(int x=0;x<w;++x) {
        unsigned index=indexed ? fiGet(raw,y*rb,x,bits):0;
        if(indexed && index>=unsigned(colors)) return {};
        for(int c=0;c<channels;++c) out[(size_t(y)*w+x)*channels+c]=indexed
            ? palette[index*channels+c] : static_cast<char>(fiGet(raw,y*rb,size_t(x)*channels+c,bits)*255/max);
    }
    return out;
}
std::vector<int> fiPaletteOrder(std::vector<unsigned char> const& ids,int w,int h,int n) {
    std::vector<uint32_t> weights(n*n,0);
    auto edge=[&](int a,int b) { if(a!=b) {++weights[a*n+b];++weights[b*n+a];} };
    for(int y=0;y<h;++y) for(int x=0;x<w;++x) {
        int a=ids[size_t(y)*w+x]; if(x) edge(a,ids[size_t(y)*w+x-1]); if(y) edge(a,ids[size_t(y-1)*w+x]);
    }
    struct Edge { int a,b; uint32_t weight; };
    std::vector<Edge> edges; for(int a=0;a<n;++a) for(int b=a+1;b<n;++b) edges.push_back({a,b,weights[a*n+b]});
    std::sort(edges.begin(),edges.end(),[](Edge const&a,Edge const&b) {
        if(a.weight!=b.weight) return a.weight>b.weight;
        return a.a!=b.a ? a.a<b.a : a.b<b.b;
    });
    std::vector<int> parent(n),degree(n,0);std::iota(parent.begin(),parent.end(),0);
    std::vector<std::vector<int>> adj(n);
    auto root=[&](int a) { while(parent[a]!=a) { parent[a]=parent[parent[a]];a=parent[a]; } return a; };
    for(auto const&e:edges) if(degree[e.a]<2 && degree[e.b]<2 && root(e.a)!=root(e.b)) {
        parent[root(e.a)]=root(e.b);++degree[e.a];++degree[e.b];adj[e.a].push_back(e.b);adj[e.b].push_back(e.a);
    }
    int current=0,previous=-1;while(degree[current]>1) ++current;
    std::vector<int> order;
    while(current>=0) {
        order.push_back(current);int next=-1;for(int a:adj[current]) if(a!=previous) next=a;
        previous=current;current=next;
    }
    for(int pass=0;pass<4;++pass) {
        int64_t gain=0;int left=0,right=0;
        for(int i=0;i<n-1;++i) for(int j=i+1;j<n;++j) {
            int64_t delta=0;
            if(i) delta+=int64_t(weights[order[i-1]*n+order[j]])-weights[order[i-1]*n+order[i]];
            if(j+1<n) delta+=int64_t(weights[order[i]*n+order[j+1]])-weights[order[j]*n+order[j+1]];
            if(delta>gain) {gain=delta;left=i;right=j;}
        }
        if(!gain) break;std::reverse(order.begin()+left,order.begin()+right+1);
    }
    return order;
}
void fiProcess(FlateImageJob& j,ContentFlatePacker& packer) {
    int sourceChannels=j.indexed?1:j.channels;
    size_t rb=(size_t(j.w)*sourceChannels*j.bpc+7)/8;
    std::string inflated,raw;
    if(!fiInflate(j.raw,2*(rb+1)*j.h+(1u<<20),inflated) || !fiUnfilter(inflated,j.w,j.h,j.bpc,sourceChannels,j.predictor,raw)) return;
    j.samples=fiSamples(raw,j.w,j.h,j.bpc,j.channels,j.indexed,j.palette,j.colors);
    if(j.samples.empty()) return;
    j.outputBpc=j.bpc;j.outputChannels=sourceChannels;j.outputIndexed=j.indexed;j.outputPalette=j.palette;
    // Include dictionary and palette serialization cost in the serial commit gate.
    // Here a payload-only gate cheaply prunes hopeless proposals.
    auto candidate=[&](std::string const& pixels,int bits,int channels,bool indexed,std::string const& palette) {
        for(int predictor : {1,15}) {
            std::string encoded=predictor==1 ? pixels:fiPNG(pixels,j.w,j.h,bits,channels), packed;
            if(!packer.pack(encoded,packed,false) || packed.size()>=j.raw.size()
                || (!j.packed.empty() && packed.size()+palette.size()>=j.packed.size()+j.outputPalette.size())) continue;
            j.packed.swap(packed);j.outputBpc=bits;j.outputChannels=channels;
            j.outputPredictor=predictor;j.outputIndexed=indexed;j.outputPalette=palette;
        }
    };
    auto optimize=[&] {
    if(j.smask) {
        bool reduced=false;
        for(int bits:{1,2,4}) {
            int step=255/((1<<bits)-1);bool exact=true;
            for(unsigned char v:j.samples) if(v%step) {exact=false;break;}
            if(!exact) continue;
            size_t row=(size_t(j.w)*bits+7)/8;std::string pixels(row*j.h,'\0');
            for(int y=0;y<j.h;++y) for(int x=0;x<j.w;++x) fiSet(pixels,y*row,x,bits,static_cast<unsigned char>(j.samples[size_t(y)*j.w+x])/step);
            candidate(pixels,bits,1,false,{});reduced=true;break;
        }
        if(!reduced) candidate(raw,j.bpc,sourceChannels,false,{});
    } else {
        if(!(j.paletteAllowed || j.indexed)) {
            candidate(raw,j.bpc,sourceChannels,j.indexed,j.palette);return;
        }
        // Fixed-size open-addressing avoids a hash-node lookup/allocation per
        // sample. At most 256 of 1024 slots are occupied, so probing is bounded.
        uint32_t keys[1024];std::fill(std::begin(keys),std::end(keys),UINT32_MAX);
        unsigned char values[1024]{};std::vector<std::string> palette;
        std::vector<unsigned char> ids;ids.reserve(size_t(j.w)*j.h);
        for(size_t p=0;p<j.samples.size();p+=j.channels) {
            uint32_t key=0;for(int c=0;c<j.channels;++c) key=(key<<8)|static_cast<unsigned char>(j.samples[p+c]);
            size_t slot=(key*2654435761u)>>22;
            while(keys[slot]!=UINT32_MAX && keys[slot]!=key) slot=(slot+1)&1023;
            if(keys[slot]==UINT32_MAX) {
                if(palette.size()==256) {
                    candidate(raw,j.bpc,sourceChannels,j.indexed,j.palette);return;
                }
                int id=int(palette.size());keys[slot]=key;values[slot]=id;
                palette.push_back(j.samples.substr(p,j.channels));ids.push_back(id);
            } else ids.push_back(values[slot]);
        }
        int n=int(palette.size());if(!n) return;
        auto order=fiPaletteOrder(ids,j.w,j.h,n);std::vector<unsigned char> remap(n);
        std::string lookup;for(int i=0;i<n;++i) {remap[order[i]]=i;lookup+=palette[order[i]];}
        int bits=n<=2?1:n<=4?2:n<=16?4:8;
        size_t row=(size_t(j.w)*bits+7)/8;std::string pixels(row*j.h,'\0');
        for(int y=0;y<j.h;++y) for(int x=0;x<j.w;++x) fiSet(pixels,y*row,x,bits,remap[ids[size_t(y)*j.w+x]]);
        candidate(pixels,bits,1,true,lookup);
    }
    };
    optimize();
    if(j.packed.empty()) return;
    // Verify only the winning proposal, independently with system zlib,
    // unfiltering and reconstructed RGB/Gray samples. No graph mutation yet.
    std::string back,unfiltered;
    size_t outputRow=(size_t(j.w)*j.outputChannels*j.outputBpc+7)/8;
    size_t encodedSize=(outputRow+(j.outputPredictor==15?1:0))*j.h;
    if(!fiInflate(j.packed,encodedSize,back)
        || !fiUnfilter(back,j.w,j.h,j.outputBpc,j.outputChannels,j.outputPredictor,unfiltered)
        || fiSamples(unfiltered,j.w,j.h,j.outputBpc,j.channels,j.outputIndexed,j.outputPalette,
            j.outputIndexed?int(j.outputPalette.size()/j.channels):0)!=j.samples) j.packed.clear();

}
}

int pdfcore_optimize_flate_images_losslessly(pdfcore_document_t* doc,int* imagesOptimized,long long* bytesSaved)
{
    PDFCORE_GUARD_BEGIN
    if(!doc) return PDFCORE_ERR_OPEN;
    if(imagesOptimized) *imagesOptimized=0;if(bytesSaved) *bytesSaved=0;
    if(doc->qpdf.isEncrypted() || Pl_Flate::zopfli_enabled()) return PDFCORE_OK;
    int major=0,minor=0;
    if(std::sscanf(doc->qpdf.getPDFVersion().c_str(),"%d.%d",&major,&minor)!=2
        || major<1 || (major==1 && minor<2)) return PDFCORE_OK;
    auto objects=doc->qpdf.getAllObjects();std::set<QPDFObjGen> masks;
    for(auto obj:objects) if(obj.isStream()) {
        auto mask=obj.getDict().getKey("/SMask");if(mask.isStream()) masks.insert(mask.getObjGen());
    }
    std::vector<FlateImageJob> batch;size_t batchBytes=0;
    auto flush=[&] {
        if(batch.empty()) return;
        unsigned workers=std::min<unsigned>(4,std::min<unsigned>(contentFlatePCoreCount(),batch.size()));
        workers=std::max(1u,workers);
        ContentFlateSlotLease lease; // process-wide encoder slots
        lease.acquire(workers,contentFlatePCoreCount());
        workers=lease.workers();
        std::atomic<size_t> next{0};std::vector<std::thread> threads;
        auto work=[&] {
            try {
                ContentFlatePacker packer(kContentFlateLevel);
                for(;;) {size_t i=next.fetch_add(1);if(i>=batch.size()) break;
                    try {fiProcess(batch[i],packer);} catch(...) {batch[i].packed.clear();}
                }
            } catch(...) { /* keep untouched streams on allocation failure */ }
        };
        // Joining is exception safe even when the OS refuses another worker.
        try {for(unsigned i=1;i<workers;++i) threads.emplace_back(work);} catch(...) {}
        work();for(auto& t:threads) t.join();
        for(auto& j:batch) if(!j.packed.empty()) {
            auto old=j.stream.getDict();auto proposed=old.shallowCopy();
            proposed.replaceKey("/BitsPerComponent",QPDFObjectHandle::newInteger(j.outputBpc));
            if(j.outputIndexed) {
                auto cs=QPDFObjectHandle::newArray();cs.appendItem(QPDFObjectHandle::newName("/Indexed"));
                cs.appendItem(j.base);cs.appendItem(QPDFObjectHandle::newInteger(j.outputPalette.size()/j.channels-1));
                cs.appendItem(QPDFObjectHandle::newString(j.outputPalette));proposed.replaceKey("/ColorSpace",cs);
            }
            auto parms=QPDFObjectHandle::newNull();
            if(j.outputPredictor==15) {
                parms=QPDFObjectHandle::newDictionary();
                parms.replaceKey("/Predictor",QPDFObjectHandle::newInteger(15));
                parms.replaceKey("/Columns",QPDFObjectHandle::newInteger(j.w));
                parms.replaceKey("/Colors",QPDFObjectHandle::newInteger(j.outputChannels));
                parms.replaceKey("/BitsPerComponent",QPDFObjectHandle::newInteger(j.outputBpc));
                proposed.replaceKey("/DecodeParms",parms);
            } else proposed.removeKey("/DecodeParms");
            proposed.replaceKey("/Filter",QPDFObjectHandle::newName("/FlateDecode"));
            proposed.replaceKey("/Length",QPDFObjectHandle::newInteger(j.packed.size()));
            // Existing indirect lookup objects stay alive if shared: do not
            // credit their potential GC. New inline lookup is fully charged.
            long long before=j.raw.size()+old.unparse().size(),after=j.packed.size()+proposed.unparse().size();
            if(after+64>=before) continue;
            j.stream.replaceStreamData(j.packed,QPDFObjectHandle::newName("/FlateDecode"),parms);
            auto d=j.stream.getDict();d.replaceKey("/BitsPerComponent",proposed.getKey("/BitsPerComponent"));
            if(j.outputIndexed) d.replaceKey("/ColorSpace",proposed.getKey("/ColorSpace"));
            j.stream.setFilterOnWrite(false);
            if(imagesOptimized) ++*imagesOptimized;if(bytesSaved) *bytesSaved+=before-after;
        }
        batch.clear();batchBytes=0;
    };
    for(auto obj:objects) {
        if(!obj.isStream()) continue;
        try {
            auto d=obj.getDict();if(!d.getKey("/Subtype").isNameAndEquals("/Image") || !filter_is_flate_only(d)
                || d.hasKey("/Decode") || d.hasKey("/Mask") || d.hasKey("/ImageMask")) continue;
            auto length=d.getKey("/Length");if(!length.isInteger() || length.getIntValue()<4096 || length.getIntValue()>(64<<20)) continue;
            auto width=d.getKey("/Width"),height=d.getKey("/Height"),bits=d.getKey("/BitsPerComponent");
            if(!width.isInteger() || !height.isInteger() || !bits.isInteger()) continue;
            auto w=width.getIntValue(),h=height.getIntValue(),bpc=bits.getIntValue();
            if(w<=0 || h<=0 || w>(16<<20) || h>(16<<20) || w*h>(16<<20) || (bpc!=1 && bpc!=2 && bpc!=4 && bpc!=8)) continue;
            FlateImageJob j;j.stream=obj;j.w=int(w);j.h=int(h);j.bpc=int(bpc);j.smask=masks.count(obj.getObjGen());
            auto cs=d.getKey("/ColorSpace");j.base=cs;
            if(cs.isArray() && cs.getArrayNItems()==4 && cs.getArrayItem(0).isNameAndEquals("/Indexed")) {
                if(j.smask) continue;
                j.indexed=true;j.base=cs.getArrayItem(1);
                auto count=cs.getArrayItem(2);if(!count.isInteger() || count.getIntValue()<0 || count.getIntValue()>255) continue;
                j.colors=int(count.getIntValue())+1;auto lookup=cs.getArrayItem(3);
                if(lookup.isString()) j.palette=lookup.getStringValue();
                else if(lookup.isStream()) {
                    Pl_Buffer buf("palette");Pl_Limit limit("palette-limit",&buf,768);
                    if(!lookup.pipeStreamData(&limit,nullptr,0,qpdf_dl_generalized,true,false)) continue;
                    std::unique_ptr<Buffer> b(buf.getBuffer());j.palette.assign(reinterpret_cast<char const*>(b->getBuffer()),b->getSize());
                } else continue;
                cs=j.base;
            }
            if(cs.isNameAndEquals("/DeviceGray")) j.channels=1;
            else if(cs.isNameAndEquals("/DeviceRGB")) j.channels=3;
            else if(cs.isArray() && cs.getArrayNItems()==2 && cs.getArrayItem(0).isNameAndEquals("/ICCBased")) {
                auto profile=cs.getArrayItem(1);if(!profile.isStream()) continue;
                auto n=profile.getDict().getKey("/N");if(!n.isInteger() || (n.getIntValue()!=1 && n.getIntValue()!=3)) continue;
                j.channels=int(n.getIntValue());
            } else continue; // CMYK (including ICC4) NEVER changes.
            if(j.smask && (!cs.isNameAndEquals("/DeviceGray") || j.channels!=1)) continue;
            j.paletteAllowed=cs.isName() && (j.channels==1 || j.channels==3);
            if(j.indexed && j.palette.size()<size_t(j.colors*j.channels)) continue;
            if(j.indexed) j.palette.resize(j.colors*j.channels);
            auto parms=d.getKey("/DecodeParms");
            if(parms.isArray() && parms.getArrayNItems()==1) parms=parms.getArrayItem(0);
            if(!parms.isNull() && !parms.isDictionary()) continue;
            if(parms.isDictionary()) {
                auto pred=parms.getKey("/Predictor");if(!pred.isNull() && !pred.isInteger()) continue;
                auto predictor=pred.isInteger()?pred.getIntValue():1;
                if(predictor!=1 && predictor!=2 && (predictor<10 || predictor>15)) continue;
                j.predictor=int(predictor);
                bool valid=true;
                for(auto const& kv:std::vector<std::pair<std::string,int>>{{"/Colors",j.indexed?1:j.channels},{"/Columns",j.w},{"/BitsPerComponent",j.bpc}}) {
                    auto v=parms.getKey(kv.first);
                    int def=kv.first=="/BitsPerComponent"?8:1;
                    if(j.predictor!=1 && ((v.isNull()?def:(v.isInteger()?v.getIntValue():-1))!=kv.second)) valid=false;
                }
                if(!valid) continue;
            }
            size_t estimate=size_t(j.w)*j.h*j.channels;
            if(!batch.empty() && batchBytes+estimate>(64u<<20)) flush();
            auto raw=obj.getRawStreamData();if(raw->getSize()<4096 || raw->getSize()>(64u<<20)) continue;
            j.raw.assign(reinterpret_cast<char const*>(raw->getBuffer()),raw->getSize());
            batchBytes+=estimate;batch.push_back(std::move(j));if(batch.size()>=16) flush();
        } catch(...) { continue; }
    }
    flush();return PDFCORE_OK;
    PDFCORE_GUARD_END(PDFCORE_ERR_INTERNAL)
}
