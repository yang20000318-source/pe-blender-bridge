# PostEngineer Native Bridge for 3ds Max 2023 / 2026 (embedded Python / pymxs).
from __future__ import annotations
import ctypes, hashlib, json, os, struct, sys, traceback
from array import array
from base64 import b64decode, b64encode
from contextlib import contextmanager
from ctypes import wintypes
from itertools import chain, islice
from pathlib import Path
from uuid import uuid4

HERE=Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))
import penb
from pymxs import redraw, runtime as rt
try:
    from PySide6 import QtCore, QtGui, QtWidgets
    from shiboken6 import isValid
except ImportError:
    from PySide2 import QtCore, QtGui, QtWidgets
    from shiboken2 import isValid
INBOX=Path(os.environ.get('LOCALAPPDATA',str(Path.home())))/'PE3dsMaxNativeInbox'
ORM_APPDATA = 0x50454F52
CLASS='PENativeBridgeConfirmReceiver_2'; TITLE='PE Native Bridge Confirm'; MAGIC=0x50454E32
_TOOLBAR = None
_TOOLBAR_ACTION = None
_TIMER = None
_BUSY = False
_PROMPTED = set()
_IMPORTED = set()
_BUTTONS_NAME = 'PEMaxBridgeButtons'
_FALLBACK_TOOLBAR_NAME = 'PEMaxBridgeTopToolbar'

def _v(v): return (float(v.x),float(v.y),float(v.z))
def _pe(v): x,y,z=_v(v); return (x,z,-y)
def _transform(node):
    tm=node.transform
    return [*(_pe(tm.row1)),*(_pe(tm.row2)),*(_pe(tm.row3)),*(_pe(tm.row4))]


def _hierarchy_name(node, leaf):
    parts = [leaf]
    parent = node.parent
    while parent is not None:
        parts.append(str(parent.name))
        parent = parent.parent
    return '/'.join(part.replace('/', '_').replace('\\', '_') for part in reversed(parts))


def _max_transform(values):
    return rt.matrix3(*(rt.point3(values[i], -values[i + 2], values[i + 1])
                        for i in (0, 3, 6, 9)))


def _corner_normals(mesh, face, transform):
    # Normals use the transpose of the object-to-world linear transform.
    rows = (_v(transform.row1), _v(transform.row2), _v(transform.row3))
    result = []
    for normal in rt.meshop.getFaceRNormals(mesh, face):
        world = _v(normal)
        local = tuple(sum(a * b for a, b in zip(world, row)) for row in rows)
        length = max(1e-20, sum(x * x for x in local) ** .5)
        result.append(tuple(x / length for x in local))
    return result


def _explicit_normals(node, mesh, face_count):
    if not len(node.modifiers):
        writer = _native_mesh_writer()
        if writer is not None:
            encoded = writer.ReadCornerNormals(node.handle, face_count)
            if encoded:
                directions = struct.iter_unpack('<3f', b64decode(encoded))
                return {face: list(islice(directions, 3)) for face in range(1, face_count + 1)}
        return {}
    if rt.classOf(node.modifiers[0]) != rt.Edit_Normals:
        return {}
    modifier = node.modifiers[0]
    selected = list(rt.selection)
    previous_mode = rt.getCommandPanelTaskMode()
    previous_object = rt.modPanel.getCurrentObject()
    try:
        rt.select(node)
        rt.setCommandPanelTaskMode(mode=rt.Name('modify'))
        rt.modPanel.setCurrentObject(modifier, node=node)
        if modifier.GetNumFaces(node=node) != face_count:
            return {}
        normals = {}
        for face in range(1, face_count + 1):
            if modifier.GetFaceDegree(face, node=node) != 3:
                continue
            indices = tuple(int(i) for i in _v(rt.getFace(mesh, face)))
            mapped = {modifier.GetVertexID(face, corner, node=node):
                      modifier.GetNormalID(face, corner, node=node) for corner in (1, 2, 3)}
            if all(index in mapped for index in indices):
                normals[face] = [_v(modifier.GetNormal(mapped[index], node=node)) for index in indices]
        return normals
    finally:
        rt.select(selected)
        if previous_mode == rt.Name('modify') and previous_object is not None and len(selected) == 1:
            rt.modPanel.setCurrentObject(previous_object, node=selected[0])
        rt.setCommandPanelTaskMode(mode=previous_mode)

def _bitmap_path(m):
    if m is None:return ''
    for p in ('filename','fileName','bitmap'):
        try:
            x=getattr(m,p)
            if isinstance(x,str) and os.path.isfile(x):return os.path.abspath(x)
        except Exception:pass
    return ''
