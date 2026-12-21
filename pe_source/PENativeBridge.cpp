#include <windows.h>
#include <commdlg.h>
#include <commctrl.h>
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#include "PluginCore/FxPluginWrapper.h"
#include "VsInterface.h"
#include "VsInterfaceTexture.h"
#include "VsUtility.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <list>
#include <map>
#include <limits>
#include <sstream>
#include <set>
#include <string>
#include <utility>
#include <vector>

static const sPluginClassID PLUGIN_CLASS_ID(0x50454E42, 0x52494447);
static const char kMagic[8] = {'P','E','N','B','R','G','1','\0'};
static HICON g_exportIcon = NULL;
static HICON g_importIcon = NULL;

static const wchar_t kReceiverClass[] = L"PENativeBridgeConfirmReceiver_2";
static const ULONG_PTR kOfferMagic = 0x50454E32;
static const UINT kPrompt = WM_APP + 81;
static const UINT kQuerySubmaterials = WM_APP + 82;
static std::wstring g_offer;

struct MaterialRecord {
    uint32_t haveMaterial = 0;
    float rgba[4] = {0.8f, 0.8f, 0.8f, 1.f};
    std::string materialName, textures[3], textureNames[3];
};

struct MeshRecord : MaterialRecord {
    std::string name;
    float transform[16] = {};
    int32_t pointCount = 0;
    int32_t pathCount = 0;
    int32_t colorComp = 0;
    int32_t faceCount = 0;
    std::vector<float> points, normals, uv, colors;
    std::vector<uint32_t> faces;
    std::vector<MaterialRecord> submaterials;
    std::vector<unsigned char> faceSlots;
};

struct SubmaterialApi {
    typedef int (*SetFieldSlot)(VS_KEY, int, int);
    typedef int (*SetFaceSlots)(VS_KEY, int, const unsigned char*);
    typedef int (*ReadFaceSlots)(VS_KEY, int&, const unsigned char*&);
    typedef int (*ReadFieldSlot)(VS_KEY, int, int&, char*);
    typedef int (*ClearFieldSlot)(VS_KEY, int);
    typedef int (*FieldSlotCount)(VS_KEY);
    SetFieldSlot field = nullptr;
    SetFaceSlots faces = nullptr;
    ReadFaceSlots readFaces = nullptr;
    ReadFieldSlot read = nullptr;
    ClearFieldSlot clear = nullptr;
    FieldSlotCount count = nullptr;

    SubmaterialApi() {
        const HMODULE engine = GetModuleHandleW(L"3dgs.dll");
        if (!engine) return;
        field = reinterpret_cast<SetFieldSlot>(GetProcAddress(engine, "?VsSetFieldSubMaterial@@YAH_JHH@Z"));
        faces = reinterpret_cast<SetFaceSlots>(GetProcAddress(engine, "?VsSetTriMeshFaceMaterials@@YAH_JHPEBE@Z"));
        readFaces = reinterpret_cast<ReadFaceSlots>(GetProcAddress(engine, "?VsShowTriMeshFaceMaterials@@YAH_JAEAHAEAPEBE@Z"));
        read = reinterpret_cast<ReadFieldSlot>(GetProcAddress(engine, "?VsShowFieldSubMaterial@@YAH_JHAEAHPEAD@Z"));
        clear = reinterpret_cast<ClearFieldSlot>(GetProcAddress(engine, "?VsClearFieldSubMaterial@@YAH_JH@Z"));
        count = reinterpret_cast<FieldSlotCount>(GetProcAddress(engine, "?VsShowFieldSubMaterialCount@@YAH_J@Z"));
    }
    bool available() const { return field && faces && read && clear && count; }
};

static const SubmaterialApi& submaterialApi() {
    static const SubmaterialApi api;
    return api;
}

template<class T> static bool writeValue(std::ofstream& out, const T& value) {
    out.write(reinterpret_cast<const char*>(&value), sizeof(T));
    return out.good();
}

template<class T> static bool readValue(std::ifstream& in, T& value) {
    in.read(reinterpret_cast<char*>(&value), sizeof(T));
    return in.good();
}

static bool writeString(std::ofstream& out, const std::string& value) {
    const uint32_t size = static_cast<uint32_t>(value.size());
    return size <= 1024 * 1024 && writeValue(out, size) &&
        (out.write(value.data(), size), out.good());
}

static bool readString(std::ifstream& in, std::string& value) {
    uint32_t size = 0;
    if (!readValue(in, size) || size > 1024 * 1024) return false;
    value.resize(size);
    in.read(&value[0], size);
    return in.good();
}

template<class T> static bool writeVector(std::ofstream& out, const std::vector<T>& values) {
    if (values.size() > 300000000) return false;
    const uint64_t size = static_cast<uint64_t>(values.size());
    return writeValue(out, size) &&
        (out.write(reinterpret_cast<const char*>(values.data()), values.size() * sizeof(T)), out.good());
}

template<class T> static bool readVector(std::ifstream& in, std::vector<T>& values, uint64_t maxCount) {
    uint64_t size = 0;
    if (!readValue(in, size) || size > maxCount) return false;
    const auto current = in.tellg();
    in.seekg(0, std::ios::end);
    const auto end = in.tellg();
    in.seekg(current);
    if (!in || current < 0 || end < current || size > static_cast<uint64_t>(end - current) / sizeof(T)) return false;
    values.resize(static_cast<size_t>(size));
    in.read(reinterpret_cast<char*>(values.data()), static_cast<std::streamsize>(size * sizeof(T)));
    return in.good();
}

static bool isTriMesh(VS_KEY key) {
    char type[64] = {};
    VsShowKeyType(key, type);
    return _stricmp(type, "trimesh") == 0 || _stricmp(type, "trimeshes") == 0 ||
        strstr(type, "TriMesh") || strstr(type, "trimesh");
}

static bool validModelTreeKey(VS_KEY key) {
    if (!key || key == INVALID_KEY) return false;
    char path[2048] = {};
    VsShowFieldPathName(key, path);
    const std::string value(path);
    const std::string currentRoot = "/scene/modules/main/model";
    const std::string legacyRoot = "/scene/model";
    return value == currentRoot || value.compare(0, currentRoot.size() + 1, currentRoot + "/") == 0 ||
        value == legacyRoot || value.compare(0, legacyRoot.size() + 1, legacyRoot + "/") == 0;
}

static const char* activeModelRoot() {
    const VS_KEY selected = FxGetFirstSelectKey();
    if (selected && selected != INVALID_KEY) {
        char path[2048] = {};
        VsShowFieldPathName(selected, path);
        const std::string value(path);
        const std::string project = "/scene/modules/main/model";
        const std::string model = "/scene/model";
        if (value == project || value.compare(0, project.size() + 1, project + "/") == 0) return "/scene/modules/main/model";
        if (value == model || value.compare(0, model.size() + 1, model + "/") == 0) return "/scene/model";
    }
    const VS_KEY standalone = VsFieldExists("/scene/model");
    const VS_KEY project = VsFieldExists("/scene/modules/main/model");
    LPCTSTR projectPath = FxGetProjectPath();
    if (projectPath && projectPath[0] && project && project != INVALID_KEY) return "/scene/modules/main/model";
    if ((!projectPath || !projectPath[0]) && standalone && standalone != INVALID_KEY) return "/scene/model";
    if (project && project != INVALID_KEY && (!standalone || standalone == INVALID_KEY)) return "/scene/modules/main/model";
    if (standalone && standalone != INVALID_KEY && (!project || project == INVALID_KEY)) return "/scene/model";
    // 两个根同时存在时，项目路径由当前模型树选择决定；没有选择则优先项目根。
    if (project && project != INVALID_KEY) return "/scene/modules/main/model";
    if (standalone && standalone != INVALID_KEY) return "/scene/model";
    return NULL;
}

static HICON createBridgeIcon(bool importing) {
    constexpr int size = 16;
    BITMAPV5HEADER header = {};
    header.bV5Size = sizeof(header); header.bV5Width = size; header.bV5Height = -size;
    header.bV5Planes = 1; header.bV5BitCount = 32; header.bV5Compression = BI_BITFIELDS;
    header.bV5RedMask = 0x00ff0000; header.bV5GreenMask = 0x0000ff00;
    header.bV5BlueMask = 0x000000ff; header.bV5AlphaMask = 0xff000000;
    void* pixels = nullptr;
    HBITMAP color = CreateDIBSection(nullptr, reinterpret_cast<BITMAPINFO*>(&header), DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (!color || !pixels) { if (color) DeleteObject(color); return nullptr; }
    auto dst = static_cast<uint32_t*>(pixels);
    uint16_t transparency[size] = {};
    for (int y = 0; y < size; ++y) for (int x = 0; x < size; ++x) {
        const int dx = std::abs(2*x - 15);
        const int ay = importing ? y : 10-y;
        const bool arrow = (ay >= 1 && ay <= 6 && dx <= 3) || (ay >= 6 && ay <= 10 && dx <= 2*(10-ay)+1);
        const bool tray = (y >= 10 && y <= 13 && (x == 2 || x == 13)) || (y == 14 && x >= 3 && x <= 12);
        *dst++ = arrow ? (importing ? 0xff198862 : 0xff367bd1) : tray ? 0xff66778a : 0;
        if (!arrow && !tray) transparency[y] |= static_cast<uint16_t>(1u << ((x / 8)*8 + 7-x%8));
    }
    HBITMAP mask = CreateBitmap(size, size, 1, 1, transparency);
    ICONINFO info = {}; info.fIcon = TRUE; info.hbmColor = color; info.hbmMask = mask;
    HICON icon = mask ? CreateIconIndirect(&info) : nullptr;
    if (mask) DeleteObject(mask);
    DeleteObject(color);
    return icon;
}

class BridgeProgress {
    HWND window = nullptr, label = nullptr, bar = nullptr;
    HINSTANCE instance = nullptr;
    ATOM windowClass = 0;
    HFONT font = nullptr;

    static const wchar_t* className() { return L"PENativeBridgeProgressWindow"; }
    static LRESULT CALLBACK wndProc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
        return DefWindowProcW(hwnd, message, wp, lp);
    }
public:
    explicit BridgeProgress(const wchar_t* title) {
        INITCOMMONCONTROLSEX controls = {sizeof(controls), ICC_PROGRESS_CLASS};
        InitCommonControlsEx(&controls);
        HWND owner = FxGetMainAppHwnd();
        RECT bounds = {};
        if (!owner || !GetWindowRect(owner, &bounds)) return;
        const UINT dpi = GetDpiForWindow(owner);
        const auto scale = [dpi](int value) { return MulDiv(value, dpi, 96); };
        constexpr DWORD style = WS_POPUP | WS_CAPTION;
        constexpr DWORD exStyle = WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
        const int clientWidth = scale(384), margin = scale(16);
        RECT frame = {0, 0, clientWidth, scale(74)};
        if (!AdjustWindowRectExForDpi(&frame, style, FALSE, exStyle, dpi)) return;
        const int w = frame.right - frame.left, h = frame.bottom - frame.top;

        // A top-level STATIC paints its caption text again in the client area.
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&wndProc), &instance)) return;
        WNDCLASSW cls = {};
        cls.lpfnWndProc = wndProc;
        cls.hInstance = instance;
        cls.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        cls.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
        cls.lpszClassName = className();
        windowClass = RegisterClassW(&cls);
        if (!windowClass) return;
        window = CreateWindowExW(exStyle, className(), title, style,
            (bounds.left + bounds.right - w) / 2, (bounds.top + bounds.bottom - h) / 2,
            w, h, owner, nullptr, instance, nullptr);
        if (!window) return;
        label = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_NOPREFIX | SS_CENTERIMAGE,
            margin, scale(12), clientWidth - 2 * margin, scale(24), window, nullptr, instance, nullptr);
        bar = CreateWindowExW(0, PROGRESS_CLASSW, L"", WS_CHILD | WS_VISIBLE | PBS_SMOOTH,
            margin, scale(44), clientWidth - 2 * margin, scale(15), window, nullptr, instance, nullptr);
        NONCLIENTMETRICSW metrics = {sizeof(metrics)};
        if (SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0, dpi))
            font = CreateFontIndirectW(&metrics.lfMessageFont);
        if (label) SendMessageW(label, WM_SETFONT,
            reinterpret_cast<WPARAM>(font ? font : GetStockObject(DEFAULT_GUI_FONT)), FALSE);
        if (bar) SendMessageW(bar, PBM_SETRANGE32, 0, 100);
        ShowWindow(window, SW_SHOWNOACTIVATE);
    }
    BridgeProgress(const BridgeProgress&) = delete;
    BridgeProgress& operator=(const BridgeProgress&) = delete;
    ~BridgeProgress() { close(); }
    void close() {
        if (window) DestroyWindow(window);
        window = label = bar = nullptr;
        if (font) DeleteObject(font);
        font = nullptr;
        if (windowClass) UnregisterClassW(className(), instance);
        windowClass = 0;
    }
    void update(int percent, const wchar_t* stage) {
        if (!window) return;
        wchar_t text[160] = {};
        swprintf_s(text, L"%s  ·  %d%%", stage, percent);
        if (label) SetWindowTextW(label, text);
        if (bar) SendMessageW(bar, PBM_SETPOS, percent, 0);
        // Paint only; do not dispatch arbitrary PE commands during scene updates.
        RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
    }
    void marquee(const wchar_t* stage) {
        if (label) SetWindowTextW(label, stage);
        if (bar) {
            SetWindowLongPtrW(bar, GWL_STYLE, GetWindowLongPtrW(bar, GWL_STYLE) | PBS_MARQUEE);
            SendMessageW(bar, PBM_SETMARQUEE, TRUE, 35);
        }
    }
};

