# PEVC 2.4 简化操作

## 首次设置

1. 打开并保存 PE 项目。
2. 菜单中打开 `PEVC / Animation profiles`，进入“PEVC 动画配置”小窗口。
3. 输入动画名称，例如“设备启动”。
4. 在 PE 中选中动画模型的公共父节点，再点“使用选中”；也可保留 `/scene` 搜索整个场景。
5. 点“选择文件”，选择 Blender 导出的 `.pevcbatch` 清单。
6. 点“保存配置”。保存配置不会绑定或播放。

## 之后使用

从名称下拉框选择配置，点击“播放”。插件自动绑定并播放；已有匹配绑定时直接继续播放。

- 绑定（暂停）：只绑定，等待播放命令。
- 暂停：停在当前帧。
- 停止：回到起始帧；若正在等待场景就绪，则取消待绑定任务。
- 卸载：解除当前匹配绑定，恢复原模型。

打开项目不会自动绑定或播放。配置保存于项目的 `PEVertexCache\named_animations.ini`。项目内清单使用相对路径；移动项目时一起带走配置、清单和 `.pevc` 文件。项目外文件仍使用绝对路径。

当前一次使用一个批量动画配置。切换名称播放会切换批量绑定；不同名称不代表同时播放的独立动画组。单模型旧接口保持不变，现有行为图无需修改。

窗口按钮使用已保存配置。修改名称、父节点或清单后，请先保存再操作。

## 行为图简化调用

每个过程节点只放一条单行调用。

按名称绑定并播放（未绑定时自动绑定；场景暂未就绪时延迟重试）：

`pluginCall("PETrimeshProbe", "PEVC_PlayProfile", "设备启动");`

按名称绑定，保持暂停：

`pluginCall("PETrimeshProbe", "PEVC_BindProfile", "设备启动");`

暂停：

`pluginCall("PETrimeshProbe", "PEVC_PauseProfile", "设备启动");`

停止并回到起始帧：

`pluginCall("PETrimeshProbe", "PEVC_StopProfile", "设备启动");`

卸载：

`pluginCall("PETrimeshProbe", "PEVC_UnloadProfile", "设备启动");`

打开配置窗口：

`pluginCall("PETrimeshProbe", "PEVC_ShowProfiles", 0);`

需要脚本建立配置时可调用（同名会覆盖，窗口保存同名时会提示）：

`pluginCall("PETrimeshProbe", "PEVC_SaveProfile", "设备启动|/scene/modules/main/model/1|Data\\动画A\\pevc_batch.pevcbatch");`

名称不要包含 `[]|=`、制表符、换行或首尾空格。无对应配置的控制命令不会控制其他名称的动画。名称大小写不敏感。

延迟绑定仍沿用原有的最多 20 次重试机制。失败详情查看 `C:\ProgramData\PostEngineer\PETrimeshProbe.log`。返回非零可能表示请求正在等待处理，不保证已绑定成功。
