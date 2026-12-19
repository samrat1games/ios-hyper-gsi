# tools/ios-hyper/windows/ios-hyper.ps1: the whole guide (sections 0 to 7) from Windows, one question at a time: check this
# PC and the phone, install the build's tools in Ubuntu (WSL 2), copy the phone's files, get iOS from Apple, build, and put
# it on the phone.
#
#   ios-hyper.cmd              the whole way; what is already done is skipped, so it can be stopped and started again
#   ios-hyper.cmd -CheckOnly   only the checks: changes nothing on the PC or the phone
#   ios-hyper.cmd -BuildOnly   stops after the build: writes nothing to the phone
#   -Yes                       no questions for the PC's part (the phone's part always asks)
#   -Distro NAME               the WSL distribution (default: the default one)
#   -Folder PATH               the folder in Ubuntu (default: ~/ios-hyper)
#   -Language en|zh            default: Windows' own
#
# The phone is written to only in Install-Phone, by phone.sh and tools/ios-hyper/phone/'s scripts, after a question each.
# Windows PowerShell 5.1; this file is UTF-8 WITH a byte-order mark (5.1 needs it for the Chinese texts).
param([switch]$CheckOnly, [switch]$BuildOnly, [switch]$Yes, [string]$Distro = '', [string]$Folder = '~/ios-hyper', [string]$Language = '')
$ErrorActionPreference = 'Stop'
$env:WSL_UTF8 = '1'
$script:Chinese = if ($Language) { $Language -like 'zh*' } else { (Get-UICulture).Name -like 'zh*' }

$Repository = 'https://github.com/melvincarroz/ios-hyper.git'
$Guide = 'https://github.com/melvincarroz/ios-hyper/blob/main/Documentation/ios-hyper-guide.md'
$Issues = 'https://github.com/melvincarroz/ios-hyper/issues'
$Ubuntu = 'Ubuntu-26.04'
$PlatformTools = 'https://dl.google.com/android/repository/platform-tools-latest-windows.zip'
$Ios = @{
    Name   = 'iPhone12,1_27.0_24A437_Restore.ipsw'
    Url    = 'https://updates.cdn-apple.com/2026FallFCS/d47bac10-cddf-4f79-a014-411e2fea1fdb/iPhone12,1_27.0_24A437_Restore.ipsw'
    Sha256 = 'e6975490354ada847d76141b15b6e397828f737266f47cc04f7da57fe3ee904f'
    Bytes  = 10706997265
}
$script:Problems = @()

function T([string]$english, [string]$chinese) { if ($script:Chinese) { return $chinese } else { return $english } }
function Write-Title([string]$text) { Write-Host ''; Write-Host "== $text" -ForegroundColor Cyan }
function Write-Good([string]$text) { Write-Host '  [ok]   ' -ForegroundColor Green -NoNewline; Write-Host $text }
function Write-Note([string]$text) { Write-Host '  [note] ' -ForegroundColor Yellow -NoNewline; Write-Host $text }
function Write-Line([string]$text) { Write-Host "  $text" }
function Write-Bad([string]$text, [string]$fix) {
    Write-Host '  [stop] ' -ForegroundColor Red -NoNewline; Write-Host $text
    if ($fix) { Write-Host "         $fix" }
    $script:Problems += $text
}
function Read-Yes([string]$question, [switch]$Phone) {
    if ($Yes -and -not $Phone) { Write-Host "$question [y/n]: y"; return $true }
    return (Read-Host "$question [y/n]").Trim() -match '^(y|yes|是)$'
}

# a command of the PC: its output lines; $script:Code = its exit code (never stops the script by itself)
function Invoke-Quiet([string]$program, [string[]]$arguments) {
    $old = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
    try { $lines = @(& $program @arguments 2>$null | ForEach-Object { "$_".TrimEnd("`r") }); $script:Code = $LASTEXITCODE }
    finally { $ErrorActionPreference = $old }
    return ,$lines
}

