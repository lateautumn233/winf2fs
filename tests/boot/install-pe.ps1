# Install WinPE flat (no RAM disk) into the VHDX on the f2fs boot test disk (docs/vhdx-boot-plan.md, V0).
# Runs in the Windows VM with the boot test disk attached and the f2fs driver loaded. The VHDX is written
# through the driver's in-place writes (InPlaceWrite=1 while this runs).
#   powershell -ExecutionPolicy Bypass -File install-pe.ps1 [-ExtraDriver <inf>]...
# Result inside the VHDX: GPT = ESP (FAT32, bootmgr + BCD) + NTFS "PE" (boot.wim index 1 applied, viostor
# added, test signing on).
param([string[]]$ExtraDriver = @())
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
$iso = "${f2fs}:\iso\pe.iso"

try {
    $isoLetter = (Mount-DiskImage -ImagePath $iso -PassThru | Get-Volume).DriveLetter
    $disk = Mount-DiskImage -ImagePath $vhdx -PassThru | Get-Disk
    if ($disk.PartitionStyle -ne 'RAW') { throw "the VHDX is already initialized ($($disk.PartitionStyle))" }
    Initialize-Disk -Number $disk.Number -PartitionStyle GPT
    $esp = New-Partition -DiskNumber $disk.Number -Size 260MB -GptType '{c12a7328-f81f-11d2-ba4b-00a0c93ec93b}'
    Format-Volume -Partition $esp -FileSystem FAT32 -NewFileSystemLabel EFI -Confirm:$false | Out-Null
    $esp | Add-PartitionAccessPath -AssignDriveLetter
    $sys = New-Partition -DiskNumber $disk.Number -UseMaximumSize -AssignDriveLetter
    Format-Volume -Partition $sys -FileSystem NTFS -NewFileSystemLabel PE -Confirm:$false | Out-Null
    $s = (Get-Partition -DiskNumber $disk.Number -PartitionNumber $esp.PartitionNumber).DriveLetter
    $v = (Get-Partition -DiskNumber $disk.Number -PartitionNumber $sys.PartitionNumber).DriveLetter
    "VHDX disk $($disk.Number): ESP ${s}:, PE ${v}:, ISO ${isoLetter}:"

    # C: has almost no free space: DISM's scratch directory lives in the VHDX
    $scratch = "${v}:\`$scratch"
    New-Item -ItemType Directory -Force $scratch | Out-Null
    dism /English /Apply-Image "/ImageFile:${isoLetter}:\sources\boot.wim" /Index:1 "/ApplyDir:${v}:\" "/ScratchDir:$scratch"
    if ($LASTEXITCODE) { throw "apply-image failed: $LASTEXITCODE" }

    $viostor = Get-ChildItem C:\Windows\System32\DriverStore\FileRepository -Filter viostor.inf -Recurse |
        Select-Object -First 1 -ExpandProperty FullName
    foreach ($inf in @($viostor) + $ExtraDriver) {
        dism /English "/Image:${v}:\" /Add-Driver "/Driver:$inf" /ForceUnsigned "/ScratchDir:$scratch"
        if ($LASTEXITCODE) { throw "add-driver $inf failed: $LASTEXITCODE" }
    }
    Remove-Item -Recurse -Force $scratch

    # WinPE on a hard drive: bcdboot from the applied image builds the ESP and a BCD booting ${v}:\Windows
    & "${v}:\Windows\System32\bcdboot.exe" "${v}:\Windows" /s "${s}:" /f UEFI
    if ($LASTEXITCODE) { throw "bcdboot failed: $LASTEXITCODE" }
    $bcd = "${s}:\EFI\Microsoft\Boot\BCD"
    bcdedit /store $bcd /set '{default}' testsigning on | Out-Null
    bcdedit /store $bcd /enum all
} finally {
    Dismount-DiskImage -ImagePath $vhdx -ErrorAction SilentlyContinue | Out-Null
    Dismount-DiskImage -ImagePath $iso -ErrorAction SilentlyContinue | Out-Null
    Set-ItemProperty $key -Name InPlaceWrite -Value 0 -Type DWord
    Remount $f2fs
}
"done"
