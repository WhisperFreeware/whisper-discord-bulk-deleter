#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"
#include <d3d11.h>
#include <dwmapi.h>
#include <string>
#include <vector>
#include <windows.h>
#include <windowsx.h>
#include <winhttp.h>
#include <thread>
#include <atomic>
#include <mutex>
#include "whisper_icon.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "winhttp.lib")

LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

struct DxWindow
{
    HWND                     hwnd       = nullptr;
    IDXGISwapChain*          swapChain  = nullptr;
    ID3D11RenderTargetView*  rtv        = nullptr;
    UINT                     width      = 0;
    UINT                     height     = 0;
};

static ID3D11Device*             g_pd3dDevice        = nullptr;
static ID3D11DeviceContext*      g_pd3dDeviceContext = nullptr;
static DxWindow                  g_mainWin;
static DxWindow                  g_logWin;
static ID3D11ShaderResourceView* g_iconSRV         = nullptr;
struct UiFonts
{
    ImFont* regular = nullptr;
    ImFont* bold    = nullptr;
    ImFont* mono    = nullptr;
};
static UiFonts                   g_fontsMain;
static UiFonts                   g_fontsLog;
static ImGuiContext*             g_imguiMain       = nullptr;
static ImGuiContext*             g_imguiLog        = nullptr;

static UiFonts& CurFonts()
{
    return (ImGui::GetCurrentContext() == g_imguiLog) ? g_fontsLog : g_fontsMain;
}
static bool                      g_syncingMove     = false;
static bool                      g_appReady        = false;
static bool                      g_logVisible      = true;
static bool                      g_wantClose       = false;
static bool                      g_needsReposition = false;
static HWND                      g_repositionSource = nullptr;

static constexpr UINT_PTR kRoleMain = 1;
static constexpr UINT_PTR kRoleLog  = 2;

static void ShutdownApp();
static bool DrawTitleCloseButton(ImDrawList* dl, const char* id);

bool CreateD3DDevice();
bool CreateSwapChainFor(DxWindow& w, UINT width, UINT height);
void CleanupSwapChain(DxWindow& w);
void CleanupD3D();
void ApplyFonts(ImGuiIO& io, UiFonts& fonts);
void PositionLogBesideMain();
void PositionMainBesideLog();
void MoveWindowPair(HWND dragged, int x, int y);
void ApplyTopmost(bool topmost);
void SetupPopupWindow(HWND hwnd, int w, int h);
void ApplyStreamProof(bool enable);


static std::mutex               g_logMutex;
static std::vector<std::string> g_pendingLogs;

static void WorkerLog(const std::string& msg)
{
    std::lock_guard<std::mutex> lk(g_logMutex);
    g_pendingLogs.push_back(msg);
}

static std::string JsonStr(const std::string& json, const std::string& key)
{
    std::string needle = "\"" + key + "\":";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return {};
    pos += needle.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    if (pos >= json.size()) return {};
    if (json[pos] == '"')
    {
        ++pos;
        std::string val;
        while (pos < json.size() && json[pos] != '"')
        {
            if (json[pos] == '\\') { ++pos; if (pos < json.size()) val += json[pos++]; }
            else val += json[pos++];
        }
        return val;
    }
    std::string val;
    while (pos < json.size() && json[pos] != ',' && json[pos] != '}' && json[pos] != ']' && json[pos] != '\n')
        val += json[pos++];
    while (!val.empty() && (val.back() == ' ' || val.back() == '\r')) val.pop_back();
    return val;
}


static size_t SkipValue(const std::string& s, size_t pos)
{
    while (pos < s.size() && (s[pos]==' '||s[pos]=='\t'||s[pos]=='\n'||s[pos]=='\r')) ++pos;
    if (pos >= s.size()) return pos;
    if (s[pos] == '"') {
        ++pos;
        while (pos < s.size() && s[pos] != '"') { if (s[pos]=='\\') ++pos; ++pos; }
        return pos < s.size() ? pos+1 : pos;
    }
    if (s[pos]=='{' || s[pos]=='[') {
        char cl = s[pos]=='{' ? '}' : ']';
        int d=1; ++pos;
        while (pos < s.size() && d>0) {
            if (s[pos]=='"') { ++pos; while(pos<s.size()&&s[pos]!='"'){if(s[pos]=='\\')++pos;++pos;} ++pos; continue; }
            if (s[pos]==s[pos-1] && (s[pos]=='{'||s[pos]=='[')) {} 
            if (s[pos]=='{' || s[pos]=='[') ++d;
            else if (s[pos]=='}' || s[pos]==']') --d;
            ++pos;
        }
        return pos;
    }
    while (pos<s.size() && s[pos]!=',' && s[pos]!='}' && s[pos]!=']') ++pos;
    return pos;
}


static std::vector<std::string> SplitJsonArray(const std::string& json)
{
    std::vector<std::string> out;
    size_t pos = json.find('[');
    if (pos == std::string::npos) return out;
    ++pos;
    while (pos < json.size()) {
        while (pos<json.size() && (json[pos]==' '||json[pos]=='\t'||json[pos]=='\n'||json[pos]=='\r'||json[pos]==',')) ++pos;
        if (pos>=json.size() || json[pos]==']') break;
        size_t start = pos;
        pos = SkipValue(json, pos);
        if (json[start]=='{') out.push_back(json.substr(start, pos-start));
    }
    return out;
}


static std::string GetField(const std::string& obj, const std::string& key)
{
    std::string needle = "\"" + key + "\"";
    size_t pos = 0;
    while (pos < obj.size()) {
        
        char c = obj[pos];
        if (c=='"') {
            
            size_t kstart = pos;
            ++pos;
            while (pos<obj.size() && obj[pos]!='"') { if(obj[pos]=='\\')++pos; ++pos; }
            ++pos;
            
            std::string tok = obj.substr(kstart, pos-kstart);
            if (tok == needle) {
                
                while (pos<obj.size() && (obj[pos]==' '||obj[pos]=='\t'||obj[pos]==':')) ++pos;
                
                if (pos>=obj.size()) return {};
                if (obj[pos]=='"') {
                    ++pos;
                    std::string val;
                    while (pos<obj.size() && obj[pos]!='"') {
                        if(obj[pos]=='\\'){++pos;if(pos<obj.size())val+=obj[pos++];}
                        else val+=obj[pos++];
                    }
                    return val;
                }
                std::string val;
                while (pos<obj.size() && obj[pos]!=',' && obj[pos]!='}' && obj[pos]!=']' && obj[pos]!='\n')
                    val+=obj[pos++];
                while (!val.empty()&&(val.back()==' '||val.back()=='\r')) val.pop_back();
                return val;
            }
            
            while (pos<obj.size() && (obj[pos]==' '||obj[pos]=='\t')) ++pos;
            if (pos<obj.size() && obj[pos]==':') {
                ++pos;
                pos = SkipValue(obj, pos);
            }
            continue;
        }
        ++pos;
    }
    return {};
}


static bool HasNonEmptyArray(const std::string& obj, const std::string& key)
{
    std::string needle = "\"" + key + "\":";
    size_t p = obj.find(needle);
    if (p==std::string::npos) return false;
    p += needle.size();
    while (p<obj.size() && (obj[p]==' '||obj[p]=='\t')) ++p;
    if (p>=obj.size() || obj[p]!='[') return false;
    ++p;
    while (p<obj.size() && (obj[p]==' '||obj[p]=='\t'||obj[p]=='\n'||obj[p]=='\r')) ++p;
    return p<obj.size() && obj[p]!=']';
}

struct MsgInfo { std::string id; bool hasAttachment; std::string preview; };

