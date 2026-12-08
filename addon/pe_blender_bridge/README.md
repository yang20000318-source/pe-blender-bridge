# PostEngineer Blender 互导插件 1.3.4

这个插件用于 Blender 和 PostEngineer 之间互导模型、层级、坐标、UV、平滑法线、常用 PBR 贴图与 PEVC 顶点动画。

1.3.4 更新：集成轴锁定版 PETrimeshProbe，继续修复不同动画缓存切换时的局部网格方向处理。完整 Blender 互导插件继续包含 PEVC 折叠面板、自定义 `.pevcbatch` 名称、中文菜单与多 TriMesh 绑定。

1.3.0 集成 PEVC 导出器与 PEVC 2.4 安装功能。单模型选择文件位置，多模型选择输出目录；移除旧“导出选中动画到 PE”入口。无需再启用独立 PE Vertex Cache Exporter。

1.2.9 静态模型导出时，同一张图片只缓存一次，共享材质只解析一次。复用结果仅限本次导出，下一次导出会重新检查和处理；取消或失败后清理本次记录。

1.2.8 根据 Windows 可用物理内存和 CPU 线程数选择 JSON 批量大小，并按实际编码耗时自动微调；批量上限为 65536，目标是减少 UI 卡顿和临时内存占用。

1.2.7 将顶点、面、法线和 UV 按批量编码，减少逐元素 JSON 调用；界面每个计时片段处理更多数据，降低大模型导出耗时。

1.2.6 静态导出边写出边检查，取消完整预扫描，减少重复遍历和修改器计算。异常时停止并保留对象与位置提示，不向 PE 发送；报告只包含停止前已处理的部分。“查看完整检查报告”以分页小弹窗展示，不切换视口。

1.2.5 修复导出停在“准备检查”0% 的计时器事件问题。

1.2.4 支持静态模型分块导出、面板进度和取消。检查与写出时点击“取消导出”或在当前导出窗口按 Esc；开始提交 PE 后不可取消。Blender 评估修改器、计算三角面和处理贴图时，取消会在该步骤结束后响应。

面板显示当前阶段、对象和百分比；提交后显示“等待 PE”。“查看完整检查报告”可查看异常坐标、变换、UV、法线及缺失贴图。打包和生成图像不按外部丢失文件处理，UDIM 按各瓦片检查。

单个模型的顶点、面、法线和 UV 直接分块写出，不再构造完整 Python 导出列表。反向导入先流式校验完整文件，再逐对象建立网格；主动导入在读取完成后才清理临时文件。桥接及 Blender 最终模型仍需占用内存。

安装时同时复制 `pe_bridge_ijson` 文件夹及许可文件；`Newtonsoft.Json.dll` 仍需放在桥接程序旁。更新安装文件后请重新启动 Blender。

## 动画导出逻辑

先用模型互导将绑定参考帧的静态模型送入 PE，然后导出 PEVC 顶点动画。
在 PE Bridge 的“PEVC 动画缓存”区域，单模型点击“导出 PEVC 文件…”选择文件名和位置；
多模型点击“批量导出 PEVC（选择文件夹）…”选择输出文件夹，并在导出选项中填写批量清单文件名，生成每个模型的 `.pevc` 和自定义名称的 `.pevcbatch`。
只有一个模型也可以使用批量导出，以便在 PE 动画配置中选择清单。

推荐局部空间、导出第一帧、启用轴转换。静态模型姿态应与绑定参考帧对应，名称保持一致，动画过程中顶点数量和三角面拓扑必须不变。

## 文件说明

- `__init__.py`：Blender 插件主体，散装开发文件名为 `pe_blender_bridge_addon.py`。
- `PEBlenderBridge_v5.exe`：当前稳定桥接程序，负责调用 `DH.dll` 与 PostEngineer 通信。这里的 `v5` 是桥接程序内部文件名，不是插件版本号。
- `DH.dll`：PostEngineer/3ds Max 互导同系的数据与通信库。插件包内已带一份，通常不需要手动设置 3ds Max 里的 DLL 路径。
- `pevc.py`：集成的 PEVCACHE 3 导出与安装功能。
- `payload/PETrimeshProbe.plu`：PEVC 2.4 动画插件。
- `README.md`：本使用教程。

## 安装方式

本机 Blender 4.3 和 5.2 已同步更新，保存工作并重启 Blender 后生效。
在偏好设置中启用 `PostEngineer Bridge`，确认版本为 `1.3.4`。
独立的 `PE Vertex Cache Exporter` 可以取消勾选；集成版不依赖它。

手动部署时需复制完整插件文件及依赖，将开发主体 `pe_blender_bridge_addon.py` 命名为 `__init__.py`；
`pevc.py` 和 `payload` 必须与主体放在同一个插件文件夹中。

## 偏好设置

插件偏好设置里主要有这些项：

- `桥接程序`：一般留空或保持默认。插件会自动优先使用同目录的 `PEBlenderBridge_v5.exe`。
- `DH.dll 路径`：一般留空。插件会自动使用同目录的 `DH.dll`。
- `贴图缓存目录`：Blender 导出到 PE 时，贴图会复制到这里作为中转。
- `点缓存目录`：PEVC 保存对话框的默认目录，导出时仍可选择其他位置。
- `点缓存使用预览范围`：开启后只导出 Blender 时间轴的预览范围。
- `点缓存帧率`：填 `0` 表示使用 Blender 场景帧率。
- `Blender轴转PE轴`：默认开启。
- `缓存空间`：推荐局部空间。
- `绑定参考帧`：推荐导出第一帧。

## 面板位置

在 Blender 3D 视图中按 `N` 打开侧边栏，进入 `PE Bridge` 面板。

主要按钮：

