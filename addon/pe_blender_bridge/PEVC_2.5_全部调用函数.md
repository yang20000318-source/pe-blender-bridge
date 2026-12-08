# PEVC 2.5 全部调用函数

适用版本：互导插件 1.3.8 内置的 PEVC 2.5.11。

## 行为图：初始化绑定，点击按钮播放

把「初始化」接到一个「程序」图元，填下面这行。把 `Data\动画A\pevc_batch.pevcbatch` 换成你项目里的实际清单路径；Windows 路径在脚本字符串里用 `\\` 表示一个反斜杠。

```cpp
pluginCall("PETrimeshProbe", "PEVC_BindBatchProject", "Data\\动画A\\pevc_batch.pevcbatch");
```

把按钮的「点击」接到另一个「程序」图元，填：

```cpp
pluginCall("PETrimeshProbe", "PEVC_PlayBatch", 0);
```

初始化只绑定并暂停；如果已经在动画配置窗口绑定，也可以只用第二行。若在动画配置里保存了名称（例如 `设备启动`），点击事件可直接调用 `pluginCall("PETrimeshProbe", "PEVC_PlayProfile", "设备启动");`，由插件按名称绑定并播放。

此前通过测试版装成 `PETrimeshProbe_2.5.10.plu` 的 PE，升级后继续把上面代码的第一项写为 `PETrimeshProbe_2.5.10`。内部版本升级到 2.5.11，不影响这个名字。

SHA-256：`633b60946bbd3b484df656a3fbdb5810cc4ea9da0cc214be1dc129242862e8dd`。

本文列出对应源码通过 `AddCmd` 注册的全部 27 个正式函数。另保留 `PEVC\\_PlayBatch` 作为旧脚本兼容别名，正常使用请写 `PEVC_PlayBatch`。

## 二进制与缓存优化新增调用

以下调用适用于新二进制 `.pevc` 和旧文本 `.pevc`，原有播放函数不变。

```cpp
pluginCall("PETrimeshProbe", "PEVC_PrepareProfile", "run");
pluginCall("PETrimeshProbe", "PEVC_PrepareAllProfiles", 0);
pluginCall("PETrimeshProbe", "PEVC_ClearReadCache", 0);
```

`PrepareProfile` 预读一个已保存配置的缓存；`PrepareAllProfiles` 预读全部配置。它们只准备数据，不绑定或播放，可放在项目初始化阶段。内存缓存预算约 512 MiB，全部配置超过预算时较早的数据可能被淘汰。
`ClearReadCache` 清空保留的读取缓存，不删除磁盘文件，不中断当前动画。新 `.pevc` 无需 `.pevcbin`；旧文本文件仍可能生成加速副本。

## 先看这里

- 在 PE 行为图的“过程”节点中，每个节点只填写一条单行 `pluginCall`；不要复制代码框的围栏标记。
- 第一项填写 PE 中实际安装的 `.plu` 文件名（不含扩展名）。首次安装默认是 `PETrimeshProbe`；覆盖升级会沿用原文件名。
- `设备启动`：在 `PEVC / Animation profiles` 窗口保存的动画配置名称，不是文件名或模型名。可替换为你自己的名称，例如 `开门`。
- `/scene/modules/main/model/人物01`：替换为 PE 场景树中实际模型节点的完整路径。
- `/scene/modules/main/model/1`：示例公共父节点，替换为实际父节点。
- `Data\\动画A\\pevc_batch.pevcbatch`：示例项目相对清单路径。脚本字符串中的反斜杠写成 `\\`。
- `.pevc` 是单模型缓存；`.pevcbatch` 是批量清单，一个模型也可使用批量清单。
- PE 中需要先存在对应静态模型。推荐使用局部空间缓存，静态模型与绑定参考帧姿态对应。

## 一、按动画配置名称调用（推荐，共 7 个）

### 1. PEVC_ShowProfiles：打开动画配置窗口

先打开并保存 PE 项目。

```cpp
pluginCall("PETrimeshProbe", "PEVC_ShowProfiles", 0);
```

### 2. PEVC_SaveProfile：创建或覆盖配置

参数格式：`动画名称|公共父节点路径|批量清单路径`。同名覆盖；只保存配置，不绑定、不播放。

```cpp
pluginCall("PETrimeshProbe", "PEVC_SaveProfile", "设备启动|/scene/modules/main/model/1|Data\\动画A\\pevc_batch.pevcbatch");
```

