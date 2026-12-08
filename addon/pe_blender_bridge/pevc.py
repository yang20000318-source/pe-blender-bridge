import hashlib
import os
import re
import shutil
import struct
import sys
import tempfile
from array import array
from pathlib import Path

from types import SimpleNamespace

import bpy
from bpy.props import BoolProperty, EnumProperty, IntProperty, StringProperty
from bpy_extras.io_utils import ExportHelper


ADDON_ID = __name__
DEFAULT_PE_DATA_DIR = r"D:\ruanjian\平台\PE-win-x64-202608051630-develop\Data"


def safe_name(name):
    text = []
    for ch in name or "mesh":
        if ch.isalnum() or ch in ("-", "_"):
            text.append(ch)
        else:
            text.append("_")
    result = "".join(text).strip("_")
    return result or "mesh"


def default_output_dir():
    if os.path.isdir(DEFAULT_PE_DATA_DIR):
        return DEFAULT_PE_DATA_DIR
    return os.path.join(tempfile.gettempdir(), "pe_vertex_cache")


def addon_prefs():
    addon = bpy.context.preferences.addons.get(ADDON_ID)
    if not addon:
        return None
    prefs = addon.preferences
    return SimpleNamespace(
        output_dir=prefs.vertex_cache_dir,
        use_preview_range=prefs.vertex_cache_use_preview_range,
        fps_override=prefs.vertex_cache_fps,
        convert_axis=prefs.vertex_cache_convert_axis,
        cache_space=prefs.vertex_cache_space,
        bind_frame_mode=prefs.vertex_cache_bind_frame,
    )


def pref_output_dir():
    prefs = addon_prefs()
    value = getattr(prefs, "output_dir", "") if prefs else ""
    if value and value.strip():
        return bpy.path.abspath(value.strip())
    return default_output_dir()


def frame_range_from_scene(scene, use_preview):
    if use_preview and scene.use_preview_range:
        return int(scene.frame_preview_start), int(scene.frame_preview_end)
    return int(scene.frame_start), int(scene.frame_end)


def convert_point(co, convert_axis):
    if not convert_axis:
        return (co.x, co.y, co.z)
    return (co.x, co.z, -co.y)


def fmt_float(value):
    if abs(value) <= 1e-8:
        return "0"
    return ("%.6f" % value).rstrip("0").rstrip(".")


def encode_token(value):
    return str(value or "").replace("%", "%25").replace(" ", "%20")


def material_base_color(material):
    if material is None:
        return (0.8, 0.8, 0.8, 1.0)
    color = getattr(material, "diffuse_color", None)
    if color:
        return tuple(float(v) for v in color[:4])
    return (0.8, 0.8, 0.8, 1.0)


def find_image_texture(material):
    if material is None or not material.use_nodes or not material.node_tree:
        return ""
    for node in material.node_tree.nodes:
        if node.bl_idname == "ShaderNodeTexImage" and node.image:
            path = bpy.path.abspath(node.image.filepath or "")
            if path:
                return path
    return ""


def copy_texture_to_sidecar(texture_path, cache_path):
    if not texture_path or not os.path.isfile(texture_path):
        return ""
    texture_dir = cache_path.with_suffix("").as_posix() + "_textures"
    texture_dir = Path(texture_dir)
    texture_dir.mkdir(parents=True, exist_ok=True)
    dst = texture_dir / Path(texture_path).name
    try:
        if Path(texture_path).resolve() != dst.resolve():
            shutil.copy2(texture_path, dst)
    except Exception:
        return texture_path
    return str(dst)


def collect_materials(obj, cache_path):
    materials = []
    for slot in obj.material_slots:
        mat = slot.material
        name = safe_name(mat.name if mat else "Material")
        color = material_base_color(mat)
        texture = copy_texture_to_sidecar(find_image_texture(mat), cache_path)
        materials.append({
            "name": name,
            "color": color,
            "texture": texture,
        })
    if not materials:
        materials.append({
            "name": "Default",
            "color": (0.8, 0.8, 0.8, 1.0),
            "texture": "",
        })
    return materials