static std::vector<MsgInfo> ParseMessages(const std::string& json, const std::string& userId)
{
    std::vector<MsgInfo> out;
    auto objects = SplitJsonArray(json);
    for (auto& o : objects)
    {
        
        std::string typeStr = GetField(o, "type");
        int msgType = typeStr.empty() ? 0 : std::stoi(typeStr);
        if (msgType != 0 && msgType != 19) continue;

        
        std::string authorId;
        {
            
            std::string aneedle = "\"author\":";
            size_t ap = o.find(aneedle);
            if (ap == std::string::npos) continue;
            size_t ab = ap + aneedle.size();
            while (ab<o.size() && (o[ab]==' '||o[ab]=='\t'||o[ab]=='\n'||o[ab]=='\r')) ++ab;
            if (ab>=o.size() || o[ab]!='{') continue;
            size_t ae = SkipValue(o, ab);
            std::string authorObj = o.substr(ab, ae-ab);
            authorId = GetField(authorObj, "id");
        }
        if (authorId != userId) continue;

        std::string mid = GetField(o, "id");
        if (mid.empty()) continue;

        bool hasAtt = HasNonEmptyArray(o, "attachments")
                   || HasNonEmptyArray(o, "sticker_items")
                   || HasNonEmptyArray(o, "embeds");

        std::string content = GetField(o, "content");
        std::string preview = content.size() > 45 ? content.substr(0, 45) + "..." : content;
        if (preview.empty()) preview = hasAtt ? "[media]" : "[empty]";

        out.push_back({mid, hasAtt, preview});
    }
    return out;
}

struct HttpResponse { int status; std::string body; };

