using System;
using System.Collections.Generic;
using System.IO;
using System.Reflection;
using System.Text;
using System.Threading;
using Newtonsoft.Json;
using System.Diagnostics;
using DH.功能;
using DH.数据3D;
using DH.UI;

namespace PEBlenderBridge
{
    public class SceneDto
    {
        public List<NodeDto> nodes { get; set; }
        public string user_data { get; set; }

        public SceneDto()
        {
            nodes = new List<NodeDto>();
        }
    }

    public class NodeDto
    {
        public string name { get; set; }
        public string user_data { get; set; }
        public float[] world_matrix { get; set; }
        public MeshDto mesh { get; set; }
        public MaterialDto material { get; set; }
    }

    public class MeshDto
    {
        public List<float[]> vertices { get; set; }
        public List<int[]> faces { get; set; }
        public List<float[]> normals { get; set; }
        public List<UvChannelDto> uv_layers { get; set; }
        public List<int> material_ids { get; set; }
        public List<int> smooth_groups { get; set; }

        public MeshDto()
        {
            vertices = new List<float[]>();
            faces = new List<int[]>();
            normals = new List<float[]>();
            uv_layers = new List<UvChannelDto>();
            material_ids = new List<int>();
            smooth_groups = new List<int>();
        }
    }

    public class UvChannelDto
    {
        public string name { get; set; }
        public List<float[]> coords { get; set; }
        public List<int[]> faces { get; set; }

        public UvChannelDto()
        {
            coords = new List<float[]>();
            faces = new List<int[]>();
        }
    }

    public class MaterialDto
    {
        public string name { get; set; }
        public int diffuse { get; set; }
        public int ambient { get; set; }
        public int specular { get; set; }
        public int emission { get; set; }
        public float opacity { get; set; }
        public TextureDto diffuse_texture { get; set; }
        public TextureDto emission_texture { get; set; }
        public TextureDto alpha_texture { get; set; }
        public TextureDto bump_texture { get; set; }
        public TextureDto specular_texture { get; set; }
        public TextureDto ao_texture { get; set; }
        public TextureDto orm_texture { get; set; }
    }

    public class TextureDto
    {
        public string name { get; set; }
        public string filename { get; set; }
        public int channel { get; set; }
        public float u_offset { get; set; }
        public float v_offset { get; set; }
        public float u_tiling { get; set; }
        public float v_tiling { get; set; }
        public float rotation { get; set; }
    }

    internal class Program
    {
        private static string _dhPath;

        private static int Main(string[] args)
        {
            try
            {
                Console.OutputEncoding = Encoding.UTF8;
                var opts = ParseArgs(args);
                if (opts.ContainsKey("dh"))
                {
                    _dhPath = Path.GetFullPath(opts["dh"]);
                }
                else
                {
                    _dhPath = Environment.GetEnvironmentVariable("PE_DH_DLL");
                }

                AppDomain.CurrentDomain.AssemblyResolve += ResolveAssembly;

                if (args.Length == 0 || args[0] == "--help" || args[0] == "-h" || opts.ContainsKey("help"))
                {
                    PrintUsage();
                    return 0;
                }

                var command = args[0].ToLowerInvariant();
                if (command == "validate")
                {
                    Require(opts, "input");
                    Require(opts, "output");
                    WriteDhScene(opts["output"], ReadDhScene(opts["input"]));
                    return 0;
                }
                if (command == "export")
                {
                    Require(opts, "input");
                    ExportToPostEngineer(opts["input"]);
                    return 0;
                }
                if (command == "import")
                {
                    Require(opts, "output");
                    ImportFromPostEngineer(opts["output"]);
                    return 0;
                }
                if (command == "listen")
                {
                    Require(opts, "output-dir");
                    ListenForPostEngineer(opts["output-dir"]);
                    return 0;
                }

                throw new ArgumentException("Unknown command: " + args[0]);
            }
            catch (Exception ex)
            {
                Console.Error.WriteLine(ex.ToString());
                return 1;
            }
        }

        private static Assembly ResolveAssembly(object sender, ResolveEventArgs args)
        {
            var name = new AssemblyName(args.Name).Name + ".dll";
            if (!string.IsNullOrEmpty(_dhPath) &&
                string.Equals(Path.GetFileName(_dhPath), name, StringComparison.OrdinalIgnoreCase) &&
                File.Exists(_dhPath))
            {
                return Assembly.LoadFrom(_dhPath);
            }

            if (!string.IsNullOrEmpty(_dhPath))
            {
                var dir = Path.GetDirectoryName(_dhPath);
                var candidate = Path.Combine(dir, name);
                if (File.Exists(candidate))
                {
                    return Assembly.LoadFrom(candidate);
                }
            }

            return null;
        }

