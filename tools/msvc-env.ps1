# Import only toolchain settings into this process. Never cache the parent
# environment (it can contain credentials), or trust a previous build's shell.
function Initialize-PlutoMsvc {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vs) { throw 'Install Visual Studio Build Tools with the C++ workload.' }
    $vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
    $settings = @{}
    & "$env:SystemRoot\System32\cmd.exe" /d /c "call `"$vcvars`" >nul 2>nul && set PATH && set INCLUDE && set LIB && set VC && set WindowsSDK" |
        ForEach-Object {
            if ($_ -match '^(PATH|INCLUDE|LIB|LIBPATH|VCINSTALLDIR|VCToolsInstallDir|VCToolsVersion|WindowsSdkDir|WindowsSDKVersion)=(.+)$') {
                $settings[$Matches[1]] = $Matches[2]
            }
        }
    foreach ($name in 'PATH','INCLUDE','LIB','VCINSTALLDIR','VCToolsInstallDir','WindowsSdkDir') {
        if (-not $settings[$name]) { throw "vcvars64 did not provide $name" }
    }
    foreach ($name in $settings.Keys) {
        [Environment]::SetEnvironmentVariable($name, $settings[$name], 'Process')
    }
}