static HttpResponse DiscordRequest(const std::wstring& method, const std::wstring& path,
                                   const std::string& token, const std::string& body = "")
{
    HttpResponse res{ 0, "" };
    HINTERNET hS = WinHttpOpen(L"Mozilla/5.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hS) return res;
    HINTERNET hC = WinHttpConnect(hS, L"discord.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hC) { WinHttpCloseHandle(hS); return res; }
    HINTERNET hR = WinHttpOpenRequest(hC, method.c_str(), path.c_str(),
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hR) { WinHttpCloseHandle(hC); WinHttpCloseHandle(hS); return res; }
    std::wstring hdrs = L"Authorization: " + std::wstring(token.begin(), token.end())
        + L"\r\nContent-Type: application/json\r\n";
    WinHttpAddRequestHeaders(hR, hdrs.c_str(), (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);
    BOOL sent = WinHttpSendRequest(hR, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
        body.empty() ? WINHTTP_NO_REQUEST_DATA : (LPVOID)body.c_str(),
        (DWORD)body.size(), (DWORD)body.size(), 0);
    if (sent) WinHttpReceiveResponse(hR, nullptr);
    DWORD sc = 0, ss = sizeof(sc);
    WinHttpQueryHeaders(hR, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &sc, &ss, WINHTTP_NO_HEADER_INDEX);
    res.status = (int)sc;
    DWORD avail = 0;
    while (WinHttpQueryDataAvailable(hR, &avail) && avail > 0)
    {
        std::string chunk(avail, '\0');
        DWORD rd = 0;
        WinHttpReadData(hR, &chunk[0], avail, &rd);
        res.body.append(chunk, 0, rd);
    }
    WinHttpCloseHandle(hR);
    WinHttpCloseHandle(hC);
    WinHttpCloseHandle(hS);
    return res;
}

static std::atomic<bool> g_workerRunning{ false };
static std::atomic<bool> g_stopRequested{ false };
static std::thread       g_workerThread;


static bool  s_deleteAll  = true;
static bool  s_onlyMedia  = false;
static bool  s_onlyText   = false;

static void DeletionWorker(std::string token, std::string channelId,
                           std::string guildId, bool deleteAll)
{
    g_workerRunning = true;
    g_stopRequested = false;

    
    WorkerLog("Validating token...");
    auto meRes = DiscordRequest(L"GET", L"/api/v9/users/@me", token);
    if (meRes.status != 200)
    {
        WorkerLog("Invalid token (" + std::to_string(meRes.status) + ")");
        g_workerRunning = false; return;
    }
    std::string userId   = JsonStr(meRes.body, "id");
    std::string username = JsonStr(meRes.body, "username");
    WorkerLog("Logged in as " + username + " (" + userId + ")");

    
    std::string ch = channelId;
    {
        auto cr = DiscordRequest(L"GET",
            std::wstring(L"/api/v9/channels/") + std::wstring(channelId.begin(), channelId.end()), token);
        if (cr.status == 404)
        {
            WorkerLog("Trying as user ID (DM)...");
            std::string b = "{\"recipient_id\":\"" + channelId + "\"}";
            auto dr = DiscordRequest(L"POST", L"/api/v9/users/@me/channels", token, b);
            if (dr.status == 200 || dr.status == 201)
            { ch = JsonStr(dr.body, "id"); WorkerLog("Opened DM: " + ch); }
            else { WorkerLog("Failed to open DM (" + std::to_string(dr.status) + ")"); g_workerRunning = false; return; }
        }
        else if (cr.status != 200)
        { WorkerLog("Channel error (" + std::to_string(cr.status) + ")"); g_workerRunning = false; return; }
    }

    
    WorkerLog("Scanning messages...");
    std::vector<MsgInfo> messages;
    std::string before;

    while (!g_stopRequested)
    {
        std::wstring p = L"/api/v9/channels/" + std::wstring(ch.begin(), ch.end()) + L"/messages?limit=100";
        if (!before.empty()) p += L"&before=" + std::wstring(before.begin(), before.end());

        auto r = DiscordRequest(L"GET", p, token);

        if (r.status == 200)
        {
            if (r.body == "[]" || r.body.empty()) break;

            
            auto allObjs = SplitJsonArray(r.body);
            int pageCount = (int)allObjs.size();

            
            auto batch = ParseMessages(r.body, userId);
            for (auto& m : batch)
            {
                if (deleteAll || (!s_onlyMedia && !s_onlyText))
                    messages.push_back(m);
                else if (s_onlyMedia && m.hasAttachment)
                    messages.push_back(m);
                else if (s_onlyText && !m.hasAttachment)
                    messages.push_back(m);
            }

            WorkerLog("Scanning... " + std::to_string(messages.size()) + " found");

            
            if (pageCount < 100) break; 
            if (allObjs.empty()) break;
            std::string lastId = GetField(allObjs.back(), "id");
            if (lastId.empty()) break;
            before = lastId;
            Sleep(100);
        }
        else if (r.status == 429)
        {
            std::string ra = JsonStr(r.body, "retry_after");
            float w = ra.empty() ? 5.f : std::stof(ra);
            WorkerLog("Rate limited " + std::to_string((int)(w + 0.5f)) + "s...");
            Sleep((DWORD)((w + 0.1f) * 1000));
        }
        else
        {
            WorkerLog("Fetch error (" + std::to_string(r.status) + ")");
            break;
        }
    }

    if (g_stopRequested) { WorkerLog("Stopped."); g_workerRunning = false; return; }

    if (messages.empty())
    {
        WorkerLog("No messages found.");
        g_workerRunning = false; return;
    }

    int total = (int)messages.size();
    WorkerLog("Found " + std::to_string(total) + " msgs, deleting...");

    
    int deletedCount = 0;
    std::vector<MsgInfo> failed;

    for (int i = 0; i < total && !g_stopRequested; ++i)
    {
        std::wstring dp = L"/api/v9/channels/" + std::wstring(ch.begin(), ch.end())
            + L"/messages/" + std::wstring(messages[i].id.begin(), messages[i].id.end());

        while (!g_stopRequested)
        {
            auto r = DiscordRequest(L"DELETE", dp, token);
            if (r.status == 204 || r.status == 200)
            {
                ++deletedCount;
                WorkerLog("[" + std::to_string(i+1) + "/" + std::to_string(total) + "] OK " + messages[i].preview);
                break;
            }
            else if (r.status == 429)
            {
                std::string ra = JsonStr(r.body, "retry_after");
                float w = ra.empty() ? 1.f : std::stof(ra);
                WorkerLog("Rate limited " + std::to_string((int)(w + 0.5f)) + "s...");
                Sleep((DWORD)((w + 0.1f) * 1000));
            }
            else if (r.status == 403 || r.status == 404)
            {
                WorkerLog("[" + std::to_string(i+1) + "/" + std::to_string(total) + "] SKIP (" + std::to_string(r.status) + ") " + messages[i].preview);
                break;
            }
            else
            {
                failed.push_back(messages[i]);
                WorkerLog("[" + std::to_string(i+1) + "/" + std::to_string(total) + "] FAIL (" + std::to_string(r.status) + ") " + messages[i].preview);
                break;
            }
        }
    }

    WorkerLog("Deleted: " + std::to_string(deletedCount) + " | Failed: " + std::to_string((int)failed.size()));

    
    int retryRound = 0;
    while (!failed.empty() && !g_stopRequested && retryRound < 5)
    {
        ++retryRound;
        WorkerLog("Retrying " + std::to_string((int)failed.size()) + " failed (round " + std::to_string(retryRound) + ")...");
        Sleep(2000);

        std::vector<MsgInfo> stillFailed;
        for (auto& msg : failed)
        {
            if (g_stopRequested) break;
            std::wstring dp = L"/api/v9/channels/" + std::wstring(ch.begin(), ch.end())
                + L"/messages/" + std::wstring(msg.id.begin(), msg.id.end());

            while (!g_stopRequested)
            {
                auto r = DiscordRequest(L"DELETE", dp, token);
                if (r.status == 204 || r.status == 200)
                { ++deletedCount; break; }
                else if (r.status == 429)
                {
                    std::string ra = JsonStr(r.body, "retry_after");
                    float w = ra.empty() ? 1.f : std::stof(ra);
                    Sleep((DWORD)((w + 0.1f) * 1000));
                }
                else if (r.status == 403 || r.status == 404)
                { break; } 
                else
                { stillFailed.push_back(msg); break; }
            }
        }

        failed = stillFailed;
        WorkerLog("Remaining: " + std::to_string((int)failed.size()));

        if (retryRound >= 5 && !failed.empty())
        {
            WorkerLog("Giving up on " + std::to_string((int)failed.size()) + " after 5 rounds.");
            break;
        }
    }

    if (!g_stopRequested)
        WorkerLog("All messages deleted.");
    else
        WorkerLog("Stopped.");

    g_workerRunning = false;
}

static void StartDeletion(const std::string& token, const std::string& channelId,
                          const std::string& guildId, bool deleteAll)
{
    if (g_workerRunning) return;
    if (g_workerThread.joinable()) g_workerThread.join();
    g_workerThread = std::thread(DeletionWorker, token, channelId, guildId, deleteAll);
    g_workerThread.detach();
}

static void StopDeletion() { g_stopRequested = true; }


static void CreateIconTexture()
{
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = g_whisperIconW; desc.Height = g_whisperIconH;
    desc.MipLevels = 1; desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init = {};
    init.pSysMem = g_whisperIconData;
    init.SysMemPitch = g_whisperIconW * 4;
    ID3D11Texture2D* tex = nullptr;
    if (SUCCEEDED(g_pd3dDevice->CreateTexture2D(&desc, &init, &tex)))
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC sv = {};
        sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D.MipLevels = 1;
        g_pd3dDevice->CreateShaderResourceView(tex, &sv, &g_iconSRV);
        tex->Release();
    }
}


static constexpr float kMainW       = 420.f;
static constexpr float kLogW        = 340.f;
static constexpr float kWinH        = 640.f;
static constexpr int   kWindowGap   = 6;
static constexpr float kTitleBarH   = 44.f;
static constexpr float kTitlePadX   = 10.f;
static constexpr float kContentPadX = 28.f;
static constexpr float kContentPadY = 10.f;
static constexpr float kInnerPadX   = 10.f;
static constexpr float kBtnH        = 34.f;

static float ContentWidth()
{
    return ImGui::GetContentRegionAvail().x;
}

static void BeginPanelContent()
{
    ImGui::Indent(kInnerPadX);
}

static void EndPanelContent()
{
    ImGui::Unindent(kInnerPadX);
}

static void UiSpacer(float h = 8.f)
{
    ImGui::Dummy(ImVec2(0.f, h));
}
static void ApplyWhisperTheme()
{
    ImGuiStyle& s = ImGui::GetStyle();
    ImVec4* c = s.Colors;
    ImVec4 bg0={0.04f,0.07f,0.12f,1.f}, bg1={0.07f,0.11f,0.17f,1.f};
    ImVec4 bg2={0.10f,0.15f,0.23f,1.f}, bg3={0.13f,0.19f,0.29f,1.f};
    ImVec4 acc={0.42f,0.64f,0.88f,1.f}, accH={0.58f,0.78f,0.96f,1.f}, accA={0.28f,0.48f,0.70f,1.f};
    ImVec4 txt={0.92f,0.95f,0.99f,1.f}, txtD={0.42f,0.54f,0.66f,1.f};
    ImVec4 bord={0.24f,0.38f,0.54f,0.45f};
    c[ImGuiCol_Text]=txt; c[ImGuiCol_TextDisabled]=txtD;
    c[ImGuiCol_WindowBg]=bg1; c[ImGuiCol_ChildBg]=bg2; c[ImGuiCol_PopupBg]=bg2;
    c[ImGuiCol_Border]=bord; c[ImGuiCol_BorderShadow]={0,0,0,0};
    c[ImGuiCol_FrameBg]=bg3; c[ImGuiCol_FrameBgHovered]={0.18f,0.28f,0.42f,1.f};
    c[ImGuiCol_FrameBgActive]={0.22f,0.34f,0.50f,1.f};
    c[ImGuiCol_TitleBg]=bg0; c[ImGuiCol_TitleBgActive]=bg0; c[ImGuiCol_TitleBgCollapsed]=bg0;
    c[ImGuiCol_ScrollbarBg]={0.03f,0.06f,0.10f,0.6f}; c[ImGuiCol_ScrollbarGrab]={0.26f,0.44f,0.62f,0.8f};
    c[ImGuiCol_ScrollbarGrabHovered]=accH; c[ImGuiCol_ScrollbarGrabActive]=accA;
    c[ImGuiCol_CheckMark]=acc; c[ImGuiCol_SliderGrab]=acc; c[ImGuiCol_SliderGrabActive]=accA;
    c[ImGuiCol_Button]={0.16f,0.28f,0.44f,1.f}; c[ImGuiCol_ButtonHovered]=accH; c[ImGuiCol_ButtonActive]=accA;
    c[ImGuiCol_Header]={0.18f,0.32f,0.48f,0.50f}; c[ImGuiCol_HeaderHovered]={0.28f,0.46f,0.66f,0.65f}; c[ImGuiCol_HeaderActive]=acc;
    c[ImGuiCol_Separator]=bord; c[ImGuiCol_SeparatorHovered]=accH; c[ImGuiCol_SeparatorActive]=acc;
    c[ImGuiCol_ResizeGrip]={0,0,0,0}; c[ImGuiCol_ResizeGripHovered]={0,0,0,0}; c[ImGuiCol_ResizeGripActive]={0,0,0,0};
    c[ImGuiCol_Tab]={0,0,0,0}; c[ImGuiCol_TabHovered]={0.18f,0.30f,0.46f,0.40f};
    c[ImGuiCol_TabActive]={0,0,0,0}; c[ImGuiCol_TabSelectedOverline]={0.45f,0.68f,0.92f,1.f};
    c[ImGuiCol_TabUnfocused]={0,0,0,0}; c[ImGuiCol_TabUnfocusedActive]={0.14f,0.24f,0.38f,0.35f};
    c[ImGuiCol_TabDimmed]={0,0,0,0}; c[ImGuiCol_TabDimmedSelectedOverline]={0.35f,0.52f,0.72f,0.8f};
    c[ImGuiCol_PlotLines]=acc; c[ImGuiCol_PlotHistogram]=acc;
    c[ImGuiCol_TextSelectedBg]={0.42f,0.64f,0.88f,0.30f};
    c[ImGuiCol_NavHighlight]=acc; c[ImGuiCol_ModalWindowDimBg]={0,0,0,0.60f};
    s.WindowRounding=0.f; s.ChildRounding=6.f; s.FrameRounding=6.f;
    s.PopupRounding=6.f; s.ScrollbarRounding=6.f; s.GrabRounding=6.f; s.TabRounding=0.f;
    s.WindowBorderSize=0.f; s.ChildBorderSize=1.f; s.FrameBorderSize=0.f;
    s.WindowPadding={16.f,10.f}; s.FramePadding={10.f,6.f};
    s.ItemSpacing={8.f,8.f}; s.ItemInnerSpacing={6.f,4.f};
    s.IndentSpacing=0.f; s.ScrollbarSize=8.f; s.GrabMinSize=10.f;
    s.TabBarBorderSize=0.f; s.TabBorderSize=0.f;
}


static float UiLerp(float a, float b, float t) { return a + (b - a) * t; }

static void DrawContentBackdrop(ImDrawList* dl, ImVec2 pos, ImVec2 size)
{
    dl->AddRectFilledMultiColor(pos, {pos.x + size.x, pos.y + size.y},
        IM_COL32(12, 22, 36, 255), IM_COL32(12, 22, 36, 255),
        IM_COL32(8, 14, 24, 255), IM_COL32(8, 14, 24, 255));
    dl->AddRectFilledMultiColor({pos.x, pos.y}, {pos.x + size.x, pos.y + 120.f},
        IM_COL32(50, 100, 170, 18), IM_COL32(50, 100, 170, 18),
        IM_COL32(50, 100, 170, 0), IM_COL32(50, 100, 170, 0));
}

static void SectionDivider()
{
    UiSpacer(4.f);
    const float inset = 6.f;
    const float w = ContentWidth() - inset * 2.f;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + inset);
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddLine(p, {p.x + w, p.y},
        IM_COL32(70, 115, 160, 90), 1.f);
    ImGui::Dummy(ImVec2(ContentWidth(), 9.f));
    UiSpacer(2.f);
}

static void SectionLabel(const char* label)
{
    if (CurFonts().bold) ImGui::PushFont(CurFonts().bold);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.50f, 0.66f, 0.84f, 1.f));
    ImGui::TextUnformatted(label);
    ImGui::PopStyleColor();
    if (CurFonts().bold) ImGui::PopFont();
    ImGui::Dummy(ImVec2(0.f, 4.f));
}

