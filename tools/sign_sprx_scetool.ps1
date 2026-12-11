# Sign SPRX files with the exact upstream scetool recipe (common/prx.targets),
# then regenerate the per-artifact .txt notes.
# usage: powershell -File tools\sign_sprx_scetool.ps1 -In <prx...> -OutDir <dir>
param(
    [Parameter(Mandatory = $true)][string[]]$In,
    [Parameter(Mandatory = $true)][string]$OutDir,
    [string]$NameSuffix = '_scetool'
)
$ErrorActionPreference = 'Continue'
$scetool = 'D:\ps3-dev-main\tools\scetool'
$pyCandidates = @('python', 'C:\Users\Administrator\.dsh\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe')
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

Push-Location $scetool
$rows = @()
foreach ($prx in $In) {
    if (-not (Test-Path $prx)) { Write-Host ("missing: " + $prx); continue }
    $base = [IO.Path]::GetFileNameWithoutExtension($prx)
    $out = Join-Path $OutDir ($base + $NameSuffix + '.sprx')
    & '.\scetool.exe' -0 SELF -1 TRUE -s FALSE -2 0A -3 1070000052000001 -4 01000002 -5 APP `
        -6 0003004000000000 -A 0001000000000000 `
        --self-ctrl-flags 4000000000000000000000000000000000000000000000000000000000000002 `
        -e $prx $out 2>$null | Out-Null
    $rows += [pscustomobject]@{
        Sprx  = (Split-Path $out -Leaf)
        Bytes = if (Test-Path $out) { (Get-Item $out).Length } else { 0 }
    }
}
Pop-Location
$rows | Format-Table -AutoSize