# a bash script in Ubuntu, given as text (so that no quoting goes through two shells). -Show: on the screen, with the keyboard
function Invoke-Ubuntu([string]$text, [switch]$Show) {
    $file = Join-Path $env:TEMP ('ios-hyper-' + [guid]::NewGuid().ToString('N') + '.sh')
    [IO.File]::WriteAllText($file, $text.Replace("`r", '') + "`n", (New-Object Text.UTF8Encoding($false)))
    $to = @(); if ($script:Distro) { $to = @('-d', $script:Distro) }
    try {
        $inside = (Invoke-Quiet 'wsl.exe' ($to + @('--', 'wslpath', '-a', $file.Replace('\', '/'))))[0]
        if ($Show) {
            & wsl.exe @to -- bash $inside | Out-Host
            $script:Code = $LASTEXITCODE
            return
        }
        return ,(Invoke-Quiet 'wsl.exe' ($to + @('--', 'bash', $inside)))
    } finally { Remove-Item $file -Force -ErrorAction SilentlyContinue }
}

function Get-FreeGB([string]$root) { return [math]::Floor((New-Object IO.DriveInfo($root)).AvailableFreeSpace / 1GB) }

# ---- this PC
function Install-Ubuntu {
    if ($CheckOnly) { return }
    if (-not (Read-Yes (T "Install Ubuntu (WSL 2, from Microsoft) now? Windows asks for permission." "现在安装 Ubuntu（微软的 WSL 2）吗？Windows 会请求管理员权限。"))) { return }
    try { Start-Process wsl.exe -ArgumentList "--install -d $Ubuntu" -Verb RunAs -Wait } catch { Write-Note $_.Exception.Message; return }
    Write-Note (T "Restart the PC if Windows asks for it. Then open $Ubuntu once from the Start menu, make the user it asks for, and start this again." "如果 Windows 要求，请重启电脑。然后从开始菜单打开一次 $Ubuntu，按提示创建用户，再重新运行本程序。")
}

function Test-Computer {
    Write-Title (T 'This PC' '这台电脑')
    if (-not [Environment]::Is64BitOperatingSystem -or $env:PROCESSOR_ARCHITECTURE -ne 'AMD64') {
        Write-Bad (T 'This needs a 64-bit Intel or AMD PC.' '需要 64 位 Intel 或 AMD 电脑。') ''
        return
    }
    $memory = [math]::Round((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1GB)
    if ($memory -ge 15) { Write-Good (T "$memory GB of memory" "内存 $memory GB") }
    else { Write-Note (T "$memory GB of memory: 16 GB or more is recommended, the build may be slow or stop" "内存 $memory GB：建议 16 GB 或以上，否则构建可能很慢或中断") }

    $found = @()
    if (Get-Command wsl.exe -ErrorAction SilentlyContinue) {
        $found = @(Get-ChildItem 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Lxss' -ErrorAction SilentlyContinue |
            ForEach-Object { Get-ItemProperty $_.PSPath } | Where-Object { $_.PSObject.Properties['DistributionName'] -and $_.BasePath })
    }
    if (-not $script:Distro -and $found.Count) {
        $id = (Get-ItemProperty 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Lxss').DefaultDistribution
        # (Ubuntu 26.04 by its own name first: the default one may be Docker's or an older Ubuntu)
        $first = @($found | Where-Object { $_.DistributionName -eq $Ubuntu }) + @($found | Where-Object { $_.PSChildName -eq $id }) | Select-Object -First 1
        if ($first) { $script:Distro = $first.DistributionName }
    }
    $mine = $found | Where-Object { $_.DistributionName -eq $script:Distro } | Select-Object -First 1
    if (-not $mine) {
        if ($script:Distro) { Write-Bad (T "There is no '$($script:Distro)' in WSL." "WSL 中没有“$($script:Distro)”。") ''; return }
        Write-Bad (T 'Ubuntu (WSL 2) is not on this PC yet.' '这台电脑还没有 Ubuntu（WSL 2）。') (T "By hand: PowerShell as administrator,  wsl --install -d $Ubuntu" "手动安装：以管理员身份打开 PowerShell，运行  wsl --install -d $Ubuntu")
        Install-Ubuntu
        return
    }
    if ($mine.Version -ne 2) {
        Write-Bad (T "$($mine.DistributionName) runs in WSL 1; WSL 2 is needed." "$($mine.DistributionName) 运行在 WSL 1，需要 WSL 2。") "wsl --set-version $($mine.DistributionName) 2"
        return
    }
    $os = Invoke-Ubuntu '. /etc/os-release; echo "$PRETTY_NAME"; id -u'
    if ($script:Code -ne 0 -or $os.Count -lt 2) { Write-Bad (T "$($mine.DistributionName) does not start." "$($mine.DistributionName) 无法启动。") (T 'Start it once from the Start menu and finish its setup.' '请从开始菜单打开一次并完成设置。'); return }
    Write-Good "$($os[0]), WSL 2 ($($mine.DistributionName))"
    if ($os[1] -eq '0') { Write-Bad (T 'Ubuntu starts as root; the tools need a normal user.' 'Ubuntu 以 root 启动；需要普通用户。') (T 'Make a user in Ubuntu and set it as the default one.' '请在 Ubuntu 中创建一个用户并设为默认用户。') }

    $drive = [IO.Path]::GetPathRoot($mine.BasePath.Replace('\\?\', ''))
    $free = Get-FreeGB $drive
    $have = Invoke-Ubuntu "test -f $script:Folder/build/ios-hyper/ios27/BuildManifest.plist && echo yes"
    if ($free -ge 80) { Write-Good (T "$free GB free on $drive (Ubuntu's drive)" "$drive 可用空间 $free GB（Ubuntu 所在磁盘）") }
    elseif ($have -contains 'yes') { Write-Note (T "$free GB free on $drive; an earlier build is there already, so less is needed" "$drive 可用空间 $free GB；已有之前的构建，所需空间更少") }
    else { Write-Bad (T "Only $free GB free on $drive; the build needs about 80 GB." "$drive 只有 $free GB 可用空间；构建大约需要 80 GB。") (T 'Free some space there and start this again.' '请清理空间后重新运行。') }
}

# ---- the build's tools
function Get-PrepareScript { return [IO.File]::ReadAllText((Join-Path $PSScriptRoot 'prepare.sh')) }
function Test-Tools {
    Write-Title (T "The build's tools in Ubuntu" 'Ubuntu 中的构建工具')
    $lines = Invoke-Ubuntu ("set -- --check`n" + (Get-PrepareScript))
    $script:MissingTools = @($lines | Where-Object { $_ -like 'missing *' })
    foreach ($line in $lines) {
        if ($line -like 'ok *') { Write-Good $line.Substring(3) }
        elseif ($line -like 'missing ubuntu*') { Write-Bad $line.Substring(8) (T "Install it:  wsl --install -d $Ubuntu" "请安装：  wsl --install -d $Ubuntu") }
        elseif ($line -like 'missing *') { Write-Note ((T 'to install: ' '待安装：') + $line.Substring(8)) }
    }
    if (-not $lines.Count) { Write-Bad (T 'The tools could not be checked.' '无法检查工具。') '' }
}

# ---- adb and fastboot: the PC's own, or Google's (asked), kept in this user's folder
function Find-PhoneTools {
    $script:Adb = $null; $script:Fastboot = $null
    $mine = Join-Path $env:LOCALAPPDATA 'ios-hyper\platform-tools'
    foreach ($try in 1, 2) {
        $command = Get-Command adb.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
        foreach ($place in @($(if ($command) { Split-Path $command.Source }), $mine)) {
            if ($place -and (Test-Path (Join-Path $place 'adb.exe')) -and (Test-Path (Join-Path $place 'fastboot.exe'))) {
                $script:Adb = Join-Path $place 'adb.exe'; $script:Fastboot = Join-Path $place 'fastboot.exe'
                return
            }
        }
        if ($try -eq 2 -or $CheckOnly) { return }
        Write-Note (T "adb and fastboot (Google's Android platform-tools) are not on this PC." '这台电脑没有 adb 和 fastboot（Google 的 Android platform-tools）。')
        Write-Line (T "Google's license for them: https://developer.android.com/tools/releases/platform-tools" 'Google 的许可条款：https://developer.android.com/tools/releases/platform-tools')
        if (-not (Read-Yes (T 'Download them from Google (about 8 MB) and accept that license?' '从 Google 下载（约 8 MB）并接受该许可吗？'))) { return }
        $zip = Join-Path $env:TEMP ('platform-tools-' + [guid]::NewGuid().ToString('N') + '.zip')
        $new = "$mine.new"
        try {
            [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
            $bar = $ProgressPreference; $ProgressPreference = 'SilentlyContinue'
            try { Invoke-WebRequest $PlatformTools -OutFile $zip -UseBasicParsing } finally { $ProgressPreference = $bar }
            if (Test-Path $new) { Remove-Item $new -Recurse -Force }
            Expand-Archive $zip $new
            if (Test-Path $mine) { Remove-Item $mine -Recurse -Force }
            Move-Item (Join-Path $new 'platform-tools') $mine
            Remove-Item $new -Recurse -Force
        } catch { Write-Note $_.Exception.Message } finally { Remove-Item $zip -Force -ErrorAction SilentlyContinue }
    }
}

# ---- the phone (only reads)
function Test-Phone {
    Write-Title (T 'The phone' '手机')
    Find-PhoneTools
    if (-not $script:Adb) {
        Write-Bad (T 'adb and fastboot are not on this PC.' '这台电脑没有 adb 和 fastboot。') (T 'Get them from https://developer.android.com/tools/releases/platform-tools , unpack them and add the folder to PATH.' '请从 https://developer.android.com/tools/releases/platform-tools 下载并解压，然后把文件夹加入 PATH。')
        return
    }
    $devices = @((Invoke-Quiet $script:Adb @('devices')) | Where-Object { $_ -match "`t" })
    if ($devices.Count -eq 0) { Write-Bad (T 'No phone found.' '未找到手机。') (T 'Start HyperOS, turn on USB debugging (Developer options), connect the cable and allow this computer on the phone.' '请启动澎湃OS，在开发者选项中打开 USB 调试，连接数据线，并在手机上允许这台电脑。'); return }
    if ($devices.Count -gt 1) { Write-Bad (T 'More than one Android device is connected.' '连接了多台安卓设备。') (T 'Leave only the Xiaomi 17 Pro Max connected.' '请只连接小米 17 Pro Max。'); return }
    if ($devices[0] -match 'unauthorized') { Write-Bad (T 'The phone has not allowed this computer.' '手机尚未允许这台电脑。') (T 'Unlock the phone and accept the USB debugging question.' '请解锁手机并允许 USB 调试。'); return }
    if ($devices[0] -notmatch "`tdevice$") { Write-Bad (T 'The phone is not in HyperOS (or still starting).' '手机不在澎湃OS中（或仍在启动）。') (T 'Start HyperOS, unlock it, and try again.' '请启动澎湃OS，解锁后重试。'); return }

    $answers = Invoke-Quiet $script:Adb @('shell', 'getprop ro.product.device; getprop ro.boot.slot_suffix; getprop ro.mi.os.version.incremental; getprop ro.boot.flash.locked')
    if ($answers[0] -ne 'popsicle') {
        Write-Bad (T "This phone is '$($answers[0])', not a Xiaomi 17 Pro Max (popsicle)." "这台手机是“$($answers[0])”，不是小米 17 Pro Max（popsicle）。") (T 'ios-hyper only works on the Xiaomi 17 Pro Max. Do not go on with another phone.' 'ios-hyper 只支持小米 17 Pro Max，请不要在其他手机上继续。')
        return
    }
    Write-Good (T "Xiaomi 17 Pro Max, HyperOS $($answers[2])" "小米 17 Pro Max，澎湃OS $($answers[2])")
    $root = Invoke-Quiet $script:Adb @('shell', 'su -c id -u')
    if ($root -contains '0') { Write-Good (T 'root works (so the bootloader is unlocked)' 'root 正常（说明 bootloader 已解锁）') }
    elseif ($answers[3] -eq '1') { Write-Bad (T 'No root, and the phone says its bootloader is locked.' '没有 root，并且手机显示 bootloader 已锁定。') (T "Unlock the bootloader (Xiaomi's own way; it erases the phone), then root it with KernelSU." '请先按小米官方方式解锁 bootloader（会清除手机数据），再用 KernelSU 获取 root。'); return }
    else { Write-Bad (T 'No root for the computer.' '电脑没有 root 权限。') (T 'In KernelSU (or Magisk), allow root for "Shell", then try again.' '请在 KernelSU（或 Magisk）中允许“Shell”使用 root，然后重试。'); return }
    $script:SlotA = $answers[1] -eq '_a'
    if ($script:SlotA) { Write-Good (T 'HyperOS runs from slot a' '澎湃OS 从 a 槽运行') }
    else { Write-Note (T "HyperOS runs from slot $($answers[1].TrimStart('_')), not a. You can build, but not install until HyperOS is back on slot a (guide, section 0)." "澎湃OS 从 $($answers[1].TrimStart('_')) 槽运行，不是 a 槽。可以构建，但在回到 a 槽之前无法安装（见指南第 0 节）。") }
    $space = (Invoke-Quiet $script:Adb @('shell', 'df -k /data | tail -1')) -join ' '
    if ($space -match '\s\d+\s+\d+\s+(\d+)\s+\d+%') {
        $gb = [math]::Floor([double]$Matches[1] * 1024 / 1e9)
        if ($gb -ge 88) { Write-Good (T "$gb GB free on the phone" "手机可用空间 $gb GB") }
        else { Write-Note (T "$gb GB free on the phone: a first install needs at least 88 GB (64 for iOS, the rest to spare)" "手机可用空间 $gb GB：首次安装至少需要 88 GB（其中 64 GB 给 iOS）") }
    }
}

# a phone that is not there stops only what needs it: not a build whose phone files are already copied
function Test-PhoneForBuild {
    $script:HaveFiles = (Invoke-Ubuntu 'test -f ~/ios-hyper-files/phone/SOURCE.txt && echo yes') -contains 'yes'
    $before = $script:Problems
    Test-Phone
    $script:PhoneLater = $script:HaveFiles -and $script:Problems.Count -gt $before.Count
    if ($script:PhoneLater) {
        $script:Problems = $before
        Write-Note (T "The build does not need the phone: its files are already copied. It is needed again to put iOS on it." '构建不需要手机：手机文件已经复制。安装 iOS 时才再次需要手机。')
    }
}

# ---- the PC's steps
function Install-Tools {
    if (-not $script:MissingTools.Count) { return }
    Write-Title (T 'Installing the missing tools in Ubuntu' '在 Ubuntu 中安装缺少的工具')
    if (-not (Read-Yes (T 'They come from Ubuntu, theos, Rust, Go and ipsw, and stay inside Ubuntu. Install them?' '它们来自 Ubuntu、theos、Rust、Go 和 ipsw，只安装在 Ubuntu 内。现在安装吗？'))) { throw (T 'Stopped: the build needs these tools.' '已停止：构建需要这些工具。') }
    Write-Line (T "Ubuntu may ask for the password you chose in it (nothing shows while you type)." 'Ubuntu 可能会要求输入您在其中设置的密码（输入时不会显示）。')
    Invoke-Ubuntu ("set -- --install`n" + (Get-PrepareScript)) -Show
    if ($script:Code -ne 0) { throw (T 'The tools were not all installed. Read the message above, then start this again.' '工具没有全部安装成功。请查看上面的信息，然后重新运行。') }
}

function Get-Repository {
    Write-Title (T "The project, in Ubuntu ($script:Folder)" "项目文件，在 Ubuntu 中（$script:Folder）")
    Invoke-Ubuntu @"
set -e
F=$script:Folder
if [ -d "`$F/.git" ]; then
	git -C "`$F" pull --ff-only
elif [ -e "`$F" ]; then
	echo "`$F exists and is not the project" >&2; exit 1
else
	git clone $Repository "`$F"
fi
git -C "`$F" log --oneline -1
"@ -Show
    if ($script:Code -ne 0) { throw (T "The project could not be fetched into $script:Folder." "无法把项目下载到 $script:Folder。") }
}

function Get-Ios {
    Write-Title (T "Apple's iOS 27.0 (24A437), iPhone 11" 'Apple 的 iOS 27.0（24A437），iPhone 11')
    Write-Line (T 'From Apple, about 10 GB. A stopped download goes on where it was.' '从 Apple 下载，约 10 GB。中断后可以继续下载。')
    Invoke-Ubuntu @"
set -e
mkdir -p ~/ios-hyper-files
cd ~/ios-hyper-files
F='$($Ios.Name)'
if [ -f "`$F" ]; then echo "`$F: ok"; exit 0; fi
[ "`$(stat -c %s "`$F.part" 2>/dev/null || echo 0)" = $($Ios.Bytes) ] || curl -fL -C - --retry 10 --progress-bar -o "`$F.part" '$($Ios.Url)'
echo 'sha256 ...'
echo '$($Ios.Sha256)  '"`$F.part" | sha256sum -c --quiet || { rm -f "`$F.part"; echo 'the download is damaged: start again' >&2; exit 1; }
mv "`$F.part" "`$F"
"@ -Show
    if ($script:Code -ne 0) { throw (T 'iOS was not downloaded. Start this again: it goes on where it stopped.' 'iOS 下载未完成。重新运行即可继续。') }
}

function Copy-PhoneFiles {
    Write-Title (T "Your phone's own files (about 500 MB, only read)" '您手机自己的文件（约 500 MB，只读取）')
    if ($script:HaveFiles) { Write-Good (T 'already copied (to copy again, e.g. after a HyperOS update, delete ~/ios-hyper-files/phone in Ubuntu)' '已经复制（如需重新复制，例如澎湃OS更新后，请删除 Ubuntu 中的 ~/ios-hyper-files/phone）'); return }
    $adb = $script:Adb.Replace('\', '/')
    Invoke-Ubuntu @"
set -e
OUT=~/ios-hyper-files/phone
if [ -f "`$OUT/SOURCE.txt" ]; then echo "`$OUT: ok"; exit 0; fi
rm -rf "`$OUT"
# Windows' adb has the phone: an 'adb' for pull-phone.sh that calls it
S=`$(mktemp -d); trap 'rm -rf "`$S"' EXIT
A=`$(wslpath -a '$adb')
printf '#!/bin/sh\nexec "%s" "`$@"\n' "`$A" > "`$S/adb"; chmod +x "`$S/adb"
PATH="`$S:`$PATH" bash $script:Folder/tools/ios-hyper/phone/pull-phone.sh "`$OUT"
"@ -Show
    if ($script:Code -ne 0) { throw (T "The phone's files were not copied. Read the message above, then start this again." '手机文件没有复制成功。请查看上面的信息，然后重新运行。') }
}

function Invoke-Build {
    Write-Title (T 'Building (1 to 2 hours the first time)' '构建（第一次需要 1 到 2 小时）')
    Write-Line (T 'Keep the PC on. If it stops, start this again: what is done is kept.' '请保持电脑开机。如果中断，重新运行即可，已完成的部分会保留。')
    # (the sign of a finished build: the project's commit it was made from; the results alone can be an older build's)
    Invoke-Ubuntu @"
set -e
cd $script:Folder
W=`$(git rev-parse HEAD)
if [ "`$(cat build/ios-hyper/out/BUILT-FROM 2>/dev/null)" = "`$W" ]; then echo 'already built from this version'; exit 0; fi
if [ ! -f ios-hyper.conf ]; then
	printf 'IPSW=%s\nPHONE_PULL=%s\n' "`$HOME/ios-hyper-files/$($Ios.Name)" "`$HOME/ios-hyper-files/phone" > ios-hyper.conf
fi
export PATH="`$HOME/.local/bin:`$HOME/.cargo/bin:`$HOME/go/bin:`$HOME/.local/go/bin:`$PATH"
bash ios-hyper-build.sh
cd build/ios-hyper/out
ls -la system27.apfs boot_b-avb.img test-boot.img
echo "`$W" > BUILT-FROM
"@ -Show
    if ($script:Code -ne 0) { throw (T 'The build stopped. The last lines above say why; the whole log is build/ios-hyper/build.log in the project folder.' '构建中断。原因见上面最后几行；完整日志是项目文件夹中的 build/ios-hyper/build.log。') }
}

# ---- the phone's steps: phone.sh does them; every step that writes is asked first
function Invoke-Phone([string]$step, [switch]$Show) {
    $text = @"
export ADB="`$(wslpath -a '$($script:Adb.Replace('\', '/'))')" FASTBOOT="`$(wslpath -a '$($script:Fastboot.Replace('\', '/'))')"
bash $script:Folder/tools/ios-hyper/windows/phone.sh $step
"@
    if ($Show) { Invoke-Ubuntu $text -Show } else { return ,(Invoke-Ubuntu $text) }
}
function Get-PhoneState {
    $state = @{}
    foreach ($line in (Invoke-Phone 'state')) { if ($line -match '^(\w+)=(.*)$') { $state[$Matches[1]] = $Matches[2] } }
    if ($script:Code -ne 0 -or $state['device'] -ne 'popsicle') {
        throw (T 'The phone does not answer. It must be in HyperOS, unlocked, with USB debugging on. Then start this again.' '手机没有响应。请进入澎湃OS并解锁，打开 USB 调试，然后重新运行。')
    }
    return $state
}
function Wait-Enter([string]$text) { [void](Read-Host $text) }

function Install-Phone {
    Write-Title (T 'On to the phone' '安装到手机')
    $state = Get-PhoneState
    if ($state['slot'] -ne 'a') { throw (T "HyperOS does not run from slot a, so the menu cannot be installed yet (guide, section 0). Nothing was changed on the phone: $Guide" "澎湃OS 没有从 a 槽运行，暂时无法安装菜单（见指南第 0 节）。手机未做任何更改：$Guide") }
    if ($state['dsu'] -eq 'installed' -and $state['menu'] -eq 'same' -and $state['service'] -eq 'yes' -and $state['active'] -eq 'b') {
        Write-Good (T 'This build is already on the phone. Nothing to do.' '手机上已经是这个版本，无需操作。')
        return
    }
    if ([int]$state['battery'] -lt 50) { throw (T "The phone's battery is at $($state['battery']) %. Charge it to 50 % or more, then start this again. Nothing was changed on it." "手机电量为 $($state['battery'])%。请充电到 50% 以上再重新运行。手机未做任何更改。") }

    Write-Line (T 'From here on the phone is written to. HyperOS, its apps and its data stay. Still: BACK UP WHAT MATTERS FIRST.' '从这里开始会写入手机。澎湃OS及其应用和数据会保留。但请先备份重要数据！')
    Write-Line (T 'This is unofficial and experimental, at your own risk. Do not unplug the cable while a step runs.' '这是非官方的实验性项目，风险自负。步骤进行时请不要拔掉数据线。')
    Write-Line (T "How to undo it: $Guide (section 11)" "如何恢复：$Guide（第 11 节）")
    Write-Host ''
    Write-Line (T 'First a check whether the phone can take the menu (changes nothing) ...' '先检查手机能否安装菜单（不做更改）……')
    Invoke-Phone 'check' -Show
    if ($script:Code -ne 0) { throw (T "The phone cannot take the menu as it is (the last line above says why). Nothing was changed on it. Help: $Issues" "手机目前无法安装菜单（原因见上面最后一行）。手机未做任何更改。求助：$Issues") }

    # 1. iOS's storage
    if ($state['dsu'] -eq 'installed') {
        Write-Good (T "iOS's storage is already on the phone: kept as it is, with your data. (A newer iOS system goes in with the guide's section 9.)" '手机上已有 iOS 存储空间：保持不变，数据保留。（更新 iOS 系统见指南第 9 节。）')
    } else {
        $free = [int]$state['free_gb']
        $sizes = @(64, 128, 256 | Where-Object { $free -ge $_ + 24 })
        if (-not $sizes.Count) { throw (T "Only $free GB are free on the phone; 64 GB for iOS needs about 88. Free some space, then start this again. Nothing was changed on it." "手机只有 $free GB 可用空间；给 iOS 64 GB 大约需要 88 GB。请清理空间后重新运行。手机未做任何更改。") }
        Write-Host ''
        Write-Line (T "Step 1 of 3: iOS's storage. How many GB should iOS get? They come from HyperOS' free space ($free GB)." "第 1 步（共 3 步）：iOS 存储空间。要给 iOS 多少 GB？从澎湃OS的可用空间（$free GB）中划出。")
        do { $size = (Read-Host ("$($sizes -join ' / ')  " + (T '(or n to stop)' '（输入 n 停止）'))).Trim() } until ($size -eq 'n' -or $size -in @($sizes | ForEach-Object { "$_" }))
        if ($size -eq 'n' -or -not (Read-Yes (T "Make $size GB for iOS on the phone and write iOS there now?" "现在在手机上划出 $size GB 并写入 iOS 吗？") -Phone)) { throw (T 'Stopped. Nothing was changed on the phone.' '已停止。手机未做任何更改。') }
        Write-Line (T 'This takes a while. The phone may restart by itself near the end: that is normal.' '需要一些时间。接近结束时手机可能会自动重启，这是正常的。')
        Invoke-Phone "system $size" -Show
        if ($script:Code -ne 0) {
            Write-Note (T 'It did not finish. If the phone restarted, wait until HyperOS has started and is unlocked.' '没有完成。如果手机重启了，请等待澎湃OS启动并解锁。')
            if (-not (Read-Yes (T 'Finish this step now?' '现在完成这一步吗？') -Phone)) { throw (T 'Stopped. Start this again to go on.' '已停止。重新运行即可继续。') }
            Invoke-Phone 'finish' -Show
            if ($script:Code -ne 0) { throw (T "iOS's storage is not finished (the last line above says why). HyperOS still starts as before. Help: $Issues" "iOS 存储空间没有完成（原因见上面最后一行）。澎湃OS仍会照常启动。求助：$Issues") }
        }
    }

    # 2. the menu and iOS's start, on slot b
    Write-Host ''
    Write-Line (T "Step 2 of 3: the boot menu and iOS's start, on the phone's second slot (b). Its contents are backed up first, also to this PC." '第 2 步（共 3 步）：把启动菜单和 iOS 启动文件写入手机的第二槽（b）。会先备份原内容，并复制到这台电脑。')
    if ($state['menu'] -eq 'same' -and $state['service'] -eq 'yes') { Write-Good (T 'already there' '已经写入') }
    else {
        if (-not (Read-Yes (T 'Write slot b now?' '现在写入 b 槽吗？') -Phone)) { throw (T 'Stopped. Start this again to go on.' '已停止。重新运行即可继续。') }
        Invoke-Phone 'menu' -Show
        if ($script:Code -ne 0) { throw (T "Slot b is not finished (the lines above say why). Help: $Issues" "b 槽没有完成（原因见上面的信息）。求助：$Issues") }
    }

    # 3. once from memory, then for good
    Write-Host ''
    Write-Line (T 'Step 3 of 3: start iOS once, from memory. The phone restarts into fastboot, then shows the boot menu.' '第 3 步（共 3 步）：从内存启动一次 iOS。手机会重启到 fastboot，然后显示启动菜单。')
    Write-Line (T 'In the menu, the volume keys move and Power chooses: choose iOS.' '在菜单中用音量键移动、电源键确认：请选择 iOS。')
    if (Read-Yes (T 'Try it now?' '现在试一次吗？') -Phone) {
        Invoke-Phone 'try' -Show
        if ($script:Code -ne 0) { throw (T "The try did not start (the line above says why). The phone is not changed by it: hold Power until it restarts. Help: $Issues" "试启动没有成功（原因见上面一行）。手机没有因此改变：长按电源键直到重启。求助：$Issues") }
        Write-Line (T 'Look at iOS as long as you like. Then restart the phone and, if the menu shows, choose HyperOS. Unlock it.' '您可以随意查看 iOS。之后重启手机；如果出现菜单，请选择 HyperOS，然后解锁。')
        Wait-Enter (T 'Press Enter here when the phone is back in HyperOS' '手机回到澎湃OS后，请在这里按回车键')
    }
    if (-not (Read-Yes (T 'Did iOS start? "y" makes the boot menu permanent (the phone restarts into it); "n" leaves HyperOS as it is' 'iOS 启动成功了吗？“y” 将启动菜单设为永久（手机会重启并显示菜单）；“n” 则保持澎湃OS不变') -Phone)) {
        Write-Line (T "The phone starts HyperOS as before. Please tell us what it showed: $Issues" "手机会照常启动澎湃OS。请告诉我们屏幕显示了什么：$Issues")
        Write-Line (T 'Do not post whole logs or the files from this folder: they hold things personal to your phone.' '请不要公开完整日志或此文件夹中的文件：其中包含您手机的个人信息。')
        return
    }
    [void](Get-PhoneState)
    Invoke-Phone 'switch' -Show
    if ($script:Code -ne 0) { throw (T "The menu is not permanent yet (the line above says why). HyperOS starts as before. Help: $Issues" "菜单尚未设为永久（原因见上面一行）。澎湃OS会照常启动。求助：$Issues") }
    Write-Title (T 'Done' '完成')
    Write-Line (T 'Every time the phone turns on, the menu asks: HyperOS, iOS, Restart or Shut Down.' '每次开机时，菜单会询问：HyperOS、iOS、重启或关机。')
    Write-Line (T 'Back to plain HyperOS, updates, App Store: the guide, sections 8 to 11:' '恢复为纯澎湃OS、更新、App Store：见指南第 8 到 11 节：')
    Write-Line $Guide
}

# ---- the whole way
try {
    Write-Host (T 'ios-hyper: iOS 27 for the Xiaomi 17 Pro Max' 'ios-hyper：小米 17 Pro Max 上的 iOS 27') -ForegroundColor White
    Write-Host (T 'This program checks and builds on this PC first. It asks before every step that writes to your phone.' '本程序先在这台电脑上检查和构建。每个会写入手机的步骤都会先询问您。')
    $script:MissingTools = @()
    Test-Computer
    if ($script:Problems.Count) { Test-Phone } else { Test-Tools; Test-PhoneForBuild }
    if ($script:Problems.Count) {
        Write-Title (T "Not ready yet: $($script:Problems.Count) thing(s) to fix" "尚未就绪：有 $($script:Problems.Count) 个问题需要解决")
        $script:Problems | ForEach-Object { Write-Host "  - $_" }
        Write-Line (T 'The phone was not changed. Start this again when they are fixed.' '手机未做任何更改。解决后请重新运行。')
        exit 1
    }
    if ($CheckOnly) { Write-Title (T 'Ready (only checked, nothing was changed)' '已就绪（仅检查，未做任何更改）'); exit 0 }
    Write-Title (T 'What happens next' '接下来')
    Write-Line (T "On this PC: the missing tools, the project, a copy of your phone's files, iOS from Apple (10 GB), the build." '在电脑上：安装缺少的工具、下载项目、复制手机文件、从 Apple 下载 iOS（10 GB）、构建。')
    Write-Line (T 'Then, if you want, on to the phone. What is made is for YOUR phone: never share it.' '然后，如果您愿意，安装到手机。生成的文件只适用于您的手机：请勿分享。')
    if (-not (Read-Yes (T 'Start?' '开始吗？'))) { Write-Line (T 'Stopped; the phone was not changed.' '已停止；手机未做任何更改。'); exit 0 }
    Install-Tools
    Get-Repository
    Copy-PhoneFiles
    Get-Ios
    Invoke-Build
    Write-Title (T 'Built' '构建完成')
    Write-Line (T "In Ubuntu: $script:Folder/build/ios-hyper/out" "位于 Ubuntu：$script:Folder/build/ios-hyper/out")
    if ($BuildOnly -or -not (Read-Yes (T 'Put it on the phone now? (You are asked again before each step)' '现在安装到手机吗？（每一步之前都会再次询问）') -Phone)) {
        Write-Line (T "Your phone has not been changed. Start this again to go on, or follow the guide's sections 5 to 7: $Guide" "手机未做任何更改。重新运行即可继续，或按照指南第 5 到 7 节操作：$Guide")
        exit 0
    }
    if ($script:PhoneLater) {
        Test-Phone
        if ($script:Problems.Count) { throw (T 'The phone is not ready (above). Start this again when it is; the build is kept.' '手机尚未就绪（见上）。准备好后请重新运行；构建结果会保留。') }
    }
    Install-Phone
} catch {
    Write-Host ''
    Write-Host "  $($_.Exception.Message)" -ForegroundColor Red
    exit 1
}