static void BeginInputGroup()
{
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.f, 7.f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.f);
    ImGui::PushStyleColor(ImGuiCol_FrameBg,       ImVec4(0.10f, 0.16f, 0.26f, 1.f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.14f, 0.22f, 0.34f, 1.f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive,  ImVec4(0.16f, 0.26f, 0.40f, 1.f));
    ImGui::PushStyleColor(ImGuiCol_Border,         ImVec4(0.30f, 0.48f, 0.68f, 0.55f));
}

static void FieldLabel(const char* label)
{
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.55f, 0.68f, 0.82f, 1.f));
    ImGui::TextUnformatted(label);
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0.f, 2.f));
}

static void EndInputGroup()
{
    ImGui::PopStyleColor(4);
    ImGui::PopStyleVar(3);
}

static bool WhisperButton(const char* label, ImVec2 size = {})
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGui::PushStyleColor(ImGuiCol_Button,       ImVec4(0.12f, 0.22f, 0.36f, 1.f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.20f, 0.36f, 0.56f, 1.f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,  ImVec4(0.16f, 0.30f, 0.46f, 1.f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.f);
    bool r = ImGui::Button(label, size);
    if (ImGui::IsItemHovered() || ImGui::IsItemActive())
    {
        ImVec2 mn = ImGui::GetItemRectMin(), mx = ImGui::GetItemRectMax();
        dl->AddRect(mn, mx, IM_COL32(100, 170, 240, ImGui::IsItemActive() ? 140 : 80), 10.f, 0, 1.5f);
    }
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(3);
    return r;
}

static bool DangerButton(const char* label, ImVec2 size = {})
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGui::PushStyleColor(ImGuiCol_Button,       ImVec4(0.38f, 0.10f, 0.12f, 1.f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.58f, 0.14f, 0.18f, 1.f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,  ImVec4(0.28f, 0.08f, 0.10f, 1.f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.f);
    bool r = ImGui::Button(label, size);
    if (ImGui::IsItemHovered())
    {
        ImVec2 mn = ImGui::GetItemRectMin(), mx = ImGui::GetItemRectMax();
        dl->AddRect(mn, mx, IM_COL32(240, 90, 90, 90), 10.f, 0, 1.5f);
    }
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(3);
    return r;
}

static bool WhisperToggle(const char* label, bool* v)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 pos = ImGui::GetCursorScreenPos();
    const float tW = 36.f, tH = 18.f, rad = 9.f, kR = 6.5f;
    const float rowH = 28.f;
    ImGuiID id = ImGui::GetID(label);
    float* anim = ImGui::GetStateStorage()->GetFloatRef(id, *v ? 1.f : 0.f);
    *anim = UiLerp(*anim, *v ? 1.f : 0.f, ImGui::GetIO().DeltaTime * 14.f);

    ImGui::InvisibleButton(label, ImVec2(ContentWidth(), rowH));
    if (ImGui::IsItemClicked()) *v = !*v;
    bool hov = ImGui::IsItemHovered();
    float ty = pos.y + (rowH - tH) * 0.5f;

    ImU32 offCol = hov ? IM_COL32(48, 64, 88, 255) : IM_COL32(32, 46, 66, 255);
    ImU32 onCol  = hov ? IM_COL32(55, 120, 200, 255) : IM_COL32(42, 98, 168, 255);
    ImU32 rOff = (offCol >> IM_COL32_R_SHIFT) & 0xFF, gOff = (offCol >> IM_COL32_G_SHIFT) & 0xFF, bOff = (offCol >> IM_COL32_B_SHIFT) & 0xFF;
    ImU32 rOn = (onCol >> IM_COL32_R_SHIFT) & 0xFF, gOn = (onCol >> IM_COL32_G_SHIFT) & 0xFF, bOn = (onCol >> IM_COL32_B_SHIFT) & 0xFF;
    ImU32 tc = IM_COL32((int)UiLerp((float)rOff, (float)rOn, *anim), (int)UiLerp((float)gOff, (float)gOn, *anim),
        (int)UiLerp((float)bOff, (float)bOn, *anim), 255);

    dl->AddRectFilled({pos.x, ty}, {pos.x + tW, ty + tH}, tc, rad);
    dl->AddRect({pos.x, ty}, {pos.x + tW, ty + tH},
        *anim > 0.5f ? IM_COL32(90, 160, 240, 80) : IM_COL32(70, 100, 140, 50), rad, 0, 1.f);

    float kx = UiLerp(pos.x + rad, pos.x + tW - rad, *anim);
    float ky = ty + tH * 0.5f;
    dl->AddCircleFilled({kx, ky}, kR, IM_COL32(240, 248, 255, 255));

    ImU32 txtCol = IM_COL32(210, 225, 240, hov ? 255 : 210);
    dl->AddText({pos.x + tW + 12.f, pos.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f}, txtCol, label);
    return ImGui::IsItemClicked();
}

static void ShutdownApp()
{
    if (g_logWin.hwnd)  { DestroyWindow(g_logWin.hwnd);  g_logWin.hwnd = nullptr; }
    if (g_mainWin.hwnd) { DestroyWindow(g_mainWin.hwnd); g_mainWin.hwnd = nullptr; }
    PostQuitMessage(0);
}

static bool DrawTitleCloseButton(ImDrawList* dl, const char* id)
{
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton(id, {28.f, 28.f});
    bool hov = ImGui::IsItemHovered();
    bool act = ImGui::IsItemActive();
    if (hov || act)
        dl->AddCircleFilled({p.x + 14.f, p.y + 14.f}, 13.f, act ? IM_COL32(200, 55, 55, 230) : IM_COL32(160, 55, 60, 140));
    ImU32 col = hov ? IM_COL32(255, 255, 255, 255) : IM_COL32(175, 195, 215, 210);
    dl->AddLine({p.x + 9.f, p.y + 9.f}, {p.x + 19.f, p.y + 19.f}, col, 2.f);
    dl->AddLine({p.x + 19.f, p.y + 9.f}, {p.x + 9.f, p.y + 19.f}, col, 2.f);
    return ImGui::IsItemClicked(ImGuiMouseButton_Left) && !ImGui::IsMouseDragging(ImGuiMouseButton_Left);
}

static float DrawStatusBadge(bool running, ImVec2 pos)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const char* st = running ? "Running" : "Idle";
    ImVec2 ts = ImGui::CalcTextSize(st);
    float pW = ts.x + 34.f, pH = 22.f;

    ImU32 bg  = running ? IM_COL32(22, 58, 110, 180) : IM_COL32(255, 255, 255, 8);
    ImU32 dot = running ? IM_COL32(80, 200, 255, 255) : IM_COL32(130, 155, 185, 180);
    ImU32 tc  = running ? IM_COL32(170, 220, 255, 255) : IM_COL32(145, 170, 200, 200);

    dl->AddRectFilled(pos, {pos.x + pW, pos.y + pH}, bg, 11.f);
    dl->AddCircleFilled({pos.x + 12.f, pos.y + pH * 0.5f}, 4.f, dot);
    dl->AddText({pos.x + 22.f, pos.y + (pH - ts.y) * 0.5f}, tc, st);
    return pW;
}

