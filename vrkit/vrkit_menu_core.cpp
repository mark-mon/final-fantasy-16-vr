#include "vrkit_menu_core.h"
#include "vrkit_options.h"
#include <windows.h>
#include <vector>
#include <algorithm>
#include <cfloat>
#include "imgui.h"

namespace vrkit { namespace menu { namespace core {

namespace {
Settings g_s;
ImGuiContext* g_im = nullptr;
ImFont* g_body = nullptr;      // body text
ImFont* g_heading = nullptr;   // Ornate theme: serif for the title, tabs and key hints (null: body font)
float g_headingPx = 0.f;       // size the heading font was rasterised at
bool g_open = false;
int g_page = 0, g_sel = 0;
LARGE_INTEGER g_qpf, g_last;

std::vector<int> PageItems(int page) {
    auto& opts = Options::Get().All();
    auto pages = Options::Get().Pages();
    std::vector<int> r;
    if (pages.empty()) return r;
    page = (std::min)(page, (int)pages.size() - 1);
    for (int k = 0; k < (int)opts.size(); ++k)
        if (opts[k].page == pages[page] && (!opts[k].visible || opts[k].visible())) r.push_back(k);
    return r;
}

void Close() {
    g_open = false;
    input::SetBlocking(false);
    if (Options::Get().Dirty() && !g_s.configPath.empty()) {
        if (Options::Get().Save(g_s.configPath)) Log("vrkit: settings saved");
    }
}

void Navigate(uint32_t b) {
    auto pages = Options::Get().Pages();
    if (pages.empty()) return;
    if (b & input::PagePrev) { g_page = (g_page + (int)pages.size() - 1) % (int)pages.size(); g_sel = 0; }
    if (b & input::PageNext) { g_page = (g_page + 1) % (int)pages.size(); g_sel = 0; }
    auto items = PageItems(g_page);
    if (items.empty()) return;
    int n = (int)items.size();
    if (b & input::Up) g_sel = (g_sel + n - 1) % n;
    if (b & input::Down) g_sel = (g_sel + 1) % n;
    g_sel = (std::min)(g_sel, n - 1);
    Option& o = Options::Get().All()[items[g_sel]];
    if (b & input::Left) Options::Get().Step(o, -1);
    if (b & input::Right) Options::Get().Step(o, +1);
    if (b & input::Accept) Options::Get().Activate(o);
    if (b & input::Reset) Options::Get().Reset(o);
}
} // namespace

bool InitImGui(const Settings& s) {
    if (g_im) return true;
    g_s = s;
    input::Configure(s.input);
    input::InstallHooks();
    IMGUI_CHECKVERSION();
    g_im = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_im);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; io.LogFilename = nullptr;
    io.DisplaySize = ImVec2((float)s.texW, (float)s.texH);
    // a clear UI font from Windows at the requested size; ImGui's built-in font as fallback
    float os = s.fontOversample > 0 ? s.fontOversample : 1.f;
    ImFont* f = nullptr;
    wchar_t win[MAX_PATH]; char path[MAX_PATH * 2];
    if (GetWindowsDirectoryW(win, MAX_PATH)) {
        for (const wchar_t* name : { L"\\Fonts\\segoeui.ttf", L"\\Fonts\\arial.ttf" }) {
            std::wstring p = std::wstring(win) + name;
            WideCharToMultiByte(CP_UTF8, 0, p.c_str(), -1, path, sizeof(path), nullptr, nullptr);
            if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES && (f = io.Fonts->AddFontFromFileTTF(path, s.fontPx * os))) break;
        }
    }
    if (!f) { ImFontConfig fc; fc.SizePixels = s.fontPx * os; f = io.Fonts->AddFontDefault(&fc); }
    g_body = f;
    g_heading = nullptr;
    if (s.theme == Settings::Theme::Ornate && GetWindowsDirectoryW(win, MAX_PATH)) {
        g_headingPx = s.fontPx * 1.35f;   // largest heading size; smaller uses scale this down (stays sharp)
        for (const std::wstring& name : s.headingFonts) {
            std::wstring p = std::wstring(win) + L"\\Fonts\\" + name;
            WideCharToMultiByte(CP_UTF8, 0, p.c_str(), -1, path, sizeof(path), nullptr, nullptr);
            if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES && (g_heading = io.Fonts->AddFontFromFileTTF(path, g_headingPx * os))) {
                Log("vrkit: menu heading font %ls", name.c_str());
                break;
            }
        }
    }
    io.FontDefault = g_body;
    io.FontGlobalScale = 1.f / os;
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowBorderSize = 0.f; st.WindowPadding = ImVec2(0, 0);
    if (s.theme == Settings::Theme::Ornate) {
        st.WindowRounding = 0.f;                                   // the panel is painted by BuildOrnate
        st.Colors[ImGuiCol_WindowBg] = ImVec4(0, 0, 0, 0);
    } else {
        st.WindowRounding = 14.f;
        st.Colors[ImGuiCol_WindowBg] = ImVec4(0.07f, 0.08f, 0.11f, s.backgroundAlpha);
    }
    QueryPerformanceFrequency(&g_qpf); QueryPerformanceCounter(&g_last);
    return true;
}

