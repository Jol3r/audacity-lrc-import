<#
.SYNOPSIS
    启动 Audacity 4.0.2 的辅助脚本：只给新启动的 Audacity 子进程补齐 LRC 歌词导入扩展的专用模块目录。

.DESCRIPTION
    旧的 Audacity 启动器可能没有继承用户级环境变量 AUDACITY_MODULES_PATH。
    本脚本先做只读检查（已安装扩展 DLL、模块启用项、记录的模块路径/修改时间、拖放快捷键、
    已运行的 Audacity4），全部通过后才启动 Audacity。
    启动时只修改待启动子进程的 AUDACITY_MODULES_PATH：
      保留现有的系统级、用户级以及当前进程已有的 AUDACITY_MODULES_PATH 各项，
      去重后追加已安装扩展的 platform\windows\x86_64 目录。
    不写注册表、不调用 SetEnvironmentVariable、不修改任何配置/安装文件、不结束已有进程。

    Windows PowerShell 5.1 兼容。

.PARAMETER CheckOnly
    只检查并打印结果，不启动 Audacity。

.PARAMETER AudacityExe
    指定要启动的本地 Audacity4.exe 的完整路径。默认使用 Program Files 下的 Audacity 4。

.EXAMPLE
    .\tools\Start-AudacityLrc.ps1 -CheckOnly

.EXAMPLE
    .\tools\Start-AudacityLrc.ps1 -AudacityExe "C:\Program Files\Audacity 4\bin\Audacity4.exe"

.NOTES
    退出码：0 = 检查通过 / 已启动；1 = 发现配置问题、已有 Audacity4 在运行（未启动）或启动失败。