static ImU32 LogLineColor(const std::string& line)
{
    if (line.find("Invalid") != std::string::npos || line.find("Failed") != std::string::npos ||
        line.find("error") != std::string::npos || line.find("Error") != std::string::npos)
        return IM_COL32(255, 120, 120, 230);
    if (line.find("Done") != std::string::npos || line.find("Deleted") != std::string::npos ||
        line.find("Logged in") != std::string::npos)
        return IM_COL32(120, 220, 160, 230);
    if (line.find("Rate limited") != std::string::npos || line.find("Skipped") != std::string::npos)
        return IM_COL32(240, 200, 100, 230);
    return IM_COL32(170, 200, 235, 220);
}


static char  s_token[512]      = "";
static char  s_channelId[128]  = "";
static char  s_guildId[128]    = "";

static bool  s_running         = false;
static std::vector<std::string> s_log;
static bool  s_topmost         = true;
static bool  s_notifications   = true;
static bool  s_streamProof     = false;

static const char* kConfigFile = "whisper_config.ini";

static void SaveConfig()
{
    FILE* f = nullptr;
    fopen_s(&f, kConfigFile, "w");
    if (!f) return;
    fprintf(f, "token=%s\n", s_token);
    fprintf(f, "channel_id=%s\n", s_channelId);
    fprintf(f, "guild_id=%s\n", s_guildId);
    fprintf(f, "topmost=%d\n", s_topmost ? 1 : 0);
    fprintf(f, "notifications=%d\n", s_notifications ? 1 : 0);
    fprintf(f, "stream_proof=%d\n", s_streamProof ? 1 : 0);
    fprintf(f, "delete_all=%d\n", s_deleteAll ? 1 : 0);
    fprintf(f, "only_media=%d\n", s_onlyMedia ? 1 : 0);
    fprintf(f, "only_text=%d\n", s_onlyText ? 1 : 0);

    fclose(f);
}

static bool LoadConfig()
{
    FILE* f = nullptr;
    fopen_s(&f, kConfigFile, "r");
    if (!f) return false;
    char line[640];
    while (fgets(line, sizeof(line), f))
    {
        
        size_t len = strlen(line);
        while (len > 0 && (line[len-1] == '\n' || line[len-1] == '\r')) line[--len] = 0;

        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        const char* key = line;
        const char* val = eq + 1;

        if      (strcmp(key, "token")            == 0) strncpy_s(s_token,     val, sizeof(s_token)-1);
        else if (strcmp(key, "channel_id")       == 0) strncpy_s(s_channelId, val, sizeof(s_channelId)-1);
        else if (strcmp(key, "guild_id")         == 0) strncpy_s(s_guildId,   val, sizeof(s_guildId)-1);
        else if (strcmp(key, "topmost")          == 0) s_topmost         = atoi(val) != 0;
        else if (strcmp(key, "notifications")    == 0) s_notifications   = atoi(val) != 0;
        else if (strcmp(key, "stream_proof")     == 0) s_streamProof     = atoi(val) != 0;
        else if (strcmp(key, "delete_all")       == 0) s_deleteAll       = atoi(val) != 0;
        else if (strcmp(key, "only_media")       == 0) s_onlyMedia       = atoi(val) != 0;
        else if (strcmp(key, "only_text")        == 0) s_onlyText        = atoi(val) != 0;

    }
    fclose(f);
    return true;
}

static void AddLog(const std::string& msg)
{
    s_log.push_back(msg);
    if (s_log.size() > 200) s_log.erase(s_log.begin());
}


static void RenderMainTab()
{
    BeginPanelContent();

    SectionLabel("TARGET");
    BeginInputGroup();
    FieldLabel("Channel ID");
    ImGui::SetNextItemWidth(ContentWidth() - kInnerPadX);
    ImGui::InputText("##ch", s_channelId, sizeof(s_channelId));
    ImGui::Dummy(ImVec2(0.f, 6.f));
    FieldLabel("Guild ID (optional)");
    ImGui::SetNextItemWidth(ContentWidth() - kInnerPadX);
    ImGui::InputText("##gu", s_guildId, sizeof(s_guildId));
    EndInputGroup();

    SectionDivider();
    SectionLabel("FILTERS");
    WhisperToggle("Delete Everything",      &s_deleteAll);
    WhisperToggle("Only media attachments", &s_onlyMedia);
    WhisperToggle("Only text messages",     &s_onlyText);

    SectionDivider();
    {
        const float gap = 8.f;
        const float bw = (ContentWidth() - gap) * 0.5f;
        if (!s_running)
        {
            if (WhisperButton("Start Deleting", {bw, kBtnH}))
            {
                if (s_token[0] && s_channelId[0])
                { s_running = true; s_log.clear(); StartDeletion(s_token, s_channelId, s_guildId, s_deleteAll); }
                else AddLog("Enter token and channel ID first.");
            }
        }
        else { if (DangerButton("Stop", {bw, kBtnH})) { StopDeletion(); s_running = false; } }
    }

    EndPanelContent();
}

