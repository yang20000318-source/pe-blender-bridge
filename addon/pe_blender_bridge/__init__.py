bl_info = {
    "name": "PostEngineer Bridge",
    "author": "YY",
    "version": (2, 0, 8),
    "blender": (3, 3, 0),
    "location": "View3D > Sidebar > PE Bridge",
    "description": "Exchange mesh scene data between Blender and PostEngineer through PENB or legacy DH.dll",
    "category": "Import-Export",
}

import json
import gc
import hashlib
import os
import shutil
import subprocess
import tempfile
import time
import math
from contextvars import ContextVar
import itertools
import textwrap
import importlib
import sys
from pathlib import Path

import bpy
from bpy.props import BoolProperty, EnumProperty, IntProperty, StringProperty
from bpy_extras.io_utils import ExportHelper, ImportHelper
from mathutils import Matrix


_pevc_spec = importlib.util.spec_from_file_location(__name__ + ".pevc", Path(__file__).with_name("pevc.py"))
pevc = importlib.util.module_from_spec(_pevc_spec)
_pevc_spec.loader.exec_module(pevc)
pevc.ADDON_ID = __name__
_penb_spec = importlib.util.spec_from_file_location(__name__ + ".penb", Path(__file__).with_name("penb.py"))
penb = importlib.util.module_from_spec(_penb_spec)
_penb_spec.loader.exec_module(penb)


DEFAULT_DH_DLL = ""
DEFAULT_TEXTURE_CACHE_DIR = str(Path(tempfile.gettempdir()) / "pe_blender_texture_cache")
DEFAULT_VERTEX_CACHE_DIR = r"D:\ruanjian\平台\PE-win-x64-202608051630-develop\Data"
LISTENER_PROCESS = None
LISTENER_DIR = None
LISTENER_SEEN = set()
LISTENER_LAST_ERROR = ""
LISTENER_STARTED_AT = 0.0
LISTENER_SUPPRESS_UNTIL = 0.0
IMPORT_DIALOG_ACTIVE = False


def addon_prefs():
    return bpy.context.preferences.addons[__name__].preferences


def default_bridge_exe():
    for name in ("PEBlenderBridge_v5.exe", "PEBlenderBridge_v4.exe", "PEBlenderBridge_v3.exe", "PEBlenderBridge_v2.exe"):
        bridge = Path(__file__).with_name(name)
        if bridge.exists():
            return str(bridge)
    return str(Path(__file__).with_name("PEBlenderBridge.exe"))


def candidate_dh_paths():
    candidates = [
        Path(__file__).with_name("DH.dll"),
        Path(default_bridge_exe()).with_name("DH.dll"),
        Path(r"D:\ruanjian\平台\PE-win-x64-202606231023\DH.dll"),
        Path(r"D:\ruanjian\平台\PE-win-x64-202606231023\Plugins\DH.dll"),
        Path(r"D:\ruanjian\3ds Max 2023\DH.dll"),
    ]

    for parent in (Path(r"D:\ruanjian"), Path(r"C:\Program Files"), Path(r"C:\Program Files (x86)")):
        if not parent.exists():
            continue
        try:
            for child in parent.iterdir():
                if not child.is_dir():
                    continue
                name = child.name.lower()
                if "pe-win-x64" in name or "postengineer" in name:
                    candidates.append(child / "DH.dll")
                    candidates.append(child / "Plugins" / "DH.dll")
        except OSError:
            pass

    unique = []
    seen = set()
    for path in candidates:
        text = str(path)
        key = text.lower()
        if key not in seen:
            seen.add(key)
            unique.append(text)
    return unique


def resolve_dh_dll():
    try:
        prefs = addon_prefs()
        pref = prefs.dh_dll.strip() if prefs.dh_dll else ""
    except Exception:
        pref = ""

    if pref:
        path = bpy.path.abspath(pref)
        if os.path.exists(path):
            return path

    for candidate in candidate_dh_paths():
        if os.path.exists(candidate):
            return candidate

    return bpy.path.abspath(pref) if pref else ""


def texture_cache_dir():
    try:
        prefs = addon_prefs()
        value = prefs.texture_cache_dir.strip() if prefs.texture_cache_dir else ""
    except Exception:
        value = ""
    path = Path(bpy.path.abspath(value)) if value else Path(DEFAULT_TEXTURE_CACHE_DIR)
    path.mkdir(parents=True, exist_ok=True)
    return path


def safe_filename(name):
    keep = []
    for char in name:
        if char.isalnum() or char in ("-", "_", ".", " "):
            keep.append(char)
        else:
            keep.append("_")
    result = "".join(keep).strip(" .")
    return result or "texture"


def stable_cache_path(directory, filename, key):
    filename = safe_filename(filename)
    stem = Path(filename).stem or "texture"
    suffix = Path(filename).suffix or ".png"
    digest = hashlib.sha1(key.encode("utf-8", "ignore")).hexdigest()[:10]
    return directory / ("%s_%s%s" % (stem, digest, suffix))


def should_refresh_cache(source, target):
    if not target.exists():
        return True
    try:
        source_stat = os.stat(source)
        target_stat = target.stat()
        return source_stat.st_size != target_stat.st_size or source_stat.st_mtime > target_stat.st_mtime + 1.0
    except OSError:
        return True


def path_is_inside(path, directory):
    try:
        return os.path.commonpath([os.path.abspath(path), os.path.abspath(str(directory))]) == os.path.abspath(str(directory))
    except ValueError:
        return False


_MODEL_TEXTURE_SESSION = ContextVar('pe_model_texture_session', default=None)


class ModelTextureSession:
    """Successful results live only for this scene writer's lifetime."""
    def __init__(self):
        self.images = {}
        self.materials = {}

    def material(self, material):
        key = material.as_pointer() if material is not None else 0
        if key not in self.materials:
            token = _MODEL_TEXTURE_SESSION.set(self)
            try:
                self.materials[key] = export_material(material)
            finally:
                _MODEL_TEXTURE_SESSION.reset(token)
        return self.materials[key]

    def clear(self):
        self.images.clear()
        self.materials.clear()


def cache_image_file(image):
    session = _MODEL_TEXTURE_SESSION.get()
    if session is None or image is None:
        return cache_image_file_uncached(image)
    # Image datablock identity distinguishes separate packed/generated contents.
    key = image.as_pointer()
    if key not in session.images:
        session.images[key] = cache_image_file_uncached(image)
    return session.images[key]


def cache_image_file_uncached(image):
    if image is None:
        return ""

    cache_dir = texture_cache_dir()
    source = bpy.path.abspath(image.filepath) if image.filepath else ""
    if source and os.path.exists(source):
        source_abs = os.path.abspath(source)
        if path_is_inside(source_abs, cache_dir):
            return source_abs
        target = stable_cache_path(cache_dir, Path(source_abs).name, source_abs)
        if should_refresh_cache(source_abs, target):
            shutil.copy2(source, target)
        return str(target)

    # Packed/generated images have no reliable source path. Save a PNG copy.
    filename = safe_filename(image.name) + ".png"
    target = stable_cache_path(cache_dir, filename, "generated:" + image.name)
    old_filepath = image.filepath_raw
    old_format = image.file_format
    try:
        image.filepath_raw = str(target)
        image.file_format = "PNG"
        image.save()
        return str(target)
    finally:
        image.filepath_raw = old_filepath
        image.file_format = old_format


def file_hash(path):
    digest = hashlib.sha1()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def clean_texture_cache_duplicates():
    cache_dir = texture_cache_dir()
    image_exts = {".png", ".jpg", ".jpeg", ".tga", ".tif", ".tiff", ".bmp", ".webp", ".exr"}
    seen = {}
    removed_count = 0
    removed_bytes = 0
    for path in sorted(cache_dir.iterdir(), key=lambda item: (item.stat().st_mtime, item.name)):
        if not path.is_file() or path.suffix.lower() not in image_exts:
            continue
        try:
            key = (path.stat().st_size, file_hash(path))
        except OSError:
            continue
        if key not in seen:
            seen[key] = path
            continue
        try:
            size = path.stat().st_size
            path.unlink()
            removed_count += 1
            removed_bytes += size
        except OSError:
            pass
    return removed_count, removed_bytes


def pe_axis_matrix():
    return Matrix.Rotation(math.radians(-90.0), 4, "X")


def blender_axis_matrix():
    return Matrix.Rotation(math.radians(90.0), 4, "X")


def matrix_to_3x4(matrix):
    return [
        matrix[0][0], matrix[1][0], matrix[2][0],
        matrix[0][1], matrix[1][1], matrix[2][1],
        matrix[0][2], matrix[1][2], matrix[2][2],
        matrix[0][3], matrix[1][3], matrix[2][3],
    ]


def matrix_from_3x4(values):
    if not values or len(values) < 12:
        return Matrix.Identity(4)
    return Matrix((
        (values[0], values[3], values[6], values[9]),
        (values[1], values[4], values[7], values[10]),
        (values[2], values[5], values[8], values[11]),
        (0.0, 0.0, 0.0, 1.0),
    ))


def argb_from_rgba(rgba):
    r = max(0, min(255, int(round(rgba[0] * 255))))
    g = max(0, min(255, int(round(rgba[1] * 255))))
    b = max(0, min(255, int(round(rgba[2] * 255))))
    a = max(0, min(255, int(round(rgba[3] * 255)))) if len(rgba) > 3 else 255
    value = (a << 24) | (r << 16) | (g << 8) | b
    return value - 0x100000000 if value > 0x7FFFFFFF else value


def rgba_from_argb(value):
    if value is None:
        return (0.8, 0.8, 0.8, 1.0)
    value = int(value) & 0xFFFFFFFF
    a = ((value >> 24) & 255) / 255.0
    r = ((value >> 16) & 255) / 255.0
    g = ((value >> 8) & 255) / 255.0
    b = (value & 255) / 255.0
    return (r, g, b, a)


def object_path(obj):
    names = [obj.name]
    parent = obj.parent
    while parent:
        names.append(parent.name)
        parent = parent.parent
    return "/".join(reversed(names))


def ensure_parent_path(path):
    parts = [p for p in path.split("/") if p]
    if len(parts) <= 1:
        return None, parts[0] if parts else "PE_Object"

    parent = None
    current_path = []
    for part in parts[:-1]:
        current_path.append(part)
        name = "/".join(current_path)
        obj = bpy.data.objects.get(name)
        if obj is None:
            obj = bpy.data.objects.new(name, None)
            bpy.context.collection.objects.link(obj)
        obj.empty_display_type = "PLAIN_AXES"
        if parent and obj.parent is None:
            obj.parent = parent
        parent = obj
    return parent, parts[-1]


def texture_dto_from_image(image):
    if image is None:
        return None
    source = bpy.path.abspath(image.filepath) if image.filepath else ''
    path = source if source and os.path.isfile(source) else cache_image_file(image)
    return {
        "name": image.name,
        "filename": path,
        "channel": 0,
        "u_offset": 0.0,
        "v_offset": 0.0,
        "u_tiling": 1.0,
        "v_tiling": 1.0,
        "rotation": 0.0,
    }


def find_principled_bsdf(material):
    if not material or not material.use_nodes:
        return None
    for node in material.node_tree.nodes:
        if node.type == "BSDF_PRINCIPLED":
            return node
    return None


def linked_input(node, names):
    if not node:
        return None
    for name in names:
        socket = node.inputs.get(name)
        if socket:
            return socket
    return None


def image_from_socket(socket, visited=None):
    if not socket or not socket.is_linked:
        return None
    if visited is None:
        visited = set()

    for link in socket.links:
        node = link.from_node
        if node.name in visited:
            continue
        visited.add(node.name)
        if node.bl_idname == "ShaderNodeTexImage" and node.image:
            return node.image
        for input_socket in node.inputs:
            image = image_from_socket(input_socket, visited)
            if image:
                return image
    return None


