param(
    [string]$Compiler = (Join-Path $env:WINDIR 'Microsoft.NET/Framework64/v4.0.30319/csc.exe'),
    [string]$ReferenceAssemblies = (Join-Path ${env:ProgramFiles(x86)} 'Reference Assemblies/Microsoft/Framework/.NETFramework/v4.8'),
    [string]$Root = (Split-Path -Parent $PSScriptRoot),
    [string]$BlenderZip = 'releases/PE_Blender_Bridge_2.0.15.zip',
    [string]$Output = 'PE_三端互导安装器_原生版_2.0.16.exe'
)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
$temporary = Join-Path ([IO.Path]::GetTempPath()) ('PEInterop-' + [Guid]::NewGuid().ToString('N') + '.zip')
$zip = [IO.Compression.ZipFile]::Open($temporary, 'Create')
try {
    $max = Join-Path $Root 'PE_Max_Bridge_2.0.0'
    $pe = Join-Path $Root 'addon/pe_blender_bridge/payload/PENativeBridge.plu'
    [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $pe, 'PE/PENativeBridge.plu') | Out-Null
    foreach ($file in 'PE_Max_Bridge.ms','launch_bridge.py','pe_max_bridge.py','penb.py',
            'PEMaxMeshWriter_25.dll','PEMaxMeshWriter_28.dll','PE_Max_Bridge_startup.ms',
            'PE_Max_Bridge.mcr','PE_Max_Bridge.ribbon.xaml') {
        [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, (Join-Path $max $file), "Max/$file") | Out-Null
    }
    $blender = [IO.Compression.ZipFile]::OpenRead((Join-Path $Root $BlenderZip))
    try {
        $peEntry = $blender.GetEntry('pe_blender_bridge/payload/PENativeBridge.plu')
        if (!$peEntry) { throw 'Blender ZIP is missing its PE bridge.' }
        $stream = $peEntry.Open()
        try { $hash = (Get-FileHash -InputStream $stream).Hash } finally { $stream.Dispose() }
        if ($hash -ne (Get-FileHash -LiteralPath $pe).Hash) { throw 'The PE and Blender bridge payloads differ.' }
        foreach ($entry in $blender.Entries | Where-Object { $_.Name }) {
            $from = $entry.Open()
            $to = $zip.CreateEntry("Blender/$($entry.FullName)").Open()
            try { $from.CopyTo($to) } finally { $from.Dispose(); $to.Dispose() }
        }
    } finally { $blender.Dispose() }
    $zip.Dispose()
    $path = Join-Path $Root $Output
    $framework = Split-Path $Compiler
    $flags = @('/nologo','/noconfig','/nostdlib+','/target:winexe','/platform:x64','/optimize+',
        "/resource:$temporary,PEInterop.payload.zip","/out:$path")
    $baseReferences = 'mscorlib','System','System.Core','System.Windows.Forms','System.Xml','System.IO.Compression','System.Xaml'
    $wpfReferences = 'PresentationFramework','PresentationCore','WindowsBase'
    if (Test-Path -LiteralPath (Join-Path $ReferenceAssemblies 'mscorlib.dll')) {
        foreach ($name in ($baseReferences + $wpfReferences)) {
            $flags += "/reference:$(Join-Path $ReferenceAssemblies "$name.dll")"
        }
    } else {
        foreach ($name in $baseReferences) {
            $flags += "/reference:$(Join-Path $framework "$name.dll")"
        }
        foreach ($name in $wpfReferences) {
            $flags += "/reference:$(Join-Path $framework "WPF/$name.dll")"
        }
    }
    $flags += "/resource:$(Join-Path $PSScriptRoot 'Installer.xaml'),PEInterop.Installer.xaml"
    & $Compiler @flags (Join-Path $PSScriptRoot 'Program.cs') (Join-Path $PSScriptRoot 'InstallerWindow.cs')
    if ($LASTEXITCODE -ne 0) { throw 'Installer compilation failed.' }
    Write-Output $path
} finally {
    $zip.Dispose()
    if (Test-Path -LiteralPath $temporary) { Remove-Item -LiteralPath $temporary }
}

