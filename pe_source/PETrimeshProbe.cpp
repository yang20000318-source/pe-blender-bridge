#include <windows.h>

#include "PluginCore/FxPluginWrapper.h"
#include "VsInterface.h"

#include <cmath>
#include <algorithm>
#include <cfloat>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include <memory>
#include <utility>
#include <map>
#include <deque>

// Immutable playback samples shared by cache copies and split bindings.
class SharedCacheFrames
{
    typedef std::vector<std::vector<float> > Samples;
    std::shared_ptr<Samples> data;
    void detach() { if (!data.unique()) data = std::make_shared<Samples>(*data); }
public:
    SharedCacheFrames() : data(std::make_shared<Samples>()) {}
    bool empty() const { return data->empty(); }
    size_t size() const { return data->size(); }
    const std::vector<float>& operator[](size_t i) const { return (*data)[i]; }
    void clear() { data = std::make_shared<Samples>(); }
    void reserve(size_t n) { detach(); data->reserve(n); }
    void push_back(const std::vector<float>& frame) { detach(); data->push_back(frame); }
    void push_back(std::vector<float>&& frame) { detach(); data->push_back(std::move(frame)); }
};

static const sPluginClassID PLUGIN_CLASS_ID(0x50455450, 0x524F4246);

static FX_KEY g_boxKey = 0;
static VS_KEY g_triMeshKey = INVALID_KEY;
static int g_boxPhase = 0;
static int g_triMeshPhase = 0;
static const char* kBoxField = "/scene/modules/main/model/PETrimeshProbe_Box";

struct VertexCache
{
    int version = 1;
    int pcount = 0;
    int faceCount = 0;
    int fps = 12;
    int bindFrame = 0;
    int sourceStart = 0;
    std::string space = "world";
    std::string topologyHash;
    std::vector<unsigned int> faces;
    std::vector<float> uvs;
    std::vector<int> faceMaterials;
    SharedCacheFrames frames;
    std::vector<float> colors;
    std::vector<std::string> materialNames;
    std::vector<std::string> materialTextures;
    std::vector<float> materialColors;
};

static VertexCache g_cache;
static VS_KEY g_cacheMeshKey = INVALID_KEY;
static VS_KEY g_cacheHostKey = INVALID_KEY;
static VS_KEY g_cacheFollowParentKey = INVALID_KEY;
static int g_cacheFrame = 0;
static UINT_PTR g_cacheTimer = 0;
static UINT_PTR g_cacheRestoreTimer = 0;
static const char* kDefaultCacheField = "/scene/modules/main/model/PE_VertexCache_Player";
static const char* kLegacyCacheField = "/scene/model/PE_VertexCache_Player";
static const char* kDefaultCacheFieldName = "PE_VertexCache_Player";
static std::string g_cacheHostField = kDefaultCacheField;
static std::string g_cacheFilePath;
static bool g_clearHostBeforeInsert = false;
static bool g_cacheAutoRestore = false;
static bool g_cacheWasPlaying = false;
static bool g_cachePlaybackEnabled = false;
static bool g_cachePendingBind = false;
static bool g_cacheDeferredPlayRequested = false;
static std::string g_cachePendingFieldPath;
static std::string g_cachePendingFilePath;
static int g_cachePendingTries = 0;
static bool g_cachePendingDirectBind = false;

struct DirectMeshBackup
{
    VS_KEY key = INVALID_KEY;
    int pcount = 0;
    int pathCount = 0;
    int colorComp = 0;
    int faceCount = 0;
    std::vector<float> points;
    std::vector<float> normals;
    std::vector<float> texCoord;
    std::vector<float> colors;
    std::vector<unsigned int> faces;
    std::vector<unsigned int> cacheVertexForTarget;
    bool submitDiagnosticsLogged = false;
    VS_KEY sceneKey = INVALID_KEY;
    VS_KEY coordinateKey = INVALID_KEY;
    bool cacheUsesSceneSpace = false;
    bool cacheUsesFixedAffine = false;
    bool cacheUsesAbsolutePoints = false;
    float cacheToLocal[12] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f
    };
    int matchedCacheFrame = 0;
};

static DirectMeshBackup g_directMesh;
static bool g_directMeshBound = false;

#include "ReplacementPlayback.inl"

struct BatchDirectBinding
{
    std::string objectName;
    std::string nodePath;
    std::string cachePath;
    VertexCache cache;
    DirectMeshBackup mesh;
    double playhead = 0.0;
    double speed = 1.0;
    bool playing = false;
    bool loop = true;
    int lastSubmittedFrame = -1;
    unsigned int submittedFrames = 0;
};

static std::vector<BatchDirectBinding> g_batchBindings;
static UINT_PTR g_batchTimer = 0;
static UINT_PTR g_batchPendingTimer = 0;
static int g_batchFrame = 0;
static bool g_batchPlaybackEnabled = false;
static ULONGLONG g_batchLastTick = 0;
static bool g_batchInteractionPaused = false;
static bool g_batchViewUnavailableLogged = false;
static bool g_batchFirstTickLogged = false;
static bool g_batchDebugViewLogged = false;
static bool g_batchPendingBind = false;
static bool g_namedPlayAfterBind = false;
static FX_PTR PEVC_PlayBatch(FX_PTR);
static std::string g_batchPendingRootPath;
static std::string g_batchPendingManifestPath;
static int g_batchPendingTries = 0;
static std::string g_activeBatchRootPath;
static std::string g_activeBatchManifestPath;
static void makeRigidTransform(const float affine[12], float rigid[12]);

static void logLine(const char* text)
{
    FxOutputMessage(text, TRUE);
    std::ofstream out("C:\\ProgramData\\PostEngineer\\PETrimeshProbe.log", std::ios::app);
    if (out) {
        SYSTEMTIME now = {};
        GetLocalTime(&now);
        char timestamp[32] = {0};
        std::snprintf(
            timestamp,
            sizeof(timestamp),
            "[%04u-%02u-%02u %02u:%02u:%02u.%03u] ",
            now.wYear,
            now.wMonth,
            now.wDay,
            now.wHour,
            now.wMinute,
            now.wSecond,
            now.wMilliseconds);
        out << timestamp << text << "\n";
    }
}

static void stopVertexCacheTimer();
static void stopRestoreTimer();
static bool applyCacheFrame(int frameIndex, bool allowCreate);
static void scheduleCacheRestore(const char* reason);
static void CALLBACK pendingBindTimerProc(HWND, UINT, UINT_PTR, DWORD);
static FX_PTR PEVC_Play();
static bool loadCacheBinding();
static void saveCacheBinding();
static void clearCacheBinding();
static bool saveProjectCacheResource();
static bool writeSceneCacheMarker();
static bool loadSceneCacheMarker();
static VS_KEY findCacheHostField();
static bool getSelectedFieldPath(std::string& fieldPath);
static std::string getProjectDirectory();
static void clearVertexCacheSceneNode();
static void resetVertexCacheRuntime(bool clearSceneNode);
static FX_PTR cmdOpenVertexCacheFile();
static FX_PTR cmdOpenVertexCacheFileToSelectedChild();
static FX_PTR cmdSaveVertexCacheFile();
static FX_PTR cmdSaveVertexCacheToProject();
static FX_PTR cmdRestoreVertexCacheFromVis();
static FX_PTR PEVC_LoadFileAndPlay(FX_STR filePath);
static FX_PTR PEVC_LoadFileAndPlayToSelectedChild(FX_STR filePath);
static FX_PTR PEVC_LoadFileAndPlayFollowSelected(FX_STR filePath);
static FX_PTR PEVC_LoadFileAndPlayAtPath(FX_STR fieldPath, FX_STR filePath);
static FX_PTR PEVC_LoadFileAndPlayAtPathPair(FX_STR pairText);
static FX_PTR PEVC_PlayLoaded();
static FX_PTR PEVC_PlayFile(FX_STR filePath);
static FX_PTR PEVC_PlayProjectBinding();
static FX_PTR PEVC_RequestPlayProjectBinding();
static FX_PTR PEVC_StopLoaded();
static bool tryRunPendingVertexCacheBind();
static void queuePendingVertexCacheBind(const char* fieldPath, const char* filePath);
static std::string normalizeFieldPath(const char* fieldPath);
static bool restoreDirectBoundMesh(bool invalidateView);
static FX_PTR PEVC_CheckSelectedDirectBind(FX_STR filePath);
static FX_PTR PEVC_BindFileToSelectedMesh(FX_STR filePath);
static FX_PTR PEVC_BindFileToMeshAtPath(FX_STR fieldPath, FX_STR filePath);
static FX_PTR PEVC_BindFileToMeshAtPathPair(FX_STR pairText);
static FX_PTR PEVC_RestoreDirectBoundMesh();
static FX_PTR PEVC_BindBatchAtRoot(FX_STR rootPath, FX_STR manifestPath);
static FX_PTR PEVC_BindBatchAtRootPair(FX_STR pairText);
static FX_PTR PEVC_BindBatchProject(FX_STR manifestPath);
static FX_PTR PEVC_BindBatchFromSelected(FX_STR manifestPath);
static FX_PTR PEVC_BindBatchFromSelectedDefault();
static FX_PTR PEVC_BindBatchDefaultScene(FX_PTR unused);
static FX_PTR PEVC_StopBatch(FX_PTR unused = 0);
static FX_PTR PEVC_PlayBatch(FX_PTR unused = 0);
static FX_PTR PEVC_PauseBatch(FX_PTR unused = 0);
static FX_PTR PEVC_StopBatchPlayback(FX_PTR unused = 0);
static FX_PTR PEVC_UnloadBatch(FX_PTR unused = 0);
static FX_PTR PEVC_DiagnoseScene(FX_PTR unused = 0);
static FX_PTR PEVC_BindNodePair(FX_STR pairText);
static FX_PTR PEVC_BindNodeAndPlayPair(FX_STR pairText);
static FX_PTR PEVC_BindNode(FX_STR nodePath, FX_STR cachePath);
static FX_PTR PEVC_BindNodeAndPlay(FX_STR nodePath, FX_STR cachePath);
static FX_PTR PEVC_PlayNode(FX_STR nodePath);
static FX_PTR PEVC_PauseNode(FX_STR nodePath);
static FX_PTR PEVC_StopNode(FX_STR nodePath);
static FX_PTR PEVC_UnloadNode(FX_STR nodePath);
static FX_PTR PEVC_SetNodeFramePair(FX_STR pairText);
static FX_PTR PEVC_SetNodeSpeedPair(FX_STR pairText);
static FX_PTR PEVC_SetNodeLoopPair(FX_STR pairText);
static bool tryRunPendingBatchBind();
static void CALLBACK batchPendingTimerProc(HWND, UINT, UINT_PTR, DWORD);

static FX_PTR cmdPing()
{
    logLine("PETrimeshProbe 2.5.11 draw-range test Ping OK");
    MessageBoxA(NULL, "PETrimeshProbe 2.5.11 draw-range test Ping OK", "PETrimeshProbe", MB_OK | MB_ICONINFORMATION);
    return 258;
}

static FX_PTR cmdProbeView()
{
    const HWND mainHwnd = FxGetMainAppHwnd();
    const HWND viewHwnd = FxGetModelViewHwnd();
    const BOOL viewExists = FxModelViewIsExist();
    const DWORD_PTR vsModule = FxGetMainVsModule();
    const DWORD_PTR vsView = FxGetMainVsView();

    char msg[512];
    std::snprintf(
        msg,
        sizeof(msg),
        "PETrimeshProbe ProbeView main=%p view=%p exists=%d module=%p vsView=%p",
        mainHwnd,
        viewHwnd,
        static_cast<int>(viewExists),
        reinterpret_cast<void*>(vsModule),
        reinterpret_cast<void*>(vsView));
    logLine(msg);
    MessageBoxA(NULL, msg, "PETrimeshProbe", MB_OK | MB_ICONINFORMATION);
    return viewExists ? 1 : 0;
}

static FX_PTR cmdCreateBox()
{
    if (g_boxKey != 0) {
        FxMVDeleteKey(g_boxKey);
        g_boxKey = 0;
    }

    CommunicationInfoEx info;
    ZeroMemory(&info, sizeof(info));

    const float size[3] = {3000.0f, 3000.0f, 1800.0f};
    const float matrix[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
    };

    info.internalMsg = Model_CreateBox;
    info.lparam = RGB(80, 180, 240);
    info.lpszData = kBoxField;
    info.iData = 1;
    memcpy(info.fArr, size, 3 * sizeof(float));
    memcpy(info.fArr + 3, matrix, 16 * sizeof(float));

    g_boxKey = static_cast<FX_KEY>(FxCallMainProc(PEM_MODELVIEW_MODEL_FUNC, Model_CreateBox, reinterpret_cast<LPARAM>(&info)));
    g_boxPhase = 0;

    char msg[256];
    std::snprintf(msg, sizeof(msg), "PETrimeshProbe CreateBox key=%lld field=%s", static_cast<long long>(g_boxKey), kBoxField);
    logLine(msg);
    return static_cast<FX_PTR>(g_boxKey);
}

static FX_PTR cmdCreateRootBigBox()
{
    CommunicationInfoEx info;
    ZeroMemory(&info, sizeof(info));

    const float size[3] = {30000.0f, 30000.0f, 12000.0f};
    const float matrix[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
    };

    info.internalMsg = Model_CreateBox;
    info.lparam = RGB(255, 40, 20);
    info.lpszData = "PETrimeshProbe_RootBigBox";
    info.iData = 1;
    memcpy(info.fArr, size, 3 * sizeof(float));
    memcpy(info.fArr + 3, matrix, 16 * sizeof(float));

    const FX_KEY key = static_cast<FX_KEY>(FxCallMainProc(PEM_MODELVIEW_MODEL_FUNC, Model_CreateBox, reinterpret_cast<LPARAM>(&info)));
    char msg[256];
    std::snprintf(msg, sizeof(msg), "PETrimeshProbe RootBigBox key=%lld", static_cast<long long>(key));
    logLine(msg);
    MessageBoxA(NULL, msg, "PETrimeshProbe", MB_OK | MB_ICONINFORMATION);
    return static_cast<FX_PTR>(key);
}

static FX_PTR cmdOfficial3DVisionScene()
{
    FxSetActiveView(PVT_ModelView);

    const float target[3] = {0.0f, 0.0f, 0.0f};
    const float eye[3] = {0.0f, 20.0f, -20.0f};
    const float up[3] = {0.0f, 1.0f, 0.0f};
    VsSetCamera(eye, target, up);
    VsSetNearFar(0.1f, 100000.0f, NULL);

    const VS_KEY fieldKey = VsOpenField("/scene/model/PETrimeshProbe_Official");
    VsSetMaterialDiffuse(1.0f, 0.0f, 0.0f);
    const VS_KEY sphereKey = VsInsertSphere(0.0f, 1.0f, 0.0f, 1.5f);
    VsSetMaterialDiffuse(0.0f, 0.45f, 1.0f);
    const VS_KEY cubeKey = VsInsertSimpleCube(5.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 3.0f, 3.0f, 3.0f);
    VsCloseField();
    VsInvalidate();

    char msg[256];
    std::snprintf(
        msg,
        sizeof(msg),
        "PETrimeshProbe Official field=%lld sphere=%lld cube=%lld",
        static_cast<long long>(fieldKey),
        static_cast<long long>(sphereKey),
        static_cast<long long>(cubeKey));
    logLine(msg);
    MessageBoxA(NULL, msg, "PETrimeshProbe", MB_OK | MB_ICONINFORMATION);
    return static_cast<FX_PTR>(cubeKey);
}

static void fillTriMesh(float lift, float* points, float* normals, float* colors, unsigned int* faces)
{
    const float p[] = {
        -2.0f, 0.0f, -1.5f,
        2.0f, 0.0f, -1.5f,
        0.0f, lift, 1.8f,
        0.0f, 0.0f, 0.0f,
    };
    const float n[] = {
        0.0f, 1.0f, 0.0f,
        0.0f, 1.0f, 0.0f,
        0.0f, 1.0f, 0.0f,
        0.0f, -1.0f, 0.0f,
    };
    const float c[] = {
        1.0f, 0.1f, 0.0f, 1.0f,
        0.0f, 0.7f, 1.0f, 1.0f,
        1.0f, 0.9f, 0.0f, 1.0f,
        0.4f, 0.4f, 0.4f, 1.0f,
    };
    const unsigned int f[] = {
        0, 1, 2,
        1, 3, 2,
        3, 0, 2,
        0, 3, 1,
    };
    memcpy(points, p, sizeof(p));
    memcpy(normals, n, sizeof(n));
    memcpy(colors, c, sizeof(c));
    memcpy(faces, f, sizeof(f));
}

static std::string getDefaultCachePath()
{
    char exePath[MAX_PATH] = {0};
    GetModuleFileNameA(NULL, exePath, MAX_PATH);
    std::string path(exePath);
    const size_t slash = path.find_last_of("\\/");
    if (slash != std::string::npos) {
        path.resize(slash + 1);
    } else {
        path.clear();
    }
    return path + "Data\\pe_vertex_cache_demo.pvcache";
}

static std::string getDirectoryName(const std::string& path)
{
    const size_t slash = path.find_last_of("\\/");
    if (slash == std::string::npos) {
        return std::string();
    }
    return path.substr(0, slash);
}

static std::string getFileName(const std::string& path)
{
    const size_t slash = path.find_last_of("\\/");
    if (slash == std::string::npos) {
        return path;
    }
    return path.substr(slash + 1);
}

static std::string joinPath(const std::string& dir, const std::string& name)
{
    if (dir.empty()) {
        return name;
    }
    const char last = dir[dir.size() - 1];
    if (last == '\\' || last == '/') {
        return dir + name;
    }
    return dir + "\\" + name;
}

static std::string getExecutableDirectory()
{
    char exePath[MAX_PATH * 4] = {0};
    GetModuleFileNameA(NULL, exePath, static_cast<DWORD>(sizeof(exePath)));
    return getDirectoryName(exePath);
}

static bool isAbsolutePath(const std::string& path)
{
    if (path.size() >= 2 && path[1] == ':') return true;
    return path.size() >= 2 &&
        ((path[0] == '\\' && path[1] == '\\') || (path[0] == '/' && path[1] == '/'));
}

static std::string resolveRelativePath(const std::string& path, const std::string& baseDirectory)
{
    if (path.empty() || isAbsolutePath(path)) return path;
    if (!baseDirectory.empty()) return joinPath(baseDirectory, path);

    const std::string projectDirectory = getProjectDirectory();
    if (!projectDirectory.empty()) {
        const std::string projectCandidate = joinPath(projectDirectory, path);
        if (GetFileAttributesA(projectCandidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return projectCandidate;
        }
    }
    const std::string executableDirectory = getExecutableDirectory();
    const std::string executableCandidate = joinPath(executableDirectory, path);
    if (GetFileAttributesA(executableCandidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return executableCandidate;
    }
    return joinPath(joinPath(executableDirectory, "Data"), path);
}

static std::string decodeTokenText(const std::string& text)
{
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size()) {
            const std::string code = text.substr(i + 1, 2);
            if (code == "20") {
                out.push_back(' ');
                i += 2;
                continue;
            }
            if (code == "25") {
                out.push_back('%');
                i += 2;
                continue;
            }
        }
        out.push_back(text[i]);
    }
    return out;
}

static bool ensureDirectory(const std::string& dir)
{
    if (dir.empty()) {
        return false;
    }
    const DWORD attrs = GetFileAttributesA(dir.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        return true;
    }
    return CreateDirectoryA(dir.c_str(), NULL) == TRUE || GetLastError() == ERROR_ALREADY_EXISTS;
}

static std::string getProjectDirectory()
{
    LPCTSTR projectPathRaw = FxGetProjectPath();
    if (!projectPathRaw || !projectPathRaw[0]) {
        return std::string();
    }

    const std::string projectPath(projectPathRaw);
    const DWORD attrs = GetFileAttributesA(projectPath.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        return projectPath;
    }
    return getDirectoryName(projectPath);
}

static std::string getProjectCacheDirectory()
{
    const std::string projectDir = getProjectDirectory();
    if (projectDir.empty()) {
        return std::string();
    }
    return joinPath(projectDir, "PEVertexCache");
}

static std::string getBindingPath()
{
    const std::string cacheDir = getProjectCacheDirectory();
    if (cacheDir.empty()) {
        return std::string();
    }
    return joinPath(cacheDir, "pe_vertex_cache_bind.txt");
}

static std::string getGlobalBindingPath()
{
    ensureDirectory("C:\\ProgramData\\PostEngineer");
    return "C:\\ProgramData\\PostEngineer\\PETrimeshProbe_last_bind.txt";
}

static bool parseCacheBindingFile(const std::string& bindingPath, std::string& pathOut, int& playOut)
{
    if (bindingPath.empty()) {
        return false;
    }

    std::ifstream in(bindingPath.c_str());
    if (!in) {
        return false;
    }

    std::string line;
    std::getline(in, line);
    if (line != "PEVCBIND 1") {
        return false;
    }

    std::string path;
    std::string relativePath;
    int play = 0;
    while (std::getline(in, line)) {
        if (line.rfind("path=", 0) == 0) {
            path = line.substr(5);
        } else if (line.rfind("relative=", 0) == 0) {
            relativePath = line.substr(9);
        } else if (line.rfind("play=", 0) == 0) {
            play = std::atoi(line.substr(5).c_str());
        } else if (line.rfind("path ", 0) == 0) {
            path = line.substr(5);
        } else if (line.rfind("relative ", 0) == 0) {
            relativePath = line.substr(9);
        } else if (line.rfind("play ", 0) == 0) {
            play = std::atoi(line.substr(5).c_str());
        }
    }
    if (path.empty() && !relativePath.empty()) {
        const std::string projectDir = getProjectDirectory();
        if (!projectDir.empty()) {
            path = joinPath(projectDir, relativePath);
        }
    }
    if (path.empty()) {
        return false;
    }

    const DWORD attrs = GetFileAttributesA(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        return false;
    }

    pathOut = path;
    playOut = play;
    return true;
}

