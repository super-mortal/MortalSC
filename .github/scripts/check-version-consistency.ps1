#requires -Version 5.1
<#
.SYNOPSIS
    校验 MortalSC 版本号在 CMake、Win32 版本资源、安装脚本与 README 中保持一致。

.DESCRIPTION
    以 CMakeLists.txt 中的 project(MortalSC VERSION X.Y.Z ...) 为单一事实来源，检查：
      - src/app/MortalSC.rc 的 FILEVERSION / PRODUCTVERSION / FileVersion / ProductVersion
      - installer/MortalSC.iss 的 #define MyAppVersion
      - README.md 中的当前版本标记 vX.Y.Z 与安装包名 MortalSC-Setup-X.Y.Z.exe

    机械校验只覆盖版本号与安装包名的一致性，不替代版本收尾的完整文档核对。
    提醒：版本号或用户可见行为发生变化时，必须同步更新 README 对应描述
    （版本号、安装包名、功能、CLI 与单测数说明），避免版本一致性检查持续失败。

.PARAMETER Root
    仓库根目录；缺省为脚本所在目录的上两级目录（.github/scripts 的上一级仓库根）。

.NOTES
    兼容 Windows PowerShell 5.1 与 PowerShell 7+。本文件以 UTF-8 with BOM 保存，
    以确保 Windows PowerShell 5.1 能正确解析中文提示。
#>
param(
    [string]$Root = ""
)

$ErrorActionPreference = "Stop"

if ([string]::IsNullOrWhiteSpace($Root)) {
    $Root = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
} else {
    $Root = (Resolve-Path -LiteralPath $Root).Path
}

$errors = New-Object 'System.Collections.Generic.List[string]'

function Read-RepoText {
    param(
        [string]$RelativePath,
        [System.Collections.Generic.List[string]]$ErrorList
    )
    $fullPath = Join-Path $Root $RelativePath
    if (-not (Test-Path -LiteralPath $fullPath -PathType Leaf)) {
        $ErrorList.Add("$RelativePath：文件不存在")
        return $null
    }
    try {
        return (Get-Content -LiteralPath $fullPath -Raw -Encoding UTF8)
    } catch {
        $ErrorList.Add("$RelativePath：读取失败（$($_.Exception.Message)）")
        return $null
    }
}

function Get-UniqueRegexMatch {
    param(
        [string]$Content,
        [string]$Pattern,
        [string]$RelativePath,
        [string]$FieldLabel,
        [System.Collections.Generic.List[string]]$ErrorList
    )
    $found = [regex]::Matches($Content, $Pattern)
    if ($found.Count -eq 0) {
        $ErrorList.Add("$RelativePath：未找到 $FieldLabel")
        return $null
    }
    if ($found.Count -gt 1) {
        $ErrorList.Add("$RelativePath：$FieldLabel 匹配到 $($found.Count) 处，期望唯一一处")
        return $null
    }
    return $found[0]
}

# ---------------------------------------------------------------------------
# 1. CMakeLists.txt：单一事实来源 project(MortalSC VERSION X.Y.Z ...)
# ---------------------------------------------------------------------------
$version = $null
$cmakeContent = Read-RepoText -RelativePath "CMakeLists.txt" -ErrorList $errors
if ($null -ne $cmakeContent) {
    $cmakePattern = '(?m)^[ \t]*project[ \t]*\([ \t]*MortalSC[ \t]+VERSION[ \t]+([0-9]+\.[0-9]+\.[0-9]+)(?=[ \t\r\n)])'
    $cmakeFound = [regex]::Matches($cmakeContent, $cmakePattern)
    if ($cmakeFound.Count -eq 0) {
        $errors.Add('CMakeLists.txt：无法解析 project(MortalSC VERSION X.Y.Z ...) 中的版本号')
    } elseif ($cmakeFound.Count -gt 1) {
        $errors.Add("CMakeLists.txt：project(MortalSC VERSION ...) 匹配到 $($cmakeFound.Count) 处，期望唯一一处")
    } else {
        $version = $cmakeFound[0].Groups[1].Value
    }
}

if ($null -eq $version) {
    Write-Host "[FAIL] 版本一致性检查失败（共 $($errors.Count) 项）："
    foreach ($err in $errors) {
        Write-Host "  - $err"
    }
    Write-Host "请先修复 CMakeLists.txt 中的版本声明，再同步更新其他版本文件与 README 对应描述。"
    exit 1
}