void ShutdownImGui() {
    if (g_im) { ImGui::DestroyContext(g_im); g_im = nullptr; }
    g_open = false;
}

const Settings& Get() { return g_s; }

bool UpdateInput() {
    if (!g_im) return false;
    static int rehook = 0;
    if ((++rehook % 300) == 1) input::InstallHooks();   // the game may load XInput late
    uint32_t b = input::Poll();
    if (b & input::Toggle) { if (g_open) Close(); else { g_open = true; input::SetBlocking(true); } b &= ~input::Toggle; }
    else if (g_open && (b & input::Back)) { Close(); return false; }
    if (!g_open) return false;
    Navigate(b);
    ImGui::SetCurrentContext(g_im);
    return true;
}

// ------------------------------------------------------------------------------------------------ Ornate theme
namespace {
// FF16-style palette: warm near-black panel, parchment text, muted gold accents.
const ImU32 kCream = IM_COL32(236, 229, 214, 255), kDim = IM_COL32(150, 142, 128, 255), kGold = IM_COL32(205, 174, 112, 255),
            kGoldSoft = IM_COL32(205, 174, 112, 110), kGoldFaint = IM_COL32(205, 174, 112, 45), kWarn = IM_COL32(222, 150, 90, 255);

// Hairline that fades out towards both ends (FF16's dividers).
void FadeLine(ImDrawList* dl, float x0, float x1, float y, ImU32 col, float th = 1.5f) {
    const float xm = (x0 + x1) * 0.5f;
    const ImU32 clear = col & ~IM_COL32_A_MASK;
    dl->AddRectFilledMultiColor(ImVec2(x0, y), ImVec2(xm, y + th), clear, col, col, clear);
    dl->AddRectFilledMultiColor(ImVec2(xm, y), ImVec2(x1, y + th), col, clear, clear, col);
}
void Diamond(ImDrawList* dl, ImVec2 c, float r, ImU32 col, bool filled = true) {
    if (filled) dl->AddQuadFilled(ImVec2(c.x, c.y - r), ImVec2(c.x + r, c.y), ImVec2(c.x, c.y + r), ImVec2(c.x - r, c.y), col);
    else dl->AddQuad(ImVec2(c.x, c.y - r), ImVec2(c.x + r, c.y), ImVec2(c.x, c.y + r), ImVec2(c.x - r, c.y), col, 1.5f);
}
// Letter-spaced text in the heading font (tracking in pixels between characters).
float SpacedWidth(ImFont* f, float size, const std::string& t, float tracking) {
    float w = 0.f;
    for (size_t i = 0; i < t.size(); ++i) w += f->CalcTextSizeA(size, FLT_MAX, 0.f, &t[i], &t[i] + 1).x + (i + 1 < t.size() ? tracking : 0.f);
    return w;
}
void SpacedText(ImDrawList* dl, ImFont* f, float size, ImVec2 p, ImU32 col, const std::string& t, float tracking) {
    for (size_t i = 0; i < t.size(); ++i) {
        dl->AddText(f, size, p, col, &t[i], &t[i] + 1);
        p.x += f->CalcTextSizeA(size, FLT_MAX, 0.f, &t[i], &t[i] + 1).x + tracking;
    }
}
std::string Upper(std::string t) { for (char& c : t) if (c >= 'a' && c <= 'z') c = (char)(c - 32); return t; }
void Arrow(ImDrawList* dl, ImVec2 c, float r, bool right, ImU32 col) {
    const float d = right ? 1.f : -1.f;
    dl->AddTriangleFilled(ImVec2(c.x + d * r, c.y), ImVec2(c.x - d * r * 0.6f, c.y - r), ImVec2(c.x - d * r * 0.6f, c.y + r), col);
}

void BuildOrnate() {
    const float W = (float)g_s.texW, H = (float)g_s.texH, fp = g_s.fontPx, pad = fp * 0.9f;
    ImFont* hf = g_heading ? g_heading : g_body;
    const float hBase = g_heading ? g_headingPx : fp;   // heading sizes are fractions of this
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const int a = (int)(255.f * g_s.backgroundAlpha);
    // panel: warm near-black, a touch lighter at the top; double hairline gold frame with corner diamonds
    dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(W, H), IM_COL32(22, 19, 16, a), IM_COL32(22, 19, 16, a), IM_COL32(8, 7, 6, a),
                                IM_COL32(8, 7, 6, a));
    const float f1 = fp * 0.32f, f2 = fp * 0.5f;
    dl->AddRect(ImVec2(f1, f1), ImVec2(W - f1, H - f1), kGoldSoft, 0.f, 0, 1.5f);
    dl->AddRect(ImVec2(f2, f2), ImVec2(W - f2, H - f2), kGoldFaint, 0.f, 0, 1.f);
    for (ImVec2 c : { ImVec2(f1, f1), ImVec2(W - f1, f1), ImVec2(f1, H - f1), ImVec2(W - f1, H - f1) }) Diamond(dl, c, fp * 0.16f, kGold);

