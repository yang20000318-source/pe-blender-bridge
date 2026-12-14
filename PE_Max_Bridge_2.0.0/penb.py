from contextlib import contextmanager
"""PE Native Bridge v1 static mesh file codec (Windows x64, little-endian)."""
from array import array
import math
import os
import struct

TEXTURE_KEYS = ('diffuse_texture', 'bump_texture', 'orm_texture')
TEXTURE_NAME_KEYS = tuple(key + '_name' for key in TEXTURE_KEYS)
MAGIC = b'PENBRG1\0'
LIMIT = 100_000_000


def _vector(handle, kind, values):
    values = array(kind, values)
    if kind == 'f' and not all(map(math.isfinite, values)):
        raise ValueError('网格包含非有限数据')
    handle.write(struct.pack('<Q', len(values)))
    values.tofile(handle)


def _write_material(handle, material):
    handle.write(struct.pack('<I', int(bool(material))))
    if not material:
        return
    rgba = material['rgba']
    if len(rgba) != 4 or not all(0 <= c <= 1 for c in rgba):
        raise ValueError('材质颜色无效')
    handle.write(struct.pack('<4f', *rgba))
    texts = [material.get('name') or '']
    for key in TEXTURE_KEYS:
        texts.extend((material.get(key) or '', material.get(key + '_name') or ''))
    for text in texts:
        encoded = text.encode('utf-8')
        if '\0' in text or len(encoded) > 32768:
            raise ValueError('材质名称或贴图路径无效')
        handle.write(struct.pack('<I', len(encoded)) + encoded)


