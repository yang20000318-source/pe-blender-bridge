bl_info = {
    "name": "PostEngineer Bridge",
    "author": "YY",
    "version": (1, 2, 0),
    "blender": (3, 3, 0),
    "location": "View3D > Sidebar > PE Bridge",
    "description": "Exchange mesh scene data between Blender and PostEngineer through DH.dll",
    "category": "Import-Export",
}

import json
import hashlib
import math
import os
import shutil
import subprocess
import tempfile
import time
from pathlib import Path

import bpy
from bpy.props import BoolProperty, IntProperty, StringProperty
from bpy_extras.io_utils import ExportHelper, ImportHelper
from mathutils import Matrix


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


def cache_image_file(image):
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
    path = cache_image_file(image)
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


def export_object(obj, depsgraph):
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
            "material": export_material(material),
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


def vertex_cache_dir():
    prefs = addon_prefs()
    configured = getattr(prefs, "vertex_cache_dir", "") if prefs else ""
    if configured and configured.strip():
        return Path(bpy.path.abspath(configured.strip()))
    if Path(DEFAULT_VERTEX_CACHE_DIR).is_dir():
        return Path(DEFAULT_VERTEX_CACHE_DIR)
    return Path(tempfile.gettempdir()) / "pe_vertex_cache"


def vertex_cache_fps():
    prefs = addon_prefs()
    override = int(getattr(prefs, "vertex_cache_fps", 0)) if prefs else 0
    if override > 0:
        return override
    return max(1, int(bpy.context.scene.render.fps))


def vertex_cache_frame_range():
    scene = bpy.context.scene
    prefs = addon_prefs()
    use_preview = bool(getattr(prefs, "vertex_cache_use_preview_range", False)) if prefs else False
    if use_preview and scene.use_preview_range:
        return int(scene.frame_preview_start), int(scene.frame_preview_end)
    return int(scene.frame_start), int(scene.frame_end)


def pe_cache_point(co):
    return (co.x, co.z, -co.y)


def collect_vertex_cache_frame(obj, depsgraph):
    obj_eval = obj.evaluated_get(depsgraph)
    mesh = obj_eval.to_mesh(preserve_all_data_layers=True, depsgraph=depsgraph)
    try:
        mesh.calc_loop_triangles()
        matrix = obj_eval.matrix_world
        points = []
        for vertex in mesh.vertices:
            co = matrix @ vertex.co
            points.extend(pe_cache_point(co))

        faces = []
        for tri in mesh.loop_triangles:
            faces.extend(int(index) for index in tri.vertices)
        return points, faces
    finally:
        obj_eval.to_mesh_clear()


def export_vertex_cache_file(obj, filepath):
    if obj is None or obj.type != "MESH":
        raise RuntimeError("请选择一个带动画的网格对象")

    frame_start, frame_end = vertex_cache_frame_range()
    if frame_end < frame_start:
        raise RuntimeError("点缓存结束帧不能小于开始帧")

    scene = bpy.context.scene
    original_frame = scene.frame_current
    frames = []
    base_faces = None
    base_point_count = None

    try:
        for frame in range(frame_start, frame_end + 1):
            scene.frame_set(frame)
            bpy.context.view_layer.update()
            depsgraph = bpy.context.evaluated_depsgraph_get()
            points, faces = collect_vertex_cache_frame(obj, depsgraph)
            point_count = len(points) // 3
            if base_point_count is None:
                base_point_count = point_count
                base_faces = faces
            elif point_count != base_point_count:
                raise RuntimeError("点缓存拓扑变化：第 %d 帧顶点数不同" % frame)
            elif faces != base_faces:
                raise RuntimeError("点缓存拓扑变化：第 %d 帧三角面索引不同" % frame)
            frames.append(points)
    finally:
        scene.frame_set(original_frame)
        bpy.context.view_layer.update()

    if not frames or base_point_count is None or not base_faces:
        raise RuntimeError("没有采样到点缓存数据")

    filepath = Path(filepath)
    filepath.parent.mkdir(parents=True, exist_ok=True)
    face_count = len(base_faces) // 3
    with filepath.open("w", encoding="utf-8", newline="\n") as handle:
        handle.write("PEVCACHE 1\n")
        handle.write("pcount %d\n" % base_point_count)
        handle.write("faceCount %d\n" % face_count)
        handle.write("fps %d\n" % vertex_cache_fps())
        handle.write("faces\n")
        handle.write(" ".join(str(index) for index in base_faces))
        handle.write("\n")
        handle.write("frames %d\n" % len(frames))
        for index, points in enumerate(frames):
            handle.write("frame %d\n" % index)
            handle.write(" ".join(("%.6f" % value).rstrip("0").rstrip(".") if abs(value) > 1e-8 else "0" for value in points))
            handle.write("\n")
    return str(filepath), len(frames), base_point_count, face_count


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
        image = bpy.data.images.load(filename, check_existing=True)
        tex_node = material.node_tree.nodes.new("ShaderNodeTexImage")
        tex_node.label = label
        tex_node.name = label
        tex_node.image = image
        return tex_node

    base_texture = data.get("diffuse_texture")
    if not base_texture:
        for key in ("ao_texture", "emission_texture", "specular_texture", "alpha_texture", "bump_texture", "orm_texture"):
            if data.get(key):
                base_texture = data.get(key)
                break
    if base_texture and not texture_matches(base_texture, ("BaseColor", "Diffuse", "Albedo")):
        found_base = sibling_texture(base_texture, ("BaseColor", "Diffuse", "Albedo"))
        if found_base:
            base_texture = found_base

    normal_texture = data.get("bump_texture") or sibling_texture(base_texture, ("Normal",))
    orm_texture = data.get("orm_texture")
    if not orm_texture and texture_matches(data.get("ao_texture"), ("OcclusionRoughnessMetallic", "RoughnessMetallic", "ORM")):
        orm_texture = data.get("ao_texture")
    if not orm_texture:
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
        material.blend_method = "BLEND"
        material.use_screen_refraction = True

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

    if bpy.app.version >= (5, 2, 0):
        accum = [[0.0, 0.0, 0.0] for _ in mesh.vertices]
        counts = [0] * len(mesh.vertices)
        for loop_index, loop in enumerate(mesh.loops):
            vertex_index = loop.vertex_index
            normal = loop_normals[loop_index]
            accum[vertex_index][0] += normal[0]
            accum[vertex_index][1] += normal[1]
            accum[vertex_index][2] += normal[2]
            counts[vertex_index] += 1

        vertex_normals = []
        for vertex_index, total in enumerate(accum):
            if counts[vertex_index]:
                vertex_normals.append(normalized_normal(total))
            else:
                vertex_normals.append((0.0, 0.0, 1.0))

        mesh.normals_split_custom_set_from_vertices(vertex_normals)
    else:
        mesh.normals_split_custom_set(loop_normals)

    mesh.update()