def selected_mesh_objects(context):
    selected = [obj for obj in context.selected_objects if obj and obj.type == "MESH"]
    if selected:
        return selected
    obj = context.object
    if obj and obj.type == "MESH":
        return [obj]
    return []


def evaluated_mesh_for_object(obj, depsgraph):
    evaluated = obj.evaluated_get(depsgraph)
    mesh = evaluated.to_mesh(preserve_all_data_layers=True, depsgraph=depsgraph)
    return evaluated, mesh


def collect_frame_mesh(obj, depsgraph, convert_axis, cache_space="LOCAL"):
    evaluated, mesh = evaluated_mesh_for_object(obj, depsgraph)
    try:
        mesh.calc_loop_triangles()
        use_world_space = cache_space == "WORLD"
        matrix = evaluated.matrix_world
        uv_layer = mesh.uv_layers.active.data if mesh.uv_layers.active else None

        points = []
        uvs = []
        faces = []
        face_materials = []
        loop_vertex_map = {}

        for tri in mesh.loop_triangles:
            tri_indices = []
            for loop_index in tri.loops:
                vertex_index = mesh.loops[loop_index].vertex_index
                uv = uv_layer[loop_index].uv if uv_layer else None
                uv_key = (
                    round(float(uv.x), 6),
                    round(float(uv.y), 6),
                ) if uv else (0.0, 0.0)
                key = (int(vertex_index), uv_key)
                new_index = loop_vertex_map.get(key)
                if new_index is None:
                    vertex = mesh.vertices[vertex_index]
                    co = matrix @ vertex.co if use_world_space else vertex.co
                    points.extend(convert_point(co, convert_axis))
                    uvs.extend((uv_key[0], 1.0 - uv_key[1]))
                    new_index = len(points) // 3 - 1
                    loop_vertex_map[key] = new_index
                tri_indices.append(new_index)

            faces.extend(tri_indices)
            poly_index = tri.polygon_index
            mat_index = int(mesh.polygons[poly_index].material_index) if poly_index < len(mesh.polygons) else 0
            face_materials.append(max(0, mat_index))

        return points, faces, uvs, face_materials
    finally:
        evaluated.to_mesh_clear()


def collect_scene_frame_mesh(objects, depsgraph, convert_axis, material_offsets, cache_space="LOCAL"):
    points = []
    faces = []
    uvs = []
    face_materials = []
    point_offset = 0

    for obj in objects:
        obj_points, obj_faces, obj_uvs, obj_face_materials = collect_frame_mesh(
            obj, depsgraph, convert_axis, cache_space
        )
        points.extend(obj_points)
        uvs.extend(obj_uvs)
        faces.extend(index + point_offset for index in obj_faces)

        material_offset = material_offsets.get(obj.name, 0)
        face_materials.extend(material_offset + material_index for material_index in obj_face_materials)

        point_offset += len(obj_points) // 3

    return points, faces, uvs, face_materials


def collect_scene_materials(objects, cache_path):
    materials = []
    material_offsets = {}
    for obj in objects:
        material_offsets[obj.name] = len(materials)
        obj_materials = collect_materials(obj, cache_path)
        for mat in obj_materials:
            item = dict(mat)
            item["name"] = "%s_%s" % (safe_name(obj.name), item["name"])
            materials.append(item)
    if not materials:
        materials.append({
            "name": "Default",
            "color": (0.8, 0.8, 0.8, 1.0),
            "texture": "",
        })
    return materials, material_offsets


def topology_hash(faces):
    payload = ",".join(str(index) for index in faces).encode("ascii")
    return hashlib.sha256(payload).hexdigest()


def _write_binary_vector(handle, typecode, values):
    values = values or []
    handle.write(struct.pack("<Q", len(values)))
    if not values:
        return
    data = array(typecode, values)
    if sys.byteorder != "little":
        data.byteswap()
    data.tofile(handle)


def _write_binary_string(handle, value):
    data = str(value or "").encode("utf-8")
    handle.write(struct.pack("<I", len(data)))
    handle.write(data)