        private static void ExportToPostEngineer(string input)
        {
            var scene = ReadDhScene(input);
            var interaction = 模型交互.交互;
            interaction.ismax = true;
            interaction.功能响应 += delegate(object sender, 功能响应 e)
            {
                if (e.功能名 == "导出")
                {
                    var oldArgs = e.关联类 as object[];
                    var first = oldArgs != null && oldArgs.Length > 0 ? oldArgs[0] : null;
                    e.关联类 = new object[] { first, scene };
                }
                else if (e.功能名 == "专属导出")
                {
                    e.关联类 = scene;
                }
            };
            interaction.导出();
        }

        private static void ImportFromPostEngineer(string output)
        {
            场景数据 importedScene = null;
            var interaction = 模型交互.交互;
            interaction.ismax = true;
            interaction.功能响应 += delegate(object sender, 功能响应 e)
            {
                if (e.功能名 != "导入")
                {
                    return;
                }

                var args = e.关联类 as object[];
                if (args != null && args.Length > 1)
                {
                    importedScene = args[1] as 场景数据;
                }
                else
                {
                    importedScene = e.关联类 as 场景数据;
                }
            };
            interaction.导入();

            if (importedScene == null)
            {
                throw new InvalidOperationException("PE did not return DH.数据3D.场景数据.");
            }

            WriteDhScene(output, importedScene);
        }

        private static void ListenForPostEngineer(string outputDir)
        {
            Directory.CreateDirectory(outputDir);
            var stop = new ManualResetEvent(false);
            Console.CancelKeyPress += delegate(object sender, ConsoleCancelEventArgs e)
            {
                e.Cancel = true;
                stop.Set();
            };

            var interaction = 模型交互.交互;
            interaction.ismax = true;
            interaction.功能响应 += delegate(object sender, 功能响应 e)
            {
                if (e.功能名 != "导入")
                {
                    return;
                }

                场景数据 scene = null;
                var args = e.关联类 as object[];
                if (args != null && args.Length > 1)
                {
                    scene = args[1] as 场景数据;
                }
                else
                {
                    scene = e.关联类 as 场景数据;
                }

                if (scene == null)
                {
                    return;
                }

                var fileName = "incoming_" + DateTime.Now.ToString("yyyyMMdd_HHmmss_fff") + ".json";
                var path = Path.Combine(outputDir, fileName);
                WriteDhScene(path, scene);
                Console.WriteLine(path);
                Console.Out.Flush();
            };

            Console.WriteLine("Listening");
            Console.Out.Flush();
            stop.WaitOne();
        }

        private static 场景数据 ToDhScene(SceneDto dto)
        {
            var scene = new 场景数据();
            scene.用户数据 = dto.user_data;
            var nodes = new List<节点数据>();
            foreach (var node in dto.nodes)
            {
                var n = new 节点数据();
                n.名字 = node.name;
                n.用户数据 = node.user_data;
                n.世界矩阵 = node.world_matrix ?? IdentityMatrix3x4();
                n.关联数据 = node.mesh != null ? ToDhMesh(node.mesh) : null;
                n.材质 = node.material != null ? ToDhMaterial(node.material) : null;
                nodes.Add(n);
            }
            scene.节点集 = nodes.ToArray();
            return scene;
        }

        private static SceneDto FromDhScene(场景数据 scene)
        {
            var dto = new SceneDto();
            dto.user_data = scene.用户数据;
            if (scene.节点集 == null)
            {
                return dto;
            }

            foreach (var node in scene.节点集)
            {
                var n = new NodeDto();
                n.name = node.名字;
                n.user_data = node.用户数据;
                n.world_matrix = node.世界矩阵;
                n.mesh = FromDhMesh(node.关联数据 as 网格数据);
                n.material = FromDhMaterial(node.材质);
                dto.nodes.Add(n);
            }
            return dto;
        }

