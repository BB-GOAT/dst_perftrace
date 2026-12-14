param(
    [string]$BuildDirectory = (Join-Path $PSScriptRoot 'build'),
    [string]$CMake = '',
    [string]$Python = 'python'
)
$ErrorActionPreference = 'Stop'
if (-not $CMake) {
    $command = Get-Command cmake -ErrorAction SilentlyContinue
    if ($command) {
        $CMake = $command.Source
    } else {
        $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
        $installation = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        $CMake = Join-Path $installation 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
    }
}
$pythonPath = (Get-Command $Python).Source
& $CMake -S $PSScriptRoot -B $BuildDirectory -G 'Visual Studio 17 2022' -A x64 "-DPython3_EXECUTABLE=$pythonPath"
if ($LASTEXITCODE -ne 0) { throw 'CMake 配置失败' }
& $CMake --build $BuildDirectory --config Release --parallel 2
if ($LASTEXITCODE -ne 0) { throw 'DLL 构建失败' }
$destination = Join-Path (Split-Path $PSScriptRoot -Parent) 'dst_client_perftrace.dll.pkg'
Copy-Item -LiteralPath (Join-Path $BuildDirectory 'Release\dst_client_perftrace.dll.pkg') -Destination $destination -Force
Write-Output "已更新发布源包：$destination"
