<#
.SYNOPSIS
    LRC 歌词导入（Audacity 4.0.2）一键安装脚本（仅当前用户，无需管理员）。

.DESCRIPTION
    在解压后的扩展目录运行：本脚本应与 SHA256SUMS.txt、manifest.json、main.js、lrc.js、
    platform\windows\x86_64\lrc_import.dll 同级。自动完成四件事：
      1. 把这四个文件按相对路径复制到当前用户的扩展目录
         %LOCALAPPDATA%\Audacity\Audacity4\extensions\lrc-lyrics-import\；
      2. 把已安装扩展的 platform\windows\x86_64 目录保留去重追加到用户级
         AUDACITY_MODULES_PATH（HKCU\Environment，不触碰系统级变量）；
      3. 更新 %APPDATA%\Audacity\Audacity4.ini：
           [Module]         lrc_import=1
           [ModuleDateTime] lrc_import=<落盘 DLL 的本地修改时间 yyyy-MM-ddTHH:mm:ss>
           [ModulePath]     lrc_import=<wx 转义（反斜杠加倍）后的 DLL 绝对路径>
      4. 合并 %LOCALAPPDATA%\Audacity\Audacity4\shortcuts.xml，把扩展的导入动作
         （action://extensions/lrc-lyrics-import?action=import-lrc）绑定到 Ctrl+Alt+Shift+L。
    其余已有配置原样保留；缺文件新建；已经正确的项不改动，重复运行幂等。

    以下预检错误会停止安装：检测到 Audacity4 正在运行、快捷键被别的动作占用或扩展动作已绑定到
    其它按键、shortcuts.xml 损坏（无法解析或根元素不是 <Shortcuts>）、源文件缺失或为空、
    已有配置无法识别时，打印原因并以退出码 1 结束。

    修改前把原有文件备份到 %LOCALAPPDATA%\Audacity\Audacity4\lrc-lyrics-import-backup\<时间>\；
    写入失败或写入后校验失败时，尝试恢复本次已改的文件与环境变量。

    不提权、不结束进程、不修改执行策略设置（Install.cmd 仅对子进程传入 -ExecutionPolicy Bypass）。

.NOTES
    退出码：0 = 安装完成或已是最新；1 = 出错（未改动，或已回滚）。
    完全退出 Audacity4 后再运行；安装后重新启动 Audacity，直接拖入 .lrc 即可。
#>
[CmdletBinding()]
param([ValidateNotNullOrEmpty()][string]$TestRoot)

Set-StrictMode -Version 2.0
$ErrorActionPreference = 'Stop'

$script:ActionKey = 'action://extensions/lrc-lyrics-import?action=import-lrc'
$script:Seq = 'Ctrl+Alt+Shift+L'
$script:ModuleName = 'lrc_import'
$script:Inv = [System.Globalization.CultureInfo]::InvariantCulture

$script:ExitCode = 0
$script:ApplyStarted = $false
$script:BackupDir = $null
$script:UndoFiles = New-Object System.Collections.ArrayList
$script:UndoEnv = $null
$script:CreatedDirs = New-Object System.Collections.ArrayList

$script:Root = $PSScriptRoot
$script:IsTest = $PSBoundParameters.ContainsKey('TestRoot')
$localDir = $env:LOCALAPPDATA
$roamingDir = $env:APPDATA
if ($script:IsTest) {
    # 仅供离线回归测试。不会读取或写入用户注册表，不广播环境变量变化。
    $TestRoot = (Get-Item -LiteralPath $TestRoot -ErrorAction Stop).FullName
    $localDir = Join-Path $TestRoot 'LocalAppData'
    $roamingDir = Join-Path $TestRoot 'AppData'
    $script:EnvFile = Join-Path $TestRoot 'AUDACITY_MODULES_PATH.txt'
}
$script:AudacityData = Join-Path $localDir 'Audacity\Audacity4'
$script:ExtDir = Join-Path $script:AudacityData 'extensions\lrc-lyrics-import'
$script:ModuleDir = Join-Path $script:ExtDir 'platform\windows\x86_64'
$script:IniPath = Join-Path $roamingDir 'Audacity\Audacity4.ini'
$script:ShortcutsPath = Join-Path $script:AudacityData 'shortcuts.xml'

# ===========================================================================
#  文本读取（保留原编码与 BOM 状态）
# ===========================================================================

function Read-TextFileExact {
    param([string]$Path)
    $bytes = [System.IO.File]::ReadAllBytes($Path)
    if ($bytes.Length -ge 3 -and $bytes[0] -eq 0xEF -and $bytes[1] -eq 0xBB -and $bytes[2] -eq 0xBF) {
        $enc = New-Object System.Text.UTF8Encoding($false, $true)
        return @{ Text = $enc.GetString($bytes, 3, $bytes.Length - 3); Encoding = 'utf8bom' }
    }
    if ($bytes.Length -ge 2 -and $bytes[0] -eq 0xFF -and $bytes[1] -eq 0xFE) {
        $enc = New-Object System.Text.UnicodeEncoding($false, $false, $true)
        return @{ Text = $enc.GetString($bytes, 2, $bytes.Length - 2); Encoding = 'utf16le' }
    }
    if ($bytes.Length -ge 2 -and $bytes[0] -eq 0xFE -and $bytes[1] -eq 0xFF) {
        $enc = New-Object System.Text.UnicodeEncoding($true, $false, $true)
        return @{ Text = $enc.GetString($bytes, 2, $bytes.Length - 2); Encoding = 'utf16be' }
    }
    $strict = New-Object System.Text.UTF8Encoding($false, $true)
    try { $text = $strict.GetString($bytes) }
    catch { throw ("文件不是可识别的 UTF-8 / UTF-16 编码，未改动：{0}" -f $Path) }
    return @{ Text = $text; Encoding = 'utf8' }
}