static bool loadCacheBinding()
{
    const std::string bindingPath = getBindingPath();
    const std::string globalBindingPath = getGlobalBindingPath();
    std::string path;
    int play = 0;

    bool loaded = false;
    if (!bindingPath.empty()) {
        loaded = parseCacheBindingFile(bindingPath, path, play);
        if (!loaded) {
            char msg[1024];
            std::snprintf(msg, sizeof(msg), "PEVC project binding is unavailable or invalid: %s", bindingPath.c_str());
            logLine(msg);
        }
    }

    if (!loaded) {
        loaded = parseCacheBindingFile(globalBindingPath, path, play);
        if (loaded) {
            char msg[1024];
            std::snprintf(msg, sizeof(msg), "PEVC load binding fallback: using last saved global cache binding: %s", globalBindingPath.c_str());
            logLine(msg);
        }
    }

    if (!loaded) {
        return false;
    }

    g_cacheFilePath = path;
    g_cacheHostField = kDefaultCacheField;
    g_cacheAutoRestore = true;
    g_cacheWasPlaying = false;
    return true;
}

static void saveCacheBinding()
{
    if (g_cacheFilePath.empty() || g_cache.frames.empty()) {
        return;
    }

    saveProjectCacheResource();

    const std::string path = g_cacheFilePath;
    const std::string bindingPath = getBindingPath();
    if (bindingPath.empty()) {
        return;
    }

    const std::string cacheDir = getProjectCacheDirectory();
    if (!ensureDirectory(cacheDir)) {
        logLine("PEVC failed to create project cache directory.");
        return;
    }

    std::ofstream out(bindingPath.c_str(), std::ios::trunc);
    if (!out) {
        logLine("PEVC failed to save cache binding.");
        return;
    }
    out << "PEVCBIND 1\n";
    out << "path=" << path << "\n";
    out << "relative=PEVertexCache\\" << getFileName(path) << "\n";
    out << "play=" << (g_cacheWasPlaying ? 1 : 0) << "\n";
    const std::string globalBindingPath = getGlobalBindingPath();
    std::ofstream globalOut(globalBindingPath.c_str(), std::ios::trunc);
    if (globalOut) {
        globalOut << "PEVCBIND 1\n";
        globalOut << "path=" << path << "\n";
        globalOut << "relative=PEVertexCache\\" << getFileName(path) << "\n";
        globalOut << "play=" << (g_cacheWasPlaying ? 1 : 0) << "\n";
    } else {
        logLine("PEVC failed to save global cache binding.");
    }
    writeSceneCacheMarker();
}

