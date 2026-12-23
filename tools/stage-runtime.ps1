param(
	[string]$SdkZip = "",
	[string]$Destination = ""
)

$ErrorActionPreference = "Stop"
$root = Resolve-Path (Join-Path $PSScriptRoot "..")
if (-not $Destination) {
	$Destination = Join-Path $root "runtime"
}
if (-not $SdkZip) {
	$SdkZip = "C:\Users\shary\OneDrive\Documents\deepseek-harness\default-workspace\sodiumxiv\downloads\streamline-sdk-v2.14.16.zip"
}

$required = @(
	@{ Name = "sl.interposer.dll"; Size = 652928; Sha256 = "B1D7395AEBD7B9722841D64DCF7433680020B6A8E421F851C16D5BA0C2182EDF" },
	@{ Name = "sl.common.dll"; Size = 843904; Sha256 = "38EEA3B4209AFC455636EA372B5933D65FCC13BECEC6C84D101DCFC4D8648F75" },
	@{ Name = "sl.reflex.dll"; Size = 388736; Sha256 = "443577E869352436FF7EC8F4D9C90418D3E95368436CE219261E0F4F07A38122" },
	@{ Name = "sl.pcl.dll"; Size = 360064; Sha256 = "5698C38E722318681F215C9FE68E45B9BEDD51378ACC699D8EEE26E961E57770" },
	@{ Name = "sl.dlss_g.dll"; Size = 637056; Sha256 = "3ED9538DF724993BEA8A050195A6A78B9C8C8A566D5B05ADE477AAB3C390E90F" },
	@{ Name = "nvngx_dlssg.dll"; Size = 7506544; Sha256 = "8D59D49B36410DD6B62FEF2503A5871D347415BD85D943FA0848563A95DD50C7" }
)

if (-not (Test-Path -LiteralPath $SdkZip)) {
	throw "Streamline SDK archive not found: $SdkZip"
}

$temp = Join-Path ([IO.Path]::GetTempPath()) ("ffxiv-framegen-runtime-" + [guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Force -Path $temp | Out-Null
try {
	Expand-Archive -LiteralPath $SdkZip -DestinationPath $temp -Force
	New-Item -ItemType Directory -Force -Path $Destination | Out-Null
	foreach ($file in $required) {
		$source = Join-Path $temp ("bin\x64\" + $file.Name)
		if (-not (Test-Path -LiteralPath $source)) {
			throw "Runtime file missing from SDK archive: $source"
		}
		$item = Get-Item -LiteralPath $source
		$hash = (Get-FileHash -LiteralPath $source -Algorithm SHA256).Hash
		if (($item.Length -ne $file.Size) -or ($hash -ne $file.Sha256)) {
			throw "Unexpected runtime file: $($file.Name) size=$($item.Length) sha256=$hash"
		}
		Copy-Item -LiteralPath $source -Destination (Join-Path $Destination $file.Name) -Force
	}
	Write-Host "Staged six verified Streamline 2.14.16 runtime files to $Destination"
} finally {
	Remove-Item -LiteralPath $temp -Recurse -Force -ErrorAction SilentlyContinue
}
