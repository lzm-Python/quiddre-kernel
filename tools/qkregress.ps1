# QK 真机一键回归：宿主机（Windows + VMware Workstation）侧脚本
#
# 用法：
#   pwsh D:\VMs\qkregress.ps1 -Iso D:\VMs\qk-selftest-bNNN.iso
#
# 做的事：把 VM 的光盘换成自检版 ISO -> 删掉旧 serial.log -> 无窗口上电
#         -> 等串口日志里出现"自检总账" -> 内核自己 ACPI 关机 -> 判定通过/不通过
#         -> 把光盘换回普通版 ISO，退出码 0=通过，2=不通过
#
# 前置：ISO 必须是 SELFTEST=1 打出来的（引导命令行带 qk.selftest=1，
#       桌面起来后自己跑 mtest/cowtest/fdtest/extest 并自己关机）。

param(
    [Parameter(Mandatory = $true)][string]$Iso,
    [string]$Vmx = 'D:\VMs\QuiddreKernel-0.2\QuiddreKernel-0.2.vmx',
    [string]$Log = 'D:\VMs\QuiddreKernel-0.2\serial.log',
    [string]$RestoreIso = 'D:\VMs\qk-desktop-b132.iso',
    [int]$TimeoutSec = 180
)

$ErrorActionPreference = 'Stop'
$vmrun = 'D:\VMware\Workstation\vmrun.exe'

function Stop-Vm {
    & $vmrun -T ws stop $Vmx hard 2>$null | Out-Null
    Start-Sleep -Seconds 3
    Get-Process vmware-vmx -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Seconds 2
}

function Set-Iso([string]$path) {
    $lines = Get-Content -LiteralPath $Vmx
    $lines = $lines -replace 'sata0:1\.fileName\s*=.*', ('sata0:1.fileName = "' + $path + '"')
    Set-Content -LiteralPath $Vmx -Value $lines -Encoding ASCII
}

Write-Output ("回归开始：" + (Get-Date -Format 'HH:mm:ss') + "  ISO=" + (Split-Path $Iso -Leaf))
Stop-Vm
$lck = $Vmx + '.lck'
if (Test-Path -LiteralPath $lck) {
    Remove-Item -LiteralPath $lck -Recurse -Force -Confirm:$false
}
Set-Iso $Iso
if (Test-Path -LiteralPath $Log) {
    Remove-Item -LiteralPath $Log -Force -Confirm:$false
}

& $vmrun -T ws start $Vmx nogui | Out-Null
$sw = [Diagnostics.Stopwatch]::StartNew()
$done = $false
while ($sw.Elapsed.TotalSeconds -lt $TimeoutSec) {
    Start-Sleep -Seconds 2
    if (Test-Path -LiteralPath $Log) {
        $txt = Get-Content -LiteralPath $Log -Encoding UTF8 -Raw
        if ($txt -match '自检总账') {
            $done = $true
            break
        }
    }
}
$sw.Stop()

if (-not (Test-Path -LiteralPath $Log)) {
    Write-Output '判定：不通过（串口日志根本没生成，VM 可能没起来）'
    Set-Iso $RestoreIso
    exit 2
}
$txt = Get-Content -LiteralPath $Log -Encoding UTF8 -Raw

if (-not $done) {
    Write-Output ('判定：不通过（' + [int]$sw.Elapsed.TotalSeconds + ' 秒内没等到自检总账）')
    Stop-Vm
    Set-Iso $RestoreIso
    exit 2
}

Start-Sleep -Seconds 3
$ping = 0
while ($ping -lt 15) {
    $txt = Get-Content -LiteralPath $Log -Encoding UTF8 -Raw
    if ($txt -match '\[acpi\] power request') {
        break
    }
    Start-Sleep -Seconds 2
    $ping++
}
Stop-Vm
Set-Iso $RestoreIso

$rows = @()
foreach ($name in @('mtest', 'cowtest', 'fdtest', 'extest')) {
    $m = [regex]::Matches($txt, ('自检结果：' + [regex]::Escape($name) + ' 返回码 (\d+)'))
    $code = if ($m.Count -gt 0) { [int]$m[0].Groups[1].Value } else { -1 }
    $rows += [pscustomobject]@{ 程序 = $name; 返回码 = $code }
}
$summary = if ($txt -match '自检总账：(\d+)/4 通过，(\d+) 失败') { $Matches[1] + '/4' } else { '没打总账' }
$fails = ($rows | Where-Object { $_.返回码 -ne 0 }).Count
$boot = if ($txt -match '\[boot\] cmdline: qk\.selftest=1') { '命令行认到' } else { '命令行没认到' }
$kernel_self = if (($txt -match '\[uva\] 自检') -and ($txt -match '\[slab\] 自检')) { '内核自检有两行' } else { '内核自检不全' }
$powered = if ($txt -match '\[acpi\] power request') { '自己关机' } else { '没自己关机' }
$secs = [int]$sw.Elapsed.TotalSeconds

foreach ($r in $rows) {
    Write-Output ('  ' + $r.程序.PadRight(8) + ' 返回码 ' + $r.返回码)
}
Write-Output ('  总账 ' + $summary + '，' + $boot + '，' + $kernel_self + '，' + $powered + '，全程 ' + $secs + ' 秒')

$ok = ($fails -eq 0) -and ($summary -eq '4/4') -and ($boot -eq '命令行认到') -and ($kernel_self -eq '内核自检有两行')
if ($ok) {
    Write-Output '判定：通过'
    exit 0
}
Write-Output '判定：不通过'
Write-Output ('日志留在 ' + $Log + '，可以自己翻')
exit 2
