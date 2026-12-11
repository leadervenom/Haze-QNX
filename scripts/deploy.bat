@echo off
rem deploy.bat - copy the built programs and the run script to the QNX VM (Windows).
rem                                                         Owner: Mahathevan
rem Run from the repo root after `make`:      scripts\deploy.bat [ssh-host]
rem ssh-host defaults to "qnxvm" (an entry in %USERPROFILE%\.ssh\config with the
rem VM's IP, user root, Ciphers aes128-ctr, MACs hmac-sha2-256).
rem You will be asked for the VM password twice.

setlocal
set VM=%1
if "%VM%"=="" set VM=qnxvm
set CFG=x86_64-debug

for %%F in (broker\build\%CFG%\broker sensor\build\%CFG%\sensor telemetry\build\%CFG%\telemetry faultinject\build\%CFG%\faultinject tools\broker_ping\build\%CFG%\broker_ping) do (
    if not exist %%F (
        echo Missing %%F - run make first.
        exit /b 1
    )
)

echo Copying programs to %VM%:haze/ ...
scp broker\build\%CFG%\broker sensor\build\%CFG%\sensor telemetry\build\%CFG%\telemetry faultinject\build\%CFG%\faultinject tools\broker_ping\build\%CFG%\broker_ping scripts\run_all.sh %VM%:haze/
if errorlevel 1 (
    echo Copy failed. Is the VM running? Try: ssh %VM% "mkdir -p haze"
    exit /b 1
)

rem Windows line endings break sh on QNX: write a clean run.sh and make everything executable.
ssh %VM% "cd haze && tr -d '\r' < run_all.sh > run.sh && chmod +x broker sensor telemetry faultinject broker_ping && ls -l"
echo.
echo Done. On the VM:  cd haze  then  sh run.sh baseline 192.168.56.1 --stress 120
endlocal