# Change the PE installed in the VHDX on the f2fs boot test disk (after install-pe.ps1), from the Windows VM.
#   powershell -ExecutionPolicy Bypass -File edit-pe.ps1 debug      boot menu (5 s), sos, BSOD stays on screen, EMS
#     (the kernel's text console and bugcheck screens on the serial port: after ExitBootServices the firmware has
#     reset virtio-gpu and PE has no display driver for it, so the screen stays black)
#   powershell -ExecutionPolicy Bypass -File edit-pe.ps1 nodebug    undo
#   powershell -ExecutionPolicy Bypass -File edit-pe.ps1 show       print the BCD only
#   powershell -ExecutionPolicy Bypass -File edit-pe.ps1 vd -Driver C:\f2fsvd.sys
#     [-Workers N] (WorkerThreads, default 8)
#     install f2fsvd.sys into PE as a boot-start driver (V3: the kernel half of booting the VHDX from f2fs)
#   powershell -ExecutionPolicy Bypass -File edit-pe.ps1 novd       remove it again
#   powershell -ExecutionPolicy Bypass -File edit-pe.ps1 fs -Driver C:\f2fs.sys
#     install the f2fs file system driver (and C:\f2fsctl.exe when there) into PE, read-only (no InPlaceWrite):
#     the partition holding the VHDX shows up as a drive; PE must not write to it while booted from it
#   powershell -ExecutionPolicy Bypass -File edit-pe.ps1 bench -Driver C:\bench
#     copy a folder (diskspd.exe + bench.cmd) to X:\bench of PE
#   powershell -ExecutionPolicy Bypass -File edit-pe.ps1 driver -Inf oem3.inf[,...]
#     add drivers installed in this VM (published names, see pnputil /enum-drivers) to PE, e.g. vioinput
#     for the touch screen, keyboard and mouse
# The VHDX is attached through the f2fs driver's in-place writes (InPlaceWrite=1 while this runs).
param([Parameter(Mandatory)][ValidateSet('debug', 'nodebug', 'show', 'vd', 'novd', 'driver', 'fs', 'bench')][string]$Action,
      [string]$Driver = 'C:\f2fsvd.sys', [string]$VhdxPath = '', [string[]]$Inf = @(), [int]$Workers = 0)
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
    if ($Action -in 'debug', 'nodebug') {
        $on = $Action -eq 'debug'
        bcdedit /store $bcd /set '{bootmgr}' displaybootmenu $(if ($on) { 'yes' } else { 'no' }) | Out-Null
        bcdedit /store $bcd /timeout $(if ($on) { 5 } else { 0 }) | Out-Null
        bcdedit /store $bcd /ems '{default}' $(if ($on) { 'on' } else { 'off' }) | Out-Null
        bcdedit /store $bcd /set '{default}' sos $(if ($on) { 'on' } else { 'off' }) | Out-Null
    }
    if ($Action -eq 'driver') {
        foreach ($name in ($Inf -split ',' | Where-Object { $_ })) {   # -File passes a list as one string
            $dir = "$($sys.DriveLetter):\pe-driver-$name"      # C: of this VM is nearly full; PE's volume is not
            Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $dir
            New-Item -ItemType Directory $dir | Out-Null
            pnputil /export-driver $name $dir | Out-Null
            dism /Image:"$($sys.DriveLetter):\" /Add-Driver /Driver:$dir /Recurse /ForceUnsigned /ScratchDir:"$($sys.DriveLetter):\" |
                Select-String 'Installing|successfully|Error'
            Remove-Item -Recurse -Force $dir
        }
    }
    if ($Action -eq 'bench') {
        $dst = "$($sys.DriveLetter):\bench"
        New-Item -ItemType Directory -Force $dst | Out-Null
        Copy-Item -Force "$Driver\*" $dst
        Get-ChildItem $dst | Select-Object Name, Length | Format-Table -AutoSize | Out-String
    }
    if ($Action -eq 'fs') {
        $root = "$($sys.DriveLetter):\Windows\System32"
        Copy-Item -Force $Driver "$root\drivers\f2fs.sys"
        $ctl = Join-Path (Split-Path $Driver) 'f2fsctl.exe'
        if (Test-Path $ctl) { Copy-Item -Force $ctl "$root\f2fsctl.exe" }
        reg load HKLM\PE_SYSTEM $hive | Out-Null
        try {
            $svc = 'HKLM\PE_SYSTEM\ControlSet001\Services\f2fs'
            reg add $svc /v Type /t REG_DWORD /d 2 /f | Out-Null                 # file system driver
            # system start: registered before anything opens the partition; with automatic start (the
            # service manager, later) PE had already mounted it as RAW
            reg add $svc /v Start /t REG_DWORD /d 1 /f | Out-Null
            reg add $svc /v ErrorControl /t REG_DWORD /d 1 /f | Out-Null
            reg add $svc /v ImagePath /t REG_EXPAND_SZ /d 'System32\drivers\f2fs.sys' /f | Out-Null
            reg add $svc /v DisplayName /t REG_SZ /d 'f2fs' /f | Out-Null
            cmd /c "reg delete $svc /v InPlaceWrite /f >nul 2>nul"
            cmd /c "reg query $svc 2>nul"
        } finally {
            [gc]::Collect()
            reg unload HKLM\PE_SYSTEM | Out-Null
        }
    }
    if ($Action -notin 'show', 'driver', 'fs', 'bench') {
        $sysfile = "$($sys.DriveLetter):\Windows\System32\drivers\f2fsvd.sys"
        if ($Action -eq 'vd') { Copy-Item -Force $Driver $sysfile }
        if ($Action -eq 'novd') { Remove-Item -Force -ErrorAction SilentlyContinue $sysfile }
        reg load HKLM\PE_SYSTEM $hive | Out-Null
        try {
            if ($Action -in 'debug', 'nodebug') {
                $cc = 'HKLM\PE_SYSTEM\ControlSet001\Control\CrashControl'
                reg add $cc /v AutoReboot /t REG_DWORD /d $(if ($on) { 0 } else { 1 }) /f | Out-Null
                reg add $cc /v DisplayParameters /t REG_DWORD /d $(if ($on) { 1 } else { 0 }) /f | Out-Null
            }
            $svc = 'HKLM\PE_SYSTEM\ControlSet001\Services\f2fsvd'
            if ($Action -eq 'vd') {
                # boot-start kernel driver, loaded after the storage port and class drivers
                reg add $svc /v Type /t REG_DWORD /d 1 /f | Out-Null
                reg add $svc /v Start /t REG_DWORD /d 0 /f | Out-Null
                reg add $svc /v ErrorControl /t REG_DWORD /d 1 /f | Out-Null
                reg add $svc /v Group /t REG_SZ /d 'SCSI Class' /f | Out-Null
                reg add $svc /v ImagePath /t REG_EXPAND_SZ /d 'System32\drivers\f2fsvd.sys' /f | Out-Null
                reg add $svc /v DisplayName /t REG_SZ /d 'f2fs VHDX boot disk' /f | Out-Null
                cmd /c "reg delete $svc /v Detected /f >nul 2>nul"
                if ($VhdxPath) { reg add $svc /v VhdxPath /t REG_SZ /d $VhdxPath /f | Out-Null }
                if ($Workers) { reg add $svc /v WorkerThreads /t REG_DWORD /d $Workers /f | Out-Null }
            }
            if ($Action -eq 'novd') { cmd /c "reg delete $svc /f >nul 2>nul" }
            cmd /c "reg query $svc 2>nul"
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
