# PE 三端互导 2.0.13 原生测试版

Windows 安装器见 [PE_Interop_Installer_2.0.13.exe](releases/PE_Interop_Installer_2.0.13.exe)。单独更新 Blender 时可使用 [Blender 2.0.12 ZIP](releases/PE_Blender_Bridge_2.0.12.zip)。

- 在 PE 202612091254 中，Blender 和 3ds Max 发来的对象保留为单个网格，并保留逐面的子材质分配。
- PE 发往 Blender 和 3ds Max 时，网格包携带子材质、面材质编号和贴图。已验证 Blender 5.2 接收，Max 已验证读取和材质编号。
- Max 到 PE 已通过交错材质 ID、UV 和法线的引擎测试。Max 界面发送尚未实测。
- 旧版 PE 接收端沿用原有材质拆分行为。更新插件后，请从源软件重新发送之前拆开的对象。