def write_package_steps(handle, nodes):
    if not 0 < len(nodes) <= 100000:
        raise ValueError('没有可导出的网格，或网格对象数量超限')
    version = (5 if any(n.get('submaterials') for n in nodes)
               else 3 if any(n.get('material') for n in nodes) else 1)
    handle.write(MAGIC + struct.pack('<II', version, len(nodes)))
    for index, node in enumerate(nodes):
        yield 0.55 + 0.4 * index / len(nodes), "打包模型与材质"
        mesh = node['mesh']
        vertices, faces = mesh['vertices'], mesh['faces']
        normals = mesh.get('normals', [])
        layers = mesh.get('uv_layers', [])[:1]
        if not vertices or not 0 < len(faces) <= LIMIT:
            raise ValueError(node['name'] + '：没有有效三角面')
        if normals and len(normals) != 3 * len(faces):
            raise ValueError('面角法线数量无效')
        if layers and len(layers[0]['faces']) != len(faces):
            raise ValueError('UV 面数量无效')
        # PE stores normals and UV per vertex. Only split actual attribute seams;
        # never weld distinct source indices, even when their coordinates coincide.
        remap, points, ns, uvs, indices = {}, [], [], [], []
        for fi, face in enumerate(faces):
            if len(face) != 3 or len(set(face)) != 3:
                raise ValueError('需要索引不重复的三角面')
            uv_face = layers[0]['faces'][fi] if layers else ()
            if layers and len(uv_face) != 3:
                raise ValueError('UV 三角面无效')
            for ci, vi in enumerate(face):
                if not 0 <= vi < len(vertices):
                    raise ValueError('顶点索引超出范围')
                normal = tuple(normals[3 * fi + ci]) if normals else ()
                uv = ()
                if layers:
                    coords, ui = layers[0]['coords'], uv_face[ci]
                    if not 0 <= ui < len(coords):
                        raise ValueError('UV 索引超出范围')
                    uv = tuple(coords[ui])
                key = (vi, normal, uv)
                idx = remap.get(key)
                if idx is None:
                    if len(vertices[vi]) != 3 or (normals and len(normal) != 3) or (layers and len(uv) != 2):
                        raise ValueError('网格向量维数无效')
                    idx = remap[key] = len(points) // 3
                    points.extend(vertices[vi]); ns.extend(normal); uvs.extend(uv)
                indices.append(idx)
        used = {key[0] for key in remap}
        for i, vertex in enumerate(vertices):
            if i not in used:
                points.extend(vertex)
                if normals:
                    ns.extend((0, 0, 1))
                if layers:
                    uvs.extend((0, 0))
        name = node['name'].encode('gb18030', errors='replace')
        if len(name) > 1024 * 1024 or len(points) // 3 > LIMIT:
            raise ValueError('网格超限')
        mat = tuple(node['world_matrix'])
        if len(mat) != 12 or not all(map(math.isfinite, mat)):
            raise ValueError('世界矩阵无效')
        handle.write(struct.pack('<I', len(name)) + name)
        handle.write(struct.pack('<4i', len(points) // 3, len(layers), 0, len(faces)))
        handle.write(struct.pack('<16f', *mat[:3], 0, *mat[3:6], 0, *mat[6:9], 0, *mat[9:], 1))
        for kind, values in (('f', points), ('f', ns), ('f', uvs), ('f', []), ('I', indices)):
            _vector(handle, kind, values)

        if version >= 2:
            _write_material(handle, node.get('material'))
        if version == 5:
            materials = node.get('submaterials', ())
            handle.write(struct.pack('<I', len(materials)))
            if materials:
                slots = node['face_slots']
                if len(materials) > 255 or len(slots) != len(faces) or any(
                        not 1 <= slot <= len(materials) for slot in slots):
                    raise ValueError('逐面子材质索引无效')
                for material in materials:
                    _write_material(handle, material)
                handle.write(bytes(slots))


def write_package(handle, nodes):
    for _ in write_package_steps(handle, nodes):
        pass


def iter_nodes(path):
    with open_nodes(path) as (_, nodes):
        yield from nodes


@contextmanager
def open_nodes(path):
    with open(path, 'rb') as handle:
        yield handle, read_nodes(handle)


def native_path(value):
    for root in (b'/scene/model/', b'/scene/modules/main/model/'):
        if value.startswith(root):
            parts = tuple(value[len(root):].decode('gb18030', errors='replace').split('/'))
            if all(part and part not in ('.', '..') and '\0' not in part for part in parts):
                return (root, *parts)
    return None


def reconnect_mesh(mesh):
    """Recover manifold edges split by PENB's shared position/normal/UV index."""
    vertices, faces = mesh['vertices'], mesh['faces']
    layers = mesh.get('uv_layers', ())
    normals = mesh.get('normals', ())
    vertex_parent = list(range(len(vertices)))
    uv_parents = [list(range(len(layer['coords']))) for layer in layers]

    def root(parents, index):
        while parents[index] != index:
            parents[index] = parents[parents[index]]
            index = parents[index]
        return index

    def join(parents, a, b):
        if a == b:
            return
        a, b = root(parents, a), root(parents, b)
        if a < b:
            parents[b] = a
        else:
            parents[a] = b

    edges = {}
    for fi, face in enumerate(faces):
        for ci, a in enumerate(face):
            ni = (ci + 1) % 3
            b = face[ni]
            pa, pb = vertices[a], vertices[b]
            if pa != pb:
                edge = (pa, pb) if pa < pb else (pb, pa)
                sides = edges.setdefault(edge, [])
                if len(sides) < 5:
                    sides.append((fi, ci, ni, a, b))

    def faces_connect(first, second):
        fi, ai, bi, a, b = first
        fj, cj, dj, c, d = second
        return (vertices[a] == vertices[d] and vertices[b] == vertices[c]
                and vertices[faces[fi][(bi + 1) % 3]] != vertices[faces[fj][(dj + 1) % 3]])

    def same_surface(first, second):
        fi, ai, bi, _, _ = first
        fj, cj, dj, _, _ = second
        return all(sum(a * b for a, b in zip(normals[3 * fi + i], normals[3 * fj + j])) > 0
                   for i, j in ((ai, dj), (bi, cj)))

    def stitch(first, second):
        fi, ai, bi, a, b = first
        fj, cj, dj, c, d = second
        join(vertex_parent, a, d)
        join(vertex_parent, b, c)
        for layer, parents in zip(layers, uv_parents):
            uv_a, uv_b = layer['faces'][fi][ai], layer['faces'][fi][bi]
            uv_c, uv_d = layer['faces'][fj][cj], layer['faces'][fj][dj]
            coords = layer['coords']
            if coords[uv_a] == coords[uv_d] and coords[uv_b] == coords[uv_c]:
                join(parents, uv_a, uv_d)
                join(parents, uv_b, uv_c)

    for sides in edges.values():
        if len(sides) == 2 and faces_connect(*sides):
            stitch(*sides)
        elif len(sides) == 4 and normals:
            # Double-sided PE meshes have two coincident edges with opposing normals.
            # Connect only when each side identifies exactly one reciprocal partner.
            partners = [[j for j, other in enumerate(sides)
                         if j != i and faces_connect(side, other) and same_surface(side, other)]
                        for i, side in enumerate(sides)]
            for i, candidates in enumerate(partners):
                if len(candidates) == 1:
                    j = candidates[0]
                    if i < j and partners[j] == [i]:
                        stitch(sides[i], sides[j])

    def compact(values, indices, parents):
        ids = [0] * len(values)
        order = []
        # Every union points to a lower index, whose compact ID is already known.
        for index, source in enumerate(parents):
            if source == index:
                ids[index] = len(order)
                order.append(values[index])
            else:
                ids[index] = ids[source]
        return order, [(ids[a], ids[b], ids[c]) for a, b, c in indices]

    positions, triangles = compact(vertices, faces, vertex_parent)
    if any(a == b or b == c or c == a for a, b, c in triangles):
        positions, triangles = vertices, faces
    stitched_layers = []
    for layer, parents in zip(layers, uv_parents):
        coords, uv_faces = compact(layer['coords'], layer['faces'], parents)
        stitched_layers.append(dict(layer, coords=coords, faces=uv_faces))
    return dict(mesh, vertices=positions, faces=triangles, uv_layers=stitched_layers)


def read_nodes(handle):
    size = os.fstat(handle.fileno()).st_size

    def read(count):
        data = handle.read(count)
        if len(data) != count:
            raise ValueError('网格包提前结束')
        return data

    def unpack(fmt):
        return struct.unpack(fmt, read(struct.calcsize(fmt)))

    def vector(kind, count, optional=False):
        actual, = unpack('<Q')
        if actual != count and not (optional and actual == 0):
            raise ValueError('网格数组尺寸不匹配')
        if actual > (size - handle.tell()) // 4:
            raise ValueError('网格包提前结束')
        values = array(kind)
        values.fromfile(handle, actual)
        if kind == 'f' and not all(map(math.isfinite, values)):
            raise ValueError('网格包含非有限数据')
        return values

    def rows(values, kind, width):
        return list(struct.iter_unpack('<' + kind * width, values))

    def read_material(version):
        present, = unpack('<I')
        if present not in (0, 1):
            raise ValueError('无效的材质标记')
        if not present:
            return None
        rgba = unpack('<4f')
        if not all(0 <= c <= 1 for c in rgba):
            raise ValueError('无效的材质颜色')
        mat_data = {'rgba': rgba}
        keys = ('name', *TEXTURE_KEYS)
        for key in keys:
            length, = unpack('<I')
            if length > 32768:
                raise ValueError('材质文本过长')
            text = read(length).decode('utf-8')
            if '\0' in text:
                raise ValueError('材质文本无效')
            mat_data[key] = text
            if version >= 3 and key != 'name':
                length, = unpack('<I')
                if length > 32768:
                    raise ValueError('贴图名称过长')
                texture_name = read(length).decode('utf-8')
                if '\0' in texture_name:
                    raise ValueError('贴图名称无效')
                mat_data[key + '_name'] = texture_name
        return mat_data

    if read(8) != MAGIC:
        raise ValueError('不是 PE Native Bridge 网格包')
    version, count = unpack('<II')
    if version not in (1, 2, 3, 4, 6) or not 0 < count <= 100000:
        raise ValueError('网格包版本或对象数无效')
    have_meshes = False
    for _ in range(count):
        length, = unpack('<I')
        if length > 1024 * 1024:
            raise ValueError('对象名过长')
        source_name = read(length)
        path = native_path(source_name)
        name = path[-1] if path else source_name.decode('gb18030', errors='replace').replace('/', '_').replace('\\', '_')
        v, paths, comp, f = unpack('<4i')
        if not (0 < v <= LIMIT and 0 < f <= LIMIT and 0 <= paths <= 8 and 0 <= comp <= 4):
            raise ValueError('网格包尺寸无效')
        mat = unpack('<16f')
        if not all(map(math.isfinite, mat)):
            raise ValueError('世界矩阵无效')
        verts = rows(vector('f', v * 3), 'f', 3)
        normals = rows(vector('f', v * 3, optional=True), 'f', 3)
        uv = memoryview(vector('f', v * paths * 2))
        vector('f', v * comp)
        ids = vector('I', f * 3)
        if max(ids) >= v:
            raise ValueError('顶点索引超出范围')
        # Some PE importers leave zero-area faces with repeated vertex indices.
        triangles = rows(ids, 'I', 3)
        kept = [i for i, (a, b, c) in enumerate(triangles) if a != b and b != c and c != a]
        faces = [triangles[i] for i in kept]
        # The PE SDK returns each channel as a contiguous array of UV pairs.
        uv_layers = [{'name': 'UVMap' if i == 0 else f'UVMap_{i + 1}',
                      'coords': rows(uv[2 * i * v:2 * (i + 1) * v], 'f', 2), 'faces': faces}
                     for i in range(paths)]
        mesh = {'vertices': verts, 'faces': faces,
                'normals': [normals[i] for face in faces for i in face] if normals else [],
                'uv_layers': uv_layers}
        node = {'name': name, 'world_matrix': [mat[i] for i in (0,1,2,4,5,6,8,9,10,12,13,14)], 'mesh': mesh}
        if path:
            node['pe_path'] = path
        if version >= 2:
            material = read_material(version)
            if material is not None:
                node['material'] = material
        if version == 6:
            slots, = unpack('<I')
            if slots > 255:
                raise ValueError('子材质数量超限')
            if slots:
                materials = [read_material(version) for _ in range(slots)]
                assignments = read(f)
                if max(assignments) > slots:
                    raise ValueError('逐面子材质索引无效')
                selected = [assignments[i] for i in kept]
                if 0 in selected:
                    materials.append(node.get('material'))
                    selected = [slot or len(materials) for slot in selected]
                node['submaterials'] = materials
                mesh['material_ids'] = selected
        if faces:
            have_meshes = True
            yield node
    if not have_meshes:
        raise ValueError('模型包没有可导入的三角面')
    if version in (4, 6):
        count, = unpack('<I')
        if count > 100000:
            raise ValueError('父节点数量超限')
        seen = set()
        for _ in range(count):
            length, = unpack('<I')
            if not 0 < length <= 1024 * 1024:
                raise ValueError('父节点路径长度无效')
            path = native_path(read(length))
            if path is None or path in seen:
                raise ValueError('父节点路径无效或重复')
            seen.add(path)
            mat = unpack('<16f')
            if not all(map(math.isfinite, mat)) or mat[15] != 1:
                raise ValueError('父节点世界矩阵无效')
            yield {'pe_path': path, 'pe_ancestor': True,
                   'world_matrix': [mat[i] for i in (0,1,2,4,5,6,8,9,10,12,13,14)]}
    if handle.read(1):
        raise ValueError('网格包包含多余数据')
