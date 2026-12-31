// In-process file export. Included after the PE mesh capture helpers.
#include <assimp/Exporter.hpp>
#include <assimp/IOSystem.hpp>
#include <assimp/IOStream.hpp>
#include <assimp/scene.h>
#include <assimp/material.h>
#include <assimp/GltfMaterial.h>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <memory>
#include <future>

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

static std::string glbNodeName(const std::string& path) {
    const auto leaf = path.substr(path.find_last_of('/') + 1);
    wchar_t name[1024] = {};
    return MultiByteToWideChar(54936, 0, leaf.c_str(), -1, name, ARRAYSIZE(name))
        ? utf8Path(name) : leaf;
}

class GlbHierarchy {
    aiNode* root;
    const LocalModelTransforms& locals;
    std::map<std::string, const float*> worlds;
    std::map<std::string, aiNode*> nodes;
    std::map<aiNode*, std::vector<aiNode*>> children;
    std::map<aiNode*, std::vector<unsigned>> meshes;
public:
    GlbHierarchy(aiNode* rootNode, const LocalModelTransforms& transforms,
                 const std::vector<MeshRecord>& records, const std::vector<AncestorTransform>& ancestors)
        : root(rootNode), locals(transforms) {
        for (const auto& ancestor : ancestors) worlds.emplace(ancestor.path, ancestor.matrix);
        for (const auto& record : records) if (nativeModelRootLength(record.name))
            worlds.emplace(record.name, record.transform);
    }

    aiNode* attach(const MeshRecord& record, unsigned index) {
        aiNode* node;
        if (nativeModelRootLength(record.name)) {
            node = resolve(record.name);
        } else {
            node = new aiNode(sdkNameUtf8(record.name.c_str()));
            node->mParent = root;
            node->mTransformation = modelFileTransform(record.transform);
            children[root].push_back(node);
        }
        meshes[node].push_back(index);
        return node;
    }

    void addFields(const std::vector<AncestorTransform>& ancestors) {
        for (const auto& ancestor : ancestors) resolve(ancestor.path);
    }

    void finish() {
        for (const auto& group : children) {
            auto node = group.first;
            node->mChildren = new aiNode*[group.second.size()];
            std::copy(group.second.begin(), group.second.end(), node->mChildren);
            node->mNumChildren = static_cast<unsigned>(group.second.size());
        }
        for (const auto& group : meshes) {
            auto node = group.first;
            node->mMeshes = new unsigned[group.second.size()];
            std::copy(group.second.begin(), group.second.end(), node->mMeshes);
            node->mNumMeshes = static_cast<unsigned>(group.second.size());
        }
    }
private:
    aiNode* resolve(const std::string& path) {
        const auto found = nodes.find(path);
        if (found != nodes.end()) return found->second;
        const auto parentPath = path.substr(0, path.find_last_of('/'));
        auto parent = worlds.count(parentPath) ? resolve(parentPath) : root;
        auto node = new aiNode(glbNodeName(path));
        node->mParent = parent;
        const auto local = locals.find(path);
        node->mTransformation = modelFileTransform(parent != root && local != locals.end()
            ? local->second.data() : worlds.at(path));
        children[parent].push_back(node);
        nodes.emplace(path, node);
        return node;
    }
};

