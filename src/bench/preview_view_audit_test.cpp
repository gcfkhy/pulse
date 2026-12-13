#include "../ui/markdown_view.h"
#include "../ui/math_layout.h"
#include "../ui/tree_view.h"
#include "../ui/table_view.h"
#include "../preview_host/tree_document.h"
#include <d3d11.h>
#include <objbase.h>
#include <xmllite.h>
#include <filesystem>
#include <fstream>
#include <cstdio>
#include <cmath>
using Microsoft::WRL::ComPtr;
static int TreeValueTests() {
    namespace fs = std::filesystem;
    const auto dir = fs::current_path() / L"bench_data" / (L"tree-values-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    if (!fs::create_directory(dir)) return 2;
    int failures = 0;
    auto check = [&](bool ok, const char* label) { printf("[%s] %s\n", ok ? "PASS" : "FAIL", label); failures += !ok; };
    pulse::ui::TreeView tree;
    bool cut = false;
    auto load = [&](const wchar_t* name, const std::string& text) {
        const auto file = dir / name;
        { std::ofstream out(file, std::ios::binary); out << text; }
        std::wstring payload;
        uint32_t bytes = 0;
        pulse::ipc::PreviewTextEncoding encoding{};
        if (!pulse::preview::MakeTreeDocument(file.wstring(), file.extension().wstring(), payload, bytes, cut, encoding)
            || !tree.SetPayload(payload) || tree.HasError() || !tree.HasData()) return false;
        tree.Reveal(0);
        return true;
    };
    check(load(L"before.xml", R"(<?xml version="1.0"?><!-- License --><root><item>data</item></root>)") &&
          tree.CurrentPath() == L"/root" && tree.CurrentValue().find(L"<item>") != std::wstring::npos &&
          tree.Source().find(L"License") != std::wstring::npos, "leading XML comment remains in source without hiding the root");
    check(load(L"after.xml", "<root><!-- inside --><item/></root><!-- after -->") &&
          tree.CurrentPath() == L"/root" && tree.CurrentValue().find(L"inside") != std::wstring::npos &&
          tree.CurrentValue().find(L"after") == std::wstring::npos, "only comments inside the root belong to its subtree");
    auto select = [&](std::wstring_view text) {
        const auto at = tree.PlainText().find(text);
        if (at == std::wstring::npos) return false;
        tree.Reveal(static_cast<uint32_t>(at));
        return true;
    };
    check(load(L"controls.json", R"({"ke\ry":"A\rB\nC\tD\\r"})") &&
          tree.CurrentValue().find(LR"("ke\ry": "A\rB\nC\tD\\r")") != std::wstring::npos &&
          select(L"ke\\ry") && tree.CurrentValue() == L"A\rB\nC\tD\\r",
          "JSON escape round trip preserves carriage returns in key and scalar");
    check(load(L"controls.xml", "<root title=\"a&#13;b&#10;c&#9;d\"/>") &&
          tree.CurrentValue().find(L"a&#13;b&#10;c&#9;d") != std::wstring::npos,
          "XML attribute control characters survive the shared transport");
    const std::wstring complete = std::wstring(450, L'A') + L'B';
    check(load(L"long.json", "{\"key\":\"" + std::string(450, 'A') + "B\"}") && !cut && !tree.Truncated() &&
          tree.CurrentValue().find(complete) != std::wstring::npos && select(L"key") &&
          tree.CurrentValue() == complete && tree.PlainText().find(L'\x2026') != std::wstring::npos,
          "long JSON scalar and parent copy in full while row stays bounded");
    check(load(L"long-key.json", "{\"" + std::string(450, 'k') + "Z\":" + std::string(450, '9') + "}") &&
          select(L"kkk") && tree.CurrentPath() == L"$." + std::wstring(450, L'k') + L'Z' &&
          tree.CurrentValue() == std::wstring(450, L'9'), "long key and number retain all digits");
    check(load(L"unicode.json", "{\"key\":\"" + std::string(399, 'a') + "\\ud83d\\ude42z\"}") &&
          select(L"key") && tree.CurrentValue().ends_with(L"\U0001f642z") &&
          tree.PlainText().find(static_cast<wchar_t>(0xd83d)) == std::wstring::npos,
          "row truncation keeps the surrogate pair intact in the copied value");
    check(load(L"source-limit.json", "{\"key\":\"" + std::string(70000, 'x') + "\"}") &&
          !cut && !tree.Truncated() && select(L"key") && tree.CurrentValue().size() == 70000 &&
          tree.ClearCurrent() && tree.CurrentValue().empty(),
          "shortened source is never copied as a complete document even when the tree fits");
    check(load(L"cut.json", "{\"ok\":{\"x\":1},\"partial\":[1,\"" +
          std::string(pulse::ipc::kPreviewMaxTableChars, 's') + "\"]}") && cut && tree.Truncated() &&
          tree.CurrentValue().empty() && select(L"partial") && tree.CurrentValue().empty() &&
          select(L"ok") && tree.CurrentValue().find(L"\"x\": 1") != std::wstring::npos &&
          tree.ClearCurrent() && tree.CurrentValue().empty(),
          "IPC limit blocks partial subtree and source copy but keeps completed siblings");
    fs::remove_all(dir);
    return failures ? 1 : 0;
}

int wmain(int argc, wchar_t** argv) {
    if (argc == 2 && std::wstring_view(argv[1]) == L"--tree-values") return TreeValueTests();
    int failures = 0;
    auto check = [&](bool ok, const char* label) { printf("[%s] %s\n", ok ? "PASS" : "FAIL", label); failures += !ok; };
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IDWriteFactory2> factory;
    HRESULT hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory2), reinterpret_cast<IUnknown**>(factory.GetAddressOf()));
    ComPtr<ID3D11Device> d3d;
    if (SUCCEEDED(hr)) hr = D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,nullptr,0,D3D11_SDK_VERSION,&d3d,nullptr,nullptr);
    ComPtr<IDXGIDevice> dxgi;
    if (SUCCEEDED(hr)) hr = d3d.As(&dxgi);
    ComPtr<ID2D1Device> device;
    if (SUCCEEDED(hr)) hr = D2D1CreateDevice(dxgi.Get(),nullptr,&device);
    ComPtr<ID2D1DeviceContext> dc;
    if (SUCCEEDED(hr)) hr = device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE,&dc);
    ComPtr<ID2D1Bitmap1> bitmap;
    if (SUCCEEDED(hr)) hr = dc->CreateBitmap(D2D1::SizeU(800,600),nullptr,0,D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET,D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,D2D1_ALPHA_MODE_PREMULTIPLIED)),&bitmap);
    check(SUCCEEDED(hr),"create offscreen WARP drawing target");
    if (FAILED(hr)) return 1;
    dc->SetTarget(bitmap.Get());
    pulse::ui::MarkdownView view;
    std::wstring payload = L"PULSEMD\t1\nT\t20\t0\t0\nR\n";
    for(int c=0;c<20;++c) payload += L"B\tt\t\t0\t0\t\tcell" + std::to_wstring(c) + L"\t\n";
    payload += L"E\n";
    check(view.SetPayload(payload,L"C:\\fixture.md"),"parse wide Markdown table");
    auto draw = [&] { dc->BeginDraw(); view.Draw(dc.Get(),factory.Get(),D2D1::RectF(0,0,300,300),pulse::ui::MakeTheme(false,D2D1::ColorF(0.2f,0.4f,0.8f)),false,1,nullptr,1,0,0,{}); return SUCCEEDED(dc->EndDraw()); };
    check(draw() && view.ScrollHorizontal(-100),"wide table has reachable horizontal range");
    const auto last = static_cast<uint32_t>(view.PlainText().find(L"cell19"));
    view.Reveal(last);
    check(draw(),"find reveal lays out last Markdown column");
    bool found = false;
    for (int y=0;y<200 && !found;++y) for(int x=0;x<300;++x) { uint32_t offset=0; if(view.HitTest(static_cast<float>(x),static_cast<float>(y),offset) && offset>=last && offset<last+6) {found=true;break;} }
    check(found,"last-column text remains reachable through production hit testing after reveal");
    check(view.SetPayload(L"PULSEMD\t1\nB\tp\t\t0\t0\t\t\U0001f600A e\u0301\t\n",L"C:\\unicode.md") && draw(),"layout surrogate and combining clusters");
    bool split_cluster=false;
    for(int y=0;y<100;++y) for(int x=0;x<300;++x) {
        uint32_t offset=0;
        if(view.HitTest(static_cast<float>(x),static_cast<float>(y),offset) && (offset==1 || offset==5)) split_cluster=true;
    }
    check(!split_cluster,"production Markdown hit testing never splits UTF-16 or combining clusters");
    pulse::ui::TableView table;
    check(table.SetPayload(L"PULSETBL\t1\nS\tcsv\tHeader only\t1\t1\t0\tcomma\t1\nR\tNeedle\n"),"parse header-only CSV");
    ComPtr<ID2D1Bitmap1> readback;
    hr=dc->CreateBitmap(D2D1::SizeU(800,600),nullptr,0,D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ|D2D1_BITMAP_OPTIONS_CANNOT_DRAW,D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,D2D1_ALPHA_MODE_PREMULTIPLIED)),&readback);
    auto table_hash=[&](bool match) {
        dc->BeginDraw();dc->Clear(D2D1::ColorF(D2D1::ColorF::White));
        table.Draw(dc.Get(),factory.Get(),D2D1::RectF(0,0,300,300),pulse::ui::MakeTheme(false,D2D1::ColorF(0.2f,0.4f,0.8f)),false,1,D2D1::ColorF(D2D1::ColorF::White),match?std::vector<pulse::ui::TableView::Highlight>{{0,6,true}}:std::vector<pulse::ui::TableView::Highlight>{});
        if(FAILED(dc->EndDraw())||!readback||FAILED(readback->CopyFromBitmap(nullptr,bitmap.Get(),nullptr)))return uint64_t{0};
        D2D1_MAPPED_RECT mapped{};if(FAILED(readback->Map(D2D1_MAP_OPTIONS_READ,&mapped)))return uint64_t{0};
        uint64_t hash=1469598103934665603ull;
        for(UINT y=0;y<300;++y)for(UINT x=0;x<1200;++x){hash^=mapped.bits[y*mapped.pitch+x];hash*=1099511628211ull;}
        readback->Unmap();return hash;
    };
    const auto plain_header=table_hash(false),matched_header=table_hash(true);
    check(plain_header && matched_header && plain_header!=matched_header,"header-only CSV find match visibly changes pinned-header pixels");
    ComPtr<IDWriteFontCollection> fonts; ComPtr<IDWriteFontFamily> family; ComPtr<IDWriteFont> font; ComPtr<IDWriteFontFace> face;
    UINT32 index=0; BOOL exists=FALSE;
    factory->GetSystemFontCollection(&fonts); fonts->FindFamilyName(L"Cambria Math",&index,&exists);
    if(exists) { fonts->GetFontFamily(index,&family); family->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL,DWRITE_FONT_STRETCH_NORMAL,DWRITE_FONT_STYLE_NORMAL,&font); font->CreateFontFace(&face); }
    check(face != nullptr,"Cambria Math available for physical spacing regression");
    if(face) {
        auto syntax=pulse::ui::ParseMathSyntax(L"a\\hspace{10pt}b");
        auto baseline=pulse::ui::ParseMathSyntax(L"ab");
        auto metrics=pulse::ui::math::ReadFontMathMetrics(face.Get());
        for(float scale: {1.0f,1.5f,2.0f}) {
            pulse::ui::math::FormulaLayout box, base;
            const bool ordinary = baseline && pulse::ui::math::BuildMathLayout(factory.Get(),face.Get(),metrics,baseline.root,16*scale,false,base,scale);
            check(ordinary && syntax && pulse::ui::math::BuildMathLayout(factory.Get(),face.Get(),metrics,syntax.root,16*scale,false,box,scale) && std::abs(box.width-base.width-10*96/72.27f*scale)<0.05f,"explicit pt spacing follows production device scale");
        }
    }
    const auto file=std::filesystem::current_path()/L"bench_data"/(L"xml-attribute-audit-"+std::to_wstring(GetCurrentProcessId())+L".xml");
    {std::ofstream out(file); out << "<root title=\"A&amp;B &quot;quoted&quot; &lt;x&gt;\" tab=\"&#9;\"><child/></root>";}
    std::wstring tree_payload; uint32_t bytes=0;bool cut=false;pulse::ipc::PreviewTextEncoding encoding{};
    pulse::ui::TreeView tree;
    bool parsed=pulse::preview::MakeTreeDocument(file.wstring(),L".xml",tree_payload,bytes,cut,encoding) && tree.SetPayload(tree_payload);
    tree.Reveal(0); const auto copied=tree.CurrentValue();
    ComPtr<IStream> stream;
    ComPtr<IXmlReader> reader;
    bool semantic = SUCCEEDED(CreateStreamOnHGlobal(nullptr,TRUE,&stream));
    if (semantic) {
        const wchar_t bom = 0xfeff;
        semantic = SUCCEEDED(stream->Write(&bom,sizeof(bom),nullptr)) && SUCCEEDED(stream->Write(copied.data(),static_cast<ULONG>(copied.size()*sizeof(wchar_t)),nullptr));
        LARGE_INTEGER start{};stream->Seek(start,STREAM_SEEK_SET,nullptr);
        semantic = semantic && SUCCEEDED(CreateXmlReader(__uuidof(IXmlReader),reinterpret_cast<void**>(reader.GetAddressOf()),nullptr)) && SUCCEEDED(reader->SetInput(stream.Get()));
    }
    XmlNodeType type{};
    if (semantic) {
        while (reader->Read(&type)==S_OK && type!=XmlNodeType_Element) {}
        const wchar_t* value = nullptr;UINT length = 0;
        semantic = type==XmlNodeType_Element && reader->MoveToAttributeByName(L"title",nullptr)==S_OK && reader->GetValue(&value,&length)==S_OK && std::wstring_view(value,length)==L"A&B \"quoted\" <x>";
        reader->MoveToElement();
        semantic = semantic && reader->MoveToAttributeByName(L"tab",nullptr)==S_OK && reader->GetValue(&value,&length)==S_OK && std::wstring_view(value,length)==L"\t";
    }
    check(parsed && semantic,"independent XmlLite parses copied subtree with equivalent escaped attribute values");
    std::error_code ec;std::filesystem::remove(file,ec);
    dc->SetTarget(nullptr);
    CoUninitialize();
    return failures ? 1 : 0;
}
