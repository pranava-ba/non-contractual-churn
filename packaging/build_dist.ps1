<#
.SYNOPSIS
  Assembles the customer-ready Windows package: one folder (and a zip) with ParetoNBD.exe, the C++
  service, a portable PostgreSQL and Redis, Node, an optional Python for the MCMC sampler, the UI,
  the ONNX model and the CDNOW sample data. Nothing needs to be installed on the customer's PC.

.DESCRIPTION
  Prerequisites on the build machine: a Release build in cpp\build (or -Build <dir>) (targets ParetoNBD, api_server,
  worker), Node + npm, and the downloads in -Sources:
    pg.zip       https://get.enterprisedb.com/postgresql/postgresql-16.9-1-windows-x64-binaries.zip
    redis.zip    https://github.com/tporadowski/redis/releases/download/v5.0.14.1/Redis-x64-5.0.14.1.zip
    pyembed.zip  https://www.python.org/ftp/python/3.13.5/python-3.13.5-embed-amd64.zip
    get-pip.py   https://bootstrap.pypa.io/get-pip.py
  Pass -SkipPython to leave out the MCMC sampler (the app then falls back to the fast estimator).

  The script never deletes anything: -Out must not exist yet.
#>
param(
  [string]$Out = 'C:\pnbd-dist\ParetoNBD',
  [string]$Sources = 'C:\pnbd-dist-src',
  [string]$Build,
  [switch]$SkipPython,
  [switch]$NoZip
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
if (-not $Build) { $Build = Join-Path $repo 'cpp\build' }
if (Test-Path $Out) { throw "$Out already exists: remove it (or pick another -Out) and run again." }
foreach ($f in 'ParetoNBD.exe', 'api_server.exe', 'worker.exe') {
  if (-not (Test-Path (Join-Path $build $f))) { throw "$f not found in ${build}: build the Release targets first." }
}
function Step($m) { Write-Host "==> $m" -ForegroundColor Cyan }
function Copy-Tree($from, $to) { New-Item -ItemType Directory -Force $to | Out-Null; & robocopy $from $to /E /NFL /NDL /NJH /NJS /NP | Out-Null; if ($LASTEXITCODE -ge 8) { throw "robocopy failed: $from" } }

New-Item -ItemType Directory -Force $Out | Out-Null
$bin = Join-Path $Out 'bin'
New-Item -ItemType Directory -Force $bin | Out-Null

Step 'C++ service, launcher and DLLs'
Copy-Item (Join-Path $build 'ParetoNBD.exe') $Out
foreach ($f in 'api_server.exe', 'worker.exe') { Copy-Item (Join-Path $build $f) $bin }
Copy-Item (Join-Path $build '*.dll') $bin
# The Visual C++ runtime, app-local, so the customer needs no redistributable.
$crt = Get-ChildItem 'C:\Program Files (x86)\Microsoft Visual Studio\2022\*\VC\Redist\MSVC\*\x64\Microsoft.VC143.CRT' -Directory | Select-Object -Last 1
if (-not $crt) { throw 'Microsoft.VC143.CRT redistributable folder not found.' }
Copy-Item (Join-Path $crt.FullName '*.dll') $bin

Step 'Model, schema, Python sampler sources'
New-Item -ItemType Directory -Force (Join-Path $Out 'models') | Out-Null
# only the two files the service loads
foreach ($f in 'amortizer_mlp.onnx', 'amortizer_scalers.json') { Copy-Item (Join-Path $repo "models\$f") (Join-Path $Out 'models') }
New-Item -ItemType Directory -Force (Join-Path $Out 'db') | Out-Null
Copy-Item (Join-Path $repo 'db\schema.sql') (Join-Path $Out 'db')
New-Item -ItemType Directory -Force (Join-Path $Out 'src') | Out-Null
Copy-Item (Join-Path $repo 'src\mcmc_cli.py'), (Join-Path $repo 'src\estimate.py') (Join-Path $Out 'src')
New-Item -ItemType Directory -Force (Join-Path $Out 'sample') | Out-Null
Copy-Item (Join-Path $repo 'frontend\static\cdnow_sample.csv') (Join-Path $Out 'sample')
Copy-Item (Join-Path $repo 'frontend\static\samples\*.csv') (Join-Path $Out 'sample')

Step 'Web interface (npm run build, production dependencies)'
Push-Location (Join-Path $repo 'frontend')
npm run build | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'npm run build failed' }
Pop-Location
$fe = Join-Path $Out 'frontend'
Copy-Tree (Join-Path $repo 'frontend\build') (Join-Path $fe 'build')
Copy-Item (Join-Path $repo 'frontend\package.json') $fe
if (Test-Path (Join-Path $repo 'frontend\package-lock.json')) { Copy-Item (Join-Path $repo 'frontend\package-lock.json') $fe }
Push-Location $fe
npm install --omit=dev --ignore-scripts --no-audit --no-fund | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'npm install failed' }
Pop-Location
New-Item -ItemType Directory -Force (Join-Path $Out 'node') | Out-Null
Copy-Item (Get-Command node).Source (Join-Path $Out 'node\node.exe')

Step 'PostgreSQL (portable)'
$tmp = Join-Path $Sources 'pg_extract'
if (-not (Test-Path $tmp)) { Expand-Archive (Join-Path $Sources 'pg.zip') $tmp }
$pgOut = Join-Path $Out 'pg'
foreach ($d in 'bin', 'lib', 'share') { Copy-Tree (Join-Path $tmp "pgsql\$d") (Join-Path $pgOut $d) }
Copy-Item (Join-Path $crt.FullName '*.dll') (Join-Path $pgOut 'bin')

Step 'Redis for Windows'
$rtmp = Join-Path $Sources 'redis_extract'
if (-not (Test-Path $rtmp)) { Expand-Archive (Join-Path $Sources 'redis.zip') $rtmp }
New-Item -ItemType Directory -Force (Join-Path $Out 'redis') | Out-Null
Copy-Item (Join-Path $rtmp 'redis-server.exe') (Join-Path $Out 'redis')

if (-not $SkipPython) {
  Step 'Python (embedded) with numpy, scipy, pandas for the high-precision sampler'
  $py = Join-Path $Out 'python'
  Expand-Archive (Join-Path $Sources 'pyembed.zip') $py
  $pth = Get-ChildItem $py -Filter 'python*._pth' | Select-Object -First 1
  (Get-Content $pth.FullName) -replace '^#import site', 'import site' | Set-Content $pth.FullName
  & (Join-Path $py 'python.exe') (Join-Path $Sources 'get-pip.py') --no-warn-script-location | Out-Null
  & (Join-Path $py 'python.exe') -m pip install numpy scipy pandas --no-warn-script-location --no-cache-dir | Out-Null
  if ($LASTEXITCODE -ne 0) { throw 'pip install failed' }
}

Step 'Documents'
Copy-Item (Join-Path $PSScriptRoot 'README-FIRST.txt') $Out
Copy-Item (Join-Path $PSScriptRoot 'THIRD-PARTY-NOTICES.txt') $Out

if (-not $NoZip) {
  Step 'Zip'
  $zip = "$Out-win64.zip"
  if (Test-Path $zip) { throw "$zip already exists" }
  & tar.exe -a -c -f $zip -C (Split-Path $Out -Parent) (Split-Path $Out -Leaf)
  "{0:N0} MB: {1}" -f ((Get-Item $zip).Length / 1MB), $zip
}
Write-Host 'Done.' -ForegroundColor Green