        private static 网格数据 ToDhMesh(MeshDto dto)
        {
            var mesh = new 网格数据(dto.vertices.Count, dto.faces.Count);
            mesh.重置法线();

            var channelCounts = new List<int>();
            foreach (var uv in dto.uv_layers)
            {
                channelCounts.Add(uv.coords.Count);
            }
            mesh.纹理各通道点数 = channelCounts.ToArray();

            for (var i = 0; i < dto.vertices.Count; i++)
            {
                var v = dto.vertices[i];
                mesh.设置点坐标(i, v[0], v[1], v[2]);
            }

            for (var i = 0; i < dto.faces.Count; i++)
            {
                var f = dto.faces[i];
                mesh.设置面(i, f[0], f[1], f[2]);

                for (var c = 0; c < dto.uv_layers.Count; c++)
                {
                    var uvFace = dto.uv_layers[c].faces[i];
                    mesh.设置纹理面(c, i, uvFace[0], uvFace[1], uvFace[2]);
                }
            }

            for (var i = 0; i < dto.normals.Count; i++)
            {
                var n = dto.normals[i];
                mesh.设置法线(i, n[0], n[1], n[2]);
            }

            for (var c = 0; c < dto.uv_layers.Count; c++)
            {
                var uv = dto.uv_layers[c];
                for (var i = 0; i < uv.coords.Count; i++)
                {
                    var p = uv.coords[i];
                    mesh.设置纹理(c, i, p[0], p[1]);
                }
            }

            mesh.边数 = dto.faces.Count * 3;
            mesh.重置光滑组();
            mesh.重置材质id();
            for (var i = 0; i < dto.faces.Count; i++)
            {
                mesh.设置边显示(i, 0, true);
                mesh.设置边显示(i, 1, true);
                mesh.设置边显示(i, 2, true);
                if (dto.material_ids != null && i < dto.material_ids.Count)
                {
                    mesh.设置面材质ID(i, dto.material_ids[i]);
                }
                if (dto.smooth_groups != null && i < dto.smooth_groups.Count)
                {
                    mesh.设置光滑组(i, dto.smooth_groups[i]);
                }
            }

            return mesh;
        }

        private static MeshDto FromDhMesh(网格数据 mesh)
        {
            if (mesh == null)
            {
                return null;
            }

            var dto = new MeshDto();
            for (var i = 0; i < mesh.点数; i++)
            {
                float x = 0, y = 0, z = 0;
                mesh.获取点坐标(i, ref x, ref y, ref z);
                dto.vertices.Add(new float[] { x, y, z });
            }

            for (var i = 0; i < mesh.面数; i++)
            {
                int a = 0, b = 0, c = 0;
                mesh.获取面(i, ref a, ref b, ref c);
                dto.faces.Add(new int[] { a, b, c });
                dto.material_ids.Add(mesh.获取面材质ID(i));
                dto.smooth_groups.Add(mesh.获取光滑组(i));
            }

            var allNormals = new List<float[]>();
            var normalCount = mesh.法线集 != null ? mesh.法线集.Length / 3 : mesh.面数 * 3;
            for (var i = 0; i < normalCount; i++)
            {
                float x = 0, y = 0, z = 0;
                mesh.获取法线(i, ref x, ref y, ref z);
                allNormals.Add(new float[] { x, y, z });
            }

            for (var i = 0; i < mesh.面数; i++)
            {
                int n1 = -1, n2 = -1, n3 = -1;
                try
                {
                    mesh.获取法线面(i, ref n1, ref n2, ref n3);
                }
                catch
                {
                    n1 = i * 3;
                    n2 = i * 3 + 1;
                    n3 = i * 3 + 2;
                }

                if (n1 < 0 || n2 < 0 || n3 < 0 ||
                    n1 >= allNormals.Count || n2 >= allNormals.Count || n3 >= allNormals.Count)
                {
                    n1 = i * 3;
                    n2 = i * 3 + 1;
                    n3 = i * 3 + 2;
                }

                dto.normals.Add(n1 < allNormals.Count ? allNormals[n1] : new float[] { 0, 0, 1 });
                dto.normals.Add(n2 < allNormals.Count ? allNormals[n2] : new float[] { 0, 0, 1 });
                dto.normals.Add(n3 < allNormals.Count ? allNormals[n3] : new float[] { 0, 0, 1 });
            }

            var counts = mesh.纹理各通道点数;
            if (counts != null)
            {
                for (var channel = 0; channel < counts.Length; channel++)
                {
                    var uv = new UvChannelDto();
                    uv.name = "UVMap" + (channel + 1).ToString();
                    for (var i = 0; i < counts[channel]; i++)
                    {
                        float u = 0, v = 0;
                        mesh.获取纹理(channel, i, ref u, ref v);
                        uv.coords.Add(new float[] { u, v });
                    }
                    for (var i = 0; i < mesh.面数; i++)
                    {
                        int a = 0, b = 0, c = 0;
                        mesh.获取纹理面(channel, i, ref a, ref b, ref c);
                        uv.faces.Add(new int[] { a, b, c });
                    }
                    dto.uv_layers.Add(uv);
                }
            }

            return dto;
        }