#>
[CmdletBinding()]
param(
    [switch]$CheckOnly,
    [string]$AudacityExe = (Join-Path $env:ProgramFiles 'Audacity 4\bin\Audacity4.exe')
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = 'Stop'

$script:LrcImportActionUri = 'action://extensions/lrc-lyrics-import?action=import-lrc'
$script:LrcImportShortcutSeq = 'Ctrl+Alt+Shift+L'
$script:LrcImportModuleName = 'lrc_import'
$script:LrcExitCode = 0

# ---------------------------------------------------------------------------
# 纯读工具函数（也可在离线测试里单独调用）
# ---------------------------------------------------------------------------

function Split-ModulePathValue {
    param([string]$Value)
    $out = @()
    if ([string]::IsNullOrWhiteSpace($Value)) { return $out }
    foreach ($part in $Value.Split(';')) {
        $t = $part.Trim()
        if ($t) { $out += $t }
    }
    return $out
}

function Get-NormalizedDirectory {
    param([string]$Value)
    if ([string]::IsNullOrWhiteSpace($Value)) { return '' }
    $v = $Value.Trim().Trim('"').Trim()
    if (-not $v) { return '' }
    $v = [Environment]::ExpandEnvironmentVariables($v)
    try {
        $full = [System.IO.Path]::GetFullPath($v)
        $root = [System.IO.Path]::GetPathRoot($full)
        if ($full.Length -gt $root.Length) { $full = $full.TrimEnd('\') }
        return $full
    } catch {
        return $v.TrimEnd('\')
    }
}

# 保留现有的系统级、用户级、当前进程继承的全部 AUDACITY_MODULES_PATH 项（去重，保持先后），
# 最后确保专用模块目录在列表里。只返回字符串，不触碰任何进程/用户/系统环境。
function Merge-ModulePathEntries {
    param(
        [string]$MachineValue,
        [string]$UserValue,
        [string]$InheritedValue,
        [string]$DedicatedDir
    )
    $seen = @{}
    $entries = New-Object System.Collections.ArrayList
    foreach ($source in @($MachineValue, $UserValue, $InheritedValue)) {
        foreach ($raw in @(Split-ModulePathValue -Value $source)) {
            $norm = Get-NormalizedDirectory -Value $raw
            if ([string]::IsNullOrWhiteSpace($norm)) { continue }
            $key = $norm.ToLowerInvariant()
            if (-not $seen.ContainsKey($key)) {
                $seen[$key] = $true
                if ($norm -ieq (Get-NormalizedDirectory -Value $DedicatedDir)) {
                    [void]$entries.Add($DedicatedDir)
                } else {
                    [void]$entries.Add($raw)
                }
            }
        }
    }
    if (-not [string]::IsNullOrWhiteSpace($DedicatedDir)) {
        $normDed = Get-NormalizedDirectory -Value $DedicatedDir
        $keyDed = $normDed.ToLowerInvariant()
        if (-not $seen.ContainsKey($keyDed)) {
            $seen[$keyDed] = $true
            [void]$entries.Add($DedicatedDir)
        }
    }
    return ($entries -join ';')
}

function Test-ModulePathContains {
    param([string]$Value, [string]$Directory)
    $target = (Get-NormalizedDirectory -Value $Directory).ToLowerInvariant()
    if (-not $target) { return $false }
    foreach ($raw in @(Split-ModulePathValue -Value $Value)) {
        if ((Get-NormalizedDirectory -Value $raw).ToLowerInvariant() -eq $target) { return $true }
    }
    return $false
}

# 解析 Audacity 的 wxFileConfig 风格 INI（%APPDATA%\Audacity\Audacity4.ini），只读。
# 返回 小写节名 -> (小写键名 -> 原始值字符串) 的嵌套哈希表；文件不存在返回 $null。
function Read-WxIniFile {
    param([string]$Path)
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $null }
    $map = @{}
    $section = ''
    foreach ($line in [System.IO.File]::ReadAllLines($Path, [System.Text.Encoding]::UTF8)) {
        $t = $line.Trim()
        if (-not $t) { continue }
        if ($t.StartsWith(';') -or $t.StartsWith('#')) { continue }
        if ($t.StartsWith('[') -and $t.EndsWith(']') -and $t.Length -ge 2) {
            $section = $t.Substring(1, $t.Length - 2).Trim().ToLowerInvariant()
            if (-not $map.ContainsKey($section)) { $map[$section] = @{} }
            continue
        }
        $eq = $t.IndexOf('=')
        if ($eq -lt 1 -or -not $section) { continue }
        $k = $t.Substring(0, $eq).Trim().ToLowerInvariant()
        $v = $t.Substring($eq + 1).Trim()
        $map[$section][$k] = $v
    }
    return $map
}

function Get-WxIniValue {
    param($Ini, [string]$Section, [string]$Key)
    if ($null -eq $Ini) { return $null }
    $s = $Section.ToLowerInvariant()
    $k = $Key.ToLowerInvariant()
    if (-not $Ini.ContainsKey($s)) { return $null }
    $sec = $Ini[$s]
    if (-not $sec.ContainsKey($k)) { return $null }
    return $sec[$k]
}

# wxFileConfig 把路径里的反斜杠写成双反斜杠（例如 C:\\Users\\...）。模块路径只涉及这一种转义。
function ConvertFrom-WxIniValue {
    param([string]$Value)
    if ($null -eq $Value) { return $null }
    return $Value.Replace('\\', '\')
}

# [ModuleDateTime] lrc_import 记录的是本地时间 yyyy-MM-ddTHH:mm:ss；与 DLL 的本地修改时间比较到秒。
function Test-WxModuleTimestamp {
    param([string]$Recorded, [datetime]$LocalLastWriteTime)
    if ([string]::IsNullOrWhiteSpace($Recorded)) { return $false }
    $parsed = [datetime]::MinValue
    $ok = [datetime]::TryParseExact(
        $Recorded.Trim(),
        'yyyy-MM-ddTHH:mm:ss',
        [System.Globalization.CultureInfo]::InvariantCulture,
        [System.Globalization.DateTimeStyles]::None,
        [ref]$parsed)
    if (-not $ok) { return $false }
    $actualSec = $LocalLastWriteTime.AddTicks(-($LocalLastWriteTime.Ticks % [TimeSpan]::TicksPerSecond))
    return ($parsed.Ticks -eq $actualSec.Ticks)
}

# 检查 shortcuts.xml 里是否有 <SC> 把扩展的导入动作绑定到 Ctrl+Alt+Shift+L（只读）。
# 返回 Status='OK' 或 'FAIL' + Detail。
function Get-LrcShortcutStatus {
    param([string]$Path)
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        return [pscustomobject]@{ Status = 'FAIL'; Detail = "未找到快捷键文件：$Path（拖放后需要 $($script:LrcImportShortcutSeq) 触发导入；脚本不会修改它）。" }
    }
    try {
        $doc = New-Object System.Xml.XmlDocument
        $doc.XmlResolver = $null
        $doc.Load($Path)
    } catch {
        return [pscustomobject]@{ Status = 'FAIL'; Detail = "读取/解析快捷键文件失败：$Path（$($_.Exception.Message)）。" }
    }
    $seenForAction = @()
    foreach ($sc in @($doc.SelectNodes('//SC'))) {
        $keyNode = $sc.SelectSingleNode('key')
        $seqNode = $sc.SelectSingleNode('seq')
        if ($null -eq $keyNode -or $null -eq $seqNode) { continue }
        $key = $keyNode.InnerText.Trim()
        $seq = $seqNode.InnerText.Trim()
        if ($key -ieq $script:LrcImportActionUri) {
            if ($seq -ieq $script:LrcImportShortcutSeq) {
                return [pscustomobject]@{ Status = 'OK'; Detail = "$Path 已把导入动作绑定到 $seq。" }
            }
            $seenForAction += $seq
        }
    }
    if ($seenForAction.Count -eq 0) {
        return [pscustomobject]@{ Status = 'FAIL'; Detail = "$Path 里没有 $($script:LrcImportActionUri) 的快捷键绑定；需要绑定 $($script:LrcImportShortcutSeq)（脚本不会改它）。" }
    }
    return [pscustomobject]@{ Status = 'FAIL'; Detail = "$Path 里该动作的绑定是 $(@($seenForAction) -join ', ')，不是 $($script:LrcImportShortcutSeq)；拖放后的自动触发需要 $($script:LrcImportShortcutSeq)（脚本不会改它）。" }
}

# 构造待启动子进程的启动参数；只改这个 ProcessStartInfo 里子进程的 AUDACITY_MODULES_PATH。
function New-LrcAudacityStartInfo {
    param([string]$ExePath, [string]$ModulePathValue)
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $ExePath
    $psi.WorkingDirectory = Split-Path -Parent $ExePath
    $psi.UseShellExecute = $false
    $psi.EnvironmentVariables['AUDACITY_MODULES_PATH'] = $ModulePathValue
    return $psi
}

function Add-CheckResult {
    param($List, [string]$Status, [string]$Name, [string]$Detail)
    [void]$List.Add([pscustomobject]@{ Status = $Status; Name = $Name; Detail = $Detail })
}

# ---------------------------------------------------------------------------
# 只读检查：返回检查项、阻塞问题、运行中的 Audacity4、子进程模块路径
# ---------------------------------------------------------------------------

function Get-LrcAudacityReport {
    param([string]$ExePath)

    $items = New-Object System.Collections.ArrayList

    # 1) Audacity4.exe（固定绝对路径，或 -AudacityExe 显式给的绝对路径）
    $exeOk = $false
    if ([string]::IsNullOrWhiteSpace($ExePath) -or $ExePath -notmatch '^[A-Za-z]:[\\/](?:.*[\\/])?Audacity4\.exe$') {
        Add-CheckResult -List $items -Status 'FAIL' -Name 'Audacity 可执行文件' -Detail "需要给出本地 Audacity4.exe 的完整路径；当前值：「$ExePath」。"
    } elseif (-not (Test-Path -LiteralPath $ExePath -PathType Leaf)) {
        Add-CheckResult -List $items -Status 'FAIL' -Name 'Audacity 可执行文件' -Detail "固定路径 $ExePath 不存在。请确认 Audacity 4.0.2 的安装位置，或用 -AudacityExe 传入本机 Audacity4.exe 的绝对路径（脚本不会搜索/安装程序）。"
    } else {
        $exeOk = $true
        $exeItem = Get-Item -LiteralPath $ExePath
        $vi = $exeItem.VersionInfo
        $ver = $vi.ProductVersion
        if ([string]::IsNullOrWhiteSpace($ver)) { $ver = $vi.FileVersion }
        if ($vi.FileVersion -eq '4.0.2' -or $ver -like '4.0.2*') {
            Add-CheckResult -List $items -Status 'OK' -Name 'Audacity 可执行文件' -Detail "找到 $ExePath（版本 $ver）。"
        } else {
            Add-CheckResult -List $items -Status 'WARN' -Name 'Audacity 可执行文件' -Detail "找到 $ExePath，但版本是 $ver；本扩展针对 Audacity 4.0.2。"
        }
    }

    # 2) 已安装的用户扩展 DLL
    $localAudacity = Join-Path $env:LOCALAPPDATA 'Audacity\Audacity4'
    $extRoot = Join-Path $localAudacity 'extensions\lrc-lyrics-import'
    $moduleDir = Join-Path $extRoot 'platform\windows\x86_64'
    $dllPath = Join-Path $moduleDir 'lrc_import.dll'
    $iniPath = Join-Path $env:APPDATA 'Audacity\Audacity4.ini'
    $shortcutPath = Join-Path $localAudacity 'shortcuts.xml'

    $dllOk = $false
    if (-not (Test-Path -LiteralPath $dllPath -PathType Leaf)) {
        Add-CheckResult -List $items -Status 'FAIL' -Name '已安装扩展 DLL' -Detail "未找到 $dllPath。请先把含原生模块的 v1.0.2 扩展安装到用户扩展目录后再启动（脚本不会写入安装目录）。"
    } else {
        $dllItem = Get-Item -LiteralPath $dllPath
        $canRead = $false
        if ($dllItem.Length -gt 0) {
            try {
                $fs = [System.IO.File]::Open($dllPath, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
                $fs.Close()
                $canRead = $true
            } catch {
                $canRead = $false
            }
        }
        if (-not $canRead) {
            Add-CheckResult -List $items -Status 'FAIL' -Name '已安装扩展 DLL' -Detail "$dllPath 为空或无法读取；请检查安装是否完整（脚本不会写入安装目录）。"
        } else {
            $dllOk = $true
            Add-CheckResult -List $items -Status 'OK' -Name '已安装扩展 DLL' -Detail ("找到 $dllPath（{0:N0} 字节，修改时间 {1}）。" -f $dllItem.Length, $dllItem.LastWriteTime.ToString('yyyy-MM-dd HH:mm:ss'))
        }
    }

    # 3) 模块配置：%APPDATA%\Audacity\Audacity4.ini 的 [Module]/[ModulePath]/[ModuleDateTime]
    $ini = Read-WxIniFile -Path $iniPath
    if ($null -eq $ini) {
        Add-CheckResult -List $items -Status 'FAIL' -Name '模块配置' -Detail "找不到或无法读取 $iniPath。请先在 Audacity 中确认/启用模块 lrc_import（脚本不会创建或修改配置）。"
        Add-CheckResult -List $items -Status 'FAIL' -Name '模块启用项' -Detail "缺少 $iniPath，无法确认 [Module] lrc_import=1。"
        Add-CheckResult -List $items -Status 'FAIL' -Name '模块记录路径' -Detail "缺少 $iniPath，无法确认 [ModulePath] lrc_import。"
        Add-CheckResult -List $items -Status 'FAIL' -Name '模块修改时间' -Detail "缺少 $iniPath，无法确认 [ModuleDateTime] lrc_import。"
    } else {
        $statusVal = Get-WxIniValue -Ini $ini -Section 'Module' -Key $script:LrcImportModuleName
        if ($null -ne $statusVal -and $statusVal.Trim() -eq '1') {
            Add-CheckResult -List $items -Status 'OK' -Name '模块启用项' -Detail '[Module] lrc_import=1（已启用）。'
        } else {
            $shown = if ($null -eq $statusVal) { '（缺失）' } else { $statusVal.Trim() }
            $why = '未知状态；请在 Audacity 的模块设置里确认启用 lrc_import'
            if ($shown -eq '0') { $why = '状态 0 = 已禁用' }
            elseif ($shown -eq '2') { $why = '状态 2 = 每次询问' }
            elseif ($shown -eq '3') { $why = '状态 3 = 加载失败' }
            elseif ($shown -eq '4') { $why = '状态 4 = 新模块/尚未确认' }
            Add-CheckResult -List $items -Status 'FAIL' -Name '模块启用项' -Detail "[Module] lrc_import=$shown，不是 1（已启用；$why）。请完全退出 Audacity 后在模块设置里确认/启用 lrc_import，再重试（脚本不会修改配置）。"
        }

        $pathRaw = Get-WxIniValue -Ini $ini -Section 'ModulePath' -Key $script:LrcImportModuleName
        if ($null -eq $pathRaw -or [string]::IsNullOrWhiteSpace($pathRaw)) {
            Add-CheckResult -List $items -Status 'FAIL' -Name '模块记录路径' -Detail '[ModulePath] lrc_import 缺失；Audacity 尚未记录已安装的模块 DLL。请先在 Audacity 中确认/启用 lrc_import（脚本不会修改配置）。'
        } else {
            $recordedPath = ConvertFrom-WxIniValue -Value $pathRaw.Trim()
            $normRecorded = (Get-NormalizedDirectory -Value $recordedPath).ToLowerInvariant()
            $normExpected = (Get-NormalizedDirectory -Value $dllPath).ToLowerInvariant()
            if ($normRecorded -eq $normExpected) {
                Add-CheckResult -List $items -Status 'OK' -Name '模块记录路径' -Detail "记录 [ModulePath] lrc_import = $recordedPath，与已安装 DLL 一致。"
            } else {
                Add-CheckResult -List $items -Status 'FAIL' -Name '模块记录路径' -Detail "[ModulePath] lrc_import 记录的是「$recordedPath」，但当前已安装 DLL 是「$dllPath」。请在 Audacity 模块设置中重新确认启用 lrc_import（脚本不会修改配置）。"
            }
        }

        $dateRaw = Get-WxIniValue -Ini $ini -Section 'ModuleDateTime' -Key $script:LrcImportModuleName
        if ($null -eq $dateRaw -or [string]::IsNullOrWhiteSpace($dateRaw)) {
            Add-CheckResult -List $items -Status 'FAIL' -Name '模块修改时间' -Detail '[ModuleDateTime] lrc_import 缺失；请先在 Audacity 中确认/启用 lrc_import（脚本不会修改配置）。'
        } elseif (-not $dllOk) {
            Add-CheckResult -List $items -Status 'WARN' -Name '模块修改时间' -Detail "已安装 DLL 不可用，无法比对 [ModuleDateTime] lrc_import=$($dateRaw.Trim())。"
        } else {
            $dllTime = (Get-Item -LiteralPath $dllPath).LastWriteTime
            $actualText = $dllTime.ToString('yyyy-MM-ddTHH:mm:ss', [System.Globalization.CultureInfo]::InvariantCulture)
            if (Test-WxModuleTimestamp -Recorded $dateRaw -LocalLastWriteTime $dllTime) {
                Add-CheckResult -List $items -Status 'OK' -Name '模块修改时间' -Detail "[ModuleDateTime] lrc_import=$($dateRaw.Trim())，与已安装 DLL 的本地修改时间一致。"
            } else {
                Add-CheckResult -List $items -Status 'FAIL' -Name '模块修改时间' -Detail "[ModuleDateTime] lrc_import=$($dateRaw.Trim()) 与已安装 DLL 的本地修改时间 $actualText 不一致。DLL 的修改时间变化后 Audacity 会把模块重新当作新模块/重置启用状态；请完全退出 Audacity 后在模块设置里重新确认启用 lrc_import，再重试（脚本不会修改时间戳或配置）。"
            }
        }
    }

    # 4) 拖放快捷键（DLL 在 Drop 之后自动发送 Ctrl+Alt+Shift+L 触发扩展动作）
    $sc = Get-LrcShortcutStatus -Path $shortcutPath
    Add-CheckResult -List $items -Status $sc.Status -Name '拖放快捷键' -Detail $sc.Detail

    # 5) 已运行的 Audacity4
    $running = @()
    try {
        $running = @(Get-Process -Name 'Audacity4' -ErrorAction SilentlyContinue)
    } catch {
        $running = @()
    }
    if ($running.Count -gt 0) {
        $desc = @()
        foreach ($p in $running) {
            $pth = ''
            try { $pth = [string]$p.Path } catch { $pth = '' }
            $suffix = ''
            if ($pth) { $suffix = " ($pth)" }
            $desc += ("PID {0}{1}" -f $p.Id, $suffix)
        }
        Add-CheckResult -List $items -Status 'WARN' -Name '已运行 Audacity4' -Detail ("检测到 {0} 个进程：{1}。已有进程的环境来自它原来的启动器；本脚本不会结束或控制已有进程，只对本次新启动的子进程补环境。要用本脚本启动，请先手动完全退出 Audacity4（不是只关工程窗口），再运行本脚本。" -f $running.Count, ($desc -join '; '))
    } else {
        Add-CheckResult -List $items -Status 'OK' -Name '已运行 Audacity4' -Detail '未检测到正在运行的 Audacity4 进程。'
    }

    # 6) 模块路径环境（只读诊断）：用户级、系统级、当前进程继承值，以及将提供给子进程的合并值
    $machineValue = [Environment]::GetEnvironmentVariable('AUDACITY_MODULES_PATH', 'Machine')
    $userValue = [Environment]::GetEnvironmentVariable('AUDACITY_MODULES_PATH', 'User')
    $inheritedValue = [string]$env:AUDACITY_MODULES_PATH

    $shownUser = '（未设置）'
    if (-not [string]::IsNullOrWhiteSpace($userValue)) { $shownUser = $userValue }
    $shownMachine = '（未设置）'
    if (-not [string]::IsNullOrWhiteSpace($machineValue)) { $shownMachine = $machineValue }
    $shownInherited = '（空）'
    if (-not [string]::IsNullOrWhiteSpace($inheritedValue)) { $shownInherited = $inheritedValue }

    Add-CheckResult -List $items -Status 'INFO' -Name '用户级 AUDACITY_MODULES_PATH' -Detail $shownUser
    Add-CheckResult -List $items -Status 'INFO' -Name '系统级 AUDACITY_MODULES_PATH' -Detail $shownMachine
    Add-CheckResult -List $items -Status 'INFO' -Name '当前进程继承的 AUDACITY_MODULES_PATH' -Detail $shownInherited

    $registryHas = (Test-ModulePathContains -Value $userValue -Directory $moduleDir) -or (Test-ModulePathContains -Value $machineValue -Directory $moduleDir)
    if ($registryHas) {
        Add-CheckResult -List $items -Status 'OK' -Name '用户/系统模块路径' -Detail "用户级或系统级变量已包含专用模块目录：$moduleDir。"
    } else {
        Add-CheckResult -List $items -Status 'WARN' -Name '用户/系统模块路径' -Detail "用户级和系统级变量都没有包含专用模块目录 $moduleDir。本脚本仍会把它加进待启动子进程的环境；但直接启动的 Audacity 可能找不到该模块。"
    }

    $inheritedHas = Test-ModulePathContains -Value $inheritedValue -Directory $moduleDir
    if ($inheritedHas) {
        Add-CheckResult -List $items -Status 'OK' -Name '启动器继承的模块路径' -Detail "当前进程继承的 AUDACITY_MODULES_PATH 已包含专用模块目录。"
    } else {
        Add-CheckResult -List $items -Status 'WARN' -Name '启动器继承的模块路径' -Detail ("当前进程继承的 AUDACITY_MODULES_PATH = {0}，缺少专用模块目录 {1}。这正是旧启动器/父进程没有继承用户变量时的现象；正常启动时脚本只给新子进程补上，不改当前进程、用户或系统环境。" -f $shownInherited, $moduleDir)
    }

    $childValue = Merge-ModulePathEntries -MachineValue $machineValue -UserValue $userValue -InheritedValue $inheritedValue -DedicatedDir $moduleDir
    Add-CheckResult -List $items -Status 'INFO' -Name '将提供给子进程的 AUDACITY_MODULES_PATH' -Detail $childValue

    $problems = @($items | Where-Object { $_.Status -eq 'FAIL' })
    return [pscustomobject]@{
        Items              = $items
        Problems           = $problems
        Running            = $running
        ExePath            = $ExePath
        ExeOk              = $exeOk
        DllOk              = $dllOk
        ModuleDir          = $moduleDir
        ChildModulePath    = $childValue
        InheritedHasModule = $inheritedHas
        RegistryHasModule  = $registryHas
    }
}

function Write-LrcAudacityReport {
    param($Report)
    Write-Output '=== LRC 歌词导入 · Audacity 4.0.2 启动辅助检查 ==='
    foreach ($it in $Report.Items) {
        $tag = $it.Status
        if ($it.Status -eq 'OK') { $tag = '通过' }
        elseif ($it.Status -eq 'FAIL') { $tag = '问题' }
        elseif ($it.Status -eq 'WARN') { $tag = '提示' }
        elseif ($it.Status -eq 'INFO') { $tag = '信息' }
        Write-Output ("[{0}] {1}：{2}" -f $tag, $it.Name, $it.Detail)
    }
    Write-Output ''
}

# ---------------------------------------------------------------------------
# 入口逻辑（-CheckOnly 只打印检查结果，不启动任何进程）
# ---------------------------------------------------------------------------

function Invoke-LrcAudacityLauncher {
    param([string]$ExePath, [switch]$CheckOnly)

    $script:LrcExitCode = 0
    $report = Get-LrcAudacityReport -ExePath $ExePath
    Write-LrcAudacityReport -Report $report

    if ($report.Problems.Count -gt 0) {
        Write-Output ("发现 {0} 个配置问题。本脚本不会自动修改任何设置或文件；请按上面提示处理后再试。" -f $report.Problems.Count)
        Write-Output '未启动 Audacity。'
        $script:LrcExitCode = 1
        return
    }

    if ($CheckOnly) {
        Write-Output '只检查模式：已完成检查，未启动 Audacity。'
        if ($report.Running.Count -gt 0) {
            Write-Output '注意：检测到已有 Audacity4 正在运行。实际启动前请先完全退出它（本脚本不会结束已有进程）。'
        } elseif (-not $report.InheritedHasModule) {
            Write-Output '配置项正常；当前启动器环境缺少专用模块目录，实际启动时只会给新子进程补齐（当前进程/用户/系统环境不变）。'
        } else {
            Write-Output '配置项正常，当前环境已包含专用模块目录。'
        }
        return
    }

    if ($report.Running.Count -gt 0) {
        Write-Output '未启动：检测到 Audacity4 正在运行。请先手动完全退出 Audacity4（不是只关工程窗口），再重新运行本脚本。'
        Write-Output '已有进程的环境来自它原来的启动器；本脚本不会结束或控制它，也不会修改任何用户/系统设置。'
        $script:LrcExitCode = 1
        return
    }

    try {
        $psi = New-LrcAudacityStartInfo -ExePath $report.ExePath -ModulePathValue $report.ChildModulePath
        $proc = [System.Diagnostics.Process]::Start($psi)
        if ($null -eq $proc) { throw 'Process.Start 返回空' }
        Write-Output ("已启动 Audacity4（PID {0}），只对该子进程的 AUDACITY_MODULES_PATH 补上了专用模块目录：" -f $proc.Id)
        Write-Output ("  {0}" -f $report.ChildModulePath)
        Write-Output '当前进程、用户级与系统级环境设置都没有被脚本修改；已有的其它 Audacity 进程不受影响。'
        Write-Output '在 Audacity 里新建/打开工程后，直接把 .lrc 拖进窗口即可。'
    } catch {
        Write-Output ('[问题] 启动 Audacity4 失败：' + $_.Exception.Message)
        $script:LrcExitCode = 1
    }
}

# 被点源（. .\Start-AudacityLrc.ps1）时只加载上面的函数，方便离线测试，不执行启动逻辑。
if ($MyInvocation.InvocationName -ne '.') {
    Invoke-LrcAudacityLauncher -ExePath $AudacityExe -CheckOnly:$CheckOnly
    exit $script:LrcExitCode
}
