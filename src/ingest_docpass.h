#pragma once
#if !defined( CODECORTEX_INGEST_TU )
#error "ingest_docpass.h is a SECTION of src/ingest.cpp's translation unit - include it only from ingest.cpp (see the ingest-family split note there)"
#endif

#include "infra/emit.h" // rw::emitTo / emitRaw / formatTo — THE emitter and its siblings

// ingest_docpass.h — the P1-B doc post-pass, moved VERBATIM out of ingest() in the 2026-08-30
// decomposition: the markitdown-bridge byte cache and the parallel extract + deterministic merge
// that turns every collected document file (notebook/html/csv/…) into a docText override plus one
// whole-file Section node. Runs OUTSIDE the parse cache and is a pure function of the bytes, so a
// warm run reproduces it byte-for-byte. Same contract as every ingest_*.h: reopens `namespace rw`
// and the unnamed namespace inside it — one TU, one unnamed namespace, internal linkage unchanged,
// zero new API surface — under the CODECORTEX_INGEST_TU guard.

namespace rw
{

// Publish `text` as the doc bridge cache blob, best effort. The temp is created through the shared exclusive
// no-follow helper (rw::pathguard::createExclTempFile), whose RAII holder removes it unless commit() renamed it;
// `.tmp` stays in the name so a residue glob still matches, and fdopen keeps the fwrite/fclose shape. A failed
// create, write or rename keeps the extracted text and discloses that the cache was not written.
inline void publishDocBridgeBlob( const std::string& bridgeBlobPath, std::uint32_t tmpKey, const std::string& text )
{
    rw::pathguard::ExclTempFile temp  = rw::pathguard::createExclTempFile( bridgeBlobPath + ".tmp" + std::to_string( tmpKey ) + ".", "", 0666 );
    const int                   rawFd = temp.ok() ? temp.releaseFd() : -1;
    std::FILE*                  fp    = rawFd >= 0 ? os::fdopen( rawFd, "wb" ) : nullptr;
    if( fp == nullptr )
    {
        if( rawFd >= 0 )
        {
            os::close( rawFd );
        }
        DISCLOSE( Diagnostics::answerUnchanged, "the doc text is kept for this run: only the bridge cache is not written",
                  "ingest: doc bridge cache could not create its temp file — the text is kept, the cache is not written" );
        return;
    }
    const bool wroteAll = std::fwrite( text.data(), 1, text.size(), fp ) == text.size();
    const bool closed   = std::fclose( fp ) == 0;
    if( !wroteAll || !closed )
    {
        DISCLOSE( Diagnostics::answerUnchanged, "the doc text is kept for this run: only the bridge cache is not written",
                  "ingest: doc bridge cache write failed — the text is kept, the cache is not written" );
        return;
    }
    if( !temp.commit( bridgeBlobPath ) )
    {
        DISCLOSE( Diagnostics::answerUnchanged, "the doc text is kept for this run: only the bridge cache is not written",
                  "ingest: doc bridge cache rename failed — the text is kept, the cache is not written" );
    }
}

// =====================================================================================
// The markitdown-bridge doc cache, lifted out of ingest()'s doc post-pass worker (that function is
// already the file's largest — the logic reads better named). A doc that needs the BRIDGE
// (pdf/docx/pptx/xlsx) costs a popen + a Python-CLI start per file (~seconds), and the post-pass
// reruns every invocation by design — so on a machine WITH markitdown installed every warm run paid
// it (measured: 3.2 s wall, ~1 ms task-clock, for the two present/ decks). The extraction is a pure
// function of the file BYTES, so bridge results are cached under the shared cache dir keyed by
// content hash; the "codecortex-" prefix keeps eviction inside the existing family sweep (whose
// age+size caps also bound a markitdown UPGRADE's staleness — the input-bytes key alone would never
// notice one). An EMPTY extraction is never cached: "" means markitdown absent or errored — a fact
// about the machine, not the bytes. Hand-rolled kinds (ipynb/html/csv) stay uncached (microseconds);
// cacheEnabled=false (--no-cache) bypasses the sidecar entirely. tmpKey keeps concurrent workers'
// unpublished temp files distinct; the publish itself is a whole-file rename, so a concurrent
// reader sees every byte or none.
inline std::string docTextViaBridgeCache( const std::string& path, const std::string& ext, bool cacheEnabled, std::uint32_t tmpKey )
{
    std::string text;
    std::string bridgeBlobPath;
    if( cacheEnabled && docparse::docKindOf( ext ) == docparse::DocKind::Markitdown )
    {
        if( const std::optional<std::string> docBytes = docparse::detail::readWholeFile( path ) )
        {
            char blobName[ 64 ];
            rw::formatTo( blobName, sizeof( blobName ), "codecortex-docmd-{:016x}.bin",
                           static_cast<unsigned long long>( fnv1a64( *docBytes ) ) );
            bridgeBlobPath = quality::resolveCacheBlobPath( quality::cacheDirLadder(), blobName );
            text = docparse::detail::readWholeFile( bridgeBlobPath ).value_or( std::string() );   // miss ⇒ text stays empty
        }
    }
    if( text.empty() )
    {
        text = docparse::parseDocFile( path, ext );
        if( !text.empty() && !bridgeBlobPath.empty() )
        {
            publishDocBridgeBlob( bridgeBlobPath, tmpKey, text );
        }
    }
    return text;
}

namespace
{

// ── documents with structure: the markitdown bridge (pdf/docx/pptx/xlsx) returns MARKDOWN text, so it goes
//    through the same Markdown lane as a .md file. Every heading (a Word heading, a PowerPoint slide title,
//    an Excel sheet name) becomes its own Section, scoped under its parent heading, and backticked names
//    become doc→code links — instead of ONE whole-file Section the assistant has to read in full. Spans are
//    byte offsets into the extracted text, which is the file's docText override, so fetch_body and the
//    lexical scorer read the section from the same text. Same memory-safety guard as the .md lane
//    (mdNestsTooDeep). Returns false (caller keeps the whole-file Section) when the text cannot be parsed.
//    Pure function of the text ⇒ a warm run reproduces it byte-for-byte.
// ── large tables in converted documents: markitdown turns every Excel sheet (and every big Word/PDF/PowerPoint
//    table) into a full Markdown table, so one sheet section could carry thousands of rows the assistant then
//    reads in full. A table with more than kDocTableCompactAbove data rows keeps its header and its first
//    kDocTableKeepRows rows, followed by one line saying how many rows were left out — the same idea as the CSV
//    extractor (columns + a sample). Pure function of the text ⇒ deterministic; the bridge cache keeps the
//    full text, so changing these limits needs no cache bump.
inline constexpr std::size_t kDocTableKeepRows     = 10;
inline constexpr std::size_t kDocTableCompactAbove = 20;

inline bool isDocTableLine( std::string_view line ) noexcept
{
    std::size_t i = 0;
    while( i < line.size() && ( line[ i ] == ' ' || line[ i ] == '\t' ) )
    {
        ++i;
    }
    return i < line.size() && line[ i ] == '|';
}

inline std::string compactDocTables( const std::string& text )
{
    std::string       out;
    out.reserve( text.size() );
    const std::size_t n   = text.size();
    std::size_t       pos = 0;
    while( pos < n )
    {
        std::size_t eol = text.find( '\n', pos );
        if( eol == std::string::npos )
        {
            eol = n;
        }
        const std::size_t next = eol < n ? eol + 1 : n;
        if( !isDocTableLine( std::string_view( text.data() + pos, eol - pos ) ) )
        {
            out.append( text, pos, next - pos );
            pos = next;
            continue;
        }
        // one table block: consecutive table lines, each kept as [start, end-including-newline)
        std::vector<std::pair<std::size_t, std::size_t>> rows;
        std::size_t p = pos;
        while( p < n )
        {
            std::size_t e = text.find( '\n', p );
            if( e == std::string::npos )
            {
                e = n;
            }
            if( !isDocTableLine( std::string_view( text.data() + p, e - p ) ) )
            {
                break;
            }
            const std::size_t rowEnd = e < n ? e + 1 : n;
            rows.emplace_back( p, rowEnd );
            p = rowEnd;
        }
        const std::size_t headRows = rows.size() >= 2 ? 2 : rows.size();   // header + |---| separator
        const std::size_t dataRows = rows.size() - headRows;
        if( dataRows > kDocTableCompactAbove )
        {
            for( std::size_t r = 0; r < headRows + kDocTableKeepRows; ++r )
            {
                out.append( text, rows[ r ].first, rows[ r ].second - rows[ r ].first );
            }
            if( !out.empty() && out.back() != '\n' )
            {
                out.push_back( '\n' );
            }
            out += "\n(" + std::to_string( dataRows - kDocTableKeepRows ) + " more rows not shown; "
                 + std::to_string( dataRows ) + " rows in total)\n\n";
        }
        else
        {
            out.append( text, pos, p - pos );
        }
        pos = p;
    }
    return out;
}

inline bool sectionizeDocText( TSParser* mdParser, std::uint32_t fileId, const std::string& text, std::string_view stem,
                               std::vector<RawDef>& defs, std::vector<RawRef>& refs )
{
    if( mdParser == nullptr || text.empty() || mdNestsTooDeep( text ) )
    {
        return false;
    }
    TreeGuard tree( parseTree( mdParser, text ) );
    if( tree.get() == nullptr )
    {
        return false;
    }
    extractMarkdown( fileId, text, stem, ts_tree_root_node( tree.get() ), defs, refs );
    return !defs.empty();
}

// ── doc post-pass (P1-B): for every collected document file (notebook/html/csv/…), extract its text and
//    record it as the docText override + add its Section nodes so the doc is rankable + recall-able: one per
//    heading for bridge documents (sectionizeDocText above), else ONE whole-file Section. Runs OUTSIDE the
//    parse cache (after saveCache, before id-assignment) and is a pure function of the bytes, so a WARM run
//    reproduces it byte-for-byte — the determinism contract holds for docs too.
inline void runDocPostPass( IngestResult& result, std::vector<RawDef>& rawDefs, std::vector<RawRef>& rawRefs,
                            bool cacheEnabled, bool captureValueUses )
{
    PROFILE_SCOPE_DESCRIBE( "ingest: doc post-pass (extract notebooks/html/csv)" );

    // A4-P5 (PROFILE.md P3): parseDocFile re-extracts html/csv/ipynb from scratch every run and was the
    // ~81 ms serial main-thread tail of the warm path. It is a PURE function of the file bytes, so the
    // extractions are mutually independent → parallelize across the same worker pool shape used above,
    // then MERGE deterministically in ascending-fileId order. The merge (docText[fid] + rawDefs.push) is
    // single-threaded and order-fixed, so a WARM run reproduces the map byte-for-byte (determinism holds).

    // 1) collect the doc files (cheap sequential scan) — indices stay ascending, so the merge is ordered.
    std::vector<std::uint32_t> docIds;
    for( std::uint32_t fid = 0; fid < result.files.size(); ++fid )
    {
        if( docparse::isDocExtension( lowerExtensionOf( result.files[ fid ] ) ) )
        {
            docIds.push_back( fid );
        }
    }

    // 2) extract in parallel, storing each result at its OWN slot (no cross-thread sharing of a slot →
    //    order-independent). A per-doc `hasText` gate distinguishes "not extractable" (skip) from empty.
    const std::size_t ndocs = docIds.size();
    std::vector<std::string> docTextOut( ndocs );
    std::vector<char>        docHasText( ndocs, 0 );
    std::vector<RawDefLex>   docLex( ndocs );        // B0.2: per-doc Section stats (rich only), own slot per worker
    std::vector<std::vector<RawDef>> docSecDefs( ndocs );   // per-heading Sections (bridge docs), own slot per worker
    std::vector<std::vector<RawRef>> docSecRefs( ndocs );   // their doc links, own slot per worker
    if( ndocs > 0 )
    {
        unsigned hwDoc = std::thread::hardware_concurrency();
        if( hwDoc == 0 )
        {
            hwDoc = 1;
        }
        const unsigned nDocThreads = static_cast<unsigned>( std::min<std::size_t>( hwDoc, ndocs ) );
        std::atomic<std::size_t> nextDoc{ 0 };
        std::vector<std::thread> docPool;
        docPool.reserve( nDocThreads );
        for( unsigned t = 0; t < nDocThreads; ++t )
        {
            docPool.emplace_back( [ & ]() noexcept
            {
                // B0.2: doc Sections are indexed by their EXTRACTED text (docText override), so their
                // stats come from that text — computed here, in the worker that owns the slot, so the
                // stats path never needs docText at query time either. Pure function of the bytes.
                HashMap<std::uint64_t, std::uint32_t> docLexScratch;
                if( captureValueUses )
                {
                    docLexScratch.reserve( 1024 );
                }
                // One Markdown parser per worker for sectionizeDocText; null ⇒ every doc keeps its whole-file node.
                ParserGuard       mdPg;
                const TSLanguage* mdLang   = tree_sitter_markdown();
                TSParser*         mdParser = ( mdPg.p != nullptr && mdLang != nullptr && grammarAbiOk( mdLang )
                                               && ts_parser_set_language( mdPg.p, mdLang ) ) ? mdPg.p : nullptr;
                for( ;; )
                {
                    const std::size_t di = nextDoc.fetch_add( 1, std::memory_order_relaxed );
                    if( di >= ndocs )
                    {
                        break;
                    }
                    try   // per-file degrade — a throw escaping a worker thread would std::terminate
                    {
                        const std::uint32_t fid = docIds[ di ];
                        const std::string   ext = lowerExtensionOf( result.files[ fid ] );

                        std::string text = docTextViaBridgeCache( result.files[ fid ], ext, cacheEnabled, fid );
                        if( !text.empty() && docparse::docKindOf( ext ) == docparse::DocKind::Markitdown )
                        {
                            text = compactDocTables( text );   // big sheets/tables: header + first rows + a count
                            const std::string stem = fs::path( result.files[ fid ] ).stem().string();
                            if( sectionizeDocText( mdParser, fid, text, stem, docSecDefs[ di ], docSecRefs[ di ] ) )
                            {
                                if( captureValueUses )
                                {
                                    for( RawDef& sd : docSecDefs[ di ] )
                                    {
                                        buildDefLexStats( text, sd.startByte, sd.endByte, docLexScratch, sd.lex );
                                    }
                                }
                            }
                            else
                            {   // unparseable: drop any partial output, keep the whole-file Section below
                                docSecDefs[ di ].clear();
                                docSecRefs[ di ].clear();
                            }
                        }
                        if( !text.empty() )
                        {
                            if( captureValueUses && docSecDefs[ di ].empty() )
                            { // whole-file Section span [0, len) — same span the RawDef gets below
                                buildDefLexStats( text, 0, std::uint32_t( text.size() ), docLexScratch, docLex[ di ] );
                            }
                            docTextOut[ di ] = std::move( text );
                            docHasText[ di ] = 1;
                        }
                    }
                    catch( ... )
                    {
                        DISCLOSE( "ingest: doc post-pass worker exception on a file — skipped" );
                    }
                }
            } );
        }
        for( std::thread& th : docPool )
        {
            th.join();
        }
    }

    // 3) deterministic merge in ascending-fileId order (docIds is already ascending).
    for( std::size_t di = 0; di < ndocs; ++di )
    {
        if( !docHasText[di] )
        { // not extractable (e.g. markitdown absent) → skip
            continue;
        }
        const std::uint32_t fid = docIds[ di ];
        const std::uint32_t len = static_cast<std::uint32_t>( docTextOut[ di ].size() );
        result.docText[ fid ] = std::move( docTextOut[ di ] );

        // bridge document with headings: its per-heading Sections (they include the whole-file node) + links
        if( !docSecDefs[ di ].empty() )
        {
            for( RawDef& sd : docSecDefs[ di ] )
            {
                rawDefs.push_back( std::move( sd ) );
            }
            for( RawRef& sr : docSecRefs[ di ] )
            {
                rawRefs.push_back( std::move( sr ) );
            }
            continue;
        }

        // whole-file Section node (mirrors the markdown file-node). lang=Markdown ⇒ docs-only recall +
        // the Section down-weight; span [0,len) so the lexical scorer indexes the whole extracted body.
        RawDef d;
        d.fileId    = fid;
        d.line      = 1;
        d.startByte = 0;
        d.endByte   = len;
        d.kind      = SymKind::Section;
        d.lang      = Lang::Markdown;
        d.name      = fs::path( result.files[ fid ] ).stem().string();
        d.lex       = std::move( docLex[ di ] );   // B0.2: stats over the extracted text (empty on lean runs)
        rawDefs.push_back( std::move( d ) );
    }
}

}   // namespace

}   // namespace rw