        private static 材质 ToDhMaterial(MaterialDto dto)
        {
            var mat = new 标准材质();
            mat.名称 = dto.name;
            mat.漫反射 = dto.diffuse;
            mat.环境光 = dto.ambient;
            mat.高光色 = dto.specular;
            mat.发光色 = dto.emission;
            mat.透明度 = dto.opacity;
            mat.漫反射贴图 = ToDhTexture(dto.diffuse_texture);
            mat.发光贴图 = ToDhTexture(dto.emission_texture);
            mat.透明度贴图 = ToDhTexture(dto.alpha_texture);
            mat.凹凸贴图 = ToDhTexture(dto.bump_texture);
            mat.高光贴图 = ToDhTexture(dto.specular_texture);
            mat.AO贴图 = ToDhTexture(dto.orm_texture ?? dto.ao_texture);
            return mat;
        }

        private static MaterialDto FromDhMaterial(材质 mat)
        {
            if (mat == null)
            {
                return null;
            }

            var dto = new MaterialDto();
            dto.name = mat.名称;
            var standard = mat as 标准材质;
            if (standard != null)
            {
                dto.diffuse = standard.漫反射;
                dto.ambient = standard.环境光;
                dto.specular = standard.高光色;
                dto.emission = standard.发光色;
                dto.opacity = standard.透明度;
                dto.diffuse_texture = FromDhTexture(standard.漫反射贴图);
                dto.emission_texture = FromDhTexture(standard.发光贴图);
                dto.alpha_texture = FromDhTexture(standard.透明度贴图);
                dto.bump_texture = FromDhTexture(standard.凹凸贴图);
                dto.specular_texture = FromDhTexture(standard.高光贴图);
                dto.ao_texture = FromDhTexture(standard.AO贴图);
                var basisTexture = FirstTexture(
                    dto.diffuse_texture,
                    dto.ao_texture,
                    dto.bump_texture,
                    dto.specular_texture,
                    dto.emission_texture,
                    dto.alpha_texture
                );
                dto.orm_texture = TextureLooksLike(dto.ao_texture, "OcclusionRoughnessMetallic", "ORM", "RoughnessMetallic")
                    ? dto.ao_texture
                    : FindSiblingTexture(basisTexture, "OcclusionRoughnessMetallic", "ORM", "RoughnessMetallic");
                if (dto.bump_texture == null)
                {
                    dto.bump_texture = FindSiblingTexture(basisTexture, "Normal");
                }
                if (dto.diffuse_texture == null || !TextureLooksLike(dto.diffuse_texture, "BaseColor", "Diffuse", "Albedo"))
                {
                    var foundDiffuse = FindSiblingTexture(FirstTexture(dto.diffuse_texture, dto.orm_texture, basisTexture), "BaseColor", "Diffuse", "Albedo");
                    if (foundDiffuse != null)
                    {
                        dto.diffuse_texture = foundDiffuse;
                    }
                }
            }
            return dto;
        }

        private static 贴图 ToDhTexture(TextureDto dto)
        {
            if (dto == null)
            {
                return null;
            }

            var tex = new 位图贴图();
            tex.名称 = dto.name;
            tex.文件名 = dto.filename;
            tex.纹理通道 = dto.channel;
            tex.U位移 = dto.u_offset;
            tex.V位移 = dto.v_offset;
            tex.U平铺 = dto.u_tiling == 0 ? 1 : dto.u_tiling;
            tex.V平铺 = dto.v_tiling == 0 ? 1 : dto.v_tiling;
            tex.旋转 = dto.rotation;
            return tex;
        }

        private static TextureDto FromDhTexture(贴图 tex)
        {
            var bmp = tex as 位图贴图;
            if (bmp == null)
            {
                return null;
            }

            return new TextureDto
            {
                name = bmp.名称,
                filename = ResolveTexturePath(bmp.文件名),
                channel = bmp.纹理通道,
                u_offset = bmp.U位移,
                v_offset = bmp.V位移,
                u_tiling = bmp.U平铺,
                v_tiling = bmp.V平铺,
                rotation = bmp.旋转
            };
        }