static bool ensurePbr(VS_KEY field) {
    char shader[1024] = {};
    if (VsShowShaderByKey(field, shader) && _stricmp(shader, "pbr") == 0) return true;
    return VsAttachShaderByKey(field, "pbr") && VsShowShaderByKey(field, shader) && _stricmp(shader, "pbr") == 0;
}

static std::string relativeModelPath(const std::string& source) {
    // PENB names use the PE code page. Sanitize path separators without
    // interpreting a DBCS trail byte (e.g. 0x5C) as a separator.
    wchar_t wide[32768] = {};
    if (!MultiByteToWideChar(54936, 0, source.c_str(), -1, wide, 32768)) return {};
    std::wstring result, part;
    for (wchar_t c : std::wstring(wide) + L"/") {
        if (c == L'/') {
            if (part.empty() || part == L"." || part == L"..") return {};
            if (!result.empty()) result += L'/';
            result += part;
            part.clear();
        } else {
            part += (c < 32 || wcschr(L"\\:*?\"<>|", c)) ? L'_' : c;
            if (part.size() > 200 || result.size() + part.size() > 700) return {};
        }
    }
    BOOL substituted = FALSE;
    const UINT cp = GetACP();
    char bytes[2048] = {};
    if (!WideCharToMultiByte(cp, 0, result.c_str(), -1, bytes, sizeof(bytes), nullptr,
                            cp == CP_UTF8 ? nullptr : &substituted) || substituted) return {};
    return bytes;
}

static bool ownedBridgeField(VS_KEY field) {
    const char tag[] = "PENativeStaticV1";
    long size = 0;
    VsShowUserDataSizeByKey(field, size);
    if (size != sizeof(tag) && size != sizeof(tag) - 1) return false;
    if (VsOpenFieldByKey(field) != field) return false;
    char data[sizeof(tag)] = {};
    VsShowUserData(size, data);
    VsCloseField();
    return !memcmp(tag, data, sizeof(tag));
}

static void walkMeshes(VS_KEY root, std::vector<VS_KEY>& out, std::set<VS_KEY>& visited,
                       std::vector<VS_KEY>* fields = nullptr) {
    if (!root || root == INVALID_KEY || !visited.insert(root).second || visited.size() > 100000) return;
    if (isTriMesh(root)) out.push_back(root);
    else if (fields && validModelTreeKey(root)) fields->push_back(root);
    const char* types[] = {"fields", "geometries", "trimeshes", "trimesh", "meshes"};
    for (const char* type : types) {
        VS_KEY* children = NULL;
        int count = 0;
        VsShowFieldContentsByKey(root, type, count, children);
        if (!children || count <= 0 || count > 100000) continue;
        const std::vector<VS_KEY> snapshot(children, children + count);
        for (VS_KEY child : snapshot) walkMeshes(child, out, visited, fields);
    }
}

static const int kMaterialMaps[] = {VS_MAP_COLOR, VS_MAP_NORMAL, VS_MAP_OA};

static std::string utf8Path(const wchar_t* wide) {
    const int count = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (count <= 0 || count > 32768) return {};
    std::string result(count, '\0');
    if (!WideCharToMultiByte(CP_UTF8, 0, wide, -1, &result[0], count, nullptr, nullptr)) return {};
    result.pop_back();
    return result;
}

static std::string sdkTexturePath(const std::string& utf8, bool mustExist = true);
static std::string sdkTextureName(const std::string& utf8);

static std::wstring wideUtf8(const std::string& path) {
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, nullptr, 0);
    if (n <= 1) return {};
    std::wstring wide(n, L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, &wide[0], n)) return {};
    wide.pop_back();
    return wide;
}

static std::string sdkNameUtf8(const char* text) {
    if (!text || !*text) return {};
    for (UINT cp : {static_cast<UINT>(CP_UTF8), static_cast<UINT>(CP_ACP), 54936u}) {
        const DWORD flags = cp == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0;
        const int count = MultiByteToWideChar(cp, flags, text, -1, nullptr, 0);
        if (count <= 1 || count > 32768) continue;
        std::wstring wide(count, L'\0');
        if (!MultiByteToWideChar(cp, flags, text, -1, &wide[0], count)) continue;
        wide.pop_back();
        const auto utf8 = utf8Path(wide.c_str());
        if (!utf8.empty()) return utf8;
    }
    return {};
}

