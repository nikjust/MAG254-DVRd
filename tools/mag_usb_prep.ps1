param(
    [Parameter(Mandatory=$true)]
    [string]$DriveLetter,
    [string]$SourceDir = "$PSScriptRoot\..\output"
)

$ErrorActionPreference = "Stop"
$Drive = ($DriveLetter.TrimEnd(':', '\')) + ":\"
if (-not (Test-Path $Drive)) {
    throw "Drive $Drive not found."
}

$vol = Get-Volume -DriveLetter $DriveLetter.TrimEnd(':', '\') -ErrorAction SilentlyContinue
if ($vol -and $vol.FileSystem -ne "FAT32") {
    Write-Warning "Drive $Drive filesystem is '$($vol.FileSystem)'. MAG254 Bootloader requires FAT32!"
}

$targetDir = Join-Path $Drive "mag254"
New-Item -ItemType Directory -Force -Path $targetDir | Out-Null

$bootSrc = Join-Path $SourceDir "Bootstrap"
$imgSrc  = Join-Path $SourceDir "imageupdate"
if (-not (Test-Path $bootSrc)) { throw "Missing $bootSrc" }
if (-not (Test-Path $imgSrc))  { throw "Missing $imgSrc" }

Copy-Item -Force $bootSrc (Join-Path $targetDir "Bootstrap")
Copy-Item -Force $imgSrc  (Join-Path $targetDir "imageupdate")

Write-Host "Prepared USB drive for MAG254 Bootloader (Upgrade Tools -> USB Bootstrap):"
Get-ChildItem $targetDir | Format-Table Name, Length, LastWriteTime -AutoSize
Get-FileHash (Join-Path $targetDir "Bootstrap"), (Join-Path $targetDir "imageupdate") -Algorithm SHA256 | Format-Table Algorithm, Hash, Path -AutoSize
