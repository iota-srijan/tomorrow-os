@echo off
rem The same as run.sh, from a Windows terminal:   .\run 3 counter
pushd "%~dp0"
wsl.exe -d Ubuntu -- bash ./run.sh %*
popd
