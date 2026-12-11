@echo off
rem collect.bat - copy the run results from the QNX VM into results\ (Windows).
rem                                                         Owner: Mahathevan
rem Run from the repo root after the runs:    scripts\collect.bat [ssh-host]
rem Copies /tmp/haze_baseline/* -> results\baseline\  and  /tmp/haze_fixed/* -> results\fixed\
rem and every trace.kev also into results\traces\ as baseline.kev / fixed.kev.
rem Then builds results\timing_table.md if Python and tools\timing_table.py are there.

setlocal
set VM=%1
if "%VM%"=="" set VM=qnxvm

for %%M in (baseline fixed) do (
    if not exist results\%%M mkdir results\%%M
    echo Copying %%M results ...
    scp %VM%:/tmp/haze_%%M/* results\%%M\
    if exist results\%%M\trace.kev (
        if not exist results\traces mkdir results\traces
        copy /Y results\%%M\trace.kev results\traces\%%M.kev > nul
        echo   trace saved as results\traces\%%M.kev
    )
)

if exist tools\timing_table.py (
    echo.
    python tools\timing_table.py
)
echo.
echo Done. Check results\ and commit it in GitHub Desktop.
endlocal