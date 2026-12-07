param(
    [Parameter(Mandatory)][string]$Package,
    [Parameter(Mandatory)][string]$Disc,
    [Parameter(Mandatory)][string]$Output
)

$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false
$rcompare = Join-Path $Package 'titan-rcompare.exe'
$ipl = Join-Path $Package 'titan-ipl.bin'
$argsForCase = @('--ipl', $ipl, '--disc', $Disc, '--reference', 'sw', '--shots', '0')
& $rcompare @argsForCase --frames 120 --out (Join-Path $Output 'boot')
if ($LASTEXITCODE -ne 0) {
    throw "Renderer comparison self-check failed with exit code $LASTEXITCODE"
}

& $rcompare @argsForCase --frames 0 --out (Join-Path $Output 'empty')
if ($LASTEXITCODE -ne 1) {
    throw "Renderer comparison did not reject an empty capture"
}
exit 0