static bool saveProjectCacheResource()
{
    const std::string source = g_cacheFilePath.empty() ? getDefaultCachePath() : g_cacheFilePath;
    if (GetFileAttributesA(source.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return false;
    }

    const std::string cacheDir = getProjectCacheDirectory();
    if (cacheDir.empty() || !ensureDirectory(cacheDir)) {
        return false;
    }

    std::string fileName = getFileName(source);
    if (fileName.empty()) {
        fileName = "pe_vertex_cache.pevc";
    }
    const std::string destination = joinPath(cacheDir, fileName);
    if (_stricmp(source.c_str(), destination.c_str()) != 0) {
        if (!CopyFileA(source.c_str(), destination.c_str(), FALSE)) {
            logLine("PEVC failed to copy cache file into project resource directory.");
            return false;
        }
    }
    g_cacheFilePath = destination;
    return true;
}

static void clearCacheBinding()
{
    const std::string bindingPath = getBindingPath();
    if (!bindingPath.empty()) {
        DeleteFileA(bindingPath.c_str());
    }
}

static void clearVertexCacheSceneNode()
{
    stopRestoreTimer();
    stopVertexCacheTimer();
    g_cachePlaybackEnabled = false;
    if (g_directMeshBound) {
        restoreDirectBoundMesh(true);
        g_cacheMeshKey = INVALID_KEY;
        g_cacheHostKey = INVALID_KEY;
        return;
    }
    if (g_cacheMeshKey != INVALID_KEY && g_cacheMeshKey != 0) {
        VsDeleteByKey(g_cacheMeshKey, TRUE);
        g_cacheMeshKey = INVALID_KEY;
    }

    const VS_KEY hostKey = findCacheHostField();
    if (hostKey != INVALID_KEY && hostKey != 0) {
        VsDeleteByKey(hostKey, TRUE);
    }
    const FX_KEY legacyKey = FxMVFieldExist(kLegacyCacheField);
    if (legacyKey != INVALID_KEY && legacyKey != 0) {
        VsDeleteByKey(static_cast<VS_KEY>(legacyKey), TRUE);
    }
    g_cacheHostKey = INVALID_KEY;
    VsInvalidate();
}

static void resetVertexCacheRuntime(bool clearSceneNode)
{
    stopRestoreTimer();
    stopVertexCacheTimer();
    g_cachePlaybackEnabled = false;
    g_cacheAutoRestore = false;
    g_cacheWasPlaying = false;
    g_cacheDeferredPlayRequested = false;
    g_cacheFilePath.clear();
    g_cacheFollowParentKey = INVALID_KEY;
    g_cacheFrame = 0;
    g_cache = VertexCache();
    if (clearSceneNode) {
        clearVertexCacheSceneNode();
    } else {
        g_cacheMeshKey = INVALID_KEY;
        g_cacheHostKey = INVALID_KEY;
    }
}

static bool parseCacheReferenceText(const std::string& text, std::string& path, std::string& host, int& play, int& frame)
{
    std::istringstream in(text);
    std::string line;
    std::getline(in, line);
    if (line != "PEVCREF 1" && line != "PEVCBIND 1") {
        return false;
    }

    std::string relativePath;
    play = 1;
    frame = 0;
    while (std::getline(in, line)) {
        if (line.rfind("path=", 0) == 0) {
            path = line.substr(5);
        } else if (line.rfind("relative=", 0) == 0) {
            relativePath = line.substr(9);
        } else if (line.rfind("host=", 0) == 0) {
            host = line.substr(5);
        } else if (line.rfind("play=", 0) == 0) {
            play = std::atoi(line.substr(5).c_str());
        } else if (line.rfind("frame=", 0) == 0) {
            frame = std::atoi(line.substr(6).c_str());
        }
    }

    if (path.empty() && !relativePath.empty()) {
        const std::string projectDir = getProjectDirectory();
        if (!projectDir.empty()) {
            path = joinPath(projectDir, relativePath);
        }
    }
    return !path.empty();
}

static VS_KEY findCacheHostField()
{
    FX_KEY hostFieldKey = FxMVFieldExist(g_cacheHostField.c_str());
    if (hostFieldKey != INVALID_KEY && hostFieldKey != 0) {
        return static_cast<VS_KEY>(hostFieldKey);
    }

    VS_KEY key = VsSearchField("/scene", kDefaultCacheFieldName, FALSE);
    if (key != INVALID_KEY && key != 0) {
        return key;
    }
    return INVALID_KEY;
}

static bool getSelectedFieldPath(std::string& fieldPath)
{
    fieldPath.clear();
    if (FxModelViewIsExist() != TRUE) {
        return false;
    }
    const FX_KEY selectedKey = FxGetFirstSelectKey();
    if (selectedKey == INVALID_KEY || selectedKey == 0) {
        return false;
    }

    // The selected parent can be a VS key without a valid FX wrapper.  Calling
    // FxMVGetField on that key crashes PE, so resolve the path through VS first.
    char pathName[4096] = {0};
    VsShowFieldPathName(static_cast<VS_KEY>(selectedKey), pathName);
    if (pathName[0]) {
        fieldPath = pathName;
    }

    if (fieldPath.empty() || fieldPath == kDefaultCacheField) {
        return false;
    }
    return true;
}

static std::string normalizeFieldPath(const char* fieldPath)
{
    std::string path = fieldPath ? fieldPath : "";
    for (size_t i = 0; i < path.length(); ++i) {
        if (path[i] == '\\') {
            path[i] = '/';
        }
    }
    while (path.length() > 1 && path[0] == '/' && path[1] == '/') {
        path.erase(0, 1);
    }
    return path;
}

static bool endsWithPathSegment(const std::string& path, const char* segment)
{
    if (!segment || !segment[0]) {
        return false;
    }
    const size_t segmentLen = std::strlen(segment);
    if (path.length() < segmentLen) {
        return false;
    }
    if (_stricmp(path.c_str() + path.length() - segmentLen, segment) != 0) {
        return false;
    }
    if (path.length() == segmentLen) {
        return true;
    }
    const char prev = path[path.length() - segmentLen - 1];
    return prev == '/' || prev == '\\';
}

static bool getSelectedChildCacheField(std::string& childFieldPath)
{
    childFieldPath.clear();

    std::string parentPath;
    if (!getSelectedFieldPath(parentPath)) {
        return false;
    }

    while (!parentPath.empty() && (parentPath[parentPath.length() - 1] == '/' || parentPath[parentPath.length() - 1] == '\\')) {
        parentPath.erase(parentPath.length() - 1);
    }

    if (parentPath.empty() || endsWithPathSegment(parentPath, kDefaultCacheFieldName)) {
        return false;
    }

    childFieldPath = parentPath;
    childFieldPath += "/";
    childFieldPath += kDefaultCacheFieldName;
    return true;
}

static bool syncCacheHostMatrixToFollowParent()
{
    if (g_cacheFollowParentKey == INVALID_KEY || g_cacheFollowParentKey == 0) {
        return false;
    }

    if (g_cacheHostKey == INVALID_KEY || g_cacheHostKey == 0) {
        g_cacheHostKey = findCacheHostField();
    }
    if (g_cacheHostKey == INVALID_KEY || g_cacheHostKey == 0) {
        return false;
    }

    float matrix[16] = {0};
    if (!FxMVMatrixShow(static_cast<FX_KEY>(g_cacheFollowParentKey), matrix)) {
        return false;
    }

    return FxMVMatrixSet(static_cast<FX_KEY>(g_cacheHostKey), matrix) == TRUE;
}

static bool writeSceneCacheMarker()
{
    if (g_cacheFilePath.empty()) {
        return false;
    }

    const VS_KEY hostKey = findCacheHostField();
    if (hostKey == INVALID_KEY || hostKey == 0) {
        return false;
    }

    char hostPath[2048] = {0};
    VsShowFieldPathName(hostKey, hostPath);

    std::ostringstream out;
    out << "PEVCREF 1\n";
    out << "path=" << g_cacheFilePath << "\n";
    out << "relative=PEVertexCache\\" << getFileName(g_cacheFilePath) << "\n";
    if (hostPath[0]) {
        out << "host=" << hostPath << "\n";
    }
    out << "play=" << (g_cacheWasPlaying ? 1 : 0) << "\n";
    out << "frame=" << g_cacheFrame << "\n";

    VsOpenFieldByKey(hostKey);
    const std::string marker = out.str();
    VsSetUserDataAsString(marker.c_str());
    VsCloseField();
    return true;
}

static bool loadSceneCacheMarker()
{
    std::string selectedPath;
    bool usingSelectedKey = false;
    VS_KEY hostKey = INVALID_KEY;
    if (getSelectedFieldPath(selectedPath)) {
        hostKey = static_cast<VS_KEY>(FxMVFieldExist(selectedPath.c_str()));
        usingSelectedKey = hostKey != INVALID_KEY && hostKey != 0;
    }
    if (hostKey == INVALID_KEY || hostKey == 0) {
        hostKey = findCacheHostField();
        usingSelectedKey = false;
    }
    if (hostKey == INVALID_KEY || hostKey == 0) {
        return false;
    }

    long size = 0;
    VsShowUserDataSizeByKey(hostKey, size);
    if (size <= 0 || size > 8192) {
        if (!usingSelectedKey) {
            return false;
        }

        hostKey = findCacheHostField();
        if (hostKey == INVALID_KEY || hostKey == 0) {
            return false;
        }
        VsShowUserDataSizeByKey(hostKey, size);
        if (size <= 0 || size > 8192) {
            return false;
        }
    }

    std::vector<char> buffer(static_cast<size_t>(size) + 1, 0);
    VsOpenFieldByKey(hostKey);
    VsShowUserData(size, buffer.data());
    VsCloseField();

    std::string path;
    std::string markerHost;
    int play = 1;
    int frame = 0;
    if (!parseCacheReferenceText(std::string(buffer.data(), static_cast<size_t>(size)), path, markerHost, play, frame)) {
        return false;
    }

    char hostPath[2048] = {0};
    VsShowFieldPathName(hostKey, hostPath);

    g_cacheFilePath = path;
    g_cacheHostField = kDefaultCacheField;
    g_cacheFrame = frame;
    g_cacheAutoRestore = true;
    g_cacheWasPlaying = play != 0;
    return true;
}

static void buildDemoCache(VertexCache& cache)
{
    cache = VertexCache();
    cache.pcount = 4;
    cache.faceCount = 4;
    cache.fps = 12;
    const unsigned int faces[] = {
        0, 1, 2,
        1, 3, 2,
        3, 0, 2,
        0, 3, 1,
    };
    cache.faces.assign(faces, faces + 12);

    const float colors[] = {
        1.0f, 0.1f, 0.0f, 1.0f,
        0.0f, 0.7f, 1.0f, 1.0f,
        1.0f, 0.9f, 0.0f, 1.0f,
        0.4f, 0.4f, 0.4f, 1.0f,
    };
    cache.colors.assign(colors, colors + 16);

    for (int i = 0; i < 36; ++i) {
        const float t = static_cast<float>(i) / 35.0f;
        const float wave = sinf(t * 6.2831853f);
        std::vector<float> frame(12);
        frame[0] = -2.0f; frame[1] = 0.0f; frame[2] = -1.5f;
        frame[3] = 2.0f; frame[4] = 0.0f; frame[5] = -1.5f;
        frame[6] = 0.0f; frame[7] = 2.4f + wave * 1.8f; frame[8] = 1.8f;
        frame[9] = wave * 0.8f; frame[10] = 0.0f; frame[11] = 0.0f;
        cache.frames.push_back(frame);
    }
}

static bool parseCacheFile(const std::string& path, VertexCache& cache, std::string& error)
{
    std::ifstream in(path.c_str());
    if (!in) {
        error = "file not found";
        return false;
    }

    std::string token;
    int version = 0;
    in >> token >> version;
    if (token != "PEVCACHE" || (version != 1 && version != 2 && version != 3)) {
        error = "bad header";
        return false;
    }

    cache = VertexCache();
    cache.version = version;
    int frameCount = 0;
    int materialCount = 0;
    while (in >> token) {
        if (token == "pcount") {
            in >> cache.pcount;
        } else if (token == "faceCount") {
            in >> cache.faceCount;
        } else if (token == "fps") {
            in >> cache.fps;
        } else if (token == "space") {
            in >> cache.space;
        } else if (token == "bindFrame") {
            in >> cache.bindFrame;
        } else if (token == "sourceStart") {
            in >> cache.sourceStart;
        } else if (token == "topologyHash") {
            in >> cache.topologyHash;
        } else if (token == "faces") {
            cache.faces.resize(cache.faceCount * 3);
            for (size_t i = 0; i < cache.faces.size(); ++i) {
                in >> cache.faces[i];
            }
        } else if (token == "uvs") {
            cache.uvs.resize(cache.pcount * 2);
            for (size_t i = 0; i < cache.uvs.size(); ++i) {
                in >> cache.uvs[i];
            }
        } else if (token == "faceMaterials") {
            cache.faceMaterials.resize(cache.faceCount);
            for (size_t i = 0; i < cache.faceMaterials.size(); ++i) {
                in >> cache.faceMaterials[i];
            }
        } else if (token == "materials") {
            in >> materialCount;
            cache.materialNames.clear();
            cache.materialTextures.clear();
            cache.materialColors.clear();
            cache.materialNames.reserve(materialCount);
            cache.materialTextures.reserve(materialCount);
            cache.materialColors.reserve(materialCount * 4);
            for (int m = 0; m < materialCount; ++m) {
                int materialIndex = 0;
                std::string nameToken;
                std::string colorToken;
                std::string textureToken;
                in >> token >> materialIndex >> nameToken >> colorToken >> textureToken;
                std::string name = nameToken.rfind("name=", 0) == 0 ? nameToken.substr(5) : nameToken;
                std::string texture = textureToken.rfind("texture=", 0) == 0 ? textureToken.substr(8) : textureToken;
                name = decodeTokenText(name);
                texture = decodeTokenText(texture);
                float rgba[4] = {0.8f, 0.8f, 0.8f, 1.0f};
                if (colorToken.rfind("color=", 0) == 0) {
                    std::string colorText = colorToken.substr(6);
                    for (size_t pos = 0; pos < colorText.size(); ++pos) {
                        if (colorText[pos] == ',') {
                            colorText[pos] = ' ';
                        }
                    }
                    std::istringstream colorIn(colorText);
                    colorIn >> rgba[0] >> rgba[1] >> rgba[2] >> rgba[3];
                }
                cache.materialNames.push_back(name);
                cache.materialTextures.push_back(texture);
                cache.materialColors.insert(cache.materialColors.end(), rgba, rgba + 4);
            }
        } else if (token == "frames") {
            in >> frameCount;
            cache.frames.clear();
            cache.frames.reserve(frameCount);
            for (int f = 0; f < frameCount; ++f) {
                int frameIndex = 0;
                in >> token >> frameIndex;
                if (token != "frame") {
                    error = "missing frame token";
                    return false;
                }
                std::vector<float> points(cache.pcount * 3);
                for (size_t i = 0; i < points.size(); ++i) {
                    in >> points[i];
                }
                cache.frames.push_back(std::move(points));
            }
        }
    }

    if (cache.pcount <= 0 || cache.faceCount <= 0 || cache.faces.size() != static_cast<size_t>(cache.faceCount * 3) || cache.frames.empty()) {
        error = "incomplete cache";
        return false;
    }

    cache.colors.assign(cache.pcount * 4, 1.0f);
    if (!cache.materialColors.empty() && !cache.faceMaterials.empty()) {
        std::vector<int> colorHits(cache.pcount, 0);
        cache.colors.assign(cache.pcount * 4, 0.0f);
        for (int f = 0; f < cache.faceCount; ++f) {
            int matIndex = cache.faceMaterials[f];
            if (matIndex < 0 || matIndex * 4 + 3 >= static_cast<int>(cache.materialColors.size())) {
                matIndex = 0;
            }
            const float* rgba = &cache.materialColors[matIndex * 4];
            for (int j = 0; j < 3; ++j) {
                const unsigned int vi = cache.faces[f * 3 + j];
                if (vi >= static_cast<unsigned int>(cache.pcount)) {
                    continue;
                }
                cache.colors[vi * 4 + 0] += rgba[0];
                cache.colors[vi * 4 + 1] += rgba[1];
                cache.colors[vi * 4 + 2] += rgba[2];
                cache.colors[vi * 4 + 3] += rgba[3];
                colorHits[vi] += 1;
            }
        }
        for (int i = 0; i < cache.pcount; ++i) {
            const int hits = colorHits[i];
            if (hits > 0) {
                cache.colors[i * 4 + 0] /= static_cast<float>(hits);
                cache.colors[i * 4 + 1] /= static_cast<float>(hits);
                cache.colors[i * 4 + 2] /= static_cast<float>(hits);
                cache.colors[i * 4 + 3] /= static_cast<float>(hits);
            } else {
                cache.colors[i * 4 + 0] = 0.8f;
                cache.colors[i * 4 + 1] = 0.8f;
                cache.colors[i * 4 + 2] = 0.8f;
                cache.colors[i * 4 + 3] = 1.0f;
            }
        }
    } else {
        for (int i = 0; i < cache.pcount; ++i) {
            const float a = cache.pcount > 1 ? static_cast<float>(i) / static_cast<float>(cache.pcount - 1) : 0.0f;
            cache.colors[i * 4 + 0] = 1.0f - a;
            cache.colors[i * 4 + 1] = 0.2f + 0.7f * a;
            cache.colors[i * 4 + 2] = a;
            cache.colors[i * 4 + 3] = 1.0f;
        }
    }
    if (cache.fps <= 0) {
        cache.fps = 12;
    }
    if (cache.bindFrame < 0 || cache.bindFrame >= static_cast<int>(cache.frames.size())) {
        cache.bindFrame = 0;
    }
    if (cache.space != "local" && cache.space != "world") {
        cache.space = version >= 3 ? "local" : "world";
    }
    if (!cache.materialTextures.empty()) {
        char msg[1024];
        std::snprintf(
            msg,
            sizeof(msg),
            "PEVC loaded material metadata materials=%d firstTexture=%s",
            static_cast<int>(cache.materialNames.size()),
            cache.materialTextures[0].c_str());
        logLine(msg);
    }
    {
        char msg[1024];
        std::snprintf(
            msg,
            sizeof(msg),
            "PEVC loaded cache details version=%d space=%s bindFrame=%d sourceStart=%d uv=%d/%d faceMaterials=%d/%d materials=%d",
            version,
            cache.space.c_str(),
            cache.bindFrame,
            cache.sourceStart,
            static_cast<int>(cache.uvs.size() / 2),
            cache.pcount,
            static_cast<int>(cache.faceMaterials.size()),
            cache.faceCount,
            static_cast<int>(cache.materialNames.size()));
        logLine(msg);
    }
    return true;
}

#include "ParsedCachePool.inl"

static FX_PTR PEVC_ClearReadCache(FX_PTR)
{
    g_parsedCachePool.clear();
    logLine("PEVC parsed file cache cleared; active playback samples remain valid.");
    return 1;
}

static bool isTriMeshKey(VS_KEY key)
{
    if (key == INVALID_KEY || key == 0) {
        return false;
    }
    char type[64] = {0};
    VsShowKeyType(key, type);
    return _stricmp(type, "trimesh") == 0 ||
        _stricmp(type, "trimeshes") == 0 ||
        strstr(type, "TriMesh") != NULL ||
        strstr(type, "trimesh") != NULL;
}

static void appendUniqueTriMeshKey(std::vector<VS_KEY>& keys, std::set<VS_KEY>& seen, VS_KEY key)
{
    if (!isReplacementMesh(key) && isTriMeshKey(key) && seen.insert(key).second) {
        keys.push_back(key);
    }
}

static void collectTriMeshesUnderKey(VS_KEY rootKey, std::vector<VS_KEY>& meshes)
{
    meshes.clear();
    std::set<VS_KEY> seen;
    std::set<VS_KEY> visited;
    std::vector<VS_KEY> pending(1, rootKey);

    // VIS nodes can wrap geometry several levels below the named object.
    // Walk fields and geometry collections instead of assuming one level.
    while (!pending.empty() && visited.size() < 100000) {
        const VS_KEY field = pending.back();
        pending.pop_back();
        if (field == INVALID_KEY || field == 0 || !visited.insert(field).second) {
            continue;
        }

        appendUniqueTriMeshKey(meshes, seen, field);
        for (const char* filter : {"fields", "geometries", "trimeshes", "trimesh", "meshes", "shells", "includes"}) {
            VS_KEY* keys = NULL;
            int count = 0;
            VsShowFieldContentsByKey(field, filter, count, keys);
            if (!keys || count <= 0 || count > 1000000) {
                continue;
            }
            for (int i = 0; i < count; ++i) {
                char type[64] = {0};
                VsShowKeyType(keys[i], type);
                // Some PE VIS imports expose wrapper nodes as geometry-like
                // types instead of "field". Continue through every returned
                // key; visited[] prevents cycles and append filters meshes.
                pending.push_back(keys[i]);
                appendUniqueTriMeshKey(meshes, seen, keys[i]);
            }
        }
    }
}

static FX_PTR PEVC_DiagnoseScene(FX_PTR)
{
    const VS_KEY root = static_cast<VS_KEY>(FxMVFieldExist("/scene/modules/main/model"));
    if (root == INVALID_KEY || root == 0) {
        logLine("PEVC_DIAG root /scene/modules/main/model not found");
        return 0;
    }
    logLine("PEVC_DIAG begin root=/scene/modules/main/model");
    std::set<VS_KEY> visited;
    std::vector<VS_KEY> pending(1, root);
    int emitted = 0;
    while (!pending.empty() && visited.size() < 100000) {
        const VS_KEY key = pending.back();
        pending.pop_back();
        if (key == INVALID_KEY || key == 0 || !visited.insert(key).second) continue;
        char name[256] = {0};
        char type[128] = {0};
        VsShowFieldName(key, name);
        VsShowKeyType(key, type);
        char line[768] = {0};
        std::snprintf(line, sizeof(line), "PEVC_DIAG key=%lld name=%s type=%s",
            static_cast<long long>(key), name, type);
        if (isTriMeshKey(key)) {
            float cube = 0.0f, *p = NULL, *n = NULL, *uv = NULL, *colors = NULL;
            int pc = 0, paths = 0, cc = 0, fc = 0;
            unsigned int* faces = NULL;
            VsShowTriMeshDataRef(key, 0, cube, pc, paths, p, n, uv, colors, cc, fc, faces);
            char meshLine[256] = {0};
            std::snprintf(meshLine, sizeof(meshLine), " pcount=%d faceCount=%d paths=%d", pc, fc, paths);
            strncat(line, meshLine, sizeof(line) - strlen(line) - 1);
        }
        logLine(line);
        ++emitted;
        for (const char* filter : {"fields", "geometries", "trimeshes", "trimesh", "meshes", "shells", "includes"}) {
            VS_KEY* children = NULL;
            int count = 0;
            VsShowFieldContentsByKey(key, filter, count, children);
            if (!children || count <= 0 || count > 1000000) continue;
            for (int i = 0; i < count; ++i) pending.push_back(children[i]);
        }
    }
    char done[128] = {0};
    std::snprintf(done, sizeof(done), "PEVC_DIAG end nodes=%d", emitted);
    logLine(done);
    return emitted;
}

static bool captureDirectMesh(VS_KEY key, DirectMeshBackup& mesh, std::string& error)
{
    if (!isTriMeshKey(key)) {
        error = "selected geometry is not a TriMesh";
        return false;
    }

    float cubeSize = 0.0f;
    int pcount = 0;
    int pathCount = 0;
    float* points = NULL;
    float* normals = NULL;
    float* texCoord = NULL;
    float* colors = NULL;
    int colorComp = 0;
    int faceCount = 0;
    unsigned int* faces = NULL;
    VsShowTriMeshDataRef(
        key,
        0,
        cubeSize,
        pcount,
        pathCount,
        points,
        normals,
        texCoord,
        colors,
        colorComp,
        faceCount,
        faces);

    if (pcount <= 0 || faceCount <= 0 || !points || !faces) {
        error = "target TriMesh has no readable LOD0 geometry";
        return false;
    }

    mesh = DirectMeshBackup();
    mesh.key = key;
    mesh.pcount = pcount;
    mesh.pathCount = pathCount > 0 ? pathCount : 1;
    const bool validColorFormat = colorComp == 3 || colorComp == 4;
    mesh.colorComp = colors && validColorFormat ? colorComp : 0;
    mesh.faceCount = faceCount;
    mesh.points.assign(points, points + static_cast<size_t>(pcount) * 3);
    if (normals) {
        mesh.normals.assign(normals, normals + static_cast<size_t>(pcount) * 3);
    }
    if (texCoord) {
        mesh.texCoord.assign(texCoord, texCoord + static_cast<size_t>(pcount) * 2 * mesh.pathCount);
    }
    if (colors && validColorFormat) {
        mesh.colors.assign(colors, colors + static_cast<size_t>(pcount) * colorComp);
    }
    mesh.faces.assign(faces, faces + static_cast<size_t>(faceCount) * 3);
    if ((!colors && colorComp > 0) || (colors && !validColorFormat)) {
        char message[256] = {0};
        std::snprintf(message, sizeof(message),
            "PEVC replacement color layout key=%lld sourceColorComp=%d hasColors=%d outputColorComp=%d outputColorFloats=%llu",
            static_cast<long long>(key), colorComp, colors ? 1 : 0,
            mesh.colorComp, static_cast<unsigned long long>(mesh.colors.size()));
        logLine(message);
    }
    VsShowOwner(key, mesh.coordinateKey);
    mesh.sceneKey = VsFieldExists("/scene");
    return true;
}

static bool solveLinear4x4(const double matrix[4][4], const double values[4], double solution[4])
{
    double augmented[4][5];
    for (int row = 0; row < 4; ++row) {
        for (int column = 0; column < 4; ++column) {
            augmented[row][column] = matrix[row][column];
        }
        augmented[row][4] = values[row];
    }

    for (int pivot = 0; pivot < 4; ++pivot) {
        int bestRow = pivot;
        for (int row = pivot + 1; row < 4; ++row) {
            if (fabs(augmented[row][pivot]) > fabs(augmented[bestRow][pivot])) {
                bestRow = row;
            }
        }
        if (fabs(augmented[bestRow][pivot]) < 1e-12) {
            return false;
        }
        if (bestRow != pivot) {
            for (int column = pivot; column < 5; ++column) {
                const double temp = augmented[pivot][column];
                augmented[pivot][column] = augmented[bestRow][column];
                augmented[bestRow][column] = temp;
            }
        }

        const double divisor = augmented[pivot][pivot];
        for (int column = pivot; column < 5; ++column) {
            augmented[pivot][column] /= divisor;
        }
        for (int row = 0; row < 4; ++row) {
            if (row == pivot) continue;
            const double factor = augmented[row][pivot];
            for (int column = pivot; column < 5; ++column) {
                augmented[row][column] -= factor * augmented[pivot][column];
            }
        }
    }

    for (int row = 0; row < 4; ++row) {
        solution[row] = augmented[row][4];
    }
    return true;
}

static void transformAffinePoint(const float matrix[12], const float* point, float* transformed)
{
    transformed[0] = matrix[0] * point[0] + matrix[1] * point[1] + matrix[2] * point[2] + matrix[3];
    transformed[1] = matrix[4] * point[0] + matrix[5] * point[1] + matrix[6] * point[2] + matrix[7];
    transformed[2] = matrix[8] * point[0] + matrix[9] * point[1] + matrix[10] * point[2] + matrix[11];
}

static void transformAffineVector(const float matrix[12], const float* vector, float* transformed)
{
    transformed[0] = matrix[0] * vector[0] + matrix[1] * vector[1] + matrix[2] * vector[2];
    transformed[1] = matrix[4] * vector[0] + matrix[5] * vector[1] + matrix[6] * vector[2];
    transformed[2] = matrix[8] * vector[0] + matrix[9] * vector[1] + matrix[10] * vector[2];
}

static bool fitCacheToLocalAffine(
    const std::vector<float>& sourcePoints,
    const DirectMeshBackup& mesh,
    float result[12])
{
    if (mesh.cacheVertexForTarget.size() != static_cast<size_t>(mesh.pcount)) {
        return false;
    }

    double normal[4][4] = {{0.0}};
    double rhs[3][4] = {{0.0}};
    int pairCount = 0;
    for (int targetIndex = 0; targetIndex < mesh.pcount; ++targetIndex) {
        const unsigned int sourceIndex = mesh.cacheVertexForTarget[targetIndex];
        if (sourceIndex == static_cast<unsigned int>(-1) ||
            sourceIndex * 3 + 2 >= sourcePoints.size()) {
            continue;
        }
        const float* source = &sourcePoints[sourceIndex * 3];
        const float* target = &mesh.points[targetIndex * 3];
        const double basis[4] = {source[0], source[1], source[2], 1.0};
        for (int row = 0; row < 4; ++row) {
            for (int column = 0; column < 4; ++column) {
                normal[row][column] += basis[row] * basis[column];
            }
            rhs[0][row] += basis[row] * target[0];
            rhs[1][row] += basis[row] * target[1];
            rhs[2][row] += basis[row] * target[2];
        }
        ++pairCount;
    }
    if (pairCount < 4) {
        return false;
    }

    for (int component = 0; component < 3; ++component) {
        double solution[4] = {0.0};
        if (!solveLinear4x4(normal, rhs[component], solution)) {
            return false;
        }
        for (int column = 0; column < 4; ++column) {
            result[component * 4 + column] = static_cast<float>(solution[column]);
        }
    }
    return true;
}

static bool validateDirectTopology(
    const VertexCache& cache,
    DirectMeshBackup& mesh,
    std::string& error,
    bool validateAllFrames = true,
    bool allowBindPoseMismatch = false)
{
    if (cache.faceCount != mesh.faceCount) {
        char text[256];
        std::snprintf(text, sizeof(text), "triangle count mismatch: cache=%d PE=%d", cache.faceCount, mesh.faceCount);
        error = text;
        return false;
    }
    if (cache.faces.size() != mesh.faces.size() || cache.frames.empty()) {
        error = "triangle index array length mismatch";
        return false;
    }

    mesh.cacheVertexForTarget.assign(mesh.pcount, static_cast<unsigned int>(-1));
    if (cache.pcount == mesh.pcount) {
        for (size_t i = 0; i < cache.faces.size(); ++i) {
            if (cache.faces[i] != mesh.faces[i]) {
                char text[256];
                std::snprintf(
                    text,
                    sizeof(text),
                    "triangle index mismatch at %llu: cache=%u PE=%u",
                    static_cast<unsigned long long>(i),
                    cache.faces[i],
                    mesh.faces[i]);
                error = text;
                return false;
            }
        }
        for (int i = 0; i < mesh.pcount; ++i) {
            mesh.cacheVertexForTarget[i] = static_cast<unsigned int>(i);
        }
    } else if (mesh.pcount != cache.faceCount * 3) {
        char text[256];
        std::snprintf(text, sizeof(text), "vertex count mismatch: cache=%d PE=%d faces=%d", cache.pcount, mesh.pcount, cache.faceCount);
        error = text;
        return false;
    }

    float minPoint[3] = {mesh.points[0], mesh.points[1], mesh.points[2]};
    float maxPoint[3] = {mesh.points[0], mesh.points[1], mesh.points[2]};
    for (int i = 1; i < mesh.pcount; ++i) {
        for (int c = 0; c < 3; ++c) {
            const float value = mesh.points[i * 3 + c];
            if (value < minPoint[c]) minPoint[c] = value;
            if (value > maxPoint[c]) maxPoint[c] = value;
        }
    }
    const float dx = maxPoint[0] - minPoint[0];
    const float dy = maxPoint[1] - minPoint[1];
    const float dz = maxPoint[2] - minPoint[2];
    const float diagonal = sqrtf(dx * dx + dy * dy + dz * dz);
    const float positionTolerance = (diagonal > 1.0f ? diagonal : 1.0f) * 1e-4f;
    const float toleranceSquared = positionTolerance * positionTolerance;

    for (size_t corner = 0; corner < cache.faces.size(); ++corner) {
        const unsigned int sourceIndex = cache.faces[corner];
        const unsigned int targetIndex = mesh.faces[corner];
        if (sourceIndex >= static_cast<unsigned int>(cache.pcount) || targetIndex >= static_cast<unsigned int>(mesh.pcount)) {
            error = "triangle index is outside the vertex array";
            return false;
        }
        const unsigned int previous = mesh.cacheVertexForTarget[targetIndex];
        if (previous != static_cast<unsigned int>(-1) && previous != sourceIndex) {
            error = "one expanded PE vertex maps to multiple cache vertices";
            return false;
        }
        mesh.cacheVertexForTarget[targetIndex] = sourceIndex;
    }

    size_t sampleStep = cache.faces.size() / 256;
    if (sampleStep < 1) sampleStep = 1;
    float bestSampleErrorSquared = FLT_MAX;
    int bestFrame = -1;
    bool bestUsesSceneSpace = false;
    bool bestUsesFixedAffine = false;
    float bestAffine[12] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f
    };
    const size_t firstFrameToCheck = cache.version >= 3
        ? static_cast<size_t>(cache.bindFrame)
        : 0;
    const size_t framesToCheck = cache.version >= 3
        ? 1
        : (validateAllFrames ? cache.frames.size() : std::min<size_t>(1, cache.frames.size()));
    for (size_t frameOffset = 0; frameOffset < framesToCheck; ++frameOffset) {
        const size_t frameIndex = firstFrameToCheck + frameOffset;
        const std::vector<float>& framePoints = cache.frames[frameIndex];
        float maxRawSampleSquared = 0.0f;
        float affine[12] = {0.0f};
        const bool hasAffine = fitCacheToLocalAffine(framePoints, mesh, affine);
        float maxAffineSampleSquared = 0.0f;
        for (size_t corner = 0; corner < cache.faces.size(); corner += sampleStep) {
            const unsigned int sourceIndex = cache.faces[corner];
            const unsigned int targetIndex = mesh.faces[corner];
            const float* sourcePoint = &framePoints[sourceIndex * 3];
            const float* targetPoint = &mesh.points[targetIndex * 3];
            const float rawDx = targetPoint[0] - sourcePoint[0];
            const float rawDy = targetPoint[1] - sourcePoint[1];
            const float rawDz = targetPoint[2] - sourcePoint[2];
            const float rawErrorSquared = rawDx * rawDx + rawDy * rawDy + rawDz * rawDz;
            if (rawErrorSquared > maxRawSampleSquared) maxRawSampleSquared = rawErrorSquared;

            if (hasAffine) {
                float localPoint[3] = {0.0f, 0.0f, 0.0f};
                transformAffinePoint(affine, sourcePoint, localPoint);
                const float affineDx = targetPoint[0] - localPoint[0];
                const float affineDy = targetPoint[1] - localPoint[1];
                const float affineDz = targetPoint[2] - localPoint[2];
                const float affineErrorSquared = affineDx * affineDx + affineDy * affineDy + affineDz * affineDz;
                if (affineErrorSquared > maxAffineSampleSquared) maxAffineSampleSquared = affineErrorSquared;
            }
        }
        if (maxRawSampleSquared < bestSampleErrorSquared) {
            bestSampleErrorSquared = maxRawSampleSquared;
            bestFrame = static_cast<int>(frameIndex);
            bestUsesSceneSpace = false;
            bestUsesFixedAffine = false;
        }
        if (hasAffine && maxAffineSampleSquared < bestSampleErrorSquared) {
            bestSampleErrorSquared = maxAffineSampleSquared;
            bestFrame = static_cast<int>(frameIndex);
            bestUsesSceneSpace = false;
            bestUsesFixedAffine = true;
            memcpy(bestAffine, affine, sizeof(bestAffine));
        }
    }

    float maxBestFrameErrorSquared = 0.0f;
    if (bestFrame >= 0) {
        const std::vector<float>& bestPoints = cache.frames[bestFrame];
        for (size_t corner = 0; corner < cache.faces.size(); ++corner) {
            const unsigned int sourceIndex = cache.faces[corner];
            const unsigned int targetIndex = mesh.faces[corner];
            const float* sourcePoint = &bestPoints[sourceIndex * 3];
            const float* targetPoint = &mesh.points[targetIndex * 3];
            float convertedPoint[3] = {sourcePoint[0], sourcePoint[1], sourcePoint[2]};
            if (bestUsesFixedAffine) {
                transformAffinePoint(bestAffine, sourcePoint, convertedPoint);
            }
            const float errorX = targetPoint[0] - convertedPoint[0];
            const float errorY = targetPoint[1] - convertedPoint[1];
            const float errorZ = targetPoint[2] - convertedPoint[2];
            const float errorSquared = errorX * errorX + errorY * errorY + errorZ * errorZ;
            if (errorSquared > maxBestFrameErrorSquared) maxBestFrameErrorSquared = errorSquared;
        }
    }

    if (bestFrame >= 0 && maxBestFrameErrorSquared <= toleranceSquared) {
        mesh.matchedCacheFrame = bestFrame;
        mesh.cacheUsesSceneSpace = bestUsesSceneSpace;
        mesh.cacheUsesFixedAffine = bestUsesFixedAffine;
        if (bestUsesFixedAffine) {
            memcpy(mesh.cacheToLocal, bestAffine, sizeof(mesh.cacheToLocal));
        }
    } else if (allowBindPoseMismatch && bestFrame >= 0) {
        // Different FBX animation exports can have different reference poses
        // while preserving the exact same topology. The cache is applied as
        // a displacement from its bind frame, so a positional bind-pose check
        // would reject valid animation switches unnecessarily.
        mesh.matchedCacheFrame = bestFrame;
        mesh.cacheUsesSceneSpace = false;
        mesh.cacheUsesFixedAffine = bestUsesFixedAffine;
        mesh.cacheUsesAbsolutePoints = true;
        if (bestUsesFixedAffine) {
            makeRigidTransform(bestAffine, mesh.cacheToLocal);
            double sourceCenter[3] = {0.0, 0.0, 0.0};
            double targetCenter[3] = {0.0, 0.0, 0.0};
            int centerCount = 0;
            const std::vector<float>& bindFramePoints = cache.frames[bestFrame];
            for (int targetIndex = 0; targetIndex < mesh.pcount; ++targetIndex) {
                const unsigned int sourceIndex = mesh.cacheVertexForTarget[targetIndex];
                if (sourceIndex == static_cast<unsigned int>(-1) ||
                    sourceIndex * 3 + 2 >= bindFramePoints.size()) continue;
                const float* source = &bindFramePoints[sourceIndex * 3];
                const float* target = &mesh.points[targetIndex * 3];
                for (int component = 0; component < 3; ++component) {
                    sourceCenter[component] += source[component];
                    targetCenter[component] += target[component];
                }
                ++centerCount;
            }
            if (centerCount > 0) {
                float sourceMean[3] = {
                    static_cast<float>(sourceCenter[0] / centerCount),
                    static_cast<float>(sourceCenter[1] / centerCount),
                    static_cast<float>(sourceCenter[2] / centerCount)
                };
                float rotatedMean[3] = {0.0f, 0.0f, 0.0f};
                transformAffineVector(mesh.cacheToLocal, sourceMean, rotatedMean);
                for (int component = 0; component < 3; ++component) {
                    mesh.cacheToLocal[component * 4 + 3] =
                        static_cast<float>(targetCenter[component] / centerCount) - rotatedMean[component];
                }
            }
        }
    } else {
        char text[512];
        std::snprintf(
            text,
            sizeof(text),
            "expanded geometry mismatch: bestFrame=%d sampleMax=%.6g fullMax=%.6g tolerance=%.6g",
            bestFrame,
            bestFrame >= 0 ? sqrtf(bestSampleErrorSquared) : -1.0f,
            bestFrame >= 0 ? sqrtf(maxBestFrameErrorSquared) : -1.0f,
            positionTolerance);
        error = text;
        return false;
    }

    for (int i = 0; i < mesh.pcount; ++i) {
        if (mesh.cacheVertexForTarget[i] == static_cast<unsigned int>(-1)) {
            error = "PE expanded mesh contains an unmapped vertex";
            return false;
        }
    }
    return true;
}

static bool restoreDirectBoundMesh(bool invalidateView)
{
    if (!g_directMeshBound || g_directMesh.key == INVALID_KEY || g_directMesh.key == 0) {
        g_directMesh = DirectMeshBackup();
        g_directMeshBound = false;
        return false;
    }

    releaseReplacementMesh(g_directMesh.key);
    if (invalidateView) {
        VsInvalidate();
    }
    logLine("PEVC direct-bound PE mesh restored.");
    g_directMesh = DirectMeshBackup();
    g_directMeshBound = false;
    return true;
}