function Get-TextEncodingObject {
    param([string]$Tag)
    switch ($Tag) {
        'utf8'    { return (New-Object System.Text.UTF8Encoding($false)) }
        'utf8bom' { return (New-Object System.Text.UTF8Encoding($true)) }
        'utf16le' { return (New-Object System.Text.UnicodeEncoding($false, $true)) }
        'utf16be' { return (New-Object System.Text.UnicodeEncoding($true, $true)) }
        default   { throw ("不支持的文本编码：{0}" -f $Tag) }
    }
}

# ===========================================================================
#  Audacity4.ini（wxFileConfig 风格 INI）编辑：只改指定节下的指定键
# ===========================================================================

function Get-IniValues {
    param([string]$Text, [string]$Section, [string]$Key)
    $out = New-Object System.Collections.ArrayList
    $cur = $null
    $keyRx = '^\s*' + [regex]::Escape($Key) + '\s*='
    foreach ($line in [regex]::Split($Text, "`r`n|`n|`r")) {
        if ($line -match '^\s*\[([^\]]+)\]\s*$') { $cur = $Matches[1].Trim(); continue }
        if ($null -ne $cur -and ($cur -ieq $Section) -and ($line -match $keyRx)) {
            $eq = $line.IndexOf('=')
            [void]$out.Add($line.Substring($eq + 1).Trim())
        }
    }
    return $out
}

function Set-IniTextValues {
    param([string]$Text, $Pairs)
    $nl = "`r`n"
    if ($Text.Contains("`r`n")) { $nl = "`r`n" } elseif ($Text.Contains("`n")) { $nl = "`n" } elseif ($Text.Contains("`r")) { $nl = "`r" }
    $lines = New-Object System.Collections.ArrayList
    foreach ($l in [regex]::Split($Text, "`r`n|`n|`r")) { [void]$lines.Add($l) }
    while ($lines.Count -gt 0 -and $lines[$lines.Count - 1] -eq '') { $lines.RemoveAt($lines.Count - 1) }

    foreach ($pair in $Pairs) {
        $secName = [string]$pair.Section
        $keyName = [string]$pair.Key
        $value = [string]$pair.Value
        $keyRx = '^\s*' + [regex]::Escape($keyName) + '\s*='
        $hdr = -1
        $secRx = '^\s*\[' + [regex]::Escape($secName) + '\]\s*$'
        for ($i = 0; $i -lt $lines.Count; $i++) {
            if ($lines[$i] -match $secRx) { $hdr = $i; break }
        }
        if ($hdr -lt 0) {
            if ($lines.Count -gt 0 -and $lines[$lines.Count - 1].Trim() -ne '') { [void]$lines.Add('') }
            [void]$lines.Add('[' + $secName + ']')
            [void]$lines.Add($keyName + '=' + $value)
            continue
        }
        $end = $lines.Count
        for ($j = $hdr + 1; $j -lt $lines.Count; $j++) {
            if ($lines[$j] -match '^\s*\[[^\]]*\]\s*$') { $end = $j; break }
        }
        $found = $false
        for ($j = $hdr + 1; $j -lt $end; $j++) {
            if ($lines[$j] -match $keyRx) {
                $eq = $lines[$j].IndexOf('=')
                $lines[$j] = $lines[$j].Substring(0, $eq + 1) + $value
                $found = $true
            }
        }
        if (-not $found) {
            $ins = $end
            while ($ins -gt $hdr + 1 -and $lines[$ins - 1].Trim() -eq '') { $ins-- }
            $lines.Insert($ins, ($keyName + '=' + $value))
        }
    }
    return (($lines -join $nl) + $nl)
}

function New-IniText {
    param($Pairs)
    $nl = "`r`n"
    $s = ''
    foreach ($pair in $Pairs) {
        $s += '[' + [string]$pair.Section + ']' + $nl + [string]$pair.Key + '=' + [string]$pair.Value + $nl + $nl
    }
    while ($s.EndsWith($nl + $nl)) { $s = $s.Substring(0, $s.Length - $nl.Length) }
    return $s
}

# ===========================================================================
#  shortcuts.xml：安全解析（禁 DTD/外部实体）、冲突检查、插入新绑定
# ===========================================================================

function ConvertTo-SafeXmlDocument {
    param([string]$XmlText)
    $settings = New-Object System.Xml.XmlReaderSettings
    $settings.DtdProcessing = [System.Xml.DtdProcessing]::Prohibit
    $settings.XmlResolver = $null
    $sr = New-Object System.IO.StringReader($XmlText)
    $reader = [System.Xml.XmlReader]::Create($sr, $settings)
    try {
        $doc = New-Object System.Xml.XmlDocument
        $doc.PreserveWhitespace = $true
        $doc.XmlResolver = $null
        $doc.Load($reader)
    } finally {
        $reader.Close()
        $sr.Close()
    }
    return $doc
}

function New-ShortcutBlock {
    param([string]$Newline)
    $i = '    '
    $b = $i + '<SC>' + $Newline
    $b += $i + $i + '<key>' + $script:ActionKey + '</key>' + $Newline
    $b += $i + $i + '<seq>' + $script:Seq + '</seq>' + $Newline
    $b += $i + $i + '<autorepeat>0</autorepeat>' + $Newline
    $b += $i + '</SC>' + $Newline
    return $b
}