static void RenderLogWindow()
{
    ImGuiIO& io = ImGui::GetIO();
    const float pad = 12.f;
    ImGui::SetNextWindowPos({0, 0});
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.07f, 0.11f, 0.17f, 1.f));
    ImGui::Begin("##log_root", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 wp = ImGui::GetWindowPos();
    const float barH = kTitleBarH;

    
    {
        ImVec2 br = {wp.x + io.DisplaySize.x, wp.y + barH};
        dl->AddRectFilledMultiColor(wp, br,
            IM_COL32(28, 48, 78, 255), IM_COL32(14, 26, 42, 255),
            IM_COL32(10, 18, 30, 255), IM_COL32(22, 38, 62, 255));
        dl->AddLine({wp.x, br.y}, {br.x, br.y}, IM_COL32(70, 140, 220, 90), 1.f);
    }

    
    ImGui::SetCursorPos({0.f, 0.f});
    ImGui::InvisibleButton("##log_drag", {io.DisplaySize.x - 80.f, barH});
    static bool logDragging = false;
    static POINT logDragOff = {};
    
    if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left))
    {
        if (!logDragging && g_logWin.hwnd)
        {
            RECT wr;
            if (GetWindowRect(g_logWin.hwnd, &wr))
            {
                POINT cur;
                if (GetCursorPos(&cur))
                {
                    logDragOff = {cur.x - wr.left, cur.y - wr.top};
                    logDragging = true;
                }
            }
        }
        
        if (logDragging && g_logWin.hwnd)
        {
            POINT cur;
            if (GetCursorPos(&cur))
            {
                int newX = cur.x - logDragOff.x;
                int newY = cur.y - logDragOff.y;
                SetWindowPos(g_logWin.hwnd, nullptr, newX, newY, 0, 0, 
                    SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
                
                
                g_needsReposition = true;
                g_repositionSource = g_logWin.hwnd;
            }
        }
    }
    else
    {
        logDragging = false;
    }

    
    if (g_iconSRV)
    {
        ImVec2 iconPos = {wp.x + kTitlePadX, wp.y + (barH - 24.f) * 0.5f};
        dl->AddImage((ImTextureID)g_iconSRV, iconPos, {iconPos.x + 24.f, iconPos.y + 24.f}, ImVec2(0, 0), ImVec2(1, 1));
    }
    
    
    ImFont* boldFont = CurFonts().bold ? CurFonts().bold : ImGui::GetFont();
    ImVec2 textPos1 = {wp.x + kTitlePadX + 30.f, wp.y + (barH - ImGui::GetTextLineHeight()) * 0.5f - 7.f};
    dl->AddText(boldFont, 15.f, textPos1, IM_COL32(140, 189, 240, 255), "Activity Log");
    
    ImVec2 textPos2 = {wp.x + kTitlePadX + 30.f, wp.y + (barH - ImGui::GetTextLineHeight()) * 0.5f + 9.f};
    dl->AddText(textPos2, IM_COL32(97, 133, 168, 255), "Live deletion output");

    char countBuf[32];
    sprintf_s(countBuf, "%u lines", (unsigned)s_log.size());
    ImVec2 cs = ImGui::CalcTextSize(countBuf);
    dl->AddText({wp.x + io.DisplaySize.x - 120.f - cs.x, wp.y + (barH - cs.y) * 0.5f},
        IM_COL32(100, 140, 180, 200), countBuf);

    
    const float barY = (barH - 26.f) * 0.5f;
    ImGui::SetCursorPos({io.DisplaySize.x - 72.f, barY});
    if (WhisperButton("Clear", {64.f, 26.f})) s_log.clear();

    
    const float top = kTitleBarH + pad;
    const float bodyH = io.DisplaySize.y - top - pad;
    ImGui::SetCursorPos({pad, top});
    ImVec2 panelPos = ImGui::GetCursorScreenPos();
    ImVec2 panelBr = {panelPos.x + io.DisplaySize.x - pad * 2.f, panelPos.y + bodyH};
    dl->AddRectFilled(panelPos, panelBr, IM_COL32(8, 14, 24, 255), 8.f);
    dl->AddRect(panelPos, panelBr, IM_COL32(50, 90, 140, 80), 8.f, 0, 1.f);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.04f, 0.07f, 0.12f, 1.f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.f, 12.f));
    ImGui::BeginChild("##log_body", ImVec2(-1.f, bodyH), false, ImGuiWindowFlags_HorizontalScrollbar);
    if (s_log.empty())
    {
        
        float availHeight = ImGui::GetContentRegionAvail().y;
        float textHeight = ImGui::GetTextLineHeight() * 2.f + ImGui::GetStyle().ItemSpacing.y;
        ImGui::Dummy(ImVec2(0.f, (availHeight - textHeight) * 0.5f));
        
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.35f, 0.48f, 0.62f, 1.f));
        if (CurFonts().mono) ImGui::PushFont(CurFonts().mono);
        
        const char* line1 = "No activity yet.";
        const char* line2 = "Start a deletion run to see logs here.";
        float w1 = ImGui::CalcTextSize(line1).x;
        float w2 = ImGui::CalcTextSize(line2).x;
        float availWidth = ImGui::GetContentRegionAvail().x;
        
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (availWidth - w1) * 0.5f);
        ImGui::TextUnformatted(line1);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (availWidth - w2) * 0.5f);
        ImGui::TextUnformatted(line2);
        
        if (CurFonts().mono) ImGui::PopFont();
        ImGui::PopStyleColor();
    }
    else
    {
        
        if (!s_running)
        {
            
            float availHeight = ImGui::GetContentRegionAvail().y;
            float totalHeight = 0.f;
            
            
            if (CurFonts().mono) ImGui::PushFont(CurFonts().mono);
            for (size_t i = 0; i < s_log.size(); ++i)
            {
                totalHeight += ImGui::GetTextLineHeight();
                if (i + 1 < s_log.size()) totalHeight += 2.f + ImGui::GetStyle().ItemSpacing.y;
            }
            if (CurFonts().mono) ImGui::PopFont();
            
            ImGui::Dummy(ImVec2(0.f, (availHeight - totalHeight) * 0.5f));
            
            if (CurFonts().mono) ImGui::PushFont(CurFonts().mono);
            for (size_t i = 0; i < s_log.size(); ++i)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LogLineColor(s_log[i])));
                
                float textWidth = ImGui::CalcTextSize(s_log[i].c_str()).x;
                float availWidth = ImGui::GetContentRegionAvail().x;
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (availWidth - textWidth) * 0.5f);
                ImGui::TextUnformatted(s_log[i].c_str());
                
                ImGui::PopStyleColor();
                if (i + 1 < s_log.size()) ImGui::Dummy(ImVec2(0.f, 2.f));
            }
            if (CurFonts().mono) ImGui::PopFont();
        }
        else
        {
            
            if (CurFonts().mono) ImGui::PushFont(CurFonts().mono);
            const float logPadX = 12.f;
            for (size_t i = 0; i < s_log.size(); ++i)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LogLineColor(s_log[i])));
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + logPadX);
                float wrapWidth = ImGui::GetContentRegionAvail().x - logPadX;
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrapWidth);
                ImGui::TextWrapped("%s", s_log[i].c_str());
                ImGui::PopTextWrapPos();
                ImGui::PopStyleColor();
                if (i + 1 < s_log.size()) ImGui::Dummy(ImVec2(0.f, 2.f));
            }
            if (CurFonts().mono) ImGui::PopFont();
        }
        
        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 10.f)
            ImGui::SetScrollHereY(1.0f);
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    ImGui::End();
}


static void RenderConfigTab()
{
    BeginPanelContent();

    SectionLabel("AUTHENTICATION");
    FieldLabel("Discord Token");
    BeginInputGroup();
    ImGui::SetNextItemWidth(ContentWidth() - kInnerPadX);
    ImGui::InputText("##tok", s_token, sizeof(s_token), ImGuiInputTextFlags_Password);
    EndInputGroup();
    ImGui::Dummy(ImVec2(0.f, 4.f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.72f, 0.58f, 0.24f, 1.f));
    ImGui::TextWrapped("Never share your token. Stored in memory only.");
    ImGui::PopStyleColor();

    SectionDivider();
    SectionLabel("BEHAVIOR");
    WhisperToggle("Show desktop notifications", &s_notifications);
    if (WhisperToggle("Always on top", &s_topmost))
        ApplyTopmost(s_topmost);
    if (WhisperToggle("Stream proof (hide from capture)", &s_streamProof))
        ApplyStreamProof(s_streamProof);

    SectionDivider();
    SectionLabel("ABOUT");
    if (CurFonts().bold) ImGui::PushFont(CurFonts().bold);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.62f, 0.80f, 0.98f, 1.f));
    ImGui::TextUnformatted("Whisper's Discord Deletor");
    ImGui::PopStyleColor();
    if (CurFonts().bold) ImGui::PopFont();
    ImGui::SameLine(0.f, 8.f);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.32f, 0.46f, 0.60f, 1.f));
    ImGui::TextUnformatted("v1.0.0");
    ImGui::PopStyleColor();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.40f, 0.54f, 0.68f, 1.f));
    ImGui::TextUnformatted("Bulk message deletion utility.");
    ImGui::PopStyleColor();

    SectionDivider();
    {
        const float gap = 8.f;
        const float bw = (ContentWidth() - gap * 2.f - kInnerPadX) / 3.f;
        if (WhisperButton("Save Config", {bw, kBtnH}))
        {
            SaveConfig();
            AddLog("Configuration saved.");
        }
        ImGui::SameLine(0.f, gap);
        if (WhisperButton("Load Config", {bw, kBtnH}))
        {
            if (LoadConfig()) { ApplyTopmost(s_topmost); ApplyStreamProof(s_streamProof); AddLog("Configuration loaded."); }
            else AddLog("No config file found.");
        }
        ImGui::SameLine(0.f, gap);
        if (DangerButton("Reset Defaults", {bw, kBtnH}))
        { s_topmost = true; s_notifications = true; s_streamProof = false; s_deleteAll = true; s_onlyMedia = false; s_onlyText = false; ApplyTopmost(s_topmost); ApplyStreamProof(s_streamProof); AddLog("Config reset to defaults."); }
    }

    float footerY = ImGui::GetCursorPosY() + ImGui::GetContentRegionAvail().y - ImGui::GetTextLineHeight();
    if (footerY > ImGui::GetCursorPosY() + 8.f)
        ImGui::SetCursorPosY(footerY);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.26f, 0.38f, 0.52f, 1.f));
    ImGui::TextUnformatted("made by nerdtour on discord");
    ImGui::PopStyleColor();

    EndPanelContent();
}


static void SetupPopupWindow(HWND hwnd, int w, int h)
{
    DWMNCRENDERINGPOLICY pol = DWMNCRP_DISABLED;
    DwmSetWindowAttribute(hwnd, DWMWA_NCRENDERING_POLICY, &pol, sizeof(pol));
    HRGN rgn = CreateRectRgn(0, 0, w, h);
    SetWindowRgn(hwnd, rgn, FALSE);
}

static void ApplyFonts(ImGuiIO& io, UiFonts& fonts)
{
    ImFontConfig fc;
    fc.OversampleH = fc.OversampleV = 2;
    fc.PixelSnapH = true;
    fonts.regular = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 15.f, &fc);
    fonts.bold    = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\seguisb.ttf", 15.f, &fc);
    fonts.mono    = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\consola.ttf", 13.f, &fc);
    if (!fonts.regular) fonts.regular = io.Fonts->AddFontDefault();
    if (!fonts.bold)    fonts.bold    = fonts.regular;
    if (!fonts.mono)    fonts.mono    = fonts.regular;
}