    // title: letter-spaced serif capitals, centred, with an ornamental divider
    float y = pad * 0.8f;
    const std::string title = Upper(g_s.title);
    const float tSize = hBase * 0.95f, tTrack = fp * 0.12f;
    const float tw = SpacedWidth(hf, tSize, title, tTrack);
    SpacedText(dl, hf, tSize, ImVec2((W - tw) * 0.5f, y), kCream, title, tTrack);
    y += tSize * 1.2f;
    FadeLine(dl, W * 0.18f, W * 0.82f, y, kGold);
    Diamond(dl, ImVec2(W * 0.5f, y + 0.75f), fp * 0.17f, kGold);
    y += fp * 0.55f;   // the status line sits in its own band below the divider (run 339: it touched the diamond)
    if (g_s.statusLine) {
        const std::string st = g_s.statusLine();
        const float ss = fp * 0.72f;
        const ImVec2 sz = g_body->CalcTextSizeA(ss, FLT_MAX, 0.f, st.c_str());
        dl->AddText(g_body, ss, ImVec2((W - sz.x) * 0.5f, y), kDim, st.c_str());
        y += ss * 1.5f;
    }
    // page tabs: centred spaced capitals; the current one cream with a short gold rule and a diamond
    auto pages = Options::Get().Pages();
    const float pSize = hBase * 0.62f, pTrack = fp * 0.09f, pGap = fp * 1.3f;
    float total = 0.f;
    std::vector<float> widths;
    for (auto& p : pages) { widths.push_back(SpacedWidth(hf, pSize, Upper(p), pTrack)); total += widths.back(); }
    total += pGap * (pages.empty() ? 0 : (float)pages.size() - 1);
    y += fp * 0.25f;
    float x = (W - total) * 0.5f;
    for (int p = 0; p < (int)pages.size(); ++p) {
        const bool cur = p == g_page;
        SpacedText(dl, hf, pSize, ImVec2(x, y), cur ? kCream : kDim, Upper(pages[p]), pTrack);
        if (cur) {
            const float uy = y + pSize * 1.18f;
            FadeLine(dl, x - fp * 0.3f, x + widths[p] + fp * 0.3f, uy, kGold, 2.f);
            Diamond(dl, ImVec2(x + widths[p] * 0.5f, uy + 1.f), fp * 0.11f, kGold);
        }
        x += widths[p] + pGap;
    }
    y += pSize * 1.75f;
    FadeLine(dl, pad, W - pad, y, kGoldSoft);
    y += fp * 0.45f;