static std::string sdkTextureName(const std::string& utf8) {
    const auto wide = wideUtf8(utf8);
    if (wide.empty()) return {};
    const int count = WideCharToMultiByte(CP_ACP, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (count <= 1 || count > 32768) return {};
    std::string result(count, '\0');
    if (!WideCharToMultiByte(CP_ACP, 0, wide.c_str(), -1, &result[0], count, nullptr, nullptr)) return {};
    result.pop_back();
    return result;
}

static std::wstring safeTextureLeaf(const std::string& utf8) {
    std::wstring leaf = wideUtf8(utf8);
    const auto slash = leaf.find_last_of(L"\\/");
    if (slash != std::wstring::npos) leaf.erase(0, slash + 1);
    for (auto& ch : leaf) if (ch < 32 || wcschr(L"\\/:*?\"<>|", ch)) ch = L'_';
    while (!leaf.empty() && (leaf.back() == L'.' || leaf.back() == L' ')) leaf.pop_back();
    if (leaf.empty()) leaf = L"PETexture";
    if (leaf.size() > 180) leaf.resize(180);
    return leaf;
}

static std::wstring diagnosticLog() {
    wchar_t local[32768] = {};
    const DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", local, 32768);
    return len && len < 32768 ? std::wstring(local) + L"\\PENativeBridge-textures.log" : std::wstring();
}

static void traceTexture(const wchar_t* direction, int map, const wchar_t* stage,
                         const std::string& path = {}, int width = 0, int height = 0, int channels = 0) {
    const auto file = diagnosticLog();
    if (file.empty()) return;
    std::ofstream out(file.c_str(), std::ios::binary | std::ios::app);
    if (!out) return;
    SYSTEMTIME now;
    GetLocalTime(&now);
    out << now.wHour << ':' << now.wMinute << ':' << now.wSecond << ' '
        << utf8Path(direction) << " map=" << map << ' ' << utf8Path(stage)
        << " size=" << width << 'x' << height << 'x' << channels << ' ' << path << '\n';
}

static bool validKey(VS_KEY key) { return key && key != INVALID_KEY; }

static VS_KEY slotKey(VS_KEY field, int map) {
    char name[16384] = {}, path[16384] = {};
    VS_KEY key = INVALID_KEY;
    VsShowFieldPathName(field, path);
    if (path[0] && VsShowFieldTextureKey(path, key, map, 0) && validKey(key)) return key;
    if (VsShowFieldTextureNameByKey(field, name, map, 0) && name[0] &&
        VsShowTextureKeyByName(key, name) && validKey(key)) return key;
    return INVALID_KEY;
}

static void dumpMaterial(std::ostream& out, VS_KEY field, const char* stage, bool readPixels = true) {
    char path[16384] = {};
    VsShowFieldPathName(field, path);
    char shader[4096] = {};
    int index = -1, id = -1;
    VsShowFieldMaterialIDByKey(field, id);
    const BOOL hasShader = VsShowShaderByKey(field, shader);
    float d[4] = {}, a[3] = {}, s[3] = {}, e[3] = {}, brightness = 0, hdr = 0, opacity = 0;
    VsShowFieldMaterialByKey(field, index);
    VsShowMaterialDiffuseByKey(field, d[0], d[1], d[2], d[3]);
    VsShowMaterialAmbientByKey(field, a[0], a[1], a[2]);
    VsShowMaterialSpecularByKey(field, s[0], s[1], s[2]);
    VsShowMaterialEmissionByKey(field, e[0], e[1], e[2]);
    VsShowMaterialBrightnessByKey(field, brightness);
    VsShowMaterialHdrBrightnessByKey(field, hdr);
    VsShowTransparencyByKey(field, opacity);
    out << stage << " field=" << field << " path=" << path << " materialIndex=" << index
        << " materialID=" << id << " shader=" << (hasShader && shader[0] ? shader : "(none)")
        << " diffuse=" << d[0] << ',' << d[1] << ',' << d[2] << ',' << d[3]
        << " ambient=" << a[0] << ',' << a[1] << ',' << a[2]
        << " specular=" << s[0] << ',' << s[1] << ',' << s[2]
        << " emission=" << e[0] << ',' << e[1] << ',' << e[2]
        << " brightness=" << brightness << " hdr=" << hdr << " opacity=" << opacity << '\n';
    for (int map : kMaterialMaps) {
        const VS_KEY key = slotKey(field, map);
        out << "  map=" << map;
        if (!validKey(key)) { out << " unbound\n"; continue; }
        unsigned int id = 0;
        int w = 0, h = 0, c = 0, coord = -1;
        BOOL env = FALSE;
        float transform[16] = {};
        VsShowTextureId(key, id);
        VsShowTextureSize(key, w, h, c);
        const BOOL hasParam = VsShowFieldTextureParamBykey(field, env, transform, coord, map, 0);
        const char* readback = "not-tested";
        if (readPixels && w > 0 && w <= 8192 && h > 0 && h <= 8192 && c >= 1 && c <= 4) {
            std::vector<VsTexByte> bits(static_cast<size_t>(w) * h * c);
            readback = VsShowTextureBits(key, bits.data(), w, h, c) ? "ok" : "failed";
        }
        out << " key=" << key << " id=" << id << " size=" << w << 'x' << h << 'x' << c
            << " uv=" << (hasParam ? coord : -1) << " bits=" << readback;
        if (hasParam) {
            out << " env=" << env << " uvMatrix=";
            for (int j = 0; j < 16; ++j) { if (j) out << ','; out << transform[j]; }
        }
        out << '\n';
    }
}

static void dumpGeometry(std::ostream& out, VS_KEY mesh) {
    float cube = 0.f, *p = nullptr, *n = nullptr, *uv = nullptr, *colors = nullptr;
    int vertices = 0, channels = 0, colorComp = 0, faces = 0, materialID = -1;
    unsigned int* indices = nullptr;
    char shader[4096] = {};
    const BOOL hasShader = VsShowShaderByKey(mesh, shader);
    VsShowFieldMaterialIDByKey(mesh, materialID);
    VsShowTriMeshDataRef(mesh, 0, cube, vertices, channels, p, n, uv, colors, colorComp, faces, indices);
    int invalidNormals = 0, sampledNormals = 0, flipped = 0, sampledFaces = 0;
    if (n && vertices > 0) {
        sampledNormals = (std::min)(vertices, 16384);
        for (int i = 0; i < sampledNormals; ++i) {
            const float* v = n + static_cast<size_t>(i) * 3;
            const float l2 = v[0]*v[0]+v[1]*v[1]+v[2]*v[2];
            if (!std::isfinite(l2) || l2 < 1.e-12f) ++invalidNormals;
        }
    }
    if (n && p && indices && vertices > 0 && faces > 0) {
        for (int i = 0; i < (std::min)(faces, 16384); ++i) {
            const auto* f = indices + static_cast<size_t>(i) * 3;
            const auto count = static_cast<unsigned int>(vertices);
            if (f[0] >= count || f[1] >= count || f[2] >= count) continue;
            const auto* a = p + 3ull*f[0]; const auto* b = p + 3ull*f[1]; const auto* c = p + 3ull*f[2];
            const float u[] = {b[0]-a[0], b[1]-a[1], b[2]-a[2]};
            const float v[] = {c[0]-a[0], c[1]-a[1], c[2]-a[2]};
            const float cross[] = {u[1]*v[2]-u[2]*v[1], u[2]*v[0]-u[0]*v[2], u[0]*v[1]-u[1]*v[0]};
            const float* norm = n + 3ull*f[0];
            const float dot = cross[0]*norm[0]+cross[1]*norm[1]+cross[2]*norm[2];
            if (!std::isfinite(dot) || dot == 0.f) continue;
            ++sampledFaces;
            if (dot < 0.f) ++flipped;
        }
    }
    out << "  mesh=" << mesh << " vertices=" << vertices << " faces=" << faces
        << " uvChannels=" << (uv ? channels : 0) << " colorComp=" << (colors ? colorComp : 0)
        << " invalidNormals=" << invalidNormals << '/' << sampledNormals
        << " oppositeWinding=" << flipped << '/' << sampledFaces << " materialID=" << materialID
        << " shader=" << (hasShader && shader[0] ? shader : "(none)") << '\n';
    // The native bridge writes one interleaved UV pair per vertex. For multi-UV
    // DH meshes log only the channel count until their storage layout is verified.
    if (uv && channels == 1 && vertices > 0) {
        const float inf = std::numeric_limits<float>::infinity();
        float minU = inf, minV = inf, maxU = -inf, maxV = -inf;
        int finite = 0;
        for (int i = 0; i < vertices; ++i) {
            const auto* at = uv + static_cast<size_t>(i) * 2;
            if (!std::isfinite(at[0]) || !std::isfinite(at[1])) continue;
            minU = (std::min)(minU, at[0]); maxU = (std::max)(maxU, at[0]);
            minV = (std::min)(minV, at[1]); maxV = (std::max)(maxV, at[1]);
            ++finite;
        }
        int sample = 0, flat = 0;
        for (int i = 0; indices && i < (std::min)(faces, 16384); ++i) {
            const auto* tri = indices + static_cast<size_t>(i) * 3;
            if (tri[0] >= static_cast<unsigned>(vertices) || tri[1] >= static_cast<unsigned>(vertices) || tri[2] >= static_cast<unsigned>(vertices)) continue;
            const auto *a = uv + static_cast<size_t>(tri[0])*2, *b = uv + static_cast<size_t>(tri[1])*2, *c = uv + static_cast<size_t>(tri[2])*2;
            const double area = (double(b[0])-a[0])*(double(c[1])-a[1]) - (double(b[1])-a[1])*(double(c[0])-a[0]);
            if (!std::isfinite(area)) continue;
            ++sample;
            if (std::abs(area) <= 1.e-12) ++flat;
        }
        out << "    uvBounds=" << minU << ',' << minV << ".." << maxU << ',' << maxV
            << " finite=" << finite << '/' << vertices << " flatUVFaces=" << flat << '/' << sample << '\n';
    }

}

static FX_PTR inspectSelectedMaterial(FX_PTR) {
    const VS_KEY selected = FxGetFirstSelectKey();
    if (!validModelTreeKey(selected)) {
        MessageBoxW(FxGetMainAppHwnd(), L"请先在模型树里选中一个网格节点。", L"互导材质诊断", MB_OK);
        return 0;
    }
    std::vector<VS_KEY> meshes;
    std::set<VS_KEY> visited, fields{selected};
    walkMeshes(selected, meshes, visited);
    for (const VS_KEY mesh : meshes) {
        VS_KEY parent = INVALID_KEY;
        VsShowOwner(mesh, parent);
        if (validKey(parent)) fields.insert(parent);
    }
    SYSTEMTIME now;
    GetLocalTime(&now);
    std::ostringstream out;
    out << "1.3.22 selected material snapshot " << now.wHour << ':' << now.wMinute << ':' << now.wSecond << '\n';
    for (const VS_KEY field : fields) dumpMaterial(out, field, "selected", false);
    for (const VS_KEY mesh : meshes) dumpGeometry(out, mesh);
    const std::string bytes = out.str();
    // Use a distinct, closed file for each snapshot; verify the write before reporting success.
    const auto log = diagnosticLog();
    GUID guid;
    wchar_t id[40] = {};
    std::wstring file;
    DWORD error = ERROR_PATH_NOT_FOUND;
    if (!log.empty() && SUCCEEDED(CoCreateGuid(&guid)) && StringFromGUID2(guid, id, 40)) {
        file = log.substr(0, log.find_last_of(L'\\') + 1) + L"PENativeBridge-material-" + id + L".txt";
        HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) error = GetLastError();
        else {
            DWORD written = 0;
            if (!WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr)) error = GetLastError();
            else if (written != bytes.size()) error = ERROR_WRITE_FAULT;
            else if (!FlushFileBuffers(h)) error = GetLastError();
            else error = ERROR_SUCCESS;
            if (!CloseHandle(h) && !error) error = GetLastError();
        }
    }
    std::wstring message = error ? L"诊断文件未成功写入，Windows 错误：" + std::to_wstring(error) : L"已写入并关闭：\n" + file;
    message += L"\n\n网格数：" + std::to_wstring(meshes.size());
    const auto bounds = bytes.find("uvBounds=");
    if (bounds != std::string::npos) {
        const auto line = bytes.substr(bounds, bytes.find('\n', bounds) - bounds);
        message += L"\n" + std::wstring(line.begin(), line.end());
    }
    MessageBoxW(FxGetMainAppHwnd(), message.c_str(), L"互导材质与 UV 诊断", MB_OK);
    return 0;
}

struct ComScope {
    HRESULT state = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ~ComScope() { if (SUCCEEDED(state)) CoUninitialize(); }
};