def texture_name_matches(image, tokens):
    if not image:
        return False
    text = (image.name or "") + " " + (image.filepath or "")
    lower = text.lower()
    return any(token.lower() in lower for token in tokens)


def find_named_image_texture(material, tokens):
    if not material or not material.use_nodes:
        return None
    for node in material.node_tree.nodes:
        if node.bl_idname == "ShaderNodeTexImage" and node.image and texture_name_matches(node.image, tokens):
            return texture_dto_from_image(node.image)
    return None


def find_material_textures(material):
    result = {
        "diffuse_texture": None,
        "bump_texture": None,
        "orm_texture": None,
    }
    if not material or not material.use_nodes:
        return result

    bsdf = find_principled_bsdf(material)
    base_image = image_from_socket(linked_input(bsdf, ("Base Color", "BaseColor")))
    normal_image = image_from_socket(linked_input(bsdf, ("Normal",)))
    roughness_image = image_from_socket(linked_input(bsdf, ("Roughness",)))
    metallic_image = image_from_socket(linked_input(bsdf, ("Metallic",)))

    result["diffuse_texture"] = texture_dto_from_image(base_image) or find_named_image_texture(
        material, ("BaseColor", "Diffuse", "Albedo")
    )
    result["bump_texture"] = texture_dto_from_image(normal_image) or find_named_image_texture(
        material, ("Normal",)
    )

    orm_image = None
    for candidate in (roughness_image, metallic_image):
        if texture_name_matches(candidate, ("OcclusionRoughnessMetallic", "RoughnessMetallic", "ORM")):
            orm_image = candidate
            break
    if orm_image is None and roughness_image and roughness_image == metallic_image:
        orm_image = roughness_image
    result["orm_texture"] = texture_dto_from_image(orm_image) or find_named_image_texture(
        material, ("OcclusionRoughnessMetallic", "RoughnessMetallic", "ORM")
    )
    return result


def export_material(material):
    if material is None:
        return {
            "name": "Default",
            "diffuse": argb_from_rgba((0.8, 0.8, 0.8, 1.0)),
            "ambient": argb_from_rgba((0.8, 0.8, 0.8, 1.0)),
            "specular": argb_from_rgba((1.0, 1.0, 1.0, 1.0)),
            "emission": argb_from_rgba((0.0, 0.0, 0.0, 1.0)),
            "opacity": 1.0,
        }

    rgba = material.diffuse_color
    alpha = rgba[3] if len(rgba) > 3 else 1.0
    textures = find_material_textures(material)
    return {
        "name": material.name,
        "diffuse": argb_from_rgba(rgba),
        "ambient": argb_from_rgba(rgba),
        "specular": argb_from_rgba((1.0, 1.0, 1.0, 1.0)),
        "emission": argb_from_rgba((0.0, 0.0, 0.0, 1.0)),
        "opacity": alpha,
        "diffuse_texture": textures.get("diffuse_texture"),
        "bump_texture": textures.get("bump_texture"),
        "orm_texture": textures.get("orm_texture"),
    }


def export_object(obj, depsgraph, geometry_only=False, native_materials=False):
    obj_eval = obj.evaluated_get(depsgraph)
    mesh = obj_eval.to_mesh(preserve_all_data_layers=True, depsgraph=depsgraph)
    try:
        mesh.calc_loop_triangles()

        vertices = [[v.co.x, v.co.y, v.co.z] for v in mesh.vertices]
        faces = []
        normals = []
        material_ids = []
        smooth_groups = []

        uv_layers = []
        for uv_layer in mesh.uv_layers:
            uv_layers.append({
                "name": uv_layer.name,
                "coords": [],
                "faces": [],
            })

        def loop_normal(loop_index, fallback):
            if hasattr(mesh, "corner_normals"):
                normal = mesh.corner_normals[loop_index].vector
            else:
                normal = mesh.loops[loop_index].normal
            if normal.length == 0:
                normal = fallback
            return [normal.x, normal.y, normal.z]

        for tri in mesh.loop_triangles:
            faces.append([int(i) for i in tri.vertices])
            material_ids.append(int(tri.material_index) + 1)
            smooth_groups.append(1 if mesh.polygons[tri.polygon_index].use_smooth else 0)

            for loop_index in tri.loops:
                normals.append(loop_normal(loop_index, tri.normal))

            for layer_index, uv_layer in enumerate(mesh.uv_layers):
                uv_face = []
                for loop_index in tri.loops:
                    uv = uv_layer.data[loop_index].uv
                    uv_face.append(len(uv_layers[layer_index]["coords"]))
                    uv_layers[layer_index]["coords"].append([uv.x, uv.y])
                uv_layers[layer_index]["faces"].append(uv_face)

        material = obj.active_material
        if material is None and obj.material_slots:
            material = obj.material_slots[0].material

        pe_matrix = pe_axis_matrix() @ obj.matrix_world
        return {
            "name": object_path(obj),
            "user_data": "",
            "world_matrix": matrix_to_3x4(pe_matrix),
            "mesh": {
                "vertices": vertices,
                "faces": faces,
                "normals": normals,
                "uv_layers": uv_layers,
                "material_ids": material_ids,
                "smooth_groups": smooth_groups,
            },
            "material": None if geometry_only else export_material(material),
            **({"native_slots": [slot.material for slot in obj_eval.material_slots]} if native_materials else {}),
        }
    finally:
        obj_eval.to_mesh_clear()


def export_scene_dict(selected_only):
    depsgraph = bpy.context.evaluated_depsgraph_get()
    objects = bpy.context.selected_objects if selected_only else bpy.context.scene.objects
    nodes = []
    for obj in objects:
        if obj.type != "MESH":
            continue
        nodes.append(export_object(obj, depsgraph))
    return {
        "user_data": "Blender PostEngineer bridge",
        "nodes": nodes,
    }


EXPORT_JOB = None
EXPORT_REPORT = '尚未检查'


