param(
    [Parameter(Mandatory)]
    [string]$MaxInstall,
    [string]$Compiler = (Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'),
    [string]$RuntimeDirectory,
    [string]$OutputDirectory = $PSScriptRoot
)

$ErrorActionPreference = 'Stop'
$sdk = (Resolve-Path -LiteralPath (Join-Path $MaxInstall 'Autodesk.Max.dll')).Path
$major = [Reflection.AssemblyName]::GetAssemblyName($sdk).Version.Major
if ($major -notin 25, 28) {
    throw "Unsupported Autodesk.Max assembly version $major. Use the 2023 or 2026 installation."
}

$flags = @('/nologo', '/target:library', '/optimize+', "/reference:$sdk")
if ($major -eq 28) {
    if (!$RuntimeDirectory) {
        $runtime = Get-ChildItem (Join-Path $env:ProgramFiles 'dotnet\shared\Microsoft.NETCore.App') -Directory -Filter '8.*' |
            Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1
        if (!$runtime) { throw 'Specify the .NET 8 runtime directory with -RuntimeDirectory.' }
        $RuntimeDirectory = $runtime.FullName
    }
    $flags += '/noconfig', '/nostdlib+', '/define:MAX2026'
    foreach ($assembly in 'System.Private.CoreLib.dll', 'System.Runtime.dll') {
        $reference = (Resolve-Path -LiteralPath (Join-Path $RuntimeDirectory $assembly)).Path
        $flags += "/reference:$reference"
    }
}

$output = Join-Path ((Resolve-Path -LiteralPath $OutputDirectory).Path) "PEMaxMeshWriter_$major.dll"
& $Compiler @flags "/out:$output" (Join-Path $PSScriptRoot 'MaxMeshWriter.cs')
if ($LASTEXITCODE -ne 0) { throw "Mesh writer compilation failed with exit code $LASTEXITCODE." }
Write-Output $output