    // option rows
    auto items = PageItems(g_page);
    const float rowH = fp * 1.35f, listTop = y, listBottom = H - fp * 5.0f;
    const int visibleRows = (std::max)(1, (int)((listBottom - listTop) / rowH));
    const int first = (std::max)(0, (std::min)(g_sel - visibleRows / 2, (int)items.size() - visibleRows));
    auto& opts = Options::Get().All();
    const float lx = pad + fp * 0.7f;   // labels start after the marker column
    for (int r = first; r < (int)items.size() && r < first + visibleRows; ++r) {
        Option& o = opts[items[r]];
        const float ry = listTop + (r - first) * rowH;
        const bool sel = r == g_sel;
        if (sel) {
            // highlight: gold wash fading to the right, a thin gold rule above and below, a diamond marker
            const float bx0 = pad * 0.6f, bx1 = W - pad * 0.6f, by0 = ry - fp * 0.12f, by1 = ry + rowH - fp * 0.22f;
            dl->AddRectFilledMultiColor(ImVec2(bx0, by0), ImVec2(bx1, by1), IM_COL32(205, 174, 112, 70), IM_COL32(205, 174, 112, 0),
                                        IM_COL32(205, 174, 112, 0), IM_COL32(205, 174, 112, 70));
            FadeLine(dl, bx0, bx1, by0, kGoldSoft, 1.f);
            FadeLine(dl, bx0, bx1, by1, kGoldSoft, 1.f);
            Diamond(dl, ImVec2(pad + fp * 0.2f, (by0 + by1) * 0.5f), fp * 0.15f, kGold);
        }
        dl->AddText(g_body, fp, ImVec2(lx, ry), sel ? kCream : IM_COL32(214, 207, 192, 255), o.label.c_str());
        const std::string v = o.type == OptType::Action ? std::string("Run") : Options::Get().DisplayText(o);
        const ImVec2 vs = g_body->CalcTextSizeA(fp, FLT_MAX, 0.f, v.c_str());
        const bool arrows = sel && o.type != OptType::Action;
        const float ar = fp * 0.2f, agap = fp * 0.45f;
        float vx = W - pad - vs.x - (arrows ? agap + ar : 0.f);
        const float cy = ry + vs.y * 0.52f;
        if (arrows) {
            Arrow(dl, ImVec2(vx - agap, cy), ar, false, kGold);
            Arrow(dl, ImVec2(W - pad - ar * 0.4f, cy), ar, true, kGold);
        } else if (sel && o.type == OptType::Action) {
            Diamond(dl, ImVec2(vx - agap, cy), ar * 0.8f, kGold, false);
        }
        dl->AddText(g_body, fp, ImVec2(vx, ry), sel ? kGold : kCream, v.c_str());
        if (o.needsRestart) {
            const char* rs = "restart";
            const float rsz = fp * 0.7f;
            const ImVec2 rw = g_body->CalcTextSizeA(rsz, FLT_MAX, 0.f, rs);
            dl->AddText(g_body, rsz, ImVec2(vx - (arrows ? agap + ar * 2.f : 0.f) - rw.x - fp * 0.6f, ry + (fp - rsz) * 0.6f), kWarn, rs);
        }
    }
    if (items.empty()) dl->AddText(g_body, fp, ImVec2(lx, listTop), kDim, "(nothing on this page)");
    // more rows above / below: small gold arrows at the right edge of the list
    if (first > 0) dl->AddTriangleFilled(ImVec2(W - pad * 0.5f, listTop - fp * 0.35f), ImVec2(W - pad * 0.5f - fp * 0.18f, listTop - fp * 0.1f),
                                         ImVec2(W - pad * 0.5f + fp * 0.18f, listTop - fp * 0.1f), kGoldSoft);
    if (first + visibleRows < (int)items.size()) {
        const float by = listTop + visibleRows * rowH - fp * 0.2f;
        dl->AddTriangleFilled(ImVec2(W - pad * 0.5f, by + fp * 0.25f), ImVec2(W - pad * 0.5f - fp * 0.18f, by),
                              ImVec2(W - pad * 0.5f + fp * 0.18f, by), kGoldSoft);
    }