搜索整个场景时，父节点使用 `/scene`：

```cpp
pluginCall("PETrimeshProbe", "PEVC_SaveProfile", "设备启动|/scene|Data\\动画A\\pevc_batch.pevcbatch");
```

名称大小写不敏感，不要包含 `[]|=`、制表符、换行或首尾空格。也可以在配置窗口中设置并保存，无需使用此函数。

### 3. PEVC_BindProfile：按名称绑定，保持暂停

```cpp
pluginCall("PETrimeshProbe", "PEVC_BindProfile", "设备启动");
```

### 4. PEVC_PlayProfile：按名称播放或继续播放

未绑定时自动绑定；目标场景尚未就绪时延迟重试。已有匹配绑定时继续播放。

```cpp
pluginCall("PETrimeshProbe", "PEVC_PlayProfile", "设备启动");
```

### 5. PEVC_PauseProfile：暂停在当前帧

```cpp
pluginCall("PETrimeshProbe", "PEVC_PauseProfile", "设备启动");
```

### 6. PEVC_StopProfile：停止并回起始帧

保留绑定；如果正在等待绑定，则取消该配置的待绑定任务。

```cpp
pluginCall("PETrimeshProbe", "PEVC_StopProfile", "设备启动");
```

### 7. PEVC_UnloadProfile：卸载并恢复原模型

```cpp
pluginCall("PETrimeshProbe", "PEVC_UnloadProfile", "设备启动");
```

配置保存在项目的 `PEVertexCache/named_animations.ini`。当前一次使用一个批量动画配置，切换名称会切换批量绑定。控制不存在或不匹配的名称不会控制其他名称的动画。

## 二、直接操作批量清单（共 7 个）

这些接口不要求先建立命名配置。绑定接口只绑定并暂停，绑定完成后调用 `PEVC_PlayBatch` 播放。自动运行推荐使用上一节的 `PEVC_PlayProfile`，它会处理等待绑定后播放。

### 8. PEVC_SelectAndBindBatch：弹窗选择清单并绑定

从 `/scene` 查找模型，适合编辑界面手动操作。

```cpp
pluginCall("PETrimeshProbe", "PEVC_SelectAndBindBatch", 0);
```

### 9. PEVC_BindBatchProject：按指定清单绑定

默认从 `/scene` 查找模型，支持项目相对路径和绝对路径。

```cpp
pluginCall("PETrimeshProbe", "PEVC_BindBatchProject", "Data\\动画A\\pevc_batch.pevcbatch");
```

可在同一个参数中指定父节点：

```cpp
pluginCall("PETrimeshProbe", "PEVC_BindBatchProject", "/scene/modules/main/model/1|Data\\动画A\\pevc_batch.pevcbatch");
```

绝对路径示例：

```cpp
pluginCall("PETrimeshProbe", "PEVC_BindBatchProject", "D:\\PEData\\动画A\\pevc_batch.pevcbatch");
```

### 10. PEVC_BindBatchAtRootPair：限定父节点绑定

参数格式：`公共父节点路径|批量清单路径`。

```cpp
pluginCall("PETrimeshProbe", "PEVC_BindBatchAtRootPair", "/scene/modules/main/model/1|Data\\动画A\\pevc_batch.pevcbatch");
```

### 11. PEVC_PlayBatch：播放或继续当前批量动画

需要先完成绑定；该调用本身不会等待尚未完成的绑定。

```cpp
pluginCall("PETrimeshProbe", "PEVC_PlayBatch", 0);
```

### 12. PEVC_PauseBatch：暂停当前批量动画

```cpp
pluginCall("PETrimeshProbe", "PEVC_PauseBatch", 0);
```

### 13. PEVC_StopBatchPlayback：停止并回起始帧

保持绑定。

```cpp
pluginCall("PETrimeshProbe", "PEVC_StopBatchPlayback", 0);
```

### 14. PEVC_UnloadBatch：卸载当前批量动画

解除绑定并恢复原模型，取消待绑定任务。

```cpp
pluginCall("PETrimeshProbe", "PEVC_UnloadBatch", 0);
```

## 三、单模型绑定与控制（共 9 个）

### 15. PEVC_BindNodePair：绑定单模型，保持暂停

参数格式：`模型节点完整路径|PEVC文件路径`。

```cpp
pluginCall("PETrimeshProbe", "PEVC_BindNodePair", "/scene/modules/main/model/人物01|Data\\人物01.pevc");
```

