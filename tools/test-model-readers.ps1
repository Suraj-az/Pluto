# Test only the reference meshes. No installation or registry access.
param([string]$Build = 'build\Release', [string]$Python = 'python')
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
. (Join-Path $root 'tools\msvc-env.ps1')
Initialize-PlutoMsvc
$obj = Join-Path (Resolve-Path -LiteralPath $Build).Path 'obj\model'
$work = Join-Path $root 'build\model-readers'
New-Item -ItemType Directory -Force $work | Out-Null
$cube = Join-Path $work 'cube.drc'
if (-not (Test-Path -LiteralPath $cube)) {
    Invoke-WebRequest -UseBasicParsing -TimeoutSec 30 -OutFile $cube -Uri 'https://raw.githubusercontent.com/google/draco/8786740086a9f4d83f44aa83badfbea4dce7a1b5/testdata/cube_att.obj.edgebreaker.cl10.2.2.drc'
}
if ((Get-FileHash -LiteralPath $cube -Algorithm SHA256).Hash -ne '6509b7600bfe3bb395881ac536a787f32d079eca652c7ac05e61938c86641088') {
    throw 'Unexpected Draco fixture'
}
& $Python -B "$root\tools\make-model-testdata.py" $work
if ($LASTEXITCODE) { throw 'Could not generate the reference FBX' }
Push-Location $work
try {
    & cl.exe /nologo /O2 /std:c++20 /EHsc /MT /DNDEBUG /guard:cf /Qspectre /sdl "/I$root\src" "/I$root\third_party\model" "$root\src\model\tools\check-model-readers.cpp" "$obj\model_draco.obj" "$obj\model_draco_lib.obj" "$obj\model_ufbx.obj" /link /guard:cf /CETCOMPAT
    if ($LASTEXITCODE) { throw 'Could not link the model reader checks' }
    & $Python -c "import subprocess; subprocess.run(['./check-model-readers.exe'], check=True, timeout=30)"
    if ($LASTEXITCODE) { throw 'Reference model check failed' }
} finally { Pop-Location }
