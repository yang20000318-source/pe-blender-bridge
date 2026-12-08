@echo off
setlocal
set CSC=%WINDIR%\Microsoft.NET\Framework64\v4.0.30319\csc.exe
pushd "%~dp0"
set DH_DLL=%~dp0DH.dll
if not exist "%CSC%" (
  echo csc.exe not found: %CSC%
  popd
  exit /b 1
)
if not exist "%DH_DLL%" (
  echo DH.dll not found: %DH_DLL%
  popd
  exit /b 1
)
"%CSC%" /nologo /platform:x64 /target:exe /codepage:65001 ^
  /out:PEBlenderBridge_v5.exe ^
  /reference:"%DH_DLL%" ^
  /reference:System.dll ^
  /reference:System.Core.dll ^
  /reference:System.Drawing.dll ^
  /reference:"%~dp0Newtonsoft.Json.dll" ^
  PEBlenderBridge.cs
set BUILD_RESULT=%ERRORLEVEL%
popd
exit /b %BUILD_RESULT%