        private static TextureDto FirstTexture(params TextureDto[] textures)
        {
            foreach (var texture in textures)
            {
                if (texture != null && !string.IsNullOrEmpty(texture.filename))
                {
                    return texture;
                }
            }
            return null;
        }

        private static bool TextureLooksLike(TextureDto texture, params string[] tokens)
        {
            if (texture == null)
            {
                return false;
            }

            var text = ((texture.filename ?? string.Empty) + " " + (texture.name ?? string.Empty));
            foreach (var token in tokens)
            {
                if (text.IndexOf(token, StringComparison.OrdinalIgnoreCase) >= 0)
                {
                    return true;
                }
            }
            return false;
        }

        private static string TexturePrefix(string fileName)
        {
            var stem = Path.GetFileNameWithoutExtension(fileName) ?? string.Empty;
            var tokens = new string[]
            {
                "BaseColor",
                "Diffuse",
                "Albedo",
                "Normal",
                "OcclusionRoughnessMetallic",
                "RoughnessMetallic",
                "ORM"
            };
            var index = stem.Length;
            foreach (var token in tokens)
            {
                var found = stem.IndexOf(token, StringComparison.OrdinalIgnoreCase);
                if (found >= 0 && found < index)
                {
                    index = found;
                }
            }
            return stem.Substring(0, index).TrimEnd(' ', '_', '-', '.').ToLowerInvariant();
        }

        private static TextureDto FindSiblingTexture(TextureDto basis, params string[] tokens)
        {
            if (basis == null || string.IsNullOrEmpty(basis.filename))
            {
                return null;
            }

            try
            {
                var dir = Path.GetDirectoryName(basis.filename);
                if (string.IsNullOrEmpty(dir) || !Directory.Exists(dir))
                {
                    return null;
                }

                var basisPrefix = TexturePrefix(basis.filename);
                string bestFile = null;
                var bestScore = -1;
                foreach (var file in Directory.GetFiles(dir))
                {
                    var name = Path.GetFileNameWithoutExtension(file);
                    foreach (var token in tokens)
                    {
                        if (name.IndexOf(token, StringComparison.OrdinalIgnoreCase) >= 0)
                        {
                            var score = 0;
                            if (!string.IsNullOrEmpty(basisPrefix) && name.ToLowerInvariant().StartsWith(basisPrefix))
                            {
                                score += 100;
                            }
                            if (string.Equals(Path.GetFullPath(file), Path.GetFullPath(basis.filename), StringComparison.OrdinalIgnoreCase))
                            {
                                score += 10;
                            }
                            if (score > bestScore)
                            {
                                bestFile = file;
                                bestScore = score;
                            }
                        }
                    }
                }

                if (!string.IsNullOrEmpty(bestFile))
                {
                    return new TextureDto
                    {
                        name = Path.GetFileNameWithoutExtension(bestFile),
                        filename = Path.GetFullPath(bestFile),
                        channel = basis.channel,
                        u_offset = basis.u_offset,
                        v_offset = basis.v_offset,
                        u_tiling = basis.u_tiling,
                        v_tiling = basis.v_tiling,
                        rotation = basis.rotation
                    };
                }
            }
            catch
            {
            }

            return null;
        }

        private static string ResolveTexturePath(string fileName)
        {
            if (string.IsNullOrEmpty(fileName))
            {
                return fileName;
            }

            try
            {
                if (Path.IsPathRooted(fileName) && File.Exists(fileName))
                {
                    return Path.GetFullPath(fileName);
                }

                var cacheDir = DH.路径.目录路径.外部缓存交互目录;
                if (!string.IsNullOrEmpty(cacheDir))
                {
                    var candidate = Path.Combine(cacheDir, fileName);
                    if (File.Exists(candidate))
                    {
                        return Path.GetFullPath(candidate);
                    }

                    candidate = Path.Combine(cacheDir, Path.GetFileName(fileName));
                    if (File.Exists(candidate))
                    {
                        return Path.GetFullPath(candidate);
                    }
                }
            }
            catch
            {
            }

            return fileName;
        }