def split_mesh_for_blender52_normals(mesh_data):
    vertices = mesh_data.get("vertices", [])
    faces = mesh_data.get("faces", [])
    normals = mesh_data.get("normals", [])
    loop_count = sum(len(face) for face in faces)
    if not vertices or not faces or len(normals) != loop_count:
        return mesh_data, None

    split_vertices = []
    split_faces = []
    vertex_normals = []
    loop_index = 0
    for face in faces:
        split_face = []
        for vertex_index in face:
            if vertex_index < 0 or vertex_index >= len(vertices):
                loop_index += 1
                continue
            split_face.append(len(split_vertices))
            split_vertices.append(vertices[vertex_index])
            vertex_normals.append(normalized_normal(normals[loop_index]))
            loop_index += 1
        if len(split_face) >= 3:
            split_faces.append(split_face)

    split_data = dict(mesh_data)
    split_data["vertices"] = split_vertices
    split_data["faces"] = split_faces
    split_data["normals"] = []
    return split_data, vertex_normals


def import_scene_dict(scene_data):
    created = []
    for node in scene_data.get("nodes", []):
        mesh_data = node.get("mesh")
        if not mesh_data:
            continue

        vertex_normals = None
        if bpy.app.version >= (5, 2, 0):
            mesh_data, vertex_normals = split_mesh_for_blender52_normals(mesh_data)

        name = node.get("name") or "PE_Object"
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

        if vertex_normals and len(vertex_normals) == len(mesh.vertices):
            try:
                for poly in mesh.polygons:
                    poly.use_smooth = True
                mesh.normals_split_custom_set_from_vertices(vertex_normals)
                mesh.update()
            except Exception:
                for poly in mesh.polygons:
                    poly.use_smooth = True
        else:
            try:
                apply_import_normals(mesh, mesh_data.get("normals", []))
            except Exception:
                for poly in mesh.polygons:
                    poly.use_smooth = True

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
        bpy.context.collection.objects.link(obj)
        if parent:
            obj.parent = parent
        obj.matrix_world = blender_axis_matrix() @ matrix_from_3x4(node.get("world_matrix"))
        created.append(obj)

    bpy.ops.object.select_all(action="DESELECT")
    for obj in created:
        obj.select_set(True)
    if created:
        bpy.context.view_layer.objects.active = created[0]
    return created


def write_json(path, data):
    with open(path, "w", encoding="utf-8") as handle:
        json.dump(data, handle, ensure_ascii=False, indent=2)


def read_json(path):
    with open(path, "r", encoding="utf-8-sig") as handle:
        return json.load(handle)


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

    if IMPORT_DIALOG_ACTIVE:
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

    def draw(self, context):
        layout = self.layout
        layout.prop(self, "bridge_exe")
        layout.prop(self, "dh_dll")
        layout.prop(self, "texture_cache_dir")
        layout.prop(self, "vertex_cache_dir")
        layout.prop(self, "vertex_cache_use_preview_range")
        layout.prop(self, "vertex_cache_fps")
        resolved = resolve_dh_dll()
        layout.label(text="当前 DH.dll：" + (resolved if resolved else "未找到"))