$versionParts = $version.Split('.')
$expectedFileVersion = "$($versionParts[0]),$($versionParts[1]),$($versionParts[2]),0"
$expectedFileVersionText = "$version.0"
$expectedProductVersionText = $version

# ---------------------------------------------------------------------------
# 2. src/app/MortalSC.rc：FILEVERSION / PRODUCTVERSION / FileVersion / ProductVersion
# ---------------------------------------------------------------------------
$rcPath = "src/app/MortalSC.rc"
$rcContent = Read-RepoText -RelativePath $rcPath -ErrorList $errors
if ($null -ne $rcContent) {
    $numericPatternForFile = '(?m)^[ \t]*FILEVERSION[ \t]+([0-9]+),([0-9]+),([0-9]+),([0-9]+)[ \t]*\r?$'
    $numericPatternForProduct = '(?m)^[ \t]*PRODUCTVERSION[ \t]+([0-9]+),([0-9]+),([0-9]+),([0-9]+)[ \t]*\r?$'

    $fileVersionMatch = Get-UniqueRegexMatch -Content $rcContent -Pattern $numericPatternForFile -RelativePath $rcPath -FieldLabel "FILEVERSION" -ErrorList $errors
    if ($null -ne $fileVersionMatch) {
        $parts = $fileVersionMatch.Groups[1].Value + "," + $fileVersionMatch.Groups[2].Value + "," + $fileVersionMatch.Groups[3].Value + "," + $fileVersionMatch.Groups[4].Value
        $p1 = [int]$fileVersionMatch.Groups[1].Value
        $p2 = [int]$fileVersionMatch.Groups[2].Value
        $p3 = [int]$fileVersionMatch.Groups[3].Value
        $p4 = [int]$fileVersionMatch.Groups[4].Value
        if ($p1 -ne [int]$versionParts[0] -or $p2 -ne [int]$versionParts[1] -or $p3 -ne [int]$versionParts[2] -or $p4 -ne 0) {
            $errors.Add("${rcPath}：FILEVERSION 为 $parts，期望 $expectedFileVersion")
        }
    }

    $productVersionMatch = Get-UniqueRegexMatch -Content $rcContent -Pattern $numericPatternForProduct -RelativePath $rcPath -FieldLabel "PRODUCTVERSION" -ErrorList $errors
    if ($null -ne $productVersionMatch) {
        $parts = $productVersionMatch.Groups[1].Value + "," + $productVersionMatch.Groups[2].Value + "," + $productVersionMatch.Groups[3].Value + "," + $productVersionMatch.Groups[4].Value
        $p1 = [int]$productVersionMatch.Groups[1].Value
        $p2 = [int]$productVersionMatch.Groups[2].Value
        $p3 = [int]$productVersionMatch.Groups[3].Value
        $p4 = [int]$productVersionMatch.Groups[4].Value
        if ($p1 -ne [int]$versionParts[0] -or $p2 -ne [int]$versionParts[1] -or $p3 -ne [int]$versionParts[2] -or $p4 -ne 0) {
            $errors.Add("${rcPath}：PRODUCTVERSION 为 $parts，期望 $expectedFileVersion")
        }
    }

    $rcFileVersionPattern = '(?m)^[ \t]*VALUE[ \t]+"FileVersion"[ \t]*,[ \t]*"([^"]*)"[ \t]*\r?$'
    $rcFileVersionMatch = Get-UniqueRegexMatch -Content $rcContent -Pattern $rcFileVersionPattern -RelativePath $rcPath -FieldLabel 'VALUE "FileVersion"' -ErrorList $errors
    if ($null -ne $rcFileVersionMatch) {
        $actual = $rcFileVersionMatch.Groups[1].Value
        if ($actual -ne $expectedFileVersionText) {
            $errors.Add("${rcPath}：VALUE `"FileVersion`" 为 `"$actual`"，期望 `"$expectedFileVersionText`"")
        }
    }

    $rcProductVersionPattern = '(?m)^[ \t]*VALUE[ \t]+"ProductVersion"[ \t]*,[ \t]*"([^"]*)"[ \t]*\r?$'
    $rcProductVersionMatch = Get-UniqueRegexMatch -Content $rcContent -Pattern $rcProductVersionPattern -RelativePath $rcPath -FieldLabel 'VALUE "ProductVersion"' -ErrorList $errors
    if ($null -ne $rcProductVersionMatch) {
        $actual = $rcProductVersionMatch.Groups[1].Value
        if ($actual -ne $expectedProductVersionText) {
            $errors.Add("${rcPath}：VALUE `"ProductVersion`" 为 `"$actual`"，期望 `"$expectedProductVersionText`"")
        }
    }
}

