// In-process file export. Included after the PE mesh capture helpers.
#include <assimp/Exporter.hpp>
#include <assimp/IOSystem.hpp>
#include <assimp/IOStream.hpp>
#include <assimp/scene.h>
#include <assimp/material.h>
#include <assimp/GltfMaterial.h>
#include <memory>

class ExportStream final : public Assimp::IOStream {
    FILE* file;
public:
    explicit ExportStream(FILE* f) : file(f) {}
    ~ExportStream() override { fclose(file); }
    size_t Read(void* p, size_t size, size_t count) override { return fread(p,size,count,file); }
    size_t Write(const void* p, size_t size, size_t count) override { return fwrite(p,size,count,file); }
    aiReturn Seek(size_t off, aiOrigin origin) override {
        return _fseeki64(file, static_cast<int64_t>(off), static_cast<int>(origin)) ? aiReturn_FAILURE : aiReturn_SUCCESS;
    }
    size_t Tell() const override { return static_cast<size_t>(_ftelli64(file)); }
    size_t FileSize() const override {
        const auto current = _ftelli64(file);
        _fseeki64(file,0,SEEK_END);
        const auto end = _ftelli64(file);
        _fseeki64(file,current,SEEK_SET);
        return static_cast<size_t>(end);
    }
    void Flush() override { fflush(file); }
};

class ExportIO final : public Assimp::IOSystem {
public:
    bool Exists(const char* name) const override { return GetFileAttributesW(wideUtf8(name).c_str()) != INVALID_FILE_ATTRIBUTES; }
    char getOsSeparator() const override { return '\\'; }
    Assimp::IOStream* Open(const char* name, const char* mode) override {
        auto file = _wfopen(wideUtf8(name).c_str(), wideUtf8(mode).c_str());
        return file ? new ExportStream(file) : nullptr;
    }
    void Close(Assimp::IOStream* file) override { delete file; }
};

static aiMatrix4x4 modelFileTransform(const float* m) {
    return aiMatrix4x4(m[0],m[4],m[8],m[12], m[1],m[5],m[9],m[13],
                      m[2],m[6],m[10],m[14], 0,0,0,1);
}

// GLB must be self-contained. Embed PNG/JPEG bytes without renaming or resampling them.
static std::string embedFileTexture(const std::string& path, const std::string& name,
        std::vector<std::unique_ptr<aiTexture>>& embedded, std::map<std::string, std::string>& ids, int& lost) {
    const auto it = ids.find(path);
    if (it != ids.end()) { if (it->second.empty()) ++lost; return it->second; }
    auto& id = ids[path];
    const auto wide = wideUtf8(path);
    std::ifstream input(wide.c_str(), std::ios::binary | std::ios::ate);
    const auto length = input.tellg();
    if (!input || length < 8 || length > 256 * 1024 * 1024) { ++lost; return {}; }
    auto texture = std::make_unique<aiTexture>();
    texture->mWidth = static_cast<unsigned>(length);
    texture->pcData = new aiTexel[(texture->mWidth + sizeof(aiTexel) - 1) / sizeof(aiTexel)]();
    input.seekg(0);
    auto bytes = reinterpret_cast<unsigned char*>(texture->pcData);
    if (!input.read(reinterpret_cast<char*>(bytes), texture->mWidth)) { ++lost; return {}; }
    const unsigned char png[] = {137,80,78,71,13,10,26,10};
    if (!memcmp(bytes, png, sizeof(png))) strcpy_s(texture->achFormatHint, "png");
    else if (bytes[0] == 255 && bytes[1] == 216 && bytes[2] == 255) strcpy_s(texture->achFormatHint, "jpg");
    else { ++lost; return {}; }
    const auto leaf = path.find_last_of("/\\");
    texture->mFilename.Set(name.empty() ? path.substr(leaf == std::string::npos ? 0 : leaf+1) : name);
    id = "*" + std::to_string(embedded.size());
    embedded.push_back(std::move(texture));
    return id;
}

enum class ModelFileFormat { Obj, Fbx, Stl, Glb };