def _map(mat, names):
    for name in names:
        if not rt.isProperty(mat, name):
            continue
        texmap = getattr(mat, name)
        if texmap and rt.classOf(texmap) == rt.Normal_Bump:
            texmap = texmap.normal_map
        if texmap and rt.classOf(texmap) == rt.RGB_Multiply and rt.getAppData(texmap, ORM_APPDATA):
            texmap = texmap.map1
        path = _bitmap_path(texmap)
        if path:
            return path, str(getattr(texmap, 'name', '') or Path(path).stem)
    return '', ''


def _material(mat):
    if mat is None:return None
    try:
        c = mat.base_color if rt.isProperty(mat, 'base_color') else mat.diffuse
        rgba = (float(c.r)/255, float(c.g)/255, float(c.b)/255, 1.)
    except Exception:rgba=(.8,.8,.8,1.)
    d={'name':str(getattr(mat,'name','Material')),'rgba':rgba}
    slots = (
        ('diffuse_texture', ('base_color_map', 'diffuseMap', 'baseColorMap')),
        ('bump_texture', ('normalMap', 'bump_map', 'bumpMap')),
        ('orm_texture', ('ormMap', 'occlusionRoughnessMetallicMap')),
    )
    for key,names in slots:
        path,name=_map(mat,names)
        if path:d[key]=path;d[key+'_name']=name
    orm = rt.getAppData(mat, ORM_APPDATA)
    if orm and rt.isProperty(mat, 'roughness_map') and rt.isProperty(mat, 'metalness_map'):
        source, label, roughness, metalness = json.loads(str(orm))
        if (os.path.isfile(source) and _bitmap_path(mat.roughness_map) == roughness
                and _bitmap_path(mat.metalness_map) == metalness):
            d.update(orm_texture=source, orm_texture_name=label)
    return d

def _node_records(node, submaterials=False):
    mesh=rt.snapshotAsMesh(node); nv=int(rt.getNumVerts(mesh)); nf=int(rt.getNumFaces(mesh))
    if not nv or not nf:
        return []
    # snapshotAsMesh supplies world-space vertices. PENB stores local vertices
    # and applies the node transform separately.
    transform = node.transform
    world_to_local = rt.inverse(transform)
    verts = [_v(rt.getVert(mesh, i + 1) * world_to_local) for i in range(nv)]
    explicit = _explicit_normals(node, mesh, nf)
    try:uvcoords=[_v(rt.getTVert(mesh,i+1))[:2] for i in range(int(rt.getNumTVerts(mesh)))]; hasuv=bool(uvcoords)
    except Exception:uvcoords=[];hasuv=False
    mat = node.material
    is_multi = mat is not None and rt.classOf(mat) == rt.MultiMaterial
    sub = {}
    if is_multi:
        for material_id, material in zip(mat.materialIDList, mat.materialList):
            sub.setdefault(int(material_id), material)
    groups={}
    ordered_faces = []
    for fi in range(1,nf+1):
        f=rt.getFace(mesh,fi); face=(int(f.x)-1,int(f.y)-1,int(f.z)-1)
        if len(set(face))<3:continue
        try:mid=int(rt.getFaceMatID(mesh,fi))
        except Exception:mid=1
        mid = mid if is_multi else 1
        entry = (fi - 1, face, mid)
        groups.setdefault(mid, []).append(entry)
        ordered_faces.append(entry)

    def record(name, triangles, material):
        lookup={};uvlookup={};vout=[];fout=[];nouts=[];uvout=[];ufaces=[]
        for fi,face,_ in triangles:
            fnew=[];unew=[]
            for ci,vi in enumerate(face):
                if vi not in lookup:lookup[vi]=len(vout);vout.append(verts[vi])
                fnew.append(lookup[vi])
            normals = explicit.get(fi + 1)
            nouts.extend(normals if normals is not None else _corner_normals(mesh, fi + 1, transform))
            fout.append(fnew)
            if hasuv:
                tf=rt.getTVFace(mesh,fi+1)
                for raw in (tf.x,tf.y,tf.z):
                    ui=int(raw)-1
                    if ui not in uvlookup:uvlookup[ui]=len(uvout);uvout.append(uvcoords[ui])
                    unew.append(uvlookup[ui])
                ufaces.append(unew)
        layers = [{'name': 'UVMap', 'coords': uvout, 'faces': ufaces}] if ufaces else []
        return {'name': _hierarchy_name(node, name), 'world_matrix': _transform(node),
                'mesh': {'vertices': vout, 'faces': fout, 'normals': nouts, 'uv_layers': layers},
                'material': _material(material)}

    if submaterials and len(groups) > 1:
        if len(groups) > 255:
            raise ValueError(f'{node.name}：PE 单网格最多支持 255 个已使用的子材质')
        slots = {mid: index for index, mid in enumerate(groups, 1)}
        combined = record(str(node.name), ordered_faces, None)
        combined['submaterials'] = [_material(sub.get(mid)) for mid in slots]
        combined['face_slots'] = [slots[mid] for _, _, mid in ordered_faces]
        return [combined]

    return [record(str(node.name) if len(groups) == 1 else f'{node.name}_Mat{mid:02d}',
                   triangles, sub.get(mid) if is_multi else mat)
            for mid, triangles in groups.items()]

