@echo off
rem Disk benchmark inside the PE booted from the VHDX on f2fs (copied to X:\bench by edit-pe.ps1 bench).
rem   1-4  through f2fsvd.sys: a 1 GiB file on X: (NTFS in the VHDX), written first so that reads hit the disk
rem   5-6  the physical virtio disk #0 directly, reads only (no f2fsvd): the baseline for the reads
rem   q*   4K random read queue depth curve, 1 thread, QD 1/2/4/8/16, on disk #0 and through f2fsvd:
rem        where the virtual disk stops scaling = how many f2fsvd worker threads are worth having
rem Unbuffered and write-through (-Sh); results in X:\bench\result.txt
setlocal
cd /d %~dp0
set D=diskspd.exe -W2 -Sh -L
set OUT=result.txt
echo f2fsvd disk benchmark %DATE% %TIME% > %OUT%
call :run "1 seq write 1M QD8 (f2fsvd)" "-d15 -c1G -b1M -o8 -t1 -w100 -si X:\bench\test.dat"
call :run "2 seq read 1M QD8 (f2fsvd)" "-d15 -c1G -b1M -o8 -t1 -w0 -si X:\bench\test.dat"
call :run "3 rand read 4K QD32x4 (f2fsvd)" "-d15 -c1G -b4K -o32 -t4 -w0 -r X:\bench\test.dat"
call :run "4 rand write 4K QD32x4 (f2fsvd)" "-d15 -c1G -b4K -o32 -t4 -w100 -r X:\bench\test.dat"
call :run "5 seq read 1M QD8 (raw disk 0)" "-d15 -b1M -o8 -t1 -w0 -si #0"
call :run "6 rand read 4K QD32x4 (raw disk 0)" "-d15 -b4K -o32 -t4 -w0 -r #0"
for %%q in (1 2 4 8 16) do call :run "q%%q raw disk 0 rand read 4K QD%%q" "-d10 -b4K -o%%q -t1 -w0 -r #0"
for %%q in (1 2 4 8 16) do call :run "q%%q f2fsvd rand read 4K QD%%q" "-d10 -b4K -o%%q -t1 -w0 -r X:\bench\test.dat"
del X:\bench\test.dat
echo.
echo ===== summary (bytes, I/Os, MiB/s, I/O per s per test) =====
findstr /b /c:"=====" /c:"total:" %OUT%
echo full output: %~dp0%OUT%
goto :eof

:run
echo ===== %~1 >> %OUT%
echo running %~1 ...
%D% %~2 >> %OUT% 2>&1
goto :eof