static void makeFileScene(aiScene& scene, const std::vector<MeshRecord>& records,
        ModelFileFormat format, int& lost) {
    const bool glb = format == ModelFileFormat::Glb;
    const bool bake = !glb;
    aiMatrix4x4 outputTransform;
    if (format == ModelFileFormat::Fbx) {
        // FBX unit metadata is centimeters per file unit. Do not also scale vertices.
        constexpr double centimeters = 100.0; // PE model coordinates are in meters.
        scene.mMetaData = aiMetadata::Alloc(2);
        scene.mMetaData->Set(0, "UnitScaleFactor", centimeters);
        scene.mMetaData->Set(1, "OriginalUnitScaleFactor", centimeters);
    } else if (format == ModelFileFormat::Stl) {
        // STL has no unit or axis metadata: write millimeters and use the same
        // Y-up to Z-up rotation as the PE-to-Blender bridge.
        constexpr float mm = 1000.0f;
        outputTransform = aiMatrix4x4(mm,0,0,0, 0,0,-mm,0, 0,mm,0,0, 0,0,0,1);
    }
    std::map<std::string, std::string> textureIds;
    std::vector<std::unique_ptr<aiTexture>> embedded;
    const auto count = static_cast<unsigned>(records.size());
    scene.mRootNode = new aiNode("PE_Export");
    scene.mNumMeshes = scene.mNumMaterials = scene.mRootNode->mNumChildren = count;
    scene.mMeshes = new aiMesh*[count]();
    scene.mMaterials = new aiMaterial*[count]();
    scene.mRootNode->mChildren = new aiNode*[count]();
    for (unsigned i = 0; i < count; ++i) {
        const auto& r = records[i];
        auto mesh = scene.mMeshes[i] = new aiMesh;
        auto material = scene.mMaterials[i] = new aiMaterial;
        auto node = scene.mRootNode->mChildren[i] = new aiNode(sdkNameUtf8(r.name.c_str()));
        node->mParent = scene.mRootNode;
        node->mNumMeshes = 1;
        node->mMeshes = new unsigned[1]{i};
        mesh->mName = node->mName;
        const aiMatrix4x4 sourceMatrix = modelFileTransform(r.transform);
        const aiMatrix4x4 matrix = format == ModelFileFormat::Stl ? outputTransform * sourceMatrix : sourceMatrix;
        if (!bake) node->mTransformation = matrix;
        aiMatrix3x3 normalMatrix(matrix);
        const float det = normalMatrix.Determinant();
        if (bake && std::abs(det) > 1e-12f) normalMatrix.Inverse().Transpose();
        mesh->mPrimitiveTypes = aiPrimitiveType_TRIANGLE;
        mesh->mMaterialIndex = i;
        mesh->mNumVertices = r.pointCount;
        mesh->mVertices = new aiVector3D[r.pointCount];
        if (!r.normals.empty() && (!bake || std::abs(det) > 1e-12f)) mesh->mNormals = new aiVector3D[r.pointCount];
        if (r.pathCount) {
            mesh->mTextureCoords[0] = new aiVector3D[r.pointCount];
            mesh->mNumUVComponents[0] = 2;
        }
        for (int v = 0; v < r.pointCount; ++v) {
            const size_t p = size_t(v) * 3, uv = size_t(v) * 2;
            aiVector3D pos(r.points[p], r.points[p+1], r.points[p+2]);
            mesh->mVertices[v] = bake ? matrix * pos : pos;
            if (mesh->mNormals) {
                aiVector3D n(r.normals[p], r.normals[p+1], r.normals[p+2]);
                mesh->mNormals[v] = (bake ? normalMatrix * n : n).NormalizeSafe();
            }
            if (r.pathCount) mesh->mTextureCoords[0][v] = aiVector3D(r.uv[uv], r.uv[uv+1], 0);
        }
        mesh->mNumFaces = r.faceCount;
        mesh->mFaces = new aiFace[r.faceCount];
        for (int f = 0; f < r.faceCount; ++f) {
            auto& face = mesh->mFaces[f];
            const size_t j = size_t(f)*3;
            face.mNumIndices = 3;
            const bool flip = bake && det < 0;
            face.mIndices = new unsigned[3]{r.faces[j],r.faces[j+(flip?2:1)],r.faces[j+(flip?1:2)]};
        }
        const aiString label(r.materialName.empty() ? "PE_Material_" + std::to_string(i+1) : r.materialName);
        material->AddProperty(&label, AI_MATKEY_NAME);
        const aiColor4D color(r.rgba[0],r.rgba[1],r.rgba[2],r.rgba[3]);
        material->AddProperty(&color, 1, AI_MATKEY_COLOR_DIFFUSE);
        material->AddProperty(&color, 1, AI_MATKEY_BASE_COLOR);
        material->AddProperty(&r.rgba[3], 1, AI_MATKEY_OPACITY);
        if (mesh->HasTextureCoords(0)) {
            auto setMap = [&](int slot, aiTextureType type) {
                if (r.textures[slot].empty()) return;
                const auto path = glb ? embedFileTexture(r.textures[slot], r.textureNames[slot], embedded, textureIds, lost) : r.textures[slot];
                if (path.empty()) return;
                const aiString value(path);
                material->AddProperty(&value, AI_MATKEY_TEXTURE(type, 0));
            };
            setMap(0, aiTextureType_DIFFUSE);
            setMap(1, aiTextureType_NORMALS);
            if (glb) {
                setMap(2, aiTextureType_UNKNOWN);
                setMap(2, aiTextureType_LIGHTMAP);
                if (material->GetTextureCount(aiTextureType_UNKNOWN)) {
                    const float one = 1.0f;
                    material->AddProperty(&one, 1, AI_MATKEY_METALLIC_FACTOR);
                    material->AddProperty(&one, 1, AI_MATKEY_ROUGHNESS_FACTOR);
                }
            }
        }
    }
    if (!embedded.empty()) {
        scene.mTextures = new aiTexture*[embedded.size()]();
        scene.mNumTextures = static_cast<unsigned>(embedded.size());
        for (unsigned i = 0; i < scene.mNumTextures; ++i) scene.mTextures[i] = embedded[i].release();
    }
}