        private static float[] IdentityMatrix3x4()
        {
            return new float[] { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
        }

        // Deserialize directly into typed DTOs, one node at a time. Never retain
        // a whole-file string, JSON DOM, or scene-sized collection of DTOs.
        private static 场景数据 ReadDhScene(string path)
        {
            var scene = new 场景数据();
            var nodes = new List<节点数据>();
            var serializer = new JsonSerializer();
            bool foundNodes = false;
            using (var stream = new StreamReader(path, Encoding.UTF8, true, 65536))
            using (var reader = new JsonTextReader(stream))
            {
                reader.DateParseHandling = DateParseHandling.None;
                if (!reader.Read() || reader.TokenType != JsonToken.StartObject)
                    throw new InvalidDataException("Expected scene object.");
                while (reader.Read() && reader.TokenType != JsonToken.EndObject)
                {
                    if (reader.TokenType != JsonToken.PropertyName)
                        throw new InvalidDataException("Expected scene property.");
                    string property = (string)reader.Value;
                    if (!reader.Read()) throw new InvalidDataException("Truncated scene.");
                    if (property == "nodes")
                    {
                        if (foundNodes || reader.TokenType != JsonToken.StartArray)
                            throw new InvalidDataException("Expected one nodes array.");
                        foundNodes = true;
                        while (reader.Read() && reader.TokenType != JsonToken.EndArray)
                        {
                            if (reader.TokenType != JsonToken.StartObject)
                                throw new InvalidDataException("Expected node object.");
                            nodes.Add(ReadDhNode(reader, serializer));
                        }
                        if (reader.TokenType != JsonToken.EndArray)
                            throw new InvalidDataException("Truncated nodes array.");
                    }
                    else if (property == "user_data")
                        scene.用户数据 = serializer.Deserialize<string>(reader);
                    else reader.Skip();
                }
                if (reader.TokenType != JsonToken.EndObject || !foundNodes)
                    throw new InvalidDataException("Incomplete scene.");
                if (reader.Read()) throw new InvalidDataException("Trailing JSON content.");
            }
            scene.节点集 = nodes.ToArray();
            Console.Error.WriteLine("Model bridge: input_bytes={0}, nodes={1}, peak_working_set_bytes={2}",
                new FileInfo(path).Length, nodes.Count, Process.GetCurrentProcess().PeakWorkingSet64);
            return scene;
        }

        private static 节点数据 ReadDhNode(JsonTextReader reader, JsonSerializer serializer)
        {
            var dto = serializer.Deserialize<NodeDto>(reader);
            var node = new 节点数据();
            node.名字 = dto.name;
            node.用户数据 = dto.user_data;
            node.世界矩阵 = dto.world_matrix ?? IdentityMatrix3x4();
            node.关联数据 = dto.mesh != null ? ToDhMesh(dto.mesh) : null;
            node.材质 = dto.material != null ? ToDhMaterial(dto.material) : null;
            return node;
        }

        private static void WriteDhScene(string path, 场景数据 scene)
        {
            var serializer = new JsonSerializer();
            using (var stream = new StreamWriter(path, false, new UTF8Encoding(false), 65536))
            using (var writer = new JsonTextWriter(stream))
            {
                writer.WriteStartObject();
                writer.WritePropertyName("user_data");
                writer.WriteValue(scene.用户数据);
                writer.WritePropertyName("nodes");
                writer.WriteStartArray();
                if (scene.节点集 != null)
                    foreach (var node in scene.节点集)
                        serializer.Serialize(writer, new NodeDto {
                            name = node.名字, user_data = node.用户数据,
                            world_matrix = node.世界矩阵,
                            mesh = FromDhMesh(node.关联数据 as 网格数据),
                            material = FromDhMaterial(node.材质)
                        });
                writer.WriteEndArray();
                writer.WriteEndObject();
            }
        }

        private static Dictionary<string, string> ParseArgs(string[] args)
        {
            var dict = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
            for (var i = 1; i < args.Length; i++)
            {
                var arg = args[i];
                if (!arg.StartsWith("--"))
                {
                    continue;
                }

                var key = arg.Substring(2);
                if (i + 1 < args.Length && !args[i + 1].StartsWith("--"))
                {
                    dict[key] = args[++i];
                }
                else
                {
                    dict[key] = "true";
                }
            }
            return dict;
        }

        private static void Require(Dictionary<string, string> opts, string key)
        {
            if (!opts.ContainsKey(key) || string.IsNullOrEmpty(opts[key]))
            {
                throw new ArgumentException("Missing --" + key);
            }
        }

        private static void PrintUsage()
        {
            Console.WriteLine("PEBlenderBridge export --input scene.json --dh D:\\\\path\\\\DH.dll");
            Console.WriteLine("PEBlenderBridge import --output scene.json --dh D:\\\\path\\\\DH.dll");
            Console.WriteLine("PEBlenderBridge listen --output-dir incoming --dh D:\\\\path\\\\DH.dll");
        }
    }
}