    // help for the selected option
    const float hy = H - fp * 4.4f;
    FadeLine(dl, pad, W - pad, hy - fp * 0.3f, kGoldSoft);
    if (!items.empty()) {
        const Option& o = opts[items[(std::min)(g_sel, (int)items.size() - 1)]];
        std::string h = o.help;
        if (!o.key.empty()) h += (h.empty() ? "" : "   ") + std::string("[") + o.key + "]";
        ImGui::SetCursorScreenPos(ImVec2(pad, hy));
        ImGui::PushTextWrapPos(W - pad);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kDim));
        ImGui::TextWrapped("%s", h.c_str());
        ImGui::PopStyleColor(); ImGui::PopTextWrapPos();
    }
    // controls: small spaced capitals, centred, separated by gold diamonds
    const char* hints[] = { "A  CHANGE", "Y  UNDO", "LB / RB  PAGE", "B  CLOSE" };
    const float kSize = hBase * 0.48f, kTrack = fp * 0.05f, kGap = fp * 0.9f;
    float kw = 0.f;
    for (const char* k : hints) kw += SpacedWidth(hf, kSize, k, kTrack);
    kw += kGap * 3;
    float kx = (W - kw) * 0.5f;
    const float ky = H - fp * 1.25f;
    for (int i = 0; i < 4; ++i) {
        SpacedText(dl, hf, kSize, ImVec2(kx, ky), kDim, hints[i], kTrack);
        kx += SpacedWidth(hf, kSize, hints[i], kTrack);
        if (i < 3) { Diamond(dl, ImVec2(kx + kGap * 0.5f, ky + kSize * 0.55f), fp * 0.08f, kGoldSoft); kx += kGap; }
    }
}
}  // namespace

