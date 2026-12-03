# Change the PE installed in the VHDX on the f2fs boot test disk (after install-pe.ps1), from the Windows VM.
#   powershell -ExecutionPolicy Bypass -File edit-pe.ps1 debug      boot menu (5 s), sos, BSOD stays on screen, EMS
#     (the kernel's text console and bugcheck screens on the serial port: after ExitBootServices the firmware has
#     reset virtio-gpu and PE has no display driver for it, so the screen stays black)
#   powershell -ExecutionPolicy Bypass -File edit-pe.ps1 nodebug    undo
#   powershell -ExecutionPolicy Bypass -File edit-pe.ps1 show       print the BCD only
# The VHDX is attached through the f2fs driver's in-place writes (InPlaceWrite=1 while this runs).
param([Parameter(Mandatory)][ValidateSet('debug', 'nodebug', 'show')][string]$Action)
$ErrorActionPreference = 'Stop'
$key = 'HKLM:\SYSTEM\CurrentControlSet\Services\f2fs'

function Remount($letter) {
    fsutil volume dismount "${letter}:" | Out-Null
    $null = Get-ChildItem "${letter}:\"
}

$f2fs = (Get-Volume -FileSystemLabel f2fs-boot).DriveLetter
if (-not $f2fs) { throw 'f2fs-boot volume not found' }
Set-ItemProperty $key -Name InPlaceWrite -Value 1 -Type DWord
Remount $f2fs
$vhdx = "${f2fs}:\vhd\pe.vhdx"
try {
    $disk = Mount-DiskImage -ImagePath $vhdx -PassThru | Get-Disk
    $parts = Get-Partition -DiskNumber $disk.Number
    $esp = $parts | Where-Object GptType -eq '{c12a7328-f81f-11d2-ba4b-00a0c93ec93b}'
    $sys = $parts | Where-Object Type -eq Basic | Select-Object -Last 1
    if (-not $esp.DriveLetter) { $esp | Add-PartitionAccessPath -AssignDriveLetter; $esp = Get-Partition -DiskNumber $disk.Number -PartitionNumber $esp.PartitionNumber }
    if (-not $sys.DriveLetter) { $sys | Add-PartitionAccessPath -AssignDriveLetter; $sys = Get-Partition -DiskNumber $disk.Number -PartitionNumber $sys.PartitionNumber }
    $bcd = "$($esp.DriveLetter):\EFI\Microsoft\Boot\BCD"
    $hive = "$($sys.DriveLetter):\Windows\System32\config\SYSTEM"
    if ($Action -ne 'show') {
        $on = $Action -eq 'debug'
        bcdedit /store $bcd /set '{bootmgr}' displaybootmenu $(if ($on) { 'yes' } else { 'no' }) | Out-Null
        bcdedit /store $bcd /timeout $(if ($on) { 5 } else { 0 }) | Out-Null
        bcdedit /store $bcd /ems '{default}' $(if ($on) { 'on' } else { 'off' }) | Out-Null
        bcdedit /store $bcd /set '{default}' sos $(if ($on) { 'on' } else { 'off' }) | Out-Null
        reg load HKLM\PE_SYSTEM $hive | Out-Null
        try {
            $cc = 'HKLM\PE_SYSTEM\ControlSet001\Control\CrashControl'
            reg add $cc /v AutoReboot /t REG_DWORD /d $(if ($on) { 0 } else { 1 }) /f | Out-Null
            reg add $cc /v DisplayParameters /t REG_DWORD /d $(if ($on) { 1 } else { 0 }) /f | Out-Null
        } finally {
            [gc]::Collect()
            reg unload HKLM\PE_SYSTEM | Out-Null
        }
    }
    bcdedit /store $bcd /enum all
} finally {
    Dismount-DiskImage -ImagePath $vhdx -ErrorAction SilentlyContinue | Out-Null
    Set-ItemProperty $key -Name InPlaceWrite -Value 0 -Type DWord
    Remount $f2fs
}
"done"
