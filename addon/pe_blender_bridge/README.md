# PostEngineer Blender 互导插件 1.1.0

这个插件用于 Blender 和 PostEngineer 之间互导模型、层级、坐标、UV、平滑法线和常用 PBR 贴图。

## 文件说明

- `pe_blender_bridge_addon.py`：Blender 插件主体。
- `PEBlenderBridge_v5.exe`：当前稳定桥接程序，负责调用 `DH.dll` 与 PostEngineer 通信。这里的 `v5` 是桥接程序内部文件名，不是插件版本号。
- `DH.dll`：PostEngineer/3ds Max 互导同系的数据与通信库。插件包内已带一份，通常不需要手动设置路径。
- `README.md`：本使用教程。

## 安装方式

推荐使用 ZIP 安装：

1. 打开 Blender。
2. 进入 `编辑 > 偏好设置 > 插件`。
3. 点击右上角的安装按钮，选择 `PE_Blender_Bridge_1.1.0.zip`。
4. 搜索 `PostEngineer Bridge` 并勾选启用。
5. 重启 Blender，或者禁用再启用一次插件。

手动安装也可以：

1. 解压 ZIP。
2. 把里面的 `pe_blender_bridge` 文件夹复制到：
   `C:\Users\你的用户名\AppData\Roaming\Blender Foundation\Blender\4.3\scripts\addons`
3. 在 Blender 插件偏好设置里启用 `PostEngineer Bridge`。

## 偏好设置

插件偏好设置里有三项：

- `Bridge EXE 路径`：一般留空或保持默认。插件会自动优先使用同目录的 `PEBlenderBridge_v5.exe`。
- `DH.dll 路径`：一般留空。插件会自动使用同目录的 `DH.dll`。
- `贴图缓存目录`：Blender 导出到 PE 时，贴图会复制到这里作为中转。可以改成你自己的工程缓存目录。

换电脑安装时，只要 ZIP 包里的 `PEBlenderBridge_v5.exe` 和 `DH.dll` 没丢，通常不需要再配置 3ds Max 的 DLL 路径。

## 打开面板

在 Blender 3D 视图里按 `N` 打开侧边栏，进入 `PE Bridge` 面板。

面板主要按钮：

- `导出选中到 PE`：只导出当前选中的网格物体。
- `导出场景到 PE`：导出当前场景里的网格物体。
- `从 PE 导入`：主动向 PE 请求模型数据，PE 端确认后 Blender 直接导入。
- `重启监听`：监听异常时手动重启。正常情况下插件会自动监听 PE 导出。
- `清理贴图缓存`：删除贴图缓存目录中内容完全相同的重复图片。

## PE 到 Blender

1. 先打开 Blender，并确认插件已启用。
2. 打开 PostEngineer。
3. 在 PE 里执行导出到 Blender/Max 互导流程。
4. Blender 会弹出是否导入的提示。
5. 确认后模型会导入 Blender。

导入时会处理：

- 坐标轴转换：`Blender X -> PE X`，`Blender Z -> PE Y`，`Blender Y -> PE -Z`。
- 层级路径。
- UV。
- 平滑法线。
- PBR 贴图：
  - `BaseColor` 接到基础色。
  - `Normal` 接到法线。
  - `OcclusionRoughnessMetallic` 按 R/G/B 通道接 AO、粗糙、金属。

## Blender 到 PE

1. 在 Blender 中选中要导出的模型，或者准备好整个场景。
2. 确认材质贴图节点连接正确。
3. 点击 `导出选中到 PE` 或 `导出场景到 PE`。
4. PE 中会接收模型数据。

Blender 材质建议这样连接：

- 基础色：`Image Texture -> Principled BSDF / Base Color`
- 法线：`Image Texture -> Normal Map -> Principled BSDF / Normal`
- 三合一贴图：`Image Texture -> Separate Color`
  - R：遮挡 AO
  - G：粗糙 Roughness
  - B：金属 Metallic

导出到 PE 时会自动识别：

- 基础色贴图。
- 法线贴图。
- 遮挡/粗糙/金属三合一贴图。

## 主动从 PE 导入

点击 Blender 面板里的 `从 PE 导入模型` 时，Blender 会直接向 PE 请求模型数据。这个流程只需要 PE 端确认，Blender 端不会再弹“是否导入”的确认框。

插件在执行 `导出到 PE` 和 `从 PE 导入模型` 时，会临时停止 Blender 端监听，并自动清理残留的旧监听进程，避免同一次操作触发多个确认弹窗。

## 注意事项

- 当前桥接程序是 Windows x64 版本。
- 适配测试环境为 Blender 4.3.1。
- 如果 PE 中没有显示贴图，先检查 Blender 材质节点是否按上面的方式连接。
- 如果监听没有反应，点击 `重启监听`，或者重启 Blender。
- 贴图缓存采用固定 hash 文件名，同一张源贴图重复导出会复用同一个缓存文件，不会继续生成 `_001/_002` 这类递增副本。
- 旧版本已经产生的重复贴图，可以在插件面板点击 `清理贴图缓存` 删除。
- 如果要移动安装位置，请保持 `__init__.py`、`PEBlenderBridge_v5.exe`、`DH.dll` 在同一个插件文件夹里。
- 当前插件版本是 `1.1.0`，桥接程序文件名仍为 `PEBlenderBridge_v5.exe`。

## Blender 5.2 说明

- 在 Blender 5.2 上，导入时会按面角拆分顶点，并写入自定义顶点法线，用来保留硬边和面角法线，同时规避 mesh.normals_split_custom_set() 相关崩溃。
- 5.2 仍建议先用 1.1.0 包测试一轮导入和导出。