void BuildFrame() {
    ImGui::SetCurrentContext(g_im);
    ImGuiIO& io = ImGui::GetIO();
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    io.DeltaTime = (std::max)(0.001f, (float)(now.QuadPart - g_last.QuadPart) / (float)g_qpf.QuadPart); g_last = now;
    io.DisplaySize = ImVec2((float)g_s.texW, (float)g_s.texH);
    ImGui::NewFrame();
    const float W = (float)g_s.texW, H = (float)g_s.texH, pad = g_s.fontPx * 0.6f;
    ImGui::SetNextWindowPos(ImVec2(0, 0)); ImGui::SetNextWindowSize(ImVec2(W, H));
    ImGui::Begin("##vrkit", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoScrollbar);
    if (g_s.theme == Settings::Theme::Ornate) { BuildOrnate(); ImGui::End(); ImGui::Render(); return; }
    const ImU32 cText = IM_COL32(235, 238, 245, 255), cDim = IM_COL32(150, 158, 175, 255), cAcc = IM_COL32(110, 180, 255, 255),
                cSel = IM_COL32(60, 90, 140, 255), cWarn = IM_COL32(255, 190, 90, 255);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float y = pad;
    // title + status
    dl->AddText(ImVec2(pad, y), cText, g_s.title.c_str());
    if (g_s.statusLine) { std::string st = g_s.statusLine(); ImVec2 ts = ImGui::CalcTextSize(st.c_str()); dl->AddText(ImVec2(W - pad - ts.x, y), cDim, st.c_str()); }
    y += g_s.fontPx * 1.4f;
    // page tabs
    auto pages = Options::Get().Pages();
    float x = pad;
    for (int p = 0; p < (int)pages.size(); ++p) {
        ImVec2 ts = ImGui::CalcTextSize(pages[p].c_str());
        if (p == g_page) dl->AddRectFilled(ImVec2(x - 8, y - 4), ImVec2(x + ts.x + 8, y + ts.y + 4), cSel, 6.f);
        dl->AddText(ImVec2(x, y), p == g_page ? cText : cDim, pages[p].c_str());
        x += ts.x + 28;
    }
    y += g_s.fontPx * 1.5f;
    dl->AddLine(ImVec2(pad, y - 8), ImVec2(W - pad, y - 8), cDim, 2.f);
    // rows (scrolled so the selection stays visible)
    auto items = PageItems(g_page);
    float rowH = g_s.fontPx * 1.35f, listTop = y, listBottom = H - g_s.fontPx * 5.2f;
    int visibleRows = (std::max)(1, (int)((listBottom - listTop) / rowH));
    int first = (std::max)(0, (std::min)(g_sel - visibleRows / 2, (int)items.size() - visibleRows));
    auto& opts = Options::Get().All();
    for (int r = first; r < (int)items.size() && r < first + visibleRows; ++r) {
        Option& o = opts[items[r]];
        float ry = listTop + (r - first) * rowH;
        if (r == g_sel) dl->AddRectFilled(ImVec2(pad * 0.5f, ry - 4), ImVec2(W - pad * 0.5f, ry + rowH - 6), cSel, 6.f);
        dl->AddText(ImVec2(pad, ry), cText, o.label.c_str());
        std::string v = Options::Get().DisplayText(o);
        bool adjustable = o.type != OptType::Action;
        std::string shown = o.type == OptType::Action ? "[ run ]" : (r == g_sel && adjustable ? "<  " + v + "  >" : v);
        ImVec2 vs = ImGui::CalcTextSize(shown.c_str());
        float vx = W - pad - vs.x;
        if (o.needsRestart) {
            const char* rs = "restart";
            ImVec2 rsz = ImGui::CalcTextSize(rs);
            dl->AddText(ImVec2(vx - rsz.x - 24, ry), cWarn, rs);
        }
        dl->AddText(ImVec2(vx, ry), r == g_sel ? cAcc : cText, shown.c_str());
    }
    if (items.empty()) dl->AddText(ImVec2(pad, listTop), cDim, "(nothing on this page)");
    // help for the selected option + controls
    float hy = H - g_s.fontPx * 4.6f;
    dl->AddLine(ImVec2(pad, hy - 10), ImVec2(W - pad, hy - 10), cDim, 2.f);
    if (!items.empty()) {
        const Option& o = opts[items[(std::min)(g_sel, (int)items.size() - 1)]];
        std::string h = o.help;
        if (!o.key.empty()) h += (h.empty() ? "" : "   ") + std::string("[") + o.key + "]";
        ImGui::SetCursorScreenPos(ImVec2(pad, hy));
        ImGui::PushTextWrapPos(W - pad);
        ImGui::PushStyleColor(ImGuiCol_Text, cDim);
        ImGui::TextWrapped("%s", h.c_str());
        ImGui::PopStyleColor(); ImGui::PopTextWrapPos();
    }
    const char* keys = "A: change   Y: undo   LB/RB: page   B: close";
    dl->AddText(ImVec2(pad, H - g_s.fontPx * 1.4f), cDim, keys);
    ImGui::End();
    ImGui::Render();
}

bool IsOpen() { return g_open; }
void SetOpen(bool open) { if (open == g_open) return; if (open) { g_open = true; input::SetBlocking(true); } else Close(); }

} } } // namespace vrkit::menu::core