def texture_warnings(obj):
    warnings = []
    for slot in obj.material_slots:
        material = slot.material
        if not material or not material.use_nodes: continue
        for node in material.node_tree.nodes:
            image = getattr(node, 'image', None)
            if not image or image.source in {'GENERATED','VIEWER'} or image.packed_file or image.packed_files:
                continue
            filename = bpy.path.abspath(image.filepath, library=image.library)
            if image.source == 'TILED':
                paths = [filename.replace('<UDIM>', str(t.number)).replace('<UVTILE>', 'u%d_v%d' % ((t.number-1001)%10+1,(t.number-1001)//10+1)) for t in image.tiles]
            else: paths = [filename]
            for path in paths:
                if not path or not Path(path).is_file(): warnings.append(obj.name+'：找不到贴图 '+(path or image.name))
    return list(dict.fromkeys(warnings))


def check_export_steps(objects, errors, warnings):
    depsgraph = bpy.context.evaluated_depsgraph_get()
    for index, obj in enumerate(objects):
        yield index/max(1,len(objects)), '检查 %d/%d · %s' % (index+1,len(objects),obj.name)
        evaluated = obj.evaluated_get(depsgraph)
        mesh = None
        try:
            if not all(math.isfinite(v) for row in obj.matrix_world for v in row):
                errors.append(obj.name+'：变换矩阵包含异常数值')
            mesh = evaluated.to_mesh(preserve_all_data_layers=True,depsgraph=depsgraph)
            mesh.calc_loop_triangles()
            if not mesh.vertices or not mesh.loop_triangles: errors.append(obj.name+'：没有有效三角网格')
            collections = [('顶点',(v.co for v in mesh.vertices)),('法线',(n.vector for n in mesh.corner_normals))]
            collections.extend(('UV '+layer.name,(v.uv for v in layer.data)) for layer in mesh.uv_layers)
            for title, values in collections:
                for i, vector in enumerate(values):
                    if not all(math.isfinite(float(v)) for v in vector):
                        errors.append(obj.name+'：'+title+'包含 NaN/无穷数值（索引 %d）'%i)
                        break
                    if i%4096 == 0: yield index/max(1,len(objects)), '检查 · '+obj.name+' · '+title
        except Exception as exc:
            errors.append(obj.name+'：网格检查失败 '+str(exc))
        finally:
            if mesh is not None: evaluated.to_mesh_clear()
        warnings.extend(texture_warnings(obj))


def validate_export_objects(objects):
    objects = [o for o in objects if o.type == 'MESH']
    errors, warnings = [], []
    for _ in check_export_steps(objects, errors, warnings): pass
    save_export_report(errors,warnings)
    return objects,errors,warnings


def save_export_report(errors,warnings):
    global EXPORT_REPORT
    EXPORT_REPORT = '\n'.join(['错误：%d；警告：%d'%(len(errors),len(warnings))]+errors+warnings)
    text = bpy.data.texts.get('PE_导出检查报告') or bpy.data.texts.new('PE_导出检查报告')
    text.clear()
    text.write(EXPORT_REPORT)


class ModelExportJob:
    def __init__(self, objects, target=None):
        self.objects = objects
        self.target = target
        self.temp = tempfile.TemporaryDirectory(prefix='pe_blender_')
        self.path = str(Path(self.temp.name)/'scene.json')
        self.errors, self.warnings = [], []
        self.stage = '写出'
        self.fraction = 0.0
        self.label = '准备写出并检查'
        self.cancel_requested = False
        self.process = None
        self.logs = None
        self.listener_stopped = False
        self.closed = False
        save_export_report([], [])
        self.steps = write_scene_steps(self.path,objects,self.warnings)

    @property
    def cancellable(self): return self.process is None

    def tick(self):
        if self.cancel_requested and self.cancellable: return 'CANCELLED'
        if self.process is not None:
            if self.process.poll() is None: return None
            self.logs.seek(0)
            message = self.logs.read().decode('utf-8-sig',errors='replace')
            if self.process.returncode: raise RuntimeError(message or 'PE 桥接失败')
            return 'FINISHED'
        try:
            fraction,self.label = next(self.steps)
            self.fraction = fraction
            return None
        except StopIteration:
            if self.stage == '写出':
                save_export_report(self.errors,self.warnings)
                self.stage = '提交'
                self.label = '准备提交 · 此时仍可取消'
                return None
            if self.target:
                # Preserve existing destination on cancellation or failed write.
                staging = None
                try:
                    with tempfile.NamedTemporaryFile(dir=str(Path(self.target).parent),delete=False) as output:
                        staging = output.name
                        with open(self.path,'rb') as source: shutil.copyfileobj(source,output)
                    os.replace(staging,self.target)
                finally:
                    if staging and os.path.exists(staging): os.remove(staging)
                return 'FINISHED'
            bridge,dh = bridge_paths()
            suppress_listener_dialogs(3600)
            self.listener_stopped = True
            stop_listener_process()
            cleanup_stale_bridge_listeners()
            env = os.environ.copy(); env['PE_DH_DLL'] = dh
            self.logs = tempfile.TemporaryFile()
            self.process = subprocess.Popen([bridge,'export','--dh',dh,'--input',self.path],
                stdout=self.logs,stderr=self.logs,env=env,
                creationflags=subprocess.CREATE_NO_WINDOW if os.name == 'nt' else 0)
            self.label = '等待 PE · 已提交，不可取消'
            self.fraction = 1.0
            return None

    def close(self):
        global LISTENER_SUPPRESS_UNTIL
        if self.closed: return
        self.closed = True
        save_export_report(self.errors,self.warnings)
        try:
            self.steps.close()
            if self.logs: self.logs.close()
            self.temp.cleanup()
            gc.collect()
        finally:
            if self.listener_stopped:
                LISTENER_SUPPRESS_UNTIL = time.time()+5
                start_listener_process()


class ExportTaskMixin:
    def execute(self, context):
        global EXPORT_JOB
        if EXPORT_JOB is not None:
            self.report({'WARNING'},'已有模型导出任务')
            return {'CANCELLED'}
        objects = [o for o in (context.selected_objects if self.selected_only else context.scene.objects) if o.type == 'MESH']
        if not objects:
            self.report({'WARNING'},'没有可导出的网格对象')
            return {'CANCELLED'}
        self._job = ModelExportJob(objects,getattr(self,'filepath',None))
        EXPORT_JOB = self._job
        self._timer = None
        if bpy.app.background:
            try:
                while True:
                    result = self._job.tick()
                    if result: return self.finish(context,result)
                    if self._job.process: time.sleep(.05)
            except Exception as exc:
                self._job.errors.append(str(exc))
                self.report({'ERROR'},str(exc)); return self.finish(context,'CANCELLED')
        self._timer = context.window_manager.event_timer_add(.03,window=context.window)
        context.window_manager.modal_handler_add(self)
        return {'RUNNING_MODAL'}

    def modal(self,context,event):
        if event.type == 'ESC' and self._job.cancellable:
            self._job.cancel_requested = True
        if event.type not in {'TIMER','ESC'}: return {'PASS_THROUGH'}
        try:
            deadline = time.perf_counter() + 0.012
            while True:
                result = self._job.tick()
                if result or self._job.process is not None or self._job.stage == '提交' or time.perf_counter() >= deadline:
                    break
            for window in context.window_manager.windows:
                for area in window.screen.areas:
                    if area.type == 'VIEW_3D': area.tag_redraw()
            if result: return self.finish(context,result)
        except Exception as exc:
            self._job.errors.append(str(exc))
            self.report({'ERROR'},str(exc)); return self.finish(context,'CANCELLED')
        return {'RUNNING_MODAL'}

    def finish(self,context,result):
        global EXPORT_JOB
        try:
            self._job.close()
        finally:
            EXPORT_JOB = None
            if self._timer: context.window_manager.event_timer_remove(self._timer)
            if context.screen:
                for area in context.screen.areas: area.tag_redraw()
        if result == 'FINISHED':
            self.report({'WARNING'} if self._job.warnings else {'INFO'},'已导出 %d 个模型；%d 条警告'%(len(self._job.objects),len(self._job.warnings)))
        elif self._job.cancel_requested: self.report({'INFO'},'已取消，未发送到 PE')
        return {result}


class PE_OT_cancel_export(bpy.types.Operator):
    bl_idname = 'pe_bridge.cancel_export'
    bl_label = '取消导出'
    def execute(self,context):
        if EXPORT_JOB and EXPORT_JOB.cancellable: EXPORT_JOB.cancel_requested = True
        return {'FINISHED'}


class PE_OT_export_report(bpy.types.Operator):
    bl_idname = 'pe_bridge.export_report'
    bl_label = '导出检查报告'
    page: IntProperty(name='页码', default=1, min=1)

    def invoke(self, context, event):
        text = bpy.data.texts.get('PE_导出检查报告')
        report = text.as_string() if text else EXPORT_REPORT
        self._lines = []
        for line in report.splitlines():
            self._lines.extend(textwrap.wrap(line, width=48, replace_whitespace=False) or [''])
        self.page = 1
        return context.window_manager.invoke_props_dialog(self, width=620)

    def draw(self, context):
        lines = getattr(self, '_lines', ['尚未检查'])
        pages = max(1, (len(lines)+13)//14)
        page = min(self.page, pages)
        row = self.layout.row(align=True)
        row.prop(self, 'page')
        row.label(text='第 %d / %d 页' % (page, pages))
        box = self.layout.box()
        for line in lines[(page-1)*14:page*14]:
            box.label(text=line)
        self.layout.label(text='写出遇到错误即停止；报告仅包含已处理部分。')

    def execute(self, context):
        return {'FINISHED'}


def available_memory_bytes():
    if os.name == 'nt':
        try:
            import ctypes
            class MemoryStatus(ctypes.Structure):
                _fields_ = [('length', ctypes.c_uint32), ('load', ctypes.c_uint32)] + [
                    (name, ctypes.c_uint64) for name in
                    ('total_phys','avail_phys','total_page','avail_page','total_virtual','avail_virtual','extended')]
            status = MemoryStatus()
            status.length = ctypes.sizeof(status)
            if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(status)):
                return status.avail_phys
        except (AttributeError, OSError):
            pass
    return None


class AdaptiveJsonBatch:
    """Bound temporary memory and tune against observed single-thread throughput."""
    def __init__(self):
        memory = available_memory_bytes()
        # Conservative estimate for batch lists, numbers and encoded text together.
        budget = min(32 * 1024**2, memory // 256) if memory is not None else 4 * 1024**2
        self.limit = max(512, min(65536, budget // 512))
        self.size = min(self.limit, 4096 if (os.cpu_count() or 1) >= 4 else 1024)

    def observe(self, elapsed):
        # Aim at 8 ms per batch; allow only gradual growth to avoid UI stalls.
        ratio = max(0.5, min(1.5, 0.008 / max(elapsed, 0.000001)))
        self.size = max(512, min(self.limit, int(self.size * ratio)))


def stream_object_json(handle, obj, depsgraph, textures=None):
    """Write mesh collections directly, yielding every 2048 values to the UI."""
    label = object_path(obj)
    def dump(value):
        handle.write(json.dumps(value, ensure_ascii=False, separators=(',', ':'), allow_nan=False))
    encoder = json.JSONEncoder(ensure_ascii=False, separators=(',', ':'), allow_nan=False)
    batching = AdaptiveJsonBatch()
    def array(values, total, stage):
        handle.write('[')
        iterator = iter(values)
        written = 0
        while True:
            started = time.perf_counter()
            batch = list(itertools.islice(iterator, batching.size))
            if not batch: break
            try:
                encoded = encoder.encode(batch)
            except (ValueError, TypeError) as exc:
                for offset, value in enumerate(batch):
                    try: encoder.encode(value)
                    except (ValueError, TypeError) as detail:
                        raise ValueError('%s 索引 %d：%s' % (stage,written+offset,detail)) from detail
                raise exc
            if written: handle.write(',')
            handle.write(encoded[1:-1])
            written += len(batch)
            del batch, encoded
            batching.observe(time.perf_counter() - started)
            yield stage, written / max(1,total)
        handle.write(']')
        yield stage, 1.0
    evaluated = obj.evaluated_get(depsgraph)
    mesh = evaluated.to_mesh(preserve_all_data_layers=True, depsgraph=depsgraph)
    try:
        mesh.calc_loop_triangles()
        triangles = mesh.loop_triangles
        if not mesh.vertices or not triangles:
            raise ValueError(label + '：没有可导出的三角网格')
        matrix = matrix_to_3x4(pe_axis_matrix() @ obj.matrix_world)
        if not all(math.isfinite(v) for v in matrix):
            raise ValueError(label + '：变换矩阵包含异常数值')
        handle.write('{"name":'); dump(label)
        handle.write(',"user_data":"","world_matrix":'); dump(matrix)
        handle.write(',"mesh":{"vertices":')
        yield from array(([v.co.x,v.co.y,v.co.z] for v in mesh.vertices), len(mesh.vertices), '顶点')
        handle.write(',"faces":')
        yield from array((list(t.vertices) for t in triangles), len(triangles), '三角面')
        def normals():
            for tri in triangles:
                for index in tri.loops:
                    normal = mesh.corner_normals[index].vector if hasattr(mesh, 'corner_normals') else mesh.loops[index].normal
                    if normal.length == 0: normal = tri.normal
                    yield list(normal)
        handle.write(',"normals":')
        yield from array(normals(), len(triangles)*3, '法线')
        handle.write(',"uv_layers":[')
        for channel, layer in enumerate(mesh.uv_layers):
            if channel: handle.write(',')
            handle.write('{"name":'); dump(layer.name)
            handle.write(',"coords":')
            yield from array((list(layer.data[i].uv) for t in triangles for i in t.loops), len(triangles)*3, 'UV '+layer.name)
            handle.write(',"faces":')
            yield from array(([i*3,i*3+1,i*3+2] for i in range(len(triangles))), len(triangles), 'UV 面')
            handle.write('}')
        handle.write('],"material_ids":')
        yield from array((int(t.material_index)+1 for t in triangles), len(triangles), '材质索引')
        handle.write(',"smooth_groups":')
        yield from array((1 if mesh.polygons[t.polygon_index].use_smooth else 0 for t in triangles), len(triangles), '平滑组')
        handle.write('},"material":')
        material = obj.active_material
        if material is None and obj.material_slots: material = obj.material_slots[0].material
        dump(textures.material(material) if textures is not None else export_material(material))
        handle.write('}')
    except Exception as exc:
        raise ValueError(label + '：' + str(exc)) from exc
    finally:
        evaluated.to_mesh_clear()


def write_scene_steps(path, objects, warnings=None):
    textures = ModelTextureSession()
    stream = _write_scene_steps(path, objects, warnings, textures)
    try:
        yield from stream
    finally:
        stream.close()
        textures.clear()


def _write_scene_steps(path, objects, warnings, textures):
    depsgraph = bpy.context.evaluated_depsgraph_get()
    objects = [obj for obj in objects if obj.type == 'MESH']
    stages = 7
    with open(path, 'w', encoding='utf-8') as handle:
        handle.write('{"user_data":"Blender PostEngineer bridge","nodes":[')
        for index, obj in enumerate(objects):
            yield index/max(1,len(objects)), '%d/%d · %s · 写出并检查' % (index+1,len(objects),obj.name)
            if warnings is not None:
                warnings.extend(texture_warnings(obj))
            if index: handle.write(',')
            previous = None
            stage_index = -1
            total_stages = stages + 2*len(obj.data.uv_layers)
            stream = stream_object_json(handle, obj, depsgraph, textures)
            try:
                for stage, fraction in stream:
                    if stage != previous: stage_index += 1
                    previous = stage
                    fraction = (index + min(0.99, (stage_index+fraction)/total_stages))/max(1,len(objects))
                    yield fraction, '%d/%d · %s · %s' % (index+1,len(objects),obj.name,stage)
            finally:
                stream.close()
        handle.write(']}')
    yield 1.0, '模型数据准备完成'


def write_scene_json(path, objects, progress=None):
    objects = [obj for obj in objects if obj.type == 'MESH']
    for fraction, text in write_scene_steps(path, objects):
        if progress: progress(fraction*len(objects),len(objects),text)
    return len(objects)


def export_models_to_pe(objects, progress=None):
    with tempfile.TemporaryDirectory(prefix="pe_blender_") as temp_dir:
        json_path = str(Path(temp_dir) / "scene.json")
        count = write_scene_json(json_path, objects, progress)
        if progress:
            progress(0, 0, "正在启动 PE 桥接")
        suppress_listener_dialogs(30.0)
        stop_listener_process()
        try:
            cleanup_stale_bridge_listeners()
            # No Python mesh DTO remains alive when the bridge starts.
            run_bridge("export", input_path=json_path)
        finally:
            suppress_listener_dialogs(5.0)
            start_listener_process()
            gc.collect()
        return count


def export_data_to_pe(data):
    suppress_listener_dialogs(30.0)
    stop_listener_process()
    cleanup_stale_bridge_listeners()
    try:
        with tempfile.TemporaryDirectory(prefix="pe_blender_") as temp_dir:
            json_path = str(Path(temp_dir) / "scene.json")
            write_json(json_path, data)
            run_bridge("export", input_path=json_path)
    finally:
        suppress_listener_dialogs(5.0)
        start_listener_process()
        gc.collect()


def create_material(data):
    if not data:
        return None

    name = data.get("name") or "PE_Material"
    material = bpy.data.materials.new(name)
    color = rgba_from_argb(data.get("diffuse"))
    opacity = float(data.get("opacity", color[3]))
    material.diffuse_color = (color[0], color[1], color[2], opacity)
    material.use_nodes = True

    def principled_bsdf():
        for node in material.node_tree.nodes:
            if node.type == "BSDF_PRINCIPLED":
                return node
        return material.node_tree.nodes.get("Principled BSDF")

    bsdf = principled_bsdf()
    if bsdf:
        bsdf.inputs["Base Color"].default_value = material.diffuse_color
        bsdf.inputs["Alpha"].default_value = opacity

    def resolve_texture_filename(texture):
        if not texture:
            return ""
        filename = texture.get("filename") or ""
        if not filename:
            return ""
        expanded = bpy.path.abspath(filename)
        candidates = [
            expanded,
            filename,
            str(texture_cache_dir() / Path(filename).name),
            str(Path(tempfile.gettempdir()) / "pe_blender_texture_cache" / Path(filename).name),
        ]
        for candidate in candidates:
            if candidate and os.path.exists(candidate):
                return candidate
        return ""

    texture_tokens = (
        "BaseColor",
        "Diffuse",
        "Albedo",
        "Normal",
        "OcclusionRoughnessMetallic",
        "RoughnessMetallic",
        "ORM",
    )

    def texture_matches(texture, tokens):
        if not texture:
            return False
        text = ((texture.get("filename") or "") + " " + (texture.get("name") or "")).lower()
        return any(token.lower() in text for token in tokens)

    def texture_prefix(path):
        stem = Path(path).stem
        lower = stem.lower()
        best_index = len(stem)
        for token in texture_tokens:
            index = lower.find(token.lower())
            if index >= 0:
                best_index = min(best_index, index)
        return stem[:best_index].rstrip(" _-.").lower()

    def sibling_texture(texture, tokens):
        filename = resolve_texture_filename(texture)
        if not filename:
            return None
        directory = Path(filename).parent
        basis_prefix = texture_prefix(filename)
        best_path = None
        best_score = -1
        try:
            for path in directory.iterdir():
                if not path.is_file():
                    continue
                lower = path.stem.lower()
                if not any(token.lower() in lower for token in tokens):
                    continue
                score = 0
                if basis_prefix and lower.startswith(basis_prefix):
                    score += 100
                if path == Path(filename):
                    score += 10
                if score > best_score:
                    best_path = path
                    best_score = score
        except OSError:
            return None
        if best_path:
            copy = dict(texture)
            copy["filename"] = str(best_path)
            copy["name"] = best_path.stem
            return copy
        return None

    def add_image_node(texture, label):
        filename = resolve_texture_filename(texture)
        if not filename:
            return None
        # Always reload the file. PE can reuse the same texture basename for a
        # later model; check_existing=True would keep Blender's old pixels.
        image = bpy.data.images.load(filename, check_existing=False)
        texture_name = texture.get('name') if isinstance(texture, dict) else None
        if texture_name:
            image.name = texture_name
        if data.get('native_pack') and not image.packed_file:
            try:
                image.pack()
            except RuntimeError as exc:
                print('PE Bridge: 贴图已链接，但未能打包：', exc)
        tex_node = material.node_tree.nodes.new("ShaderNodeTexImage")
        tex_node.label = label
        tex_node.name = label
        tex_node.image = image
        return tex_node

    base_texture = data.get("diffuse_texture")
    # Native package slots are authoritative; only DH uses filename inference.
    native = data.get("native_pack")
    if not native and not base_texture:
        for key in ("ao_texture", "emission_texture", "specular_texture", "alpha_texture", "bump_texture", "orm_texture"):
            if data.get(key):
                base_texture = data.get(key)
                break
    if not native and base_texture and not texture_matches(base_texture, ("BaseColor", "Diffuse", "Albedo")):
        found_base = sibling_texture(base_texture, ("BaseColor", "Diffuse", "Albedo"))
        if found_base:
            base_texture = found_base

    normal_texture = data.get("bump_texture")
    if not native and not normal_texture:
        normal_texture = sibling_texture(base_texture, ("Normal",))
    orm_texture = data.get("orm_texture")
    if not native and not orm_texture and texture_matches(data.get("ao_texture"), ("OcclusionRoughnessMetallic", "RoughnessMetallic", "ORM")):
        orm_texture = data.get("ao_texture")
    if not native and not orm_texture:
        orm_texture = sibling_texture(base_texture, ("OcclusionRoughnessMetallic", "RoughnessMetallic", "ORM"))

    if bsdf:
        base_node = add_image_node(base_texture, "PE_BaseColor")
        if base_node:
            base_node.image.colorspace_settings.name = "sRGB"

        alpha_node = add_image_node(data.get("alpha_texture"), "PE_Alpha")
        if alpha_node and "Alpha" in alpha_node.outputs:
            material.node_tree.links.new(alpha_node.outputs["Alpha"], bsdf.inputs["Alpha"])
            material.blend_method = "BLEND"

        emission_node = add_image_node(data.get("emission_texture"), "PE_Emission")
        if emission_node and "Emission Color" in bsdf.inputs:
            material.node_tree.links.new(emission_node.outputs["Color"], bsdf.inputs["Emission Color"])
            if "Emission Strength" in bsdf.inputs:
                bsdf.inputs["Emission Strength"].default_value = 1.0

        normal_node_texture = add_image_node(normal_texture, "PE_Normal")
        if normal_node_texture and "Normal" in bsdf.inputs:
            normal_node_texture.image.colorspace_settings.name = "Non-Color"
            normal_map = material.node_tree.nodes.new("ShaderNodeNormalMap")
            material.node_tree.links.new(normal_node_texture.outputs["Color"], normal_map.inputs["Color"])
            material.node_tree.links.new(normal_map.outputs["Normal"], bsdf.inputs["Normal"])

        orm_node = add_image_node(orm_texture, "PE_OcclusionRoughnessMetallic")
        ao_output = None
        if orm_node:
            orm_node.image.colorspace_settings.name = "Non-Color"
            separate = material.node_tree.nodes.new("ShaderNodeSeparateColor")
            material.node_tree.links.new(orm_node.outputs["Color"], separate.inputs["Color"])
            ao_output = separate.outputs["Red"]
            if "Roughness" in bsdf.inputs:
                material.node_tree.links.new(separate.outputs["Green"], bsdf.inputs["Roughness"])
            if "Metallic" in bsdf.inputs:
                material.node_tree.links.new(separate.outputs["Blue"], bsdf.inputs["Metallic"])

        if base_node:
            if ao_output:
                mix = material.node_tree.nodes.new("ShaderNodeMixRGB")
                mix.label = "PE_AO_Multiply"
                mix.name = "PE_AO_Multiply"
                mix.blend_type = "MULTIPLY"
                mix.inputs["Fac"].default_value = 1.0
                material.node_tree.links.new(base_node.outputs["Color"], mix.inputs["Color1"])
                material.node_tree.links.new(ao_output, mix.inputs["Color2"])
                material.node_tree.links.new(mix.outputs["Color"], bsdf.inputs["Base Color"])
            else:
                material.node_tree.links.new(base_node.outputs["Color"], bsdf.inputs["Base Color"])

    if opacity < 1.0:
        if hasattr(material, "surface_render_method"):
            material.surface_render_method = "BLENDED"
        elif hasattr(material, "blend_method"):
            material.blend_method = "BLEND"

    return material


def normalized_normal(value, fallback=(0.0, 0.0, 1.0)):
    if not isinstance(value, (list, tuple)) or len(value) < 3:
        return fallback
    try:
        x = float(value[0])
        y = float(value[1])
        z = float(value[2])
    except (TypeError, ValueError):
        return fallback
    if not (math.isfinite(x) and math.isfinite(y) and math.isfinite(z)):
        return fallback
    length = math.sqrt(x * x + y * y + z * z)
    if length <= 1.0e-8:
        return fallback
    return (x / length, y / length, z / length)


def mesh_loop_fallback_normals(mesh):
    fallbacks = [(0.0, 0.0, 1.0)] * len(mesh.loops)
    for poly in mesh.polygons:
        normal = (poly.normal.x, poly.normal.y, poly.normal.z)
        normal = normalized_normal(normal)
        for loop_index in poly.loop_indices:
            fallbacks[loop_index] = normal
    return fallbacks


def apply_import_normals(mesh, normals):
    if not normals or len(normals) != len(mesh.loops):
        return

    for poly in mesh.polygons:
        poly.use_smooth = True

    fallbacks = mesh_loop_fallback_normals(mesh)
    loop_normals = [
        normalized_normal(normals[index], fallbacks[index])
        for index in range(len(mesh.loops))
    ]

    setter = getattr(mesh, "normals_split_custom_set", None)
    if setter is None:
        return
    setter(loop_normals)
    mesh.update()


def restore_native_hierarchy(meshes_by_path, collection):
    # A field that owns multiple geometry records still has one PE node.
    objects_by_path = {}
    links = []
    axis_groups = []
    for path, meshes in meshes_by_path.items():
        if len(meshes) == 1:
            objects_by_path[path] = meshes[0]
        else:
            for part, mesh in enumerate(meshes, 1):
                mesh.name = f"{path[-1]}_Part{part:02d}"
            group = bpy.data.objects.new(path[-1], None)
            group.empty_display_type = "PLAIN_AXES"
            collection.objects.link(group)
            objects_by_path[path] = group
            axis_groups.append((group, meshes[0]))
            links.extend((mesh, group) for mesh in meshes)

    # Each path starts with its PE scene root, which is just a namespace.
    for path in meshes_by_path:
        child_path = path
        while len(child_path) > 2:
            parent_path = child_path[:-1]
            parent = objects_by_path.get(parent_path)
            if parent is not None:
                links.append((objects_by_path[child_path], parent))
                break
            parent = bpy.data.objects.new(parent_path[-1], None)
            parent.empty_display_type = "PLAIN_AXES"
            collection.objects.link(parent)
            objects_by_path[parent_path] = parent
            links.append((objects_by_path[child_path], parent))
            child_path = parent_path

    if not links:
        return
    bpy.context.view_layer.update()
    for group, mesh in axis_groups:
        group.matrix_world = mesh.matrix_world.copy()
    if axis_groups:
        bpy.context.view_layer.update()
    # Keep the original world poses, including when ancestor scales are non-uniform.
    inverses = {parent: parent.matrix_world.inverted_safe() for parent in {p for _, p in links}}
    for child, parent in links:
        child.parent = parent
        child.matrix_parent_inverse = inverses[parent]


def import_scene_steps(scene_data):
    created = []
    meshes_by_path = {}
    collection = bpy.context.collection
    nodes = scene_data.get("nodes", [])
    # Legacy DH streams nodes without a known total.
    total = len(nodes) if hasattr(nodes, "__len__") else None
    for index, node in enumerate(nodes):
        if total:
            yield 0.5 + 0.48 * index / total, "建立 Blender 网格和材质"
        mesh_data = node.get("mesh")
        if not mesh_data:
            continue

        name = node.get("name") or "PE_Object"
        pe_path = node.get("pe_path")
        if pe_path:
            parent, leaf_name = None, name
        else:
            parent, leaf_name = ensure_parent_path(name)

        mesh = bpy.data.meshes.new(leaf_name + "_mesh")
        mesh.from_pydata(mesh_data.get("vertices", []), [], mesh_data.get("faces", []))
        mesh.update()

        material = create_material(node.get("material"))
        if material:
            mesh.materials.append(material)
            for index, material_id in enumerate(mesh_data.get("material_ids", [])):
                if index < len(mesh.polygons):
                    mesh.polygons[index].material_index = max(0, int(material_id) - 1)

        for index, smooth_group in enumerate(mesh_data.get("smooth_groups", [])):
            if index < len(mesh.polygons):
                mesh.polygons[index].use_smooth = int(smooth_group) != 0

        try:
            apply_import_normals(mesh, mesh_data.get("normals", []))
        except (RuntimeError, ValueError, TypeError) as exc:
            print("PE Bridge: 无法设置自定义法线：", exc)

        for uv_layer_data in mesh_data.get("uv_layers", []):
            uv_layer = mesh.uv_layers.new(name=uv_layer_data.get("name") or "UVMap")
            coords = uv_layer_data.get("coords", [])
            uv_faces = uv_layer_data.get("faces", [])
            for poly_index, poly in enumerate(mesh.polygons):
                if poly_index >= len(uv_faces):
                    continue
                uv_face = uv_faces[poly_index]
                for corner, loop_index in enumerate(poly.loop_indices):
                    if corner < len(uv_face) and uv_face[corner] < len(coords):
                        uv = coords[uv_face[corner]]
                        uv_layer.data[loop_index].uv = (uv[0], uv[1])

        obj = bpy.data.objects.new(leaf_name, mesh)
        collection.objects.link(obj)
        if parent:
            obj.parent = parent
        obj.matrix_world = blender_axis_matrix() @ matrix_from_3x4(node.get("world_matrix"))
        if pe_path:
            meshes_by_path.setdefault(pe_path, []).append(obj)
        created.append(obj)
        del node, mesh_data

    if meshes_by_path:
        yield 0.98, "恢复 PE 节点层级"
        restore_native_hierarchy(meshes_by_path, collection)

    bpy.ops.object.select_all(action="DESELECT")
    for obj in created:
        obj.select_set(True)
    if created:
        bpy.context.view_layer.objects.active = created[0]
    return created


def drain_native_steps(steps):
    while True:
        try:
            next(steps)
        except StopIteration as done:
            return done.value


def import_scene_dict(scene_data):
    return drain_native_steps(import_scene_steps(scene_data))


def write_json(path, data):
    with open(path, "w", encoding="utf-8") as handle:
        json.dump(data, handle, ensure_ascii=False, indent=2)


def json_backend():
    # Private pure-Python dependency, compatible with both Blender Python versions.
    directory = str(Path(__file__).parent)
    sys.path.insert(0, directory)
    try:
        return importlib.import_module("pe_bridge_ijson.backends.python")
    finally:
        sys.path.remove(directory)


def iter_json_nodes(path, chunk_size=65536):
    backend = json_backend()
    with open(path, "r", encoding="utf-8-sig") as handle:
        events = backend.parse(handle, use_float=True, buf_size=chunk_size)
        first = next(events, None)
        if first != ("", "start_map", None):
            raise ValueError("模型 JSON 必须为对象")
        found = False
        in_nodes = False
        builder = None
        depth = 0
        for prefix, event, value in events:
            if prefix == "" and event == "map_key" and value == "nodes":
                if found:
                    raise ValueError("重复的 nodes 字段")
                found = True
                if next(events, None) != ("nodes", "start_array", None):
                    raise ValueError("nodes 必须为数组")
                in_nodes = True
                continue
            if in_nodes:
                if builder is None:
                    if prefix == "nodes" and event == "end_array":
                        in_nodes = False
                        continue
                    if prefix != "nodes.item" or event != "start_map":
                        raise ValueError("nodes 数组必须包含对象")
                    builder = importlib.import_module("pe_bridge_ijson.common").ObjectBuilder()
                builder.event(event, value)
                if event in ("start_map", "start_array"):
                    depth += 1
                elif event in ("end_map", "end_array"):
                    depth -= 1
                if depth == 0:
                    node = builder.value
                    builder = None
                    yield node
                    del node
        if not found or in_nodes:
            raise ValueError("缺少或不完整的 nodes 数组")


def read_json(path):
    with open(path, "r", encoding="utf-8-sig") as handle:
        return json.load(handle)


def read_scene_stream(path):
    return {"nodes": iter_json_nodes(path)}


def import_scene_file(path):
    # Validate the complete file before changing the scene. Second pass stays bounded.
    for node in iter_json_nodes(path):
        del node
    stream = iter_json_nodes(path)
    try:
        return import_scene_dict({"nodes": stream})
    finally:
        stream.close()


def bridge_paths():
    prefs = addon_prefs()
    bridge_pref = prefs.bridge_exe.strip() if prefs.bridge_exe else ""
    auto_bridge = default_bridge_exe()
    bridge = bpy.path.abspath(bridge_pref) if bridge_pref else auto_bridge
    older_bridges = ("peblenderbridge.exe", "peblenderbridge_v2.exe", "peblenderbridge_v3.exe", "peblenderbridge_v4.exe")
    newer_bridges = ("peblenderbridge_v2.exe", "peblenderbridge_v3.exe", "peblenderbridge_v4.exe", "peblenderbridge_v5.exe")
    if Path(bridge).name.lower() in older_bridges and Path(auto_bridge).name.lower() in newer_bridges:
        bridge = auto_bridge
    dh_dll = resolve_dh_dll()
    if not os.path.exists(bridge):
        raise RuntimeError("Bridge exe not found: " + bridge)
    if not os.path.exists(dh_dll):
        raise RuntimeError("DH.dll not found. Put DH.dll next to the add-on, or set DH.dll 路径 in preferences.")
    return bridge, dh_dll


def run_bridge(command, input_path=None, output_path=None):
    bridge, dh_dll = bridge_paths()

    args = [bridge, command, "--dh", dh_dll]
    if input_path:
        args.extend(["--input", input_path])
    if output_path:
        args.extend(["--output", output_path])

    env = os.environ.copy()
    env["PE_DH_DLL"] = dh_dll
    completed = subprocess.run(
        args,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        env=env,
    )
    if completed.returncode != 0:
        raise RuntimeError(completed.stderr or completed.stdout or "Bridge command failed")
    if completed.stderr:
        print(completed.stderr.rstrip())
    return completed.stdout


def listener_temp_dir():
    path = Path(tempfile.gettempdir()) / "pe_blender_incoming"
    path.mkdir(parents=True, exist_ok=True)
    return str(path)


def listener_is_running():
    return LISTENER_PROCESS is not None and LISTENER_PROCESS.poll() is None


def stop_listener_process():
    global LISTENER_PROCESS
    if listener_is_running():
        try:
            LISTENER_PROCESS.terminate()
            LISTENER_PROCESS.wait(timeout=2)
        except Exception:
            try:
                LISTENER_PROCESS.kill()
            except Exception:
                pass
    LISTENER_PROCESS = None


def listener_path_key(path):
    return os.path.normcase(os.path.abspath(str(path)))


def mark_pending_files_seen():
    directory = LISTENER_DIR or listener_temp_dir()
    if not os.path.isdir(directory):
        return
    for path in Path(directory).glob("incoming_*.json"):
        LISTENER_SEEN.add(listener_path_key(path))


def suppress_listener_dialogs(seconds):
    global LISTENER_SUPPRESS_UNTIL
    LISTENER_SUPPRESS_UNTIL = max(LISTENER_SUPPRESS_UNTIL, time.time() + seconds)
    mark_pending_files_seen()


def cleanup_stale_bridge_listeners(keep_pid=0):
    if os.name != "nt":
        return

    env = os.environ.copy()
    env["PE_BRIDGE_KEEP_PID"] = str(keep_pid or 0)
    env["PE_BRIDGE_LISTENER_DIR"] = os.path.normcase(os.path.abspath(listener_temp_dir()))
    script = r"""
$keep = [int]$env:PE_BRIDGE_KEEP_PID
$dir = $env:PE_BRIDGE_LISTENER_DIR.ToLowerInvariant()
Get-CimInstance Win32_Process | Where-Object {
    $_.Name -like 'PEBlenderBridge*.exe' -and
    $_.CommandLine -and
    $_.CommandLine.ToLowerInvariant().Contains(' listen') -and
    $_.CommandLine.ToLowerInvariant().Contains($dir) -and
    $_.ProcessId -ne $keep
} | ForEach-Object {
    try { Stop-Process -Id $_.ProcessId -Force } catch {}
}
"""
    creationflags = subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0
    try:
        subprocess.run(
            ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", script],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=5,
            env=env,
            creationflags=creationflags,
        )
    except Exception:
        pass


def start_listener_process():
    global LISTENER_PROCESS, LISTENER_DIR, LISTENER_SEEN, LISTENER_LAST_ERROR, LISTENER_STARTED_AT
    if listener_is_running():
        cleanup_stale_bridge_listeners(LISTENER_PROCESS.pid)
        return True

    try:
        bridge, dh_dll = bridge_paths()
        LISTENER_DIR = listener_temp_dir()
        LISTENER_STARTED_AT = time.time()
        LISTENER_SEEN = set(listener_path_key(p) for p in Path(LISTENER_DIR).glob("incoming_*.json"))
        cleanup_stale_bridge_listeners()
        env = os.environ.copy()
        env["PE_DH_DLL"] = dh_dll
        creationflags = subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0
        LISTENER_PROCESS = subprocess.Popen(
            [bridge, "listen", "--dh", dh_dll, "--output-dir", LISTENER_DIR],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            env=env,
            creationflags=creationflags,
        )
        LISTENER_LAST_ERROR = ""
        return True
    except Exception as exc:
        LISTENER_PROCESS = None
        LISTENER_LAST_ERROR = str(exc)
        return False


def pe_listener_poll():
    global LISTENER_PROCESS
    if LISTENER_PROCESS is not None and LISTENER_PROCESS.poll() is not None:
        LISTENER_PROCESS = None

    if LISTENER_PROCESS is None:
        start_listener_process()
        return 3.0

    if time.time() < LISTENER_SUPPRESS_UNTIL:
        mark_pending_files_seen()
        return 1.0

    if IMPORT_DIALOG_ACTIVE or NATIVE_DIALOG_ACTIVE or NATIVE_PROGRESS is not None or EXPORT_JOB is not None:
        return 1.0

    if LISTENER_DIR and os.path.isdir(LISTENER_DIR):
        for path in sorted(Path(LISTENER_DIR).glob("incoming_*.json")):
            path_key = listener_path_key(path)
            if path_key in LISTENER_SEEN:
                continue
            try:
                if LISTENER_STARTED_AT and path.stat().st_mtime < LISTENER_STARTED_AT - 0.5:
                    LISTENER_SEEN.add(path_key)
                    continue
            except OSError:
                LISTENER_SEEN.add(path_key)
                continue
            LISTENER_SEEN.add(path_key)
            bpy.ops.pe_bridge.confirm_import_pending("INVOKE_DEFAULT", filepath=str(path))
            break

    return 1.0


def ensure_listener_timer():
    if not addon_prefs().legacy_dh_enabled:
        if LISTENER_PROCESS is not None:
            stop_listener_process()
        return 3.0
    if not listener_is_running():
        start_listener_process()
    if not bpy.app.timers.is_registered(pe_listener_poll):
        bpy.app.timers.register(pe_listener_poll, first_interval=1.0)
    return 3.0


def pending_import_files():
    directory = LISTENER_DIR or listener_temp_dir()
    if not os.path.isdir(directory):
        return []
    return sorted(Path(directory).glob("incoming_*.json"), key=lambda p: p.stat().st_mtime, reverse=True)


class PEBlenderBridgePreferences(bpy.types.AddonPreferences):
    bl_idname = __name__

    legacy_dh_enabled: BoolProperty(
        name="启用旧 DH 互导与监听",
        description="关闭时仅使用原生静态网格包，不启动 DH 后台监听",
        default=False,
    )

    bridge_exe: StringProperty(
        name="桥接程序",
        subtype="FILE_PATH",
        default=default_bridge_exe(),
    )
    dh_dll: StringProperty(
        name="DH.dll 路径（可留空自动查找）",
        subtype="FILE_PATH",
        default=DEFAULT_DH_DLL,
    )
    texture_cache_dir: StringProperty(
        name="贴图缓存目录",
        subtype="DIR_PATH",
        default=DEFAULT_TEXTURE_CACHE_DIR,
    )
    vertex_cache_dir: StringProperty(
        name="点缓存目录",
        subtype="DIR_PATH",
        default=DEFAULT_VERTEX_CACHE_DIR,
    )
    vertex_cache_use_preview_range: BoolProperty(
        name="点缓存使用预览范围",
        default=False,
    )
    vertex_cache_fps: IntProperty(
        name="点缓存帧率",
        min=0,
        max=240,
        default=0,
        description="0表示使用Blender场景帧率",
    )

    vertex_cache_convert_axis: BoolProperty(name="Blender轴转PE轴", default=True)
    vertex_cache_space: EnumProperty(
        name="缓存空间", items=(("LOCAL", "局部空间", "推荐：模型继续跟随PE父节点"),
                                  ("WORLD", "世界空间", "烘焙对象及父级整体变换")), default="LOCAL")
    vertex_cache_bind_frame: EnumProperty(
        name="绑定参考帧", items=(("FIRST", "导出第一帧", "使用导出第一帧绑定"),
                                    ("CURRENT", "当前帧", "使用当前时间轴帧绑定")), default="FIRST")

    def draw(self, context):
        layout = self.layout
        layout.prop(self, "legacy_dh_enabled")
        layout.prop(self, "bridge_exe")
        layout.prop(self, "dh_dll")
        layout.prop(self, "texture_cache_dir")
        layout.prop(self, "vertex_cache_dir")
        layout.prop(self, "vertex_cache_use_preview_range")
        layout.prop(self, "vertex_cache_fps")
        layout.prop(self, "vertex_cache_convert_axis")
        layout.prop(self, "vertex_cache_space")
        layout.prop(self, "vertex_cache_bind_frame")
        resolved = resolve_dh_dll()
        layout.label(text="当前 DH.dll：" + (resolved if resolved else "未找到"))


class PE_OT_export_json(ExportTaskMixin, bpy.types.Operator, ExportHelper):
    bl_idname = "pe_bridge.export_json"
    bl_label = "导出 PE JSON"
    filename_ext = ".json"
    selected_only: BoolProperty(name="仅选中对象", default=True)


class PE_OT_import_json(bpy.types.Operator, ImportHelper):
    bl_idname = "pe_bridge.import_json"
    bl_label = "导入 PE JSON"
    filename_ext = ".json"

    def execute(self, context):
        created = import_scene_file(self.filepath)
        self.report({"INFO"}, "已导入 %d 个对象" % len(created))
        return {"FINISHED"}


def native_node_steps(context, comparison=False):
    depsgraph = context.evaluated_depsgraph_get()
    nodes, materials = [], {}
    session = ModelTextureSession()

    def material_data(mat):
        if mat is None:
            return None
        key = mat.as_pointer()
        if key not in materials:
            # Viewport display and shader Base Color are independent in Blender.
            # Export the actual constant shader color; keep the existing
            # fallback for linked texture graphs and preserve opacity.
            rgba = list(mat.diffuse_color)
            base_color = linked_input(find_principled_bsdf(mat), ("Base Color", "BaseColor"))
            if base_color is not None and not base_color.is_linked:
                rgba[:3] = base_color.default_value[:3]
            if not all(math.isfinite(c) for c in rgba):
                raise ValueError(mat.name + '：材质颜色异常')
            data = {'name': mat.name, 'rgba': [max(0, min(1, c)) for c in rgba]}
            for channel, tex in find_material_textures(mat).items():
                if tex and tex.get('filename'):
                    data[channel] = str(Path(tex['filename']).resolve())
                    data[channel + '_name'] = tex.get('name') or Path(tex['filename']).stem
            materials[key] = data
        return materials[key]

    objects = [obj for obj in context.selected_objects if obj.type == 'MESH']
    try:
        for index, obj in enumerate(objects):
            yield 0.05 + 0.49 * index / len(objects), "读取 Blender 网格和材质"
            token = _MODEL_TEXTURE_SESSION.set(session)
            try:
                node = export_object(obj, depsgraph, geometry_only=True, native_materials=True)
                slots = node.pop('native_slots')
                mesh = node['mesh']
                groups = {}
                for index, slot_id in enumerate(mesh['material_ids']):
                    groups.setdefault(slot_id if 0 < slot_id <= len(slots) else 0, []).append(index)
                if len(groups) <= 1:
                    slot_id = next(iter(groups), 0)
                    node['material'] = material_data(slots[slot_id - 1]) if slot_id else None
                    nodes.append(node)
                    continue
                for slot_id, indices in groups.items():
                    lookup, vertices, faces = {}, [], []
                    for fi in indices:
                        face = []
                        for vi in mesh['faces'][fi]:
                            if vi not in lookup:
                                lookup[vi] = len(vertices)
                                vertices.append(mesh['vertices'][vi])
                            face.append(lookup[vi])
                        faces.append(face)
                    uv = mesh['uv_layers'][:1]
                    nodes.append(dict(node, name=node['name'] + '_Mat%02d' % slot_id,
                                      material=material_data(slots[slot_id - 1]) if slot_id else None,
                                      mesh={'vertices': vertices, 'faces': faces,
                                            'normals': [n for i in indices for n in mesh['normals'][3*i:3*i+3]],
                                            'uv_layers': [dict(uv[0], faces=[uv[0]['faces'][i] for i in indices])] if uv else []}))
            finally:
                _MODEL_TEXTURE_SESSION.reset(token)
    finally:
        session.clear()
    if comparison:
        if not nodes or any(not node['material'] or not all(node['material'].get(k) for k in (
                'diffuse_texture', 'bump_texture', 'orm_texture')) for node in nodes):
            raise ValueError('材质对照需要每个选中的网格都有底色、法线、ORM 三张贴图。')
        variants = []
        for tag, omit in (('Base', ('bump_texture', 'orm_texture')),
                          ('BaseNormal', ('orm_texture',)), ('BaseNormalORM', ())):
            for node in nodes:
                # New diagnostic paths: never change existing normal-import bindings.
                material = {k: v for k, v in node['material'].items() if k not in omit}
                variants.append(dict(node, name='__PE_AB_' + tag + '/' + node['name'], material=material))
        return variants
    return nodes


def native_nodes(context, comparison=False):
    return drain_native_steps(native_node_steps(context, comparison))


NATIVE_PROGRESS = None
NATIVE_DIALOG_ACTIVE = False
NATIVE_PROMPTED = set()
NATIVE_PLUGIN_SHA256 = 'e6a95b9f606e7e39f51b2814f2abcc987b4e1711bb01f59f017bbcd2dca9d837'


class NativeProgressMixin:
    def execute(self, context):
        if NATIVE_PROGRESS is not None or EXPORT_JOB is not None:
            self.report({'WARNING'}, '请等待当前互导结束')
            return {'CANCELLED'}
        return drain_native_steps(self.work(context))

    def invoke(self, context, event):
        global NATIVE_PROGRESS
        if NATIVE_PROGRESS is not None or EXPORT_JOB is not None:
            self.report({'WARNING'}, '请等待当前互导结束')
            return {'CANCELLED'}
        if not context.window or bpy.app.background:
            return self.execute(context)
        self._steps = self.work(context)
        self._next_step_at = time.monotonic()
        self._timer = context.window_manager.event_timer_add(.04, window=context.window)
        NATIVE_PROGRESS = (0.0, '准备互导')
        context.window_manager.progress_begin(0, 100)
        context.window_manager.modal_handler_add(self)
        self.redraw(context)
        return {'RUNNING_MODAL'}

    @staticmethod
    def redraw(context):
        for window in context.window_manager.windows:
            for area in window.screen.areas:
                if area.type == 'VIEW_3D':
                    area.tag_redraw()

    def finish_progress(self, context):
        global NATIVE_PROGRESS
        try:
            self._steps.close()
        finally:
            context.window_manager.event_timer_remove(self._timer)
            context.window_manager.progress_end()
            NATIVE_PROGRESS = None
            self.redraw(context)

    def modal(self, context, event):
        global NATIVE_PROGRESS
        if event.type != 'TIMER':
            # Avoid scene edits while the transfer is in progress.
            return {'RUNNING_MODAL'}
        try:
            now = time.monotonic()
            if now < self._next_step_at:
                return {'RUNNING_MODAL'}
            self._next_step_at = now + 0.03
            NATIVE_PROGRESS = next(self._steps)
            context.window_manager.progress_update(100 * NATIVE_PROGRESS[0])
            self.redraw(context)
        except StopIteration as done:
            self.finish_progress(context)
            return done.value
        except Exception as exc:
            self.finish_progress(context)
            self.report({'ERROR'}, str(exc))
            return {'CANCELLED'}
        return {'RUNNING_MODAL'}

    def cancel(self, context):
        self.finish_progress(context)


NATIVE_RECEIVER_CLASS = "PENativeBridgeConfirmReceiver_2"


class PE_OT_send_native(NativeProgressMixin, bpy.types.Operator):
    bl_idname = 'pe_bridge.send_native'
    bl_label = '导出选中到 PE'
    bl_description = '发送到 PE 原生桥接，在 PE 确认后才导入'

    comparison: BoolProperty(name='材质对照', default=False, options={'SKIP_SAVE'})

    def work(self, context):
        path = None
        keep = False
        try:
            import ctypes
            from ctypes import wintypes as W
            import uuid
            ui = ctypes.WinDLL('user32', use_last_error=True)
            receiver = NATIVE_RECEIVER_CLASS
            title = 'PE Native Bridge Confirm'
            ui.FindWindowExW.argtypes = (W.HWND, W.HWND, W.LPCWSTR, W.LPCWSTR)
            ui.FindWindowExW.restype = W.HWND
            hwnd = ui.FindWindowExW(None, None, receiver, title)
            if not hwnd:
                raise RuntimeError('未找到新版 PE 原生桥接。请替换 PENativeBridge.plu 并重启 PE。')
            if ui.FindWindowExW(None, hwnd, receiver, title):
                raise RuntimeError('检测到多个 PE 原生桥接窗口，请只保留一个目标 PE。')
            class CopyData(ctypes.Structure):
                _fields_ = [('id', ctypes.c_size_t), ('size', W.DWORD), ('data', ctypes.c_void_p)]
            node_data = yield from native_node_steps(context, comparison=self.comparison)
            path = Path(tempfile.gettempdir()) / ('PENativeOffer_' + uuid.uuid4().hex + '.penb')
            with path.open('xb') as handle:
                yield from penb.write_package_steps(handle, node_data)
            yield 0.97, '发送到 PE，等待接收确认'
            text = ctypes.create_unicode_buffer(str(path))
            message = CopyData(0x50454E32, ctypes.sizeof(text), ctypes.addressof(text))
            result = ctypes.c_size_t()
            send = ui.SendMessageTimeoutW
            send.argtypes = (W.HWND, W.UINT, W.WPARAM, ctypes.POINTER(CopyData), W.UINT, W.UINT, ctypes.POINTER(ctypes.c_size_t))
            send.restype = ctypes.c_ssize_t
            if not send(hwnd, 0x004A, 0, ctypes.byref(message), 0x22, 2000, ctypes.byref(result)):
                keep = True  # delivery may race the timeout; PE owns cleanup if it received the file
                raise RuntimeError('PE 未确认收到请求，请切换到 PE 检查是否弹窗，或确认两边权限级别相同。')
            if result.value == 2:
                raise RuntimeError('PE 还有一次导入请求等待处理，请先完成或取消。')
            if result.value != 1:
                raise RuntimeError('PE 没有接受网格包，请检查两边临时目录是否一致。')
            keep = True
            yield 1.0, '已送达 PE，请在 PE 确认导入'
            self.report({'INFO'}, '已发送到 PE，请在 PE 窗口确认是否导入')
            return {'FINISHED'}
        except (OSError, ValueError, RuntimeError, OverflowError) as exc:
            self.report({'ERROR'}, str(exc))
            return {'CANCELLED'}
        finally:
            if path is not None and not keep:
                path.unlink(missing_ok=True)


def import_native_steps(path):
    nodes = []
    with penb.open_nodes(path) as (handle, iterator):
        size = os.fstat(handle.fileno()).st_size
        yield 0.02, '读取并校验接收队列'
        for node in iterator:
            nodes.append(node)
            yield 0.02 + 0.46 * handle.tell() / size, '读取并校验接收队列' 
    for node in nodes:
        if node.get('material'):
            raw = node['material']
            node['material'] = dict(name=raw['name'], diffuse=argb_from_rgba(raw['rgba']), native_pack=True,
                                    opacity=raw['rgba'][3],
                                    **{key: {'filename': raw[key],
                                             'name': raw.get(key + '_name') or Path(raw[key]).stem}
                                       for key in penb.TEXTURE_KEYS if raw.get(key)})
    return (yield from import_scene_steps({"nodes": nodes}))


def import_native_package(path):
    return drain_native_steps(import_native_steps(path))


def windows_boot_cutoff_ns():
    if os.name != 'nt':
        return None
    import ctypes
    uptime = ctypes.WinDLL('kernel32').GetTickCount64
    uptime.argtypes = []
    uptime.restype = ctypes.c_ulonglong
    # Allow a small margin around boot so a fresh offer is never aged out by tick granularity.
    return time.time_ns() - uptime() * 1_000_000 - 2_000_000_000


def archive_stale_native_offer(path):
    # Keep old offers recoverable, but outside the watched directory.
    archive = path.parent / 'previous_sessions'
    archive.mkdir(exist_ok=True)
    try:
        path.rename(archive / path.name)
    except FileExistsError:
        from uuid import uuid4
        path.rename(archive / f'{path.stem}_{uuid4().hex}{path.suffix}')


def native_inbox_files():
    import re
    local = os.environ.get('LOCALAPPDATA')
    if not local:
        return []
    inbox = Path(local) / 'PEBlenderNativeInbox'
    pattern = re.compile(r'PEToBlender_\{[0-9a-fA-F-]{36}\}\.penb')
    files = []
    cutoff = windows_boot_cutoff_ns()
    for path in inbox.glob('PEToBlender_*.penb'):
        try:
            if pattern.fullmatch(path.name) and not path.is_symlink() and path.is_file():
                stat = path.stat()
                # The publisher creates a fresh file and atomically renames it into this inbox.
                # On Windows st_ctime_ns is a creation-time fallback for older Blender Python.
                created = getattr(stat, 'st_birthtime_ns', stat.st_ctime_ns)
                if cutoff is not None and max(stat.st_mtime_ns, created) < cutoff:
                    try:
                        archive_stale_native_offer(path)
                    except OSError:
                        pass  # Still exclude it if another Blender instance moved it or it is locked.
                    continue
                files.append((stat.st_mtime_ns, path))
        except OSError:
            continue
    return [path for _, path in sorted(files)]


class PE_OT_receive_native(NativeProgressMixin, bpy.types.Operator):
    bl_idname = 'pe_bridge.receive_native'
    bl_label = '接收 PE 模型'
    bl_description = '导入 PE 端发送的下一份网格包，不会启动旧 DH 监听'
    bl_options = {'REGISTER', 'UNDO'}

    package_name: StringProperty(options={'HIDDEN', 'SKIP_SAVE'})

    def work(self, context):
        files = native_inbox_files()
        if self.package_name:
            path = next((file for file in files if file.name == self.package_name), None)
            if path is None:
                self.report({'WARNING'}, '这份模型已不在接收队列中。')
                return {'CANCELLED'}
        elif files:
            path = files[0]
        else:
            self.report({'WARNING'}, '没有待接收的模型。请在 PE 选中节点，再点「导出到 Blender」。')
            return {'CANCELLED'}
        try:
            created = yield from import_native_steps(path)
        except (OSError, ValueError, RuntimeError, EOFError) as exc:
            self.report({'ERROR'}, f'{path.name} 导入失败：{exc}；原包保留')
            return {'CANCELLED'}
        try:
            path.unlink()
        except OSError as exc:
            self.report({'WARNING'}, f'模型已导入，但未能删除接收队列文件：{exc}')
            return {'FINISHED'}
        yield 1.0, '接收完成'
        self.report({'INFO'}, '已从 PE 接收 %d 个网格' % len(created))
        return {'FINISHED'}


class PE_OT_confirm_receive_native(bpy.types.Operator):
    bl_idname = 'pe_bridge.confirm_receive_native'
    bl_label = '收到 PE 模型'

    package_name: StringProperty(options={'HIDDEN', 'SKIP_SAVE'})

    def invoke(self, context, event):
        global NATIVE_DIALOG_ACTIVE
        if NATIVE_DIALOG_ACTIVE:
            return {'CANCELLED'}
        wm = context.window_manager
        # Blender positions property dialogs around the mouse. Temporarily place
        # the cursor at the active window center so the receive prompt opens there.
        restore_cursor = (getattr(event, 'mouse_x', -1), getattr(event, 'mouse_y', -1))
        try:
            if context.window and context.window.width > 0 and context.window.height > 0:
                context.window.cursor_warp(context.window.width // 2, context.window.height // 2)
        except (AttributeError, RuntimeError):
            restore_cursor = (-1, -1)
        if 'confirm_text' in bpy.types.WindowManager.bl_rna.functions['invoke_props_dialog'].parameters:
            result = wm.invoke_props_dialog(self, width=360, title=self.bl_label, confirm_text='导入模型')
        else:
            result = wm.invoke_props_dialog(self, width=360)
        NATIVE_DIALOG_ACTIVE = 'RUNNING_MODAL' in result
        if restore_cursor[0] >= 0 and restore_cursor[1] >= 0:
            def restore():
                try:
                    if context.window:
                        context.window.cursor_warp(*restore_cursor)
                except (AttributeError, RuntimeError):
                    pass
                return None
            bpy.app.timers.register(restore, first_interval=0.15)
        return result

    def draw(self, context):
        self.layout.label(text='PE 发来了一份模型。', icon='IMPORT')
        self.layout.label(text='是否导入到当前 Blender 场景？')

    def execute(self, context):
        global NATIVE_DIALOG_ACTIVE
        NATIVE_DIALOG_ACTIVE = False
        if not self.package_name:
            return {'CANCELLED'}
        result = bpy.ops.pe_bridge.receive_native('INVOKE_DEFAULT', package_name=self.package_name)
        return {'CANCELLED'} if 'CANCELLED' in result else {'FINISHED'}

    def cancel(self, context):
        global NATIVE_DIALOG_ACTIVE
        NATIVE_DIALOG_ACTIVE = False


def native_inbox_poll():
    if bpy.app.background or NATIVE_DIALOG_ACTIVE or IMPORT_DIALOG_ACTIVE or NATIVE_PROGRESS is not None or EXPORT_JOB is not None:
        return 1.0
    wm = bpy.context.window_manager
    if wm is None or not wm.windows:
        return 1.0
    files = native_inbox_files()
    NATIVE_PROMPTED.intersection_update(path.name for path in files)
    path = next((path for path in files if path.name not in NATIVE_PROMPTED), None)
    if path is None:
        return 1.0
    window = bpy.context.window or wm.windows[0]
    try:
        with bpy.context.temp_override(window=window):
            result = bpy.ops.pe_bridge.confirm_receive_native('INVOKE_DEFAULT', package_name=path.name)
        if 'RUNNING_MODAL' in result:
            # Cancel keeps this package available for manual reception, but does not re-prompt.
            NATIVE_PROMPTED.add(path.name)
    except RuntimeError as exc:
        print(f'PE Bridge: could not show native receive prompt: {exc}')
    return 1.0


@bpy.app.handlers.persistent
def reset_native_dialog_on_load(_dummy):
    global NATIVE_DIALOG_ACTIVE
    NATIVE_DIALOG_ACTIVE = False


def pe_is_running(executable):
    if os.name != 'nt':
        raise RuntimeError('PE 原生插件仅支持 Windows 版 PE')
    powershell = (Path(os.environ.get('SystemRoot', r'C:\Windows')) / 'System32' /
                  'WindowsPowerShell' / 'v1.0' / 'powershell.exe')
    script = (
        "$ErrorActionPreference='Stop'; [Console]::OutputEncoding=[Text.Encoding]::UTF8; "
        "$rows=@(Get-CimInstance Win32_Process -Filter \"Name='PostEngineer.exe'\" | "
        "Select-Object ProcessId,ExecutablePath); ConvertTo-Json -InputObject $rows -Compress"
    )
    try:
        result = subprocess.run(
            [str(powershell), '-NoProfile', '-NonInteractive', '-Command', script],
            capture_output=True, encoding='utf-8', check=True, timeout=10,
            creationflags=subprocess.CREATE_NO_WINDOW,
        )
        rows = json.loads(result.stdout)
        if not isinstance(rows, list):
            raise ValueError('expected process list')
    except (subprocess.SubprocessError, OSError, ValueError) as exc:
        raise RuntimeError('无法读取 PE 进程状态，未替换插件。请检查 Windows 进程查询是否可用。') from exc
    target = os.path.normcase(str(executable.resolve()))
    unknown = []
    for row in rows:
        running_path = row.get('ExecutablePath')
        if not running_path:
            unknown.append(str(row.get('ProcessId', '?')))
            continue
        if os.path.normcase(str(Path(running_path).resolve())) == target:
            return True
    if unknown:
        raise RuntimeError('发现 PE 进程（PID：' + ', '.join(unknown) +
                           '），但无法读取安装路径。未替换插件，请在任务管理器检查是否有后台 PE。')
    return False


def install_native_pe_plugin(install_dir):
    plugins = install_dir if install_dir.name.casefold() == 'plugins' else install_dir / 'Plugins'
    if not (plugins.parent / 'PostEngineer.exe').is_file():
        raise RuntimeError('请选择包含 PostEngineer.exe 的 PE 安装目录，或其 Plugins 文件夹')
    filename = 'PENativeBridge.plu'
    source = Path(__file__).resolve().parent / 'payload' / filename
    destination = plugins / filename
    if not source.is_file() or hashlib.sha256(source.read_bytes()).hexdigest() != NATIVE_PLUGIN_SHA256:
        raise RuntimeError('安装包内的 PE 互导插件缺失或校验失败，请重新安装 Blender 互导插件')
    if destination.is_file() and hashlib.sha256(destination.read_bytes()).hexdigest() == NATIVE_PLUGIN_SHA256:
        return False
    if pe_is_running(plugins.parent / 'PostEngineer.exe'):
        raise RuntimeError('所选目录的 PE 仍在运行。请先保存工程并退出该 PE，再安装互导插件。')
    plugins.mkdir(parents=True, exist_ok=True)
    fd, temporary = tempfile.mkstemp(prefix='.penative_install_', suffix='.tmp', dir=plugins)
    os.close(fd)
    staged = Path(temporary)
    try:
        shutil.copyfile(source, staged)
        if hashlib.sha256(staged.read_bytes()).hexdigest() != NATIVE_PLUGIN_SHA256:
            raise RuntimeError('安装文件校验失败，原插件未替换')
        if destination.is_file():
            from datetime import datetime
            stamp = datetime.now().strftime('%Y%m%d_%H%M%S_%f')
            shutil.copyfile(destination, destination.with_name(f'{filename}.backup_{stamp}'))
        try:
            os.replace(staged, destination)
        except OSError as exc:
            if getattr(exc, 'winerror', None) in (32, 33):
                raise RuntimeError(f'插件文件正被占用，未替换：{destination}') from exc
            raise
    finally:
        staged.unlink(missing_ok=True)
    return True


class PE_OT_install_native_plugin(bpy.types.Operator):
    bl_idname = 'pe_bridge.install_native_plugin'
    bl_label = '安装互导插件到 PE'
    bl_description = '更新 PE 原生模型互导插件；不改动动画插件或旧 DH'

    directory: StringProperty(name='PE 安装目录', subtype='DIR_PATH')

    def invoke(self, context, event):
        context.window_manager.fileselect_add(self)
        return {'RUNNING_MODAL'}

    def execute(self, context):
        try:
            if not self.directory.strip():
                raise RuntimeError('请选择 PE 安装目录')
            changed = install_native_pe_plugin(Path(bpy.path.abspath(self.directory)).resolve())
        except OSError as exc:
            self.report({'ERROR'}, f'无法写入 PE 插件目录，请检查写入权限或文件是否被占用：{exc}')
            return {'CANCELLED'}
        except RuntimeError as exc:
            self.report({'ERROR'}, str(exc))
            return {'CANCELLED'}
        message = 'PE 互导插件已安装，打开 PE 后生效' if changed else 'PE 互导插件已是此版本，无需替换'
        self.report({'INFO'}, message)
        return {'FINISHED'}


class PE_OT_export_to_pe(ExportTaskMixin, bpy.types.Operator):
    bl_idname = "pe_bridge.export_to_pe"
    bl_label = "导出到 PE"
    selected_only: BoolProperty(name="仅选中对象", default=True)


class PE_OT_import_from_pe(bpy.types.Operator):
    bl_idname = "pe_bridge.import_from_pe"
    bl_label = "从 PE 导入模型"

    def execute(self, context):
        suppress_listener_dialogs(30.0)
        stop_listener_process()
        cleanup_stale_bridge_listeners()
        try:
            with tempfile.TemporaryDirectory(prefix="pe_blender_") as temp_dir:
                json_path = str(Path(temp_dir) / "scene.json")
                run_bridge("import", output_path=json_path)
                created = import_scene_file(json_path)
        finally:
            suppress_listener_dialogs(3.0)
            start_listener_process()

        self.report({"INFO"}, "已从 PE 导入 %d 个对象" % len(created))
        return {"FINISHED"}


class PE_OT_start_listener(bpy.types.Operator):
    bl_idname = "pe_bridge.start_listener"
    bl_label = "重启 PE 监听"

    def execute(self, context):
        if listener_is_running():
            stop_listener_process()
        cleanup_stale_bridge_listeners()
        ok = start_listener_process()
        if not bpy.app.timers.is_registered(pe_listener_poll):
            bpy.app.timers.register(pe_listener_poll, first_interval=1.0)
        if ok:
            self.report({"INFO"}, "PE 监听已启动")
        else:
            self.report({"ERROR"}, "PE 监听启动失败: " + LISTENER_LAST_ERROR)
        return {"FINISHED"}


class PE_OT_stop_listener(bpy.types.Operator):
    bl_idname = "pe_bridge.stop_listener"
    bl_label = "停止 PE 监听"

    def execute(self, context):
        if LISTENER_PROCESS is not None and LISTENER_PROCESS.poll() is None:
            stop_listener_process()
            self.report({"INFO"}, "PE 监听已停止")
        else:
            self.report({"INFO"}, "PE 监听未运行")
        return {"FINISHED"}


class PE_OT_confirm_import_pending(bpy.types.Operator):
    bl_idname = "pe_bridge.confirm_import_pending"
    bl_label = "导入 PE 导出的模型"

    filepath: StringProperty(subtype="FILE_PATH")

    def invoke(self, context, event):
        global IMPORT_DIALOG_ACTIVE
        if IMPORT_DIALOG_ACTIVE:
            return {"CANCELLED"}
        IMPORT_DIALOG_ACTIVE = True
        return context.window_manager.invoke_props_dialog(self, width=360)

    def draw(self, context):
        layout = self.layout
        layout.label(text="检测到 PostEngineer 导出的模型。")
        layout.label(text="点击“导入 PE 导出的模型”导入到当前 Blender 场景。")

    def execute(self, context):
        global IMPORT_DIALOG_ACTIVE
        try:
            created = import_scene_file(self.filepath)
        except Exception as exc:
            self.report({'ERROR'}, str(exc))
            return {'CANCELLED'}
        finally:
            IMPORT_DIALOG_ACTIVE = False
        try:
            os.remove(self.filepath)
        except OSError:
            pass
        IMPORT_DIALOG_ACTIVE = False
        self.report({"INFO"}, "已从 PE 导入 %d 个对象" % len(created))
        return {"FINISHED"}

    def cancel(self, context):
        global IMPORT_DIALOG_ACTIVE
        IMPORT_DIALOG_ACTIVE = False


class PE_OT_import_latest_pending(bpy.types.Operator):
    bl_idname = "pe_bridge.import_latest_pending"
    bl_label = "导入待处理模型"

    def execute(self, context):
        files = pending_import_files()
        if not files:
            self.report({"INFO"}, "没有待处理的 PE 导出模型")
            return {"CANCELLED"}
        bpy.ops.pe_bridge.confirm_import_pending("INVOKE_DEFAULT", filepath=str(files[0]))
        return {"FINISHED"}


class PE_OT_clean_texture_cache(bpy.types.Operator):
    bl_idname = "pe_bridge.clean_texture_cache"
    bl_label = "清理贴图缓存"

    def execute(self, context):
        removed_count, removed_bytes = clean_texture_cache_duplicates()
        mb = removed_bytes / (1024 * 1024)
        self.report({"INFO"}, "已清理 %d 个重复贴图，释放 %.2f MB" % (removed_count, mb))
        return {"FINISHED"}


class PE_PT_bridge_panel(bpy.types.Panel):
    bl_label = "PostEngineer 互导"
    bl_idname = "PE_PT_bridge_panel"
    bl_space_type = "VIEW_3D"
    bl_region_type = "UI"
    bl_category = "PE Bridge"

    def draw(self, context):
        layout = self.layout
        if EXPORT_JOB:
            box = layout.box()
            box.label(text=EXPORT_JOB.stage + "模型", icon='EXPORT')
            box.progress(factor=EXPORT_JOB.fraction, type='BAR', text="%.0f%%" % (EXPORT_JOB.fraction*100))
            box.label(text=EXPORT_JOB.label)
            row = box.row()
            row.enabled = EXPORT_JOB.cancellable
            row.operator('pe_bridge.cancel_export', icon='CANCEL')
        if NATIVE_PROGRESS is not None:
            fraction, label = NATIVE_PROGRESS
            box = layout.box()
            box.label(text=label)
            if 'progress' in bpy.types.UILayout.bl_rna.functions:
                box.progress(factor=fraction, type='BAR', text=f'{fraction:.0%}')
            else:
                box.label(text=f'{fraction:.0%}')
        native = layout.column(align=True)
        native.enabled = EXPORT_JOB is None and NATIVE_PROGRESS is None
        native.operator_context = 'INVOKE_DEFAULT'
        native.label(text="PE 原生互导")
        native.operator("pe_bridge.send_native", icon="EXPORT").comparison = False
        native.operator("pe_bridge.receive_native", icon="IMPORT")
        native.operator("pe_bridge.install_native_plugin", text="安装互导插件到 PE…", icon="PLUGIN")
        prefs = addon_prefs()
        layout.prop(prefs, "legacy_dh_enabled")
        pending_count = 0
        if prefs.legacy_dh_enabled:
            layout.operator('pe_bridge.export_report', icon='TEXT')
            col = layout.column(align=True)
            col.enabled = EXPORT_JOB is None
            op = col.operator("pe_bridge.export_to_pe", text="导出选中到 PE（DH）")
            op.selected_only = True
            op = col.operator("pe_bridge.export_to_pe", text="导出场景到 PE（DH）")
            op.selected_only = False
            pending_count = len(pending_import_files())
            import_text = "导入待处理模型" if pending_count else "从 PE 导入模型（DH）"
            col.operator("pe_bridge.import_from_pe", text=import_text)

        cache_ui = context.window_manager
        cache_header = layout.row(align=True)
        cache_header.prop(
            cache_ui,
            "pevc_show_cache",
            text="PEVC 动画缓存",
            emboss=False,
            icon="TRIA_DOWN" if cache_ui.pevc_show_cache else "TRIA_RIGHT",
        )
        if cache_ui.pevc_show_cache:
            cache_box = layout.box()
            cache_box.enabled = EXPORT_JOB is None
            pevc.draw_controls(cache_box, context)
        layout.separator()
        if prefs.legacy_dh_enabled:
            status = "运行中" if listener_is_running() else "启动中/未连接"
            layout.label(text="DH 监听状态：" + status)
            if pending_count:
                layout.label(text="待导入模型：%d 个" % pending_count)
        controls = layout.column()
        controls.enabled = EXPORT_JOB is None
        if prefs.legacy_dh_enabled:
            controls.operator("pe_bridge.start_listener", text="重启 DH 监听")
        controls.operator("pe_bridge.clean_texture_cache", text="清理贴图缓存")


classes = (
    PEBlenderBridgePreferences,
    PE_OT_cancel_export,
    PE_OT_export_report,
    PE_OT_export_json,
    PE_OT_import_json,
    PE_OT_send_native,
    PE_OT_receive_native,
    PE_OT_confirm_receive_native,
    PE_OT_install_native_plugin,
    PE_OT_export_to_pe,
    PE_OT_import_from_pe,
    PE_OT_start_listener,
    PE_OT_stop_listener,
    PE_OT_confirm_import_pending,
    PE_OT_import_latest_pending,
    PE_OT_clean_texture_cache,
    PE_PT_bridge_panel,
)


def register():
    bpy.types.WindowManager.pevc_show_cache = bpy.props.BoolProperty(
        name="PEVC 动画缓存",
        description="展开或折叠 PEVC 动画缓存设置",
        default=False,
        options={"SKIP_SAVE"},
    )
    for cls in classes:
        bpy.utils.register_class(cls)
    pevc.register()
    if not bpy.app.background:
        bpy.app.handlers.load_pre.append(reset_native_dialog_on_load)
        bpy.app.timers.register(native_inbox_poll, first_interval=1.0, persistent=True)
    if not bpy.app.timers.is_registered(ensure_listener_timer):
        bpy.app.timers.register(ensure_listener_timer, first_interval=1.0)


def unregister():
    if EXPORT_JOB is not None or NATIVE_PROGRESS is not None:
        raise RuntimeError('请先等待当前导出结束，或取消后再禁用插件')
    if bpy.app.timers.is_registered(native_inbox_poll):
        bpy.app.timers.unregister(native_inbox_poll)
    if reset_native_dialog_on_load in bpy.app.handlers.load_pre:
        bpy.app.handlers.load_pre.remove(reset_native_dialog_on_load)
    reset_native_dialog_on_load(None)
    NATIVE_PROMPTED.clear()
    if bpy.app.timers.is_registered(ensure_listener_timer):
        bpy.app.timers.unregister(ensure_listener_timer)
    if bpy.app.timers.is_registered(pe_listener_poll):
        bpy.app.timers.unregister(pe_listener_poll)
    stop_listener_process()
    pevc.unregister()
    for cls in reversed(classes):
        bpy.utils.unregister_class(cls)
    del bpy.types.WindowManager.pevc_show_cache


if __name__ == "__main__":
    register()

