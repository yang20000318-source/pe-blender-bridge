(
    local launcher = (getFilenamePath (getSourceFileName())) + "launch_bridge.py"
    if doesFileExist launcher then
        python.ExecuteFile launcher
    else
        messageBox "请解压完整插件文件夹后，再运行 PE_Max_Bridge.ms。" title:"PE 原生互导"
)