static bool prepareDirectBindToKey(VS_KEY targetFieldKey, FX_STR filePath, bool bind, std::string& result)
{
    if (targetFieldKey == INVALID_KEY || targetFieldKey == 0) {
        result = "The target PE model node is unavailable.";
        return false;
    }

    std::string path = (filePath && filePath[0]) ? filePath : g_cacheFilePath;
    if (path.empty()) {
        path = getDefaultCachePath();
    }

    VertexCache candidate;
    std::string error;
    if (!loadCacheFile(path, candidate, error)) {
        result = "Cache load failed: " + error + "\n" + path;
        return false;
    }

    std::vector<VS_KEY> meshes;
    collectTriMeshesUnderKey(targetFieldKey, meshes);
    if (meshes.empty()) {
        result = "No TriMesh was found inside the selected PE node.";
        return false;
    }
    if (meshes.size() != 1) {
        char text[256];
        std::snprintf(text, sizeof(text), "Selected PE node contains %llu TriMeshes; this test version requires exactly one.", static_cast<unsigned long long>(meshes.size()));
        result = text;
        return false;
    }

    DirectMeshBackup target;
    if (!captureDirectMesh(meshes[0], target, error)) {
        result = "Cannot read target TriMesh: " + error;
        return false;
    }
    if (!validateDirectTopology(candidate, target, error)) {
        result = "Direct bind rejected safely: " + error;
        return false;
    }

    char text[512];
    std::snprintf(
        text,
        sizeof(text),
        "Topology matches. TriMesh=%lld cacheVertices=%d PEVertices=%d triangles=%d UV=%s matchedFrame=%d space=%s",
        static_cast<long long>(target.key),
        candidate.pcount,
        target.pcount,
        target.faceCount,
        target.texCoord.empty() ? "no" : "preserved",
        target.matchedCacheFrame,
        target.cacheUsesFixedAffine ? "fixed-affine" :
            (target.cacheUsesSceneSpace ? "scene-to-local" : "direct"));
    result = text;
    if (!bind) {
        return true;
    }

    restoreDirectBoundMesh(false);
    stopVertexCacheTimer();
    g_cache = candidate;
    g_cacheFilePath = path;
    g_cacheFrame = target.matchedCacheFrame;
    g_directMesh = target;
    g_directMeshBound = true;
    g_cacheAutoRestore = false;
    g_cacheWasPlaying = false;
    g_cachePlaybackEnabled = false;
    if (!applyCacheFrame(target.matchedCacheFrame, false)) {
        restoreDirectBoundMesh(true);
        result = "Topology matched, but applying the bind frame failed.";
        return false;
    }
    if (g_cache.frames.size() > 1) {
        PEVC_Play();
    }
    result += "\nDirect deformation started; PE UV/material data remains on the original model.";
    return true;
}

static bool prepareSelectedDirectBind(FX_STR filePath, bool bind, std::string& result)
{
    const FX_KEY selectedKey = FxGetFirstSelectKey();
    if (selectedKey == INVALID_KEY || selectedKey == 0) {
        result = "Select one PE model node first.";
        return false;
    }
    return prepareDirectBindToKey(static_cast<VS_KEY>(selectedKey), filePath, bind, result);
}

static std::string trimLineEnd(const std::string& value)
{
    size_t end = value.size();
    while (end > 0 && (value[end - 1] == '\r' || value[end - 1] == '\n')) --end;
    return value.substr(0, end);
}

static std::string utf8ToAnsi(const std::string& value)
{
    if (value.empty()) return value;
    const int wideLength = MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, NULL, 0);
    if (wideLength <= 0) return value;
    std::vector<wchar_t> wide(static_cast<size_t>(wideLength));
    MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, wide.data(), wideLength);
    const int ansiLength = WideCharToMultiByte(CP_ACP, 0, wide.data(), -1, NULL, 0, NULL, NULL);
    if (ansiLength <= 0) return value;
    std::vector<char> ansi(static_cast<size_t>(ansiLength));
    WideCharToMultiByte(CP_ACP, 0, wide.data(), -1, ansi.data(), ansiLength, NULL, NULL);
    return std::string(ansi.data());
}

static bool loadBatchManifest(const std::string& path, std::vector<BatchDirectBinding>& items, int& fps, std::string& error)
{
    std::ifstream in(path.c_str(), std::ios::binary);
    if (!in) {
        error = "cannot open batch manifest: " + path;
        return false;
    }
    const std::string manifestDirectory = getDirectoryName(path);
    std::string line;
    if (!std::getline(in, line) || trimLineEnd(line) != "PEVCBATCH 1") {
        error = "invalid PEVCBATCH header";
        return false;
    }
    fps = 12;
    int expectedCount = -1;
    items.clear();
    while (std::getline(in, line)) {
        line = trimLineEnd(line);
        if (line.rfind("fps ", 0) == 0) {
            fps = std::atoi(line.substr(4).c_str());
        } else if (line.rfind("count ", 0) == 0) {
            expectedCount = std::atoi(line.substr(6).c_str());
        } else if (line.rfind("item\t", 0) == 0) {
            const size_t secondTab = line.find('\t', 5);
            if (secondTab == std::string::npos) {
                error = "invalid item in PEVCBATCH manifest";
                return false;
            }
            BatchDirectBinding item;
            item.objectName = utf8ToAnsi(line.substr(5, secondTab - 5));
            item.cachePath = resolveRelativePath(utf8ToAnsi(line.substr(secondTab + 1)), manifestDirectory);
            if (item.objectName.empty() || item.cachePath.empty()) {
                error = "empty object name or cache path in PEVCBATCH manifest";
                return false;
            }
            items.push_back(item);
        }
    }
    if (items.empty() || (expectedCount >= 0 && expectedCount != static_cast<int>(items.size()))) {
        error = "PEVCBATCH item count does not match";
        return false;
    }
    if (fps <= 0) fps = 12;
    return true;
}

static bool meshHasNamedAncestor(VS_KEY meshKey, VS_KEY rootKey, const std::string& objectName)
{
    VS_KEY key = meshKey;
    for (int depth = 0; depth < 64 && key != INVALID_KEY && key != 0; ++depth) {
        char name[1024] = {0};
        VsShowFieldName(key, name);
        if (_stricmp(name, objectName.c_str()) == 0) return true;
        if (key == rootKey) break;
        VS_KEY owner = INVALID_KEY;
        VsShowOwner(key, owner);
        if (owner == key) break;
        key = owner;
    }
    return false;
}

static bool findBatchMeshByName(
    const std::string& rootPath,
    const std::set<VS_KEY>& usedMeshes,
    BatchDirectBinding& binding,
    std::vector<BatchDirectBinding>& splitBindings,
    std::string& error)
{
    VS_KEY rootKey = static_cast<VS_KEY>(FxMVFieldExist(rootPath.c_str()));
    if (rootKey == INVALID_KEY || rootKey == 0) {
        rootKey = VsFieldExists(rootPath.c_str());
    }
    if (rootKey == INVALID_KEY || rootKey == 0) {
        error = "batch root does not exist: " + rootPath;
        return false;
    }

    std::vector<VS_KEY> candidates;
    const VS_KEY namedRoot = VsSearchField(rootPath.c_str(), binding.objectName.c_str(), FALSE);
    if (namedRoot != INVALID_KEY && namedRoot != 0) {
        collectTriMeshesUnderKey(namedRoot, candidates);
    }

    // A PE .vis import can wrap the original mesh in one or more nodes after a cut.
    // Fall back to the complete scene and match the object name on the owner chain.
    if (candidates.empty()) {
        std::vector<VS_KEY> sceneMeshes;
        collectTriMeshesUnderKey(rootKey, sceneMeshes);
        for (size_t i = 0; i < sceneMeshes.size(); ++i) {
            if (meshHasNamedAncestor(sceneMeshes[i], rootKey, binding.objectName)) {
                candidates.push_back(sceneMeshes[i]);
            }
        }
    }
    if (candidates.empty()) {
        error = "no TriMesh found for PE object '" + binding.objectName + "' under " + rootPath;
        return false;
    }
    std::vector<DirectMeshBackup> matches;
    for (size_t i = 0; i < candidates.size(); ++i) {
        const VS_KEY key = candidates[i];
        if (usedMeshes.find(key) != usedMeshes.end()) continue;
        DirectMeshBackup mesh;
        std::string candidateError;
        bool reusedBackup = false;
        for (size_t previousIndex = 0; previousIndex < g_batchBindings.size(); ++previousIndex) {
            if (g_batchBindings[previousIndex].mesh.key == key) {
                mesh = g_batchBindings[previousIndex].mesh;
                reusedBackup = true;
                break;
            }
        }
        if (!reusedBackup && !captureDirectMesh(key, mesh, candidateError)) {
            continue;
        }
        const bool compatibleCounts =
            mesh.faceCount == binding.cache.faceCount &&
            (mesh.pcount == binding.cache.pcount || mesh.pcount == binding.cache.faceCount * 3);
        if (!compatibleCounts) continue;
        if (validateDirectTopology(binding.cache, mesh, candidateError, false, true)) {
            matches.push_back(mesh);
        }
    }
    if (matches.size() == 1) {
        binding.mesh = matches[0];
        char nodePath[4096] = {0};
        VsShowFieldPathName(namedRoot, nodePath);
        binding.nodePath = nodePath[0] ? nodePath : binding.objectName;
        return true;
    }

    // PE may split one logical object into several expanded TriMeshes when
    // the 16-bit index limit is reached. Match contiguous face ranges from
    // the single cache against those internal parts.
    std::vector<DirectMeshBackup> parts;
    int totalFaces = 0;
    for (size_t i = 0; i < candidates.size(); ++i) {
        const VS_KEY key = candidates[i];
        if (usedMeshes.find(key) != usedMeshes.end()) continue;
        DirectMeshBackup mesh;
        std::string candidateError;
        bool reusedBackup = false;
        for (size_t previousIndex = 0; previousIndex < g_batchBindings.size(); ++previousIndex) {
            if (g_batchBindings[previousIndex].mesh.key == key) {
                mesh = g_batchBindings[previousIndex].mesh;
                reusedBackup = true;
                break;
            }
        }
        if (!reusedBackup && !captureDirectMesh(key, mesh, candidateError)) continue;
        if (mesh.faceCount <= 0 || mesh.pcount != mesh.faceCount * 3) continue;
        parts.push_back(mesh);
        totalFaces += mesh.faceCount;
    }
    if (parts.size() > 1 && totalFaces == binding.cache.faceCount) {
        std::vector<size_t> order(parts.size());
        for (size_t i = 0; i < order.size(); ++i) order[i] = i;
        const int attempts = parts.size() == 2 ? 2 : 1;
        for (int attempt = 0; attempt < attempts; ++attempt) {
            if (attempt == 1) std::swap(order[0], order[1]);
            size_t faceStart = 0;
            std::vector<BatchDirectBinding> generated;
            for (size_t i = 0; i < order.size(); ++i) {
                BatchDirectBinding partBinding = binding;
                const DirectMeshBackup& partMesh = parts[order[i]];
                const int partFaces = partMesh.faceCount;
                VertexCache partCache = binding.cache;
                partCache.faceCount = partFaces;
                partCache.faces.assign(
                    binding.cache.faces.begin() + faceStart * 3,
                    binding.cache.faces.begin() + (faceStart + partFaces) * 3);
                if (binding.cache.faceMaterials.size() >= faceStart + partFaces) {
                    partCache.faceMaterials.assign(
                        binding.cache.faceMaterials.begin() + faceStart,
                        binding.cache.faceMaterials.begin() + faceStart + partFaces);
                }
                partBinding.cache = partCache;
                partBinding.mesh = partMesh;
                char nodePath[4096] = {0};
                VsShowFieldPathName(namedRoot, nodePath);
                partBinding.nodePath = nodePath[0] ? nodePath : binding.objectName;
                std::string partError;
                if (!validateDirectTopology(partBinding.cache, partBinding.mesh, partError, false, true)) {
                    generated.clear();
                    break;
                }
                generated.push_back(partBinding);
                faceStart += static_cast<size_t>(partFaces);
            }
            if (generated.size() == parts.size()) {
                splitBindings.swap(generated);
                return true;
            }
        }
    }
    {
        char text[512];
        std::snprintf(
            text,
            sizeof(text),
            "batch object '%s' matched %llu PE meshes%s",
            binding.objectName.c_str(),
            static_cast<unsigned long long>(matches.size()),
            "");
        error = text;
        return false;
    }
}