static void makeFileScene(aiScene& scene, const std::vector<MeshRecord>& records,
        ModelFileFormat format, int& lost, const std::vector<AncestorTransform>& ancestors = {},
        const LocalModelTransforms& locals = {}) {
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
    scene.mNumMeshes = scene.mNumMaterials = count;
    scene.mMeshes = new aiMesh*[count]();
    scene.mMaterials = new aiMaterial*[count]();
    GlbHierarchy hierarchy(scene.mRootNode, locals, records, ancestors);
    if (glb) hierarchy.addFields(ancestors);
    if (!glb) {
        scene.mRootNode->mNumChildren = count;
        scene.mRootNode->mChildren = new aiNode*[count]();
    }
    for (unsigned i = 0; i < count; ++i) {
        const auto& r = records[i];
        auto mesh = scene.mMeshes[i] = new aiMesh;
        auto material = scene.mMaterials[i] = new aiMaterial;
        auto node = glb ? hierarchy.attach(r, i) : new aiNode(sdkNameUtf8(r.name.c_str()));
        if (!glb) {
            scene.mRootNode->mChildren[i] = node;
            node->mParent = scene.mRootNode;
            node->mNumMeshes = 1;
            node->mMeshes = new unsigned[1]{i};
        }
        mesh->mName = node->mName;
        const aiMatrix4x4 sourceMatrix = modelFileTransform(r.transform);
        const aiMatrix4x4 matrix = format == ModelFileFormat::Stl ? outputTransform * sourceMatrix : sourceMatrix;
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
    if (glb) hierarchy.finish();
    if (!embedded.empty()) {
        scene.mTextures = new aiTexture*[embedded.size()]();
        scene.mNumTextures = static_cast<unsigned>(embedded.size());
        for (unsigned i = 0; i < scene.mNumTextures; ++i) scene.mTextures[i] = embedded[i].release();
    }
}

static bool writeBinaryStl(const std::wstring& path, const std::vector<MeshRecord>& records) {
    uint64_t count = 0;
    for (const auto& record : records) count += record.faceCount;
    if (count > UINT32_MAX) return false;
    std::vector<char> buffer(256 * 1024);
    std::unique_ptr<FILE, decltype(&fclose)> file(_wfopen(path.c_str(), L"wb"), fclose);
    if (!file) return false;
    setvbuf(file.get(), buffer.data(), _IOFBF, buffer.size());
    const char header[80] = "PE binary STL, millimeters, Z up";
    const auto size = static_cast<uint32_t>(count);
    if (fwrite(header, 1, sizeof(header), file.get()) != sizeof(header) ||
        fwrite(&size, sizeof(size), 1, file.get()) != 1) return false;
    const aiMatrix4x4 units(1000,0,0,0, 0,0,-1000,0, 0,1000,0,0, 0,0,0,1);
    for (const auto& record : records) {
        const auto matrix = units * modelFileTransform(record.transform);
        const bool flip = aiMatrix3x3(matrix).Determinant() < 0;
        std::vector<aiVector3D> vertices(record.pointCount);
        for (size_t i = 0; i < vertices.size(); ++i) {
            const auto* p = record.points.data() + 3 * i;
            vertices[i] = matrix * aiVector3D(p[0], p[1], p[2]);
        }
        unsigned char block[50 * 256];
        for (int start = 0; start < record.faceCount;) {
            const int batch = (std::min)(256, record.faceCount - start);
            for (int i = 0; i < batch; ++i) {
                const auto* ids = record.faces.data() + 3ull * (start + i);
                const auto& a = vertices[ids[0]];
                const auto& b = vertices[ids[flip ? 2 : 1]];
                const auto& c = vertices[ids[flip ? 1 : 2]];
                const auto n = ((b - a) ^ (c - a)).NormalizeSafe();
                const float values[] = {n.x,n.y,n.z,a.x,a.y,a.z,b.x,b.y,b.z,c.x,c.y,c.z};
                auto* out = block + 50 * i;
                memcpy(out, values, sizeof(values));
                out[48] = out[49] = 0;
            }
            if (fwrite(block, 50, batch, file.get()) != static_cast<size_t>(batch)) return false;
            start += batch;
        }
    }
    return fclose(file.release()) == 0;
}

static bool removeGlbContainerNode(const std::wstring& path, std::wstring* detail = nullptr) {
    // Assimp writes its one in-memory scene root as node zero. Promote its
    // children. Only grow the JSON chunk when the rewritten data needs it.
    auto fail = [&](const wchar_t* why) {
        if (detail) *detail = std::wstring(L"GLB 导出失败：") + why;
        return false;
    };
    auto io = [&](const wchar_t* stage) {
        int e = errno;
        return fail((std::wstring(stage) + L"（系统错误 errno " + std::to_wstring(e) + L"）").c_str());
    };
    std::unique_ptr<FILE, decltype(&fclose)> file(_wfopen(path.c_str(), L"r+b"), fclose);
    if (!file) return io(L"无法打开临时文件");
    uint32_t header[5] = {};
    if (fread(header, sizeof(uint32_t), 5, file.get()) != 5 ||
            header[0] != 0x46546c67 || header[1] != 2 || header[2] < sizeof(header) ||
            header[3] > header[2] - sizeof(header) || header[4] != 0x4e4f534a || !header[3] || header[3]%4) return fail(L"文件头或 JSON 长度无效。");
    if (_fseeki64(file.get(),0,SEEK_END)) return io(L"检查文件大小失败");
    const auto total = _ftelli64(file.get());
    if (total > 0xffffffffLL) return fail(L"超过 GLB 单文件 4 GiB 限制，请分批导出。");
    if (total != header[2]) return fail(L"临时文件长度不符，请检查磁盘可用空间。");
    if (_fseeki64(file.get(),sizeof(header),SEEK_SET)) return io(L"定位场景描述失败");
    std::vector<char> json(header[3]);
    if (fread(json.data(), 1, json.size(), file.get()) != json.size()) return io(L"读取场景描述失败");
    rapidjson::Document doc;
    doc.Parse<rapidjson::kParseIterativeFlag | rapidjson::kParseFullPrecisionFlag>(json.data(), json.size());
    if (doc.HasParseError()) return fail((L"场景 JSON 无效，偏移 " + std::to_wstring(doc.GetErrorOffset())).c_str());
    if (!doc.IsObject() || !doc.HasMember("nodes") || !doc.HasMember("scenes") ||
            doc.HasMember("skins") || doc.HasMember("animations")) return fail(L"场景结构不受支持");
    auto& nodes = doc["nodes"];
    auto& scenes = doc["scenes"];
    if (!nodes.IsArray() || nodes.Size() < 2 || !scenes.IsArray() || scenes.Size() != 1) return fail(L"节点列表为空或场景数量异常");
    auto& root = nodes[0];
    auto& scene = scenes[0];
    if (!root.IsObject() || !root.HasMember("children") || !root["children"].IsArray() ||
            root["children"].Empty() || root.HasMember("mesh") || root.HasMember("matrix") ||
            root.HasMember("translation") || root.HasMember("rotation") || root.HasMember("scale") ||
            !scene.IsObject() || !scene.HasMember("nodes") || !scene["nodes"].IsArray() ||
            scene["nodes"].Size() != 1 || !scene["nodes"][0].IsUint() || scene["nodes"][0].GetUint() != 0) return fail(L"顶层节点结构异常");
    scene["nodes"].Swap(root["children"]);
    const auto remap = [&](rapidjson::Value& list) {
        for (auto& nodeIndex : list.GetArray()) {
            if (!nodeIndex.IsUint() || nodeIndex.GetUint() == 0 || nodeIndex.GetUint() >= nodes.Size()) return fail(L"场景节点无效");
            nodeIndex.SetUint(nodeIndex.GetUint() - 1);
        }
        return true;
    };
    if (!remap(scene["nodes"])) return fail(L"场景根索引无效");
    for (rapidjson::SizeType i = 1; i < nodes.Size(); ++i) {
        auto& node = nodes[i];
        if (!node.IsObject()) return fail(L"场景节点无效");
        if (node.HasMember("children") && (!node["children"].IsArray() || !remap(node["children"]))) return fail(L"子节点索引无效");
    }
    nodes.Erase(nodes.Begin());
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    if (!doc.Accept(writer)) return fail(L"无法序列化场景数据，请检查变换和材质数值。");
    if (buffer.GetSize() > json.size()) {
        const uint64_t length = (uint64_t(buffer.GetSize()) + 3) & ~uint64_t(3);
        const uint64_t delta = length - json.size();
        if (total + delta > 0xffffffffULL) return fail(L"场景数据超过 GLB 4 GiB 限制，请分批导出。");
        // Work on the unpublished temporary file. Copy backwards to avoid
        // overwriting unread bytes even if the shift is smaller than a block.
        std::vector<char> block(1024*1024);
        const int64_t start = sizeof(header) + json.size();
        for (int64_t end = total; end > start;) {
            size_t count = (std::min)(block.size(), size_t(end-start));
            end -= count;
            if (_fseeki64(file.get(),end,SEEK_SET) || fread(block.data(),1,count,file.get()) != count)
                return io(L"读取网格和贴图数据失败");
            if (_fseeki64(file.get(),end+delta,SEEK_SET) || fwrite(block.data(),1,count,file.get()) != count)
                return io(L"移动网格和贴图数据失败");
        }
        header[2] = uint32_t(total+delta);
        header[3] = uint32_t(length);
        json.resize(size_t(length));
    }
    memcpy(json.data(), buffer.GetString(), buffer.GetSize());
    std::fill(json.begin() + buffer.GetSize(), json.end(), ' ');
    if (_fseeki64(file.get(),0,SEEK_SET) || fwrite(header,1,sizeof(header),file.get()) != sizeof(header) ||
            fwrite(json.data(),1,json.size(),file.get()) != json.size() || fflush(file.get()))
        return io(L"保存场景描述失败");
    if (fclose(file.release())) return io(L"关闭临时文件失败");
    return true;
}

#ifndef PE_MODEL_EXPORT_SMOKE
struct ModelFileJob {
    HWND owner;
    std::wstring path;
    const char* exporter;
    ModelFileFormat format;
    BridgeProgress progress{L"正在导出模型文件"};
    std::vector<AncestorTransform> ancestors;
    LocalModelTransforms locals;
    int lost = 0;
    SelectedModelCapture capture;
    std::future<std::pair<std::wstring, int>> result;
    bool ownerDisabled = false;

    ModelFileJob(HWND window, std::wstring filename, const char* writer, ModelFileFormat type,
                 const std::vector<VS_KEY>& selected)
        : owner(window), path(std::move(filename)), exporter(writer), format(type),
          capture(selected, progress, lost, type != ModelFileFormat::Stl,
                  type == ModelFileFormat::Glb ? &ancestors : nullptr, true,
                  type == ModelFileFormat::Glb ? &locals : nullptr) {}

    void enableOwner() {
        if (ownerDisabled && IsWindow(owner)) EnableWindow(owner, TRUE);
        ownerDisabled = false;
    }
};

static ModelFileJob* fileJob = nullptr;

static VOID CALLBACK pollModelFile(HWND, UINT, UINT_PTR timer, DWORD) {
    auto& job = *fileJob;
    std::wstring error;
    int lost = 0;
    try {
        if (!job.result.valid()) {
            const auto start = GetTickCount64();
            while (job.capture.step()) {
                if (GetTickCount64() - start >= 15) return;
            }
            job.enableOwner();
            if (job.capture.records.empty()) {
                error = L"选区没有可导出的三角网格。";
            } else {
                job.progress.marquee(L"正在后台转换并保存文件");
                job.result = std::async(std::launch::async,
                    [records = std::move(job.capture.records), ancestors = std::move(job.ancestors),
                     locals = std::move(job.locals), path = job.path, format = job.format,
                     writer = job.exporter, lost = job.lost]() mutable {
                        std::wstring output = path;
                        if (format != ModelFileFormat::Obj) {
                            GUID guid;
                            wchar_t suffix[40] = {};
                            if (FAILED(CoCreateGuid(&guid)) || !StringFromGUID2(guid, suffix, ARRAYSIZE(suffix)))
                                return std::make_pair(std::wstring(L"无法准备导出文件。"), lost);
                            output += std::wstring(suffix) + L".tmp";
                        }
                        std::wstring error;
                        try {
                            if (format == ModelFileFormat::Stl) {
                                if (!writeBinaryStl(output, records)) error = L"无法写入 STL 文件。";
                            } else {
                                aiScene scene;
                                makeFileScene(scene, records, format, lost, ancestors, locals);
                                std::vector<MeshRecord>().swap(records);
                                Assimp::Exporter exporter;
                                exporter.SetIOHandler(new ExportIO);
                                if (exporter.Export(&scene, writer, utf8Path(output.c_str())) != AI_SUCCESS)
                                    error = L"导出失败。\n" + wideUtf8(exporter.GetErrorString());
                                else if (format == ModelFileFormat::Glb)
                                    removeGlbContainerNode(output, &error);
                            }
                            if (error.empty() && output != path &&
                                    !MoveFileExW(output.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
                                error = L"无法替换目标文件，请检查文件是否被占用。";
                        } catch (...) {
                            if (output != path) DeleteFileW(output.c_str());
                            throw;
                        }
                        if (!error.empty() && output != path) DeleteFileW(output.c_str());
                        return std::make_pair(error, lost);
                    });
                return;
            }
        } else {
            if (job.result.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
            auto result = job.result.get();
            error = std::move(result.first);
            lost = result.second;
        }
    } catch (...) {
        error = L"导出失败，未能转换所选模型。";
    }
    KillTimer(nullptr, timer);
    std::unique_ptr<ModelFileJob> done(fileJob);
    fileJob = nullptr;
    done->enableOwner();
    done->progress.close();
    if (!IsWindow(done->owner)) return;
    if (!error.empty()) {
        MessageBoxW(done->owner, error.c_str(), L"导出模型文件", MB_OK | MB_ICONERROR);
    } else {
        std::wstring message = L"已导出：\n" + done->path;
        if (lost) message += L"\n未能读取或封装的贴图槽：" + std::to_wstring(lost);
        MessageBoxW(done->owner, message.c_str(), L"导出模型文件", MB_OK | MB_ICONINFORMATION);
    }
}

static FX_PTR exportModelFile(FX_PTR) {
    HWND owner = FxGetMainAppHwnd();
    if (fileJob) {
        MessageBoxW(owner, L"已有一个文件正在导出。", L"导出模型文件", MB_OK | MB_ICONINFORMATION);
        return 0;
    }
    const auto selected = selectedModelKeys();
    if (selected.empty()) {
        MessageBoxW(owner, L"请先在 PE 模型树中选中要导出的模型。", L"导出模型文件", MB_OK | MB_ICONWARNING);
        return 0;
    }
    const wchar_t filters[] =
        L"GLB · glTF 二进制 (*.glb)\0*.glb\0"
        L"Wavefront OBJ (*.obj)\0*.obj\0"
        L"Autodesk FBX (*.fbx)\0*.fbx\0"
        L"STL · 毫米 / Z 朝上 (*.stl)\0*.stl\0";
    const struct {
        const wchar_t* extension;
        const char* exporter;
        ModelFileFormat format;
    } formats[] = {
        {L".glb", "glb2", ModelFileFormat::Glb},
        {L".obj", "obj", ModelFileFormat::Obj},
        {L".fbx", "fbxa", ModelFileFormat::Fbx},
        {L".stl", "stlb", ModelFileFormat::Stl},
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
    dialog.lpstrDefExt = L"glb"; // Explorer-style dialog derives the extension from the selected filter.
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
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                reinterpret_cast<LPCWSTR>(&pollModelFile), &module))
            throw std::runtime_error("Cannot keep the exporter loaded");
        auto job = std::make_unique<ModelFileJob>(owner, path, option.exporter, option.format, selected);
        if (!SetTimer(nullptr, 0, 10, pollModelFile)) throw std::runtime_error("Cannot schedule export");
        if (IsWindowEnabled(owner)) {
            EnableWindow(owner, FALSE);
            job->ownerDisabled = true;
        }
        fileJob = job.release();
        return 1;
    } catch (...) {
        MessageBoxW(owner, L"导出失败，未能转换所选模型。", L"导出模型文件", MB_OK | MB_ICONERROR);
        return 0;
    }
}
#endif