def _find_receiver():
    u=ctypes.WinDLL('user32',use_last_error=True);f=u.FindWindowExW;f.argtypes=(wintypes.HWND,wintypes.HWND,wintypes.LPCWSTR,wintypes.LPCWSTR);f.restype=wintypes.HWND
    h=f(None,None,CLASS,TITLE)
    if h and f(None,h,CLASS,TITLE):raise RuntimeError('检测到多个目标 PE，请只保留一个。')
    return h


def _supports_submaterials(hwnd):
    user32 = ctypes.WinDLL('user32', use_last_error=True)
    query = user32.SendMessageTimeoutW
    query.argtypes = (wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM,
                      wintypes.UINT, wintypes.UINT, ctypes.POINTER(ctypes.c_size_t))
    query.restype = ctypes.c_ssize_t
    capability = ctypes.c_size_t()
    return bool(query(hwnd, 0x8000 + 82, 0, 0, 0x22, 1000, ctypes.byref(capability))
                and capability.value == 5)


def _send(h,path):
    class CDS(ctypes.Structure):_fields_=[('dwData',ctypes.c_size_t),('cbData',wintypes.DWORD),('lpData',ctypes.c_void_p)]
    u=ctypes.WinDLL('user32',use_last_error=True);text=ctypes.create_unicode_buffer(str(path));cds=CDS(MAGIC,ctypes.sizeof(text),ctypes.addressof(text));res=ctypes.c_size_t()
    fn=u.SendMessageTimeoutW;fn.argtypes=(wintypes.HWND,wintypes.UINT,wintypes.WPARAM,ctypes.POINTER(CDS),wintypes.UINT,wintypes.UINT,ctypes.POINTER(ctypes.c_size_t));fn.restype=ctypes.c_ssize_t
    if not fn(h,0x4A,0,ctypes.byref(cds),0x22,2000,ctypes.byref(res)):raise RuntimeError('PE 未响应；检查插件和两端权限。')
    if res.value!=1:raise RuntimeError('PE 没有接受模型包，可能有待处理请求。')

class _Cancelled(Exception):
    pass


@contextmanager
def _progress(title):
    global _BUSY
    dialog = QtWidgets.QProgressDialog('', '取消', 0, 100, _max_main_window())
    dialog.setWindowTitle(title)
    dialog.setWindowModality(QtCore.Qt.WindowModal)
    dialog.setMinimumDuration(0)
    dialog.setAutoClose(False)
    dialog.setAutoReset(False)

    def update(percent, stage, cancellable=True):
        dialog.setLabelText(f'{stage} · {percent}%')
        if not cancellable:
            dialog.setCancelButton(None)
        dialog.setValue(percent)
        QtWidgets.QApplication.processEvents()
        if cancellable and dialog.wasCanceled():
            raise _Cancelled()

    _BUSY = True
    try:
        dialog.show()
        yield update
    finally:
        dialog.close()
        dialog.deleteLater()
        _BUSY = False


