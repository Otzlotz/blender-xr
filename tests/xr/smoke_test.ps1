# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

# Run smoke_test.py with a Windows build, in the background and with a window. The machine needs no
# graphics card: the window is drawn on the CPU by Mesa (llvmpipe), which is downloaded to a
# temporary folder and never becomes part of the build.
#
#   tests\xr\smoke_test.ps1 -Blender ..\build\bin\Release\blender.exe -Output ..\smoke

param(
  [Parameter(Mandatory)] [string]$Blender,
  [Parameter(Mandatory)] [string]$Output,
  [string]$MesaVersion = "26.3.3",
  [string]$MesaSha256 = "4C4480B7378BC82658DCC7C78A8E0A2CFF74490F7738E06771678B3F897FAE47"
)
$ErrorActionPreference = "Stop"

$script = Join-Path $PSScriptRoot "smoke_test.py"
New-Item -ItemType Directory -Force $Output | Out-Null
$Output = (Resolve-Path $Output).Path
$Blender = (Resolve-Path $Blender).Path

# Only what every Windows has. Libraries of the build tools must not hide that one is missing.
$env:PATH = "$env:SystemRoot\System32;$env:SystemRoot;$env:SystemRoot\System32\Wbem"

function Invoke-Blender([string]$Name, [string]$Exe, [string[]]$Arguments, [int]$Timeout) {
  Write-Host "::group::$Name"
  $log = Join-Path $Output "$Name.log"
  $process = Start-Process $Exe -ArgumentList $Arguments -PassThru -NoNewWindow `
    -RedirectStandardOutput $log -RedirectStandardError "$log.err"
  $null = $process.Handle  # Otherwise there is no exit code.
  $ended = $process.WaitForExit($Timeout * 1000)
  if (-not $ended) { $process.Kill($true) }
  Get-Content $log, "$log.err"
  Get-ChildItem $env:TEMP -Filter "*.crash.txt" | ForEach-Object {
    Get-Content $_.FullName -TotalCount 80
    Move-Item -Force $_.FullName (Join-Path $Output "$Name.crash.txt")
  }
  Write-Host "::endgroup::"
  if (-not $ended) { throw "${Name}: no end after $Timeout seconds" }
  if ($process.ExitCode -ne 0) { throw ("${Name}: exit code 0x{0:X8}" -f $process.ExitCode) }
  if (-not (Select-String -Path $log -Pattern "XR_SMOKE PASSED" -Quiet)) { throw "${Name}: not passed" }
  Write-Host "${Name}: passed"
}

$common = @("--factory-startup", "--python-exit-code", "1", "--python", "`"$script`"")
Invoke-Blender "background" $Blender (@("--background") + $common) 300

# Mesa is only found next to the executable, so this runs a copy of the build.
$copy = Join-Path ([IO.Path]::GetTempPath()) "blender-smoke"
if (Test-Path $copy) { Remove-Item -Recurse -Force $copy }
Copy-Item -Recurse (Split-Path $Blender) $copy
$archive = Join-Path ([IO.Path]::GetTempPath()) "mesa.7z"
$url = "https://github.com/mmozeiko/build-mesa/releases/download/$MesaVersion/mesa-llvmpipe-x64-$MesaVersion.7z"
Invoke-WebRequest $url -OutFile $archive
$hash = (Get-FileHash $archive -Algorithm SHA256).Hash
Write-Host "Mesa $MesaVersion SHA256 $hash"
if ($MesaSha256 -and ($hash -ne $MesaSha256)) { throw "Unexpected checksum of $url" }
& "$env:ProgramFiles\7-Zip\7z.exe" x $archive "-o$copy" -y | Out-Null
if ($LASTEXITCODE -ne 0) { throw "Could not unpack Mesa" }

$window = $common + @("--window-geometry", "0", "0", "1000", "700", "--gpu-backend", "opengl")
Invoke-Blender "window" (Join-Path $copy "blender.exe") ($window + @("--", "`"$Output`"")) 600