function Test-ImportChord {
    param([string]$Sequence)
    $keys = @($Sequence.ToLowerInvariant().Split('+') | ForEach-Object { $_.Trim() })
    return ($keys.Count -eq 4 -and $keys -contains 'ctrl' -and $keys -contains 'alt' -and
        $keys -contains 'shift' -and $keys -contains 'l')
}

function Get-ShortcutPlan {
    param([bool]$Exists, $Info)
    if (-not $Exists) {
        $nl = "`r`n"
        $text = '<?xml version="1.0" encoding="UTF-8"?>' + $nl + '<Shortcuts>' + $nl + (New-ShortcutBlock -Newline $nl) + '</Shortcuts>' + $nl
        [void](ConvertTo-SafeXmlDocument -XmlText $text)
        return @{ NeedsChange = $true; Text = $text; Encoding = 'utf8' }
    }
    $text = [string]$Info.Text
    try { $doc = ConvertTo-SafeXmlDocument -XmlText $text }
    catch { throw ("shortcuts.xml 已损坏，无法解析，未改动任何文件或设置：{0}" -f $_.Exception.Message) }
    $rootEl = $doc.DocumentElement
    if ($null -eq $rootEl -or $rootEl.Name -cne 'Shortcuts') {
        throw "shortcuts.xml 的根元素不是 <Shortcuts>，不做改动。请检查该文件（或备份后删除它让脚本重建）。"
    }
    $ownOk = $false
    foreach ($sc in @($rootEl.SelectNodes('SC'))) {
        $keyNode = $sc.SelectSingleNode('key')
        if ($null -eq $keyNode) { throw 'shortcuts.xml 包含缺少 key 的快捷键项，请先修复。' }
        $k = $keyNode.InnerText.Trim()
        $seqNodes = @($sc.SelectNodes('seq'))
        $usesChord = $false
        foreach ($seqNode in $seqNodes) {
            if (Test-ImportChord $seqNode.InnerText) { $usesChord = $true }
        }
        if ($usesChord -and ($k -ine $script:ActionKey)) {
            throw ("快捷键 {0} 已被其他动作占用：{1}。请先在 Audacity 的快捷键设置里改掉或清空那一项，再重新安装；未改动任何文件或设置。" -f $script:Seq, $k)
        }
        if ($k -ieq $script:ActionKey) {
            if ($ownOk) { throw '检测到重复的 LRC 快捷键条目，请在 Audacity 中合并后再安装。' }
            if (-not $usesChord) {
                $shown = ($seqNodes | ForEach-Object { $_.InnerText.Trim() }) -join ', '
                if (-not $shown) { $shown = '（空）' }
                throw ("扩展的导入动作已绑定到其它快捷键「{0}」，与拖放自动触发所需的 {1} 冲突。请先在 Audacity 的快捷键设置里改回 {1} 或删除旧绑定，再重新安装；未改动任何文件或设置。" -f $shown, $script:Seq)
            }
            $ownOk = $true
        }
    }
    if ($ownOk) {
        return @{ NeedsChange = $false; Text = $text; Encoding = [string]$Info.Encoding }
    }

    $nl = "`r`n"
    if ($text.Contains("`r`n")) { $nl = "`r`n" } elseif ($text.Contains("`n")) { $nl = "`n" } elseif ($text.Contains("`r")) { $nl = "`r" }
    $closeMatch = [regex]::Match($text, '</\s*Shortcuts\s*>\s*$')
    if ($closeMatch.Success) {
        # 尽量做最小文本插入，保留原有全部内容与排版
        $block = New-ShortcutBlock -Newline $nl
        $idx = $closeMatch.Index
        $before = $text.Substring(0, $idx)
        if ($before.Length -gt 0 -and (-not $before.EndsWith("`n")) -and (-not $before.EndsWith("`r"))) { $block = $nl + $block }
        $newText = $before + $block + $text.Substring($idx)
    } else {
        # 例如自闭合的 <Shortcuts />：用 DOM 追加，保证 XML 合法
        $newSc = $doc.CreateElement('SC')
        $keyEl = $doc.CreateElement('key'); $keyEl.InnerText = $script:ActionKey; [void]$newSc.AppendChild($keyEl)
        $seqEl = $doc.CreateElement('seq'); $seqEl.InnerText = $script:Seq; [void]$newSc.AppendChild($seqEl)
        $arEl = $doc.CreateElement('autorepeat'); $arEl.InnerText = '0'; [void]$newSc.AppendChild($arEl)
        [void]$rootEl.AppendChild($newSc)
        $newText = $doc.OuterXml
    }
    try { [void](ConvertTo-SafeXmlDocument -XmlText $newText) }
    catch { throw ("合并后的 shortcuts.xml 未通过校验，未改动任何文件或设置：{0}" -f $_.Exception.Message) }
    return @{ NeedsChange = $true; Text = $newText; Encoding = [string]$Info.Encoding }
}

# ===========================================================================
#  用户级环境变量 AUDACITY_MODULES_PATH（只动 HKCU\Environment）
# ===========================================================================