# ---------------------------------------------------------------------------
# 3. installer/MortalSC.iss：#define MyAppVersion "X.Y.Z"
# ---------------------------------------------------------------------------
$issPath = "installer/MortalSC.iss"
$issContent = Read-RepoText -RelativePath $issPath -ErrorList $errors
if ($null -ne $issContent) {
    $issPattern = '(?m)^[ \t]*#define[ \t]+MyAppVersion[ \t]+"([^"]*)"[ \t]*\r?$'
    $issMatch = Get-UniqueRegexMatch -Content $issContent -Pattern $issPattern -RelativePath $issPath -FieldLabel '#define MyAppVersion' -ErrorList $errors
    if ($null -ne $issMatch) {
        $actual = $issMatch.Groups[1].Value
        if ($actual -ne $version) {
            $errors.Add("${issPath}：#define MyAppVersion 为 `"$actual`"，期望 `"$version`"")
        }
    }
}

# ---------------------------------------------------------------------------
# 4. README.md：当前版本标记 vX.Y.Z 与安装包名 MortalSC-Setup-X.Y.Z.exe
# ---------------------------------------------------------------------------
$readmePath = "README.md"
$readmeContent = Read-RepoText -RelativePath $readmePath -ErrorList $errors
if ($null -ne $readmeContent) {
    $escapedVersion = [regex]::Escape($version)
    $versionMarkerPattern = "(?<![0-9A-Za-z.])v$escapedVersion(?![0-9A-Za-z.])"
    if (-not [regex]::IsMatch($readmeContent, $versionMarkerPattern)) {
        $errors.Add("${readmePath}：缺少当前版本标记 `"v$version`"；需要同步更新 README.md 的版本/安装包说明（以及版本号变更时同步 README 功能/CLI/单测数描述）")
    }

    $setupName = "MortalSC-Setup-$version.exe"
    $setupPattern = "(?<![0-9A-Za-z_.-])MortalSC-Setup-$escapedVersion\.exe(?![0-9A-Za-z.-])"
    if (-not [regex]::IsMatch($readmeContent, $setupPattern)) {
        $errors.Add("${readmePath}：缺少当前安装包名 `"$setupName`"；需要同步更新 README.md 的版本/安装包说明（以及版本号变更时同步 README 功能/CLI/单测数描述）")
    }
}

# ---------------------------------------------------------------------------
# 汇总输出
# ---------------------------------------------------------------------------
if ($errors.Count -gt 0) {
    Write-Host "[FAIL] 版本一致性检查失败（共 $($errors.Count) 项，期望版本 $version）："
    foreach ($err in $errors) {
        Write-Host "  - $err"
    }
    Write-Host "请同步更新 README.md 的版本/安装包说明（版本号变更时同步 README 功能/CLI/单测数描述）；本检查为机械校验，不替代版本收尾的完整文档核对。"
    exit 1
}

Write-Host "[PASS] 版本一致性检查通过（期望版本 $version，来源 CMakeLists.txt）"
Write-Host "  - CMakeLists.txt：project(MortalSC VERSION $version ...)"
Write-Host "  - ${rcPath}：FILEVERSION $expectedFileVersion / PRODUCTVERSION $expectedFileVersion / FileVersion $expectedFileVersionText / ProductVersion $expectedProductVersionText"
Write-Host "  - ${issPath}：#define MyAppVersion `"$version`""
Write-Host "  - ${readmePath}：含版本标记 v$version 与安装包名 MortalSC-Setup-$version.exe"
Write-Host "提醒：版本号或用户可见行为变化时需同步更新 README 对应描述；本检查为机械校验，不替代版本收尾的完整文档核对。"
exit 0