#ifndef PE_MODEL_EXPORT_SMOKE
static FX_PTR exportModelFile(FX_PTR) {
    HWND owner = FxGetMainAppHwnd();
    const auto selected = selectedModelKeys();
    if (selected.empty()) {
        MessageBoxW(owner, L"请先在 PE 模型树中选中要导出的模型。", L"导出模型文件", MB_OK | MB_ICONWARNING);
        return 0;
    }
    const wchar_t filters[] =
        L"Wavefront OBJ (*.obj)\0*.obj\0"
        L"Autodesk FBX (*.fbx)\0*.fbx\0"
        L"STL · 毫米 / Z 朝上 (*.stl)\0*.stl\0"
        L"glTF 二进制 (*.glb)\0*.glb\0";
    const struct {
        const wchar_t* extension;
        const char* exporter;
        ModelFileFormat format;
    } formats[] = {
        {L".obj", "obj", ModelFileFormat::Obj},
        {L".fbx", "fbxa", ModelFileFormat::Fbx},
        {L".stl", "stlb", ModelFileFormat::Stl},
        {L".glb", "glb2", ModelFileFormat::Glb},
    };
    wchar_t filename[32768] = {};
    OPENFILENAMEW dialog = {};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = owner;
    dialog.lpstrFilter = filters;
    dialog.nFilterIndex = 1;
    dialog.lpstrFile = filename;
    dialog.nMaxFile = ARRAYSIZE(filename);
    dialog.lpstrTitle = L"导出选中的模型";
    dialog.lpstrDefExt = L"obj"; // Explorer-style dialog derives the extension from the selected filter.
    dialog.Flags = OFN_EXPLORER | OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetSaveFileNameW(&dialog)) return 0;
    const unsigned index = dialog.nFilterIndex - 1;
    if (index >= ARRAYSIZE(formats)) return 0;
    const auto& option = formats[index];
    std::wstring path(filename);
    if (path.size() < 4 || _wcsicmp(path.c_str() + path.size()-4, option.extension)) {
        MessageBoxW(owner, L"文件扩展名与所选格式不一致，请修改文件名后再导出。", L"导出模型文件", MB_OK | MB_ICONWARNING);
        return 0;
    }
    try {
        BridgeProgress progress(L"正在导出模型文件");
        int lost = 0;
        const auto records = captureSelectedModels(selected, progress, lost, option.format != ModelFileFormat::Stl);
        if (records.empty()) {
            progress.close();
            MessageBoxW(owner, L"选区没有可导出的三角网格。", L"导出模型文件", MB_OK | MB_ICONWARNING);
            return 0;
        }
        progress.update(70, L"转换所选文件格式");
        aiScene scene;
        makeFileScene(scene, records, option.format, lost);
        Assimp::Exporter exporter;
        exporter.SetIOHandler(new ExportIO);
        const auto status = exporter.Export(&scene, option.exporter, utf8Path(path.c_str()));
        if (status != AI_SUCCESS) {
            progress.close();
            const auto detail = wideUtf8(exporter.GetErrorString());
            MessageBoxW(owner, (L"导出失败。\n" + detail).c_str(), L"导出模型文件", MB_OK | MB_ICONERROR);
            return 0;
        }
        progress.update(100, L"文件已保存");
        progress.close();
        std::wstring message = L"已导出：\n" + path;
        if (lost) message += L"\n未能读取或封装的贴图槽：" + std::to_wstring(lost);
        MessageBoxW(owner, message.c_str(), L"导出模型文件", MB_OK | MB_ICONINFORMATION);
        return records.size();
    } catch (...) {
        MessageBoxW(owner, L"导出失败，未能转换所选模型。", L"导出模型文件", MB_OK | MB_ICONERROR);
        return 0;
    }
}
#endif