static void transformRigidVector(const float matrix[12], const float* vector, float* transformed)
{
    // Strip scale/shear from the fitted affine transform. Different animation
    // poses must contribute only a rigid axis conversion, otherwise the fit
    // can stretch the target mesh when the bind poses differ.
    float x[3] = {matrix[0], matrix[1], matrix[2]};
    float y[3] = {matrix[4], matrix[5], matrix[6]};
    const float lx = sqrtf(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
    if (lx > 1e-6f) { x[0] /= lx; x[1] /= lx; x[2] /= lx; }
    const float dot = x[0] * y[0] + x[1] * y[1] + x[2] * y[2];
    y[0] -= dot * x[0]; y[1] -= dot * x[1]; y[2] -= dot * x[2];
    const float ly = sqrtf(y[0] * y[0] + y[1] * y[1] + y[2] * y[2]);
    if (ly > 1e-6f) { y[0] /= ly; y[1] /= ly; y[2] /= ly; }
    const float z[3] = {
        x[1] * y[2] - x[2] * y[1],
        x[2] * y[0] - x[0] * y[2],
        x[0] * y[1] - x[1] * y[0]
    };
    transformed[0] = x[0] * vector[0] + x[1] * vector[1] + x[2] * vector[2];
    transformed[1] = y[0] * vector[0] + y[1] * vector[1] + y[2] * vector[2];
    transformed[2] = z[0] * vector[0] + z[1] * vector[1] + z[2] * vector[2];
}

static void makeRigidTransform(const float affine[12], float rigid[12])
{
    static const int permutations[6][3] = {
        {0, 1, 2}, {0, 2, 1}, {1, 0, 2},
        {1, 2, 0}, {2, 0, 1}, {2, 1, 0}
    };
    int best = 0;
    float bestScore = -1.0f;
    for (int p = 0; p < 6; ++p) {
        float score = 0.0f;
        for (int row = 0; row < 3; ++row) {
            score += fabsf(affine[row * 4 + permutations[p][row]]);
        }
        if (score > bestScore) { bestScore = score; best = p; }
    }
    memset(rigid, 0, sizeof(float) * 12);
    for (int row = 0; row < 3; ++row) {
        const int column = permutations[best][row];
        rigid[row * 4 + column] = affine[row * 4 + column] < 0.0f ? -1.0f : 1.0f;
    }
    rigid[3] = affine[3];
    rigid[7] = affine[7];
    rigid[11] = affine[11];
}

static void computeVertexNormals(const VertexCache& cache, const std::vector<float>& points, std::vector<float>& normals)
{
    normals.assign(cache.pcount * 3, 0.0f);
    for (int f = 0; f < cache.faceCount; ++f) {
        const unsigned int ia = cache.faces[f * 3 + 0];
        const unsigned int ib = cache.faces[f * 3 + 1];
        const unsigned int ic = cache.faces[f * 3 + 2];
        if (ia >= static_cast<unsigned int>(cache.pcount) || ib >= static_cast<unsigned int>(cache.pcount) || ic >= static_cast<unsigned int>(cache.pcount)) {
            continue;
        }
        const float* a = &points[ia * 3];
        const float* b = &points[ib * 3];
        const float* c = &points[ic * 3];
        const float ux = b[0] - a[0], uy = b[1] - a[1], uz = b[2] - a[2];
        const float vx = c[0] - a[0], vy = c[1] - a[1], vz = c[2] - a[2];
        const float nx = uy * vz - uz * vy;
        const float ny = uz * vx - ux * vz;
        const float nz = ux * vy - uy * vx;
        const unsigned int ids[3] = {ia, ib, ic};
        for (int j = 0; j < 3; ++j) {
            normals[ids[j] * 3 + 0] += nx;
            normals[ids[j] * 3 + 1] += ny;
            normals[ids[j] * 3 + 2] += nz;
        }
    }
    for (int i = 0; i < cache.pcount; ++i) {
        float* n = &normals[i * 3];
        const float len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (len > 1e-6f) {
            n[0] /= len;
            n[1] /= len;
            n[2] /= len;
        } else {
            n[0] = 0.0f;
            n[1] = 1.0f;
            n[2] = 0.0f;
        }
    }
}

static bool sampleCachePoints(
    const VertexCache& cache,
    double framePosition,
    bool loop,
    std::vector<float>& points)
{
    const int frameCount = static_cast<int>(cache.frames.size());
    if (frameCount <= 0) return false;
    if (frameCount == 1) {
        points = cache.frames[0];
        return true;
    }

    if (loop) {
        framePosition = fmod(framePosition, static_cast<double>(frameCount));
        if (framePosition < 0.0) framePosition += frameCount;
    } else {
        if (framePosition < 0.0) framePosition = 0.0;
        if (framePosition > frameCount - 1.0) framePosition = frameCount - 1.0;
    }

    const int frame0 = static_cast<int>(floor(framePosition));
    const int nextFrame = frame0 + 1 < frameCount ? frame0 + 1 : frameCount - 1;
    const int frame1 = loop ? (frame0 + 1) % frameCount : nextFrame;
    const float blend = static_cast<float>(framePosition - frame0);
    const std::vector<float>& points0 = cache.frames[frame0];
    const std::vector<float>& points1 = cache.frames[frame1];
    if (points0.size() != points1.size()) return false;

    points.resize(points0.size());
    for (size_t i = 0; i < points.size(); ++i) {
        points[i] = points0[i] + (points1[i] - points0[i]) * blend;
    }
    return true;
}

static bool applyDirectCacheSample(
    const VertexCache& cache,
    DirectMeshBackup& mesh,
    double framePosition,
    bool loop)
{
    if (cache.frames.empty() || mesh.key == INVALID_KEY || mesh.key == 0 ||
        mesh.faceCount != cache.faceCount ||
        mesh.pcount <= 0 || mesh.faceCount <= 0 ||
        mesh.points.size() != static_cast<size_t>(mesh.pcount) * 3 ||
        mesh.faces.size() != static_cast<size_t>(mesh.faceCount) * 3 ||
        mesh.cacheVertexForTarget.size() != static_cast<size_t>(mesh.pcount) ||
        (!mesh.texCoord.empty() &&
            mesh.texCoord.size() != static_cast<size_t>(mesh.pcount) * 2 * mesh.pathCount) ||
        (!mesh.colors.empty() &&
            (mesh.colorComp <= 0 ||
                mesh.colors.size() != static_cast<size_t>(mesh.pcount) * mesh.colorComp))) {
        return false;
    }
    std::vector<float> points;
    if (!sampleCachePoints(cache, framePosition, loop, points)) return false;
    std::vector<float> normals;
    computeVertexNormals(cache, points, normals);
    // Ownership transfers to the replacement backend on a successful submit.
    std::vector<float> targetPoints(static_cast<size_t>(mesh.pcount) * 3);
    std::vector<float> targetNormals(static_cast<size_t>(mesh.pcount) * 3);
    const int bindFrame = mesh.matchedCacheFrame >= 0 &&
        mesh.matchedCacheFrame < static_cast<int>(cache.frames.size())
        ? mesh.matchedCacheFrame : 0;
    const std::vector<float>& bindPoints = cache.frames[bindFrame];

    for (int targetIndex = 0; targetIndex < mesh.pcount; ++targetIndex) {
        const unsigned int sourceIndex = mesh.cacheVertexForTarget[targetIndex];
        if (sourceIndex >= static_cast<unsigned int>(cache.pcount)) {
            return false;
        }
        const float* sourcePoint = &points[sourceIndex * 3];
        const float* sourceNormal = &normals[sourceIndex * 3];
        const float* bindPoint = &bindPoints[sourceIndex * 3];
        float* targetPoint = &targetPoints[targetIndex * 3];
        float* targetNormal = &targetNormals[targetIndex * 3];
        if (mesh.cacheUsesAbsolutePoints) {
            if (mesh.cacheUsesFixedAffine) {
                transformAffinePoint(mesh.cacheToLocal, sourcePoint, targetPoint);
                transformAffineVector(mesh.cacheToLocal, sourceNormal, targetNormal);
            } else {
                targetPoint[0] = sourcePoint[0];
                targetPoint[1] = sourcePoint[1];
                targetPoint[2] = sourcePoint[2];
                targetNormal[0] = sourceNormal[0];
                targetNormal[1] = sourceNormal[1];
                targetNormal[2] = sourceNormal[2];
            }
        } else if (mesh.cacheUsesFixedAffine) {
            const float cacheDelta[3] = {
                sourcePoint[0] - bindPoint[0],
                sourcePoint[1] - bindPoint[1],
                sourcePoint[2] - bindPoint[2]
            };
            float localDelta[3] = {0.0f, 0.0f, 0.0f};
            transformAffineVector(mesh.cacheToLocal, cacheDelta, localDelta);
            targetPoint[0] = mesh.points[targetIndex * 3 + 0] + localDelta[0];
            targetPoint[1] = mesh.points[targetIndex * 3 + 1] + localDelta[1];
            targetPoint[2] = mesh.points[targetIndex * 3 + 2] + localDelta[2];
            transformAffineVector(mesh.cacheToLocal, sourceNormal, targetNormal);
        } else if (mesh.cacheUsesSceneSpace) {
            float currentLocal[3] = {0.0f, 0.0f, 0.0f};
            float bindLocal[3] = {0.0f, 0.0f, 0.0f};
            VsComputePosition(mesh.sceneKey, sourcePoint, mesh.coordinateKey, currentLocal);
            VsComputePosition(mesh.sceneKey, bindPoint, mesh.coordinateKey, bindLocal);
            targetPoint[0] = mesh.points[targetIndex * 3 + 0] + (currentLocal[0] - bindLocal[0]);
            targetPoint[1] = mesh.points[targetIndex * 3 + 1] + (currentLocal[1] - bindLocal[1]);
            targetPoint[2] = mesh.points[targetIndex * 3 + 2] + (currentLocal[2] - bindLocal[2]);
            VsComputeVector(mesh.sceneKey, sourceNormal, mesh.coordinateKey, targetNormal);
        } else {
            for (int component = 0; component < 3; ++component) {
                targetPoint[component] = mesh.points[targetIndex * 3 + component] +
                    (sourcePoint[component] - bindPoint[component]);
                targetNormal[component] = sourceNormal[component];
            }
        }

        const float normalLength = sqrtf(
            targetNormal[0] * targetNormal[0] +
            targetNormal[1] * targetNormal[1] +
            targetNormal[2] * targetNormal[2]);
        if (normalLength > 1e-6f) {
            targetNormal[0] /= normalLength;
            targetNormal[1] /= normalLength;
            targetNormal[2] /= normalLength;
        }
        for (int component = 0; component < 3; ++component) {
            if (!_finite(targetPoint[component]) || !_finite(targetNormal[component])) {
                return false;
            }
        }
    }

    for (size_t index = 0; index < mesh.faces.size(); ++index) {
        if (mesh.faces[index] >= static_cast<unsigned int>(mesh.pcount)) return false;
    }

    if (!mesh.submitDiagnosticsLogged) {
        unsigned int maxFaceIndex = 0;
        for (size_t index = 0; index < mesh.faces.size(); ++index) {
            if (mesh.faces[index] > maxFaceIndex) maxFaceIndex = mesh.faces[index];
        }
        char message[512] = {0};
        std::snprintf(
            message,
            sizeof(message),
            "PEVC submit buffers key=%lld points=%llu normals=%llu uvFloats=%llu colorComp=%d colorFloats=%llu faces=%llu maxFaceIndex=%u",
            static_cast<long long>(mesh.key),
            static_cast<unsigned long long>(targetPoints.size()),
            static_cast<unsigned long long>(targetNormals.size()),
            static_cast<unsigned long long>(mesh.texCoord.size()),
            mesh.colorComp,
            static_cast<unsigned long long>(mesh.colors.size()),
            static_cast<unsigned long long>(mesh.faces.size() / 3),
            maxFaceIndex);
        logLine(message);
        mesh.submitDiagnosticsLogged = true;
    }

    return submitReplacementMesh(mesh, targetPoints, targetNormals);
}

static bool applyDirectCacheFrame(const VertexCache& cache, DirectMeshBackup& mesh, int frameIndex)
{
    return applyDirectCacheSample(cache, mesh, static_cast<double>(frameIndex), true);
}

static bool applyCacheFrame(int frameIndex, bool allowCreate)
{
    if (g_cache.frames.empty() || g_cache.pcount <= 0 || g_cache.faceCount <= 0) {
        return false;
    }
    if (frameIndex < 0) {
        frameIndex = 0;
    }
    frameIndex %= static_cast<int>(g_cache.frames.size());
    const std::vector<float>& points = g_cache.frames[frameIndex];
    std::vector<float> normals;
    computeVertexNormals(g_cache, points, normals);
    const float* texCoord = g_cache.uvs.size() == static_cast<size_t>(g_cache.pcount * 2) ? g_cache.uvs.data() : NULL;

    if (g_directMeshBound) {
        if (!applyDirectCacheFrame(g_cache, g_directMesh, frameIndex)) return false;
        VsInvalidate();
        g_cacheMeshKey = g_directMesh.key;
        g_cacheFrame = frameIndex;
        return true;
    }

    if (g_cacheMeshKey == INVALID_KEY || g_cacheMeshKey == 0) {
        FX_KEY hostFieldKey = FxMVFieldExist(g_cacheHostField.c_str());
        if (hostFieldKey != INVALID_KEY && hostFieldKey != 0) {
            g_cacheHostKey = static_cast<VS_KEY>(hostFieldKey);
            VsOpenFieldByKey(g_cacheHostKey);
            g_cacheMeshKey = VsInsertTriMesh(
                g_cache.pcount,
                1,
                points.data(),
                normals.data(),
                texCoord,
                g_cache.colors.data(),
                4,
                g_cache.faceCount,
                g_cache.faces.data());
            VsCloseField();
        } else {
            if (!allowCreate) {
                return false;
            }
            g_cacheHostKey = VsOpenField(g_cacheHostField.c_str());
            g_cacheMeshKey = VsInsertTriMesh(
                g_cache.pcount,
                1,
                points.data(),
                normals.data(),
                texCoord,
                g_cache.colors.data(),
                4,
                g_cache.faceCount,
                g_cache.faces.data());
            VsCloseField();
        }
    } else {
        VsSetTriMeshData(
            g_cacheMeshKey,
            0,
            g_cache.pcount,
            1,
            points.data(),
            normals.data(),
            texCoord,
            g_cache.colors.data(),
            4,
            g_cache.faceCount,
            g_cache.faces.data());
    }
    syncCacheHostMatrixToFollowParent();
    VsInvalidate();
    g_cacheFrame = frameIndex;
    return true;
}

static void setCacheHostField(const char* fieldPath, bool clearHostBeforeInsert)
{
    stopVertexCacheTimer();
    if (restoreDirectBoundMesh(true)) {
        g_cacheMeshKey = INVALID_KEY;
        g_cacheHostKey = INVALID_KEY;
    }
    const char* usablePath = (fieldPath && fieldPath[0]) ? fieldPath : kDefaultCacheField;
    if (strcmp(usablePath, kDefaultCacheField) == 0) {
        const VS_KEY oldHostKey = findCacheHostField();
        if (oldHostKey != INVALID_KEY && oldHostKey != 0) {
            VsDeleteByKey(oldHostKey, TRUE);
            VsInvalidate();
        }
    } else if (clearHostBeforeInsert) {
        const FX_KEY exactHostKey = FxMVFieldExist(usablePath);
        if (exactHostKey != INVALID_KEY && exactHostKey != 0) {
            VsDeleteByKey(static_cast<VS_KEY>(exactHostKey), TRUE);
            VsInvalidate();
        }
    }
    if (g_cacheMeshKey != INVALID_KEY && g_cacheMeshKey != 0) {
        VsDeleteByKey(g_cacheMeshKey, TRUE);
        VsInvalidate();
    }
    g_cacheMeshKey = INVALID_KEY;
    g_cacheHostKey = INVALID_KEY;
    g_cacheFollowParentKey = INVALID_KEY;
    g_cacheHostField = usablePath;
    g_clearHostBeforeInsert = false;
}

static void CALLBACK cacheTimerProc(HWND, UINT, UINT_PTR, DWORD)
{
    if (!g_cachePlaybackEnabled || g_cache.frames.empty()) {
        return;
    }
    if (!applyCacheFrame((g_cacheFrame + 1) % static_cast<int>(g_cache.frames.size()), false)) {
        stopVertexCacheTimer();
        g_cachePlaybackEnabled = false;
        g_cacheWasPlaying = false;
        logLine("PEVC playback stopped because the scene cache node no longer exists.");
    }
}

static void stopBatchTimer()
{
    if (g_batchTimer != 0) {
        KillTimer(NULL, g_batchTimer);
        g_batchTimer = 0;
    }
    g_batchInteractionPaused = false;
}

static bool isPeInteractionActive()
{
    GUITHREADINFO info = {};
    info.cbSize = sizeof(info);
    const bool menuOrMoveActive =
        GetGUIThreadInfo(GetCurrentThreadId(), &info) &&
        (info.flags & (GUI_INMENUMODE | GUI_SYSTEMMENUMODE | GUI_POPUPMENUMODE | GUI_INMOVESIZE)) != 0;
    const bool mousePressed =
        (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0;
    return menuOrMoveActive || mousePressed;
}

// Debug playback may hide the editor model view and render into a separate
// engine window. Only accept a live, visible window belonging to this PE.
static bool batchHasLiveView(bool* usingRuntimeView = nullptr)
{
    if (usingRuntimeView) *usingRuntimeView = false;
    if (FxModelViewIsExist() == TRUE) return true;
    const HWND view = VsGetActiveWindow();
    DWORD process = 0;
    if (!view || !IsWindow(view) || !IsWindowVisible(view) ||
        !GetWindowThreadProcessId(view, &process) || process != GetCurrentProcessId()) return false;
    if (usingRuntimeView) *usingRuntimeView = true;
    return true;
}

static void discardRuntimeBindings()
{
    stopBatchTimer();
    if (batchHasLiveView()) releaseAllReplacementMeshes();
    else g_replacementMeshes.clear();
    if (g_batchPendingTimer != 0) {
        KillTimer(NULL, g_batchPendingTimer);
        g_batchPendingTimer = 0;
    }
    g_batchBindings.clear();
    g_batchPlaybackEnabled = false;
    g_batchFrame = 0;
    g_batchLastTick = 0;
    g_namedPlayAfterBind = false;
    g_batchPendingBind = false;
    g_batchPendingRootPath.clear();
    g_batchPendingManifestPath.clear();
    g_batchPendingTries = 0;

    resetVertexCacheRuntime(false);
    g_cachePendingBind = false;
    g_cachePendingDirectBind = false;
    g_cachePendingFieldPath.clear();
    g_cachePendingFilePath.clear();
    g_cachePendingTries = 0;
    g_directMesh = DirectMeshBackup();
    g_directMeshBound = false;
}

static void restoreBatchBindings(bool invalidateView)
{
    stopBatchTimer();
    const bool canRestoreMeshes = batchHasLiveView();
    if (canRestoreMeshes) {
        for (size_t i = 0; i < g_batchBindings.size(); ++i) {
            DirectMeshBackup& mesh = g_batchBindings[i].mesh;
            if (mesh.key == INVALID_KEY || mesh.key == 0) continue;
            releaseReplacementMesh(mesh.key);
        }
    }
    g_batchBindings.clear();
    g_batchPlaybackEnabled = false;
    g_batchFrame = 0;
    g_batchLastTick = 0;
    g_activeBatchRootPath.clear();
    g_activeBatchManifestPath.clear();
    if (invalidateView && canRestoreMeshes) VsInvalidate();
}

static void CALLBACK batchTimerProc(HWND, UINT, UINT_PTR, DWORD)
{
    static bool inTick = false;
    if (inTick) return;
    struct TickScope { bool& flag; TickScope(bool& f) : flag(f) { flag = true; }
        ~TickScope() { flag = false; } } tickScope(inTick);
    if (!g_batchPlaybackEnabled || g_batchBindings.empty()) return;
    if (!g_batchFirstTickLogged) {
        g_batchFirstTickLogged = true;
        logLine("PEVC batch playback timer delivered its first tick.");
    }
    bool usingRuntimeView = false;
    if (!batchHasLiveView(&usingRuntimeView)) {
        g_batchLastTick = 0;
        if (!g_batchViewUnavailableLogged) {
            g_batchViewUnavailableLogged = true;
            logLine("PEVC playback waiting for a visible editor or runtime rendering window.");
        }
        return;
    }
    g_batchViewUnavailableLogged = false;
    if (usingRuntimeView && !g_batchDebugViewLogged) {
        g_batchDebugViewLogged = true;
        logLine("PEVC batch playback using the active runtime rendering window.");
    }
    const ULONGLONG now = GetTickCount64();
    if (isPeInteractionActive()) {
        g_batchLastTick = now;
        if (!g_batchInteractionPaused) {
            g_batchInteractionPaused = true;
            logLine("PEVC frame submission paused while PE interaction/menu is active.");
        }
        return;
    }
    if (g_batchInteractionPaused) {
        g_batchInteractionPaused = false;
        g_batchLastTick = now;
        logLine("PEVC frame submission resumed after PE interaction/menu.");
        return;
    }
    if (g_batchLastTick == 0) {
        g_batchLastTick = now;
        return;
    }
    double elapsedSeconds = static_cast<double>(now - g_batchLastTick) / 1000.0;
    g_batchLastTick = now;
    if (elapsedSeconds > 0.25) elapsedSeconds = 0.25;

    bool ok = true;
    bool anyPlaying = false;
    for (size_t i = 0; i < g_batchBindings.size(); ++i) {
        BatchDirectBinding& binding = g_batchBindings[i];
        if (!binding.playing || binding.cache.frames.empty()) continue;
        anyPlaying = true;
        const double lastFrame = static_cast<double>(binding.cache.frames.size() - 1);
        binding.playhead += elapsedSeconds * binding.cache.fps * binding.speed;
        if (!binding.loop) {
            if (binding.speed >= 0.0 && binding.playhead >= lastFrame) {
                binding.playhead = lastFrame;
                binding.playing = false;
            } else if (binding.speed < 0.0 && binding.playhead <= 0.0) {
                binding.playhead = 0.0;
                binding.playing = false;
            }
        }
        const int submittedFrame = static_cast<int>(floor(binding.playhead));
        if (submittedFrame == binding.lastSubmittedFrame) continue;
        if (binding.submittedFrames < 3) {
            char message[512] = {0};
            std::snprintf(
                message,
                sizeof(message),
                "PEVC replacement frame submit begin mesh=%s frame=%d original=%lld",
                binding.objectName.c_str(),
                submittedFrame,
                static_cast<long long>(binding.mesh.key));
            logLine(message);
        }
        if (!applyDirectCacheSample(
                binding.cache,
                binding.mesh,
                static_cast<double>(submittedFrame),
                binding.loop)) {
            ok = false;
            break;
        }
        binding.lastSubmittedFrame = submittedFrame;
        ++binding.submittedFrames;
        if (binding.submittedFrames <= 3) {
            char message[512] = {0};
            std::snprintf(
                message,
                sizeof(message),
                "PEVC replacement frame submit end mesh=%s frame=%d original=%lld",
                binding.objectName.c_str(),
                submittedFrame,
                static_cast<long long>(binding.mesh.key));
            logLine(message);
        }
    }
    if (!ok) {
        stopBatchTimer();
        g_batchPlaybackEnabled = false;
        logLine("PEVC batch playback stopped because a target mesh is unavailable.");
        return;
    }
    if (!anyPlaying) {
        stopBatchTimer();
        g_batchPlaybackEnabled = false;
    }
    if (!g_batchBindings.empty()) {
        g_batchFrame = static_cast<int>(floor(g_batchBindings[0].playhead));
    }
    VsInvalidate();
}

static void CALLBACK cacheRestoreTimerProc(HWND, UINT, UINT_PTR, DWORD)
{
    stopRestoreTimer();
    if (!g_cacheAutoRestore) {
        return;
    }

    g_cacheMeshKey = INVALID_KEY;
    g_cacheHostKey = INVALID_KEY;
    setCacheHostField(kDefaultCacheField, false);

    const std::string path = g_cacheFilePath.empty() ? getDefaultCachePath() : g_cacheFilePath;
    std::string error;
    if (!loadCacheFile(path, g_cache, error)) {
        logLine("PEVC restore skipped: cache file is missing or invalid.");
        return;
    }

    const VS_KEY staleHostKey = findCacheHostField();
    if (staleHostKey != INVALID_KEY && staleHostKey != 0) {
        VsDeleteByKey(staleHostKey, TRUE);
        g_cacheMeshKey = INVALID_KEY;
        g_cacheHostKey = INVALID_KEY;
    }

    applyCacheFrame(g_cacheFrame, true);
    writeSceneCacheMarker();
    const bool shouldPlay = g_cacheDeferredPlayRequested;
    g_cacheDeferredPlayRequested = false;
    g_cachePlaybackEnabled = false;
    g_cacheWasPlaying = false;
    if (shouldPlay && g_cache.frames.size() > 1) {
        PEVC_Play();
        logLine("PEVC deferred project binding loaded and playback started.");
    } else {
        logLine("PEVC preloaded after PE scene/debug refresh. Call PEVC_Play to start playback.");
    }
}

static void stopVertexCacheTimer()
{
    if (g_cacheTimer != 0) {
        KillTimer(NULL, g_cacheTimer);
        g_cacheTimer = 0;
    }
}

static void stopRestoreTimer()
{
    if (g_cacheRestoreTimer != 0) {
        KillTimer(NULL, g_cacheRestoreTimer);
        g_cacheRestoreTimer = 0;
    }
}

static void CALLBACK pendingBindTimerProc(HWND, UINT, UINT_PTR, DWORD)
{
    stopRestoreTimer();
    if (g_cachePendingBind) {
        tryRunPendingVertexCacheBind();
    }
}

static void CALLBACK batchPendingTimerProc(HWND, UINT, UINT_PTR, DWORD)
{
    if (g_batchPendingTimer != 0) {
        KillTimer(NULL, g_batchPendingTimer);
        g_batchPendingTimer = 0;
    }
    if (g_batchPendingBind) tryRunPendingBatchBind();
}

static void scheduleCacheRestore(const char* reason)
{
    if (!loadCacheBinding()) {
        return;
    }
    stopVertexCacheTimer();
    stopRestoreTimer();
    g_cacheMeshKey = INVALID_KEY;
    g_cacheHostKey = INVALID_KEY;
    g_cacheRestoreTimer = SetTimer(NULL, 0, 700, cacheRestoreTimerProc);

    char msg[256];
    std::snprintf(msg, sizeof(msg), "PEVC scheduled auto-restore: %s", reason ? reason : "unknown");
    logLine(msg);
}

static FX_PTR PEVC_Stop()
{
    PEVC_StopBatch();
    stopVertexCacheTimer();
    g_cachePlaybackEnabled = false;
    g_cacheWasPlaying = false;
    if (g_directMeshBound) {
        restoreDirectBoundMesh(true);
        g_cacheMeshKey = INVALID_KEY;
        g_cacheHostKey = INVALID_KEY;
        logLine("PEVC direct deformation stopped and original PE mesh restored.");
        return 0;
    }
    writeSceneCacheMarker();
    if (g_cacheAutoRestore) {
        saveCacheBinding();
    }
    return 0;
}

static FX_PTR PEVC_LoadFile(FX_STR filePath)
{
    stopVertexCacheTimer();

    const std::string path = (filePath && filePath[0]) ? filePath : getDefaultCachePath();
    g_cacheFilePath = path;
    g_cacheAutoRestore = true;
    saveCacheBinding();
    std::string error;
    const bool loadedFromFile = loadCacheFile(path, g_cache, error);
    if (!loadedFromFile) {
        buildDemoCache(g_cache);
    }
    g_cacheFrame = 0;
    applyCacheFrame(0, true);
    writeSceneCacheMarker();

    char msg[512];
    std::snprintf(
        msg,
        sizeof(msg),
        "PEVC_LoadFile %s frames=%d pcount=%d faces=%d fps=%d path=%s",
        loadedFromFile ? "file" : "built-in-demo",
        static_cast<int>(g_cache.frames.size()),
        g_cache.pcount,
        g_cache.faceCount,
        g_cache.fps,
        path.c_str());
    logLine(msg);
    return static_cast<FX_PTR>(g_cacheMeshKey);
}

static FX_PTR PEVC_LoadDefault()
{
    return PEVC_LoadFile(NULL);
}

static FX_PTR PEVC_LoadFileAndPlay(FX_STR filePath)
{
    const FX_PTR key = PEVC_LoadFile(filePath);
    if (g_cache.frames.size() > 1) {
        PEVC_Play();
    }
    return key;
}

static FX_PTR PEVC_LoadFileAndPlayToSelectedChild(FX_STR filePath)
{
    const FX_KEY selectedKey = FxGetFirstSelectKey();
    if (selectedKey == INVALID_KEY || selectedKey == 0) {
        logLine("PEVC_LoadFileAndPlayToSelectedChild skipped: select a parent model node first.");
        return 0;
    }

    setCacheHostField(kDefaultCacheField, false);
    const FX_PTR key = PEVC_LoadFileAndPlay(filePath);
    if (key != 0) {
        g_cacheFollowParentKey = static_cast<VS_KEY>(selectedKey);
        syncCacheHostMatrixToFollowParent();
        VsInvalidate();
    }
    return key;
}

static FX_PTR PEVC_LoadFileAndPlayFollowSelected(FX_STR filePath)
{
    return PEVC_LoadFileAndPlayToSelectedChild(filePath);
}

static FX_PTR loadFileAndPlayAtPathNow(FX_STR fieldPath, FX_STR filePath)
{
    const std::string normalizedFieldPath = normalizeFieldPath(fieldPath);
    if (normalizedFieldPath.empty()) {
        logLine("PEVC_LoadFileAndPlayAtPath skipped: field path is empty.");
        return 0;
    }

    const FX_KEY parentKey = FxMVFieldExist(normalizedFieldPath.c_str());
    if (parentKey == INVALID_KEY || parentKey == 0) {
        char msg[1024];
        std::snprintf(msg, sizeof(msg), "PEVC_LoadFileAndPlayAtPath skipped: field does not exist: %s", normalizedFieldPath.c_str());
        logLine(msg);
        return 0;
    }

    setCacheHostField(kDefaultCacheField, false);
    const FX_PTR key = PEVC_LoadFileAndPlay(filePath);
    if (key != 0 && parentKey != INVALID_KEY && parentKey != 0) {
        g_cacheFollowParentKey = static_cast<VS_KEY>(parentKey);
        syncCacheHostMatrixToFollowParent();
        VsInvalidate();
    }
    FxMVUpdate(TRUE);

    char msg[1024];
    std::snprintf(
        msg,
        sizeof(msg),
        "PEVC_LoadFileAndPlayAtPath parent=%lld mesh=%lld field=%s file=%s",
        static_cast<long long>(g_cacheFollowParentKey),
        static_cast<long long>(g_cacheMeshKey),
        normalizedFieldPath.c_str(),
        filePath ? filePath : "");
    logLine(msg);
    return key;
}

static bool tryRunPendingVertexCacheBind()
{
    if (!g_cachePendingBind) {
        return false;
    }
    ++g_cachePendingTries;
    if (!g_cachePendingDirectBind && !FxModelViewIsExist()) {
        logLine("PEVC pending bind waits: model view does not exist yet.");
        if (g_cachePendingTries < 20 && g_cacheRestoreTimer == 0) {
            g_cacheRestoreTimer = SetTimer(NULL, 0, 700, pendingBindTimerProc);
        } else if (g_cachePendingTries >= 20) {
            logLine("PEVC pending bind stopped: debug script context has no model view.");
            g_cachePendingBind = false;
            g_cachePendingFieldPath.clear();
            g_cachePendingFilePath.clear();
            g_cachePendingTries = 0;
            g_cachePendingDirectBind = false;
        }
        return false;
    }

    FX_PTR key = 0;
    if (g_cachePendingDirectBind) {
        FX_KEY targetKey = FxMVFieldExist(g_cachePendingFieldPath.c_str());
        if (targetKey == INVALID_KEY || targetKey == 0) {
            targetKey = static_cast<FX_KEY>(VsFieldExists(g_cachePendingFieldPath.c_str()));
        }
        if (targetKey != INVALID_KEY && targetKey != 0) {
            std::string result;
            if (prepareDirectBindToKey(static_cast<VS_KEY>(targetKey), g_cachePendingFilePath.c_str(), true, result)) {
                key = static_cast<FX_PTR>(g_cacheMeshKey);
            }
            logLine(result.c_str());
        }
    } else {
        key = loadFileAndPlayAtPathNow(g_cachePendingFieldPath.c_str(), g_cachePendingFilePath.c_str());
    }
    if (key == 0) {
        logLine("PEVC pending bind waits: target field or cache node is not ready yet.");
        if (g_cachePendingTries < 20 && g_cacheRestoreTimer == 0) {
            g_cacheRestoreTimer = SetTimer(NULL, 0, 700, pendingBindTimerProc);
        } else if (g_cachePendingTries >= 20) {
            logLine("PEVC pending bind stopped: target field was not available.");
            g_cachePendingBind = false;
            g_cachePendingFieldPath.clear();
            g_cachePendingFilePath.clear();
            g_cachePendingTries = 0;
            g_cachePendingDirectBind = false;
        }
        return false;
    }

    g_cachePendingBind = false;
    g_cachePendingFieldPath.clear();
    g_cachePendingFilePath.clear();
    g_cachePendingTries = 0;
    g_cachePendingDirectBind = false;
    stopRestoreTimer();
    logLine("PEVC pending bind completed.");
    return true;
}

static void queuePendingVertexCacheBind(const char* fieldPath, const char* filePath, bool directBind = false)
{
    g_cachePendingFieldPath = fieldPath ? fieldPath : "";
    g_cachePendingFilePath = filePath ? filePath : "";
    g_cachePendingFieldPath = normalizeFieldPath(g_cachePendingFieldPath.c_str());
    g_cachePendingTries = 0;
    g_cachePendingDirectBind = directBind;
    g_cachePendingBind = !g_cachePendingFieldPath.empty();
    char msg[1024];
    std::snprintf(
        msg,
        sizeof(msg),
        "PEVC queued %s bind request for debug/view startup field=%s file=%s",
        directBind ? "direct-mesh" : "cache-node",
        g_cachePendingFieldPath.c_str(),
        g_cachePendingFilePath.c_str());
    logLine(msg);
}

static FX_PTR PEVC_LoadFileAndPlayAtPath(FX_STR fieldPath, FX_STR filePath)
{
    queuePendingVertexCacheBind(fieldPath, filePath, false);
    if (tryRunPendingVertexCacheBind()) {
        return static_cast<FX_PTR>(g_cacheMeshKey);
    }
    return 0;
}

static FX_PTR PEVC_LoadFileAndPlayAtPathPair(FX_STR pairText)
{
    if (!pairText || !pairText[0]) {
        logLine("PEVC_LoadFileAndPlayAtPathPair skipped: argument is empty.");
        return 0;
    }

    std::string text = pairText;
    const size_t split = text.find('|');
    if (split == std::string::npos) {
        logLine("PEVC_LoadFileAndPlayAtPathPair skipped: use fieldPath|filePath.");
        return 0;
    }

    const std::string fieldPath = text.substr(0, split);
    const std::string filePath = text.substr(split + 1);
    return PEVC_LoadFileAndPlayAtPath(fieldPath.c_str(), filePath.c_str());
}

static FX_PTR PEVC_BindFileToMeshAtPath(FX_STR fieldPath, FX_STR filePath)
{
    const std::string normalizedFieldPath = normalizeFieldPath(fieldPath);
    if (normalizedFieldPath.empty() || !filePath || !filePath[0]) {
        logLine("PEVC_BindFileToMeshAtPath skipped: field path and cache path are required.");
        return 0;
    }
    queuePendingVertexCacheBind(normalizedFieldPath.c_str(), filePath, true);
    if (tryRunPendingVertexCacheBind()) {
        return static_cast<FX_PTR>(g_cacheMeshKey);
    }
    return 1;
}

static FX_PTR PEVC_BindFileToMeshAtPathPair(FX_STR pairText)
{
    if (!pairText || !pairText[0]) {
        logLine("PEVC_BindFileToMeshAtPathPair skipped: argument is empty.");
        return 0;
    }
    const std::string text = pairText;
    const size_t split = text.find('|');
    if (split == std::string::npos) {
        logLine("PEVC_BindFileToMeshAtPathPair skipped: use fieldPath|filePath.");
        return 0;
    }
    const std::string fieldPath = text.substr(0, split);
    const std::string filePath = text.substr(split + 1);
    return PEVC_BindFileToMeshAtPath(fieldPath.c_str(), filePath.c_str());
}

static bool splitPairText(const char* pairText, std::string& left, std::string& right)
{
    if (!pairText || !pairText[0]) return false;
    const std::string text(pairText);
    const size_t split = text.find('|');
    if (split == std::string::npos) return false;
    left = text.substr(0, split);
    right = text.substr(split + 1);
    return !left.empty() && !right.empty();
}

static int findNodeBindingIndex(const std::string& selector)
{
    const std::string normalized = normalizeFieldPath(selector.c_str());
    for (size_t i = 0; i < g_batchBindings.size(); ++i) {
        const BatchDirectBinding& binding = g_batchBindings[i];
        if ((!normalized.empty() && _stricmp(binding.nodePath.c_str(), normalized.c_str()) == 0) ||
            _stricmp(binding.nodePath.c_str(), selector.c_str()) == 0 ||
            _stricmp(binding.objectName.c_str(), selector.c_str()) == 0) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

static void restoreOneNodeBinding(const BatchDirectBinding& binding)
{
    const DirectMeshBackup& mesh = binding.mesh;
    if (mesh.key == INVALID_KEY || mesh.key == 0) return;
    releaseReplacementMesh(mesh.key);
}

static bool anyNodeBindingPlaying()
{
    for (size_t i = 0; i < g_batchBindings.size(); ++i) {
        if (g_batchBindings[i].playing) return true;
    }
    return false;
}

static void ensureNodePlaybackTimer()
{
    if (!anyNodeBindingPlaying()) return;
    if (g_batchTimer == 0) {
        g_batchLastTick = GetTickCount64();
        g_batchFirstTickLogged = false;
        g_batchDebugViewLogged = false;
        g_batchViewUnavailableLogged = false;
        g_batchTimer = SetTimer(NULL, 0, 16, batchTimerProc);
        DWORD windowThread = GetWindowThreadProcessId(VsGetActiveWindow(), nullptr);
        char timerInfo[256];
        std::snprintf(timerInfo, sizeof(timerInfo),
            "PEVC batch playback timer %s: callerThread=%lu windowThread=%lu",
            g_batchTimer ? "created" : "failed", GetCurrentThreadId(), windowThread);
        logLine(timerInfo);
    }
    g_batchPlaybackEnabled = g_batchTimer != 0;
}

static FX_PTR bindNodeAtPathNow(
    const std::string& requestedNodePath,
    const std::string& requestedCachePath,
    bool autoPlay)
{
    const std::string nodePath = normalizeFieldPath(requestedNodePath.c_str());
    FX_KEY targetFxKey = FxMVFieldExist(nodePath.c_str());
    VS_KEY targetKey = static_cast<VS_KEY>(targetFxKey);
    if (targetFxKey == INVALID_KEY || targetFxKey == 0) {
        targetKey = VsFieldExists(nodePath.c_str());
    }
    if (targetKey == INVALID_KEY || targetKey == 0) {
        logLine(("PEVC node bind failed: node does not exist: " + nodePath).c_str());
        return 0;
    }

    std::vector<VS_KEY> meshes;
    collectTriMeshesUnderKey(targetKey, meshes);
    if (meshes.size() != 1) {
        char message[512];
        std::snprintf(
            message,
            sizeof(message),
            "PEVC node bind failed: node '%s' contains %llu TriMeshes; exactly one is required.",
            nodePath.c_str(),
            static_cast<unsigned long long>(meshes.size()));
        logLine(message);
        return 0;
    }

    for (size_t i = 0; i < g_batchBindings.size(); ++i) {
        if (g_batchBindings[i].mesh.key == meshes[0] &&
            _stricmp(g_batchBindings[i].nodePath.c_str(), nodePath.c_str()) != 0) {
            logLine("PEVC node bind failed: target TriMesh is already controlled by another node binding.");
            return 0;
        }
    }

    const std::string cachePath = resolveRelativePath(requestedCachePath, std::string());
    VertexCache cache;
    std::string error;
    if (!loadCacheFile(cachePath, cache, error)) {
        logLine(("PEVC node bind cache failed: " + error + " path=" + cachePath).c_str());
        return 0;
    }

    const int existing = findNodeBindingIndex(nodePath);
    DirectMeshBackup mesh;
    if (existing >= 0) {
        mesh = g_batchBindings[existing].mesh;
    } else if (!captureDirectMesh(meshes[0], mesh, error)) {
        logLine(("PEVC node bind target read failed: " + error + " node=" + nodePath).c_str());
        return 0;
    }
    if (!validateDirectTopology(cache, mesh, error, true)) {
        logLine(("PEVC node bind topology failed: " + error + " node=" + nodePath).c_str());
        return 0;
    }

    if (existing >= 0) {
        restoreOneNodeBinding(g_batchBindings[existing]);
        g_batchBindings.erase(g_batchBindings.begin() + existing);
    }
    if (g_directMeshBound) {
        stopVertexCacheTimer();
        restoreDirectBoundMesh(false);
        g_cacheMeshKey = INVALID_KEY;
        g_cacheHostKey = INVALID_KEY;
    }

    BatchDirectBinding binding;
    binding.objectName = getFileName(nodePath);
    binding.nodePath = nodePath;
    binding.cachePath = cachePath;
    binding.cache = cache;
    binding.mesh = mesh;
    binding.playhead = autoPlay ? 0.0 : static_cast<double>(cache.bindFrame);
    binding.speed = 1.0;
    binding.playing = autoPlay;
    binding.loop = true;
    g_batchBindings.push_back(binding);
    BatchDirectBinding& activeBinding = g_batchBindings.back();
    if (!applyDirectCacheSample(
            activeBinding.cache,
            activeBinding.mesh,
            activeBinding.playhead,
            activeBinding.loop)) {
        g_batchBindings.pop_back();
        logLine(("PEVC node bind failed while applying reference frame: " + nodePath).c_str());
        return 0;
    }
    if (autoPlay) ensureNodePlaybackTimer();
    VsInvalidate();

    char message[1024];
    std::snprintf(
        message,
        sizeof(message),
        "PEVC node bound node=%s cache=%s frames=%d bindFrame=%d space=%s autoplay=%d",
        nodePath.c_str(),
        cachePath.c_str(),
        static_cast<int>(cache.frames.size()),
        cache.bindFrame,
        cache.space.c_str(),
        autoPlay ? 1 : 0);
    logLine(message);
    return static_cast<FX_PTR>(mesh.key);
}

static FX_PTR PEVC_BindNodePair(FX_STR pairText)
{
    std::string nodePath, cachePath;
    if (!splitPairText(pairText, nodePath, cachePath)) {
        logLine("PEVC_BindNodePair expects nodePath|cachePath.");
        return 0;
    }
    return bindNodeAtPathNow(nodePath, cachePath, false);
}

static FX_PTR PEVC_BindNode(FX_STR nodePath, FX_STR cachePath)
{
    if (!nodePath || !cachePath) return 0;
    return bindNodeAtPathNow(nodePath, cachePath, false);
}

static FX_PTR PEVC_BindNodeAndPlayPair(FX_STR pairText)
{
    std::string nodePath, cachePath;
    if (!splitPairText(pairText, nodePath, cachePath)) {
        logLine("PEVC_BindNodeAndPlayPair expects nodePath|cachePath.");
        return 0;
    }
    return bindNodeAtPathNow(nodePath, cachePath, true);
}

static FX_PTR PEVC_BindNodeAndPlay(FX_STR nodePath, FX_STR cachePath)
{
    if (!nodePath || !cachePath) return 0;
    return bindNodeAtPathNow(nodePath, cachePath, true);
}

static FX_PTR PEVC_PlayNode(FX_STR nodePath)
{
    const int index = findNodeBindingIndex(nodePath ? nodePath : "");
    if (index < 0) return 0;
    BatchDirectBinding& binding = g_batchBindings[index];
    if (!binding.loop && !binding.cache.frames.empty()) {
        const double lastFrame = static_cast<double>(binding.cache.frames.size() - 1);
        if (binding.speed >= 0.0 && binding.playhead >= lastFrame) binding.playhead = 0.0;
        if (binding.speed < 0.0 && binding.playhead <= 0.0) binding.playhead = lastFrame;
    }
    binding.playing = true;
    ensureNodePlaybackTimer();
    return 1;
}

static FX_PTR PEVC_PauseNode(FX_STR nodePath)
{
    const int index = findNodeBindingIndex(nodePath ? nodePath : "");
    if (index < 0) return 0;
    g_batchBindings[index].playing = false;
    if (!anyNodeBindingPlaying()) {
        stopBatchTimer();
        g_batchPlaybackEnabled = false;
    }
    return 1;
}

static FX_PTR PEVC_StopNode(FX_STR nodePath)
{
    const int index = findNodeBindingIndex(nodePath ? nodePath : "");
    if (index < 0) return 0;
    BatchDirectBinding& binding = g_batchBindings[index];
    binding.playing = false;
    binding.playhead = 0.0;
    const bool ok = applyDirectCacheSample(binding.cache, binding.mesh, 0.0, binding.loop);
    if (!anyNodeBindingPlaying()) {
        stopBatchTimer();
        g_batchPlaybackEnabled = false;
    }
    VsInvalidate();
    return ok ? 1 : 0;
}

static FX_PTR PEVC_UnloadNode(FX_STR nodePath)
{
    const int index = findNodeBindingIndex(nodePath ? nodePath : "");
    if (index < 0) return 0;
    restoreOneNodeBinding(g_batchBindings[index]);
    g_batchBindings.erase(g_batchBindings.begin() + index);
    if (!anyNodeBindingPlaying()) {
        stopBatchTimer();
        g_batchPlaybackEnabled = false;
    }
    VsInvalidate();
    return 1;
}

static FX_PTR PEVC_SetNodeFramePair(FX_STR pairText)
{
    std::string nodePath, value;
    if (!splitPairText(pairText, nodePath, value)) return 0;
    const int index = findNodeBindingIndex(nodePath);
    if (index < 0) return 0;
    BatchDirectBinding& binding = g_batchBindings[index];
    binding.playhead = strtod(value.c_str(), NULL);
    const bool ok = applyDirectCacheSample(binding.cache, binding.mesh, binding.playhead, binding.loop);
    VsInvalidate();
    return ok ? 1 : 0;
}

static FX_PTR PEVC_SetNodeSpeedPair(FX_STR pairText)
{
    std::string nodePath, value;
    if (!splitPairText(pairText, nodePath, value)) return 0;
    const int index = findNodeBindingIndex(nodePath);
    if (index < 0) return 0;
    g_batchBindings[index].speed = strtod(value.c_str(), NULL);
    return 1;
}

static FX_PTR PEVC_SetNodeLoopPair(FX_STR pairText)
{
    std::string nodePath, value;
    if (!splitPairText(pairText, nodePath, value)) return 0;
    const int index = findNodeBindingIndex(nodePath);
    if (index < 0) return 0;
    g_batchBindings[index].loop = atoi(value.c_str()) != 0;
    return 1;
}

static FX_PTR bindBatchAtRootNow(const std::string& rootPath, const std::string& manifestPath)
{
    const ULONGLONG bindStarted = GetTickCount64();
    const FX_KEY rootFxKey = FxMVFieldExist(rootPath.c_str());
    VS_KEY rootKey = static_cast<VS_KEY>(rootFxKey);
    if (rootFxKey == INVALID_KEY || rootFxKey == 0) {
        rootKey = VsFieldExists(rootPath.c_str());
    }
    if (rootKey == INVALID_KEY || rootKey == 0) {
        logLine(("PEVC batch root does not exist: " + rootPath).c_str());
        return 0;
    }

    const std::string resolvedManifestPath = resolveRelativePath(manifestPath, std::string());
    std::vector<BatchDirectBinding> bindings;
    int manifestFps = 12;
    std::string error;
    if (!loadBatchManifest(resolvedManifestPath, bindings, manifestFps, error)) {
        logLine(("PEVC batch manifest failed: " + error).c_str());
        return 0;
    }

    for (size_t i = 0; i < bindings.size(); ++i) {
        if (!loadCacheFile(bindings[i].cachePath, bindings[i].cache, error)) {
            logLine(("PEVC batch cache failed for " + bindings[i].objectName + ": " + error).c_str());
            return 0;
        }
    }

    const ULONGLONG matchStarted = GetTickCount64();
    std::set<VS_KEY> usedMeshes;
    const size_t manifestBindingCount = bindings.size();
    for (size_t i = 0; i < manifestBindingCount; ++i) {
        std::vector<BatchDirectBinding> splitBindings;
        if (!findBatchMeshByName(rootPath, usedMeshes, bindings[i], splitBindings, error)) {
            logLine(("PEVC batch mesh match failed: " + error).c_str());
            return 0;
        }
        if (!splitBindings.empty()) {
            char splitMessage[256] = {0};
            std::snprintf(splitMessage, sizeof(splitMessage),
                "PEVC batch object '%s' split across %llu PE TriMeshes",
                bindings[i].objectName.c_str(),
                static_cast<unsigned long long>(splitBindings.size()));
            logLine(splitMessage);
            bindings[i] = splitBindings[0];
            for (size_t part = 1; part < splitBindings.size(); ++part) {
                bindings.push_back(splitBindings[part]);
            }
            for (size_t part = 0; part < splitBindings.size(); ++part) {
                usedMeshes.insert(splitBindings[part].mesh.key);
            }
        } else {
            usedMeshes.insert(bindings[i].mesh.key);
        }
    }

    // All objects in one exported batch share a coordinate system. Reuse one
    // rigid transform for every object and every PE split part so separately
    // fitted body sections cannot rotate or translate away from each other.
    const DirectMeshBackup* sharedTransform = NULL;
    for (size_t i = 0; i < bindings.size(); ++i) {
        if (bindings[i].mesh.cacheUsesAbsolutePoints && bindings[i].mesh.cacheUsesFixedAffine) {
            sharedTransform = &bindings[i].mesh;
            break;
        }
    }
    if (sharedTransform) {
        float transform[12];
        memcpy(transform, sharedTransform->cacheToLocal, sizeof(transform));
        for (size_t i = 0; i < bindings.size(); ++i) {
            if (!bindings[i].mesh.cacheUsesAbsolutePoints) continue;
            bindings[i].mesh.cacheUsesFixedAffine = true;
            memcpy(bindings[i].mesh.cacheToLocal, transform, sizeof(transform));
        }
        logLine("PEVC batch uses one shared rigid transform for all meshes.");
    }

    char timing[256];
    std::snprintf(timing, sizeof(timing), "PEVC bind timing: readAndSetup=%llu ms match=%llu ms totalBeforeApply=%llu ms",
        matchStarted-bindStarted, GetTickCount64()-matchStarted, GetTickCount64()-bindStarted);
    logLine(timing);
    restoreBatchBindings(false);
    g_batchBindings.swap(bindings);
    g_batchFrame = 0;
    bool appliedAll = true;
    for (size_t i = 0; i < g_batchBindings.size(); ++i) {
        g_batchBindings[i].playhead = static_cast<double>(g_batchBindings[i].cache.bindFrame);
        g_batchBindings[i].speed = 1.0;
        g_batchBindings[i].playing = false;
        g_batchBindings[i].loop = true;
        g_batchBindings[i].lastSubmittedFrame =
            static_cast<int>(floor(g_batchBindings[i].playhead));
        g_batchBindings[i].submittedFrames = 0;
    }
    if (!appliedAll) {
        restoreBatchBindings(true);
        logLine("PEVC batch bind rejected before display: invalid or incompatible mesh data.");
        return 0;
    }
    VsInvalidate();
    g_batchLastTick = 0;
    g_batchPlaybackEnabled = false;
    g_activeBatchRootPath = rootPath;
    g_activeBatchManifestPath = resolvedManifestPath;
    char msg[1024];
    std::snprintf(
        msg,
        sizeof(msg),
        "PEVC batch bound and paused count=%llu root=%s manifest=%s fps=%d",
        static_cast<unsigned long long>(g_batchBindings.size()),
        rootPath.c_str(),
        resolvedManifestPath.c_str(),
        manifestFps);
    logLine(msg);
    return static_cast<FX_PTR>(g_batchBindings.size());
}

static bool tryRunPendingBatchBind()
{
    if (!g_batchPendingBind) return false;
    ++g_batchPendingTries;
    FX_KEY rootKey = FxMVFieldExist(g_batchPendingRootPath.c_str());
    if (rootKey == INVALID_KEY || rootKey == 0) {
        rootKey = static_cast<FX_KEY>(VsFieldExists(g_batchPendingRootPath.c_str()));
    }
    FX_PTR result = 0;
    if (rootKey != INVALID_KEY && rootKey != 0) {
        result = bindBatchAtRootNow(g_batchPendingRootPath, g_batchPendingManifestPath);
    }
    if (result != 0) {
        if (g_batchPendingTimer != 0) {
            KillTimer(NULL, g_batchPendingTimer);
            g_batchPendingTimer = 0;
        }
        if (g_namedPlayAfterBind) PEVC_PlayBatch(0);
        g_namedPlayAfterBind = false;
        g_batchPendingBind = false;
        g_batchPendingRootPath.clear();
        g_batchPendingManifestPath.clear();
        g_batchPendingTries = 0;
        return true;
    }
    if (g_batchPendingTries < 20) {
        if (g_batchPendingTimer == 0) {
            g_batchPendingTimer = SetTimer(NULL, 0, 700, batchPendingTimerProc);
        }
        return false;
    }
    logLine("PEVC batch bind stopped after 20 attempts: debug scene or target meshes are not ready.");
    g_namedPlayAfterBind = false;
    g_batchPendingBind = false;
    g_batchPendingRootPath.clear();
    g_batchPendingManifestPath.clear();
    g_batchPendingTries = 0;
    return false;
}

static FX_PTR PEVC_BindBatchAtRoot(FX_STR rootPath, FX_STR manifestPath)
{
    if (!rootPath || !rootPath[0] || !manifestPath || !manifestPath[0]) {
        logLine("PEVC_BindBatchAtRoot skipped: root path and manifest path are required.");
        return 0;
    }
    const std::string normalizedRoot = normalizeFieldPath(rootPath);
    const std::string resolvedManifest = resolveRelativePath(manifestPath, std::string());
    if (!g_batchBindings.empty() &&
        _stricmp(g_activeBatchRootPath.c_str(), normalizedRoot.c_str()) == 0 &&
        _stricmp(g_activeBatchManifestPath.c_str(), resolvedManifest.c_str()) == 0) {
        logLine("PEVC_BindBatchAtRoot skipped: the requested batch is already bound.");
        return static_cast<FX_PTR>(g_batchBindings.size());
    }
    if (g_batchPendingBind &&
        _stricmp(g_batchPendingRootPath.c_str(), normalizedRoot.c_str()) == 0 &&
        _stricmp(g_batchPendingManifestPath.c_str(), resolvedManifest.c_str()) == 0) {
        logLine("PEVC_BindBatchAtRoot skipped: the same batch bind request is already pending.");
        return 1;
    }
    g_namedPlayAfterBind = false;
    logLine("PEVC_BindBatchAtRoot request received.");
    if (g_batchPendingTimer != 0) {
        KillTimer(NULL, g_batchPendingTimer);
        g_batchPendingTimer = 0;
    }
    g_batchPendingRootPath = normalizedRoot;
    g_batchPendingManifestPath = resolvedManifest;
    g_batchPendingTries = 0;
    g_batchPendingBind = true;
    if (tryRunPendingBatchBind()) return static_cast<FX_PTR>(g_batchBindings.size());
    return g_batchPendingBind ? 1 : 0;
}

static FX_PTR PEVC_BindBatchFromSelected(FX_STR manifestPath)
{
    if (!manifestPath || !manifestPath[0]) {
        logLine("PEVC_BindBatchFromSelected skipped: manifest path is required.");
        return 0;
    }
    const FX_KEY selectedKey = FxGetFirstSelectKey();
    if (selectedKey == INVALID_KEY || selectedKey == 0) {
        logLine("PEVC_BindBatchFromSelected skipped: select the common parent node first.");
        return 0;
    }
    char selectedPath[4096] = {0};
    LPCTSTR wrapperPath = FxMVGetField(selectedKey);
    if (wrapperPath && wrapperPath[0]) {
        std::strncpy(selectedPath, wrapperPath, sizeof(selectedPath) - 1);
    }
    if (!selectedPath[0]) {
        VsShowFieldPathName(static_cast<VS_KEY>(selectedKey), selectedPath);
    }
    if (!selectedPath[0]) {
        logLine("PEVC_BindBatchFromSelected skipped: selected parent has no field path.");
        return 0;
    }
    logLine("PEVC_BindBatchFromSelected request received.");
    return PEVC_BindBatchAtRoot(selectedPath, manifestPath);
}

static FX_PTR PEVC_BindBatchFromSelectedDefault()
{
    char exePath[MAX_PATH] = {0};
    GetModuleFileNameA(NULL, exePath, MAX_PATH);
    std::string installPath(exePath);
    const size_t slash = installPath.find_last_of("\\/");
    if (slash == std::string::npos) {
        logLine("PEVC_BindBatchFromSelectedDefault skipped: PE install path is unavailable.");
        return 0;
    }
    installPath.resize(slash + 1);
    const std::string manifestPath = installPath + "Data\\pevc_batch.pevcbatch";
    return PEVC_BindBatchFromSelected(manifestPath.c_str());
}

static FX_PTR PEVC_BindBatchDefaultScene(FX_PTR)
{
    char exePath[MAX_PATH] = {0};
    GetModuleFileNameA(NULL, exePath, MAX_PATH);
    std::string installPath(exePath);
    const size_t slash = installPath.find_last_of("\\/");
    if (slash == std::string::npos) {
        logLine("PEVC_BindBatchDefaultScene skipped: PE install path is unavailable.");
        return 0;
    }
    installPath.resize(slash + 1);
    const std::string manifestPath = installPath + "Data\\pevc_batch.pevcbatch";
    logLine("PEVC_BindBatchDefaultScene request received.");
    return PEVC_BindBatchAtRoot("/scene", manifestPath.c_str());
}

static FX_PTR PEVC_BindBatchAtRootPair(FX_STR pairText)
{
    if (!pairText || !pairText[0]) {
        logLine("PEVC_BindBatchAtRootPair skipped: argument is empty.");
        return 0;
    }
    const std::string text = pairText;
    const size_t split = text.find('|');
    if (split == std::string::npos) {
        logLine("PEVC_BindBatchAtRootPair skipped: use rootPath|manifestPath.");
        return 0;
    }
    return PEVC_BindBatchAtRoot(text.substr(0, split).c_str(), text.substr(split + 1).c_str());
}

static FX_PTR PEVC_BindBatchProject(FX_STR manifestPath)
{
    if (!manifestPath || !manifestPath[0]) {
        logLine("PEVC_BindBatchProject skipped: manifest path is required.");
        return 0;
    }
    const std::string value = manifestPath;
    const size_t split = value.find('|');
    if (split != std::string::npos) {
        const std::string rootPath = value.substr(0, split);
        const std::string projectManifestPath = value.substr(split + 1);
        if (rootPath.empty() || projectManifestPath.empty()) {
            logLine("PEVC_BindBatchProject skipped: use rootPath|manifestPath.");
            return 0;
        }
        return PEVC_BindBatchAtRoot(rootPath.c_str(), projectManifestPath.c_str());
    }
    return PEVC_BindBatchAtRoot("/scene", manifestPath);
}

static FX_PTR PEVC_StopBatch(FX_PTR)
{
    if (g_batchPendingTimer != 0) {
        KillTimer(NULL, g_batchPendingTimer);
        g_batchPendingTimer = 0;
    }
    g_namedPlayAfterBind = false;
    g_batchPendingBind = false;
    g_batchPendingRootPath.clear();
    g_batchPendingManifestPath.clear();
    g_batchPendingTries = 0;
    restoreBatchBindings(true);
    logLine("PEVC batch stopped and original meshes restored.");
    return 0;
}

static FX_PTR PEVC_PlayBatch(FX_PTR)
{
    if (g_batchBindings.empty()) {
        // A script may request playback in the same tick as a deferred bind,
        // or PE may clear runtime state while keeping the active project paths.
        // Queue/rebuild the batch before reporting that nothing is bound.
        if (g_batchPendingBind) {
            g_namedPlayAfterBind = true;
            logLine("PEVC_PlayBatch queued until the pending batch bind completes.");
            return 1;
        }
        if (!g_activeBatchRootPath.empty() && !g_activeBatchManifestPath.empty()) {
            const FX_PTR rebound = bindBatchAtRootNow(
                g_activeBatchRootPath,
                g_activeBatchManifestPath);
            if (rebound != 0) {
                logLine("PEVC_PlayBatch restored the cleared batch binding.");
            }
        }
    }
    if (g_batchBindings.empty()) {
        logLine("PEVC_PlayBatch skipped: no batch cache is bound.");
        return 0;
    }
    for (size_t i = 0; i < g_batchBindings.size(); ++i) {
        BatchDirectBinding& binding = g_batchBindings[i];
        if (!binding.loop && !binding.cache.frames.empty()) {
            const double lastFrame = static_cast<double>(binding.cache.frames.size() - 1);
            if (binding.speed >= 0.0 && binding.playhead >= lastFrame) binding.playhead = 0.0;
            if (binding.speed < 0.0 && binding.playhead <= 0.0) binding.playhead = lastFrame;
        }
        binding.playing = true;
    }
    ensureNodePlaybackTimer();
    if (!g_batchPlaybackEnabled) return 0;
    logLine("PEVC batch playback resumed.");
    return static_cast<FX_PTR>(g_batchBindings.size());
}

static FX_PTR PEVC_PauseBatch(FX_PTR)
{
    g_namedPlayAfterBind = false;
    if (g_batchBindings.empty()) return 0;
    for (size_t i = 0; i < g_batchBindings.size(); ++i) {
        g_batchBindings[i].playing = false;
    }
    stopBatchTimer();
    g_batchPlaybackEnabled = false;
    logLine("PEVC batch playback paused.");
    return static_cast<FX_PTR>(g_batchBindings.size());
}

static FX_PTR PEVC_StopBatchPlayback(FX_PTR)
{
    g_namedPlayAfterBind = false;
    if (g_batchBindings.empty()) return 0;
    stopBatchTimer();
    g_batchPlaybackEnabled = false;
    bool ok = true;
    for (size_t i = 0; i < g_batchBindings.size(); ++i) {
        BatchDirectBinding& binding = g_batchBindings[i];
        binding.playing = false;
        binding.playhead = 0.0;
        if (!applyDirectCacheSample(binding.cache, binding.mesh, 0.0, binding.loop)) {
            ok = false;
        }
    }
    VsInvalidate();
    logLine(ok ? "PEVC batch playback stopped at frame 0." : "PEVC batch stop failed for one or more meshes.");
    return ok ? static_cast<FX_PTR>(g_batchBindings.size()) : 0;
}

static FX_PTR PEVC_UnloadBatch(FX_PTR)
{
    return PEVC_StopBatch(0);
}

static FX_PTR PEVC_LoadDefaultToPath(FX_STR fieldPath)
{
    setCacheHostField(fieldPath, true);
    return PEVC_LoadFile(NULL);
}

static FX_PTR PEVC_LoadDefaultToSelected()
{
    return PEVC_LoadFileAndPlayToSelectedChild(NULL);
}

static FX_PTR PEVC_SetFrame(FX_PTR frame)
{
    if (g_cache.frames.empty()) {
        PEVC_LoadDefault();
    }
    if (g_cache.frames.empty()) {
        return 0;
    }
    applyCacheFrame(static_cast<int>(frame), true);
    writeSceneCacheMarker();
    return static_cast<FX_PTR>(g_cacheMeshKey);
}

static FX_PTR PEVC_NextFrame()
{
    if (g_cache.frames.empty()) {
        PEVC_LoadDefault();
    } else {
        applyCacheFrame((g_cacheFrame + 1) % static_cast<int>(g_cache.frames.size()), true);
    }
    writeSceneCacheMarker();
    return static_cast<FX_PTR>(g_cacheMeshKey);
}

static FX_PTR PEVC_Play()
{
    if (g_cache.frames.empty()) {
        PEVC_LoadDefault();
    }
    if (g_cache.frames.empty()) {
        return 0;
    }
    if (g_cacheTimer == 0) {
        const UINT interval = static_cast<UINT>(1000 / (g_cache.fps > 0 ? g_cache.fps : 12));
        g_cacheTimer = SetTimer(NULL, 0, interval > 0 ? interval : 83, cacheTimerProc);
    }
    g_cachePlaybackEnabled = true;
    g_cacheWasPlaying = true;
    if (!g_directMeshBound) {
        g_cacheAutoRestore = true;
        writeSceneCacheMarker();
        saveCacheBinding();
    }
    return static_cast<FX_PTR>(g_cacheTimer);
}

static FX_PTR PEVC_PlayLoaded()
{
    if (g_cache.frames.empty()) {
        if (!loadCacheBinding()) {
            logLine("PEVC_PlayLoaded skipped: no vertex cache is preloaded and no project binding exists.");
            return 0;
        }
        const std::string path = g_cacheFilePath.empty() ? getDefaultCachePath() : g_cacheFilePath;
        setCacheHostField(kDefaultCacheField, false);
        std::string error;
        if (!loadCacheFile(path, g_cache, error)) {
            char msg[1024];
            std::snprintf(msg, sizeof(msg), "PEVC_PlayLoaded failed to load project binding cache: %s path=%s", error.c_str(), path.c_str());
            logLine(msg);
            return 0;
        }
        g_cacheFrame = 0;
        if (!applyCacheFrame(0, true)) {
            logLine("PEVC_PlayLoaded failed to create cache mesh in current view.");
            return 0;
        }
        logLine("PEVC_PlayLoaded loaded project binding cache on demand.");
    }
    return PEVC_Play();
}

static FX_PTR PEVC_PlayFile(FX_STR filePath)
{
    if (!filePath || !filePath[0]) {
        logLine("PEVC_PlayFile skipped: file path is empty.");
        return 0;
    }
    setCacheHostField(kDefaultCacheField, false);
    return PEVC_LoadFileAndPlay(filePath);
}

static FX_PTR PEVC_PlayProjectBinding()
{
    stopVertexCacheTimer();
    g_cache = VertexCache();
    g_cacheFrame = 0;
    g_cacheFilePath.clear();
    g_cacheAutoRestore = false;
    g_cacheWasPlaying = false;

    if (!loadCacheBinding()) {
        logLine("PEVC_PlayProjectBinding skipped: current project has no vertex-cache binding.");
        return 0;
    }

    const std::string path = g_cacheFilePath.empty() ? getDefaultCachePath() : g_cacheFilePath;
    char msg[1024];
    std::snprintf(msg, sizeof(msg), "PEVC_PlayProjectBinding loads current project cache: %s", path.c_str());
    logLine(msg);
    setCacheHostField(kDefaultCacheField, false);
    return PEVC_LoadFileAndPlay(path.c_str());
}

static FX_PTR PEVC_RequestPlayProjectBinding()
{
    if (!loadCacheBinding()) {
        logLine("PEVC_RequestPlayProjectBinding skipped: no project/global cache binding exists.");
        return 0;
    }
    stopVertexCacheTimer();
    stopRestoreTimer();
    g_cache = VertexCache();
    g_cacheFrame = 0;
    g_cacheMeshKey = INVALID_KEY;
    g_cacheHostKey = INVALID_KEY;
    g_cacheAutoRestore = true;
    g_cacheDeferredPlayRequested = true;
    char msg[1024];
    std::snprintf(msg, sizeof(msg), "PEVC deferred project binding requested: %s", g_cacheFilePath.c_str());
    logLine(msg);
    scheduleCacheRestore("deferred request direct");
    return 1;
}

static FX_PTR PEVC_StopLoaded()
{
    return PEVC_Stop();
}

static FX_PTR PEVC_FrameCount()
{
    return static_cast<FX_PTR>(g_cache.frames.size());
}

static FX_PTR PEVC_CurrentFrame()
{
    return static_cast<FX_PTR>(g_cacheFrame);
}

static FX_PTR PEVC_MeshKey()
{
    return static_cast<FX_PTR>(g_cacheMeshKey);
}

static FX_PTR PEVC_HostKey()
{
    return static_cast<FX_PTR>(g_cacheHostKey);
}

static FX_PTR PEVC_CheckSelectedDirectBind(FX_STR filePath)
{
    std::string result;
    const bool ok = prepareSelectedDirectBind(filePath, false, result);
    logLine(result.c_str());
    return ok ? 1 : 0;
}

static FX_PTR PEVC_BindFileToSelectedMesh(FX_STR filePath)
{
    std::string result;
    const bool ok = prepareSelectedDirectBind(filePath, true, result);
    logLine(result.c_str());
    return ok ? static_cast<FX_PTR>(g_cacheMeshKey) : 0;
}

static FX_PTR PEVC_RestoreDirectBoundMesh()
{
    stopVertexCacheTimer();
    g_cachePlaybackEnabled = false;
    g_cacheWasPlaying = false;
    const bool restored = restoreDirectBoundMesh(true);
    g_cacheMeshKey = INVALID_KEY;
    g_cacheHostKey = INVALID_KEY;
    return restored ? 1 : 0;
}

static FX_PTR cmdInsertTriMesh()
{
    FxSetActiveView(PVT_ModelView);

    const float target[3] = {0.0f, 1.0f, 0.0f};
    const float eye[3] = {0.0f, 9.0f, -10.0f};
    const float up[3] = {0.0f, 1.0f, 0.0f};
    VsSetCamera(eye, target, up);
    VsSetNearFar(0.1f, 100000.0f, NULL);

    float points[12];
    float normals[12];
    float colors[16];
    unsigned int faces[12];
    fillTriMesh(3.0f, points, normals, colors, faces);

    VsOpenField("/scene/model/PETrimeshProbe_TriMesh");
    g_triMeshKey = VsInsertTriMesh(4, 1, points, normals, NULL, colors, 4, 4, faces);
    VsCloseField();
    VsInvalidate();
    g_triMeshPhase = 0;

    char msg[256];
    std::snprintf(msg, sizeof(msg), "PETrimeshProbe InsertTriMesh key=%lld", static_cast<long long>(g_triMeshKey));
    logLine(msg);
    MessageBoxA(NULL, msg, "PETrimeshProbe", MB_OK | MB_ICONINFORMATION);
    return static_cast<FX_PTR>(g_triMeshKey);
}

static FX_PTR cmdUpdateTriMesh()
{
    if (g_triMeshKey == INVALID_KEY || g_triMeshKey == 0) {
        cmdInsertTriMesh();
    }

    g_triMeshPhase = 1 - g_triMeshPhase;
    const float lift = g_triMeshPhase ? 5.0f : 1.5f;

    float points[12];
    float normals[12];
    float colors[16];
    unsigned int faces[12];
    fillTriMesh(lift, points, normals, colors, faces);

    VsSetTriMeshData(g_triMeshKey, 0, 4, 1, points, normals, NULL, colors, 4, 4, faces);
    VsInvalidate();

    char msg[256];
    std::snprintf(msg, sizeof(msg), "PETrimeshProbe UpdateTriMesh key=%lld lift=%.1f", static_cast<long long>(g_triMeshKey), lift);
    logLine(msg);
    MessageBoxA(NULL, msg, "PETrimeshProbe", MB_OK | MB_ICONINFORMATION);
    return static_cast<FX_PTR>(g_triMeshKey);
}

static FX_PTR cmdLoadVertexCache()
{
    const std::string path = getDefaultCachePath();
    setCacheHostField(kDefaultCacheField, false);
    const FX_PTR key = PEVC_LoadFile(path.c_str());

    char msg[512];
    std::snprintf(
        msg,
        sizeof(msg),
        "PETrimeshProbe LoadVertexCache frames=%d pcount=%d faces=%d fps=%d path=%s host=%s",
        static_cast<int>(g_cache.frames.size()),
        g_cache.pcount,
        g_cache.faceCount,
        g_cache.fps,
        path.c_str(),
        g_cacheHostField.c_str());
    logLine(msg);
    MessageBoxA(NULL, msg, "PETrimeshProbe", MB_OK | MB_ICONINFORMATION);
    return key;
}

static FX_PTR cmdLoadVertexCacheToSelected()
{
    const FX_PTR key = PEVC_LoadDefaultToSelected();
    const char* fieldPath = g_cacheHostField.empty() ? "" : g_cacheHostField.c_str();

    char msg[512];
    std::snprintf(
        msg,
        sizeof(msg),
        "PETrimeshProbe LoadVertexCacheToSelected host=%lld mesh=%lld frames=%d pcount=%d faces=%d path=%s",
        static_cast<long long>(g_cacheHostKey),
        static_cast<long long>(g_cacheMeshKey),
        static_cast<int>(g_cache.frames.size()),
        g_cache.pcount,
        g_cache.faceCount,
        fieldPath);
    logLine(msg);
    MessageBoxA(NULL, msg, "PETrimeshProbe", MB_OK | MB_ICONINFORMATION);
    return key;
}

static bool selectCacheFile(char* filePath, DWORD filePathSize, bool saveDialog)
{
    if (!filePath || filePathSize == 0) {
        return false;
    }
    filePath[0] = 0;

    OPENFILENAMEA ofn;
    ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = FxGetMainAppHwnd();
    ofn.lpstrFilter = "PE Vertex Cache (*.pevc;*.pvcache)\0*.pevc;*.pvcache\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = filePath;
    ofn.nMaxFile = filePathSize;
    ofn.lpstrDefExt = "pevc";
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!saveDialog) {
        ofn.Flags |= OFN_FILEMUSTEXIST;
        return GetOpenFileNameA(&ofn) == TRUE;
    }

    std::string defaultName = "pe_vertex_cache.pevc";
    strncpy_s(filePath, filePathSize, defaultName.c_str(), _TRUNCATE);
    ofn.Flags |= OFN_OVERWRITEPROMPT;
    return GetSaveFileNameA(&ofn) == TRUE;
}

static bool selectBatchManifest(char* filePath, DWORD filePathSize)
{
    if (!filePath || filePathSize == 0) return false;
    filePath[0] = 0;
    const std::string initialDirectory = joinPath(getExecutableDirectory(), "Data");

    OPENFILENAMEA ofn;
    ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = FxGetMainAppHwnd();
    ofn.lpstrFilter = "PEVC Batch Manifest (*.pevcbatch)\0*.pevcbatch\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = filePath;
    ofn.nMaxFile = filePathSize;
    ofn.lpstrInitialDir = initialDirectory.c_str();
    ofn.lpstrDefExt = "pevcbatch";
    ofn.lpstrTitle = "Select PEVC Batch Manifest";
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    return GetOpenFileNameA(&ofn) == TRUE;
}

static FX_PTR cmdOpenVertexCacheFile()
{
    char filePath[MAX_PATH * 4] = {0};
    if (!selectCacheFile(filePath, static_cast<DWORD>(sizeof(filePath)), false)) {
        return 0;
    }

    setCacheHostField(kDefaultCacheField, false);
    const FX_PTR key = PEVC_LoadFileAndPlay(filePath);

    char msg[512];
    std::snprintf(
        msg,
        sizeof(msg),
        "PETrimeshProbe OpenVertexCacheFile mesh=%lld frames=%d fps=%d play=%d path=%s",
        static_cast<long long>(g_cacheMeshKey),
        static_cast<int>(g_cache.frames.size()),
        g_cache.fps,
        g_cacheWasPlaying ? 1 : 0,
        filePath);
    logLine(msg);
    MessageBoxA(NULL, msg, "PETrimeshProbe", MB_OK | MB_ICONINFORMATION);
    return key;
}

static FX_PTR cmdOpenVertexCacheFileToSelectedChild()
{
    const FX_KEY selectedKey = FxGetFirstSelectKey();
    if (selectedKey == INVALID_KEY || selectedKey == 0) {
        MessageBoxA(NULL, "Please select a parent model node first.", "PETrimeshProbe", MB_OK | MB_ICONWARNING);
        return 0;
    }

    char filePath[MAX_PATH * 4] = {0};
    if (!selectCacheFile(filePath, static_cast<DWORD>(sizeof(filePath)), false)) {
        return 0;
    }

    const FX_PTR key = PEVC_LoadFileAndPlayToSelectedChild(filePath);

    char msg[768];
    std::snprintf(
        msg,
        sizeof(msg),
        "PETrimeshProbe BindVertexCacheToSelectedNode parent=%lld mesh=%lld frames=%d fps=%d path=%s host=%s",
        static_cast<long long>(g_cacheFollowParentKey),
        static_cast<long long>(g_cacheMeshKey),
        static_cast<int>(g_cache.frames.size()),
        g_cache.fps,
        filePath,
        g_cacheHostField.c_str());
    logLine(msg);
    MessageBoxA(NULL, msg, "PETrimeshProbe", MB_OK | MB_ICONINFORMATION);
    return key;
}

static FX_PTR cmdCheckSelectedDirectBind()
{
    const FX_KEY selectedKey = FxGetFirstSelectKey();
    if (selectedKey == INVALID_KEY || selectedKey == 0) {
        MessageBoxA(NULL, "Select one PE model node first.", "PETrimeshProbe", MB_OK | MB_ICONWARNING);
        return 0;
    }

    char filePath[MAX_PATH * 4] = {0};
    if (!selectCacheFile(filePath, static_cast<DWORD>(sizeof(filePath)), false)) {
        return 0;
    }

    std::string result;
    const bool ok = prepareSelectedDirectBind(filePath, false, result);
    logLine(result.c_str());
    MessageBoxA(NULL, result.c_str(), "PE direct-deformation check", MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONWARNING));
    return ok ? 1 : 0;
}

static FX_PTR cmdBindFileToSelectedMesh()
{
    std::string nodePath;
    if (!getSelectedFieldPath(nodePath)) {
        MessageBoxA(NULL, "Select one PE model node first.", "PETrimeshProbe", MB_OK | MB_ICONWARNING);
        return 0;
    }

    char filePath[MAX_PATH * 4] = {0};
    if (!selectCacheFile(filePath, static_cast<DWORD>(sizeof(filePath)), false)) {
        return 0;
    }

    const FX_PTR result = bindNodeAtPathNow(nodePath, filePath, false);
    const char* message = result != 0
        ? "PEVC bound to the selected model. Use a play command to start animation."
        : "PEVC binding failed. Check the PETrimeshProbe log for details.";
    logLine(message);
    MessageBoxA(NULL, message, "PE point-cache animation", MB_OK | (result != 0 ? MB_ICONINFORMATION : MB_ICONWARNING));
    return result;
}

static FX_PTR cmdBindSelectedBatchManifest()
{
    char manifestPath[MAX_PATH * 4] = {0};
    if (!selectBatchManifest(manifestPath, static_cast<DWORD>(sizeof(manifestPath)))) {
        return 0;
    }
    logLine((std::string("PEVC selected batch manifest: ") + manifestPath).c_str());
    return PEVC_BindBatchAtRoot("/scene", manifestPath);
}

 #include "NamedProfiles.inl"

static FX_PTR PEVC_SelectAndBindBatch(FX_PTR)
{
    return cmdBindSelectedBatchManifest();
}

static FX_PTR cmdRestoreDirectBoundMesh()
{
    const FX_PTR restored = PEVC_RestoreDirectBoundMesh();
    MessageBoxA(
        NULL,
        restored ? "The original PE mesh was restored." : "No directly bound PE mesh is active.",
        "PE direct deformation",
        MB_OK | (restored ? MB_ICONINFORMATION : MB_ICONWARNING));
    return restored;
}

static FX_PTR cmdSaveVertexCacheFile()
{
    const std::string source = g_cacheFilePath.empty() ? getDefaultCachePath() : g_cacheFilePath;
    if (GetFileAttributesA(source.c_str()) == INVALID_FILE_ATTRIBUTES) {
        MessageBoxA(NULL, "No vertex-cache file is available to save.", "PETrimeshProbe", MB_OK | MB_ICONWARNING);
        return 0;
    }

    char filePath[MAX_PATH * 4] = {0};
    if (!selectCacheFile(filePath, static_cast<DWORD>(sizeof(filePath)), true)) {
        return 0;
    }

    if (!CopyFileA(source.c_str(), filePath, FALSE)) {
        char msg[512];
        std::snprintf(msg, sizeof(msg), "Failed to save vertex-cache file.\nFrom: %s\nTo: %s", source.c_str(), filePath);
        MessageBoxA(NULL, msg, "PETrimeshProbe", MB_OK | MB_ICONERROR);
        return 0;
    }

    g_cacheFilePath = filePath;
    g_cacheAutoRestore = true;
    saveCacheBinding();

    char msg[512];
    std::snprintf(msg, sizeof(msg), "Saved vertex-cache file:\n%s", filePath);
    logLine(msg);
    MessageBoxA(NULL, msg, "PETrimeshProbe", MB_OK | MB_ICONINFORMATION);
    return 1;
}

static FX_PTR cmdSaveVertexCacheToProject()
{
    if (getProjectDirectory().empty()) {
        MessageBoxA(NULL, "Please save or open a PE project/vis file first.", "PETrimeshProbe", MB_OK | MB_ICONWARNING);
        return 0;
    }
    if (g_cacheFilePath.empty() && g_cache.frames.empty()) {
        MessageBoxA(NULL, "No vertex-cache file is loaded.", "PETrimeshProbe", MB_OK | MB_ICONWARNING);
        return 0;
    }

    const bool ok = saveProjectCacheResource();
    if (ok) {
        g_cacheAutoRestore = true;
        saveCacheBinding();
    }

    char msg[512];
    std::snprintf(
        msg,
        sizeof(msg),
        "PETrimeshProbe SaveVertexCacheToProject ok=%d path=%s",
        ok ? 1 : 0,
        g_cacheFilePath.c_str());
    logLine(msg);
    MessageBoxA(NULL, msg, "PETrimeshProbe", MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONWARNING));
    return ok ? 1 : 0;
}

static FX_PTR cmdRestoreVertexCacheFromVis()
{
    stopRestoreTimer();
    stopVertexCacheTimer();

    if (!loadSceneCacheMarker()) {
        MessageBoxA(NULL, "No PEVCREF marker was found in the current VIS scene.", "PETrimeshProbe", MB_OK | MB_ICONWARNING);
        return 0;
    }

    const std::string path = g_cacheFilePath;
    if (path.empty()) {
        MessageBoxA(NULL, "The PEVCREF marker does not contain a cache file path.", "PETrimeshProbe", MB_OK | MB_ICONWARNING);
        return 0;
    }

    std::string error;
    if (!loadCacheFile(path, g_cache, error)) {
        char errMsg[512];
        std::snprintf(errMsg, sizeof(errMsg), "Failed to load vertex-cache file from VIS marker.\n%s\n%s", error.c_str(), path.c_str());
        MessageBoxA(NULL, errMsg, "PETrimeshProbe", MB_OK | MB_ICONERROR);
        return 0;
    }

    const int restoreFrame = g_cacheFrame;
    const bool shouldPlay = g_cacheWasPlaying || g_cache.frames.size() > 1;
    clearVertexCacheSceneNode();
    g_cacheFilePath = path;
    g_cacheHostField = kDefaultCacheField;
    g_cacheAutoRestore = false;
    g_cacheWasPlaying = shouldPlay;
    applyCacheFrame(restoreFrame, true);
    writeSceneCacheMarker();
    if (shouldPlay) {
        PEVC_Play();
    }

    char msg[512];
    std::snprintf(
        msg,
        sizeof(msg),
        "PETrimeshProbe RestoreVertexCacheFromVis frames=%d fps=%d play=%d path=%s",
        static_cast<int>(g_cache.frames.size()),
        g_cache.fps,
        g_cacheWasPlaying ? 1 : 0,
        path.c_str());
    logLine(msg);
    MessageBoxA(NULL, msg, "PETrimeshProbe", MB_OK | MB_ICONINFORMATION);
    return static_cast<FX_PTR>(g_cacheMeshKey);
}

static FX_PTR cmdNextVertexCacheFrame()
{
    const FX_PTR key = PEVC_NextFrame();

    char msg[256];
    std::snprintf(
        msg,
        sizeof(msg),
        "PETrimeshProbe NextVertexCacheFrame key=%lld frame=%d/%d",
        static_cast<long long>(g_cacheMeshKey),
        g_cacheFrame + 1,
        static_cast<int>(g_cache.frames.size()));
    logLine(msg);
    MessageBoxA(NULL, msg, "PETrimeshProbe", MB_OK | MB_ICONINFORMATION);
    return key;
}

static FX_PTR cmdPlayVertexCache()
{
    const FX_PTR timer = PEVC_Play();

    char msg[256];
    std::snprintf(
        msg,
        sizeof(msg),
        "PETrimeshProbe PlayVertexCache timer=%llu frames=%d fps=%d",
        static_cast<unsigned long long>(g_cacheTimer),
        static_cast<int>(g_cache.frames.size()),
        g_cache.fps);
    logLine(msg);
    MessageBoxA(NULL, msg, "PETrimeshProbe", MB_OK | MB_ICONINFORMATION);
    return timer;
}

static FX_PTR cmdStopVertexCache()
{
    PEVC_Stop();
    logLine("PETrimeshProbe StopVertexCache");
    MessageBoxA(NULL, "PETrimeshProbe StopVertexCache", "PETrimeshProbe", MB_OK | MB_ICONINFORMATION);
    return 0;
}

static FX_PTR cmdClearVertexCacheBinding()
{
    PEVC_Stop();
    clearCacheBinding();
    clearVertexCacheSceneNode();
    g_cacheAutoRestore = false;
    g_cacheFilePath.clear();
    logLine("PETrimeshProbe ClearVertexCacheBinding");
    MessageBoxA(NULL, "PE vertex-cache binding and scene node cleared.", "PETrimeshProbe", MB_OK | MB_ICONINFORMATION);
    return 0;
}

static FX_PTR cmdProbeBoxKey()
{
    const FX_KEY pathKey = FxMVGetKey(kBoxField);
    char msg[256];
    std::snprintf(
        msg,
        sizeof(msg),
        "PETrimeshProbe BoxKey cached=%lld path=%lld field=%s",
        static_cast<long long>(g_boxKey),
        static_cast<long long>(pathKey),
        kBoxField);
    logLine(msg);
    MessageBoxA(NULL, msg, "PETrimeshProbe", MB_OK | MB_ICONINFORMATION);
    return static_cast<FX_PTR>(pathKey);
}

static FX_PTR cmdSelectBox()
{
    const FX_KEY pathKey = FxMVGetKey(kBoxField);
    if (pathKey != 0 && pathKey != -1) {
        FxDeSelectAll();
        FxSelectKey(pathKey);
        FxUpdateKey(pathKey);
    }

    char msg[256];
    std::snprintf(msg, sizeof(msg), "PETrimeshProbe SelectBox path=%lld", static_cast<long long>(pathKey));
    logLine(msg);
    MessageBoxA(NULL, msg, "PETrimeshProbe", MB_OK | MB_ICONINFORMATION);
    return static_cast<FX_PTR>(pathKey);
}

static FX_PTR cmdMoveBox()
{
    if (g_boxKey == 0) {
        cmdCreateBox();
    }

    g_boxPhase = 1 - g_boxPhase;
    const float x = g_boxPhase ? 6000.0f : 0.0f;

    static float matrix[16];
    const float nextMatrix[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        x,    0.0f, 0.0f, 1.0f,
    };
    memcpy(matrix, nextMatrix, sizeof(matrix));

    CommunicationInfo info;
    ZeroMemory(&info, sizeof(info));
    info.lParam = g_boxKey;
    info.info = matrix;

    const LRESULT ok = FxCallMainProc(PEM_MODELVIEW_MODEL_FUNC, Model_SetMatrix, reinterpret_cast<LPARAM>(&info));
    char msg[256];
    std::snprintf(msg, sizeof(msg), "PETrimeshProbe MoveBox key=%lld ok=%lld x=%.1f", static_cast<long long>(g_boxKey), static_cast<long long>(ok), x);
    logLine(msg);
    return static_cast<FX_PTR>(g_boxKey);
}

static FX_PTR cmdClear()
{
    if (g_boxKey != 0) {
        FxMVDeleteKey(g_boxKey);
        g_boxKey = 0;
    }

    logLine("PETrimeshProbe Clear");
    FxMVUpdate(TRUE);
    return 0;
}

static void menuPing(FX_PTR)
{
    cmdPing();
}

static void menuCreateBox(FX_PTR)
{
    cmdCreateBox();
}

static void menuProbeView(FX_PTR)
{
    cmdProbeView();
}

static void menuMoveBox(FX_PTR)
{
    cmdMoveBox();
}

static void menuClear(FX_PTR)
{
    cmdClear();
}

static void menuProbeBoxKey(FX_PTR)
{
    cmdProbeBoxKey();
}

static void menuSelectBox(FX_PTR)
{
    cmdSelectBox();
}

static void menuCreateRootBigBox(FX_PTR)
{
    cmdCreateRootBigBox();
}

static void menuOfficial3DVisionScene(FX_PTR)
{
    cmdOfficial3DVisionScene();
}

static void menuInsertTriMesh(FX_PTR)
{
    cmdInsertTriMesh();
}

static void menuUpdateTriMesh(FX_PTR)
{
    cmdUpdateTriMesh();
}

static void menuLoadVertexCache(FX_PTR)
{
    cmdLoadVertexCache();
}

static void menuOpenVertexCacheFile(FX_PTR)
{
    cmdOpenVertexCacheFile();
}

static void menuOpenVertexCacheFileToSelectedChild(FX_PTR)
{
    cmdOpenVertexCacheFileToSelectedChild();
}

static void menuCheckSelectedDirectBind(FX_PTR)
{
    cmdCheckSelectedDirectBind();
}

static void menuBindFileToSelectedMesh(FX_PTR)
{
    cmdBindFileToSelectedMesh();
}

static void menuRestoreDirectBoundMesh(FX_PTR)
{
    cmdRestoreDirectBoundMesh();
}

static void menuSaveVertexCacheFile(FX_PTR)
{
    cmdSaveVertexCacheFile();
}

static void menuSaveVertexCacheToProject(FX_PTR)
{
    cmdSaveVertexCacheToProject();
}

static void menuRestoreVertexCacheFromVis(FX_PTR)
{
    cmdRestoreVertexCacheFromVis();
}

static void menuLoadVertexCacheToSelected(FX_PTR)
{
    cmdLoadVertexCacheToSelected();
}

static void menuNextVertexCacheFrame(FX_PTR)
{
    cmdNextVertexCacheFrame();
}

static void menuPlayVertexCache(FX_PTR)
{
    cmdPlayVertexCache();
}

static void menuStopVertexCache(FX_PTR)
{
    cmdStopVertexCache();
}

static void menuBindBatchDefault(FX_PTR)
{
    PEVC_BindBatchDefaultScene(0);
}

static void menuBindSelectedBatchManifest(FX_PTR)
{
    cmdBindSelectedBatchManifest();
}

static void menuStopAndRestore(FX_PTR)
{
    PEVC_UnloadBatch(0);
}

static void menuClearVertexCacheBinding(FX_PTR)
{
    cmdClearVertexCacheBinding();
}

LRESULT messageProc(UINT message, WPARAM wParam, LPARAM)
{
    if (message == PEM_PLUGIN_FUNC && wParam == PluginFunc_Destroy) {
        if (g_profileWindow) DestroyWindow(g_profileWindow);
        discardRuntimeBindings();
        g_boxKey = 0;
        g_triMeshKey = INVALID_KEY;
    } else if (message == PEM_PLUGIN_FUNC && wParam == PluginFunc_ViewInit) {
        if (g_batchPendingBind) tryRunPendingBatchBind();
    } else if (message == PEM_MAIN_MSG) {
        if (wParam == MAINMSG_ProjectSave || wParam == MAINMSG_FileExport) {
            // Runtime geometry must never become part of a saved/exported VIS.
            stopBatchTimer();
            stopVertexCacheTimer();
            g_batchPlaybackEnabled = false;
            g_cachePlaybackEnabled = false;
            for (auto& binding : g_batchBindings) {
                binding.playing = false;
                binding.lastSubmittedFrame = -1;
            }
            releaseAllReplacementMeshes();
            logLine("PEVC 2.5.11 restored original geometry before save/export; playback paused.");
        }
        const bool sceneIsChanging =
            wParam == MAINMSG_FileOpen ||
            wParam == MAINMSG_FileNew ||
            wParam == MAINMSG_FileClose ||
            wParam == MAINMSG_ProjectNew ||
            wParam == MAINMSG_ProjectOpen ||
            wParam == MAINMSG_ProjectClose ||
            wParam == MAINMSG_ProjectReboot ||
            wParam == MAINMSG_ProjectNewEx;
        if (sceneIsChanging) {
            discardRuntimeBindings();
        }
        const bool sceneMayBeReady =
            wParam == MAINMSG_ViewCreate ||
             wParam == MAINMSG_ViewLoad ||
             wParam == MAINMSG_ViewChange ||
             wParam == MAINMSG_FileBuild ||
             wParam == MAINMSG_FileRun ||
             wParam == MAINMSG_ProjectBuild ||
             wParam == MAINMSG_ProjectOpenEnd;
        if (g_batchPendingBind && sceneMayBeReady) tryRunPendingBatchBind();
    }
    return 0;
}

FXDLL_MAIN_DECLARE

FXSDK_API_C int FxPluginDLL_Init(void* context)
{
    PluginInfo* dll = static_cast<PluginInfo*>(context);
    dll->Init();

    dll->SetProperty("Author", "YY");
    dll->SetProperty("Summary", "PE\xB5\xE3\xBB\xBA\xB4\xE6\xB6\xAF\xBB\xAD");
    // PE SDK stores Description in a 64-byte buffer and uses strcpy_s.
    // An oversized literal terminates the host during plugin registration.
    static const char description[] = "PEVC 2.5.11 runtime-view playback test.";
    static_assert(sizeof(description) <= 64, "PE plugin Description exceeds SDK buffer");
    dll->SetProperty("Description", description);
    dll->SetProperty("Version", 261);
    dll->SetProperty("ClassID", reinterpret_cast<FX_PTR>(&PLUGIN_CLASS_ID));
    dll->SetProperty("dllMessageProc", reinterpret_cast<FX_PTR>(messageProc));

    dll->AddCmd(menuPing, "PE\xB5\xE3\xBB\xBA\xB4\xE6\xB6\xAF\xBB\xAD/\xB2\xE5\xBC\xFE\xD7\xB4\xCC\xAC", true);
    dll->AddCmd(menuBindFileToSelectedMesh, "PE\xB5\xE3\xBB\xBA\xB4\xE6\xB6\xAF\xBB\xAD/\xB5\xA5\xC4\xA3\xD0\xCD\xA3\xBA\xD1\xA1\xD4\xF1PEVC\xB2\xA2\xB0\xF3\xB6\xA8\xD1\xA1\xD6\xD0\xC4\xA3\xD0\xCD", true);
    dll->AddCmd(menuBindSelectedBatchManifest, "PE\xB5\xE3\xBB\xBA\xB4\xE6\xB6\xAF\xBB\xAD/\xB6\xE0\xC4\xA3\xD0\xCD\xA3\xBA\xD1\xA1\xD4\xF1\xC5\xFA\xC1\xBF\xC7\xE5\xB5\xA5", true);
    dll->AddCmd(menuStopAndRestore, "PE\xB5\xE3\xBB\xBA\xB4\xE6\xB6\xAF\xBB\xAD/\xCD\xA3\xD6\xB9\xB2\xA2\xBB\xD6\xB8\xB4\xC4\xA3\xD0\xCD", true);

    dll->AddCmd(PEVC_ShowProfiles, "PEVC / \xB6\xAF\xBB\xAD\xC5\xE4\xD6\xC3", true);
    dll->AddCmd(PEVC_ClearReadCache, "PEVC_ClearReadCache", false);
    dll->AddCmd(PEVC_ShowProfiles, "PEVC_ShowProfiles", false);
    dll->AddCmd(PEVC_SaveProfile, "PEVC_SaveProfile", false);
    dll->AddCmd(PEVC_PrepareProfile, "PEVC_PrepareProfile", false);
    dll->AddCmd(PEVC_PrepareAllProfiles, "PEVC_PrepareAllProfiles", false);
    dll->AddCmd(PEVC_BindProfile, "PEVC_BindProfile", false);
    dll->AddCmd(PEVC_PlayProfile, "PEVC_PlayProfile", false);
    dll->AddCmd(PEVC_PauseProfile, "PEVC_PauseProfile", false);
    dll->AddCmd(PEVC_StopProfile, "PEVC_StopProfile", false);
    dll->AddCmd(PEVC_UnloadProfile, "PEVC_UnloadProfile", false);
    dll->AddCmd(PEVC_SelectAndBindBatch, "PEVC_SelectAndBindBatch", false);
    dll->AddCmd(PEVC_BindBatchProject, "PEVC_BindBatchProject", false);
    dll->AddCmd(PEVC_BindBatchAtRootPair, "PEVC_BindBatchAtRootPair", false);
    dll->AddCmd(PEVC_PlayBatch, "PEVC_PlayBatch", false);
    // Accept the escaped spelling used by older PE scripts as an alias.
    dll->AddCmd(PEVC_PlayBatch, "PEVC\\_PlayBatch", false);
    dll->AddCmd(PEVC_PauseBatch, "PEVC_PauseBatch", false);
    dll->AddCmd(PEVC_StopBatchPlayback, "PEVC_StopBatchPlayback", false);
    dll->AddCmd(PEVC_UnloadBatch, "PEVC_UnloadBatch", false);
    dll->AddCmd(PEVC_DiagnoseScene, "PEVC_DiagnoseScene", false);
    dll->AddCmd(PEVC_BindNodePair, "PEVC_BindNodePair", false);
    dll->AddCmd(PEVC_BindNodeAndPlayPair, "PEVC_BindNodeAndPlayPair", false);
    dll->AddCmd(PEVC_PlayNode, "PEVC_PlayNode", false);
    dll->AddCmd(PEVC_PauseNode, "PEVC_PauseNode", false);
    dll->AddCmd(PEVC_StopNode, "PEVC_StopNode", false);
    dll->AddCmd(PEVC_UnloadNode, "PEVC_UnloadNode", false);
    dll->AddCmd(PEVC_SetNodeFramePair, "PEVC_SetNodeFramePair", false);
    dll->AddCmd(PEVC_SetNodeSpeedPair, "PEVC_SetNodeSpeedPair", false);
    dll->AddCmd(PEVC_SetNodeLoopPair, "PEVC_SetNodeLoopPair", false);

    return 1;
}