def export_to_pe():
    if _BUSY:
        return
    owner = _max_main_window()
    selection = list(rt.selection)
    if not selection:
        QtWidgets.QMessageBox.warning(owner, 'PE 原生互导', '请先选择模型。')
        return
    path = None
    notified = False
    stage = '查找 PE'
    try:
        with _progress('发送到 PE') as update:
            update(0, stage)
            receiver = _find_receiver()
            if not receiver:
                raise RuntimeError('未找到已启动并加载原生互导插件的 PE。')
            submaterials = _supports_submaterials(receiver)
            nodes = []
            for index, obj in enumerate(selection):
                stage = f'读取 Max 模型 {index + 1}/{len(selection)}：{obj.name}'
                update(5 + 50 * index // len(selection), stage)
                nodes.extend(_node_records(obj, submaterials=submaterials))
            if not nodes:
                raise ValueError('所选对象没有有效三角面。')
            path = Path(os.environ.get('TEMP', str(Path.home()))) / f'PENativeOffer_{uuid4().hex}.penb'
            with path.open('wb') as stream:
                for value, stage in penb.write_package_steps(stream, nodes):
                    update(int(100 * value), stage)
            stage = '通知 PE 接收'
            update(97, stage)
            notified = True
            _send(receiver, path)
            update(100, '已提交给 PE', cancellable=False)
    except _Cancelled:
        return
    except Exception as exc:
        detail = _operation_error('send', stage, path)
        QtWidgets.QMessageBox.critical(owner, '发送到 PE 失败', f'{stage}\n{exc}{detail}')
        return
    finally:
        if path is not None and not notified:
            try:
                path.unlink(missing_ok=True)
            except OSError:
                _operation_error('send', '清理未发送的模型包', path)
    QtWidgets.QMessageBox.information(owner, 'PE 原生互导', '已发送模型，请在 PE 确认导入。')

def _bitmap(path, name, linear=False):
    bitmap = rt.Bitmaptexture(filename=path)
    if linear:
        bitmap.bitmap = rt.openBitmap(path, gamma=1.0)
    bitmap.name = name or Path(path).stem
    return bitmap


def _split_orm(path):
    content = Path(path).read_bytes()
    cache = INBOX.parent / 'PE3dsMaxNativeBridge' / 'orm' / hashlib.sha256(content).hexdigest()
    channels = [cache / (name + '.png') for name in ('AO', 'Roughness', 'Metalness')]
    if all(channel.is_file() for channel in channels):
        return channels
    image = QtGui.QImage.fromData(content).convertToFormat(QtGui.QImage.Format_RGBA8888)
    if image.isNull():
        raise ValueError(f'无法读取 ORM 贴图：{path}')
    cache.mkdir(parents=True, exist_ok=True)
    width, height = image.width(), image.height()
    bits = image.constBits()
    if hasattr(bits, 'setsize'):
        bits.setsize(image.bytesPerLine() * height)
    pixels = bytes(bits)
    for index, channel in enumerate(channels):
        # RGBA8888 uses four bytes per pixel with no row padding.
        gray = pixels[index::4]
        result = QtGui.QImage(gray, width, height, width, QtGui.QImage.Format_Grayscale8)
        output = QtCore.QSaveFile(str(channel))
        if not output.open(QtCore.QIODevice.WriteOnly) or not result.save(output, 'PNG') or not output.commit():
            raise IOError(f'无法缓存 ORM 通道：{channel}')
    return channels


def _make_mat(d):
    if not d:
        return None
    mat = rt.PhysicalMaterial()
    mat.name = d.get('name') or 'PE_Material'
    color = d.get('rgba', (.8, .8, .8, 1.))
    mat.base_color = rt.color(*(round(max(0, min(1, value)) * 255) for value in color[:3]))
    base = d.get('diffuse_texture')
    if base and os.path.isfile(base):
        mat.base_color_map = _bitmap(base, d.get('diffuse_texture_name'))
        mat.base_color_map_on = True
    normal = d.get('bump_texture')
    if normal and os.path.isfile(normal):
        bump = rt.Normal_Bump()
        bump.normal_map = _bitmap(normal, d.get('bump_texture_name'), linear=True)
        mat.bump_map = bump
        mat.bump_map_on = True
    orm = d.get('orm_texture')
    if orm and os.path.isfile(orm):
        ao, roughness, metalness = map(str, _split_orm(orm))
        name = d.get('orm_texture_name') or Path(orm).stem
        mat.roughness_map = _bitmap(roughness, name + ' / Roughness', linear=True)
        mat.roughness_map_on = True
        mat.metalness_map = _bitmap(metalness, name + ' / Metalness', linear=True)
        mat.metalness_map_on = True
        if mat.base_color_map:
            multiply = rt.RGB_Multiply()
            multiply.name = 'PE AO Multiply'
            multiply.map1 = mat.base_color_map
            multiply.map2 = _bitmap(ao, name + ' / AO', linear=True)
            multiply.alphaFrom = 0
            rt.setAppData(multiply, ORM_APPDATA, 'PE')
            mat.base_color_map = multiply
        rt.setAppData(mat, ORM_APPDATA, json.dumps([os.path.abspath(orm), name, roughness, metalness]))
    return mat

def _native_mesh_writer():
    major = rt.maxVersion()[0] // 1000
    assembly = HERE / f'PEMaxMeshWriter_{major}.dll'
    if not assembly.is_file():
        return None
    rt.dotNet.loadAssembly(str(assembly))
    return rt.dotNetClass('PE.MaxBridge.NativeMeshWriter')


def _create_native_mesh(writer, mesh, face_materials):
    vertices, faces = mesh['vertices'], mesh['faces']
    layers, normals = mesh.get('uv_layers', ()), mesh.get('normals', ())
    data = bytearray(struct.pack('<iii?', len(vertices), len(faces), len(layers), bool(normals)))
    data.extend(array('f', chain.from_iterable(vertices)).tobytes())
    triangle = struct.Struct('<3iH')
    for (a, b, c), material in zip(faces, face_materials):
        data.extend(triangle.pack(a, b, c, material - 1))
    for layer in layers:
        data.extend(struct.pack('<i', len(layer['coords'])))
        data.extend(array('f', chain.from_iterable(layer['coords'])).tobytes())
        data.extend(array('i', chain.from_iterable(layer['faces'])).tobytes())
    if normals:
        data.extend(array('f', chain.from_iterable(normals)).tobytes())
    handle = writer.Create(b64encode(data).decode('ascii'))
    return rt.maxOps.getNodeByHandle(handle)


# The MaxScript writers handle Max versions without a matching SDK assembly.
_RECEIVE_WRITERS = """
(
    local writeMapVerts, writeMapFaces, writeNormals, writeMaterialIDs
    fn writeMapVerts obj channel offset points = (
        for i = 1 to points.count do meshop.setMapVert obj channel (offset + i) points[i]
    )
    fn writeMapFaces obj channel offset indices = (
        for i = 1 to indices.count do meshop.setMapFace obj channel (offset + i) indices[i]
    )
    fn writeNormals obj modifier faceOffset points assigned = (
        local i = 1
        for faceIndex = (faceOffset + 1) to (faceOffset + points.count / 3) do (
            for corner = 1 to 3 do (
                local normalID = modifier.GetNormalID faceIndex corner node:obj
                if not assigned[normalID] do (
                    local direction = points[i]
                    modifier.SetNormal normalID &direction node:obj
                    assigned[normalID] = true
                )
                i += 1
            )
        )
    )
    fn writeMaterialIDs obj offset slots = (
        for i = 1 to slots.count do setFaceMatID obj (offset + i) slots[i]
    )
    #(writeMapVerts, writeMapFaces, writeNormals, writeMaterialIDs)
)
"""

# A multiple of three keeps normal batches aligned to triangle faces.
_RECEIVE_BATCH_SIZE = 6144


def _receive_chunks(values):
    for offset in range(0, len(values), _RECEIVE_BATCH_SIZE):
        yield offset, values[offset:offset + _RECEIVE_BATCH_SIZE]


def _apply_normals(obj, normals, write_normals):
    modifier = rt.Edit_Normals()
    rt.select(obj)
    rt.addModifier(obj, modifier)
    rt.modPanel.setCurrentObject(modifier, node=obj)
    count = modifier.GetNumNormals(node=obj)
    if not count:
        raise RuntimeError(f'{obj.name}：Max 未能初始化面角法线')
    # Set the explicit and specified flags together before writing directions.
    if not modifier.MakeExplicit(selection=rt.execute(f'#{{1..{count}}}'), node=obj):
        raise RuntimeError(f'{obj.name}：Max 未能将面角法线标记为显式')
    assigned = rt.execute('#{}')
    assigned.count = count
    point = rt.point3
    with redraw(False):
        for offset, batch in _receive_chunks(normals):
            write_normals(obj, modifier, offset // 3,
                          rt.Array(*(point(*normal) for normal in batch)), assigned)


def _apply_uv(obj, layers, write_map_verts, write_map_faces):
    if not layers:
        return
    point = rt.point3
    rt.meshop.setNumMaps(obj, len(layers) + 1, keep=True)
    for channel, layer in enumerate(layers, 1):
        rt.meshop.setMapSupport(obj, channel, True)
        rt.meshop.setNumMapVerts(obj, channel, len(layer['coords']))
        for offset, batch in _receive_chunks(layer['coords']):
            write_map_verts(obj, channel, offset, rt.Array(*(point(u, v, 0) for u, v in batch)))
        for offset, batch in _receive_chunks(layer['faces']):
            write_map_faces(obj, channel, offset,
                            rt.Array(*(point(a + 1, b + 1, c + 1) for a, b, c in batch)))
    rt.update(obj)


def _restore_hierarchy(meshes, ancestors, created):
    by_path = {}
    part_links = []
    for path, parts in meshes.items():
        if len(parts) == 1:
            by_path[path] = parts[0]
            continue
        group = rt.Point(name=path[-1], cross=True, box=False)
        created.append(group)
        group.transform = parts[0].transform
        by_path[path] = group
        for index, part in enumerate(parts, 1):
            part.name = f'{path[-1]}_Part{index:02d}'
            part_links.append((part, group))
    for path in meshes:
        while len(path) > 2:
            parent_path = path[:-1]
            if parent_path not in by_path:
                group = rt.Point(name=parent_path[-1], cross=True, box=False)
                created.append(group)
                if parent_path in ancestors:
                    group.transform = _max_transform(ancestors[parent_path])
                by_path[parent_path] = group
            path = parent_path
    links = [(child, by_path[path[:-1]])
             for path, child in sorted(by_path.items(), key=lambda pair: len(pair[0]))
             if len(path) > 2]
    poses = [(child, parent, child.transform) for child, parent in links + part_links]
    # Link parent nodes before their children and restore each world pose.
    for child, parent, pose in poses:
        child.parent = parent
        child.transform = pose


def _mesh_batches(nodes):
    batches = {}
    for index, item in enumerate(nodes):
        if item.get('pe_ancestor'):
            continue
        mesh = item['mesh']
        path = item.get('pe_path', index)
        # An identical world matrix lets parts share a local frame without altering transforms.
        key = (path, tuple(item.get('world_matrix') or ()), len(mesh.get('uv_layers', ())),
               bool(mesh.get('normals')))
        batches.setdefault(key, []).append(item)
    return batches.values()


def _merge_parts(parts):
    if len(parts) == 1:
        part = parts[0]
        mesh = part['mesh']
        return (penb.reconnect_mesh(mesh), part.get('submaterials') or [part.get('material')],
                mesh.get('material_ids') or [1] * len(mesh['faces']))
    vertices, faces, normals = [], [], []
    layers = [{'coords': [], 'faces': []} for _ in parts[0]['mesh'].get('uv_layers', ())]
    face_materials, materials = [], []
    slot_by_material = {}
    for part in parts:
        mesh = part['mesh']
        offset = len(vertices)
        vertices.extend(mesh['vertices'])
        faces.extend(tuple(i + offset for i in f) for f in mesh['faces'])
        normals.extend(mesh.get('normals', ()))
        for target, layer in zip(layers, mesh.get('uv_layers', ())):
            uv_offset = len(target['coords'])
            target['coords'].extend(layer['coords'])
            target['faces'].extend(tuple(i + uv_offset for i in f) for f in layer['faces'])
        remap = []
        for material in part.get('submaterials') or [part.get('material')]:
            key = json.dumps(material, sort_keys=True)
            if key not in slot_by_material:
                materials.append(material)
                slot_by_material[key] = len(materials)
            remap.append(slot_by_material[key])
        local_ids = mesh.get('material_ids')
        face_materials.extend([remap[i - 1] for i in local_ids] if local_ids else [remap[0]] * len(mesh['faces']))
    mesh = penb.reconnect_mesh({'vertices': vertices, 'faces': faces, 'normals': normals, 'uv_layers': layers})
    return mesh, materials, face_materials


def _assign_materials(obj, materials, face_materials, write_material_ids=None):
    if len(materials) == 1:
        if materials[0]:
            obj.material = _make_mat(materials[0])
        return
    multi = rt.MultiMaterial(numsubs=len(materials))
    for index, data in enumerate(materials):
        multi.materialList[index] = _make_mat(data) or _make_mat({'name': 'PE_Default'})
    obj.material = multi
    if write_material_ids is not None:
        for offset, batch in _receive_chunks(face_materials):
            write_material_ids(obj, offset, rt.Array(*batch))


def _import(path, update=None):
    def report(percent, stage):
        if update is not None:
            update(percent, stage)

    report(0, '读取 PE 模型包')
    if isinstance(path, (str, os.PathLike)):
        size = Path(path).stat().st_size
        nodes = []
        with penb.open_nodes(path) as (stream, records):
            for item in records:
                nodes.append(item)
                report(35 * stream.tell() // size, f'读取 PE 模型包 · {len(nodes)} 条记录')
    else:
        nodes = list(path)
    created = []
    imported = []
    meshes_by_path = {}
    ancestors = {item['pe_path']: item['world_matrix'] for item in nodes if item.get('pe_ancestor')}
    pending_normals = []
    previous_selection = list(rt.selection)
    try:
        writer = _native_mesh_writer()
        write_material_ids = None
        if writer is None:
            write_map_verts, write_map_faces, write_normals, write_material_ids = rt.execute(_RECEIVE_WRITERS)
            point = rt.point3
        batches = _mesh_batches(nodes)
        for index, parts in enumerate(batches):
            report(35 + 40 * index // len(batches), f'创建模型和材质 {index + 1}/{len(batches)}')
            item = parts[0]
            m, materials, face_materials = _merge_parts(parts)
            if writer is None:
                obj = rt.mesh(vertices=[point(*v) for v in m['vertices']],
                              faces=[point(a + 1, b + 1, c + 1) for a, b, c in m['faces']])
            else:
                obj = _create_native_mesh(writer, m, face_materials)
            created.append(obj)
            imported.append(obj)
            obj.name = item['name'] or 'PE_Object'
            if writer is None:
                _apply_uv(obj, m.get('uv_layers', ()), write_map_verts, write_map_faces)
                if m.get('normals'):
                    pending_normals.append((obj, m['normals']))
            a = item.get('world_matrix') or [1,0,0,0,1,0,0,0,1,0,0,0]
            obj.transform = _max_transform(a)
            _assign_materials(obj, materials, face_materials, write_material_ids)
            if item.get('pe_path'):
                meshes_by_path.setdefault(item['pe_path'], []).append(obj)
        report(76, '还原节点层级')
        _restore_hierarchy(meshes_by_path, ancestors, created)
        if pending_normals:
            previous_mode = rt.getCommandPanelTaskMode()
            try:
                rt.setCommandPanelTaskMode(mode=rt.Name('modify'))
                for index, (obj, normals) in enumerate(pending_normals):
                    report(80 + 17 * index // len(pending_normals),
                           f'还原面角法线 {index + 1}/{len(pending_normals)}')
                    _apply_normals(obj, normals, write_normals)
                    rt.collapseStack(obj)
            finally:
                rt.setCommandPanelTaskMode(mode=previous_mode)
        report(98, '刷新 Max 场景')
        if imported:
            rt.select(imported)
        return imported
    except Exception:
        for obj in reversed(created):
            try:
                rt.delete(obj)
            except Exception:
                pass
        rt.select(previous_selection)
        raise


def _operation_error(operation, stage, path):
    from datetime import datetime
    log = INBOX.parent / 'PE3dsMaxNativeBridge' / f'{operation}.log'
    try:
        log.parent.mkdir(parents=True, exist_ok=True)
        with log.open('a', encoding='utf-8') as f:
            f.write(f'\n{datetime.now().isoformat()} [{stage}] {path or ""}\n{traceback.format_exc()}')
        return f'\n详细日志：{log}'
    except OSError:
        print(traceback.format_exc())
        return ''


def _claim_offer(path):
    # Each PE transfer has a unique GUID. Exclusive creation also arbitrates
    # between two Max processes watching the same inbox.
    _PROMPTED.add(path.name)
    try:
        path.with_suffix('.asked').touch(exist_ok=False)
    except FileExistsError:
        return False
    except OSError:
        _operation_error('receive', '记录提示状态失败，可手动接收', path)
        return False
    return path.is_file() and not path.with_suffix('.imported').exists()


def _manual_packages():
    candidates = []
    for p in INBOX.glob('PEToMax_*.penb'):
        if p.name in _IMPORTED or p.with_suffix('.imported').exists():
            continue
        try:
            candidates.append((p.stat().st_mtime_ns, p))
        except OSError:
            continue
    return [p for _, p in sorted(candidates, reverse=True)]


def receive_from_pe(path=None):
    if _BUSY:
        return
    owner = _max_main_window()
    if path is None:
        files = _manual_packages()
        if not files:
            QtWidgets.QMessageBox.information(owner,'PE 原生互导','没有待接收模型。请先在 PE 选择「发送到 3ds Max」。')
            return
        path = files[0]
        _claim_offer(path)  # Manual retries are allowed even after a dismissal.
    stage = '读取 PE 模型包'
    try:
        with _progress('接收 PE 模型') as update:
            def receive_progress(percent, label):
                nonlocal stage
                stage = label
                update(percent, label)
            nodes = _import(path, receive_progress)
            update(100, 'Max 导入完成', cancellable=False)
    except _Cancelled:
        return
    except Exception as exc:
        detail = _operation_error('receive', stage, path)
        QtWidgets.QMessageBox.critical(owner, '接收 PE 模型失败',
                                       f'{stage}\n{exc}\n收件包已保留。{detail}')
        return
    _PROMPTED.add(Path(path).name)
    _IMPORTED.add(Path(path).name)
    path = Path(path)
    try:
        path.unlink(missing_ok=True)
    except OSError as e:
        detail = _operation_error('receive', '清理已导入的收件包', path)
        try:
            path.with_suffix('.imported').touch()
        except OSError:
            pass
        QtWidgets.QMessageBox.warning(owner,'PE 原生互导',f'已导入 {len(nodes)} 个网格，但未能删除收件包。请勿重复导入。\n{e}{detail}')
        return
    try:
        path.with_suffix('.asked').unlink(missing_ok=True)
    except OSError:
        pass
    QtWidgets.QMessageBox.information(owner,'PE 原生互导',f'已接收 {len(nodes)} 个网格。')

def _poll():
    if _TOOLBAR is None or _BUSY:
        return
    files=sorted(INBOX.glob('PEToMax_*.penb'))
    names = {p.name for p in files}
    _PROMPTED.intersection_update(names)
    _IMPORTED.intersection_update(names)
    p=next((p for p in files if p.name not in _PROMPTED and _claim_offer(p)),None)
    if p:
        # A modal Qt dialog runs a nested event loop; don't poll again inside it.
        _TIMER.stop()
        try:
            if _confirm_offer(p) == QtWidgets.QMessageBox.Yes:
                receive_from_pe(p)
        finally:
            _TIMER.start()

def _max_main_window():
    try:
        import qtmax
        return qtmax.GetQMaxMainWindow()
    except (ImportError, AttributeError, RuntimeError):
        return None


class _CenteredOffer(QtWidgets.QMessageBox):
    def showEvent(self, event):
        super().showEvent(event)
        QtCore.QTimer.singleShot(0, self._center_on_owner)

    def _center_on_owner(self):
        owner = self.parentWidget()
        if owner is not None and self.isVisible():
            offset = owner.frameGeometry().center() - self.frameGeometry().center()
            self.move(self.pos() + offset)


def _offer_dialog(path):
    owner = _max_main_window() or _TOOLBAR
    box = _CenteredOffer(owner)
    box.setWindowTitle('收到 PE 模型')
    box.setIcon(QtWidgets.QMessageBox.Question)
    box.setText(f'收到模型包：{path.stem}\n是否导入到当前 Max 场景？')
    box.setStandardButtons(QtWidgets.QMessageBox.Yes | QtWidgets.QMessageBox.No)
    box.setDefaultButton(QtWidgets.QMessageBox.No)
    return box


def _confirm_offer(path):
    box = _offer_dialog(path)
    try:
        return box.exec() if hasattr(box, 'exec') else box.exec_()
    finally:
        box.deleteLater()


def _button_groups(window):
    for host in window.findChildren(QtWidgets.QToolBar):
        for action in host.actions():
            widget = host.widgetForAction(action)
            if widget is not None and widget.objectName() == _BUTTONS_NAME:
                yield host, action, widget


def _detach_buttons(host, action, widget):
    for timer in widget.findChildren(QtCore.QTimer):
        timer.stop()
    widget.hide()
    host.removeAction(action)
    if isValid(action):
        action.deleteLater()
    if host.objectName() == _FALLBACK_TOOLBAR_NAME and not host.actions():
        host.hide()


def show():
    global _TOOLBAR, _TOOLBAR_ACTION, _TIMER
    window = _max_main_window()
    if window is None or not window.isVisible():
        return
    INBOX.mkdir(parents=True, exist_ok=True)
    host = window.findChild(QtWidgets.QToolBar, 'Chaos Scatter Toolbar')
    if host is None or window.toolBarArea(host) != QtCore.Qt.TopToolBarArea or not host.isVisible():
        host = window.findChild(QtWidgets.QToolBar, _FALLBACK_TOOLBAR_NAME)
        if host is None:
            host = QtWidgets.QToolBar('PE 互导', window)
            host.setObjectName(_FALLBACK_TOOLBAR_NAME)
            host.setMovable(False)
            host.setFloatable(False)
            window.addToolBar(QtCore.Qt.TopToolBarArea, host)
        host.show()

    # Max may invalidate a Python QAction wrapper while the toolbar still owns
    # the button widget. Recover the action from its host and remove old groups.
    current = None
    for owner, action, widget in list(_button_groups(window)):
        if owner is host and widget is _TOOLBAR:
            current = action
        else:
            _detach_buttons(owner, action, widget)
    if current is not None:
        _TOOLBAR_ACTION = current
        _TOOLBAR.show()
        return

    _remove_toolbar()
    content = QtWidgets.QWidget(host)
    content.setObjectName(_BUTTONS_NAME)
    layout = QtWidgets.QHBoxLayout(content)
    layout.setContentsMargins(5, 0, 2, 0)
    layout.setSpacing(4)
    for text, tooltip, action in (
        ('PE 发送', '发送选中的静态模型到 PE', lambda: export_to_pe()),
        ('PE 接收', '接收 PE 发送的静态模型', lambda: receive_from_pe()),
    ):
        button = QtWidgets.QToolButton(content)
        button.setText(text)
        button.setToolTip(tooltip)
        button.setAccessibleName(tooltip)
        button.setToolButtonStyle(QtCore.Qt.ToolButtonTextOnly)
        button.setFixedSize(54, 28)
        button.clicked.connect(lambda _checked=False, invoke=action: invoke())
        layout.addWidget(button)
    _TOOLBAR_ACTION = host.addWidget(content)
    _TOOLBAR = content
    host.show()
    _TOOLBAR.show()
    _TIMER = QtCore.QTimer(content)
    _TIMER.setInterval(750)
    _TIMER.timeout.connect(_poll)
    _TIMER.start()


def _remove_toolbar():
    global _TOOLBAR, _TOOLBAR_ACTION, _TIMER
    widget, timer = _TOOLBAR, _TIMER
    _TOOLBAR = _TOOLBAR_ACTION = _TIMER = None
    if timer is not None and isValid(timer):
        timer.stop()
    if widget is not None and isValid(widget):
        host = widget.parentWidget()
        if isinstance(host, QtWidgets.QToolBar):
            for action in host.actions():
                if host.widgetForAction(action) is widget:
                    _detach_buttons(host, action, widget)
                    break

if __name__=='__main__':show()