### 16. PEVC_BindNodeAndPlayPair：绑定单模型并播放

```cpp
pluginCall("PETrimeshProbe", "PEVC_BindNodeAndPlayPair", "/scene/modules/main/model/人物01|Data\\人物01.pevc");
```

### 17. PEVC_PlayNode：播放或继续已绑定模型

```cpp
pluginCall("PETrimeshProbe", "PEVC_PlayNode", "/scene/modules/main/model/人物01");
```

### 18. PEVC_PauseNode：暂停单模型

```cpp
pluginCall("PETrimeshProbe", "PEVC_PauseNode", "/scene/modules/main/model/人物01");
```

### 19. PEVC_StopNode：停止并回起始帧

保持绑定。

```cpp
pluginCall("PETrimeshProbe", "PEVC_StopNode", "/scene/modules/main/model/人物01");
```

### 20. PEVC_UnloadNode：卸载单模型动画

```cpp
pluginCall("PETrimeshProbe", "PEVC_UnloadNode", "/scene/modules/main/model/人物01");
```

### 21. PEVC_SetNodeFramePair：设置缓存帧位置

参数格式：`模型节点路径|帧位置`。缓存第一帧是 `0`，支持小数帧。要停在指定帧，先使用另一个过程节点暂停，再设置帧。

```cpp
pluginCall("PETrimeshProbe", "PEVC_SetNodeFramePair", "/scene/modules/main/model/人物01|20.5");
```

### 22. PEVC_SetNodeSpeedPair：设置播放速度

参数格式：`模型节点路径|速度倍率`。`1` 为正常速度，`0.5` 为半速，`2` 为两倍速度。

```cpp
pluginCall("PETrimeshProbe", "PEVC_SetNodeSpeedPair", "/scene/modules/main/model/人物01|1.5");
```

### 23. PEVC_SetNodeLoopPair：设置是否循环

参数格式：`模型节点路径|循环开关`。`1` 开启，`0` 关闭；需要先绑定模型。

开启循环：

```cpp
pluginCall("PETrimeshProbe", "PEVC_SetNodeLoopPair", "/scene/modules/main/model/人物01|1");
```

关闭循环：

```cpp
pluginCall("PETrimeshProbe", "PEVC_SetNodeLoopPair", "/scene/modules/main/model/人物01|0");
```

## 四、场景诊断（1 个）

### 24. PEVC_DiagnoseScene：输出 PE 场景和内部网格信息

用于检查逻辑节点下面包含多少个内部 TriMesh，以及每个网格的展开顶点数和三角面数。

```cpp
pluginCall("PETrimeshProbe", "PEVC_DiagnoseScene", 0);
```

结果同时显示在 PE 输出窗口，并写入：

```text
C:\ProgramData\PostEngineer\PETrimeshProbe.log
```

当 Blender 中只有一个模型，但 PE 内部因为顶点索引上限拆成多个 TriMesh 时，可用此函数确认拆分情况。

## 五、常见问题

- **不知道“设备启动”填什么**：先打开配置窗口，输入你想用的名称，选择父节点和批量清单并保存。调用时填这个名称。
- **打开项目后没播放**：当前版本不自动绑定或播放，需要调用播放接口。
- **刚绑定马上播放没反应**：绑定可能正在等待场景模型。使用按名称的 `PEVC_PlayProfile` 自动处理绑定后播放。
- **有返回值就代表成功了吗**：非零有时只表示已接收延迟绑定请求，并不保证最终绑定成功。延迟绑定最多尝试 20 次。
- **只导出了一个 `.pevc`**：使用单模型接口；或者重新使用批量导出生成清单，再使用命名配置。
- **移动项目**：带上项目内配置、`.pevcbatch` 和对应 `.pevc` 文件，保持清单内相对位置。
- **查看失败原因**：日志位于 `C:\ProgramData\PostEngineer\PETrimeshProbe.log`。

## 六、安装此版本

互导插件的“安装动画插件到 PE”使用随附的指定 PEVC 2.4 文件。选择包含 `PostEngineer.exe` 的 PE 根目录或其 `Plugins` 文件夹。

安装不再依据进程名阻止操作，而是检查实际文件：同版直接提示已安装；需要更新时，先写入同目录临时文件并校验，备份旧版后替换。文件被占用或权限不足时提示失败并保留旧文件。安装后重新启动 PE 加载新版本。
