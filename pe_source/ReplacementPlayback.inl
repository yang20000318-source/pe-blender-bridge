// Experimental 2.5.10 backend: publish a new immutable mesh for each frame.
// Never call VsSetTriMeshData on an imported VIS mesh. Keep the original and
// its attributes intact. Hide geometry by its draw range, never field visibility:
// VsSetVisibilityByKey(meshKey, ...) actually changes the owning field in PE.
struct ReplacementFrame {
    VS_KEY key = INVALID_KEY;
    std::vector<float> points, normals;
};
struct ReplacementState {
    VS_KEY owner = INVALID_KEY;
    VS_KEY scene = INVALID_KEY;
    std::vector<int> sourceLodFaceCounts;
    std::vector<float> uv, colors;
    std::vector<unsigned int> faces;
    std::deque<ReplacementFrame> frames;
};
static std::map<VS_KEY, ReplacementState> g_replacementMeshes;

static bool replacementKeyAlive(VS_KEY key)
{
    if (key == 0 || key == INVALID_KEY) return false;
    char type[64] = {};
    VsShowKeyType(key, type);
    return type[0] != 0;
}

static bool isReplacementMesh(VS_KEY key)
{
    for (const auto& item : g_replacementMeshes)
        for (const auto& frame : item.second.frames)
            if (frame.key == key) return true;
    return false;
}

static bool replacementSourceAlive(VS_KEY source, const ReplacementState& state)
{
    if (VsFieldExists("/scene") != state.scene || !replacementKeyAlive(source)) return false;
    VS_KEY owner = INVALID_KEY;
    VsShowOwner(source, owner);
    return owner == state.owner && replacementKeyAlive(owner);
}

static void releaseReplacementMesh(VS_KEY source)
{
    auto it = g_replacementMeshes.find(source);
    if (it == g_replacementMeshes.end()) return;
    ReplacementState& state = it->second;
    if (VsFieldExists("/scene") == state.scene) {
        if (replacementSourceAlive(source, state)) {
            for (size_t lod = 0; lod < state.sourceLodFaceCounts.size(); ++lod)
                VsSetTriMeshDisplayFaces(source, static_cast<int>(lod), 0,
                    state.sourceLodFaceCounts[lod]);
        }
        for (auto& frame : state.frames) {
            if (!replacementKeyAlive(frame.key)) continue;
            VS_KEY owner = INVALID_KEY;
            VsShowOwner(frame.key, owner);
            if (owner == state.owner) VsDeleteByKey(frame.key, FALSE);
        }
    }
    // Buffers outlive the geometry they back, including during restoration.
    g_replacementMeshes.erase(it);
}

static void releaseAllReplacementMeshes()
{
    while (!g_replacementMeshes.empty())
        releaseReplacementMesh(g_replacementMeshes.begin()->first);
}

static bool submitReplacementMesh(const DirectMeshBackup& mesh,
    std::vector<float>& points, std::vector<float>& normals)
{
    if (VsFieldExists("/scene") != mesh.sceneKey || !replacementKeyAlive(mesh.key)) return false;
    VS_KEY owner = INVALID_KEY;
    VsShowOwner(mesh.key, owner);
    if (owner != mesh.coordinateKey || !replacementKeyAlive(owner)) return false;

    auto it = g_replacementMeshes.find(mesh.key);
    if (it == g_replacementMeshes.end()) {
        ReplacementState state;
        state.owner = owner;
        state.scene = mesh.sceneKey;
        int lodCount = 0;
        VsShowTriMeshLodCount(mesh.key, lodCount);
        if (lodCount <= 0 || lodCount > 1024) return false;
        for (int lod = 0; lod < lodCount; ++lod) {
            float cube = 0, *p = NULL, *n = NULL, *uv = NULL, *c = NULL;
            unsigned int* f = NULL;
            int pc = 0, paths = 0, cc = 0, fc = 0;
            VsShowTriMeshDataRef(mesh.key, lod, cube, pc, paths, p, n, uv, c, cc, fc, f);
            if (fc < 0) return false;
            state.sourceLodFaceCounts.push_back(fc);
        }
        state.uv = mesh.texCoord;
        state.colors = mesh.colors;
        state.faces = mesh.faces;
        it = g_replacementMeshes.emplace(mesh.key, std::move(state)).first;
    }
    ReplacementState& state = it->second;
    if (!replacementSourceAlive(mesh.key, state)) return false;
    // Build in the deque before publishing: all passed arrays remain owned by
    // this state until their corresponding geometry has been deleted.
    state.frames.emplace_back();
    ReplacementFrame& next = state.frames.back();
    next.points.swap(points);
    next.normals.swap(normals);
    next.key = VsInsertTriMeshByKey(owner, mesh.pcount, mesh.pathCount,
        next.points.data(), next.normals.data(),
        state.uv.empty() ? NULL : state.uv.data(),
        state.colors.empty() ? NULL : state.colors.data(),
        state.colors.empty() ? 0 : mesh.colorComp,
        mesh.faceCount, state.faces.data());
    if (next.key == 0 || next.key == INVALID_KEY) {
        state.frames.pop_back();
        return false;
    }
    // Same owner means the same model matrix, textures and shader inheritance.
    // Preserve an explicitly assigned material on the source geometry too.
    int material = -1;
    VsShowFieldMaterialByKey(mesh.key, material);
    if (material >= 0) VsSetFieldMaterialByKey(next.key, material, FALSE);
    bool hidden = true;
    if (state.frames.size() > 1) {
        hidden = VsSetTriMeshDisplayFaces(state.frames[state.frames.size()-2].key, 0, 0, 0) != FALSE;
    } else {
        for (size_t lod = 0; lod < state.sourceLodFaceCounts.size(); ++lod)
            if (!VsSetTriMeshDisplayFaces(mesh.key, static_cast<int>(lod), 0, 0)) hidden = false;
    }
    if (!hidden) {
        // Restore the source and discard all proxies if draw-range control fails.
        releaseReplacementMesh(mesh.key);
        return false;
    }

    // Retain two retired frames. Memory/geometry counts do not grow with time.
    while (state.frames.size() > 3) {
        VsDeleteByKey(state.frames.front().key, FALSE);
        state.frames.pop_front();
    }
    return true;
}