- `导出选中到 PE`：导出当前选中的网格物体。
- `导出场景到 PE`：导出当前场景里的网格物体。
- `导出 PEVC 文件…`：单模型选择 `.pevc` 文件名和保存位置。
- `PEVC 动画缓存`：点击标题左侧三角形可展开或折叠。
- `批量导出 PEVC（选择文件夹）…`：选定目录后生成缓存及批量清单；可自行填写清单文件名，例如 `run.pevcbatch`。
- `安装动画插件到 PE…`：选择 PE 根目录；实际尝试替换文件，不按进程名拦截。覆盖前备份，文件被占用时保留旧版并提示。
- `从 PE 导入模型`：主动向 PE 请求模型数据。
- `重启监听`：监听异常时手动重启。
- `清理贴图缓存`：删除贴图缓存目录中内容完全相同的重复图片。

## PE 侧播放动画

打开并保存 PE 项目，进入 `PEVC / 动画配置`：

1. 输入动画名称，例如“设备启动”。
2. 选择动画模型的公共父节点，点击“使用选中”。
3. 选择导出的 `pevc_batch.pevcbatch`，点击“保存配置”。
4. 点击“播放”，自动绑定并播放。窗口在普通视图刷新、模型选择变化时会保持打开。

行为图每个过程节点只放一条单行调用：

播放：`pluginCall("PETrimeshProbe", "PEVC_PlayProfile", "设备启动");`

暂停：`pluginCall("PETrimeshProbe", "PEVC_PauseProfile", "设备启动");`

停止：`pluginCall("PETrimeshProbe", "PEVC_StopProfile", "设备启动");`

卸载：`pluginCall("PETrimeshProbe", "PEVC_UnloadProfile", "设备启动");`

打开项目不会自动播放。当前一次使用一个批量配置。移动项目时一起带走 PEVertexCache 配置目录、批量清单及缓存文件。

## Blender 到 PE

静态模型：

1. 在 Blender 中选中要导出的模型，或准备好整个场景。
2. 确认材质贴图节点连接正确。
3. 点击 `导出选中到 PE` 或 `导出场景到 PE`。
4. PE 中会接收实体模型数据。

动画模型：

1. 先将参考帧静态模型互导至 PE。
2. 选中带动画的网格，设置时间轴起止帧。
3. 在 PE Bridge 中选择单文件导出或批量导出，选择保存位置。
4. 使用批量清单时，按上面的 PE 动画配置步骤绑定播放。

## PE 到 Blender

1. 先打开 Blender，并确认插件已启用。
2. 打开 PostEngineer。
3. 在 PE 里执行导出到 Blender/Max 互导流程。
4. Blender 会弹出是否导入的提示。
5. 确认后模型会导入 Blender。

导入时会处理：

- 坐标轴转换。
- 层级路径。
- UV。
- 平滑法线。
- PBR 贴图。

## 材质贴图约定

Blender 材质建议这样连接：

- 基础色：`Image Texture -> Principled BSDF / Base Color`
- 法线：`Image Texture -> Normal Map -> Principled BSDF / Normal`
- 三合一贴图：`Image Texture -> Separate Color`
  - R：AO
  - G：Roughness
  - B：Metallic

导出到 PE 时会自动识别基础色、法线贴图和 AO/Roughness/Metallic 三合一贴图。

## 注意事项

- 当前桥接程序是 Windows x64 版本。
- 主要测试环境是 Blender 4.3.1。
- 理论上支持 Blender 3.3 及以上；Blender 5.x 属于可运行但需要实测的范围。
- 如果 PE 中没有显示贴图，先检查 Blender 材质节点连接方式。
- 如果监听没有反应，点击 `重启监听`，或重启 Blender。
- 贴图缓存采用固定 hash 文件名，同一张源贴图重复导出会复用同一个缓存文件。
- 旧版本已经产生的重复贴图，可以在插件面板点击 `清理贴图缓存` 删除。
- 移动安装位置时，请保持 `__init__.py`、`PEBlenderBridge_v5.exe`、`DH.dll` 在同一个插件文件夹里。

## PE 函数调用速查

行为图“执行程序/过程”节点每次填写一条调用。完整参数与示例见同目录的 `PEVC_2.4_全部调用函数.md`。

```cpp
pluginCall("PETrimeshProbe", "PEVC_ShowProfiles", 0);
pluginCall("PETrimeshProbe", "PEVC_PlayProfile", "设备启动");
pluginCall("PETrimeshProbe", "PEVC_PauseProfile", "设备启动");
pluginCall("PETrimeshProbe", "PEVC_StopProfile", "设备启动");
pluginCall("PETrimeshProbe", "PEVC_UnloadProfile", "设备启动");

pluginCall("PETrimeshProbe", "PEVC_PlayBatch", 0);
pluginCall("PETrimeshProbe", "PEVC_PauseBatch", 0);
pluginCall("PETrimeshProbe", "PEVC_StopBatchPlayback", 0);
pluginCall("PETrimeshProbe", "PEVC_UnloadBatch", 0);

pluginCall("PETrimeshProbe", "PEVC_DiagnoseScene", 0);
```

诊断日志：`C:\ProgramData\PostEngineer\PETrimeshProbe.log`。

1.3.1：安装固定使用指定 PEVC 2.4 文件，移除进程名拦截。同版跳过；临时文件校验后备份并替换，锁定或权限不足时保留旧版。

1.3.2：更新内置 PE 插件、动画配置窗口、中文菜单、批量清单命名与 PEVC 折叠界面。全部函数见 `PEVC_2.4_全部调用函数.md`。

1.3.3：修复配置窗口自动关闭，以及不同动画缓存切换时局部网格方向错误。

1.3.4：集成轴锁定版 PETrimeshProbe；PEVC 仍作为完整 Blender 互导插件内的可折叠功能。


