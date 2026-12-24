param(
	[switch]$ConfigureOnly
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$build = Join-Path $root "build"

cmake -S $root -B $build -G "Visual Studio 18 2026" -A x64
if ($LASTEXITCODE -ne 0) {
	exit $LASTEXITCODE
}
if (-not $ConfigureOnly) {
	cmake --build $build --config Release --parallel
	if ($LASTEXITCODE -ne 0) {
		exit $LASTEXITCODE
	}
}

Write-Host "Add-on: $(Join-Path $build 'addon\Release\FFXIVFrameGen.addon64')"
Write-Host "Bridge: $(Join-Path $build 'addon\Release\runtime\dlss5-bridge.addon64')"
Write-Host "Probe:  $(Join-Path $build 'tools\Release\streamline_probe.exe')"
