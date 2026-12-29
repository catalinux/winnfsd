param(
    [string]$Revision = $env:GITHUB_SHA,
    [string]$Tag = $(if ($env:GITHUB_REF_TYPE -eq 'tag') { $env:GITHUB_REF_NAME }),
    [string]$VerifyExe
)

$ErrorActionPreference = 'Stop'
if ($Revision -notmatch '\A[0-9a-f]{7,64}\z') { throw 'Expected a Git commit hash' }
$short = $Revision.Substring(0, 7)
$label = 'dev'
$parts = @(0, 0, 0, 0)
if ($Tag) {
    if ($Tag -notmatch '\Av?([0-9]+\.[0-9]+\.[0-9]+(?:\.[0-9]+)?)(?:-[0-9a-z.-]+)?(?:\+[0-9a-z.-]+)?\z') {
        throw "Expected a version tag such as v2.4.1 or v2.4.1-rc.1, got $Tag"
    }
    $numbers = $Matches[1].Split('.')
    for ($i = 0; $i -lt $numbers.Length; ++$i) {
        $parts[$i] = [uint16]$numbers[$i]
    }
    $label = $Tag
}

$banner = "WinNFSd $label [$short]"
$fileVersion = $parts -join '.'
$productVersion = "$label-$short"
if ($VerifyExe) {
    $exe = Get-Item -LiteralPath $VerifyExe
    $info = $exe.VersionInfo
    $file = $info.FileMajorPart, $info.FileMinorPart, $info.FileBuildPart, $info.FilePrivatePart
    $product = $info.ProductMajorPart, $info.ProductMinorPart, $info.ProductBuildPart, $info.ProductPrivatePart
    if (($file -join '.') -ne $fileVersion -or ($product -join '.') -ne $fileVersion -or
        $info.FileVersion -cne $fileVersion -or $info.ProductVersion -cne $productVersion) {
        throw "Unexpected Windows version metadata, expected $fileVersion and $productVersion"
    }
    $output = & $exe.FullName -version
    if ($LASTEXITCODE -ne 0 -or $output -cnotcontains $banner) {
        throw "Missing version banner '$banner'"
    }
    Write-Output "Verified $banner ($fileVersion)"
    return
}

$dir = Join-Path $PSScriptRoot '..\build'
New-Item -ItemType Directory -Force -Path $dir | Out-Null
@(
    '#define WINNFSD_BANNER "{0}"' -f $banner
    '#define WINNFSD_FILE_VERSION {0}' -f ($parts -join ',')
    '#define WINNFSD_FILE_TEXT "{0}"' -f $fileVersion
    '#define WINNFSD_PRODUCT_TEXT "{0}"' -f $productVersion
) | Set-Content -Encoding Ascii -LiteralPath (Join-Path $dir 'WinNFSdVersion.h')
