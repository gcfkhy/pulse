#include "../index/index_engine.h"
#include "../index/index_query.h"
#include <algorithm>
#include <cstdio>
namespace pulse::index {
struct EngineTestAccess {
    static void Clear(Engine& engine) { engine.InvalidateFilterLocked(); }
};
}
int main() {
    using namespace pulse::index;
    int failed = 0;
    auto check = [&](bool ok, const char* label) { printf("[%s] %s\n", ok ? "PASS" : "FAIL", label); failed += !ok; };
    Engine engine;
    for (const auto& name : {L"paper.pdf", L"other.png", L"foo", L"foobar", L"1.txt", L"12.txt", L"中国.txt", L"123.txt"})
        engine.AddForTest(std::wstring(L"C:\\query-fixture\\") + name, name, false, 5);
    const std::vector<std::pair<std::wstring, std::wstring>> transitions = {
        {L"ext:p", L"ext:pdf"}, {L"size:<1", L"size:<10"}, {L"\"foo", L"\"foobar"},
        {L"!1", L"!12"}, {L"ext:pdf;p", L"ext:pdf;png"}, {L"\"foo", L"\"foo\""},
        {L"foo?", L"foo*"}, {L"foo", L"foo | paper"}, {L"size:1", L"size:10"},
        {L"dm:2026-01", L"dm:2026-01-01"}, {L"z", L"zh"}, {L"!zh", L"!zhong"},
        {L"1", L"12"}, {L"中", L"中国"}, {L"1 nopinyin:", L"12 nopinyin:"}
    };
    for (const auto& [before, after] : transitions) {
        Query q; q.limit = 1000; q.rank = false; q.needle = before;
        EngineTestAccess::Clear(engine);
        (void)engine.Search(q);
        q.needle = after;
        const auto incremental = engine.Search(q);
        EngineTestAccess::Clear(engine);
        const auto cold = engine.Search(q);
        auto paths = [](const SearchResult& result) {
            std::vector<std::wstring> out;
            for (const auto& hit : result.hits) out.push_back(hit.path);
            std::sort(out.begin(), out.end()); return out;
        };
        check(incremental.total == cold.total && paths(incremental) == paths(cold), "incremental query equals cold Engine::Search");
    }
    for (const auto& text : {L"ext:pdf", L"size:<10", L"!12", L"\"foobar"}) {
        EngineTestAccess::Clear(engine);
        for (size_t length = 1; length <= std::wstring_view(text).size(); ++length) {
            Query q; q.needle = std::wstring(text, length); q.limit = 1000; q.rank = false;
            const auto incremental = engine.Search(q);
            Engine cold;
            for (const auto& name : {L"paper.pdf", L"other.png", L"foo", L"foobar", L"1.txt", L"12.txt", L"中国.txt", L"123.txt"})
                cold.AddForTest(std::wstring(L"C:\\query-fixture\\") + name, name, false, 5);
            const auto expected = cold.Search(q);
            check(incremental.total == expected.total && std::equal(incremental.hits.begin(), incremental.hits.end(),
                expected.hits.begin(), expected.hits.end(), [](const Hit& a, const Hit& b) { return a.path == b.path; }),
                "every typed prefix equals an independent cold query");
        }
    }
    check(QueryCanNarrow(L"1", L"12"), "positive literal substring extension remains optimized");
    check(QueryCanNarrow(L"中", L"中国"), "literal Unicode extension remains optimized");
    check(!QueryCanNarrow(L"\"foo", L"\"foobar"), "exact name replacement cannot narrow");
    check(!QueryCanNarrow(L"!1", L"!12"), "extending exclusion cannot narrow");
    check(!QueryCanNarrow(L"ext:p", L"ext:pdf"), "extension filter cannot narrow by textual prefix");
    check(!QueryCanNarrow(L"size:<1", L"size:<10"), "expanding numeric bound cannot narrow");

    Engine filters;
    const std::wstring base = L"C:\\query-fixture\\";
    struct Entry { std::wstring relative; bool directory; };
    const Entry entries[] = {{L"draft.txt", false}, {L"draft-dir", true}, {L"docs", true},
        {L"docs\\inside", true}, {L"docs\\inside\\final.txt", false}, {L"docs2", true}};
    for (const auto& item : entries)
        filters.AddForTest(base + item.relative, item.relative.substr(item.relative.rfind(L'\\') + 1),
                           item.directory, item.directory ? 0 : 5);
    auto verify = [&](const wchar_t* text, std::initializer_list<std::wstring_view> expected, const char* label) {
        const auto parsed = ParseQuery(text);
        Query q; q.needle = text; q.rank = false; q.limit = 100;
        const auto result = filters.Search(q);
        bool correct = parsed.groups.size() == 1 && parsed.groups.front().size() == 1;
        for (const auto& item : entries) {
            const auto path = base + item.relative;
            const auto name = path.substr(path.rfind(L'\\') + 1);
            const bool wanted = std::find(expected.begin(), expected.end(), name) != expected.end();
            const bool indexed = std::any_of(result.hits.begin(), result.hits.end(),
                [&](const Hit& hit) { return hit.path == path; });
            correct = correct && indexed == wanted &&
                MatchTerm(path, name, item.directory, item.directory ? 0 : 5, 0, parsed.groups.front().front()) == wanted;
        }
        check(correct, label);
    };
    verify(L"file:draft", {L"draft.txt"}, "named files only");
    verify(L"!file:draft", {L"draft-dir", L"docs", L"inside", L"final.txt", L"docs2"}, "exclude only matching files");
    verify(L"folder:draft", {L"draft-dir"}, "named directories only");
    verify(L"!folder:draft", {L"draft.txt", L"docs", L"inside", L"final.txt", L"docs2"}, "exclude only matching directories");
    verify(L"!type:folder", {L"draft.txt", L"final.txt"}, "negated folder type returns files");
    verify(L"!file:", {L"draft-dir", L"docs", L"inside", L"docs2"}, "negated bare file returns directories");
    verify(L"path:docs\\inside", {L"inside", L"final.txt"}, "relative path spans components");
    verify(L"path:DOCS/Inside", {L"inside", L"final.txt"}, "path ignores slash direction and case");
    verify(L"path:*docs\\inside*", {L"inside", L"final.txt"}, "wildcard still matches the full path");
    verify(L"!path:C:\\query-fixture\\docs", {L"draft.txt", L"draft-dir", L"docs2"}, "exclude subtree at directory boundary");
    verify(L"!path:\\\\?\\C:\\query-fixture\\docs\\", {L"draft.txt", L"draft-dir", L"docs2"}, "extended excluded path with trailing slash");
    const auto unc = ParseQuery(LR"(!path:"\\server\share\my docs")");
    check(unc.groups.size() == 1 && unc.groups.front().size() == 1 &&
          !MatchTerm(LR"(\\?\UNC\server\share\my docs\a)", L"a", false, 1, 0, unc.groups.front().front()) &&
          MatchTerm(LR"(\\server\share\my docs2\a)", L"a", false, 1, 0, unc.groups.front().front()),
          "UNC exclusion handles long paths and same-prefix siblings");
    return failed ? 1 : 0;
}