function Get-UserEnvState {
    $result = @{ Exists = $false; RawValue = $null; Kind = 'None' }
    if ($script:IsTest) {
        if ([IO.File]::Exists($script:EnvFile)) {
            $result.Exists = $true
            $result.RawValue = [IO.File]::ReadAllText($script:EnvFile)
            $result.Kind = 'String'
        }
        return $result
    }
    $key = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey('Environment', $false)
    if ($null -eq $key) { return $result }
    try {
        $actual = $null
        foreach ($n in $key.GetValueNames()) { if ($n -ieq 'AUDACITY_MODULES_PATH') { $actual = $n } }
        if ($null -ne $actual) {
            $kind = $key.GetValueKind($actual)
            if (($kind -ne [Microsoft.Win32.RegistryValueKind]::String) -and ($kind -ne [Microsoft.Win32.RegistryValueKind]::ExpandString)) {
                throw ("用户级 AUDACITY_MODULES_PATH 的注册表类型是 {0}，不是字符串，无法安全合并；未改动任何文件或设置。" -f $kind)
            }
            $raw = $key.GetValue($actual, $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
            if ($null -ne $raw) {
                $result.Exists = $true
                $result.RawValue = [string]$raw
                $result.Kind = [string]$kind
            }
        }
    } finally { $key.Close() }
    return $result
}

function ConvertTo-NormalizedPathKey {
    param([string]$Value)
    $v = $Value.Trim().Trim('"').Trim()
    $v = $v.Replace('/', '\')
    while ($v.Length -gt 3 -and $v.EndsWith('\')) { $v = $v.Substring(0, $v.Length - 1) }
    return $v.ToLowerInvariant()
}

function Merge-UserModulePath {
    param([string]$Existing, [string]$Directory)
    $dirKey = ConvertTo-NormalizedPathKey -Value $Directory
    $seen = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    $entries = New-Object System.Collections.ArrayList
    if ($Existing) {
        foreach ($part in $Existing.Split(';')) {
            $t = $part.Trim()
            if (-not $t) { continue }
            $key = ConvertTo-NormalizedPathKey -Value $t
            if ($key -eq $dirKey) { $t = $Directory }
            if ($seen.Add($key)) { [void]$entries.Add($t) }
        }
    }
    if (-not $seen.Contains($dirKey)) { [void]$entries.Add($Directory) }
    return ($entries -join ';')
}

function Set-UserEnvRaw {
    param([string]$Value, [string]$KindName)
    if ($script:IsTest) {
        if ($KindName -eq 'None') { [IO.File]::Delete($script:EnvFile) }
        else { [IO.File]::WriteAllText($script:EnvFile, $Value, [Text.UTF8Encoding]::new($false)) }
        return
    }
    $key = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey('Environment', $true)
    if ($null -eq $key) { throw '无法以写入方式打开 HKCU\Environment。' }
    try {
        if ($KindName -eq 'None' -or $null -eq $Value) {
            $key.DeleteValue('AUDACITY_MODULES_PATH', $false)
        } else {
            $kind = [Microsoft.Win32.RegistryValueKind]$KindName
            $key.SetValue('AUDACITY_MODULES_PATH', $Value, $kind)
        }
    } finally { $key.Close() }
}

function Send-EnvChanged {
    if ($script:IsTest) { return }
    if (-not ('LrcInstall.EnvBroadcast' -as [type])) {
        Add-Type -Namespace LrcInstall -Name EnvBroadcast -MemberDefinition @'
[DllImport("user32.dll", CharSet = CharSet.Unicode, ExactSpelling = true, SetLastError = true)]
public static extern IntPtr SendMessageTimeoutW(IntPtr hWnd, uint Msg, IntPtr wParam, string lParam, uint fuFlags, uint uTimeout, out IntPtr lpdwResult);
'@
    }
    $result = [IntPtr]::Zero
    $notified = [LrcInstall.EnvBroadcast]::SendMessageTimeoutW([IntPtr]0xffff, 0x001A, [IntPtr]::Zero, 'Environment', [uint32]2, [uint32]1500, [ref]$result)
    if ($notified -eq [IntPtr]::Zero) { throw '通知超时，可使用包内的 tools\Start-AudacityLrc.ps1。' }
}

# ===========================================================================
#  文件写入（先写同目录临时文件，再替换；写完读回校验）
# ===========================================================================

function Ensure-Dir {
    param([string]$Path)
    if (Test-Path -LiteralPath $Path -PathType Container) { return }
    if (Test-Path -LiteralPath $Path) { throw ("路径已存在但不是目录：{0}" -f $Path) }
    $parent = Split-Path -Parent $Path
    if ($parent -and ($parent -ne $Path) -and (-not (Test-Path -LiteralPath $parent -PathType Container))) { Ensure-Dir $parent }
    [void][IO.Directory]::CreateDirectory($Path)
    [void]$script:CreatedDirs.Add($Path)
}

function Get-PayloadHash {
    param([string]$Path)
    $algorithm = [Security.Cryptography.SHA256]::Create()
    $stream = [IO.File]::OpenRead($Path)
    try { return [BitConverter]::ToString($algorithm.ComputeHash($stream)).Replace('-', '') }
    finally { $stream.Dispose(); $algorithm.Dispose() }
}

function Copy-FileVerified {
    param([string]$Source, [string]$Target)
    $dir = Split-Path -Parent $Target
    $tmp = Join-Path $dir ('.lrc-install-' + [guid]::NewGuid().ToString('N') + '.tmp')
    try {
        [System.IO.File]::Copy($Source, $tmp, $true)
        if (Test-Path -LiteralPath $Target -PathType Leaf) { [System.IO.File]::Replace($tmp, $Target, [NullString]::Value) }
        else { [System.IO.File]::Move($tmp, $Target) }
    } finally {
        if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue }
    }
    $h1 = Get-PayloadHash $Source
    $h2 = Get-PayloadHash $Target
    if ($h1 -ne $h2) { throw ("写入后校验失败：{0}" -f $Target) }
}

function Write-TextVerified {
    param([string]$Path, [string]$Text, [string]$EncodingTag)
    $dir = Split-Path -Parent $Path
    $tmp = Join-Path $dir ('.lrc-install-' + [guid]::NewGuid().ToString('N') + '.tmp')
    $enc = Get-TextEncodingObject -Tag $EncodingTag
    try {
        [System.IO.File]::WriteAllText($tmp, $Text, $enc)
        if (Test-Path -LiteralPath $Path -PathType Leaf) { [System.IO.File]::Replace($tmp, $Path, [NullString]::Value) }
        else { [System.IO.File]::Move($tmp, $Path) }
    } finally {
        if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue }
    }
    $check = Read-TextFileExact -Path $Path
    if (($check.Encoding -ne $EncodingTag) -or ($check.Text -cne $Text)) { throw ("写入后校验失败：{0}" -f $Path) }
}

# ===========================================================================
#  回滚
# ===========================================================================

function Undo-Apply {
    $errors = @()
    if ($null -ne $script:UndoEnv) {
        try {
            $u = $script:UndoEnv
            $kindName = [string]$u.Kind
            $val = $null
            if ($u.Existed) { $val = [string]$u.RawValue }
            Set-UserEnvRaw -Value $val -KindName $kindName
            try { Send-EnvChanged } catch { }
        } catch { $errors += ("恢复用户级 AUDACITY_MODULES_PATH 失败：{0}" -f $_.Exception.Message) }
        $script:UndoEnv = $null
    }
    for ($i = $script:UndoFiles.Count - 1; $i -ge 0; $i--) {
        $u = $script:UndoFiles[$i]
        try {
            if ($u.Existed) {
                if ($u.Backup -and (Test-Path -LiteralPath $u.Backup -PathType Leaf)) {
                    [System.IO.File]::Copy($u.Backup, $u.Target, $true)
                } else { $errors += ("备份缺失，无法恢复：{0}" -f $u.Target) }
            } else {
                if (Test-Path -LiteralPath $u.Target -PathType Leaf) { Remove-Item -LiteralPath $u.Target -Force }
            }
        } catch { $errors += ("恢复 {0} 失败：{1}" -f $u.Target, $_.Exception.Message) }
    }
    $script:UndoFiles.Clear()
    for ($i = $script:CreatedDirs.Count - 1; $i -ge 0; $i--) {
        $d = $script:CreatedDirs[$i]
        try {
            if ((Test-Path -LiteralPath $d -PathType Container) -and (-not (Get-ChildItem -LiteralPath $d -Force | Select-Object -First 1))) {
                [IO.Directory]::Delete($d, $false)
            }
        } catch { }
    }
    $script:CreatedDirs.Clear()
    return $errors
}

# ===========================================================================
#  安装主流程
# ===========================================================================

function Assert-AudacityClosed {
    if ($script:IsTest) {
        $busy = Test-Path -LiteralPath (Join-Path $TestRoot 'Audacity4.running')
    } else {
        $busy = [Diagnostics.Process]::GetProcessesByName('Audacity4').Length -gt 0
    }
    if ($busy) { throw 'Audacity4 正在运行。请先保存工程并完全退出 Audacity，再双击 Install.cmd。' }
}

function Assert-DirectPath {
    param([string]$Path)
    while ($Path) {
        if ((Test-Path -LiteralPath $Path) -and
            ([IO.File]::GetAttributes($Path) -band [IO.FileAttributes]::ReparsePoint)) {
            throw "检测到目录重定向或链接，请先确认路径：$Path"
        }
        $Path = [IO.Path]::GetDirectoryName($Path)
    }
}

function Assert-InstallerPayload {
    param($Sources)
    $list = Join-Path $script:Root 'SHA256SUMS.txt'
    if (-not [IO.File]::Exists($list)) { throw '缺少 SHA256SUMS.txt。请完整解压发行版的安装 ZIP。' }
    $hashes = @{}
    foreach ($line in [IO.File]::ReadAllLines($list)) {
        if ($line -notmatch '^([0-9a-f]{64})  (.+)$') { throw 'SHA256SUMS.txt 格式不正确。' }
        $rel = $Matches[2].Replace('/', '\')
        if (-not $Sources.Contains($rel) -or $hashes.ContainsKey($rel)) { throw '文件清单与安装包不符。' }
        $hashes[$rel] = $Matches[1]
    }
    foreach ($rel in $Sources.Keys) {
        $actual = Get-PayloadHash $Sources[$rel]
        if ($hashes[$rel] -ne $actual) { throw "安装包校验失败：$rel。请重新下载完整的安装包。" }
    }
    $metadata = [IO.File]::ReadAllText($Sources['manifest.json']) | ConvertFrom-Json
    if ($metadata.uri -cne 'musescore://extensions/lrc-lyrics-import' -or
        $metadata.actions.code -cnotcontains 'import-lrc') { throw '安装包的扩展标识或动作不正确。' }
}

function Invoke-Install {
    Write-Host '=== LRC 歌词导入 · Audacity 4.0.2 一键安装（仅当前用户）==='
    if (-not $script:Root) { throw '无法确定脚本所在目录；请直接双击 Install.cmd 或运行 Install.ps1。' }

    # ---- 0) Audacity4 必须已完全退出 ----
    Assert-AudacityClosed

    # ---- 1) 源文件与目标 ----
    $sources = [ordered]@{
        'manifest.json' = (Join-Path $script:Root 'manifest.json')
        'main.js' = (Join-Path $script:Root 'main.js')
        'lrc.js' = (Join-Path $script:Root 'lrc.js')
        'platform\windows\x86_64\lrc_import.dll' = (Join-Path $script:Root 'platform\windows\x86_64\lrc_import.dll')
    }
    $targets = [ordered]@{
        'manifest.json' = (Join-Path $script:ExtDir 'manifest.json')
        'main.js' = (Join-Path $script:ExtDir 'main.js')
        'lrc.js' = (Join-Path $script:ExtDir 'lrc.js')
        'platform\windows\x86_64\lrc_import.dll' = (Join-Path $script:ModuleDir 'lrc_import.dll')
    }
    foreach ($rel in $sources.Keys) {
        $p = $sources[$rel]
        if (-not (Test-Path -LiteralPath $p -PathType Leaf)) {
            throw ("缺少源文件：{0}。请先把离线扩展包完整解压，再从解压出的目录双击 Install.cmd（本脚本需与 manifest.json、main.js、lrc.js、platform\windows\x86_64\lrc_import.dll 同级）。未改动任何文件或设置。" -f $p)
        }
        if ((Get-Item -LiteralPath $p).Length -le 0) { throw ("源文件为空：{0}。未改动任何文件或设置。" -f $p) }
    }
    Assert-InstallerPayload $sources
    $backupRoot = Join-Path $script:AudacityData 'lrc-lyrics-import-backup'
    foreach ($path in @($targets.Values) + @($script:IniPath, $script:ShortcutsPath, $backupRoot)) {
        Assert-DirectPath $path
    }
    if ($script:ModuleDir.Contains(';')) { throw '模块目录路径不能含有分号。' }
    if (Test-Path -LiteralPath $script:ModuleDir -PathType Container) {
        $others = @(Get-ChildItem -LiteralPath $script:ModuleDir -Force -File -Filter '*.dll' |
            Where-Object { $_.Name -ine 'lrc_import.dll' })
        if ($others.Count) { throw '扩展模块目录含有其它 DLL，请先检查并移走这些文件。' }
    }
    $tgtDll = $targets['platform\windows\x86_64\lrc_import.dll']
    $srcDll = $sources['platform\windows\x86_64\lrc_import.dll']

    $copyList = New-Object System.Collections.ArrayList
    foreach ($rel in $sources.Keys) {
        $src = $sources[$rel]
        $tgt = $targets[$rel]
        if (Test-Path -LiteralPath $tgt) {
            if (-not (Test-Path -LiteralPath $tgt -PathType Leaf)) { throw ("目标路径已存在但不是普通文件：{0}。未改动任何文件或设置。" -f $tgt) }
        }
        $need = $true
        if (Test-Path -LiteralPath $tgt -PathType Leaf) {
            $hs = Get-PayloadHash $src
            $ht = Get-PayloadHash $tgt
            $need = ($hs -ne $ht)
        }
        if ($need) { [void]$copyList.Add(@{ Rel = $rel; Source = $src; Target = $tgt; Backup = $null }) }
    }
    $dllWillCopy = $false
    foreach ($c in $copyList) { if ($c.Rel.EndsWith('.dll')) { $dllWillCopy = $true } }

    if ($dllWillCopy -or (-not (Test-Path -LiteralPath $tgtDll -PathType Leaf))) {
        $finalDllTime = (Get-Item -LiteralPath $srcDll).LastWriteTime
    } else {
        $finalDllTime = (Get-Item -LiteralPath $tgtDll).LastWriteTime
    }
    $stamp = $finalDllTime.ToString('yyyy-MM-ddTHH:mm:ss', $script:Inv)
    $escapedDll = $tgtDll.Replace('\', '\\')

    # ---- 2) Audacity4.ini ----
    $iniExists = Test-Path -LiteralPath $script:IniPath -PathType Leaf
    if ((Test-Path -LiteralPath $script:IniPath) -and (-not $iniExists)) { throw ("配置路径已存在但不是普通文件：{0}。未改动任何文件或设置。" -f $script:IniPath) }
    $iniInfo = $null
    $iniEncoding = 'utf8'
    if ($iniExists) {
        $iniInfo = Read-TextFileExact -Path $script:IniPath
        $iniEncoding = [string]$iniInfo.Encoding
    }
    $iniPairs = @(
        @{ Section = 'Module';         Key = $script:ModuleName; Value = '1' },
        @{ Section = 'ModuleDateTime'; Key = $script:ModuleName; Value = $stamp },
        @{ Section = 'ModulePath';     Key = $script:ModuleName; Value = $escapedDll }
    )
    $iniNeedsChange = $true
    if ($iniExists) {
        if ($iniInfo.Text.Contains([char]0)) { throw '无法识别 Audacity4.ini 的编码。' }
        foreach ($section in @('Module','ModuleDateTime','ModulePath')) {
            $pattern = '(?im)^\s*\[' + $section + '\]\s*$'
            if ([regex]::Matches($iniInfo.Text, $pattern).Count -gt 1) {
                throw "Audacity4.ini 包含重复的 [$section] 节，请先确认设置。"
            }
        }
        $vMod = @(Get-IniValues -Text $iniInfo.Text -Section 'Module' -Key $script:ModuleName)
        $vTime = @(Get-IniValues -Text $iniInfo.Text -Section 'ModuleDateTime' -Key $script:ModuleName)
        $vPath = @(Get-IniValues -Text $iniInfo.Text -Section 'ModulePath' -Key $script:ModuleName)
        if ($vMod -contains '3' -and -not $dllWillCopy) {
            throw 'Audacity 曾经加载这个 DLL 失败。请确认安装包、程序版本和模块状态后再安装。'
        }
        $modOk = ($vMod.Count -gt 0)
        foreach ($v in $vMod) { if ($v -cne '1') { $modOk = $false } }
        $timeOk = ($vTime.Count -gt 0)
        foreach ($v in $vTime) { if ($v -cne $stamp) { $timeOk = $false } }
        $pathOk = ($vPath.Count -gt 0)
        foreach ($v in $vPath) { if ($v -ine $escapedDll) { $pathOk = $false } }
        $iniNeedsChange = -not ($modOk -and $timeOk -and $pathOk)
    }
    $newIniText = $null
    if ($iniNeedsChange) {
        if ($iniExists) { $newIniText = Set-IniTextValues -Text $iniInfo.Text -Pairs $iniPairs }
        else { $newIniText = New-IniText -Pairs $iniPairs }
    }

    # ---- 3) shortcuts.xml ----
    $scExists = Test-Path -LiteralPath $script:ShortcutsPath -PathType Leaf
    if ((Test-Path -LiteralPath $script:ShortcutsPath) -and (-not $scExists)) { throw ("快捷键路径已存在但不是普通文件：{0}。未改动任何文件或设置。" -f $script:ShortcutsPath) }
    $scInfo = $null
    if ($scExists) { $scInfo = Read-TextFileExact -Path $script:ShortcutsPath }
    $scPlan = Get-ShortcutPlan -Exists $scExists -Info $scInfo
    $scNeedsChange = [bool]$scPlan.NeedsChange

    # ---- 4) 用户级 AUDACITY_MODULES_PATH ----
    $regEnv = Get-UserEnvState
    $existingRaw = ''
    if ($regEnv.Exists) { $existingRaw = [string]$regEnv.RawValue }
    if (-not $script:IsTest -and -not $regEnv.Exists) {
        # 首次定义同名用户变量会遮住系统级的目录。保留当前系统目录，不写入系统配置。
        $existingRaw = [Environment]::GetEnvironmentVariable('AUDACITY_MODULES_PATH', 'Machine')
    }
    $newEnvValue = Merge-UserModulePath -Existing $existingRaw -Directory $script:ModuleDir
    $envNeedsChange = (-not $regEnv.Exists) -or ($existingRaw -cne $newEnvValue)

    if (($copyList.Count -eq 0) -and (-not $iniNeedsChange) -and (-not $scNeedsChange) -and (-not $envNeedsChange)) {
        Write-Host ''
        Write-Host '[已是最新] 扩展文件、用户级 AUDACITY_MODULES_PATH、Audacity4.ini 与 shortcuts.xml 都已正确，无需修改。'
        return
    }

    # ---- 5) 备份（在任何修改之前） ----
    Assert-AudacityClosed
    $script:ApplyStarted = $true
    Ensure-Dir $backupRoot
    $baseName = (Get-Date).ToString('yyyyMMdd-HHmmss')
    $bk = Join-Path $backupRoot $baseName
    $n = 1
    while (Test-Path -LiteralPath $bk) { $n++; $bk = Join-Path $backupRoot ($baseName + '-' + $n) }
    Ensure-Dir $bk
    $script:BackupDir = $bk

    foreach ($c in $copyList) {
        if (Test-Path -LiteralPath $c.Target -PathType Leaf) {
            $bp = Join-Path $bk $c.Rel
            Ensure-Dir (Split-Path -Parent $bp)
            Copy-Item -LiteralPath $c.Target -Destination $bp -Force
            if (-not (Test-Path -LiteralPath $bp -PathType Leaf)) { throw ("备份失败：{0}" -f $c.Target) }
            $c.Backup = $bp
        }
    }
    $iniBackup = $null
    if ($iniNeedsChange -and $iniExists) {
        $iniBackup = Join-Path $bk 'Audacity4.ini'
        Copy-Item -LiteralPath $script:IniPath -Destination $iniBackup -Force
        if (-not (Test-Path -LiteralPath $iniBackup -PathType Leaf)) { throw ("备份失败：{0}" -f $script:IniPath) }
    }
    $scBackup = $null
    if ($scNeedsChange -and $scExists) {
        $scBackup = Join-Path $bk 'shortcuts.xml'
        Copy-Item -LiteralPath $script:ShortcutsPath -Destination $scBackup -Force
        if (-not (Test-Path -LiteralPath $scBackup -PathType Leaf)) { throw ("备份失败：{0}" -f $script:ShortcutsPath) }
    }
    if ($envNeedsChange) {
        $envBk = [ordered]@{
            name = 'AUDACITY_MODULES_PATH'
            scope = 'User'
            existed = [bool]$regEnv.Exists
            kind = $(if ($regEnv.Exists) { [string]$regEnv.Kind } else { 'None' })
            value = $(if ($regEnv.Exists) { [string]$regEnv.RawValue } else { $null })
        }
        [System.IO.File]::WriteAllText((Join-Path $bk 'env-AUDACITY_MODULES_PATH.json'), ($envBk | ConvertTo-Json -Depth 4), (New-Object System.Text.UTF8Encoding($false)))
    }

    # ---- 6) 应用（每一步先把撤销记录放进列表，失败由外层 Undo-Apply 回滚） ----
    foreach ($c in $copyList) {
        $existed = Test-Path -LiteralPath $c.Target -PathType Leaf
        $bp = $null
        if ($existed) { $bp = $c.Backup }
        [void]$script:UndoFiles.Add(@{ Target = $c.Target; Existed = [bool]$existed; Backup = $bp })
        Ensure-Dir (Split-Path -Parent $c.Target)
        Copy-FileVerified -Source $c.Source -Target $c.Target
    }

    if ($iniNeedsChange) {
        $actualStamp = (Get-Item -LiteralPath $tgtDll).LastWriteTime.ToString('yyyy-MM-ddTHH:mm:ss', $script:Inv)
        if ($actualStamp -cne $stamp) {
            # 以真正落盘 DLL 的本地修改秒为准（正常情况与预测相同）
            $stamp = $actualStamp
            $iniPairs = @(
                @{ Section = 'Module';         Key = $script:ModuleName; Value = '1' },
                @{ Section = 'ModuleDateTime'; Key = $script:ModuleName; Value = $stamp },
                @{ Section = 'ModulePath';     Key = $script:ModuleName; Value = $escapedDll }
            )
            if ($iniExists) { $newIniText = Set-IniTextValues -Text $iniInfo.Text -Pairs $iniPairs }
            else { $newIniText = New-IniText -Pairs $iniPairs }
        }
        [void]$script:UndoFiles.Add(@{ Target = $script:IniPath; Existed = [bool]$iniExists; Backup = $iniBackup })
        Ensure-Dir (Split-Path -Parent $script:IniPath)
        Write-TextVerified -Path $script:IniPath -Text $newIniText -EncodingTag $iniEncoding
    }

    if ($scNeedsChange) {
        [void]$script:UndoFiles.Add(@{ Target = $script:ShortcutsPath; Existed = [bool]$scExists; Backup = $scBackup })
        Ensure-Dir (Split-Path -Parent $script:ShortcutsPath)
        Write-TextVerified -Path $script:ShortcutsPath -Text ([string]$scPlan.Text) -EncodingTag ([string]$scPlan.Encoding)
    }

    if ($envNeedsChange) {
        $script:UndoEnv = @{ Existed = [bool]$regEnv.Exists; RawValue = $regEnv.RawValue; Kind = [string]$regEnv.Kind }
        $newKind = 'String'
        if ($regEnv.Exists) { $newKind = [string]$regEnv.Kind }
        Set-UserEnvRaw -Value $newEnvValue -KindName $newKind
        $readBack = Get-UserEnvState
        if ((-not $readBack.Exists) -or ([string]$readBack.RawValue -cne $newEnvValue)) {
            throw '用户级 AUDACITY_MODULES_PATH 写入后校验失败。'
        }
        try { Send-EnvChanged }
        catch { Write-Host ('[提示] 环境变量已写入，但通知其它程序刷新环境失败（新开的 Audacity 若仍读不到，请重新登录 Windows 后再启动）：' + $_.Exception.Message) }
    }

    if ($script:IsTest -and (Test-Path -LiteralPath (Join-Path $TestRoot 'fail-after-config'))) {
        throw '测试故障：配置已写入，检查回滚。'
    }
    Assert-InstallerPayload $targets
    # ---- 7) 成功 ----
    $script:UndoFiles.Clear()
    $script:UndoEnv = $null
    $script:CreatedDirs.Clear()

    Write-Host ''
    if ($copyList.Count -gt 0) {
        Write-Host ("[完成] 已复制/更新 {0} 个扩展文件 → {1}" -f $copyList.Count, $script:ExtDir)
        foreach ($c in $copyList) { Write-Host ("         {0}" -f $c.Rel) }
    } else {
        Write-Host '[完成] 扩展文件已是最新，无需复制。'
    }
    if ($envNeedsChange) {
        Write-Host ("[完成] 用户级 AUDACITY_MODULES_PATH = {0}" -f $newEnvValue)
    } else {
        Write-Host '[完成] 用户级 AUDACITY_MODULES_PATH 已包含本扩展模块目录，无需修改。'
    }
    if ($iniNeedsChange) {
        Write-Host ("[完成] 已更新 {0}：lrc_import=1，ModuleDateTime={1}，ModulePath={2}" -f $script:IniPath, $stamp, $escapedDll)
    } else {
        Write-Host ("[完成] {0} 中模块启用项/修改时间/路径都已是正确值，无需修改。" -f $script:IniPath)
    }
    if ($scNeedsChange) {
        Write-Host ("[完成] 已合并快捷键绑定 {0} → {1}" -f $script:Seq, $script:ShortcutsPath)
    } else {
        Write-Host ("[完成] {0} 已包含 {1} 的导入绑定，无需修改。" -f $script:ShortcutsPath, $script:Seq)
    }
    Write-Host ("[备份] 修改前的文件在：{0}" -f $bk)
    Write-Host ''
    Write-Host '[完成] 安装结束。请重新启动 Audacity 4.0.2（必要时可运行 tools\Start-AudacityLrc.ps1），打开工程后直接把 .lrc 拖进窗口试试。'
}

$lock = [Threading.Mutex]::new($false, 'Local\Audacity4.LrcLyricsImport.Install')
$held = $false
try {
    try { $held = $lock.WaitOne(0) } catch [Threading.AbandonedMutexException] { $held = $true }
    if (-not $held) { throw '另一个安装进程正在运行，请等待它结束。' }
    Invoke-Install
} catch {
    Write-Host ''
    Write-Host ('[错误] ' + $_.Exception.Message) -ForegroundColor Red
    if ($script:ApplyStarted) {
        $undoErrors = @(Undo-Apply)
        if ($undoErrors.Count -eq 0) {
            Write-Host '[回滚] 本次已做的改动已全部恢复到运行前的状态。' -ForegroundColor Yellow
            if ($script:BackupDir) { Write-Host ("        备份目录：{0}" -f $script:BackupDir) }
        } else {
            Write-Host '[严重] 回滚时也遇到问题，请用备份目录手动恢复：' -ForegroundColor Red
            foreach ($u in $undoErrors) { Write-Host ('  - ' + $u) }
            if ($script:BackupDir) { Write-Host ("  备份目录：{0}" -f $script:BackupDir) }
        }
    } else {
        Write-Host '未改动任何文件或设置。'
    }
    $script:ExitCode = 1
} finally {
    if ($held) { $lock.ReleaseMutex() }
    $lock.Dispose()
}
exit $script:ExitCode
