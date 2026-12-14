(
    local launcher = (getDir #userScripts) + "\\PE_Max_Bridge\\launch_bridge.py"
    if doesFileExist launcher do
    (
        python.ExecuteFile launcher
        python.Execute "import pe_max_bridge; pe_max_bridge.QtCore.QTimer.singleShot(1500, pe_max_bridge.show)"
    )
)
