using System;
using System.IO;
using Autodesk.Max;

namespace PE.MaxBridge
{
    public static class NativeMeshWriter
    {
        public static uint Create(string encoded)
        {
            using (var reader = new BinaryReader(new MemoryStream(Convert.FromBase64String(encoded))))
            {
                int vertexCount = reader.ReadInt32();
                int faceCount = reader.ReadInt32();
                int mapCount = reader.ReadInt32();
                bool hasNormals = reader.ReadBoolean();
                if (vertexCount <= 0 || faceCount <= 0 || mapCount < 0 || mapCount > 8 ||
                    12L * vertexCount + 14L * faceCount > reader.BaseStream.Length - reader.BaseStream.Position)
                {
                    throw new InvalidDataException("Invalid mesh dimensions.");
                }

                IGlobal api = GlobalInterface.Instance;
                ITriObject tri = api.CreateNewTriObject();
                try
                {
                    IMesh mesh = tri.Mesh;
                    if (!mesh.SetNumVerts(vertexCount, false, false) || !mesh.SetNumFaces(faceCount, false, false))
                        throw new InvalidOperationException("3ds Max could not allocate the mesh.");

                    for (int i = 0; i < vertexCount; ++i)
                        mesh.SetVert(i, reader.ReadSingle(), reader.ReadSingle(), reader.ReadSingle());

#if !MAX2026
                    var faces = mesh.Faces;
#endif
                    for (int i = 0; i < faceCount; ++i)
                    {
#if MAX2026
                        IFace face = mesh.GetFace(i);
#else
                        IFace face = faces[i];
#endif
                        face.SetVerts(ReadIndex(reader, vertexCount), ReadIndex(reader, vertexCount),
                                      ReadIndex(reader, vertexCount));
                        face.SetEdgeVisFlags(EdgeVisibility.Vis, EdgeVisibility.Vis, EdgeVisibility.Vis);
                        face.SmGroup = 0;
                        face.MatID = reader.ReadUInt16();
                    }

                    if (mapCount > 0)
                        mesh.SetNumMaps(mapCount + 1, false);
                    for (int channel = 1; channel <= mapCount; ++channel)
                        WriteMap(reader, mesh, channel, faceCount);

                    mesh.InvalidateTopologyCache();
                    mesh.InvalidateGeomCache();
                    mesh.BuildBoundingBox();
                    if (hasNormals)
                        WriteNormals(reader, mesh, faceCount);

                    if (reader.BaseStream.Position != reader.BaseStream.Length)
                        throw new InvalidDataException("Unexpected data after the mesh.");

                    IINode node = api.COREInterface.CreateObjectNode(tri);
                    if (node == null)
                        throw new InvalidOperationException("3ds Max could not create a mesh node.");
                    return node.Handle;
                }
                catch
                {
                    tri.DeleteMe();
                    throw;
                }
            }
        }

        public static string ReadCornerNormals(uint handle, int faceCount)
        {
            IINode node = GlobalInterface.Instance.COREInterface.GetINodeByHandle(handle);
            var tri = node == null ? null : node.ObjectRef as ITriObject;
            IMeshNormalSpec normals = tri == null ? null : tri.Mesh.SpecifiedNormals;
            if (normals == null || normals.NumFaces != faceCount || normals.NumNormals == 0)
                return "";

            using (var stream = new MemoryStream(checked(faceCount * 36)))
            using (var writer = new BinaryWriter(stream))
            {
                for (int face = 0; face < faceCount; ++face)
                {
                    for (int corner = 0; corner < 3; ++corner)
                    {
                        int index = normals.GetNormalIndex(face, corner);
                        if (index < 0 || index >= normals.NumNormals)
                            return "";
                        IPoint3 direction = normals.Normal(index);
                        writer.Write(direction.X);
                        writer.Write(direction.Y);
                        writer.Write(direction.Z);
                    }
                }
                return Convert.ToBase64String(stream.GetBuffer(), 0, (int)stream.Length);
            }
        }

        private static int ReadIndex(BinaryReader reader, int count)
        {
            int index = reader.ReadInt32();
            if (index < 0 || index >= count)
                throw new InvalidDataException("Mesh index is out of range.");
            return index;
        }

        private static void WriteMap(BinaryReader reader, IMesh mesh, int channel, int faceCount)
        {
            int count = reader.ReadInt32();
            if (count <= 0 || 8L * count + 12L * faceCount > reader.BaseStream.Length - reader.BaseStream.Position)
                throw new InvalidDataException("Invalid UV dimensions.");
            mesh.SetMapSupport(channel, true);
            mesh.SetNumMapVerts(channel, count, false);
            if (mesh.GetNumMapVerts(channel) != count)
                throw new InvalidOperationException("3ds Max could not allocate UV coordinates.");

            var vertices = mesh.MapVerts(channel);
            for (int i = 0; i < count; ++i)
                vertices[i].Set(reader.ReadSingle(), reader.ReadSingle(), 0);

            var faces = mesh.MapFaces(channel);
            for (int i = 0; i < faceCount; ++i)
                faces[i].SetTVerts(ReadIndex(reader, count), ReadIndex(reader, count), ReadIndex(reader, count));
        }

        private static void WriteNormals(BinaryReader reader, IMesh mesh, int faceCount)
        {
            if (36L * faceCount > reader.BaseStream.Length - reader.BaseStream.Position)
                throw new InvalidDataException("Invalid normal dimensions.");
            mesh.SpecifyNormals();
            IMeshNormalSpec normals = mesh.SpecifiedNormals;
            normals.SetParent(mesh);
            int count = checked(faceCount * 3);
            if (!normals.SetNumFaces(faceCount) || !normals.SetNumNormals(count))
                throw new InvalidOperationException("3ds Max could not allocate explicit normals.");

            for (int face = 0; face < faceCount; ++face)
            {
                IMeshNormalFace normalFace = normals.Face(face);
                for (int corner = 0; corner < 3; ++corner)
                {
                    int index = face * 3 + corner;
                    normals.Normal(index).Set(reader.ReadSingle(), reader.ReadSingle(), reader.ReadSingle());
                    normalFace.SpecifyNormalID(corner, index);
                }
            }
            normals.SetAllExplicit(true);
            normals.CheckNormals();
        }
    }
}