static bool decodeTexture(const std::string& path, UINT channels, UINT& w, UINT& h,
                          std::vector<VsTexByte>& pixels) {
    using Microsoft::WRL::ComPtr;
    const std::wstring wide = wideUtf8(path);
    if (wide.empty()) return false;
    ComScope com;
    if (FAILED(com.state) && com.state != RPC_E_CHANGED_MODE) return false;
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> convert;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.GetAddressOf()))) ||
        FAILED(factory->CreateDecoderFromFilename(wide.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, decoder.GetAddressOf())) ||
        FAILED(decoder->GetFrame(0, frame.GetAddressOf())) || FAILED(frame->GetSize(&w, &h)) ||
        !w || !h || w > 8192 || h > 8192 || FAILED(factory->CreateFormatConverter(convert.GetAddressOf()))) return false;
    const auto& format = channels == 4 ? GUID_WICPixelFormat32bppRGBA : GUID_WICPixelFormat24bppRGB;
    if (FAILED(convert->Initialize(frame.Get(), format, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return false;
    const UINT stride = w * channels;
    pixels.resize(static_cast<size_t>(stride) * h);
    return SUCCEEDED(convert->CopyPixels(nullptr, stride, static_cast<UINT>(pixels.size()), pixels.data()));
}


static VS_KEY exportTextureKey(VS_KEY field, VS_KEY geometry, int map) {
    VS_KEY tex = INVALID_KEY;
    // Prefer the map-specific name exposed by the material field. Some SDK builds
    // return the color slot when the path query is attempted first.
    for (VS_KEY key : {field, geometry}) {
        if (!key || key == INVALID_KEY) continue;
        char name[16384] = {};
        if (VsShowFieldTextureNameByKey(key, name, map, 0) && name[0] &&
            VsShowTextureKeyByName(tex, name) && validKey(tex)) return tex;
        tex = INVALID_KEY;
    }
    // Fall back to the path query for SDK builds that do not expose slot names.
    char path[16384] = {};
    if (field) VsShowFieldPathName(field, path);
    if (path[0] && VsShowFieldTextureKey(path, tex, map, 0) && validKey(tex)) return tex;
    return INVALID_KEY;
}

// Check the produced file rather than relying on the SDK encoder status.
static bool exportPngWritten(const std::wstring& path, int width, int height) {
    std::ifstream in(path.c_str(), std::ios::binary | std::ios::ate);
    if (!in || in.tellg() < std::streamoff(45)) return false;
    const unsigned char signature[] = {137,80,78,71,13,10,26,10,0,0,0,13,73,72,68,82};
    const unsigned char iend[] = {0,0,0,0,73,69,78,68,174,66,96,130};
    unsigned char header[24] = {}, tail[12] = {};
    in.seekg(0, std::ios::beg);
    if (!in.read(reinterpret_cast<char*>(header), sizeof(header)) ||
        memcmp(header, signature, sizeof(signature))) return false;
    const auto be32 = [](const unsigned char* p) {
        return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
    };
    if (be32(header + 16) != uint32_t(width) || be32(header + 20) != uint32_t(height)) return false;
    in.seekg(-static_cast<std::streamoff>(sizeof(tail)), std::ios::end);
    return in.read(reinterpret_cast<char*>(tail), sizeof(tail)) && !memcmp(tail, iend, sizeof(iend));
}

static std::string readExportTexture(VS_KEY tex, int map, int& lost, const std::string& nativeName) {
    char filename[32768] = {};
    VsShowTextureFileName(tex, filename);
    for (UINT cp : {static_cast<UINT>(CP_UTF8), static_cast<UINT>(CP_ACP)}) {
        wchar_t wide[32768] = {}, absolute[32768] = {};
        if (!filename[0] || !MultiByteToWideChar(cp, cp == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0, filename, -1, wide, 32768)) continue;
        const DWORD len = GetFullPathNameW(wide, 32768, absolute, nullptr);
        if (!len || len >= 32768) continue;
        const DWORD attrs = GetFileAttributesW(absolute);
        if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY)) return utf8Path(absolute);
    }
    int w = 0, h = 0, components = 0;
    VsShowTextureSize(tex, w, h, components);
    if (w > 0 && h > 0 && w <= 8192 && h <= 8192 && components >= 1 && components <= 4) {
        std::vector<VsTexByte> bits(static_cast<size_t>(w) * h * components);
        if (VsShowTextureBits(tex, bits.data(), w, h, components)) {
            wchar_t local[32768] = {}, guid[40] = {};
            GUID id;
            const auto n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, 32768);
            if (n && n < 32768 && SUCCEEDED(CoCreateGuid(&id)) && StringFromGUID2(id, guid, 40)) {
                std::wstring dir = std::wstring(local) + L"\\PEBlenderNativeTextures\\" + guid;
                if (CreateDirectoryW((std::wstring(local) + L"\\PEBlenderNativeTextures").c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS) {
                    if (CreateDirectoryW(dir.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS) {
                    const std::string sourceLeaf = filename[0] ? std::string(filename) : nativeName;
                    const std::wstring path = dir + L"\\" + safeTextureLeaf(sourceLeaf) + L".png";
                    const std::string out = utf8Path(path.c_str());
                    const auto ansi = sdkTexturePath(out, false);
                    if (!ansi.empty() && !out.empty()) {
                        // PE texture readback is bottom-up. Restore PNG row order,
                        // without altering mesh UVs or any of the texture channels.
                        const size_t rowBytes = static_cast<size_t>(w) * components;
                        for (int y = 0; y < h / 2; ++y) {
                            auto top = bits.begin() + static_cast<size_t>(y) * rowBytes;
                            auto bottom = bits.begin() + static_cast<size_t>(h - 1 - y) * rowBytes;
                            std::swap_ranges(top, top + rowBytes, bottom);
                        }
                        VsUtSavePng(ansi.c_str(), w, h, components, bits.data());
                        if (exportPngWritten(path, w, h)) return out;
                    }
                }
                }
            }
        }
    }
    traceTexture(L"PE-to-Blender", map, L"bound-but-unreadable", filename, w, h, components);
    ++lost;
    return {};
}

static MaterialRecord captureSubmaterial(VS_KEY field, int slot, const MaterialRecord& fallback,
                                         int& lost, std::map<VS_KEY, std::string>& textureCache) {
    const auto& api = submaterialApi();
    int index = -1;
    char name[2048] = {};
    if (!slot || !api.read(field, slot, index, name) || index < 0) return fallback;
    MaterialRecord material;
    material.haveMaterial = 1;
    material.materialName = sdkNameUtf8(name);
    VsShowMaterialSphereColor(index, "diffuse", material.rgba);
    VsShowMaterialSphereTransparency(index, material.rgba[3]);
    for (float& x : material.rgba) x = std::isfinite(x) ? (std::max)(0.f, (std::min)(x, 1.f)) : 1.f;
    const char* mapNames[] = {"diffuse", "normal", "mask"};
    for (int i = 0; i < 3; ++i) {
        char textureName[32768] = {};
        VsShowMaterialSphereMap(index, mapNames[i], textureName);
        if (!textureName[0]) continue;
        VS_KEY texture = INVALID_KEY;
        if (!VsShowTextureKeyByName(texture, textureName) || !validKey(texture)) {
            ++lost;
            continue;
        }
        material.textureNames[i] = sdkNameUtf8(textureName);
        auto found = textureCache.find(texture);
        if (found == textureCache.end())
            found = textureCache.emplace(texture, readExportTexture(texture, kMaterialMaps[i], lost, material.textureNames[i])).first;
        material.textures[i] = found->second;
    }
    return material;
}

static bool captureMesh(VS_KEY meshKey, MeshRecord& record, int& lost, VS_KEY& ownerKey,
                        std::map<VS_KEY, std::string>& textureCache, bool withTextures = true,
                        bool geometryOnly = false, bool firstUvOnly = false) {
    VS_KEY owner = INVALID_KEY;
    VsShowOwner(meshKey, owner);
    VS_KEY nameKey = owner && owner != INVALID_KEY ? owner : meshKey;
    char name[1024] = {};
    VsShowFieldName(nameKey, name);
    ownerKey = nameKey;
    record.name = name[0] ? name : "Mesh";
    VsShowMaterialDiffuseByKey(nameKey, record.rgba[0], record.rgba[1], record.rgba[2], record.rgba[3]);
    for (float& x : record.rgba) x = std::isfinite(x) ? (std::max)(0.f, (std::min)(x, 1.f)) : 1.f;
    record.haveMaterial = 1;
    const auto& api = submaterialApi();
    int slotCount = 0;
    const unsigned char* faceSlots = nullptr;
    const bool hasSlots = !geometryOnly && api.readFaces && api.read &&
        api.readFaces(meshKey, slotCount, faceSlots) && slotCount > 0 && slotCount <= 100000000 && faceSlots;
    const auto originalSlots = hasSlots ? std::vector<unsigned char>(faceSlots, faceSlots + slotCount)
                                       : std::vector<unsigned char>();
    for (int i = 0; (withTextures || hasSlots) && i < 3; ++i) {
        const int map = kMaterialMaps[i];
        const VS_KEY tex = exportTextureKey(nameKey, meshKey, map);
        if (!validKey(tex)) {
            traceTexture(L"PE-to-Blender", map, L"no-binding", record.name);
            continue;
        }
        char textureName[32768] = {};
        VsShowTextureName(tex, textureName);
        record.textureNames[i] = sdkNameUtf8(textureName);
        auto it = textureCache.find(tex);
        if (it == textureCache.end())
            it = textureCache.emplace(tex, readExportTexture(tex, map, lost, record.textureNames[i])).first;
        record.textures[i] = it->second;
        if (!it->second.empty()) traceTexture(L"PE-to-Blender", map, L"sent", it->second);
    }

    VsShowNetTransformByKey(nameKey, record.transform);

    float cubeSize = 0.0f, *points = NULL, *normals = NULL, *uv = NULL, *colors = NULL;
    int colorComp = 0;
    unsigned int* faces = NULL;
    VsShowTriMeshDataRef(meshKey, 0, cubeSize, record.pointCount, record.pathCount,
        points, normals, uv, colors, colorComp, record.faceCount, faces);
    record.pathCount = uv && !geometryOnly ? record.pathCount : 0;
    if (firstUvOnly && record.pathCount > 1) record.pathCount = 1;
    record.colorComp = colors && !geometryOnly ? colorComp : 0;
    if (record.pointCount <= 0 || record.faceCount <= 0 || !points || !faces ||
        record.pointCount > 100000000 || record.faceCount > 100000000 ||
        record.pathCount < 0 || record.pathCount > 8 || record.colorComp < 0 || record.colorComp > 4) return false;
    const bool exportSlots = hasSlots && slotCount == record.faceCount;

    record.points.assign(points, points + static_cast<size_t>(record.pointCount) * 3);
    if (normals && !geometryOnly) record.normals.assign(normals, normals + static_cast<size_t>(record.pointCount) * 3);
    if (record.pathCount > 0) record.uv.assign(uv, uv + static_cast<size_t>(record.pointCount) * record.pathCount * 2);
    if (record.colorComp > 0) record.colors.assign(colors, colors + static_cast<size_t>(record.pointCount) * colorComp);
    record.faces.reserve(static_cast<size_t>(record.faceCount) * 3);
    const auto pointCount = static_cast<uint32_t>(record.pointCount);
    for (int face = 0; face < record.faceCount; ++face) {
        const auto* tri = faces + 3ull * face;
        const auto a = tri[0], b = tri[1], c = tri[2];
        if (a >= pointCount || b >= pointCount || c >= pointCount) return false;
        if (a != b && b != c && c != a) {
            record.faces.insert(record.faces.end(), tri, tri + 3);
            if (exportSlots) record.faceSlots.push_back(originalSlots[face]);
        }
    }
    record.faceCount = static_cast<int32_t>(record.faces.size() / 3);
    if (std::any_of(record.faceSlots.begin(), record.faceSlots.end(), [](unsigned char slot) { return slot != 0; })) {
        int remap[256] = {};
        for (auto& slot : record.faceSlots) {
            if (!slot) continue; // Zero refers to the field material.
            if (!remap[slot]) {
                record.submaterials.push_back(captureSubmaterial(nameKey, slot, record, lost, textureCache));
                remap[slot] = static_cast<int>(record.submaterials.size());
            }
            slot = static_cast<unsigned char>(remap[slot]);
        }
    } else {
        record.faceSlots.clear();
    }
    return record.faceCount > 0;
}

// Merge only compatible parts that belong to the very same PE field.
// Append indexed geometry without welding positions: preserve UV and normal seams.
static bool appendExportPart(MeshRecord& dst, const MeshRecord& part) {
    constexpr int32_t limit = 100000000;
    if (dst.pointCount > limit - part.pointCount || dst.faceCount > limit - part.faceCount ||
        !dst.submaterials.empty() || !part.submaterials.empty() ||
        dst.pathCount != part.pathCount || dst.colorComp != part.colorComp ||
        dst.normals.empty() != part.normals.empty() || dst.haveMaterial != part.haveMaterial ||
        dst.materialName != part.materialName || memcmp(dst.rgba, part.rgba, sizeof(dst.rgba)) ||
        memcmp(dst.transform, part.transform, sizeof(dst.transform)) ||
        !std::equal(dst.textures, dst.textures + 3, part.textures) ||
        !std::equal(dst.textureNames, dst.textureNames + 3, part.textureNames)) return false;
    const auto offset = static_cast<uint32_t>(dst.pointCount);
    const size_t firstFaceIndex = dst.faces.size();
    dst.points.insert(dst.points.end(), part.points.begin(), part.points.end());
    if (dst.pathCount == 1) {
        dst.uv.insert(dst.uv.end(), part.uv.begin(), part.uv.end());
    } else if (dst.pathCount > 1) {
        const size_t dstStride = 2ull * dst.pointCount, partStride = 2ull * part.pointCount;
        std::vector<float> uv;
        uv.reserve(dst.uv.size() + part.uv.size());
        for (int channel = 0; channel < dst.pathCount; ++channel) {
            uv.insert(uv.end(), dst.uv.data() + channel * dstStride, dst.uv.data() + (channel + 1) * dstStride);
            uv.insert(uv.end(), part.uv.data() + channel * partStride, part.uv.data() + (channel + 1) * partStride);
        }
        dst.uv.swap(uv);
    }
    dst.normals.insert(dst.normals.end(), part.normals.begin(), part.normals.end());
    dst.colors.insert(dst.colors.end(), part.colors.begin(), part.colors.end());
    dst.faces.insert(dst.faces.end(), part.faces.begin(), part.faces.end());
    for (size_t i = firstFaceIndex; i < dst.faces.size(); ++i) dst.faces[i] += offset;
    dst.pointCount += part.pointCount;
    dst.faceCount += part.faceCount;
    return true;
}

struct AncestorTransform {
    std::string path;
    float matrix[16] = {};
};

static bool writeMaterial(std::ofstream& out, const MaterialRecord& r) {
    if (!writeValue(out, r.haveMaterial)) return false;
    if (!r.haveMaterial) return true;
    out.write(reinterpret_cast<const char*>(r.rgba), sizeof(r.rgba));
    if (!out || !writeString(out, r.materialName)) return false;
    for (int i = 0; i < 3; ++i)
        if (!writeString(out, r.textures[i]) || !writeString(out, r.textureNames[i])) return false;
    return true;
}

static bool savePackage(const std::wstring& path, const std::vector<MeshRecord>& records, const std::vector<AncestorTransform>& ancestors, BridgeProgress* progress = nullptr) {
    std::ofstream out(path.c_str(), std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(kMagic, sizeof(kMagic));
    if (ancestors.size() > 100000) return false;
    const bool withSlots = std::any_of(records.begin(), records.end(), [](const MeshRecord& r) { return !r.submaterials.empty(); });
    const uint32_t version = withSlots ? 6 : ancestors.empty() ? 3 : 4;
    const uint32_t count = static_cast<uint32_t>(records.size());
    if (!writeValue(out, version) || !writeValue(out, count)) return false;
    size_t done = 0;
    for (const MeshRecord& r : records) {
        if (progress) progress->update(static_cast<int>(65 + 32 * done / records.size()), L"写入发送队列");
        ++done;
        if (!writeString(out, r.name) || !writeValue(out, r.pointCount) ||
            !writeValue(out, r.pathCount) || !writeValue(out, r.colorComp) ||
            !writeValue(out, r.faceCount)) return false;
        out.write(reinterpret_cast<const char*>(r.transform), sizeof(r.transform));
        if (!out.good() || !writeVector(out, r.points) || !writeVector(out, r.normals) ||
            !writeVector(out, r.uv) || !writeVector(out, r.colors) || !writeVector(out, r.faces) || !writeMaterial(out, r)) return false;
        if (withSlots) {
            if (!writeValue(out, static_cast<uint32_t>(r.submaterials.size()))) return false;
            for (const auto& material : r.submaterials) if (!writeMaterial(out, material)) return false;
            if (!r.submaterials.empty() && !out.write(reinterpret_cast<const char*>(r.faceSlots.data()), r.faceSlots.size())) return false;
        }
    }
    if (version == 4 || version == 6) {
        if (!writeValue(out, static_cast<uint32_t>(ancestors.size()))) return false;
        for (const auto& ancestor : ancestors) {
            if (!writeString(out, ancestor.path)) return false;
            out.write(reinterpret_cast<const char*>(ancestor.matrix), sizeof(ancestor.matrix));
            if (!out) return false;
        }
    }
    return out.good();
}

static bool readMaterial(std::ifstream& in, uint32_t version, MaterialRecord& material) {
    if (!readValue(in, material.haveMaterial) || material.haveMaterial > 1) return false;
    if (!material.haveMaterial) return true;
    if (!in.read(reinterpret_cast<char*>(material.rgba), sizeof(material.rgba))) return false;
    for (float x : material.rgba) if (!std::isfinite(x) || x < 0.f || x > 1.f) return false;
    const auto readText = [&](std::string& text) {
        return readString(in, text) && text.size() <= 32768 && text.find('\0') == std::string::npos;
    };
    if (!readText(material.materialName)) return false;
    for (int i = 0; i < 3; ++i) {
        if (!readText(material.textures[i])) return false;
        if (version >= 3 && !readText(material.textureNames[i])) return false;
    }
    return true;
}

static bool loadPackage(const std::wstring& path, std::vector<MeshRecord>& records, BridgeProgress* progress = nullptr) {
    std::ifstream in(path.c_str(), std::ios::binary);
    char magic[sizeof(kMagic)] = {};
    uint32_t version = 0, count = 0;
    if (!in.read(magic, sizeof(magic)) || memcmp(magic, kMagic, sizeof(kMagic)) ||
        !readValue(in, version) || (version != 1 && version != 2 && version != 3 && version != 5) ||
        (version == 5 && !submaterialApi().available()) || !readValue(in, count) || !count || count > 100000) return false;
    records.resize(count);
    size_t done = 0;
    for (MeshRecord& r : records) {
        if (progress) progress->update(static_cast<int>(2 + 28 * done / count), L"读取并校验模型");
        ++done;
        if (!readString(in, r.name) || !readValue(in, r.pointCount) || !readValue(in, r.pathCount) ||
            !readValue(in, r.colorComp) || !readValue(in, r.faceCount) ||
            r.pointCount <= 0 || r.faceCount <= 0 || r.pathCount < 0 || r.colorComp < 0 ||
            r.pointCount > 100000000 || r.faceCount > 100000000 || r.pathCount > 8 || r.colorComp > 4) return false;
        in.read(reinterpret_cast<char*>(r.transform), sizeof(r.transform));
        if (!in.good() || !readVector(in, r.points, static_cast<uint64_t>(r.pointCount) * 3) ||
            !readVector(in, r.normals, static_cast<uint64_t>(r.pointCount) * 3) ||
            !readVector(in, r.uv, static_cast<uint64_t>(r.pointCount) * r.pathCount * 2) ||
            !readVector(in, r.colors, static_cast<uint64_t>(r.pointCount) * r.colorComp) ||
            !readVector(in, r.faces, static_cast<uint64_t>(r.faceCount) * 3)) return false;
        if (r.points.size() != static_cast<size_t>(r.pointCount) * 3 ||
            r.faces.size() != static_cast<size_t>(r.faceCount) * 3 ||
            (!r.normals.empty() && r.normals.size() != r.points.size()) ||
            r.uv.size() != static_cast<size_t>(r.pointCount) * r.pathCount * 2 ||
            r.colors.size() != static_cast<size_t>(r.pointCount) * r.colorComp) return false;
        for (float value : r.transform) if (!std::isfinite(value)) return false;
        for (const auto* values : { &r.points, &r.normals, &r.uv, &r.colors })
            for (float value : *values) if (!std::isfinite(value)) return false;
        for (uint32_t index : r.faces) if (index >= static_cast<uint32_t>(r.pointCount)) return false;
        if (version >= 2 && !readMaterial(in, version, r)) return false;
        if (version == 5) {
            uint32_t slots = 0;
            if (!readValue(in, slots) || slots > 255) return false;
            if (!slots) continue;
            r.submaterials.resize(slots);
            for (auto& material : r.submaterials) if (!readMaterial(in, version, material)) return false;
            r.faceSlots.resize(r.faceCount);
            if (!in.read(reinterpret_cast<char*>(r.faceSlots.data()), r.faceCount)) return false;
            for (auto slot : r.faceSlots) if (!slot || slot > slots) return false;
        }
    }
    return in.peek() == std::char_traits<char>::eof();
}

static std::vector<VS_KEY> selectedModelKeys() {
    std::vector<VS_KEY> selected;
    std::list<VS_KEY>* modelTreeSelection =
        reinterpret_cast<std::list<VS_KEY>*>(FxGetAllSelectKeys());
    if (modelTreeSelection) {
        for (VS_KEY key : *modelTreeSelection) {
            if (validModelTreeKey(key)) selected.push_back(key);
        }
    }
    if (selected.empty()) {
        const VS_KEY first = FxGetFirstSelectKey();
        if (validModelTreeKey(first)) selected.push_back(first);
    }
    return selected;
}

// Native offers carry the full owner path in the existing PENB name field.
// Keep leaf names for direct OBJ/FBX/STL/GLB exports.
static size_t nativeModelRootLength(const std::string& value) {
    for (const std::string root : {"/scene/model/", "/scene/modules/main/model/"})
        if (value.size() > root.size() && value.compare(0, root.size(), root) == 0) return root.size();
    return 0;
}

static std::string nativeFieldPath(VS_KEY key) {
    if (!validKey(key)) return {};
    char path[2048] = {};
    VsShowFieldPathName(key, path);
    const std::string value(path);
    return nativeModelRootLength(value) ? value : std::string();
}

static std::string encodeNativePath(const std::string& path) {
    const auto wide = wideUtf8(sdkNameUtf8(path.c_str()));
    if (wide.empty()) return {};
    constexpr UINT penbCodePage = 54936; // GB18030
    const int n = WideCharToMultiByte(penbCodePage, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string encoded(n, '\0');
    if (!WideCharToMultiByte(penbCodePage, 0, wide.c_str(), -1, &encoded[0], n, nullptr, nullptr)) return {};
    encoded.pop_back();
    return encoded;
}

using LocalModelTransforms = std::map<std::string, std::array<float, 16>>;

class SelectedModelCapture {
    BridgeProgress& progress;
    int& lost;
    bool withTextures, firstUvOnly;
    std::vector<AncestorTransform>* ancestors;
    LocalModelTransforms* localTransforms;
    std::vector<VS_KEY> meshes;
    std::vector<VS_KEY> fields;
    size_t nextField = 0;
    size_t done = 0;
    std::map<VS_KEY, std::vector<size_t>> groups;
    std::map<VS_KEY, std::string> textureCache;
    std::set<std::string> seenAncestors;

    void addAncestor(const std::string& path, VS_KEY key) {
        if (!validKey(key)) return;
        AncestorTransform ancestor;
        ancestor.path = encodeNativePath(path);
        if (ancestor.path.empty()) return;
        VsShowNetTransformByKey(key, ancestor.matrix);
        if (ancestor.matrix[15] != 1.f || !std::all_of(ancestor.matrix, ancestor.matrix + 16,
                [](float x) { return std::isfinite(x); })) return;
        if (localTransforms) VsShowTransformByKey(key, (*localTransforms)[ancestor.path].data());
        ancestors->push_back(std::move(ancestor));
    }

    void addParentChain(const std::string& path) {
        const auto root = nativeModelRootLength(path);
        for (auto slash = path.rfind('/'); root && slash != std::string::npos && slash >= root;
                slash = path.rfind('/', slash - 1)) {
            const auto parent = path.substr(0, slash);
            if (!seenAncestors.insert(parent).second) break;
            addAncestor(parent, VsFieldExists(parent.c_str()));
        }
    }

public:
    std::vector<MeshRecord> records;
    SelectedModelCapture(const std::vector<VS_KEY>& selected, BridgeProgress& indicator, int& missing,
            bool textures, std::vector<AncestorTransform>* parents, bool oneUv, LocalModelTransforms* locals)
        : progress(indicator), lost(missing), withTextures(textures), firstUvOnly(oneUv),
          ancestors(parents), localTransforms(locals) {
        std::set<VS_KEY> visited;
        progress.update(1, L"查找选中网格");
        for (VS_KEY key : selected) walkMeshes(key, meshes, visited, localTransforms ? &fields : nullptr);
    }

    bool step() {
        if (nextField < fields.size()) {
            const auto field = fields[nextField++];
            const auto path = nativeFieldPath(field);
            if (!path.empty() && seenAncestors.insert(path).second) {
                addAncestor(path, field);
                addParentChain(path);
            }
            return true;
        }
        if (done == meshes.size()) return false;
        progress.update(static_cast<int>(5 + 59 * done / meshes.size()), L"读取网格与材质");
        const auto key = meshes[done++];
        MeshRecord record;
        VS_KEY ownerKey = INVALID_KEY;
        if (!captureMesh(key, record, lost, ownerKey, textureCache, withTextures,
                         !withTextures && !ancestors, firstUvOnly)) return true;
        auto& candidates = groups[ownerKey];
        bool merged = false;
        for (size_t i : candidates) {
            if (appendExportPart(records[i], record)) { merged = true; break; }
        }
        if (!merged) {
            if (ancestors) {
                auto path = nativeFieldPath(ownerKey);
                if (path.empty() && ownerKey != key) path = nativeFieldPath(key);
                auto encoded = encodeNativePath(path);
                if (!encoded.empty()) {
                    record.name = std::move(encoded);
                    if (localTransforms && !localTransforms->count(record.name))
                        VsShowTransformByKey(ownerKey, (*localTransforms)[record.name].data());
                }
                addParentChain(path);
            }
            candidates.push_back(records.size());
            records.push_back(std::move(record));
        }
        return true;
    }
};

static std::vector<MeshRecord> captureSelectedModels(const std::vector<VS_KEY>& selected, BridgeProgress& progress, int& lost,
        bool withTextures = true, std::vector<AncestorTransform>* ancestors = nullptr, bool firstUvOnly = false) {
    SelectedModelCapture capture(selected, progress, lost, withTextures, ancestors, firstUvOnly, nullptr);
    while (capture.step()) {}
    return std::move(capture.records);
}

#include "ModelFileExport.inl"

static FX_PTR sendSelectedTo(bool toMax) {
    const auto selected = selectedModelKeys();
    if (selected.empty()) {
        MessageBoxW(FxGetMainAppHwnd(), L"请先在 PE 模型树中选中要导出的模型节点。视口导航方块不属于模型。", L"PE 原生互导", MB_OK | MB_ICONWARNING);
        return 0;
    }
    BridgeProgress progress(L"正在发送模型");
    int lost = 0;
    std::vector<AncestorTransform> ancestors;
    const auto records = captureSelectedModels(selected, progress, lost, true, &ancestors, !toMax);
    if (records.empty()) {
        progress.close();
        MessageBoxW(FxGetMainAppHwnd(), L"没有找到可导出的三角网格。", L"PE 原生互导", MB_OK | MB_ICONWARNING);
        return 0;
    }
    std::wstring path;
    {
        wchar_t local[32768] = {};
        DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", local, 32768);
        GUID id;
        wchar_t guid[40] = {};
        if (!length || length >= 32768 || FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, guid, 40)) {
            progress.close();
            MessageBoxW(FxGetMainAppHwnd(), L"无法准备模型接收目录。", L"PE 原生互导", MB_OK | MB_ICONERROR);
            return 0;
        }
        const std::wstring inbox = std::wstring(local) + (toMax ? L"\\PE3dsMaxNativeInbox" : L"\\PEBlenderNativeInbox");
        if (!CreateDirectoryW(inbox.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
            progress.close();
            MessageBoxW(FxGetMainAppHwnd(), L"无法创建模型接收目录。", L"PE 原生互导", MB_OK | MB_ICONERROR);
            return 0;
        }
        path = inbox + (toMax ? L"\\PEToMax_" : L"\\PEToBlender_") + guid + L".penb";
        const std::wstring stage = path + L".part";
        const bool ok = savePackage(stage, records, ancestors, &progress) && MoveFileExW(stage.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH);
        if (!ok) DeleteFileW(stage.c_str());
        if (ok) progress.update(100, L"已发送");
        progress.close();
        wchar_t sent[180] = {};
        swprintf_s(sent, L"已发送。请在 %ls 点击「接收 PE 模型」。\n已绑定但未能读取的贴图槽：%d",
                   toMax ? L"3ds Max" : L"Blender", lost);
        MessageBoxW(FxGetMainAppHwnd(), ok ? sent : L"发送失败。",
            L"PE 原生互导", MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONERROR));
        return ok ? records.size() : 0;
    }
}

static FX_PTR sendSelectedToBlender(FX_PTR) { return sendSelectedTo(false); }
static FX_PTR sendSelectedToMax(FX_PTR) { return sendSelectedTo(true); }

static FX_PTR chooseSendTarget(FX_PTR) {
    constexpr int sendBlender = 100, sendMax = 101;
    const TASKDIALOG_BUTTON buttons[] = {{sendBlender, L"Blender"}, {sendMax, L"3ds Max"}};
    TASKDIALOGCONFIG config = {};
    config.cbSize = sizeof(config);
    config.hwndParent = FxGetMainAppHwnd();
    config.pszWindowTitle = L"PE 原生互导";
    config.pszMainInstruction = L"选择接收模型的软件";
    config.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    config.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    config.cButtons = ARRAYSIZE(buttons);
    config.pButtons = buttons;
    int target = IDCANCEL;
    if (FAILED(TaskDialogIndirect(&config, &target, nullptr, nullptr))) {
        const int fallback = MessageBoxW(config.hwndParent,
            L"请选择接收目标。\n\n是：Blender\n否：3ds Max\n取消：不发送",
            config.pszWindowTitle, MB_YESNOCANCEL | MB_ICONQUESTION);
        target = fallback == IDYES ? sendBlender : fallback == IDNO ? sendMax : IDCANCEL;
    }
    if (target != sendBlender && target != sendMax) return 0;
    return sendSelectedTo(target == sendMax);
}

static std::string sdkTexturePath(const std::string& utf8, bool mustExist) {
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.c_str(), -1, nullptr, 0);
    if (count <= 0) return {};
    std::wstring path(count, L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.c_str(), -1, &path[0], count)) return {};
    DWORD attrs = GetFileAttributesW(path.c_str());
    if (mustExist && (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY))) return {};
    const UINT cp = GetACP();
    if (cp == CP_UTF8) return utf8;
    auto encode = [&](const wchar_t* text) -> std::string {
        BOOL replaced = FALSE;
        int bytes = WideCharToMultiByte(cp, WC_NO_BEST_FIT_CHARS, text, -1, nullptr, 0, nullptr, &replaced);
        if (bytes <= 0 || replaced) return {};
        std::string result(bytes, '\0');
        if (!WideCharToMultiByte(cp, WC_NO_BEST_FIT_CHARS, text, -1, &result[0], bytes, nullptr, &replaced) || replaced) return {};
        result.pop_back();
        return result;
    };
    auto result = encode(path.c_str());
    if (!result.empty()) return result;
    wchar_t shortPath[MAX_PATH] = {};
    DWORD length = GetShortPathNameW(path.c_str(), shortPath, MAX_PATH);
    return length && length < MAX_PATH ? encode(shortPath) : std::string();
}