def _vertex_colors(point_count, faces, face_materials, materials):
    material_colors = [component for mat in materials for component in mat["color"]]
    colors = [0.0] * (point_count * 4)
    hits = [0] * point_count
    if material_colors and face_materials:
        for face_index in range(len(faces) // 3):
            material_index = face_materials[face_index] if face_index < len(face_materials) else 0
            if material_index < 0 or material_index * 4 + 3 >= len(material_colors):
                material_index = 0
            rgba = material_colors[material_index * 4:material_index * 4 + 4]
            for vertex_index in faces[face_index * 3:face_index * 3 + 3]:
                if 0 <= vertex_index < point_count:
                    offset = vertex_index * 4
                    for component in range(4):
                        colors[offset + component] += rgba[component]
                    hits[vertex_index] += 1
        for vertex_index, count in enumerate(hits):
            offset = vertex_index * 4
            if count:
                for component in range(4):
                    colors[offset + component] /= count
            else:
                colors[offset:offset + 4] = [0.8, 0.8, 0.8, 1.0]
    else:
        for vertex_index in range(point_count):
            factor = vertex_index / max(1, point_count - 1)
            colors[vertex_index * 4:vertex_index * 4 + 4] = [1.0-factor, 0.2+0.7*factor, factor, 1.0]
    return colors, material_colors


def write_pevc_binary(source_path, point_count, face_count, fps, cache_space,
                              bind_frame, frame_start, faces, uvs, face_materials,
                              materials, frames):
    """Write a standalone binary PEVC atomically; no text or sidecar required."""
    source_path = Path(source_path)
    target = source_path
    temporary = Path(str(target) + ".tmp")
    colors, material_colors = _vertex_colors(point_count, faces, face_materials, materials)
    try:
        with temporary.open("wb") as handle:
            handle.write(b"PEVCBIN2")
            handle.write(struct.pack(
                "<Iiiiiii",
                2,
                3, point_count, face_count, max(1, int(fps)),
                int(bind_frame - frame_start), int(frame_start),
            ))
            _write_binary_string(handle, cache_space.lower())
            _write_binary_string(handle, topology_hash(faces))
            _write_binary_vector(handle, "I", faces)
            _write_binary_vector(handle, "f", uvs)
            _write_binary_vector(handle, "i", face_materials)
            _write_binary_vector(handle, "f", colors)
            _write_binary_vector(handle, "f", material_colors)
            handle.write(struct.pack("<Q", len(frames)))
            for points in frames:
                _write_binary_vector(handle, "f", points)
            handle.write(struct.pack("<Q", len(materials)))
            for material in materials:
                _write_binary_string(handle, material["name"])
            handle.write(struct.pack("<Q", len(materials)))
            for material in materials:
                _write_binary_string(handle, material["texture"])
        os.replace(str(temporary), str(target))
    except Exception:
        try:
            temporary.unlink()
        except OSError:
            pass
        raise


def export_vertex_cache(
    filepath,
    obj,
    frame_start,
    frame_end,
    fps,
    convert_axis,
    cache_space="LOCAL",
    bind_frame=None,
):
    if obj is None or obj.type != "MESH":
        raise RuntimeError("请选择一个或多个网格对象")
    if frame_end < frame_start:
        raise RuntimeError("结束帧不能小于开始帧")
    if cache_space not in {"LOCAL", "WORLD"}:
        raise RuntimeError("不支持的缓存空间：%s" % cache_space)
    bind_frame = frame_start if bind_frame is None else int(bind_frame)
    if bind_frame < frame_start or bind_frame > frame_end:
        raise RuntimeError("绑定参考帧必须位于导出帧范围内")

    out_path = Path(bpy.path.abspath(filepath))
    out_path.parent.mkdir(parents=True, exist_ok=True)
    materials = collect_materials(obj, out_path)

    scene = bpy.context.scene
    original_frame = scene.frame_current
    frames = []
    base_faces = None
    base_uvs = None
    base_face_materials = None
    base_point_count = None

    try:
        for frame in range(frame_start, frame_end + 1):
            scene.frame_set(frame)
            bpy.context.view_layer.update()
            depsgraph = bpy.context.evaluated_depsgraph_get()
            points, faces, uvs, face_materials = collect_frame_mesh(
                obj, depsgraph, convert_axis, cache_space
            )
            point_count = len(points) // 3
            if base_point_count is None:
                base_point_count = point_count
                base_faces = faces
                base_uvs = uvs
                base_face_materials = face_materials
            elif point_count != base_point_count:
                raise RuntimeError("动画拓扑变化：第 %d 帧顶点数不同" % frame)
            elif faces != base_faces:
                raise RuntimeError("动画拓扑变化：第 %d 帧三角面索引不同" % frame)
            elif face_materials != base_face_materials:
                raise RuntimeError("动画拓扑变化：第 %d 帧材质分配不同" % frame)
            frames.append(points)
    finally:
        scene.frame_set(original_frame)
        bpy.context.view_layer.update()

    if not frames or base_point_count is None or not base_faces:
        raise RuntimeError("没有采样到可导出的网格数据")

    face_count = len(base_faces) // 3
    write_pevc_binary(
        out_path, base_point_count, face_count, fps, cache_space, bind_frame,
        frame_start, base_faces, base_uvs or [],
        [min(i, len(materials) - 1) for i in (base_face_materials or [])],
        materials, frames,
    )
    return str(out_path), len(frames), base_point_count, face_count


def unique_cache_path(output_dir, object_name, used_paths=None):
    """Return a collision-free .pevc path for one Blender object."""
    used_paths = used_paths if used_paths is not None else set()
    base = safe_name(object_name)
    candidate = Path(output_dir) / (base + ".pevc")
    index = 2
    while str(candidate).lower() in used_paths:
        candidate = Path(output_dir) / ("%s_%d.pevc" % (base, index))
        index += 1
    used_paths.add(str(candidate).lower())
    return candidate


def clean_manifest_name(value):
    name = os.path.basename(str(value or "").strip())
    if not name:
        name = "pevc_batch.pevcbatch"
    if not name.lower().endswith(".pevcbatch"):
        name += ".pevcbatch"
    return re.sub(r'[<>:"/\\|?*\x00-\x1f]', "_", name)


def export_vertex_cache_batch(
    output_dir,
    objects,
    frame_start,
    frame_end,
    fps,
    convert_axis,
    cache_space="LOCAL",
    bind_frame=None,
    manifest_name="pevc_batch.pevcbatch",
):
    if not objects:
        raise RuntimeError("请先选择一个或多个网格模型")

    output_dir = Path(bpy.path.abspath(str(output_dir)))
    output_dir.mkdir(parents=True, exist_ok=True)
    manifest_name = clean_manifest_name(manifest_name)
    cache_prefix = Path(manifest_name).stem
    used_paths = set()
    results = []
    manifest_items = []
    for obj in objects:
        path = unique_cache_path(output_dir, cache_prefix + "_" + obj.name, used_paths)
        result = export_vertex_cache(
            str(path),
            obj,
            frame_start,
            frame_end,
            fps,
            convert_axis,
            cache_space,
            bind_frame,
        )
        results.append(result)
        manifest_items.append((obj.name, result[0]))

    manifest_path = output_dir / clean_manifest_name(manifest_name)
    with manifest_path.open("w", encoding="utf-8", newline="\n") as manifest:
        manifest.write("PEVCBATCH 1\n")
        manifest.write("fps %d\n" % max(1, int(fps)))
        manifest.write("count %d\n" % len(manifest_items))
        for object_name, cache_path in manifest_items:
            clean_name = str(object_name).replace("\t", " ").replace("\r", " ").replace("\n", " ")
            relative_path = os.path.relpath(str(cache_path), str(manifest_path.parent))
            clean_path = relative_path.replace("\t", " ").replace("\r", " ").replace("\n", " ")
            manifest.write("item\t%s\t%s\n" % (clean_name, clean_path))
    return results, str(manifest_path)


class PEBRIDGEVC_OT_export_batch(bpy.types.Operator, ExportHelper):
    bl_idname = "pe_bridge_vcache.export_batch"
    bl_label = "导出 PEVC"
    bl_options = {"REGISTER"}
    filename_ext = ".pevcbatch"
    filter_glob: StringProperty(default="*.pevcbatch", options={"HIDDEN"})

    def draw(self, context):
        self.layout.label(text="导出选中网格的二进制 PEVC")
        self.layout.label(text="底部文件名为 PE 使用的动画清单名")

    def invoke(self, context, event):
        if not selected_mesh_objects(context):
            self.report({"ERROR"}, "请先选择一个或多个网格模型")
            return {"CANCELLED"}
        if not self.filepath:
            self.filepath = os.path.join(pref_output_dir(), "pevc_batch.pevcbatch")
        return super().invoke(context, event)

    def execute(self, context):
        prefs = addon_prefs()
        objects = selected_mesh_objects(context)
        start, end = frame_range_from_scene(context.scene, bool(prefs and prefs.use_preview_range))
        fps = int(prefs.fps_override) if prefs and prefs.fps_override > 0 else int(context.scene.render.fps)
        cache_space = prefs.cache_space if prefs else "LOCAL"
        bind_frame = context.scene.frame_current if prefs and prefs.bind_frame_mode == "CURRENT" else start
        if not self.filepath.strip():
            self.report({"ERROR"}, "请选择动画清单的保存位置和文件名")
            return {"CANCELLED"}
        manifest = Path(bpy.path.abspath(self.filepath))
        out_dir = manifest.parent
        try:
            results, manifest_path = export_vertex_cache_batch(
                out_dir,
                objects,
                start,
                end,
                fps,
                bool(prefs.convert_axis) if prefs else True,
                cache_space,
                bind_frame,
                manifest.name,
            )
            self.report({"INFO"}, "已导出 %d 个二进制 PEVC；动画清单：%s" % (len(results), manifest_path))
            return {"FINISHED"}
        except Exception as exc:
            self.report({"ERROR"}, str(exc))
            return {"CANCELLED"}










PE_PLUGIN_SHA256 = '1d32a307292496c6d0b218226d13ebb8999b0cf2b81c87d70a1d0f4bd3df788e'


def pe_plugin_destination(plugins_dir):
    """Preserve pluginCall's first argument when updating an existing install."""
    if plugins_dir.is_dir():
        candidates = sorted(
            p for p in plugins_dir.iterdir()
            if p.is_file() and re.fullmatch(r"PETrimeshProbe(?:_[0-9]+(?:\.[0-9]+)*)?\.plu", p.name, re.IGNORECASE)
        )
        if len(candidates) > 1:
            raise RuntimeError("发现多个已启用的 PEVC 插件：" + "、".join(p.name for p in candidates)
                               + "。请关闭 PE，将不用的版本移出 Plugins，保留行为图调用的版本后再安装。")
        if candidates:
            return candidates[0]
    return plugins_dir / "PETrimeshProbe.plu"


def install_pe_plugin(source, destination):
    """Stage and verify before replacement; a locked target remains untouched."""
    source = Path(source)
    destination = Path(destination)
    expected = hashlib.sha256(source.read_bytes()).hexdigest()
    if expected != PE_PLUGIN_SHA256:
        raise RuntimeError("安装源与指定的 PEVC 2.5.11 版本不一致，请恢复随插件附带的文件")
    if destination.is_file() and hashlib.sha256(destination.read_bytes()).hexdigest() == expected:
        return False
    destination.parent.mkdir(parents=True, exist_ok=True)
    handle, temporary = tempfile.mkstemp(prefix=".pevc_install_", suffix=".tmp", dir=str(destination.parent))
    os.close(handle)
    staged = Path(temporary)
    try:
        shutil.copy2(source, staged)
        if hashlib.sha256(staged.read_bytes()).hexdigest() != expected:
            raise RuntimeError("安装临时文件校验失败，原插件未替换")
        if destination.is_file():
            stamp = __import__("datetime").datetime.now().strftime("%Y%m%d_%H%M%S_%f")
            shutil.copy2(destination, destination.with_name(destination.name + ".backup_" + stamp))
        os.replace(staged, destination)
        return True
    except OSError as exc:
        if getattr(exc, "winerror", None) in (32, 33):
            raise RuntimeError("PE 插件文件被占用，原插件未替换。请关闭正在使用该目录的 PE 后重试") from exc
        if isinstance(exc, PermissionError):
            raise RuntimeError("无法替换 PE 插件，原插件未替换。请检查目录写入权限或关闭占用该文件的 PE 后重试") from exc
        raise
    finally:
        if staged.exists():
            staged.unlink()


class PEBRIDGEVC_OT_install_plugin(bpy.types.Operator):
    bl_idname = "pe_bridge_vcache.install_plugin"
    bl_label = "安装动画插件到 PE"
    bl_options = {"REGISTER"}
    directory: StringProperty(
        name="PE 安装目录",
        subtype="DIR_PATH",
        default="",
    )

    def invoke(self, context, event):
        self.directory = ""
        context.window_manager.fileselect_add(self)
        return {"RUNNING_MODAL"}

    def execute(self, context):
        source = Path(__file__).resolve().parent / "payload" / "PETrimeshProbe.plu"
        try:
            if not source.is_file():
                raise RuntimeError("未找到已编译的 PETrimeshProbe.plu：" + str(source))
            if not self.directory.strip():
                raise RuntimeError("请选择 PE 安装目录")
            install_dir = Path(bpy.path.abspath(self.directory)).resolve()
            if not install_dir.is_dir():
                raise RuntimeError("请选择有效的 PE 安装目录")
            if install_dir.name.lower() == "plugins":
                plugins_dir = install_dir
            else:
                plugins_dir = install_dir / "Plugins"
            if not (plugins_dir.parent / "PostEngineer.exe").is_file():
                raise RuntimeError("请选择包含 PostEngineer.exe 的 PE 根目录，或其 Plugins 文件夹")
            destination = pe_plugin_destination(plugins_dir)
            changed = install_pe_plugin(source, destination)
            message = (f"PEVC 2.5.11 已安装：{destination.name}；重新打开 PE 后生效" if changed
                       else f"{destination.name} 已是 PEVC 2.5.11，无需替换")
            self.report({"INFO"}, message)
            return {"FINISHED"}
        except Exception as exc:
            self.report({"ERROR"}, str(exc))
            return {"CANCELLED"}


def draw_controls(layout, context):
    layout.label(text="PEVC 动画缓存")
    objects = selected_mesh_objects(context)
    prefs = addon_prefs()
    start, end = frame_range_from_scene(context.scene, bool(prefs and prefs.use_preview_range))
    layout.label(text="选中网格：%d  帧范围：%d - %d" % (len(objects), start, end))
    if prefs:
        actual_prefs = context.preferences.addons[ADDON_ID].preferences
        layout.prop(actual_prefs, "vertex_cache_space")
        layout.prop(actual_prefs, "vertex_cache_bind_frame")
    row = layout.row()
    row.enabled = bool(objects)
    row.operator("pe_bridge_vcache.export_batch", text="导出 PEVC…", icon="EXPORT")
    layout.operator("pe_bridge_vcache.install_plugin", text="安装动画插件到 PE…", icon="PLUGIN")


classes = (
    PEBRIDGEVC_OT_export_batch,
    PEBRIDGEVC_OT_install_plugin,
)


def menu_func_export(self, context):
    self.layout.operator(PEBRIDGEVC_OT_export_batch.bl_idname, text="PostEngineer PEVC 动画清单 (.pevcbatch)")


def register():
    for cls in classes:
        bpy.utils.register_class(cls)
    bpy.types.TOPBAR_MT_file_export.append(menu_func_export)


def unregister():
    bpy.types.TOPBAR_MT_file_export.remove(menu_func_export)
    for cls in reversed(classes):
        bpy.utils.unregister_class(cls)


if __name__ == "__main__":
    register()