static void ApplyTopmost(bool topmost)
{
    HWND after = topmost ? HWND_TOPMOST : HWND_NOTOPMOST;
    SetWindowPos(g_mainWin.hwnd, after, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(g_logWin.hwnd,  after, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

static void ApplyStreamProof(bool enable)
{
    
    
    
    DWORD affinity = enable ? 0x11 : WDA_NONE;
    if (g_mainWin.hwnd) SetWindowDisplayAffinity(g_mainWin.hwnd, affinity);
    if (g_logWin.hwnd)  SetWindowDisplayAffinity(g_logWin.hwnd,  affinity);
}

static void PositionLogBesideMain()
{
    if (!g_logWin.hwnd || !g_mainWin.hwnd || !g_logVisible) return;
    RECT mr{};
    if (!GetWindowRect(g_mainWin.hwnd, &mr)) return;
    int logH = mr.bottom - mr.top;
    SetWindowPos(g_logWin.hwnd, nullptr, mr.right + kWindowGap, mr.top, (int)kLogW, logH,
        SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

static void PositionMainBesideLog()
{
    if (!g_logWin.hwnd || !g_mainWin.hwnd) return;
    RECT lr{};
    if (!GetWindowRect(g_logWin.hwnd, &lr)) return;
    int mainH = lr.bottom - lr.top;
    SetWindowPos(g_mainWin.hwnd, nullptr, lr.left - kWindowGap - (int)kMainW, lr.top, (int)kMainW, mainH,
        SWP_NOZORDER | SWP_NOACTIVATE);
}

static void MoveWindowPair(HWND dragged, int x, int y)
{
    if (g_syncingMove || !dragged) return;
    g_syncingMove = true;
    if (dragged == g_mainWin.hwnd && g_mainWin.hwnd)
    {
        SetWindowPos(g_mainWin.hwnd, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        if (g_logVisible && g_logWin.hwnd)
            PositionLogBesideMain();
    }
    else if (dragged == g_logWin.hwnd && g_logWin.hwnd)
    {
        SetWindowPos(g_logWin.hwnd, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        if (g_mainWin.hwnd)
            PositionMainBesideLog();
    }
    g_syncingMove = false;
}

static void RenderMainWindow()
{
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos({0, 0});
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.07f, 0.11f, 0.17f, 1.f));
    ImGui::Begin("##root", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
        ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);

    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 wp = ImGui::GetWindowPos();
        const float barH = kTitleBarH;
        ImVec2 br = {wp.x + io.DisplaySize.x, wp.y + barH};
        dl->AddRectFilledMultiColor(wp, br,
            IM_COL32(26, 44, 72, 255), IM_COL32(12, 22, 38, 255),
            IM_COL32(10, 18, 30, 255), IM_COL32(20, 34, 56, 255));
        dl->AddLine({wp.x, br.y}, {br.x, br.y}, IM_COL32(60, 120, 190, 80), 1.f);

        
        ImGui::SetCursorPos({0.f, 0.f});
        ImGui::InvisibleButton("##drag", {io.DisplaySize.x - 70.f, barH});
        static bool dragging = false;
        static POINT dragOff = {};
        
        if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left))
        {
            if (!dragging && g_mainWin.hwnd)
            {
                RECT wr;
                if (GetWindowRect(g_mainWin.hwnd, &wr))
                {
                    POINT cur;
                    if (GetCursorPos(&cur))
                    {
                        dragOff = {cur.x - wr.left, cur.y - wr.top};
                        dragging = true;
                    }
                }
            }
            
            if (dragging && g_mainWin.hwnd)
            {
                POINT cur;
                if (GetCursorPos(&cur))
                {
                    int newX = cur.x - dragOff.x;
                    int newY = cur.y - dragOff.y;
                    SetWindowPos(g_mainWin.hwnd, nullptr, newX, newY, 0, 0, 
                        SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
                    
                    
                    g_needsReposition = true;
                    g_repositionSource = g_mainWin.hwnd;
                }
            }
        }
        else
        {
            dragging = false;
        }

        
        if (g_iconSRV)
        {
            ImVec2 iconPos = {wp.x + kTitlePadX, wp.y + (barH - 28.f) * 0.5f};
            dl->AddImage((ImTextureID)g_iconSRV, iconPos, {iconPos.x + 28.f, iconPos.y + 28.f}, ImVec2(0, 0), ImVec2(1, 1));
        }
        
        
        ImFont* boldFont = CurFonts().bold ? CurFonts().bold : ImGui::GetFont();
        ImVec2 textPos = {wp.x + kTitlePadX + 32.f, wp.y + (barH - ImGui::GetTextLineHeight()) * 0.5f};
        dl->AddText(boldFont, 15.f, textPos, IM_COL32(133, 184, 235, 255), "Whisper's");
        ImVec2 text1Size = boldFont->CalcTextSizeA(15.f, FLT_MAX, 0.0f, "Whisper's");
        dl->AddText(boldFont, 15.f, {textPos.x + text1Size.x + 4.f, textPos.y}, IM_COL32(235, 242, 252, 255), "Discord Deletor");

        ImVec2 sts = ImGui::CalcTextSize(s_running ? "Running" : "Idle");
        float badgeW = sts.x + 34.f, badgeH = 22.f;
        ImVec2 badgePos = {wp.x + io.DisplaySize.x - kContentPadX - 28.f - badgeW, wp.y + (barH - badgeH) * 0.5f};
        DrawStatusBadge(s_running, badgePos);

        
        ImGui::SetCursorPos({io.DisplaySize.x - 36.f, (barH - 28.f) * 0.5f});
        if (DrawTitleCloseButton(dl, "##main_cls")) { g_wantClose = true; ShutdownApp(); }
    }

    const float bodyH = io.DisplaySize.y - kTitleBarH;
    ImGui::SetCursorPos({0.f, kTitleBarH});
    DrawContentBackdrop(ImGui::GetWindowDrawList(), ImGui::GetCursorScreenPos(), {io.DisplaySize.x, bodyH});

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(kContentPadX, kContentPadY));
    ImGui::BeginChild("##content", ImVec2(io.DisplaySize.x, bodyH), false,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(16.f, 7.f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.f, 6.f));
    ImGui::PushStyleVar(ImGuiStyleVar_TabBarOverlineSize, 2.f);
    if (ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_DrawSelectedOverline))
    {
        if (ImGui::BeginTabItem("Main"))
        {
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.f, 6.f));
            ImGui::BeginChild("##main_body", ImVec2(-1.f, -1.f), false,
                ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            RenderMainTab();
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Config"))
        {
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.f, 8.f));
            ImGui::BeginChild("##cfg_body", ImVec2(-1.f, -1.f), false);
            RenderConfigTab();
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::PopStyleVar(3);
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::End();
}

static void PresentWindow(DxWindow& w, const ImVec4& clear)
{
    const float c4[4] = {clear.x, clear.y, clear.z, clear.w};
    g_pd3dDeviceContext->OMSetRenderTargets(1, &w.rtv, nullptr);
    g_pd3dDeviceContext->ClearRenderTargetView(w.rtv, c4);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    w.swapChain->Present(1, 0);
}


int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int)
{
    WNDCLASSEXW wc = {sizeof(wc), CS_CLASSDC, WndProc, 0L, 0L, GetModuleHandle(nullptr),
        nullptr, nullptr, nullptr, nullptr, L"WhisperDeletor", nullptr};
    wc.hIcon = (HICON)LoadImageW(nullptr, L"whisper.ico", IMAGE_ICON, 0, 0, LR_LOADFROMFILE | LR_DEFAULTSIZE | LR_SHARED);
    wc.hIconSm = wc.hIcon;
    RegisterClassExW(&wc);

    const int mainW = (int)kMainW, logW = (int)kLogW, H = (int)kWinH;
    const int totalW = mainW + kWindowGap + logW;
    int sx = GetSystemMetrics(SM_CXSCREEN), sy = GetSystemMetrics(SM_CYSCREEN);
    int startX = (sx - totalW) / 2, startY = (sy - H) / 2;

    g_mainWin.hwnd = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, L"Whisper's Discord Deletor",
        WS_POPUP | WS_VISIBLE, startX, startY, mainW, H, nullptr, nullptr, wc.hInstance, nullptr);
    g_logWin.hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"Whisper Deletor - Log",
        WS_POPUP | WS_VISIBLE, startX + mainW + kWindowGap, startY, logW, H, nullptr, nullptr, wc.hInstance, nullptr);
    SetWindowLongPtrW(g_mainWin.hwnd, GWLP_USERDATA, kRoleMain);
    SetWindowLongPtrW(g_logWin.hwnd,  GWLP_USERDATA, kRoleLog);
    SetupPopupWindow(g_mainWin.hwnd, mainW, H);
    SetupPopupWindow(g_logWin.hwnd, logW, H);

    if (!CreateD3DDevice()) { CleanupD3D(); UnregisterClassW(wc.lpszClassName, wc.hInstance); return 1; }
    if (!CreateSwapChainFor(g_mainWin, mainW, H) || !CreateSwapChainFor(g_logWin, logW, H))
    { CleanupD3D(); UnregisterClassW(wc.lpszClassName, wc.hInstance); return 1; }

    IMGUI_CHECKVERSION();
    g_imguiMain = ImGui::CreateContext();
    g_imguiLog  = ImGui::CreateContext();

    ImGui::SetCurrentContext(g_imguiMain);
    ImGuiIO& ioMain = ImGui::GetIO();
    ioMain.IniFilename = nullptr;
    ImGui_ImplWin32_Init(g_mainWin.hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);
    ApplyWhisperTheme();
    ApplyFonts(ioMain, g_fontsMain);

    ImGui::SetCurrentContext(g_imguiLog);
    ImGuiIO& ioLog = ImGui::GetIO();
    ioLog.IniFilename = nullptr;
    ImGui_ImplWin32_Init(g_logWin.hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);
    ApplyWhisperTheme();
    ApplyFonts(ioLog, g_fontsLog);

    ImGui::SetCurrentContext(g_imguiMain);
    CreateIconTexture();
    
    LoadConfig();
    ApplyTopmost(s_topmost);
    ApplyStreamProof(s_streamProof);
    PositionLogBesideMain();
    g_appReady = true;

    const ImVec4 clearCol = {0.05f, 0.09f, 0.15f, 1.f};
    bool done = false;
    while (!done)
    {
        MSG msg;
        while (PeekMessage(&msg, nullptr, 0U, 0U, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;

        { std::lock_guard<std::mutex> lk(g_logMutex); for (auto& m : g_pendingLogs) AddLog(m); g_pendingLogs.clear(); }
        if (s_running && !g_workerRunning) s_running = false;

        
        if (g_needsReposition && g_repositionSource)
        {
            if (g_repositionSource == g_mainWin.hwnd && g_logVisible && g_logWin.hwnd)
            {
                RECT mr;
                if (GetWindowRect(g_mainWin.hwnd, &mr))
                {
                    int logH = mr.bottom - mr.top;
                    SetWindowPos(g_logWin.hwnd, nullptr, mr.right + kWindowGap, mr.top, 
                        (int)kLogW, logH, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
                }
            }
            else if (g_repositionSource == g_logWin.hwnd && g_mainWin.hwnd)
            {
                RECT lr;
                if (GetWindowRect(g_logWin.hwnd, &lr))
                {
                    int mainH = lr.bottom - lr.top;
                    SetWindowPos(g_mainWin.hwnd, nullptr, lr.left - kWindowGap - (int)kMainW, 
                        lr.top, (int)kMainW, mainH, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
                }
            }
            g_needsReposition = false;
            g_repositionSource = nullptr;
        }

        ImGui::SetCurrentContext(g_imguiMain);
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        RenderMainWindow();
        ImGui::Render();
        PresentWindow(g_mainWin, clearCol);

        if (g_logVisible && g_logWin.hwnd && IsWindowVisible(g_logWin.hwnd))
        {
            ImGui::SetCurrentContext(g_imguiLog);
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();
            RenderLogWindow();
            ImGui::Render();
            PresentWindow(g_logWin, clearCol);
        }
    }

    if (g_iconSRV) g_iconSRV->Release();
    ImGui::SetCurrentContext(g_imguiLog);
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext(g_imguiLog);
    ImGui::SetCurrentContext(g_imguiMain);
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext(g_imguiMain);
    CleanupD3D();
    DestroyWindow(g_logWin.hwnd);
    DestroyWindow(g_mainWin.hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return 0;
}


bool CreateD3DDevice()
{
    D3D_FEATURE_LEVEL fl;
    const D3D_FEATURE_LEVEL levels[2] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    return D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2,
        D3D11_SDK_VERSION, &g_pd3dDevice, &fl, &g_pd3dDeviceContext) == S_OK;
}

bool CreateSwapChainFor(DxWindow& w, UINT width, UINT height)
{
    w.width = width;
    w.height = height;
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = width;
    sd.BufferDesc.Height = height;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = w.hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    IDXGIDevice* dxgiDevice = nullptr;
    IDXGIAdapter* adapter = nullptr;
    IDXGIFactory* factory = nullptr;
    if (FAILED(g_pd3dDevice->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))) return false;
    if (FAILED(dxgiDevice->GetAdapter(&adapter))) { dxgiDevice->Release(); return false; }
    if (FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) { adapter->Release(); dxgiDevice->Release(); return false; }
    HRESULT hr = factory->CreateSwapChain(g_pd3dDevice, &sd, &w.swapChain);
    factory->Release();
    adapter->Release();
    dxgiDevice->Release();
    if (FAILED(hr)) return false;

    ID3D11Texture2D* back = nullptr;
    w.swapChain->GetBuffer(0, IID_PPV_ARGS(&back));
    if (back)
    {
        g_pd3dDevice->CreateRenderTargetView(back, nullptr, &w.rtv);
        back->Release();
    }
    return w.rtv != nullptr;
}

void CleanupSwapChain(DxWindow& w)
{
    if (w.rtv) { w.rtv->Release(); w.rtv = nullptr; }
    if (w.swapChain) { w.swapChain->Release(); w.swapChain = nullptr; }
}

void CleanupD3D()
{
    CleanupSwapChain(g_mainWin);
    CleanupSwapChain(g_logWin);
    if (g_pd3dDeviceContext) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; }
    if (g_pd3dDevice)        { g_pd3dDevice->Release();        g_pd3dDevice = nullptr; }
}


LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (!g_appReady)
        return DefWindowProcW(hWnd, msg, wParam, lParam);

    const UINT_PTR role = GetWindowLongPtrW(hWnd, GWLP_USERDATA);
    if (role == kRoleMain)      ImGui::SetCurrentContext(g_imguiMain);
    else if (role == kRoleLog)  ImGui::SetCurrentContext(g_imguiLog);

    
    if (msg != WM_CLOSE && msg != WM_DESTROY && msg != WM_SYSCOMMAND && msg != WM_NCHITTEST &&
        msg != WM_NCLBUTTONDOWN && msg != WM_NCLBUTTONUP && msg != WM_NCRBUTTONDOWN && msg != WM_NCRBUTTONUP)
    {
        if (g_imguiMain && g_imguiLog && ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
            return true;
    }

    switch (msg)
    {
    case WM_NCLBUTTONDOWN:
    case WM_NCRBUTTONDOWN:
    case WM_NCLBUTTONUP:
    case WM_NCRBUTTONUP:
        
        return 0;
    case WM_SYSCOMMAND:
        if ((wParam & 0xFFF0) == SC_KEYMENU) return 0;
        if ((wParam & 0xFFF0) == SC_CLOSE)   return 0;
        if ((wParam & 0xFFF0) == SC_MINIMIZE) return 0;
        if ((wParam & 0xFFF0) == SC_MAXIMIZE) return 0;
        break;
    case WM_CLOSE:
        if (role == kRoleLog)
        {
            ShowWindow(hWnd, SW_HIDE);
            g_logVisible = false;
            return 0;
        }
        
        if (!g_wantClose) return 0;
        ShutdownApp();
        return 0;
    case WM_MOVE:
        
        return 0;
    case WM_DESTROY:
        
        if (!g_wantClose && role == kRoleMain) return 0;
        if (role == kRoleMain)
        {
            g_mainWin.hwnd = nullptr;
            if (g_logWin.hwnd) { DestroyWindow(g_logWin.hwnd); g_logWin.hwnd = nullptr; }
            PostQuitMessage(0);
        }
        else if (role == kRoleLog)
            g_logWin.hwnd = nullptr;
        return 0;
    case WM_NCHITTEST:
        return HTCLIENT;
    case WM_ACTIVATE:
    case WM_ACTIVATEAPP:
    case WM_NCACTIVATE:
        
        break;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}
