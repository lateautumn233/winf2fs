# Dismount/remount stress: dismount each f2fs volume and touch it again right away, 30 rounds.
# The dismount notification makes other processes reopen the volume while the old VCB is torn down,
# which is the window where a VPB swap-back used to race a mount in progress (bugcheck 0xA).
#   powershell -ExecutionPolicy Bypass -File C:\winf2fs\test\remount-stress.ps1 [rounds]
param([int]$Rounds = 30)
$n = 0
for ($i = 0; $i -lt $Rounds; $i++) {
    foreach ($d in 'D', 'E') {
        fsutil volume dismount "${d}:" | Out-Null
        $n += (Get-ChildItem "${d}:\" -ErrorAction SilentlyContinue | Measure-Object).Count
    }
}
"rounds $Rounds, entries seen: $n"