class PE_OT_export_json(bpy.types.Operator, ExportHelper):
    bl_idname = "pe_bridge.export_json"
    bl_label = "导出 PE JSON"
    filename_ext = ".json"

    selected_only: BoolProperty(name="仅选中对象", default=True)

    def execute(self, context):
        data = export_scene_dict(self.selected_only)
        write_json(self.filepath, data)
        self.report({"INFO"}, "已导出 %d 个节点" % len(data["nodes"]))
        return {"FINISHED"}


class PE_OT_import_json(bpy.types.Operator, ImportHelper):
    bl_idname = "pe_bridge.import_json"
    bl_label = "导入 PE JSON"
    filename_ext = ".json"

    def execute(self, context):
        data = read_json(self.filepath)
        created = import_scene_dict(data)
        self.report({"INFO"}, "已导入 %d 个对象" % len(created))
        return {"FINISHED"}


class PE_OT_export_to_pe(bpy.types.Operator):
    bl_idname = "pe_bridge.export_to_pe"
    bl_label = "导出到 PE"

    selected_only: BoolProperty(name="仅选中对象", default=True)

    def execute(self, context):
        data = export_scene_dict(self.selected_only)
        if not data["nodes"]:
            self.report({"WARNING"}, "没有可导出的网格对象")
            return {"CANCELLED"}

        export_data_to_pe(data)

        self.report({"INFO"}, "已发送 %d 个节点到 PE" % len(data["nodes"]))
        return {"FINISHED"}


class PE_OT_export_animation_to_pe(bpy.types.Operator):
    bl_idname = "pe_bridge.export_animation_to_pe"
    bl_label = "导出选中动画到 PE"

    def execute(self, context):
        obj = context.object
        if obj is None or obj.type != "MESH":
            self.report({"WARNING"}, "请选择一个带动画的网格对象")
            return {"CANCELLED"}

        data = export_scene_dict(True)
        if not data["nodes"]:
            self.report({"WARNING"}, "没有可导出的实体模型")
            return {"CANCELLED"}

        cache_path = vertex_cache_dir() / "pe_vertex_cache_demo.pvcache"
        try:
            export_data_to_pe(data)
            path, frame_count, point_count, face_count = export_vertex_cache_file(obj, cache_path)
        except Exception as exc:
            self.report({"ERROR"}, str(exc))
            return {"CANCELLED"}

        self.report(
            {"INFO"},
            "已导出实体到PE，并写入点缓存 %s 帧=%d 点=%d 面=%d" % (path, frame_count, point_count, face_count),
        )
        return {"FINISHED"}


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
                data = read_json(json_path)
        finally:
            suppress_listener_dialogs(3.0)
            start_listener_process()

        created = import_scene_dict(data)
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
        data = read_json(self.filepath)
        created = import_scene_dict(data)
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
        col = layout.column(align=True)
        op = col.operator("pe_bridge.export_to_pe", text="导出选中到 PE")
        op.selected_only = True
        op = col.operator("pe_bridge.export_to_pe", text="导出场景到 PE")
        op.selected_only = False
        col.operator("pe_bridge.export_animation_to_pe", text="导出选中动画到 PE")
        pending_count = len(pending_import_files())
        import_text = "导入待处理模型" if pending_count else "从 PE 导入模型"
        col.operator("pe_bridge.import_from_pe", text=import_text)

        layout.separator()
        row = layout.row(align=True)
        status = "运行中" if listener_is_running() else "启动中/未连接"
        row.label(text="监听状态：" + status)
        if pending_count:
            layout.label(text="待导入模型：%d 个" % pending_count)
        layout.operator("pe_bridge.start_listener", text="重启监听")
        layout.operator("pe_bridge.clean_texture_cache", text="清理贴图缓存")


classes = (
    PEBlenderBridgePreferences,
    PE_OT_export_json,
    PE_OT_import_json,
    PE_OT_export_to_pe,
    PE_OT_export_animation_to_pe,
    PE_OT_import_from_pe,
    PE_OT_start_listener,
    PE_OT_stop_listener,
    PE_OT_confirm_import_pending,
    PE_OT_import_latest_pending,
    PE_OT_clean_texture_cache,
    PE_PT_bridge_panel,
)


def register():
    for cls in classes:
        bpy.utils.register_class(cls)
    if not bpy.app.timers.is_registered(ensure_listener_timer):
        bpy.app.timers.register(ensure_listener_timer, first_interval=1.0)


def unregister():
    if bpy.app.timers.is_registered(ensure_listener_timer):
        bpy.app.timers.unregister(ensure_listener_timer)
    if bpy.app.timers.is_registered(pe_listener_poll):
        bpy.app.timers.unregister(pe_listener_poll)
    stop_listener_process()
    for cls in reversed(classes):
        bpy.utils.unregister_class(cls)


if __name__ == "__main__":
    register()