static void applyFieldColor(VS_KEY field, const MaterialRecord& r) {
    // SDK-created fields can have unset/black lighting coefficients. Always set a fallback.
    float rgb[3] = {r.rgba[0], r.rgba[1], r.rgba[2]};
    // Match the legacy standard material's diffuse/ambient inputs; do not tint textured models white here.
    VsSetMaterialDiffuseByKey(field, rgb[0], rgb[1], rgb[2], r.rgba[3], FALSE);
    VsSetMaterialAmbientByKey(field, rgb[0], rgb[1], rgb[2], FALSE);
    VsSetMaterialSpecularByKey(field, 1.f, 1.f, 1.f, FALSE);
    VsSetMaterialEmissionByKey(field, 0.f, 0.f, 0.f, FALSE);
    VsSetTransparencyByKey(field, r.rgba[3], TRUE);
    if (VsOpenFieldByKey(field) == field) {
        VsSetMaterialBrightness(1.f, FALSE);
        VsCloseField();
    }
}

static int applyTextures(VS_KEY field, const MaterialRecord& r, int pathCount,
                         std::set<VS_KEY>& texturesToRebind, int sphere = -1) {
    if (!r.haveMaterial) return 0;
    static const char* sphereMaps[] = {"diffuse", "normal", "mask"};
    int missing = 0;
    for (int i = 0; i < 3; ++i) {
        if (r.textures[i].empty()) continue;
        if (!pathCount) {
            traceTexture(L"Blender-to-PE", kMaterialMaps[i], L"no-uv", r.textures[i]);
            ++missing;
            continue;
        }
        const UINT sourceComp = i == 0 ? 4 : 3;
        const UINT comp = 4;
        UINT w = 0, h = 0;
        std::vector<VsTexByte> pixels;
        if (!decodeTexture(r.textures[i], sourceComp, w, h, pixels)) {
            traceTexture(L"Blender-to-PE", kMaterialMaps[i], L"decode-failed", r.textures[i]);
            ++missing;
            continue;
        }
        // Match DH's four-component resources without changing the RGB data maps
        // or propagating alpha from a source normal/ORM image.
        if (sourceComp == 3) {
            const size_t count = static_cast<size_t>(w) * h;
            pixels.resize(count * 4);
            for (size_t i = count; i-- > 0;) {
                const VsTexByte r = pixels[3*i], g = pixels[3*i+1], b = pixels[3*i+2];
                pixels[4*i] = r; pixels[4*i+1] = g; pixels[4*i+2] = b; pixels[4*i+3] = 255;
            }
        }
        // Match the row order of the PE SDK filename loader. WIC returns top-down rows.
        const size_t rowBytes = static_cast<size_t>(w) * comp;
        for (UINT y = 0; y < h / 2; ++y) {
            auto top = pixels.begin() + static_cast<size_t>(y) * rowBytes;
            auto bottom = pixels.begin() + static_cast<size_t>(h - 1 - y) * rowBytes;
            std::swap_ranges(top, top + rowBytes, bottom);
        }
        // Reuse identical decoded content, without pinning unreferenced resources.
        uint64_t hash = 14695981039346656037ULL;
        for (const auto value : pixels) hash = (hash ^ value) * 1099511628211ULL;
        const auto generatedName = "PENative_bits_" + std::to_string(w) + "x" + std::to_string(h) + "x" +
                                   std::to_string(comp) + "_" + std::to_string(hash);
        std::string stableName = sdkTextureName(r.textureNames[i]);
        if (stableName.empty()) {
            std::string sourceName = r.textures[i];
            const auto slash = sourceName.find_last_of("/\\");
            if (slash != std::string::npos) sourceName.erase(0, slash + 1);
            const auto dot = sourceName.find_last_of('.');
            if (dot != std::string::npos) sourceName.resize(dot);
            stableName = sdkTextureName(sourceName);
        }
        if (stableName.empty()) stableName = generatedName;
        VS_KEY texture = INVALID_KEY;
        const bool reused = VsShowTextureKeyByName(texture, stableName.c_str()) && validKey(texture);
        const auto filename = sdkTexturePath(r.textures[i]);
        if (reused) {
            if (!VsDefineTextureByKey(texture, filename.empty() ? nullptr : filename.c_str(), pixels.data(),
                    w, h, nullptr, comp, FALSE, 255, VS_TEX_RGBA, nullptr, -1, TRUE, FALSE))
                texture = INVALID_KEY;
        } else {
            texture = VsDefineTextureByBits(stableName.c_str(), filename.empty() ? nullptr : filename.c_str(), pixels.data(),
                w, h, nullptr, comp, FALSE, 255, VS_TEX_RGBA, nullptr, -1, TRUE, FALSE, FALSE);
        }
        if (!validKey(texture)) {
            traceTexture(L"Blender-to-PE", kMaterialMaps[i], L"define-failed", r.textures[i], w, h, comp);
            ++missing;
            continue;
        }
        float transform[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        bool boundOk = false;
        if (sphere >= 0) {
            VsSetMaterialSphereMap(sphere, sphereMaps[i], stableName.c_str());
            char actual[2048] = {};
            VsShowMaterialSphereMap(sphere, sphereMaps[i], actual);
            boundOk = stableName == actual;
        } else {
            VsSetTextureByKeyByKey(field, texture, FALSE, transform, kMaterialMaps[i], 0, 0, FALSE);
            boundOk = slotKey(field, kMaterialMaps[i]) == texture;
        }
        if (boundOk) texturesToRebind.insert(texture);
        else ++missing;
        traceTexture(L"Blender-to-PE", kMaterialMaps[i], boundOk ? L"bound" : L"binding-readback-mismatch", r.textures[i], w, h, comp);
    }
    return missing;
}

static int applyMaterial(VS_KEY field, const MeshRecord& r, std::set<VS_KEY>& texturesToRebind) {
    applyFieldColor(field, r);
    return applyTextures(field, r, r.pathCount, texturesToRebind);
}

static std::string bridgeSphereName(const MaterialRecord& material) {
    uint64_t hash = 14695981039346656037ULL;
    const auto add = [&](const std::string& text) {
        for (unsigned char c : text) hash = (hash ^ c) * 1099511628211ULL;
        hash = (hash ^ 0xff) * 1099511628211ULL;
    };
    add(std::string(reinterpret_cast<const char*>(material.rgba), sizeof(material.rgba)));
    add(material.materialName);
    for (int i = 0; i < 3; ++i) { add(material.textures[i]); add(material.textureNames[i]); }
    const auto label = sdkTextureName(material.materialName);
    return "PEBridge_" + std::to_string(hash) + (label.empty() || label.size() > 120 ? "" : "_" + label);
}

static void clearUnusedSubmaterials(VS_KEY field, size_t slots) {
    const auto& api = submaterialApi();
    if (!api.available()) return;
    for (int i = api.count(field); i > static_cast<int>(slots); --i) api.clear(field, i);
}

static bool applySubmaterials(VS_KEY field, VS_KEY mesh, const MeshRecord& r,
                              std::map<std::string, int>& spheres, std::set<VS_KEY>& texturesToRebind,
                              int& missingTextures) {
    const auto& api = submaterialApi();
    if (!api.available() || !api.faces(mesh, r.faceCount, r.faceSlots.data())) return false;
    std::vector<int> indices;
    for (const auto& material : r.submaterials) {
        const auto name = bridgeSphereName(material);
        auto found = spheres.find(name);
        int id = -1;
        if (found != spheres.end()) {
            id = found->second;
        } else {
            const auto key = VsAppendMaterialSphere();
            if (!validKey(key)) return false;
            VsShowMaterialSphereIndex(key, id);
            if (id < 0) return false;
            VsSetMaterialSphereName(key, name.c_str());
            spheres.emplace(name, id);
        }
        VsSetMaterialSphereShader(id, "pbr");
        VsSetMaterialSphereColor(id, "diffuse", material.rgba);
        VsSetMaterialSphereColor(id, "ambient", material.rgba);
        VsSetMaterialSphereTransparency(id, material.rgba[3]);
        missingTextures += applyTextures(field, material, r.pathCount, texturesToRebind, id);
        indices.push_back(id);
    }
    for (size_t i = 0; i < indices.size(); ++i) {
        int old = -1;
        char previousName[2048] = {};
        const int slot = static_cast<int>(i + 1);
        api.read(field, slot, old, previousName);
        indices[i] = api.field(field, slot, indices[i]) ? old : -2;
        if (indices[i] != -2) continue;
        for (size_t n = 0; n < i; ++n) {
            const int previousSlot = static_cast<int>(n + 1);
            if (indices[n] < 0) api.clear(field, previousSlot);
            else api.field(field, previousSlot, indices[n]);
        }
        return false;
    }
    return true;
}

// Keep each submitted mesh below the DH-sized vertex boundary without changing
// the scene tree or the triangle/corner data. Roll back partial inserts.
static bool insertMeshParts(VS_KEY field, const MeshRecord& r, std::vector<VS_KEY>& inserted) {
    constexpr uint32_t maxVertices = 65502;
    const auto insert = [&](const MeshRecord& part) {
        const VS_KEY key = VsInsertTriMeshByKey(field, part.pointCount, part.pathCount,
            part.points.data(), part.normals.empty() ? nullptr : part.normals.data(),
            part.uv.empty() ? nullptr : part.uv.data(), part.colors.empty() ? nullptr : part.colors.data(),
            part.colorComp, part.faceCount, part.faces.data());
        if (!validKey(key)) return false;
        inserted.push_back(key);
        return true;
    };
    if (!r.submaterials.empty() || r.pointCount <= maxVertices) return insert(r);
    std::vector<int32_t> index(static_cast<size_t>(r.pointCount), -1);
    std::vector<uint32_t> sources;
    MeshRecord part;
    part.pathCount = r.pathCount;
    part.colorComp = r.colorComp;
    const auto push = [&](std::vector<float>& dst, const std::vector<float>& from, uint32_t vertex, size_t stride) {
        if (from.empty() || !stride) return;
        const auto offset = static_cast<size_t>(vertex) * stride;
        dst.insert(dst.end(), from.data() + offset, from.data() + offset + stride);
    };
    const auto flush = [&]() {
        if (part.faces.empty()) return true;
        part.pointCount = static_cast<int32_t>(sources.size());
        part.faceCount = static_cast<int32_t>(part.faces.size() / 3);
        part.uv.reserve(2ull * sources.size() * r.pathCount);
        for (int channel = 0; channel < r.pathCount; ++channel) {
            const auto* plane = r.uv.data() + 2ull * r.pointCount * channel;
            for (auto source : sources) {
                const auto* uv = plane + 2ull * source;
                part.uv.insert(part.uv.end(), uv, uv + 2);
            }
        }
        if (!insert(part)) return false;
        for (auto source : sources) index[source] = -1;
        sources.clear();
        part.points.clear(); part.normals.clear(); part.uv.clear(); part.colors.clear(); part.faces.clear();
        return true;
    };
    const auto rollback = [&]() {
        for (VS_KEY key : inserted) VsDeleteByKey(key, FALSE);
        inserted.clear();
        return false;
    };
    for (size_t f = 0; f < r.faces.size(); f += 3) {
        const auto* tri = r.faces.data() + f;
        uint32_t extra = 0;
        for (int c = 0; c < 3; ++c) if (index[tri[c]] < 0) ++extra;
        if (sources.size() + extra > maxVertices && !flush()) return rollback();
        for (int c = 0; c < 3; ++c) {
            const uint32_t source = tri[c];
            if (index[source] < 0) {
                index[source] = static_cast<int32_t>(sources.size());
                sources.push_back(source);
                push(part.points, r.points, source, 3);
                push(part.normals, r.normals, source, 3);
                push(part.colors, r.colors, source, r.colorComp);
            }
            part.faces.push_back(static_cast<uint32_t>(index[source]));
        }
    }
    if (!flush()) return rollback();
    return !inserted.empty();
}

static int importPackagePath(const std::wstring& path, bool notify, bool confirm = false) {
    const char* modelRoot = activeModelRoot();
    if (!modelRoot) {
        if (notify) MessageBoxW(FxGetMainAppHwnd(), L"请先打开 PE 模型场景。", L"PE 原生互导", MB_OK | MB_ICONWARNING);
        return 0;
    }
    if (confirm) {
        if (MessageBoxW(FxGetMainAppHwnd(), L"是否将外部软件发送的模型导入当前 PE 场景？", L"原生互导 → PE",
                MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION | MB_SETFOREGROUND) != IDYES) return 0;
        modelRoot = activeModelRoot();
        if (!modelRoot) return 0;
    }
    BridgeProgress progress(L"正在接收模型");
    progress.update(1, L"读取并校验模型");
    std::vector<MeshRecord> records;
    if (!loadPackage(path, records, &progress)) {
        progress.close();
        if (notify) MessageBoxW(FxGetMainAppHwnd(), L"文件格式或网格数据无效，未修改场景。", L"PE 原生互导", MB_OK | MB_ICONERROR);
        return 0;
    }
    // A selected mesh can also parent other selected meshes. Place parents first,
    // so creation of a child path cannot leave an unmarked placeholder at the parent.
    std::stable_sort(records.begin(), records.end(), [](const MeshRecord& a, const MeshRecord& b) {
        return std::count(a.name.begin(), a.name.end(), '/') < std::count(b.name.begin(), b.name.end(), '/');
    });
    int imported = 0, updated = 0, missingTextures = 0, conflicts = 0, pbrFailures = 0, submaterialFailures = 0;
    size_t done = 0;
    std::set<std::string> seen;
    std::set<VS_KEY> texturesToRebind;
    std::vector<std::pair<VS_KEY, VS_KEY>> diagnostics;
    std::map<std::string, int> spheres;
    if (std::any_of(records.begin(), records.end(), [](const MeshRecord& r) { return !r.submaterials.empty(); })) {
        int count = 0;
        VsShowMaterialSphereCount(count);
        for (int i = 0; i < count; ++i) {
            char name[2048] = {};
            VsShowMaterialSphereName(i, name);
            if (strncmp(name, "PEBridge_", 9) == 0) spheres.emplace(name, i);
        }
    }
    for (MeshRecord& r : records) {
        progress.update(static_cast<int>(32 + 56 * done / records.size()), L"更新网格与 PBR 材质");
        ++done;
        const auto relative = relativeModelPath(r.name);
        if (relative.empty() || !seen.insert(relative).second) { ++conflicts; continue; }
        const auto fullPath = std::string(modelRoot) + "/" + relative;
        VS_KEY field = VsFieldExists(fullPath.c_str());
        const bool exists = field && field != INVALID_KEY;
        std::vector<VS_KEY> oldMeshes;
        if (exists) {
            if (!ownedBridgeField(field)) { ++conflicts; continue; }
            int count = 0; VS_KEY* keys = nullptr;
            VsShowFieldContentsByKey(field, "geometries", count, keys);
            if (count > 0 && keys) {
                const std::vector<VS_KEY> snapshot(keys, keys + count);
                for (VS_KEY key : snapshot) if (isTriMesh(key)) oldMeshes.push_back(key);
            }
        } else {
            // Create only the source path. Never add a synthetic import-group node.
            field = VsCreateField(fullPath.c_str());
            if (!field || field == INVALID_KEY) continue;
        }
        std::vector<VS_KEY> parts;
        if (!insertMeshParts(field, r, parts)) {
            if (!exists) VsDeleteByKey(field, FALSE);
            if (!r.submaterials.empty()) ++submaterialFailures;
            continue;
        }
        if (!r.submaterials.empty() && !applySubmaterials(field, parts.front(), r, spheres, texturesToRebind, missingTextures)) {
            for (VS_KEY key : parts) VsDeleteByKey(key, FALSE);
            if (!exists) VsDeleteByKey(field, FALSE);
            ++submaterialFailures;
            continue;
        }
        // Commit only after every new geometry part has been inserted.
        for (VS_KEY old : oldMeshes) VsDeleteByKey(old, FALSE);
        clearUnusedSubmaterials(field, r.submaterials.size());
        if (!exists && VsOpenFieldByKey(field) == field) {
            VsSetUserDataAsString("PENativeStaticV1");
            VsCloseField();
        }
        VsSetTransformByKey(field, r.transform, FALSE);
        if (!exists) VsSetVisibilityByKey(field, "all =on");
        if (!ensurePbr(field)) ++pbrFailures;
        if (r.submaterials.empty()) missingTextures += applyMaterial(field, r, texturesToRebind);
        for (VS_KEY mesh : parts) if (diagnostics.size() < 12) diagnostics.emplace_back(field, mesh);
        VsRebuildBoxByKey(field);
        VsPropagateBoxByKey(field);
        ++imported;
        if (exists) ++updated;
    }
    const auto logFile = diagnosticLog();
    std::ofstream report;
    if (!logFile.empty() && !diagnostics.empty()) report.open(logFile.c_str(), std::ios::binary | std::ios::app);
    if (report) {
        SYSTEMTIME now;
        GetLocalTime(&now);
        report << "\n1.3.22 import " << now.wHour << ':' << now.wMinute << ':' << now.wSecond
               << " rebind=" << texturesToRebind.size() << " sampled=" << diagnostics.size() << '/' << imported << '\n';
        for (const auto& item : diagnostics) dumpMaterial(report, item.first, "before-refresh", false);
        report.flush();
    }
    // Refresh only the texture resources bound by this import, once per key.
    progress.update(90, L"重新绑定贴图");
    for (const auto key : texturesToRebind) VsRebindTexture(key);
    progress.update(97, L"刷新 PE 视口");
    VsUpdateRender();
    VsInvalidate();
    VsUpdateDisplay();
    if (report) {
        for (const auto& item : diagnostics) {
            dumpMaterial(report, item.first, "after-refresh", false);
            dumpGeometry(report, item.second);
        }
        report.flush();
    }
    progress.update(100, L"处理完成");
    progress.close();
    wchar_t message[256] = {};
    swprintf_s(message, L"新增：%d；原位更新：%d；同名跳过：%d。\n未加载贴图槽：%d；PBR 未启用：%d；子材质导入失败：%d",
               imported - updated, updated, conflicts, missingTextures, pbrFailures, submaterialFailures);
    if (notify) MessageBoxW(FxGetMainAppHwnd(), message, L"PE 原生互导", MB_OK | (imported == records.size() && !missingTextures && !pbrFailures ? MB_ICONINFORMATION : MB_ICONWARNING));
    return imported;
}

static bool isOfferPath(const std::wstring& path) {
    const auto slash = path.find_last_of(L"/\\");
    if (slash == std::wstring::npos) return false;
    const auto name = path.substr(slash + 1);
    const std::wstring prefix = L"PENativeOffer_";
    if (name.size() != prefix.size() + 32 + 5 || name.compare(0, prefix.size(), prefix) || name.substr(name.size() - 5) != L".penb") return false;
    for (wchar_t c : name.substr(prefix.size(), 32)) if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f'))) return false;
    wchar_t temp[32768] = {}, full[32768] = {};
    DWORD tempLen = GetTempPathW(32768, temp), fullLen = GetFullPathNameW(path.c_str(), 32768, full, nullptr);
    if (!tempLen || tempLen >= 32768 || !fullLen || fullLen >= 32768 || _wcsicmp(full, path.c_str())) return false;
    std::wstring expected(temp);
    expected += name;
    if (_wcsicmp(expected.c_str(), full)) return false;
    DWORD attrs = GetFileAttributesW(full);
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
}

static int processOffer(bool manual) {
    static bool prompting = false;
    if (prompting) return 0;
    if (g_offer.empty()) {
        if (manual) MessageBoxW(FxGetMainAppHwnd(), L"没有待导入模型。请先在 Blender 点击「导出选中到 PE」。", L"PE 原生互导", MB_OK | MB_ICONINFORMATION);
        return 0;
    }
    if (!activeModelRoot()) {
        if (manual) MessageBoxW(FxGetMainAppHwnd(), L"请先打开模型场景，再点击「从 Blender 导入」。请求已保留。", L"PE 原生互导", MB_OK | MB_ICONINFORMATION);
        return 0;
    }
    prompting = true;
    int result = 0;
    try { if (isOfferPath(g_offer)) result = importPackagePath(g_offer, true, true); }
    catch (...) { MessageBoxW(FxGetMainAppHwnd(), L"读取或导入失败。", L"PE 原生互导", MB_OK | MB_ICONERROR); }
    if (isOfferPath(g_offer)) DeleteFileW(g_offer.c_str());
    g_offer.clear();
    prompting = false;
    return result;
}

static FX_PTR importBlender(FX_PTR) { return processOffer(true); }

static LRESULT CALLBACK receiverProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == kQuerySubmaterials) return submaterialApi().available() ? 5 : 0;
    if (msg == WM_COPYDATA) {
        if (!g_offer.empty()) return 2;
        const auto* data = reinterpret_cast<const COPYDATASTRUCT*>(lp);
        if (!data || data->dwData != kOfferMagic || !data->lpData || !data->cbData || data->cbData > 65534 || data->cbData % sizeof(wchar_t)) return 0;
        const auto* text = static_cast<const wchar_t*>(data->lpData);
        size_t count = data->cbData / sizeof(wchar_t);
        if (text[count - 1] || std::find(text, text + count - 1, L'\0') != text + count - 1) return 0;
        std::wstring path(text, count - 1);
        if (!isOfferPath(path)) return 0;
        g_offer = std::move(path);
        if (!PostMessageW(hwnd, kPrompt, 0, 0)) { g_offer.clear(); return 0; }
        return 1; // Accepted, not imported; confirmation happens on the PE UI thread.
    }
    if (msg == kPrompt) { processOffer(false); return 0; }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static bool startReceiver() {
    WNDCLASSW cls = {};
    cls.lpfnWndProc = receiverProc;
    cls.hInstance = FXPLUGIN_DLL_HANDLE;
    cls.lpszClassName = kReceiverClass;
    if (!RegisterClassW(&cls)) return false;
    return CreateWindowExW(0, kReceiverClass, L"PE Native Bridge Confirm", 0, 0, 0, 0, 0,
        nullptr, nullptr, FXPLUGIN_DLL_HANDLE, nullptr) != nullptr;
}

