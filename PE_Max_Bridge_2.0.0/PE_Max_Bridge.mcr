macroScript PEBridgePanel category:"PE Bridge" buttonText:"互导面板" toolTip:"打开 PE 原生互导面板"
(
    on execute do
    (
        local scriptPath = (getDir #userScripts) + "\\PE_Max_Bridge\\PE_Max_Bridge.ms"
        if doesFileExist scriptPath then fileIn scriptPath
    )
)

macroScript PEBridgeSend category:"PE Bridge" buttonText:"发送到 PE" toolTip:"将选中的静态模型发送到 PE"
(
    on execute do
    (
        local scriptPath = (getDir #userScripts) + "\\PE_Max_Bridge\\PE_Max_Bridge.ms"
        if doesFileExist scriptPath do
        (
            fileIn scriptPath
            python.Execute "import pe_max_bridge; pe_max_bridge.export_to_pe()"
        )
    )
)

macroScript PEBridgeReceive category:"PE Bridge" buttonText:"接收 PE 模型" toolTip:"接收待处理的 PE 静态模型"
(
    on execute do
    (
        local scriptPath = (getDir #userScripts) + "\\PE_Max_Bridge\\PE_Max_Bridge.ms"
        if doesFileExist scriptPath do
        (
            fileIn scriptPath
            python.Execute "import pe_max_bridge; pe_max_bridge.receive_from_pe()"
        )
    )
)