FXDLL_MAIN_DECLARE

FXSDK_API_C int FxPluginDLL_Init(void* context) {
    PluginInfo* plugin = static_cast<PluginInfo*>(context);
    plugin->Init();
    plugin->SetProperty("Author", "Codex");
    plugin->SetProperty("Summary", "PE\xD4\xAD\xC9\xFA\xBB\xA5\xB5\xBC");
    static const char description[] = "Native SDK static mesh exchange; no DH.dll.";
    static_assert(sizeof(description) <= 64, "Description exceeds PE SDK buffer");
    plugin->SetProperty("Description", description);
    plugin->SetProperty("Version", 210);
    plugin->SetProperty("ClassID", reinterpret_cast<FX_PTR>(&PLUGIN_CLASS_ID));
    g_exportIcon = createBridgeIcon(false);
    g_importIcon = createBridgeIcon(true);
    plugin->AddCmd(importBlender, "PE\xD4\xAD\xC9\xFA\xBB\xA5\xB5\xBC/\xB5\xBC\xC8\xEB\xC4\xA3\xD0\xCD", true, true, g_importIcon);
    plugin->AddCmd(importBlender, "PE_NativeBridge_Import", false);
    plugin->AddCmd(chooseSendTarget, "PE\xD4\xAD\xC9\xFA\xBB\xA5\xB5\xBC/\xB7\xA2\xCB\xCD\xC4\xA3\xD0\xCD", true, true, g_exportIcon);
    plugin->AddCmd(chooseSendTarget, "PE_NativeBridge_Send", false);
    plugin->AddCmd(sendSelectedToBlender, "PE_NativeBridge_SendToBlender", false);
    plugin->AddCmd(sendSelectedToMax, "PE_NativeBridge_SendToMax", false);
    plugin->AddCmd(exportModelFile, "PE\xD4\xAD\xC9\xFA\xBB\xA5\xB5\xBC/\xB5\xBC\xB3\xF6\xC4\xA3\xD0\xCD\xCE\xC4\xBC\xFE...", true, false);
    if (!startReceiver()) OutputDebugStringW(L"PENativeBridge: confirmation receiver failed to start\n");
    return 1;
}
